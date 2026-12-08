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

#define YAMI_DT_DEDUP_CAP 16U

typedef enum {
    YAMI_DT_FRAME_UNKNOWN = 0,
    YAMI_DT_FRAME_SYSTEM_PING = 1,
    YAMI_DT_FRAME_SYSTEM_DISCONNECT = 2,
    YAMI_DT_FRAME_CALLBACK = 3,
} yami_dt_frame_type_t;

typedef struct {
    char ids[YAMI_DT_DEDUP_CAP][96];
    size_t next_idx;
    size_t count;
} yami_dt_dedup_t;

typedef struct {
    char msg_id[96];
    char msgtype[32];
    char sender_id[128];
    char sender_staff_id[128];
    char sender_nick[64];
    char conversation_type[16];
    char conversation_id[128];
    char robot_code[128];
    char session_webhook[512];
    char download_code[256];
    bool has_image;
    char text[1536];
} yami_dt_incoming_msg_t;

/** Start DingTalk Stream RX + Worker tasks (requires dt_enabled && non-empty credentials). */
esp_err_t yami_dingtalk_start(const yami_config_t *cfg);

/** Stop DingTalk Stream tasks and close active WebSocket cleanly. */
void yami_dingtalk_stop(void);

/** Return true while DingTalk Stream WebSocket is connected. */
bool yami_dingtalk_is_connected(void);

/**
 * Push a proactive alert via POST /v1.0/robot/oToMessages/batchSend to dt_guardian_ids,
 * or fall back to an unexpired (<= 3600s) cached sessionWebhook when dt_guardian_ids is empty.
 */
esp_err_t yami_dingtalk_push_alert(const char *title, const char *text);

/** Verify DingTalk appKey/appSecret by requesting /v1.0/oauth2/accessToken. */
esp_err_t yami_dingtalk_test_token(const char *client_id, const char *client_secret, char *out_msg, size_t cap);

/* ---------------- Pure Frame / Protocol / Auth Helpers ---------------- */

/** Parse a DingTalk Stream WebSocket JSON frame into type, topic, messageId, and data JSON string. */
bool yami_dingtalk_parse_frame(
    const char *raw_json,
    yami_dt_frame_type_t *out_type,
    char *out_topic,
    size_t topic_cap,
    char *out_message_id,
    size_t msg_id_cap,
    char *out_data_json,
    size_t data_cap
);

/** Build a code:200 SYSTEM/ping Pong JSON frame echoing `message_id` and original `data_json`. */
bool yami_dingtalk_build_pong(const char *message_id, const char *data_json, char *out_buf, size_t cap);

/** Build a code:200 CALLBACK immediate ACK JSON frame echoing `message_id` with data="{\"response\":null}". */
bool yami_dingtalk_build_ack(const char *message_id, char *out_buf, size_t cap);

/** Check if `msg_id` is in the 16-entry ring buffer; if unseen, record it and return false. */
bool yami_dingtalk_dedup_seen_or_add(yami_dt_dedup_t *ring, const char *msg_id);

/** Extract text, picture (downloadCode), richText, sender, and webhook fields from CALLBACK `data` JSON. */
bool yami_dingtalk_extract_message(
    const char *data_json,
    const char *default_robot_code,
    yami_dt_incoming_msg_t *out_msg
);

/**
 * Enforce dt_guardian_ids whitelist vs solo-chat (conversationType=="1") fallback.
 * Populates `out_effective_sender` and `out_append_id_hint` when allowed.
 */
bool yami_dingtalk_check_auth(
    const char *guardian_ids_csv,
    const char *sender_id,
    const char *sender_staff_id,
    const char *conversation_type,
    char *out_effective_sender,
    size_t sender_cap,
    bool *out_append_id_hint
);

#ifdef YAMI_HOST_TEST
typedef int (*yami_dt_host_http_fn)(
    const char *method,
    const char *url,
    const char *content_type,
    const char *auth_token,
    const uint8_t *body,
    size_t body_len,
    char **out_resp,
    int *out_status,
    void *ctx
);

typedef int (*yami_dt_host_ws_connect_fn)(const char *full_url, int timeout_ms, void *ctx);
typedef int (*yami_dt_host_ws_send_fn)(const char *text, void *ctx);
typedef int (*yami_dt_host_ws_recv_fn)(
    uint8_t *out_opcode,
    uint8_t *buf,
    size_t cap,
    size_t *out_len,
    int timeout_ms,
    void *ctx
);
typedef void (*yami_dt_host_ws_close_fn)(void *ctx);

typedef esp_err_t (*yami_dt_host_ai_fn)(
    const yami_config_t *cfg,
    const char *user_text,
    const char *image_download_url,
    char *out_reply_md,
    size_t md_cap,
    bool *out_wants_desk_check,
    void *ctx
);

typedef esp_err_t (*yami_dt_host_speak_fn)(const char *text, void *ctx);
typedef esp_err_t (*yami_dt_host_camera_fn)(uint8_t **out_jpeg, size_t *out_size, void *ctx);

void yami_dingtalk_host_set_http_mock(yami_dt_host_http_fn fn, void *ctx);
void yami_dingtalk_host_set_ws_mock(
    yami_dt_host_ws_connect_fn connect_fn,
    yami_dt_host_ws_send_fn send_fn,
    yami_dt_host_ws_recv_fn recv_fn,
    yami_dt_host_ws_close_fn close_fn,
    void *ctx
);
void yami_dingtalk_host_set_ai_mock(yami_dt_host_ai_fn fn, void *ctx);
void yami_dingtalk_host_set_speak_mock(yami_dt_host_speak_fn fn, void *ctx);
void yami_dingtalk_host_set_camera_mock(yami_dt_host_camera_fn fn, void *ctx);
void yami_dingtalk_host_set_now_ms(int64_t now_ms);
void yami_dingtalk_host_set_cached_webhook(const char *url, int64_t saved_ms);
bool yami_dingtalk_host_wait_all_exited(int timeout_ms);
void yami_dingtalk_host_reset_state(void);
#endif

#ifdef __cplusplus
}
#endif
