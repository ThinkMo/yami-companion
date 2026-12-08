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
#ifndef ESP_ERR_INVALID_SIZE
#define ESP_ERR_INVALID_SIZE 0x104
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

#define YAMI_CLOUD_AI_MAX_STUDENTS      2
#define YAMI_CLOUD_AI_HISTORY_TURNS     6
#define YAMI_CLOUD_AI_MAX_TOOL_ROUNDS   2
#define YAMI_CLOUD_AI_JSON_BUF_SIZE     65536U   /* 64 KB */
#define YAMI_CLOUD_AI_MAX_IMAGE_BYTES   1572864U /* 1.5 MB */

/** Initialize s_cloud_ai_mutex and PSRAM per-student history ring buffers (idempotent). */
void yami_cloud_ai_init(void);

/** Acquire global s_cloud_ai_mutex (timeout_ms < 0 waits indefinitely). */
bool yami_cloud_ai_lock(int timeout_ms);

/** Release global s_cloud_ai_mutex. */
void yami_cloud_ai_unlock(void);

/**
 * Run a child voice turn against OpenAI-compatible /chat/completions with:
 * - 6-turn PSRAM ring history isolated per student_slot (0..1)
 * - yami_local_engine tool_calls loop (max 2 tool rounds, honoring allow_writes)
 * - capture_device_photo tool (purpose="question" allowed directly; "desk_check" gated by cfg->desk_chk_ok)
 */
esp_err_t yami_cloud_ai_voice_turn(
    const yami_config_t *cfg,
    int student_slot,
    const char *utterance,
    bool allow_writes,
    char *out_spoken,
    size_t spoken_cap,
    bool *out_captured_photo,
    int *out_http_status
);

/**
 * Analyze a captured JPEG with cfg->llm_vision_model using streaming Base64 directly into PSRAM.
 * When is_submission is true and asg_id is non-empty, marks that assignment completed.
 */
esp_err_t yami_cloud_ai_vision_jpeg(
    const yami_config_t *cfg,
    const uint8_t *jpeg,
    size_t jpeg_len,
    bool is_submission,
    const char *asg_id,
    char *out_spoken,
    size_t spoken_cap,
    int *out_http_status
);

/**
 * Process a DingTalk guardian text and/or image message through LLM / Vision,
 * executing returned actions via yami_local_execute_action().
 * Image mode tries remote image_download_url first; on 400/422/fetch error falls back
 * to yami_cloud_ai_stream_download_bounded(..., 1572864) + Base64 upload.
 */
esp_err_t yami_cloud_ai_dingtalk_turn(
    const yami_config_t *cfg,
    const char *user_text,
    const char *image_download_url,
    char *out_reply_md,
    size_t md_cap,
    bool *out_wants_desk_check
);

/** Clear PSRAM conversation history for student_slot (0..1), or <0 for all slots. */
void yami_cloud_ai_clear_history(int student_slot);

/** Lightweight LLM connectivity check for /api/test. */
esp_err_t yami_cloud_ai_test_connection(const yami_config_t *cfg, char *out_msg, size_t cap);

/**
 * Extract the first valid JSON object {...} from raw LLM output (handling ```json fences
 * and surrounding prose). Validates syntax via cJSON.
 */
esp_err_t yami_cloud_ai_extract_json_obj(const char *raw, char *out_json, size_t json_cap);

/**
 * Stream-download URL into PSRAM, aborting immediately and freeing all buffers if received
 * bytes exceed max_bytes (e.g. 1572864 bytes). Caller owns *out_buf on ESP_OK.
 */
esp_err_t yami_cloud_ai_stream_download_bounded(
    const char *url,
    size_t max_bytes,
    uint8_t **out_buf,
    size_t *out_len,
    int *out_http_status
);

#ifdef YAMI_HOST_TEST
typedef int (*yami_cloud_ai_host_http_fn)(
    const char *url,
    const char *auth_header,
    const char *body,
    char **out_resp,
    int *out_status,
    void *user_ctx
);

typedef esp_err_t (*yami_cloud_ai_host_stream_chunk_cb_t)(
    const uint8_t *chunk,
    size_t len,
    void *ctx
);

typedef esp_err_t (*yami_cloud_ai_host_download_fn)(
    const char *url,
    size_t max_bytes,
    yami_cloud_ai_host_stream_chunk_cb_t on_chunk,
    void *chunk_ctx,
    int *out_status,
    void *user_ctx
);

typedef esp_err_t (*yami_cloud_ai_host_camera_fn)(
    uint8_t **out_jpeg,
    size_t *out_size,
    void *user_ctx
);

void yami_cloud_ai_host_set_http_mock(yami_cloud_ai_host_http_fn fn, void *user_ctx);
void yami_cloud_ai_host_set_download_mock(yami_cloud_ai_host_download_fn fn, void *user_ctx);
void yami_cloud_ai_host_set_camera_mock(yami_cloud_ai_host_camera_fn fn, void *user_ctx);
#endif

#ifdef __cplusplus
}
#endif
