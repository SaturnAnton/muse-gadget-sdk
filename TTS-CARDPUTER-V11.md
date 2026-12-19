# Spoken replies on Cardputer v1.1 (Unreal Speech)

Experimental branch `tts-cardputer-v11`: the M5Stack Cardputer v1.1
(K132-V11, no PSRAM) speaks Muse's replies out loud instead of only
showing them as text. Hardware-verified on a Cardputer v1.1 on
19 December 2026: full replies are spoken, with short pauses between
spans (see Limits).

This is not part of the official SDK. The official `main` branch is
unchanged; this branch only adds an opt-in feature for no-PSRAM boards.

## How it works

Boards without PSRAM cannot hold a voice session, so replies arrive as
text over the Home Link session. When a reply settles, this branch
sends the reply text to [Unreal Speech](https://unrealspeech.com/)
(`POST https://api.v8.unrealspeech.com/stream`) over a direct,
certificate-verified TLS connection and plays the returned PCM audio
(`pcm_s16le`, 22050 Hz mono, resampled to the speaker's 16 kHz) on the
built-in speaker. If the PCM request fails before any audio, it falls
back to mu-law for that span. Pressing the talk key interrupts speech
and starts a new voice note.

The reply is synthesized in short spans (40 bytes of text per request,
split at sentence or word boundaries) with TLS session resumption
between spans. On a board without PSRAM, one long PCM stream can be
cut when a large TLS record finds no contiguous free block; short
spans keep each stream well below that point and let the heap recover
between requests.

Several memory margins on the Cardputer v1.1 profile were tightened so
voice-note uploads and the second TLS connection fit beside the Link
session: fewer Wi-Fi buffers, smaller upload chunks and session queue,
smaller LVGL layer slices and avatar strip. All of these are scoped to
the Cardputer v1.1 profile.

Without an API key, or when the service cannot be reached, replies
stay text exactly as on `main`.

## Setup

1. Get a free Unreal Speech API key at
   [unrealspeech.com](https://unrealspeech.com/) ("Get a Free API
   Key"). The free plan includes 250,000 characters per month and
   needs no payment card. Publishing audio generated on the free plan
   requires attribution to Unreal Speech; personal use on your own
   device is fine.
2. Build and flash as usual for this board, with ESP-IDF v6.0.3:

   ```bash
   cd esp32
   tools/muse/board.sh build cardputer-v11
   tools/muse/board.sh flash cardputer-v11 /dev/ttyACM0
   ```

   Your SDK token is supplied the usual way (see the SDK docs); it is
   never part of this branch.
3. Put your Unreal Speech key only in your local build configuration,
   `esp32/build-muse-m5stack-cardputer-v11/sdkconfig`:

   ```
   CONFIG_MUSE_TTS_UNREAL_API_KEY="your-key-here"
   CONFIG_MUSE_TTS_UNREAL_VOICE="Luca"
   ```

   Never commit the key. It is sent only inside the TLS connection to
   Unreal Speech.
4. Rebuild and flash again. Replies are now spoken as well as shown.

The default voice is `Luca` (Italian, male). `Giulia` (Italian,
female) and other VoiceIds from the Unreal Speech documentation can be
set with `CONFIG_MUSE_TTS_UNREAL_VOICE`.

## Limits

- Short pauses between spans: each span is a separate request, so a
  long reply is spoken with brief gaps at word or sentence boundaries.
- Only the first 1024 bytes of a reply are kept for captions on this
  board, so longer replies are spoken only up to that point.
- Wi-Fi is required, as for voice notes themselves. Speech starts a
  few seconds after the reply text appears (the text must settle, then
  the TLS connection opens).
- The free Unreal Speech quota is 250,000 characters per month; when
  it runs out, replies fall back to text.
- A span can still be cut if a very large TLS record arrives while the
  heap is fragmented; the log then says `partial` and the next span
  still speaks. The written reply is always shown.
- Only verified on Cardputer v1.1. Other no-PSRAM boards may enable
  `CONFIG_MUSE_TTS_UNREAL` but are untested.

## License

Same as the SDK: Apache License 2.0. Unreal Speech is a third-party
service; its own terms apply to the API key and generated audio.
