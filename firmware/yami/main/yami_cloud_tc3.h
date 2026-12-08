// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "yami_cloud_tc3_core.h"
#include "yami_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start LWIP SNTP polling (safe to call repeatedly; idempotent). */
void yami_time_sntp_start(void);

/** Return true when system wall clock is synced (>= 1700000000). */
bool yami_time_is_synced(void);

/**
 * Transcribe 16kHz 16-bit mono PCM via Tencent Cloud SentenceRecognition (16k_zh).
 * Returns ESP_ERR_INVALID_STATE immediately if !yami_time_is_synced().
 */
esp_err_t yami_tc_asr_pcm(
    const yami_config_t *cfg,
    const uint8_t *pcm,
    size_t pcm_len,
    char *out_text,
    size_t text_cap,
    int *out_http_status
);

/**
 * Synthesize `text` via Tencent Cloud TTS and stream 16kHz 16-bit mono PCM chunks
 * to `write_pcm_cb`, checking `is_cancelled_cb` on every chunk for Barge-In.
 * Uses wss://tts.cloud.tencent.com/stream_ws when cfg->tc_app_id is non-empty,
 * otherwise calls https://tts.tencentcloudapi.com/ TextToVoice + loudness boost.
 * Returns ESP_ERR_INVALID_STATE immediately if !yami_time_is_synced().
 */
esp_err_t yami_tc_tts_play(
    const yami_config_t *cfg,
    const char *text,
    bool (*write_pcm_cb)(const void *pcm, size_t len, void *ctx),
    bool (*is_cancelled_cb)(void *ctx),
    void *ctx,
    int *out_http_status
);

#ifdef YAMI_HOST_TEST
typedef int (*yami_tc_host_http_fn)(
    const char *url,
    const char *auth,
    const char *action,
    const char *version,
    const char *region,
    const char *ts_str,
    const char *body,
    char **out_resp,
    int *out_status,
    void *user_ctx
);

typedef int (*yami_tc_host_ws_connect_fn)(const char *full_url, void *ctx);
typedef int (*yami_tc_host_ws_recv_fn)(
    uint8_t *out_opcode,
    uint8_t *buf,
    size_t cap,
    size_t *out_len,
    void *ctx
);
typedef void (*yami_tc_host_ws_close_fn)(void *ctx);

void yami_tc_host_set_time(int64_t now_epoch);
void yami_tc_host_clear_time(void);
void yami_tc_host_set_http_mock(yami_tc_host_http_fn fn, void *user_ctx);
void yami_tc_host_set_ws_mock(
    yami_tc_host_ws_connect_fn connect_fn,
    yami_tc_host_ws_recv_fn recv_fn,
    yami_tc_host_ws_close_fn close_fn,
    void *ctx
);
#endif

#ifdef __cplusplus
}
#endif
