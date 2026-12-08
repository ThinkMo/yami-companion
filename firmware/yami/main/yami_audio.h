// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "yami_voice_engine.h"

#ifdef YAMI_HOST_TEST
#ifndef YAMI_APP_HELLO_HANDLE_DEFINED
#define YAMI_APP_HELLO_HANDLE_DEFINED
typedef struct app_hello *app_hello_handle_t;
#endif
#else
#include "app_hello.h"
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize ES8311 audio codec (speaker + microphone) and start background voice loop task. */
esp_err_t yami_audio_start(app_hello_handle_t controller, const char *backend_base_url);

/** Select active voice/vision engine (NULL restores default Server engine) and write permission. */
void yami_audio_set_engine(const yami_voice_engine_t *engine, bool allow_writes);

/** Synthesize and speak `text` via Tencent Cloud TTS using active Standalone/Pipeline config. */
esp_err_t yami_audio_speak_text(const char *text);

/** Block up to `timeout_ms` (<0 waits indefinitely, 0 polls) until audio subsystem is idle. */
bool yami_audio_wait_idle(int timeout_ms);

/** Trigger one push-to-talk voice turn: beep -> record while held -> active engine turn -> play PCM reply. */
void yami_audio_trigger_voice_turn(void);

/** Trigger one camera vision turn: is_submission=false -> photo Socratic hint; true -> 7-day submission proof. */
void yami_audio_trigger_vision_turn(bool is_submission);

/** Trigger a transparent, audible-chime desk-study presence check -> POST /v1/vision/desk-check (zero photo stored). */
void yami_audio_trigger_desk_check(void);

#define YAMI_CAMERA_REQUEST_ID_SIZE 48

/** Queue a profile-sync camera request for the matching student slot. */
bool yami_audio_queue_camera_capture(const char *request_id, int student_slot);

/** Update whether the physical Push-to-Talk key is currently held (releasing stops recording immediately). */
void yami_audio_set_ptt_held(bool held);

/** Returns true while a voice recording or playback turn is currently active. */
bool yami_audio_is_busy(void);

/** Notify audio subsystem that Interaction Module touch calibration has completed. */
void yami_audio_notify_interact_ready(void);

/** Cycle ES8311 speaker volume (60 -> 82 -> 95 -> 45), play a cue beep, and return the new level. */
int yami_audio_cycle_volume(void);

#ifdef YAMI_HOST_TEST
typedef bool (*yami_audio_host_spk_fn)(const void *pcm, size_t len, void *ctx);
typedef void (*yami_audio_host_tone_fn)(float freq_hz, int duration_ms, int16_t amplitude, void *ctx);
typedef void (*yami_audio_host_state_fn)(int state, void *ctx);

void yami_audio_host_set_spk_mock(yami_audio_host_spk_fn fn, void *ctx);
void yami_audio_host_set_tone_mock(yami_audio_host_tone_fn fn, void *ctx);
void yami_audio_host_set_state_mock(yami_audio_host_state_fn fn, void *ctx);
void yami_audio_host_get_engine(const yami_voice_engine_t **out_eng, bool *out_allow_writes);
#endif

#ifdef __cplusplus
}
#endif
