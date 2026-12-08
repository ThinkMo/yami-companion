// SPDX-License-Identifier: Apache-2.0
#include "yami_dingtalk.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "yami_dingtalk_cmd.h"
#include "yami_ws_codec.h"

#ifdef YAMI_HOST_TEST
#include <pthread.h>
#include <unistd.h>
#else
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "yami_audio.h"
#include "yami_camera.h"
#include "yami_cloud_ai.h"
#include "yami_ws.h"
#endif

#ifndef YAMI_HOST_TEST
static const char *TAG = "yami_dingtalk";
#endif

#define DT_RX_STACK_BYTES          8192U
#define DT_WORKER_STACK_BYTES      12288U
#define DT_WORK_QUEUE_LEN          8U
#define DT_WS_RX_BUF_CAP           16384U
#define DT_FRAME_DATA_CAP          8192U
#define DT_HTTP_RESP_MAX_BYTES     65536U
#define DT_TOKEN_CACHE_MAX_MS      (6600LL * 1000LL)  /* 110 minutes */
#define DT_WEBHOOK_MAX_AGE_MS      (3600LL * 1000LL)  /* 3600 seconds */
#define DT_BACKOFF_MIN_MS          2000
#define DT_BACKOFF_MAX_MS          60000

typedef struct {
    yami_dt_incoming_msg_t msg;
    char effective_sender[128];
    bool append_id_hint;
} yami_dt_work_item_t;

typedef struct yami_dt_run_ctx {
    yami_config_t cfg;
    bool stop_requested;       /* monotonic: initialized false, NEVER reset to false */
    bool connected;
    bool id_hint_sent;
    bool rx_exited;
    bool worker_exited;
    int refcount;
    uint32_t gen_id;
#ifdef YAMI_HOST_TEST
    pthread_mutex_t q_mutex;
    pthread_cond_t q_cond;
    yami_dt_work_item_t *q_items[DT_WORK_QUEUE_LEN];
    size_t q_head;
    size_t q_count;
#else
    QueueHandle_t work_queue;
#endif
} yami_dt_run_ctx_t;

/* ---------------- Module State ---------------- */

static yami_config_t s_cfg;
static bool s_has_cfg = false;
static yami_dt_run_ctx_t *s_active_run = NULL;
static uint32_t s_next_gen_id = 1U;
static int s_live_ctx_count = 0;
static bool s_ws_active = false;

static char s_token[256] = {0};
static char s_token_cid[64] = {0};
static int64_t s_token_expire_ms = 0;

static char s_last_webhook[512] = {0};
static int64_t s_last_webhook_ms = -1;

static yami_dt_dedup_t s_dedup;

#ifdef YAMI_HOST_TEST
static pthread_mutex_t s_dt_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_lifecycle_cond = PTHREAD_COND_INITIALIZER;

static yami_dt_host_http_fn s_host_http_fn = NULL;
static void *s_host_http_ctx = NULL;
static yami_dt_host_ws_connect_fn s_host_ws_connect_fn = NULL;
static yami_dt_host_ws_send_fn s_host_ws_send_fn = NULL;
static yami_dt_host_ws_recv_fn s_host_ws_recv_fn = NULL;
static yami_dt_host_ws_close_fn s_host_ws_close_fn = NULL;
static void *s_host_ws_ctx = NULL;
static yami_dt_host_ai_fn s_host_ai_fn = NULL;
static void *s_host_ai_ctx = NULL;
static yami_dt_host_speak_fn s_host_speak_fn = NULL;
static void *s_host_speak_ctx = NULL;
static yami_dt_host_camera_fn s_host_camera_fn = NULL;
static void *s_host_camera_ctx = NULL;
static int64_t s_host_now_ms_override = -1;
#else
static SemaphoreHandle_t s_dt_mutex = NULL;
static portMUX_TYPE s_init_spin = portMUX_INITIALIZER_UNLOCKED;
#endif

/* ---------------- Allocation, Time & Locking Helpers ---------------- */

static void *dt_psram_malloc(size_t sz)
{
    if (sz == 0U) {
        sz = 1U;
    }
#ifdef YAMI_HOST_TEST
    return malloc(sz);
#else
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
#endif
}

static void *dt_psram_calloc(size_t n, size_t sz)
{
    if (n == 0U || sz == 0U) {
        return dt_psram_malloc(1U);
    }
#ifdef YAMI_HOST_TEST
    return calloc(n, sz);
#else
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n, sz);
#endif
}

#ifndef YAMI_HOST_TEST
static void *dt_psram_realloc(void *ptr, size_t sz)
{
    if (sz == 0U) {
        sz = 1U;
    }
    void *p = heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, sz);
}

static bool ensure_dt_mutex(void)
{
    if (!s_dt_mutex) {
        SemaphoreHandle_t created = xSemaphoreCreateMutex();
        portENTER_CRITICAL(&s_init_spin);
        if (!s_dt_mutex) {
            s_dt_mutex = created;
            created = NULL;
        }
        portEXIT_CRITICAL(&s_init_spin);
        if (created) {
            vSemaphoreDelete(created);
        }
    }
    return s_dt_mutex != NULL;
}
#endif

static void dt_lock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&s_dt_mutex);
#else
    if (ensure_dt_mutex()) {
        xSemaphoreTake(s_dt_mutex, portMAX_DELAY);
    }
#endif
}

static void dt_unlock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_unlock(&s_dt_mutex);
#else
    if (s_dt_mutex) {
        xSemaphoreGive(s_dt_mutex);
    }
#endif
}

static int64_t dt_now_ms(void)
{
#ifdef YAMI_HOST_TEST
    if (s_host_now_ms_override >= 0) {
        return s_host_now_ms_override;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
#else
    return esp_timer_get_time() / 1000LL;
#endif
}

static void dt_sleep_ms(int ms)
{
    if (ms <= 0) {
        return;
    }
#ifdef YAMI_HOST_TEST
    usleep((useconds_t)ms * 1000U);
#else
    vTaskDelay(pdMS_TO_TICKS((uint32_t)ms));
#endif
}

static void dt_utf8_copy_safe(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0U) {
        return;
    }
    dst[0] = '\0';
    if (!src || !src[0]) {
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) {
        len = cap - 1U;
        while (len > 0U && (((unsigned char)src[len] & 0xC0U) == 0x80U)) {
            len--;
        }
    }
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static void dt_url_encode(const char *src, char *dst, size_t dst_cap)
{
    static const char k_hex[] = "0123456789ABCDEF";
    if (!dst || dst_cap == 0U) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    size_t w = 0U;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            if (w + 1U >= dst_cap) break;
            dst[w++] = (char)c;
        } else {
            if (w + 3U >= dst_cap) break;
            dst[w++] = '%';
            dst[w++] = k_hex[(c >> 4U) & 0x0FU];
            dst[w++] = k_hex[c & 0x0FU];
        }
    }
    dst[w] = '\0';
}

/* ---------------- Pure Protocol, Dedup, Extraction & Auth Helpers ---------------- */

bool yami_dingtalk_parse_frame(
    const char *raw_json,
    yami_dt_frame_type_t *out_type,
    char *out_topic,
    size_t topic_cap,
    char *out_message_id,
    size_t msg_id_cap,
    char *out_data_json,
    size_t data_cap
)
{
    if (out_type) *out_type = YAMI_DT_FRAME_UNKNOWN;
    if (out_topic && topic_cap > 0U) out_topic[0] = '\0';
    if (out_message_id && msg_id_cap > 0U) out_message_id[0] = '\0';
    if (out_data_json && data_cap > 0U) out_data_json[0] = '\0';

    if (!raw_json || !raw_json[0]) {
        return false;
    }

    cJSON *root = cJSON_Parse(raw_json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }

    const cJSON *tp = cJSON_GetObjectItemCaseSensitive(root, "type");
    const cJSON *hdr = cJSON_GetObjectItemCaseSensitive(root, "headers");
    const char *type_str = (cJSON_IsString(tp) && tp->valuestring) ? tp->valuestring : "";

    const char *topic_str = "";
    const char *mid_str = "";
    if (cJSON_IsObject(hdr)) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(hdr, "topic");
        const cJSON *m = cJSON_GetObjectItemCaseSensitive(hdr, "messageId");
        if (cJSON_IsString(t) && t->valuestring) topic_str = t->valuestring;
        if (cJSON_IsString(m) && m->valuestring) mid_str = m->valuestring;
    }

    dt_utf8_copy_safe(out_topic, topic_cap, topic_str);
    dt_utf8_copy_safe(out_message_id, msg_id_cap, mid_str);

    const cJSON *data_item = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (cJSON_IsString(data_item) && data_item->valuestring) {
        dt_utf8_copy_safe(out_data_json, data_cap, data_item->valuestring);
    } else if (cJSON_IsObject(data_item)) {
        char *printed = cJSON_PrintUnformatted(data_item);
        if (printed) {
            dt_utf8_copy_safe(out_data_json, data_cap, printed);
            cJSON_free(printed);
        }
    }

    yami_dt_frame_type_t ftype = YAMI_DT_FRAME_UNKNOWN;
    if (strcmp(type_str, "SYSTEM") == 0) {
        if (strcmp(topic_str, "ping") == 0) {
            ftype = YAMI_DT_FRAME_SYSTEM_PING;
        } else if (strcmp(topic_str, "disconnect") == 0) {
            ftype = YAMI_DT_FRAME_SYSTEM_DISCONNECT;
        }
    } else if (strcmp(type_str, "CALLBACK") == 0) {
        ftype = YAMI_DT_FRAME_CALLBACK;
    }

    if (out_type) {
        *out_type = ftype;
    }
    cJSON_Delete(root);
    return (ftype != YAMI_DT_FRAME_UNKNOWN);
}

bool yami_dingtalk_build_pong(const char *message_id, const char *data_json, char *out_buf, size_t cap)
{
    if (!out_buf || cap == 0U) {
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *hdr = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "code", 200);
    cJSON_AddStringToObject(hdr, "contentType", "application/json");
    cJSON_AddStringToObject(hdr, "messageId", message_id ? message_id : "");
    cJSON_AddItemToObject(root, "headers", hdr);
    cJSON_AddStringToObject(root, "message", "OK");
    cJSON_AddStringToObject(root, "data", (data_json && data_json[0]) ? data_json : "{}");

    cJSON_bool ok = cJSON_PrintPreallocated(root, out_buf, (int)cap, 0);
    cJSON_Delete(root);
    return ok ? true : false;
}

bool yami_dingtalk_build_ack(const char *message_id, char *out_buf, size_t cap)
{
    if (!out_buf || cap == 0U) {
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *hdr = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "code", 200);
    cJSON_AddStringToObject(hdr, "contentType", "application/json");
    cJSON_AddStringToObject(hdr, "messageId", message_id ? message_id : "");
    cJSON_AddItemToObject(root, "headers", hdr);
    cJSON_AddStringToObject(root, "message", "OK");
    cJSON_AddStringToObject(root, "data", "{\"response\":null}");

    cJSON_bool ok = cJSON_PrintPreallocated(root, out_buf, (int)cap, 0);
    cJSON_Delete(root);
    return ok ? true : false;
}

bool yami_dingtalk_dedup_seen_or_add(yami_dt_dedup_t *ring, const char *msg_id)
{
    if (!ring || !msg_id || !msg_id[0]) {
        return false;
    }
    size_t limit = (ring->count < YAMI_DT_DEDUP_CAP) ? ring->count : YAMI_DT_DEDUP_CAP;
    for (size_t i = 0U; i < limit; i++) {
        if (strcmp(ring->ids[i], msg_id) == 0) {
            return true;
        }
    }
    dt_utf8_copy_safe(ring->ids[ring->next_idx], sizeof(ring->ids[0]), msg_id);
    ring->next_idx = (ring->next_idx + 1U) % YAMI_DT_DEDUP_CAP;
    if (ring->count < YAMI_DT_DEDUP_CAP) {
        ring->count++;
    }
    return false;
}

static void dt_copy_json_field(const cJSON *obj, const char *key, char *dst, size_t cap)
{
    if (!dst || cap == 0U) {
        return;
    }
    dst[0] = '\0';
    if (!cJSON_IsObject(obj) || !key) {
        return;
    }
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        dt_utf8_copy_safe(dst, cap, it->valuestring);
    }
}

static void dt_append_text_spaced(char *dst, size_t cap, const char *seg)
{
    if (!dst || cap == 0U || !seg || !seg[0]) {
        return;
    }
    size_t cur = strlen(dst);
    if (cur > 0U && cur + 2U < cap) {
        dst[cur++] = ' ';
        dst[cur] = '\0';
    }
    if (cur + 1U < cap) {
        dt_utf8_copy_safe(dst + cur, cap - cur, seg);
    }
}

bool yami_dingtalk_extract_message(
    const char *data_json,
    const char *default_robot_code,
    yami_dt_incoming_msg_t *out_msg
)
{
    if (!out_msg || !data_json || !data_json[0]) {
        return false;
    }
    memset(out_msg, 0, sizeof(*out_msg));

    cJSON *root = cJSON_Parse(data_json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }

    dt_copy_json_field(root, "msgId", out_msg->msg_id, sizeof(out_msg->msg_id));
    dt_copy_json_field(root, "msgtype", out_msg->msgtype, sizeof(out_msg->msgtype));
    if (!out_msg->msgtype[0]) {
        dt_utf8_copy_safe(out_msg->msgtype, sizeof(out_msg->msgtype), "text");
    }
    dt_copy_json_field(root, "senderId", out_msg->sender_id, sizeof(out_msg->sender_id));
    dt_copy_json_field(root, "senderStaffId", out_msg->sender_staff_id, sizeof(out_msg->sender_staff_id));
    dt_copy_json_field(root, "senderNick", out_msg->sender_nick, sizeof(out_msg->sender_nick));
    dt_copy_json_field(root, "conversationType", out_msg->conversation_type, sizeof(out_msg->conversation_type));
    dt_copy_json_field(root, "conversationId", out_msg->conversation_id, sizeof(out_msg->conversation_id));
    dt_copy_json_field(root, "robotCode", out_msg->robot_code, sizeof(out_msg->robot_code));
    if (!out_msg->robot_code[0] && default_robot_code) {
        dt_utf8_copy_safe(out_msg->robot_code, sizeof(out_msg->robot_code), default_robot_code);
    }
    dt_copy_json_field(root, "sessionWebhook", out_msg->session_webhook, sizeof(out_msg->session_webhook));

    if (strcmp(out_msg->msgtype, "picture") == 0) {
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(root, "content");
        if (cJSON_IsObject(content)) {
            dt_copy_json_field(content, "downloadCode", out_msg->download_code, sizeof(out_msg->download_code));
            if (out_msg->download_code[0]) {
                out_msg->has_image = true;
            }
        }
    } else if (strcmp(out_msg->msgtype, "richText") == 0) {
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(root, "content");
        const cJSON *rt = cJSON_IsObject(content) ? cJSON_GetObjectItemCaseSensitive(content, "richText") : NULL;
        const cJSON *seg = NULL;
        cJSON_ArrayForEach(seg, rt) {
            if (!cJSON_IsObject(seg)) {
                continue;
            }
            const cJSON *dc = cJSON_GetObjectItemCaseSensitive(seg, "downloadCode");
            if (cJSON_IsString(dc) && dc->valuestring && dc->valuestring[0]) {
                if (!out_msg->download_code[0]) {
                    dt_utf8_copy_safe(out_msg->download_code, sizeof(out_msg->download_code), dc->valuestring);
                }
                out_msg->has_image = true;
                continue;
            }
            const cJSON *txt = cJSON_GetObjectItemCaseSensitive(seg, "text");
            if (cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                dt_append_text_spaced(out_msg->text, sizeof(out_msg->text), txt->valuestring);
            }
        }
    } else {
        const cJSON *text_obj = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsObject(text_obj)) {
            dt_copy_json_field(text_obj, "content", out_msg->text, sizeof(out_msg->text));
        }
    }

    cJSON_Delete(root);
    return true;
}

bool yami_dingtalk_check_auth(
    const char *guardian_ids_csv,
    const char *sender_id,
    const char *sender_staff_id,
    const char *conversation_type,
    char *out_effective_sender,
    size_t sender_cap,
    bool *out_append_id_hint
)
{
    if (out_effective_sender && sender_cap > 0U) {
        out_effective_sender[0] = '\0';
    }
    if (out_append_id_hint) {
        *out_append_id_hint = false;
    }

    const char *eff = (sender_staff_id && sender_staff_id[0]) ? sender_staff_id
                      : ((sender_id && sender_id[0]) ? sender_id : "");
    dt_utf8_copy_safe(out_effective_sender, sender_cap, eff);

    bool has_whitelist = false;
    bool matched = false;
    if (guardian_ids_csv && guardian_ids_csv[0]) {
        const char *p = guardian_ids_csv;
        while (*p) {
            while (*p && (*p == ',' || *p == ';' || isspace((unsigned char)*p))) {
                p++;
            }
            if (!*p) {
                break;
            }
            const char *start = p;
            while (*p && *p != ',' && *p != ';' && !isspace((unsigned char)*p)) {
                p++;
            }
            size_t tok_len = (size_t)(p - start);
            if (tok_len > 0U) {
                has_whitelist = true;
                if (sender_id && sender_id[0] &&
                    strlen(sender_id) == tok_len && strncmp(sender_id, start, tok_len) == 0) {
                    matched = true;
                    break;
                }
                if (sender_staff_id && sender_staff_id[0] &&
                    strlen(sender_staff_id) == tok_len && strncmp(sender_staff_id, start, tok_len) == 0) {
                    matched = true;
                    break;
                }
            }
        }
    }

    if (has_whitelist) {
        return matched;
    }

    /* Empty whitelist: allow solo chat ("1") only, append ID hint, reject group chats */
    if (conversation_type && strcmp(conversation_type, "1") == 0) {
        if (out_append_id_hint) {
            *out_append_id_hint = true;
        }
        return true;
    }
    return false;
}

/* ---------------- HTTPS Transport ---------------- */

#ifndef YAMI_HOST_TEST
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool oom;
} dt_http_rx_t;

static esp_err_t dt_http_event_cb(esp_http_client_event_t *evt)
{
    if (!evt || !evt->user_data) {
        return ESP_OK;
    }
    dt_http_rx_t *rx = (dt_http_rx_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_REDIRECT) {
        rx->len = 0U;
        rx->oom = false;
        if (rx->buf) {
            rx->buf[0] = '\0';
        }
        return ESP_OK;
    }
    if (evt->event_id != HTTP_EVENT_ON_DATA || evt->data_len <= 0) {
        return ESP_OK;
    }
    if (rx->oom) {
        return ESP_ERR_NO_MEM;
    }
    size_t add = (size_t)evt->data_len;
    if (add > DT_HTTP_RESP_MAX_BYTES || rx->len + add + 1U > DT_HTTP_RESP_MAX_BYTES) {
        rx->oom = true;
        return ESP_ERR_NO_MEM;
    }
    if (rx->len + add + 1U > rx->cap) {
        size_t new_cap = rx->cap > 0U ? rx->cap : 2048U;
        while (new_cap < rx->len + add + 1U) {
            new_cap *= 2U;
        }
        if (new_cap > DT_HTTP_RESP_MAX_BYTES) {
            new_cap = DT_HTTP_RESP_MAX_BYTES;
        }
        char *nb = (char *)dt_psram_realloc(rx->buf, new_cap);
        if (!nb) {
            rx->oom = true;
            return ESP_ERR_NO_MEM;
        }
        rx->buf = nb;
        rx->cap = new_cap;
    }
    memcpy(rx->buf + rx->len, evt->data, add);
    rx->len += add;
    rx->buf[rx->len] = '\0';
    return ESP_OK;
}
#endif

static esp_err_t dt_http_post(
    const char *url,
    const char *content_type,
    const char *auth_token,
    const uint8_t *body,
    size_t body_len,
    int timeout_ms,
    char **out_resp,
    int *out_status
)
{
    if (out_resp) *out_resp = NULL;
    if (out_status) *out_status = 0;
    if (!url || !url[0]) {
        return ESP_ERR_INVALID_ARG;
    }

#ifdef YAMI_HOST_TEST
    (void)timeout_ms;
    if (!s_host_http_fn) {
        return ESP_FAIL;
    }
    int status = 0;
    char *resp = NULL;
    int rc = s_host_http_fn(
        "POST", url, content_type ? content_type : "application/json",
        auth_token, body, body_len, &resp, &status, s_host_http_ctx
    );
    if (out_status) *out_status = status;
    if (out_resp) {
        *out_resp = resp;
    } else {
        free(resp);
    }
    return (rc == 0) ? ESP_OK : ESP_FAIL;
#else
    dt_http_rx_t rx = {
        .buf = (char *)dt_psram_malloc(2048U),
        .len = 0U,
        .cap = 2048U,
        .oom = false,
    };
    if (!rx.buf) {
        return ESP_ERR_NO_MEM;
    }
    rx.buf[0] = '\0';

    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms > 0 ? timeout_ms : 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .event_handler = dt_http_event_cb,
        .user_data = &rx,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        free(rx.buf);
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type",
                               (content_type && content_type[0]) ? content_type : "application/json");
    if (auth_token && auth_token[0]) {
        esp_http_client_set_header(client, "x-acs-dingtalk-access-token", auth_token);
    }
    if (body && body_len > 0U) {
        esp_http_client_set_post_field(client, (const char *)body, (int)body_len);
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (out_status) {
        *out_status = status;
    }
    if (err != ESP_OK || rx.oom) {
        ESP_LOGW(TAG, "POST %s failed (err=0x%x status=%d oom=%d)", url, err, status, rx.oom ? 1 : 0);
        free(rx.buf);
        return rx.oom ? ESP_ERR_NO_MEM : err;
    }
    if (out_resp) {
        *out_resp = rx.buf;
    } else {
        free(rx.buf);
    }
    return ESP_OK;
#endif
}

static esp_err_t dt_http_post_json(
    const char *url,
    const char *auth_token,
    const char *json_body,
    int timeout_ms,
    char **out_resp,
    int *out_status
)
{
    size_t blen = json_body ? strlen(json_body) : 0U;
    return dt_http_post(url, "application/json", auth_token,
                        (const uint8_t *)json_body, blen, timeout_ms, out_resp, out_status);
}

/* ---------------- Access Token Cache (110 min) & API Helpers ---------------- */

static void dt_invalidate_token(void)
{
    dt_lock();
    s_token[0] = '\0';
    s_token_cid[0] = '\0';
    s_token_expire_ms = 0;
    dt_unlock();
}

static esp_err_t dt_request_new_token(
    const char *client_id,
    const char *client_secret,
    char *out_token,
    size_t tok_cap,
    int *out_expire_sec,
    char *out_err_msg,
    size_t err_cap
)
{
    if (out_token && tok_cap > 0U) out_token[0] = '\0';
    if (out_expire_sec) *out_expire_sec = 7200;
    if (out_err_msg && err_cap > 0U) out_err_msg[0] = '\0';

    if (!client_id || !client_id[0] || !client_secret || !client_secret[0]) {
        dt_utf8_copy_safe(out_err_msg, err_cap, "未配置钉钉 ClientId 或 ClientSecret");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "appKey", client_id);
    cJSON_AddStringToObject(req, "appSecret", client_secret);
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    char *resp = NULL;
    int status = 0;
    esp_err_t herr = dt_http_post_json(
        "https://api.dingtalk.com/v1.0/oauth2/accessToken",
        NULL, body, 12000, &resp, &status
    );
    cJSON_free(body);

    if (herr != ESP_OK) {
        free(resp);
        dt_utf8_copy_safe(out_err_msg, err_cap, "请求钉钉 accessToken 网络失败");
        return herr;
    }

    cJSON *root = resp ? cJSON_Parse(resp) : NULL;
    if (status < 200 || status >= 300 || !cJSON_IsObject(root)) {
        const cJSON *msg = root ? cJSON_GetObjectItemCaseSensitive(root, "message") : NULL;
        const cJSON *code = root ? cJSON_GetObjectItemCaseSensitive(root, "code") : NULL;
        if (cJSON_IsString(msg) && msg->valuestring && msg->valuestring[0]) {
            dt_utf8_copy_safe(out_err_msg, err_cap, msg->valuestring);
        } else if (cJSON_IsString(code) && code->valuestring && code->valuestring[0]) {
            dt_utf8_copy_safe(out_err_msg, err_cap, code->valuestring);
        } else {
            snprintf(out_err_msg, err_cap, "钉钉鉴权失败 (HTTP %d)", status);
        }
        cJSON_Delete(root);
        free(resp);
        return ESP_FAIL;
    }

    const cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "accessToken");
    const cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expireIn");
    if (!cJSON_IsString(tok) || !tok->valuestring || !tok->valuestring[0]) {
        cJSON_Delete(root);
        free(resp);
        dt_utf8_copy_safe(out_err_msg, err_cap, "钉钉响应缺少 accessToken");
        return ESP_FAIL;
    }

    dt_utf8_copy_safe(out_token, tok_cap, tok->valuestring);
    if (out_expire_sec && cJSON_IsNumber(exp) && exp->valueint > 0) {
        *out_expire_sec = exp->valueint;
    }
    cJSON_Delete(root);
    free(resp);
    return ESP_OK;
}

static esp_err_t dt_get_cached_token(
    const char *client_id,
    const char *client_secret,
    char *out_token,
    size_t tok_cap
)
{
    if (!client_id || !client_id[0] || !client_secret || !client_secret[0] || !out_token || tok_cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    int64_t now = dt_now_ms();
    dt_lock();
    if (s_token[0] && strcmp(s_token_cid, client_id) == 0 && now < s_token_expire_ms) {
        dt_utf8_copy_safe(out_token, tok_cap, s_token);
        dt_unlock();
        return ESP_OK;
    }
    dt_unlock();

    char fresh_tok[256] = {0};
    int expire_sec = 7200;
    esp_err_t err = dt_request_new_token(client_id, client_secret, fresh_tok, sizeof(fresh_tok),
                                         &expire_sec, NULL, 0U);
    if (err != ESP_OK) {
        return err;
    }

    int64_t ttl_sec = (expire_sec > 600) ? (int64_t)(expire_sec - 600) : (int64_t)expire_sec;
    int64_t ttl_ms = ttl_sec * 1000LL;
    if (ttl_ms > DT_TOKEN_CACHE_MAX_MS) {
        ttl_ms = DT_TOKEN_CACHE_MAX_MS;
    }

    int64_t saved_now = dt_now_ms();
    dt_lock();
    dt_utf8_copy_safe(s_token, sizeof(s_token), fresh_tok);
    dt_utf8_copy_safe(s_token_cid, sizeof(s_token_cid), client_id);
    s_token_expire_ms = saved_now + ttl_ms;
    dt_unlock();

    dt_utf8_copy_safe(out_token, tok_cap, fresh_tok);
    return ESP_OK;
}

esp_err_t yami_dingtalk_test_token(const char *client_id, const char *client_secret, char *out_msg, size_t cap)
{
    if (!out_msg || cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    out_msg[0] = '\0';
    char tok[256] = {0};
    char err_msg[192] = {0};
    esp_err_t err = dt_request_new_token(client_id, client_secret, tok, sizeof(tok),
                                         NULL, err_msg, sizeof(err_msg));
    if (err == ESP_OK) {
        dt_utf8_copy_safe(out_msg, cap, "钉钉凭证有效，accessToken 获取成功");
        return ESP_OK;
    }
    dt_utf8_copy_safe(out_msg, cap, err_msg[0] ? err_msg : "钉钉凭证校验失败");
    return err;
}

static esp_err_t dt_send_webhook_markdown(const char *webhook_url, const char *title, const char *md, const char *at_staff_id)
{
    if (!webhook_url || !webhook_url[0] || !md) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "msgtype", "markdown");
    cJSON *mobj = cJSON_CreateObject();
    cJSON_AddStringToObject(mobj, "title", (title && title[0]) ? title : "芽米伴学");
    cJSON_AddStringToObject(mobj, "text", md);
    cJSON_AddItemToObject(root, "markdown", mobj);
    if (at_staff_id && at_staff_id[0]) {
        cJSON *at = cJSON_CreateObject();
        cJSON *uids = cJSON_AddArrayToObject(at, "atUserIds");
        cJSON_AddItemToArray(uids, cJSON_CreateString(at_staff_id));
        cJSON_AddItemToObject(root, "at", at);
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    char *resp = NULL;
    int status = 0;
    esp_err_t err = dt_http_post_json(webhook_url, NULL, body, 12000, &resp, &status);
    cJSON_free(body);
    free(resp);

    if (err == ESP_OK && status >= 200 && status < 300) {
        return ESP_OK;
    }

    /* Fallback to plain text message if markdown payload failed */
    cJSON *troot = cJSON_CreateObject();
    cJSON_AddStringToObject(troot, "msgtype", "text");
    cJSON *tobj = cJSON_CreateObject();
    cJSON_AddStringToObject(tobj, "content", md);
    cJSON_AddItemToObject(troot, "text", tobj);
    char *tbody = cJSON_PrintUnformatted(troot);
    cJSON_Delete(troot);
    if (!tbody) {
        return ESP_ERR_NO_MEM;
    }

    resp = NULL;
    status = 0;
    err = dt_http_post_json(webhook_url, NULL, tbody, 12000, &resp, &status);
    cJSON_free(tbody);
    free(resp);
    return (err == ESP_OK && status >= 200 && status < 300) ? ESP_OK : ((err != ESP_OK) ? err : ESP_FAIL);
}

esp_err_t yami_dingtalk_push_alert(const char *title, const char *text)
{
    if (!title || !title[0] || !text || !text[0]) {
        return ESP_ERR_INVALID_ARG;
    }

    dt_lock();
    yami_config_t *cfg_copy = (yami_config_t *)dt_psram_malloc(sizeof(yami_config_t));
    if (cfg_copy) {
        *cfg_copy = s_cfg;
    }
    bool has_cfg = s_has_cfg;
    char *cached_wh = (char *)dt_psram_malloc(512U);
    if (cached_wh) {
        dt_utf8_copy_safe(cached_wh, 512U, s_last_webhook);
    }
    int64_t cached_wh_ms = s_last_webhook_ms;
    dt_unlock();

    if (!cfg_copy || !cached_wh) {
        free(cfg_copy);
        free(cached_wh);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t batch_err = ESP_ERR_NOT_FOUND;
    if (has_cfg && cfg_copy->dt_client_id[0] && cfg_copy->dt_client_secret[0] && cfg_copy->dt_guardian_ids[0]) {
        cJSON *uids = cJSON_CreateArray();
        const char *p = cfg_copy->dt_guardian_ids;
        while (*p) {
            while (*p && (*p == ',' || *p == ';' || isspace((unsigned char)*p))) p++;
            if (!*p) break;
            const char *st = p;
            while (*p && *p != ',' && *p != ';' && !isspace((unsigned char)*p)) p++;
            size_t tlen = (size_t)(p - st);
            if (tlen > 0U && tlen < 128U) {
                char uid[128];
                memcpy(uid, st, tlen);
                uid[tlen] = '\0';
                cJSON_AddItemToArray(uids, cJSON_CreateString(uid));
            }
        }

        if (cJSON_GetArraySize(uids) > 0) {
            cJSON *param_obj = cJSON_CreateObject();
            cJSON_AddStringToObject(param_obj, "title", title);
            cJSON_AddStringToObject(param_obj, "text", text);
            char *param_str = cJSON_PrintUnformatted(param_obj);
            cJSON_Delete(param_obj);

            cJSON *req = cJSON_CreateObject();
            cJSON_AddStringToObject(req, "robotCode", cfg_copy->dt_client_id);
            cJSON_AddItemToObject(req, "userIds", uids);
            cJSON_AddStringToObject(req, "msgKey", "sampleMarkdown");
            cJSON_AddStringToObject(req, "msgParam", param_str ? param_str : "{}");
            cJSON_free(param_str);

            char *body = cJSON_PrintUnformatted(req);
            cJSON_Delete(req);
            if (!body) {
                free(cfg_copy);
                free(cached_wh);
                return ESP_ERR_NO_MEM;
            }

            batch_err = ESP_FAIL;
            for (int attempt = 0; attempt < 2; attempt++) {
                char tok[256] = {0};
                if (dt_get_cached_token(cfg_copy->dt_client_id, cfg_copy->dt_client_secret, tok, sizeof(tok)) != ESP_OK) {
                    break;
                }
                char *resp = NULL;
                int status = 0;
                esp_err_t err = dt_http_post_json(
                    "https://api.dingtalk.com/v1.0/robot/oToMessages/batchSend",
                    tok, body, 12000, &resp, &status
                );
                free(resp);
                if (err == ESP_OK && status >= 200 && status < 300) {
                    batch_err = ESP_OK;
                    break;
                }
                if (status == 401 && attempt == 0) {
                    dt_invalidate_token();
                    continue;
                }
                break;
            }
            cJSON_free(body);
            if (batch_err == ESP_OK) {
                free(cfg_copy);
                free(cached_wh);
                return ESP_OK;
            }
        } else {
            cJSON_Delete(uids);
        }
    }

    /* Fallback: unexpired (<= 3600s) cached sessionWebhook */
    int64_t now = dt_now_ms();
    esp_err_t wh_err = batch_err;
    if (cached_wh[0] && cached_wh_ms >= 0 && (now - cached_wh_ms) <= DT_WEBHOOK_MAX_AGE_MS) {
        wh_err = dt_send_webhook_markdown(cached_wh, title, text, NULL);
    }
    free(cfg_copy);
    free(cached_wh);
    return wh_err;
}

/* ---------------- File Download URL & Media Upload ---------------- */

static esp_err_t dt_get_download_url(
    const yami_config_t *cfg,
    const char *download_code,
    const char *robot_code,
    char *out_url,
    size_t url_cap
)
{
    if (!cfg || !download_code || !download_code[0] || !out_url || url_cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    out_url[0] = '\0';

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "downloadCode", download_code);
    cJSON_AddStringToObject(req, "robotCode", (robot_code && robot_code[0]) ? robot_code : cfg->dt_client_id);
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t final_err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        char tok[256] = {0};
        esp_err_t terr = dt_get_cached_token(cfg->dt_client_id, cfg->dt_client_secret, tok, sizeof(tok));
        if (terr != ESP_OK) {
            final_err = terr;
            break;
        }
        char *resp = NULL;
        int status = 0;
        esp_err_t err = dt_http_post_json(
            "https://api.dingtalk.com/v1.0/robot/messageFiles/download",
            tok, body, 15000, &resp, &status
        );
        if (err == ESP_OK && status == 401 && attempt == 0) {
            free(resp);
            dt_invalidate_token();
            continue;
        }
        if (err == ESP_OK && status >= 200 && status < 300 && resp) {
            cJSON *root = cJSON_Parse(resp);
            const cJSON *dl = root ? cJSON_GetObjectItemCaseSensitive(root, "downloadUrl") : NULL;
            if (cJSON_IsString(dl) && dl->valuestring && dl->valuestring[0]) {
                dt_utf8_copy_safe(out_url, url_cap, dl->valuestring);
                final_err = ESP_OK;
            }
            cJSON_Delete(root);
        }
        free(resp);
        break;
    }
    cJSON_free(body);
    return final_err;
}

static esp_err_t dt_upload_media_jpeg(
    const yami_config_t *cfg,
    const uint8_t *jpeg,
    size_t jpeg_len,
    char *out_media_id,
    size_t mid_cap
)
{
    if (!cfg || !jpeg || jpeg_len == 0U || !out_media_id || mid_cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    out_media_id[0] = '\0';

    esp_err_t final_err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        char tok[256] = {0};
        esp_err_t terr = dt_get_cached_token(cfg->dt_client_id, cfg->dt_client_secret, tok, sizeof(tok));
        if (terr != ESP_OK) {
            return terr;
        }

        char enc_tok[384] = {0};
        dt_url_encode(tok, enc_tok, sizeof(enc_tok));
        char url[512];
        snprintf(url, sizeof(url), "https://oapi.dingtalk.com/media/upload?access_token=%s&type=image", enc_tok);

        const char *boundary = "----YamiDeskBoundary7f9a2c";
        char head[256];
        int hlen = snprintf(
            head, sizeof(head),
            "--%s\r\n"
            "Content-Disposition: form-data; name=\"media\"; filename=\"desk_check.jpg\"\r\n"
            "Content-Type: image/jpeg\r\n\r\n",
            boundary
        );
        char tail[64];
        int tlen = snprintf(tail, sizeof(tail), "\r\n--%s--\r\n", boundary);
        if (hlen <= 0 || tlen <= 0) {
            return ESP_FAIL;
        }

        size_t total_len = (size_t)hlen + jpeg_len + (size_t)tlen;
        uint8_t *mp_body = (uint8_t *)dt_psram_malloc(total_len);
        if (!mp_body) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(mp_body, head, (size_t)hlen);
        memcpy(mp_body + hlen, jpeg, jpeg_len);
        memcpy(mp_body + hlen + jpeg_len, tail, (size_t)tlen);

        char ct_hdr[96];
        snprintf(ct_hdr, sizeof(ct_hdr), "multipart/form-data; boundary=%s", boundary);

        char *resp = NULL;
        int status = 0;
        esp_err_t err = dt_http_post(url, ct_hdr, NULL, mp_body, total_len, 15000, &resp, &status);
        free(mp_body);

        if (err == ESP_OK && status == 401 && attempt == 0) {
            free(resp);
            dt_invalidate_token();
            continue;
        }
        if (err == ESP_OK && status >= 200 && status < 300 && resp) {
            cJSON *root = cJSON_Parse(resp);
            const cJSON *mid = root ? cJSON_GetObjectItemCaseSensitive(root, "media_id") : NULL;
            const cJSON *errcode = root ? cJSON_GetObjectItemCaseSensitive(root, "errcode") : NULL;
            if (cJSON_IsString(mid) && mid->valuestring && mid->valuestring[0]) {
                dt_utf8_copy_safe(out_media_id, mid_cap, mid->valuestring);
                final_err = ESP_OK;
            } else if (cJSON_IsNumber(errcode) && (errcode->valueint == 40014 || errcode->valueint == 41001) && attempt == 0) {
                cJSON_Delete(root);
                free(resp);
                dt_invalidate_token();
                continue;
            }
            cJSON_Delete(root);
        }
        free(resp);
        break;
    }
    return final_err;
}

/* ---------------- Device Side-Effect Adapters ---------------- */

static void dt_get_lan_ip(char *out_ip, size_t cap)
{
    if (!out_ip || cap == 0U) {
        return;
    }
    out_ip[0] = '\0';
#ifndef YAMI_HOST_TEST
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0) {
            snprintf(out_ip, cap, IPSTR, IP2STR(&info.ip));
        }
    }
#endif
}

static esp_err_t dt_speak_text(const char *text)
{
#ifdef YAMI_HOST_TEST
    if (s_host_speak_fn) {
        return s_host_speak_fn(text, s_host_speak_ctx);
    }
    return ESP_OK;
#else
    return yami_audio_speak_text(text);
#endif
}

static esp_err_t dt_capture_jpeg(uint8_t **out_jpeg, size_t *out_size)
{
#ifdef YAMI_HOST_TEST
    if (s_host_camera_fn) {
        return s_host_camera_fn(out_jpeg, out_size, s_host_camera_ctx);
    }
    return ESP_FAIL;
#else
    return yami_camera_capture_jpeg(out_jpeg, out_size);
#endif
}

static esp_err_t dt_run_ai_turn(
    const yami_config_t *cfg,
    const char *user_text,
    const char *image_download_url,
    char *out_reply_md,
    size_t md_cap,
    bool *out_wants_desk_check
)
{
#ifdef YAMI_HOST_TEST
    if (s_host_ai_fn) {
        return s_host_ai_fn(cfg, user_text, image_download_url, out_reply_md, md_cap, out_wants_desk_check, s_host_ai_ctx);
    }
    (void)cfg;
    (void)user_text;
    (void)image_download_url;
    if (out_wants_desk_check) *out_wants_desk_check = false;
    dt_utf8_copy_safe(out_reply_md, md_cap, "未配置 AI 处理模块。");
    return ESP_FAIL;
#else
    return yami_cloud_ai_dingtalk_turn(cfg, user_text, image_download_url, out_reply_md, md_cap, out_wants_desk_check);
#endif
}

/* ---------------- WebSocket Adapter & Gateway Open ---------------- */

typedef struct {
#ifdef YAMI_HOST_TEST
    bool open;
#else
    yami_ws_t ws;
#endif
} dt_ws_handle_t;

static int dt_ws_connect_url(dt_ws_handle_t *h, const char *url, int timeout_ms)
{
#ifdef YAMI_HOST_TEST
    if (!h || !s_host_ws_connect_fn) {
        return -1;
    }
    int rc = s_host_ws_connect_fn(url, timeout_ms, s_host_ws_ctx);
    h->open = (rc == 0);
    return rc;
#else
    return yami_ws_connect_url(&h->ws, url, NULL, timeout_ms);
#endif
}

static int dt_ws_send_text(dt_ws_handle_t *h, const char *text)
{
#ifdef YAMI_HOST_TEST
    if (!h || !h->open || !s_host_ws_send_fn) {
        return -1;
    }
    return s_host_ws_send_fn(text, s_host_ws_ctx);
#else
    return yami_ws_send_text(&h->ws, text);
#endif
}

static int dt_ws_recv_frame(dt_ws_handle_t *h, uint8_t *opcode, uint8_t *buf, size_t cap, size_t *out_len, int timeout_ms)
{
#ifdef YAMI_HOST_TEST
    if (!h || !h->open || !s_host_ws_recv_fn) {
        return -1;
    }
    return s_host_ws_recv_fn(opcode, buf, cap, out_len, timeout_ms, s_host_ws_ctx);
#else
    return yami_ws_recv_frame(&h->ws, opcode, buf, cap, out_len, timeout_ms);
#endif
}

static void dt_ws_close(dt_ws_handle_t *h)
{
    if (!h) {
        return;
    }
#ifdef YAMI_HOST_TEST
    if (h->open && s_host_ws_close_fn) {
        s_host_ws_close_fn(s_host_ws_ctx);
    }
    h->open = false;
#else
    yami_ws_close(&h->ws);
#endif
}

static esp_err_t dt_gateway_open_url(const yami_config_t *cfg, char *out_ws_url, size_t url_cap)
{
    if (!cfg || !cfg->dt_client_id[0] || !cfg->dt_client_secret[0] || !out_ws_url || url_cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    out_ws_url[0] = '\0';

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "clientId", cfg->dt_client_id);
    cJSON_AddStringToObject(req, "clientSecret", cfg->dt_client_secret);
    cJSON *subs = cJSON_AddArrayToObject(req, "subscriptions");
    cJSON *sub = cJSON_CreateObject();
    cJSON_AddStringToObject(sub, "type", "CALLBACK");
    cJSON_AddStringToObject(sub, "topic", "/v1.0/im/bot/messages/get");
    cJSON_AddItemToArray(subs, sub);

    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    char *resp = NULL;
    int status = 0;
    esp_err_t err = dt_http_post_json(
        "https://api.dingtalk.com/v1.0/gateway/connections/open",
        NULL, body, 12000, &resp, &status
    );
    cJSON_free(body);

    if (err != ESP_OK || status < 200 || status >= 300 || !resp) {
        free(resp);
        return (err != ESP_OK) ? err : ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    const cJSON *ep = cJSON_GetObjectItemCaseSensitive(root, "endpoint");
    const cJSON *tk = cJSON_GetObjectItemCaseSensitive(root, "ticket");
    if (!cJSON_IsString(ep) || !ep->valuestring || !ep->valuestring[0] ||
        !cJSON_IsString(tk) || !tk->valuestring || !tk->valuestring[0]) {
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    char *enc_ticket = (char *)dt_psram_malloc(1024U);
    if (!enc_ticket) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    dt_url_encode(tk->valuestring, enc_ticket, 1024U);
    char sep = (strchr(ep->valuestring, '?') != NULL) ? '&' : '?';
    int n = snprintf(out_ws_url, url_cap, "%s%cticket=%s", ep->valuestring, sep, enc_ticket);
    free(enc_ticket);
    cJSON_Delete(root);

    if (n <= 0 || (size_t)n >= url_cap) {
        out_ws_url[0] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

/* ---------------- Work Queue & Per-Generation Lifecycle Helpers ---------------- */

static bool dt_queue_push_ctx(yami_dt_run_ctx_t *ctx, yami_dt_work_item_t *item)
{
    if (!ctx || !item) {
        return false;
    }
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&ctx->q_mutex);
    if (ctx->q_count >= DT_WORK_QUEUE_LEN) {
        pthread_mutex_unlock(&ctx->q_mutex);
        return false;
    }
    size_t idx = (ctx->q_head + ctx->q_count) % DT_WORK_QUEUE_LEN;
    ctx->q_items[idx] = item;
    ctx->q_count++;
    pthread_cond_signal(&ctx->q_cond);
    pthread_mutex_unlock(&ctx->q_mutex);
    return true;
#else
    if (!ctx->work_queue) {
        return false;
    }
    return (xQueueSend(ctx->work_queue, &item, 0) == pdTRUE);
#endif
}

static yami_dt_work_item_t *dt_queue_pop_ctx(yami_dt_run_ctx_t *ctx, int timeout_ms)
{
    if (!ctx) {
        return NULL;
    }
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&ctx->q_mutex);
    if (ctx->q_count == 0U && timeout_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&ctx->q_cond, &ctx->q_mutex, &ts);
    }
    yami_dt_work_item_t *out = NULL;
    if (ctx->q_count > 0U) {
        out = ctx->q_items[ctx->q_head];
        ctx->q_items[ctx->q_head] = NULL;
        ctx->q_head = (ctx->q_head + 1U) % DT_WORK_QUEUE_LEN;
        ctx->q_count--;
    }
    pthread_mutex_unlock(&ctx->q_mutex);
    return out;
#else
    if (!ctx->work_queue) {
        return NULL;
    }
    yami_dt_work_item_t *out = NULL;
    if (xQueueReceive(ctx->work_queue, &out, pdMS_TO_TICKS((uint32_t)timeout_ms)) == pdTRUE) {
        return out;
    }
    return NULL;
#endif
}

static void dt_queue_wake_ctx(yami_dt_run_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&ctx->q_mutex);
    pthread_cond_broadcast(&ctx->q_cond);
    pthread_mutex_unlock(&ctx->q_mutex);
#endif
}

static void dt_queue_drain_ctx(yami_dt_run_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    for (;;) {
        yami_dt_work_item_t *it = dt_queue_pop_ctx(ctx, 0);
        if (!it) {
            break;
        }
        free(it);
    }
}

static bool dt_ctx_should_stop(yami_dt_run_ctx_t *ctx)
{
    if (!ctx) {
        return true;
    }
    dt_lock();
    bool stop = ctx->stop_requested;
    dt_unlock();
    return stop;
}

static void dt_ctx_destroy(yami_dt_run_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    dt_queue_drain_ctx(ctx);
#ifdef YAMI_HOST_TEST
    pthread_cond_destroy(&ctx->q_cond);
    pthread_mutex_destroy(&ctx->q_mutex);
#else
    if (ctx->work_queue) {
        vQueueDelete(ctx->work_queue);
        ctx->work_queue = NULL;
    }
#endif
    free(ctx);

    dt_lock();
    if (s_live_ctx_count > 0) {
        s_live_ctx_count--;
    }
#ifdef YAMI_HOST_TEST
    pthread_cond_broadcast(&s_lifecycle_cond);
#endif
    dt_unlock();
}

static void dt_ctx_release(yami_dt_run_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    bool destroy = false;
    dt_lock();
    if (ctx->refcount > 0) {
        ctx->refcount--;
    }
    if (ctx->refcount == 0) {
        destroy = true;
    }
#ifdef YAMI_HOST_TEST
    pthread_cond_broadcast(&s_lifecycle_cond);
#endif
    dt_unlock();
    if (destroy) {
        dt_ctx_destroy(ctx);
    }
}

/* ---------------- Worker Processing & Tasks ---------------- */

static void dt_process_work_item(yami_dt_run_ctx_t *ctx, yami_dt_work_item_t *item)
{
    if (!ctx || !item) {
        free(item);
        return;
    }

    const yami_config_t *cfg_ref = &ctx->cfg;
    char *title = (char *)dt_psram_calloc(1U, 128U);
    char *reply_md = (char *)dt_psram_calloc(1U, 4096U);
    char *say_text = (char *)dt_psram_calloc(1U, 512U);
    char *dl_url = (char *)dt_psram_calloc(1U, 1024U);
    if (!title || !reply_md || !say_text || !dl_url) {
        free(title);
        free(reply_md);
        free(say_text);
        free(dl_url);
        free(item);
        return;
    }

    dt_utf8_copy_safe(title, 128U, "芽米回复");
    bool wants_desk = false;
    bool handled_slash = false;

    char lan_ip[48] = {0};
    dt_get_lan_ip(lan_ip, sizeof(lan_ip));

    if (!item->msg.has_image && item->msg.text[0] != '\0') {
        handled_slash = yami_dingtalk_try_slash_cmd(
            cfg_ref,
            item->msg.text,
            item->effective_sender,
            lan_ip,
            title, 128U,
            reply_md, 4096U,
            &wants_desk,
            say_text, 512U
        );
    }

    if (handled_slash) {
        if (say_text[0] != '\0' && !dt_ctx_should_stop(ctx)) {
            esp_err_t serr = dt_speak_text(say_text);
            if (serr != ESP_OK) {
                size_t cur = strlen(reply_md);
                if (cur + 96U < 4096U) {
                    snprintf(reply_md + cur, 4096U - cur,
                             "\n\n> 设备语音播报未完成，请检查腾讯云凭证或网络对时。");
                }
            }
        }
    } else if (!item->msg.has_image && item->msg.text[0] == '\0') {
        dt_utf8_copy_safe(title, 128U, "暂不支持该消息类型");
        dt_utf8_copy_safe(
            reply_md, 4096U,
            "芽米目前仅支持**文字**、**图片**或**图文消息**，暂不支持语音条、视频或文件消息，请发送文字或截图后再试。"
        );
    } else {
        bool image_ready = true;
        if (item->msg.has_image) {
            esp_err_t derr = dt_get_download_url(
                cfg_ref, item->msg.download_code, item->msg.robot_code, dl_url, 1024U
            );
            if (derr != ESP_OK || !dl_url[0]) {
                image_ready = false;
                dt_utf8_copy_safe(reply_md, 4096U,
                                  "获取钉钉图片下载链接失败，请确认机器人文件权限后重试。");
            }
        }

        if (image_ready) {
            esp_err_t aerr = dt_run_ai_turn(
                cfg_ref,
                item->msg.text,
                dl_url[0] ? dl_url : NULL,
                reply_md,
                4096U,
                &wants_desk
            );
            if (aerr != ESP_OK && reply_md[0] == '\0') {
                dt_utf8_copy_safe(reply_md, 4096U,
                                  "芽米暂时无法处理这条消息，请检查大模型配置或网络后重试。");
            }
        }
    }

    if (wants_desk && cfg_ref->desk_chk_ok && !dt_ctx_should_stop(ctx)) {
        uint8_t *jpeg = NULL;
        size_t jpeg_len = 0U;
        esp_err_t cerr = dt_capture_jpeg(&jpeg, &jpeg_len);
        if (cerr == ESP_OK && jpeg && jpeg_len > 0U) {
            char media_id[192] = {0};
            esp_err_t uerr = dt_upload_media_jpeg(cfg_ref, jpeg, jpeg_len, media_id, sizeof(media_id));
            free(jpeg);
            jpeg = NULL;
            if (uerr == ESP_OK && media_id[0]) {
                char *tmp_md = (char *)dt_psram_malloc(4096U);
                if (tmp_md) {
                    snprintf(tmp_md, 4096U, "![书桌现场照片](%.191s)\n\n", media_id);
                    size_t prefix_len = strlen(tmp_md);
                    if (prefix_len + 1U < 4096U) {
                        dt_utf8_copy_safe(tmp_md + prefix_len, 4096U - prefix_len, reply_md);
                    }
                    dt_utf8_copy_safe(reply_md, 4096U, tmp_md);
                    free(tmp_md);
                }
            } else {
                size_t cur = strlen(reply_md);
                if (cur + 96U < 4096U) {
                    snprintf(reply_md + cur, 4096U - cur,
                             "\n\n> 图片上传钉钉失败，已仅发送文字反馈。");
                }
            }
        } else {
            free(jpeg);
            if (handled_slash) {
                dt_utf8_copy_safe(reply_md, 4096U,
                                  "抓拍书桌画面失败，请确认 CameraBoard 摄像头模块已插紧且处于空闲状态。");
            } else {
                size_t cur = strlen(reply_md);
                if (cur + 96U < 4096U) {
                    snprintf(reply_md + cur, 4096U - cur,
                             "\n\n> 书桌抓拍未成功，请确认摄像头模块已插紧。");
                }
            }
        }
    } else if (wants_desk && !cfg_ref->desk_chk_ok && !handled_slash && !dt_ctx_should_stop(ctx)) {
        static const char k_desk_perm_notice[] =
            "\n\n> 当前未开启书桌抓拍权限，本次仅发送文字反馈。";
        size_t cur = strlen(reply_md);
        if (cur + sizeof(k_desk_perm_notice) <= 4096U) {
            memcpy(reply_md + cur, k_desk_perm_notice, sizeof(k_desk_perm_notice));
        }
    }

    if (item->append_id_hint && item->effective_sender[0]) {
        bool emit_hint = false;
        dt_lock();
        if (!ctx->id_hint_sent) {
            ctx->id_hint_sent = true;
            emit_hint = true;
        }
        dt_unlock();
        if (emit_hint) {
            size_t cur = strlen(reply_md);
            if (cur + 220U < 4096U) {
                snprintf(
                    reply_md + cur, 4096U - cur,
                    "\n\n---\n> 提示：当前未配置守护家长白名单，您的发送者 ID 为 `%s`，可复制到设备管理页锁定白名单。",
                    item->effective_sender
                );
            }
        }
    }

    if (item->msg.session_webhook[0]) {
        (void)dt_send_webhook_markdown(
            item->msg.session_webhook, title, reply_md,
            item->msg.sender_staff_id[0] ? item->msg.sender_staff_id : NULL
        );
    }

    free(title);
    free(reply_md);
    free(say_text);
    free(dl_url);
    free(item);
}

static void dt_worker_loop(yami_dt_run_ctx_t *ctx)
{
    while (!dt_ctx_should_stop(ctx)) {
        yami_dt_work_item_t *item = dt_queue_pop_ctx(ctx, 200);
        if (item) {
            dt_process_work_item(ctx, item);
        }
    }
    dt_queue_drain_ctx(ctx);
}

static void dt_rx_loop(yami_dt_run_ctx_t *ctx)
{
    uint8_t *rx_buf = (uint8_t *)dt_psram_malloc(DT_WS_RX_BUF_CAP);
    char *data_json = (char *)dt_psram_malloc(DT_FRAME_DATA_CAP);
    char *reply_buf = (char *)dt_psram_malloc(4096U);
    char *ws_url = (char *)dt_psram_malloc(2048U);
    dt_ws_handle_t *ws = (dt_ws_handle_t *)dt_psram_calloc(1U, sizeof(dt_ws_handle_t));

    if (!ctx || !rx_buf || !data_json || !reply_buf || !ws_url || !ws) {
        free(rx_buf);
        free(data_json);
        free(reply_buf);
        free(ws_url);
        free(ws);
        return;
    }

    int backoff_ms = DT_BACKOFF_MIN_MS;
    const yami_config_t *cfg_ref = &ctx->cfg;

    while (!dt_ctx_should_stop(ctx)) {
        if (!cfg_ref->dt_enabled || !cfg_ref->dt_client_id[0] || !cfg_ref->dt_client_secret[0]) {
            dt_sleep_ms(500);
            continue;
        }

        /* Ensure previous generation's Stream WS is closed before opening a new one (max TLS <= 2) */
        while (!dt_ctx_should_stop(ctx)) {
            dt_lock();
            bool busy = s_ws_active;
            if (!busy && !ctx->stop_requested) {
                s_ws_active = true;
                dt_unlock();
                break;
            }
            dt_unlock();
            dt_sleep_ms(20);
        }
        if (dt_ctx_should_stop(ctx)) {
            break;
        }

        if (dt_gateway_open_url(cfg_ref, ws_url, 2048U) != ESP_OK ||
            dt_ws_connect_url(ws, ws_url, 10000) != 0) {
            dt_lock();
            s_ws_active = false;
            ctx->connected = false;
            dt_unlock();
            for (int elapsed = 0; elapsed < backoff_ms && !dt_ctx_should_stop(ctx); elapsed += 200) {
                dt_sleep_ms(200);
            }
            backoff_ms *= 2;
            if (backoff_ms > DT_BACKOFF_MAX_MS) {
                backoff_ms = DT_BACKOFF_MAX_MS;
            }
            continue;
        }

        dt_lock();
        if (!ctx->stop_requested) {
            ctx->connected = true;
        }
        dt_unlock();
        backoff_ms = DT_BACKOFF_MIN_MS;

        while (!dt_ctx_should_stop(ctx)) {
            uint8_t opcode = 0U;
            size_t rx_len = 0U;
            int rrc = dt_ws_recv_frame(ws, &opcode, rx_buf, DT_WS_RX_BUF_CAP - 1U, &rx_len, 500);
            if (rrc == 0) {
                continue;
            }
            if (rrc < 0 || opcode == YAMI_WS_OP_CLOSE) {
                break;
            }
            if (opcode != YAMI_WS_OP_TEXT || rx_len == 0U) {
                continue;
            }
            rx_buf[rx_len] = '\0';

            yami_dt_frame_type_t ftype = YAMI_DT_FRAME_UNKNOWN;
            char topic[96] = {0};
            char mid[128] = {0};
            if (!yami_dingtalk_parse_frame(
                    (const char *)rx_buf, &ftype,
                    topic, sizeof(topic), mid, sizeof(mid),
                    data_json, DT_FRAME_DATA_CAP)) {
                continue;
            }

            if (ftype == YAMI_DT_FRAME_SYSTEM_PING) {
                if (yami_dingtalk_build_pong(mid, data_json, reply_buf, 4096U)) {
                    if (dt_ws_send_text(ws, reply_buf) != 0) {
                        break;
                    }
                }
                continue;
            }

            if (ftype == YAMI_DT_FRAME_SYSTEM_DISCONNECT) {
                break;
            }

            if (ftype == YAMI_DT_FRAME_CALLBACK) {
                /* Immediate ACK before queuing to prevent DingTalk gateway timeout retries */
                if (yami_dingtalk_build_ack(mid, reply_buf, 4096U)) {
                    if (dt_ws_send_text(ws, reply_buf) != 0) {
                        break;
                    }
                }

                yami_dt_work_item_t *item = (yami_dt_work_item_t *)dt_psram_calloc(1U, sizeof(yami_dt_work_item_t));
                if (!item) {
                    continue;
                }
                if (!yami_dingtalk_extract_message(data_json, cfg_ref->dt_client_id, &item->msg)) {
                    free(item);
                    continue;
                }

                /* Auth BEFORE dedup so unauthorized group messages cannot evict valid IDs from the 16-entry ring */
                if (!yami_dingtalk_check_auth(
                        cfg_ref->dt_guardian_ids,
                        item->msg.sender_id,
                        item->msg.sender_staff_id,
                        item->msg.conversation_type,
                        item->effective_sender,
                        sizeof(item->effective_sender),
                        &item->append_id_hint)) {
#ifndef YAMI_HOST_TEST
                    ESP_LOGW(TAG, "Ignored unauthorized DingTalk message sender=%s conv_type=%s",
                             item->effective_sender, item->msg.conversation_type);
#endif
                    free(item);
                    continue;
                }

                bool is_dup = false;
                dt_lock();
                is_dup = yami_dingtalk_dedup_seen_or_add(&s_dedup, item->msg.msg_id);
                dt_unlock();
                if (is_dup) {
                    free(item);
                    continue;
                }

                if (item->msg.session_webhook[0]) {
                    int64_t wh_now = dt_now_ms();
                    dt_lock();
                    dt_utf8_copy_safe(s_last_webhook, sizeof(s_last_webhook), item->msg.session_webhook);
                    s_last_webhook_ms = wh_now;
                    dt_unlock();
                }

                if (!dt_queue_push_ctx(ctx, item)) {
                    free(item);
                }
            }
        }

        dt_lock();
        ctx->connected = false;
        dt_unlock();
        dt_ws_close(ws);
        dt_lock();
        s_ws_active = false;
        dt_unlock();

        if (!dt_ctx_should_stop(ctx)) {
            for (int elapsed = 0; elapsed < backoff_ms && !dt_ctx_should_stop(ctx); elapsed += 200) {
                dt_sleep_ms(200);
            }
            backoff_ms *= 2;
            if (backoff_ms > DT_BACKOFF_MAX_MS) {
                backoff_ms = DT_BACKOFF_MAX_MS;
            }
        }
    }

    free(rx_buf);
    free(data_json);
    free(reply_buf);
    free(ws_url);
    free(ws);
}

#ifdef YAMI_HOST_TEST
static void *host_rx_entry(void *arg)
{
    yami_dt_run_ctx_t *ctx = (yami_dt_run_ctx_t *)arg;
    dt_rx_loop(ctx);
    dt_lock();
    ctx->rx_exited = true;
    dt_unlock();
    dt_ctx_release(ctx);
    return NULL;
}

static void *host_worker_entry(void *arg)
{
    yami_dt_run_ctx_t *ctx = (yami_dt_run_ctx_t *)arg;
    dt_worker_loop(ctx);
    dt_lock();
    ctx->worker_exited = true;
    dt_unlock();
    dt_ctx_release(ctx);
    return NULL;
}
#else
static void target_rx_entry(void *arg)
{
    yami_dt_run_ctx_t *ctx = (yami_dt_run_ctx_t *)arg;
    dt_rx_loop(ctx);
    dt_lock();
    ctx->rx_exited = true;
    dt_unlock();
    dt_ctx_release(ctx);
    vTaskDelete(NULL);
}

static void target_worker_entry(void *arg)
{
    yami_dt_run_ctx_t *ctx = (yami_dt_run_ctx_t *)arg;
    dt_worker_loop(ctx);
    dt_lock();
    ctx->worker_exited = true;
    dt_unlock();
    dt_ctx_release(ctx);
    vTaskDelete(NULL);
}
#endif

esp_err_t yami_dingtalk_start(const yami_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!cfg->dt_enabled || !cfg->dt_client_id[0] || !cfg->dt_client_secret[0]) {
        return ESP_ERR_INVALID_STATE;
    }

    yami_dingtalk_stop();

    yami_dt_run_ctx_t *ctx = (yami_dt_run_ctx_t *)dt_psram_calloc(1U, sizeof(yami_dt_run_ctx_t));
    if (!ctx) {
        return ESP_ERR_NO_MEM;
    }
    ctx->cfg = *cfg;
    ctx->stop_requested = false;
    ctx->connected = false;
    ctx->id_hint_sent = false;
    ctx->rx_exited = false;
    ctx->worker_exited = false;
    ctx->refcount = 1; /* s_active_run reference */

#ifdef YAMI_HOST_TEST
    if (pthread_mutex_init(&ctx->q_mutex, NULL) != 0) {
        free(ctx);
        return ESP_ERR_NO_MEM;
    }
    if (pthread_cond_init(&ctx->q_cond, NULL) != 0) {
        pthread_mutex_destroy(&ctx->q_mutex);
        free(ctx);
        return ESP_ERR_NO_MEM;
    }
#else
    ctx->work_queue = xQueueCreate(DT_WORK_QUEUE_LEN, sizeof(yami_dt_work_item_t *));
    if (!ctx->work_queue) {
        free(ctx);
        return ESP_ERR_NO_MEM;
    }
#endif

    dt_lock();
    s_cfg = *cfg;
    s_has_cfg = true;
    ctx->gen_id = s_next_gen_id++;
    s_live_ctx_count++;
    s_active_run = ctx;
    ctx->refcount++; /* worker ref */
    dt_unlock();

#ifdef YAMI_HOST_TEST
    pthread_t wt;
    if (pthread_create(&wt, NULL, host_worker_entry, ctx) != 0) {
        dt_lock();
        if (s_active_run == ctx) s_active_run = NULL;
        ctx->stop_requested = true;
        ctx->refcount--; /* worker never started */
        dt_unlock();
        dt_ctx_release(ctx);
        return ESP_FAIL;
    }
    pthread_detach(wt);

    dt_lock();
    ctx->refcount++; /* rx ref */
    dt_unlock();

    pthread_t rt;
    if (pthread_create(&rt, NULL, host_rx_entry, ctx) != 0) {
        dt_lock();
        if (s_active_run == ctx) s_active_run = NULL;
        ctx->stop_requested = true;
        ctx->refcount--; /* rx never started */
        dt_unlock();
        dt_queue_wake_ctx(ctx);
        dt_ctx_release(ctx); /* worker drops the remaining ref on exit */
        return ESP_FAIL;
    }
    pthread_detach(rt);
    return ESP_OK;
#else
    if (xTaskCreatePinnedToCore(target_worker_entry, "yami_dt_worker",
                                DT_WORKER_STACK_BYTES, ctx, 4, NULL, tskNO_AFFINITY) != pdPASS) {
        dt_lock();
        if (s_active_run == ctx) s_active_run = NULL;
        ctx->stop_requested = true;
        ctx->refcount--; /* worker never started */
        dt_unlock();
        dt_ctx_release(ctx);
        return ESP_ERR_NO_MEM;
    }

    dt_lock();
    ctx->refcount++; /* rx ref */
    dt_unlock();

    if (xTaskCreatePinnedToCore(target_rx_entry, "yami_dt_rx",
                                DT_RX_STACK_BYTES, ctx, 5, NULL, tskNO_AFFINITY) != pdPASS) {
        dt_lock();
        if (s_active_run == ctx) s_active_run = NULL;
        ctx->stop_requested = true;
        ctx->refcount--; /* rx never started */
        dt_unlock();
        dt_queue_wake_ctx(ctx);
        dt_ctx_release(ctx); /* worker owns the remaining ref and cleans up ctx + queue */
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#endif
}

void yami_dingtalk_stop(void)
{
    dt_lock();
    yami_dt_run_ctx_t *ctx = s_active_run;
    s_active_run = NULL;
    if (ctx) {
        ctx->stop_requested = true; /* monotonic: NEVER reset to false */
        ctx->connected = false;
    }
    dt_unlock();

    if (!ctx) {
        return;
    }

    dt_queue_wake_ctx(ctx);

    /* Wait briefly for RX (500ms recv timeout) and fast worker exits; slow blocked worker releases ctx safely later */
    for (int i = 0; i < 40; i++) {
        dt_lock();
        bool rx_done = ctx->rx_exited;
        bool w_done = ctx->worker_exited;
        bool ws_busy = s_ws_active;
        dt_unlock();
        if (rx_done && !ws_busy && (w_done || i >= 15)) {
            break;
        }
        dt_sleep_ms(25);
    }

    dt_ctx_release(ctx);
}

bool yami_dingtalk_is_connected(void)
{
    dt_lock();
    bool conn = (s_active_run != NULL && !s_active_run->stop_requested && s_active_run->connected);
    dt_unlock();
    return conn;
}

#ifdef YAMI_HOST_TEST
void yami_dingtalk_host_set_http_mock(yami_dt_host_http_fn fn, void *ctx)
{
    s_host_http_fn = fn;
    s_host_http_ctx = ctx;
}

void yami_dingtalk_host_set_ws_mock(
    yami_dt_host_ws_connect_fn connect_fn,
    yami_dt_host_ws_send_fn send_fn,
    yami_dt_host_ws_recv_fn recv_fn,
    yami_dt_host_ws_close_fn close_fn,
    void *ctx
)
{
    s_host_ws_connect_fn = connect_fn;
    s_host_ws_send_fn = send_fn;
    s_host_ws_recv_fn = recv_fn;
    s_host_ws_close_fn = close_fn;
    s_host_ws_ctx = ctx;
}

void yami_dingtalk_host_set_ai_mock(yami_dt_host_ai_fn fn, void *ctx)
{
    s_host_ai_fn = fn;
    s_host_ai_ctx = ctx;
}

void yami_dingtalk_host_set_speak_mock(yami_dt_host_speak_fn fn, void *ctx)
{
    s_host_speak_fn = fn;
    s_host_speak_ctx = ctx;
}

void yami_dingtalk_host_set_camera_mock(yami_dt_host_camera_fn fn, void *ctx)
{
    s_host_camera_fn = fn;
    s_host_camera_ctx = ctx;
}

void yami_dingtalk_host_set_now_ms(int64_t now_ms)
{
    s_host_now_ms_override = now_ms;
}

void yami_dingtalk_host_set_cached_webhook(const char *url, int64_t saved_ms)
{
    dt_lock();
    dt_utf8_copy_safe(s_last_webhook, sizeof(s_last_webhook), url ? url : "");
    s_last_webhook_ms = saved_ms;
    dt_unlock();
}

bool yami_dingtalk_host_wait_all_exited(int timeout_ms)
{
    dt_lock();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    int rc = 0;
    while (s_live_ctx_count > 0 && rc == 0) {
        rc = pthread_cond_timedwait(&s_lifecycle_cond, &s_dt_mutex, &ts);
    }
    bool done = (s_live_ctx_count == 0);
    dt_unlock();
    return done;
}

void yami_dingtalk_host_reset_state(void)
{
    yami_dingtalk_stop();
    (void)yami_dingtalk_host_wait_all_exited(3000);
    dt_lock();
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_has_cfg = false;
    s_active_run = NULL;
    s_ws_active = false;
    s_token[0] = '\0';
    s_token_cid[0] = '\0';
    s_token_expire_ms = 0;
    s_last_webhook[0] = '\0';
    s_last_webhook_ms = -1;
    memset(&s_dedup, 0, sizeof(s_dedup));
    dt_unlock();
    s_host_http_fn = NULL;
    s_host_http_ctx = NULL;
    s_host_ws_connect_fn = NULL;
    s_host_ws_send_fn = NULL;
    s_host_ws_recv_fn = NULL;
    s_host_ws_close_fn = NULL;
    s_host_ws_ctx = NULL;
    s_host_ai_fn = NULL;
    s_host_ai_ctx = NULL;
    s_host_speak_fn = NULL;
    s_host_speak_ctx = NULL;
    s_host_camera_fn = NULL;
    s_host_camera_ctx = NULL;
    s_host_now_ms_override = -1;
}
#endif
