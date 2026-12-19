/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_tts_unreal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_tls.h"
#include "sdkconfig.h"

#include "muse_audio.h"
#include "muse_state.h"

static const char *TAG = "muse_tts_unreal";

#define UNREAL_HOST "api.v8.unrealspeech.com"
#define SPAN_MAX 40            /* bytes per request: see speak loop below */
#define STREAM_BUF 512         /* mu-law bytes per read: 64 ms of audio */
#define TLS_TIMEOUT_MS 5000

bool muse_tts_unreal_configured(void)
{
#if CONFIG_MUSE_TTS_UNREAL
    return CONFIG_MUSE_TTS_UNREAL_API_KEY[0] != '\0';
#else
    return false;
#endif
}

#if CONFIG_MUSE_TTS_UNREAL

static void log_heap(const char *where)
{
    ESP_LOGI(TAG, "tts %s: heap=%u largest=%u", where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

/* Audio formats (19 Dec 2026, after the first spoken replies): the
 * mu-law version worked but sounded very telephonic (8 kHz, 8-bit
 * companded), so the first choice is now pcm_s16le, 16-bit PCM at
 * 22050 Hz per Unreal Speech's parameter docs, resampled lightly to
 * the speaker's 16 kHz. That is 44.1 KB/s instead of 8 KB/s, still
 * small beside Wi-Fi, with no decoder and no scratch buffers: the
 * largest free block stayed 11264 through the whole mu-law synthesis
 * on hardware, and a failed PCM request falls back to mu-law for the
 * same span before any audio plays, so reliability is unchanged.
 * MP3 stays rejected: minimp3 wanted an 11.5 KB decode block and a
 * 16 KB task stack, which with a second TLS connection did not fit
 * beside the Link session in internal RAM. */
static int16_t mulaw_decode(uint8_t u)
{
    u = ~u;
    int sign = u & 0x80;
    int exp = (u >> 4) & 0x07;
    int man = u & 0x0f;
    int sample = ((man << 3) + 0x84) << exp;
    sample -= 0x84;
    return (int16_t)(sign ? -sample : sample);
}

typedef struct {
    bool played;
    bool (*interrupt)(void);
    int16_t last;      /* last input sample, for interpolation */
    bool primed;
    int32_t phase;     /* next output position vs current input, Q16 */
    uint8_t pending;   /* odd PCM byte carried across reads */
    bool have_pending;
    size_t bytes;      /* audio bytes received, logged at the end */
    int16_t *out;      /* MUSE_AUDIO_CHUNK frames, heap after handshake */
    size_t out_w;      /* frames waiting in out */
} player_t;

/* One 16 kHz frame to the speaker; false when interrupted. */
static bool emit_sample(player_t *p, int16_t sample)
{
    p->out[p->out_w++] = sample;
    if (p->out_w == MUSE_AUDIO_CHUNK) {
        muse_state_set_level(muse_audio_level(p->out, p->out_w));
        muse_audio_write(p->out, p->out_w);
        p->played = true;
        p->out_w = 0;
        if (p->interrupt && p->interrupt()) return false;
    }
    return true;
}

static void flush_player(player_t *p)
{
    if (p->out_w) {
        muse_state_set_level(muse_audio_level(p->out, p->out_w));
        muse_audio_write(p->out, p->out_w);
        p->played = true;
        p->out_w = 0;
    }
}

#define PCM_STEP_Q16 90317   /* 22050 * 65536 / 16000 */
/* One 22050 Hz input sample into the resampler; false when
 * interrupted. */
static bool pcm_sample(player_t *p, int16_t cur)
{
    if (!p->primed) {
        p->last = cur;
        p->primed = true;
        p->phase = PCM_STEP_Q16;
        return emit_sample(p, cur);
    }
    p->phase -= 65536;
    while (p->phase <= 0) {
        int32_t frac = 65536 + p->phase;   /* between last and cur */
        int16_t sample = (int16_t)(p->last + ((int32_t)(cur - p->last) * frac >> 16));
        p->phase += PCM_STEP_Q16;
        if (!emit_sample(p, sample)) return false;
    }
    p->last = cur;
    return true;
}

/* Plays len mu-law bytes, upsampled x2 with linear interpolation. */
static void play_mulaw(player_t *p, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        int16_t cur = mulaw_decode(buf[i]);
        int16_t mid = p->primed ? (int16_t)(((int32_t)p->last + cur) / 2) : cur;
        if (!emit_sample(p, mid) || !emit_sample(p, cur)) return;
        p->last = cur;
        p->primed = true;
    }
}

/* Plays len bytes of 16-bit little-endian PCM at 22050 Hz, resampled
 * to 16 kHz by linear interpolation. phase is the next output
 * sample's position relative to the current input sample, in Q16
 * input samples: it advances 22050/16000 per output and drops by one
 * per input, and an output is emitted whenever it falls between the
 * previous and current input. No buffer beyond the output chunk. */
static void play_pcm16(player_t *p, const uint8_t *buf, size_t len)
{
    size_t i = 0;
    if (p->have_pending && len) {
        int16_t cur = (int16_t)(p->pending | (buf[0] << 8));
        p->have_pending = false;
        i = 1;
        if (!pcm_sample(p, cur)) return;
    }
    for (; i + 1 < len; i += 2) {
        int16_t cur = (int16_t)(buf[i] | (buf[i + 1] << 8));
        if (!pcm_sample(p, cur)) return;
    }
    if (i < len) {
        p->pending = buf[i];
        p->have_pending = true;
    }
}

/* Buffered reader over the TLS connection: headers and chunk sizes are
 * line-shaped, the audio body is streamed through the same buffer. */
typedef struct {
    esp_tls_t *tls;
    uint8_t *buf;
    size_t pos, len;
    bool eof;
} reader_t;

static int reader_fill(reader_t *r)
{
    if (r->pos < r->len) return 1;
    if (r->eof) return 0;
    ssize_t n = esp_tls_conn_read(r->tls, r->buf, STREAM_BUF);
    if (n <= 0) {
        r->eof = true;
        return n == 0 ? 0 : -1;
    }
    r->pos = 0;
    r->len = (size_t)n;
    return 1;
}

/* One line without its CRLF; false on EOF/error before the newline. */
static bool reader_line(reader_t *r, char *out, size_t cap)
{
    size_t w = 0;
    for (;;) {
        int f = reader_fill(r);
        if (f <= 0) return false;
        uint8_t c = r->buf[r->pos++];
        if (c == '\n') break;
        if (c != '\r' && w + 1 < cap) out[w++] = (char)c;
    }
    out[w] = '\0';
    return true;
}

/* Up to cap body bytes; 0 at end of this chunk, -1 on error. */
static int reader_take(reader_t *r, size_t cap, const uint8_t **ptr)
{
    int f = reader_fill(r);
    if (f <= 0) return f;
    size_t avail = r->len - r->pos;
    size_t take = avail < cap ? avail : cap;
    *ptr = r->buf + r->pos;
    r->pos += take;
    return (int)take;
}

static bool starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*s++) != tolower((unsigned char)*prefix++)) return false;
    }
    return true;
}

static bool contains_ci(const char *s, const char *needle)
{
    for (; *s; s++) {
        if (starts_with_ci(s, needle)) return true;
    }
    return false;
}

/* The reply span is sent in place: markdown markers the voice would
 * read aloud are dropped, newlines become spaces, and JSON specials
 * are escaped on the wire. Nothing is copied into a request buffer:
 * with the Link session open, heap=32K/largest=13K at synthesis start
 * (19 Dec 2026), a 2.5 KB request block plus a 6 KB task stack split
 * the contiguous block to 7.7 KB and the handshake died on a 408-byte
 * allocation. Length first, then the same walk writes it. */
static const char *json_rep(unsigned char c, char *esc)
{
    switch (c) {
    case '*': case '`': case '#': return "";
    case '"': return "\\\"";
    case '\\': return "\\\\";
    case '\n': return " ";
    case '\r': return "\\r";
    case '\t': return "\\t";
    default:
        if (c < 0x20) {
            snprintf(esc, 8, "\\u%04x", c);
            return esc;
        }
        return NULL;   /* the byte itself */
    }
}

static size_t json_span_len(const char *text, size_t len)
{
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        char esc[8];
        const char *rep = json_rep((unsigned char)text[i], esc);
        n += rep ? strlen(rep) : 1;
    }
    return n;
}

static bool tls_write_all(esp_tls_t *tls, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = esp_tls_conn_write(tls, buf, len);
        if (n <= 0) return false;
        buf += n;
        len -= (size_t)n;
    }
    return true;
}

/* Escaped span, flushed through a small stack buffer. */
static bool tls_write_json_span(esp_tls_t *tls, const char *text, size_t len)
{
    char buf[128];
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        char esc[8];
        const char *rep = json_rep((unsigned char)text[i], esc);
        size_t n = rep ? strlen(rep) : 1;
        if (w + n > sizeof(buf)) {
            if (!tls_write_all(tls, buf, w)) return false;
            w = 0;
        }
        if (rep) memcpy(buf + w, rep, n);
        else buf[w] = text[i];
        w += n;
    }
    return !w || tls_write_all(tls, buf, w);
}

/* One /stream request for one span of the reply text; streams mu-law
 * to the speaker. Direct esp-tls + hand-written HTTP/1.1, on the
 * voice task itself: a dedicated task's 6 KB stack was the single
 * biggest bite out of the contiguous heap before the handshake
 * (largest 13.3K -> 7.7K, 19 Dec 2026), and mu-law needs no decoder
 * stack. The voice stack carries +2 KB on this board for the TLS
 * call frames (muse_voice.c); the high-water mark is logged. Read
 * and PCM buffers are allocated only after the handshake, so before
 * connect the synthesis holds nothing but the reply text and the
 * esp-tls context. Certificate verification is the same CA bundle,
 * hostname checked, TLS 1.2. The connect blocks up to TLS_TIMEOUT_MS
 * without polling the talk press: the press stays queued and is
 * honoured right after the handshake, and 5 s is well inside the
 * voice watchdog's 30 s. */
static bool speak_chunk(player_t *p, const char *text, size_t len, bool pcm,
                        esp_tls_client_session_t **session)
{
    static const char body_head[] = "{\"Text\":\"";
    char body_tail[96];
    int tail = snprintf(body_tail, sizeof(body_tail),
                        "\",\"VoiceId\":\"%s\",\"Codec\":\"%s\"}",
                        CONFIG_MUSE_TTS_UNREAL_VOICE, pcm ? "pcm_s16le" : "pcm_mulaw");
    if (tail < 0 || (size_t)tail >= sizeof(body_tail)) return false;
    size_t body_len = sizeof(body_head) - 1 + json_span_len(text, len) + (size_t)tail;

    p->primed = false;
    p->have_pending = false;
    p->out_w = 0;
    p->phase = 0;
    esp_tls_t *tls = esp_tls_init();
    if (!tls) return false;
    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = TLS_TIMEOUT_MS,
        .tls_version = ESP_TLS_VER_TLS_1_2,
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
        /* Abbreviated handshake for the spans after the first: the
         * full one measured 1.8-2.6 s on hardware, which would be a
         * long silence between spans. Held only for this reply. */
        .client_session = session ? *session : NULL,
#endif
    };
    log_heap("before connect");
    bool ok = false;
    uint8_t *read_buf = NULL;
    if (esp_tls_conn_new_sync(UNREAL_HOST, (int)strlen(UNREAL_HOST), 443, &cfg, tls) != 1) {
        ESP_LOGW(TAG, "unreal speech TLS connect failed");
        goto done;
    }
    log_heap("after handshake");
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
    if (session) {
        esp_tls_client_session_t *fresh = esp_tls_get_client_session(tls);
        if (fresh) {
            if (*session) esp_tls_free_client_session(*session);
            *session = fresh;
        }
    }
#endif
    if (p->interrupt && p->interrupt()) goto done;

    char head[384];
    int head_len = snprintf(head, sizeof(head),
                            "POST /stream HTTP/1.1\r\n"
                            "Host: " UNREAL_HOST "\r\n"
                            "Authorization: Bearer %s\r\n"
                            "Content-Type: application/json\r\n"
                            "Content-Length: %u\r\n"
                            "Connection: close\r\n\r\n",
                            CONFIG_MUSE_TTS_UNREAL_API_KEY, (unsigned)body_len);
    if (head_len < 0 || (size_t)head_len >= sizeof(head) ||
        !tls_write_all(tls, head, (size_t)head_len) ||
        !tls_write_all(tls, body_head, sizeof(body_head) - 1) ||
        !tls_write_json_span(tls, text, len) ||
        !tls_write_all(tls, body_tail, (size_t)tail)) {
        ESP_LOGW(TAG, "unreal speech request write failed");
        goto done;
    }

    /* Only now, past the handshake's allocation peak: the read and
     * PCM buffers, small and separate. */
    read_buf = malloc(STREAM_BUF);
    p->out = malloc(MUSE_AUDIO_CHUNK * sizeof(int16_t));
    log_heap("after buffers");
    if (!read_buf || !p->out) {
        ESP_LOGW(TAG, "no room for the tts buffers; reply stays text");
        goto done;
    }

    reader_t r = { .tls = tls, .buf = read_buf };
    char line[192];
    if (!reader_line(&r, line, sizeof(line))) goto done;
    int status = 0;
    if (sscanf(line, "HTTP/%*s %d", &status) != 1) goto done;
    bool chunked = false;
    long content_len = -1;
    while (reader_line(&r, line, sizeof(line)) && line[0]) {
        if (starts_with_ci(line, "transfer-encoding:") && contains_ci(line, "chunked")) {
            chunked = true;
        } else if (starts_with_ci(line, "content-length:")) {
            content_len = strtol(line + 15, NULL, 10);
        }
    }
    if (status != 200) {
        ESP_LOGW(TAG, "unreal speech answered HTTP %d", status);
        goto done;
    }
    ESP_LOGI(TAG, "tts audio: %s", pcm ? "pcm_s16le 22050 Hz mono" : "mu-law 8000 Hz mono");
    ok = true;
    if (chunked) {
        for (;;) {
            if (p->interrupt && p->interrupt()) break;
            if (!reader_line(&r, line, sizeof(line))) { ok = false; break; }
            long size = strtol(line, NULL, 16);
            if (size <= 0) break;
            while (size > 0) {
                const uint8_t *ptr;
                int n = reader_take(&r, (size_t)size, &ptr);
                if (n <= 0) { ok = false; size = 0; break; }
                p->bytes += (size_t)n;
                if (pcm) play_pcm16(p, ptr, (size_t)n); else play_mulaw(p, ptr, (size_t)n);
                size -= n;
                if (p->interrupt && p->interrupt()) { size = 0; break; }
            }
            if (!ok) break;
            /* Trailing CRLF after each chunk. */
            if (!reader_line(&r, line, sizeof(line))) { ok = false; break; }
        }
    } else {
        long left = content_len;
        while (left != 0) {
            if (p->interrupt && p->interrupt()) break;
            const uint8_t *ptr;
            int n = reader_take(&r, left > 0 ? (size_t)left : STREAM_BUF, &ptr);
            if (n < 0) { ok = false; break; }
            if (n == 0) break;
            p->bytes += (size_t)n;
            if (pcm) play_pcm16(p, ptr, (size_t)n); else play_mulaw(p, ptr, (size_t)n);
            if (left > 0) left -= n;
        }
        if (content_len > 0 && left > 0 && !(p->interrupt && p->interrupt())) {
            ok = false;
        }
    }
done:
    if (ok) flush_player(p);
    free(read_buf);
    free(p->out);
    p->out = NULL;
    esp_tls_conn_destroy(tls);
    log_heap("after synthesis");
    return ok;
}

/* Next span: up to SPAN_MAX bytes of the reply itself, cut at a
 * sentence end where possible, never inside a UTF-8 character.
 * Returns bytes consumed from text, 0 at the end; the span sent is
 * text[skip .. skip+len). */
static size_t next_span(const char *text, size_t *skip, size_t *len)
{
    size_t s = 0;
    while (text[s] == ' ' || text[s] == '\n' || text[s] == '\t') s++;
    size_t rest = strlen(text + s);
    if (!rest) return 0;
    size_t take = rest < SPAN_MAX ? rest : SPAN_MAX;
    if (take < rest) {
        size_t cut = 0;
        for (size_t i = take / 2; i < take; i++) {
            if ((text[s + i] == '.' || text[s + i] == '!' || text[s + i] == '?' ||
                 text[s + i] == '\n') &&
                (text[s + i + 1] == ' ' || text[s + i + 1] == '\n')) {
                cut = i + 1;
            }
        }
        if (!cut) {
            cut = take;
            while (cut && text[s + cut] != ' ') cut--;
            if (!cut) cut = take;
        }
        take = cut;
        while (take && ((unsigned char)text[s + take] & 0xc0) == 0x80) take--;
    }
    *skip = s;
    *len = take;
    return s + take;
}

bool muse_tts_unreal_speak(const char *text, bool (*interrupt)(void))
{
    if (!muse_tts_unreal_configured() || !text || !text[0]) return false;
    /* Inline on the voice task (see speak_chunk): no extra task stack
     * out of the contiguous heap the TLS records need.
     *
     * Short spans, one request each (19 Dec 2026): PCM replies of
     * 81-84 chars cut out near the end, both after ~220 KB received,
     * on alloc(16749) / alloc(8771) failed inside mbedTLS. The server
     * sends TLS records up to the 16 KB content limit; with dynamic
     * buffers each record needs that much contiguous heap, and during
     * PCM streaming (44.1 KB/s, heartbeat int=15K/7K) the largest
     * block is 7-10 KB, so a large record late in the stream cannot
     * land. Mu-law at 8 KB/s completed the same replies: smaller,
     * slower records. A 40-byte span is ~2.5 s / ~110 KB of PCM, half
     * the observed cut point, and each new connection starts from
     * the recovered heap (36K/19K after synthesis in the logs).
     * Cost: an extra handshake per span, shortened by TLS session
     * resumption within the reply; the gap lands at a word or
     * sentence boundary. A span cut mid-audio is logged partial and
     * the next span still speaks: the rest of the reply is not lost
     * with it, and nothing is repeated. */
    log_heap("before synthesis");
    player_t p = { .interrupt = interrupt };
    esp_tls_client_session_t *session = NULL;
    const char *at = text;
    size_t skip, len, used;
    int span = 0;
    bool complete = true;
    while (!(interrupt && interrupt()) &&
           (used = next_span(at, &skip, &len)) > 0) {
        span++;
        size_t bytes_before = p.bytes;
        bool played_before = p.played;
        bool ok = speak_chunk(&p, at + skip, len, true, &session);
        if (!ok && p.played == played_before && !(interrupt && interrupt())) {
            /* PCM refused or unreachable before any audio: the proven
             * mu-law path for the same span, so quality never costs
             * the reply. Partial PCM is never repeated. */
            ESP_LOGW(TAG, "tts span %d pcm failed before audio; falling back to mu-law", span);
            ok = speak_chunk(&p, at + skip, len, false, &session);
        }
        ESP_LOGI(TAG, "tts span %d: %u chars, %u audio bytes, %s, heap=%u largest=%u",
                 span, (unsigned)len, (unsigned)(p.bytes - bytes_before),
                 ok ? "complete" : "partial",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        if (!ok) {
            complete = false;
            if (p.played == played_before) break;   /* nothing heard: stop */
        }
        at += used;
    }
    if (interrupt && interrupt()) complete = false;
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
    if (session) esp_tls_free_client_session(session);
#endif
    ESP_LOGI(TAG, "tts received %u audio bytes in %d spans, voice stack %u free",
             (unsigned)p.bytes, span, (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if (p.played) muse_audio_write_end();
    muse_state_set_level(0);
    ESP_LOGI(TAG, "tts reply %s", !p.played ? "not spoken" :
             complete ? "spoken complete" : "spoken partial");
    return p.played;
}

#else

bool muse_tts_unreal_speak(const char *text, bool (*interrupt)(void))
{
    (void)text;
    (void)interrupt;
    return false;
}

#endif
