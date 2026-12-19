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

/*
 * Spoken replies on boards without PSRAM (prototype, Cardputer v1.1 first):
 * the reply text that muse_chat_link.c already holds is sent to Unreal
 * Speech's /stream endpoint over a direct esp-tls connection, which
 * streams 16-bit PCM at 22050 Hz back (mu-law 8 kHz as the fallback);
 * it is resampled lightly and muse_audio_write() plays it at 16 kHz. Everything runs after recording has stopped, so
 * the board's shared
 * mic/speaker pin (GPIO43 on the Cardputer v1.1) is only ever driving the
 * speaker here. With no API key configured, or on any failure before audio
 * starts, the reply stays text exactly as before.
 *
 * The API key is personal: it lives only in the local build's sdkconfig
 * (CONFIG_MUSE_TTS_UNREAL_API_KEY), never in the tree.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* True when an Unreal Speech API key is configured in sdkconfig. */
bool muse_tts_unreal_configured(void);

/*
 * Speaks `text` (UTF-8) on the speaker, blocking the voice task. Long text
 * is split into sentence-sized requests under the service's 1000-character
 * limit. `interrupt` is polled between pieces; when it returns true the
 * speech stops at once. Returns true if any audio was played. False means
 * nothing was heard (not configured, network or service failure) and the
 * caller should leave the text reply up as usual.
 */
bool muse_tts_unreal_speak(const char *text, bool (*interrupt)(void));

/* Copies this turn's whole reply text (Link backend; the voice-session
 * backend speaks replies itself and returns false). Voice task only. */
bool muse_chat_turn_reply_text(char *out, size_t cap);

/* Like muse_chat_turn_reply_text, but as soon as the reply text has
 * been quiet for the same settle time that ends the turn, without
 * waiting for the caption to finish scrolling at reading pace. The
 * text is handed out once across both accessors. Voice task only. */
bool muse_chat_turn_reply_settled(char *out, size_t cap);
