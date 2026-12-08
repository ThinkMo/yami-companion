// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "yami_config.h"

#ifdef YAMI_HOST_TEST
#ifndef ESP_ERR_INVALID_STATE
#define ESP_ERR_INVALID_STATE 0x103
#endif
#ifndef ESP_ERR_NOT_SUPPORTED
#define ESP_ERR_NOT_SUPPORTED 0x106
#endif
#ifndef ESP_ERR_TIMEOUT
#define ESP_ERR_TIMEOUT 0x107
#endif
#else
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define YAMI_VE_STATE_IDLE      0
#define YAMI_VE_STATE_LISTENING 1
#define YAMI_VE_STATE_THINKING  2
#define YAMI_VE_STATE_SPEAKING  3
#define YAMI_VE_STATE_ERROR     4

typedef enum {
    YAMI_ERR_NONE = 0,
    YAMI_ERR_MISSING_KEY = 1,
    YAMI_ERR_TIME_UNSYNCED = 2,
    YAMI_ERR_AUTH_QUOTA = 3,
    YAMI_ERR_NETWORK = 4,
    YAMI_ERR_UNSUPPORTED = 5,
    YAMI_ERR_INTERNAL = 6,
} yami_voice_err_reason_t;

typedef struct {
    bool (*write_pcm)(const void *pcm, size_t len, void *ctx);
    bool (*is_cancelled)(void *ctx);
    void (*set_voice_state)(int state, void *ctx);
    void *ctx;
} yami_voice_sink_t;

typedef struct {
    const char *name;
    esp_err_t (*run_audio_turn)(
        const uint8_t *pcm,
        size_t pcm_len,
        bool allow_writes,
        const yami_voice_sink_t *sink,
        int *out_err_reason
    );
    esp_err_t (*run_vision_turn)(
        const uint8_t *jpeg,
        size_t jpeg_len,
        bool is_submission,
        const char *asg_id,
        const yami_voice_sink_t *sink
    );
} yami_voice_engine_t;

/** Engine implementations. */
const yami_voice_engine_t *yami_voice_engine_server(void);
const yami_voice_engine_t *yami_voice_engine_pipeline(void);
const yami_voice_engine_t *yami_voice_engine_realtime(void);

/** Configure active Standalone/Fallback Pipeline engine credentials and active student slot (0..1). */
void yami_voice_engine_pipeline_set_config(const yami_config_t *cfg, int student_slot);

/** Update active student slot (0..1) used by the Pipeline engine. */
void yami_voice_engine_pipeline_set_student_slot(int student_slot);

/** Return read-only pointer to current Pipeline configuration, or NULL if unset. */
const yami_config_t *yami_voice_engine_pipeline_get_config(void);

/** Return last error reason produced by Pipeline engine (including run_vision_turn). */
int yami_voice_engine_pipeline_last_err_reason(void);

/* ---------------- Server Full-Duplex Streaming Hooks ---------------- */

typedef struct yami_server_stream yami_server_stream_t;

typedef void (*yami_server_capture_photo_cb_t)(const char *req_id, void *ctx);
typedef void (*yami_server_pomodoro_cb_t)(const char *asg_id, const char *title, int minutes, void *ctx);

/** Set backend base URL (e.g. "http://192.168.1.20:8000") used by Server voice/vision engine. */
void yami_voice_engine_server_set_backend_url(const char *backend_url);

/** Copy active Server backend base URL into `out` (falls back to NVS on target if unset). */
void yami_voice_engine_server_get_backend_url(char *out, size_t cap);

/** Register Server WS text-event callbacks (capture_photo tool and pomodoro_start). */
void yami_voice_engine_server_set_callbacks(
    yami_server_capture_photo_cb_t on_capture_photo,
    yami_server_pomodoro_cb_t on_pomodoro,
    void *ctx
);

/** Open a full-duplex WebSocket streaming turn (/v1/ws/voice). Always pairs with cancel or finish. */
esp_err_t yami_voice_engine_server_stream_begin(yami_server_stream_t **out_stream);

/** Stream one live PCM chunk over WS while recording (no-op if WS unavailable; HTTP fallback handles it). */
esp_err_t yami_voice_engine_server_stream_send(
    yami_server_stream_t *stream,
    const uint8_t *pcm,
    size_t len
);

/** Cancel and free an in-progress streaming turn (e.g. empty wake timeout). */
void yami_voice_engine_server_stream_cancel(yami_server_stream_t *stream);

/**
 * Finalize WS streaming turn (send end_of_turn, receive audio/events, or run HTTP fallback if WS
 * did not accept end_of_turn) and free `stream`.
 */
esp_err_t yami_voice_engine_server_stream_finish(
    yami_server_stream_t *stream,
    const uint8_t *backup_pcm,
    size_t captured_len,
    const yami_voice_sink_t *sink,
    bool *out_replied
);

#ifdef __cplusplus
}
#endif
