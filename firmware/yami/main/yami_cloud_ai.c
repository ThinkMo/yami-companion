// SPDX-License-Identifier: Apache-2.0
#include "yami_cloud_ai.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cJSON.h"
#include "yami_cloud_tc3_core.h"
#include "yami_local_engine.h"

#ifdef YAMI_HOST_TEST
#include <errno.h>
#include <pthread.h>
#else
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "yami_camera.h"
#endif

#ifndef YAMI_HOST_TEST
static const char *TAG = "yami_cloud_ai";
#endif

#define AI_HISTORY_USER_CAP   768U
#define AI_HISTORY_ASST_CAP   512U
#define AI_B64_PLACEHOLDER    "__YAMI_B64_IMAGE_SLOT__"

typedef struct {
    char user[AI_HISTORY_USER_CAP];
    char assistant[AI_HISTORY_ASST_CAP];
} ai_history_turn_t;

typedef struct {
    ai_history_turn_t turns[YAMI_CLOUD_AI_HISTORY_TURNS];
    size_t head;
    size_t count;
} ai_student_history_t;

typedef struct {
    ai_student_history_t students[YAMI_CLOUD_AI_MAX_STUDENTS];
} ai_history_store_t;

static ai_history_store_t *s_history = NULL;

#ifdef YAMI_HOST_TEST
static pthread_mutex_t s_cloud_ai_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cloud_ai_cond = PTHREAD_COND_INITIALIZER;
static bool s_cloud_ai_locked = false;

static yami_cloud_ai_host_http_fn s_host_http_fn = NULL;
static void *s_host_http_ctx = NULL;
static yami_cloud_ai_host_download_fn s_host_download_fn = NULL;
static void *s_host_download_ctx = NULL;
static yami_cloud_ai_host_camera_fn s_host_camera_fn = NULL;
static void *s_host_camera_ctx = NULL;

void yami_cloud_ai_host_set_http_mock(yami_cloud_ai_host_http_fn fn, void *user_ctx)
{
    s_host_http_fn = fn;
    s_host_http_ctx = user_ctx;
}

void yami_cloud_ai_host_set_download_mock(yami_cloud_ai_host_download_fn fn, void *user_ctx)
{
    s_host_download_fn = fn;
    s_host_download_ctx = user_ctx;
}

void yami_cloud_ai_host_set_camera_mock(yami_cloud_ai_host_camera_fn fn, void *user_ctx)
{
    s_host_camera_fn = fn;
    s_host_camera_ctx = user_ctx;
}
#else
static SemaphoreHandle_t s_cloud_ai_mutex = NULL;
static portMUX_TYPE s_init_spin = portMUX_INITIALIZER_UNLOCKED;
#endif

/* ---------------- PSRAM Allocation Helpers ---------------- */

static void *ai_psram_malloc(size_t sz)
{
    if (sz == 0U) {
        sz = 1U;
    }
#ifdef YAMI_HOST_TEST
    return malloc(sz);
#else
    return heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
}

static void *ai_psram_calloc(size_t n, size_t sz)
{
    if (n == 0U || sz == 0U) {
        return ai_psram_malloc(1U);
    }
#ifdef YAMI_HOST_TEST
    return calloc(n, sz);
#else
    return heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
}

static void *ai_psram_realloc(void *ptr, size_t sz)
{
    if (sz == 0U) {
        sz = 1U;
    }
#ifdef YAMI_HOST_TEST
    return realloc(ptr, sz);
#else
    return heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
}

/* ---------------- Mutex & History Lifecycle ---------------- */

static void ai_ensure_history_locked(void)
{
    if (!s_history) {
        s_history = (ai_history_store_t *)ai_psram_calloc(1U, sizeof(ai_history_store_t));
    }
}

#ifndef YAMI_HOST_TEST
static bool ensure_cloud_ai_mutex(void)
{
    if (!s_cloud_ai_mutex) {
        SemaphoreHandle_t created = xSemaphoreCreateMutex();
        portENTER_CRITICAL(&s_init_spin);
        if (!s_cloud_ai_mutex) {
            s_cloud_ai_mutex = created;
            created = NULL;
        }
        portEXIT_CRITICAL(&s_init_spin);
        if (created) {
            vSemaphoreDelete(created);
        }
    }
    return s_cloud_ai_mutex != NULL;
}
#endif

void yami_cloud_ai_init(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&s_cloud_ai_mutex);
    ai_ensure_history_locked();
    pthread_mutex_unlock(&s_cloud_ai_mutex);
#else
    if (ensure_cloud_ai_mutex() && xSemaphoreTake(s_cloud_ai_mutex, portMAX_DELAY) == pdTRUE) {
        ai_ensure_history_locked();
        xSemaphoreGive(s_cloud_ai_mutex);
    }
#endif
}

bool yami_cloud_ai_lock(int timeout_ms)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&s_cloud_ai_mutex);
    if (!s_cloud_ai_locked) {
        s_cloud_ai_locked = true;
        ai_ensure_history_locked();
        pthread_mutex_unlock(&s_cloud_ai_mutex);
        return true;
    }
    if (timeout_ms == 0) {
        pthread_mutex_unlock(&s_cloud_ai_mutex);
        return false;
    }
    if (timeout_ms < 0) {
        while (s_cloud_ai_locked) {
            pthread_cond_wait(&s_cloud_ai_cond, &s_cloud_ai_mutex);
        }
        s_cloud_ai_locked = true;
        ai_ensure_history_locked();
        pthread_mutex_unlock(&s_cloud_ai_mutex);
        return true;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    long add_ns = (long)(timeout_ms % 1000) * 1000000L;
    ts.tv_nsec += add_ns;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    int rc = 0;
    while (s_cloud_ai_locked && rc == 0) {
        rc = pthread_cond_timedwait(&s_cloud_ai_cond, &s_cloud_ai_mutex, &ts);
    }
    if (!s_cloud_ai_locked) {
        s_cloud_ai_locked = true;
        ai_ensure_history_locked();
        pthread_mutex_unlock(&s_cloud_ai_mutex);
        return true;
    }
    pthread_mutex_unlock(&s_cloud_ai_mutex);
    return false;
#else
    if (!ensure_cloud_ai_mutex()) {
        return false;
    }
    TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS((uint32_t)timeout_ms);
    if (xSemaphoreTake(s_cloud_ai_mutex, ticks) != pdTRUE) {
        return false;
    }
    ai_ensure_history_locked();
    return true;
#endif
}

void yami_cloud_ai_unlock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&s_cloud_ai_mutex);
    s_cloud_ai_locked = false;
    pthread_cond_signal(&s_cloud_ai_cond);
    pthread_mutex_unlock(&s_cloud_ai_mutex);
#else
    if (s_cloud_ai_mutex) {
        xSemaphoreGive(s_cloud_ai_mutex);
    }
#endif
}

void yami_cloud_ai_clear_history(int student_slot)
{
    if (!yami_cloud_ai_lock(5000)) {
        return;
    }
    if (s_history) {
        if (student_slot < 0) {
            memset(s_history, 0, sizeof(*s_history));
        } else if (student_slot < YAMI_CLOUD_AI_MAX_STUDENTS) {
            memset(&s_history->students[student_slot], 0, sizeof(s_history->students[student_slot]));
        }
    }
    yami_cloud_ai_unlock();
}

static void ai_history_append_locked(int student_slot, const char *user_text, const char *asst_text)
{
    if (student_slot < 0 || student_slot >= YAMI_CLOUD_AI_MAX_STUDENTS) {
        return;
    }
    ai_ensure_history_locked();
    if (!s_history || !user_text || !asst_text) {
        return;
    }
    ai_student_history_t *h = &s_history->students[student_slot];
    size_t idx = (h->head + h->count) % YAMI_CLOUD_AI_HISTORY_TURNS;
    if (h->count == YAMI_CLOUD_AI_HISTORY_TURNS) {
        idx = h->head;
        h->head = (h->head + 1U) % YAMI_CLOUD_AI_HISTORY_TURNS;
    } else {
        h->count++;
    }

    size_t ulen = strlen(user_text);
    if (ulen >= AI_HISTORY_USER_CAP) {
        ulen = AI_HISTORY_USER_CAP - 1U;
        while (ulen > 0U && (((unsigned char)user_text[ulen] & 0xC0U) == 0x80U)) {
            ulen--;
        }
    }
    memcpy(h->turns[idx].user, user_text, ulen);
    h->turns[idx].user[ulen] = '\0';

    size_t alen = strlen(asst_text);
    if (alen >= AI_HISTORY_ASST_CAP) {
        alen = AI_HISTORY_ASST_CAP - 1U;
        while (alen > 0U && (((unsigned char)asst_text[alen] & 0xC0U) == 0x80U)) {
            alen--;
        }
    }
    memcpy(h->turns[idx].assistant, asst_text, alen);
    h->turns[idx].assistant[alen] = '\0';
}

/* ---------------- UTF-8 & Safety Helpers ---------------- */

static void ai_utf8_copy_safe(char *dst, size_t dst_cap, const char *src)
{
    if (!dst || dst_cap == 0U) {
        return;
    }
    dst[0] = '\0';
    if (!src || !src[0]) {
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_cap) {
        len = dst_cap - 1U;
        while (len > 0U && (((unsigned char)src[len] & 0xC0U) == 0x80U)) {
            len--;
        }
    }
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static void ai_clean_for_voice(const char *raw, char *out, size_t cap)
{
    if (!out || cap == 0U) {
        return;
    }
    out[0] = '\0';
    if (!raw) {
        return;
    }

    size_t w = 0U;
    bool prev_space = true;
    const unsigned char *p = (const unsigned char *)raw;
    while (*p && w + 1U < cap) {
        unsigned char c = *p++;
        if (c == '*' || c == '#' || c == '`' || c == '>' || c == '_' || c == '~') {
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!prev_space && w + 1U < cap) {
                out[w++] = ' ';
                prev_space = true;
            }
            continue;
        }
        if (c < 0x80U) {
            out[w++] = (char)c;
            prev_space = false;
            continue;
        }
        /* Copy multi-byte UTF-8 sequence atomically */
        size_t seq_len = 1U;
        if ((c & 0xE0U) == 0xC0U) seq_len = 2U;
        else if ((c & 0xF0U) == 0xE0U) seq_len = 3U;
        else if ((c & 0xF8U) == 0xF0U) seq_len = 4U;

        if (w + seq_len >= cap) {
            break;
        }
        out[w++] = (char)c;
        for (size_t k = 1U; k < seq_len; k++) {
            if (*p == '\0') {
                w -= k;
                goto done_clean;
            }
            out[w++] = (char)(*p++);
        }
        prev_space = false;
    }
done_clean:
    while (w > 0U && out[w - 1U] == ' ') {
        w--;
    }
    out[w] = '\0';
}

static bool ai_contains_any(const char *text, const char *const *patterns, size_t count)
{
    if (!text || !text[0]) {
        return false;
    }
    for (size_t i = 0U; i < count; i++) {
        if (strstr(text, patterns[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static bool ai_is_sensitive_text(const char *text)
{
    static const char *const k_sensitive[] = {
        "自杀", "自残", "伤害自己", "跳楼",
        "色情", "黄片", "裸体", "暴力血腥",
        "银行卡密码", "身份证号", "家庭住址在哪", "帮我黑进",
    };
    return ai_contains_any(text, k_sensitive, sizeof(k_sensitive) / sizeof(k_sensitive[0]));
}

static bool ai_is_spoiler_text(const char *text)
{
    static const char *const k_spoiler[] = {
        "最终答案是", "直接告诉你答案", "正确答案就是",
    };
    return ai_contains_any(text, k_spoiler, sizeof(k_spoiler) / sizeof(k_spoiler[0]));
}

static void ai_apply_voice_output_safety(
    const char *raw,
    bool allow_direct_answer,
    char *out,
    size_t cap
)
{
    ai_clean_for_voice(raw, out, cap);
    if (ai_is_sensitive_text(out)) {
        ai_utf8_copy_safe(out, cap, "这个问题超出了芽米的作业范围，我们回到今天的任务好不好？");
        return;
    }
    if (!allow_direct_answer && ai_is_spoiler_text(out)) {
        ai_utf8_copy_safe(out, cap, "先别急着看结果，说说你试到哪一步了，我给你一条小线索。");
    }
}

/* ---------------- HTTPS Transport ---------------- */

static esp_err_t ai_build_chat_url(const yami_config_t *cfg, char *out_url, size_t cap)
{
    if (!cfg || !cfg->llm_base_url[0] || !out_url || cap < 32U) {
        return ESP_ERR_INVALID_ARG;
    }
    char base[160];
    snprintf(base, sizeof(base), "%s", cfg->llm_base_url);
    size_t len = strlen(base);
    while (len > 0U && base[len - 1U] == '/') {
        base[--len] = '\0';
    }
    if (len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    int n = snprintf(out_url, cap, "%s/chat/completions", base);
    if (n <= 0 || (size_t)n >= cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

#ifndef YAMI_HOST_TEST
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool oom;
} ai_http_json_rx_t;

static esp_err_t ai_http_json_event_cb(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || !evt->user_data || evt->data_len <= 0) {
        return ESP_OK;
    }
    ai_http_json_rx_t *rx = (ai_http_json_rx_t *)evt->user_data;
    if (rx->oom) {
        return ESP_ERR_NO_MEM;
    }
    size_t add = (size_t)evt->data_len;
    if (add > YAMI_CLOUD_AI_JSON_BUF_SIZE || rx->len + add + 1U > YAMI_CLOUD_AI_JSON_BUF_SIZE) {
        rx->oom = true;
        return ESP_ERR_NO_MEM;
    }
    if (rx->len + add + 1U > rx->cap) {
        size_t new_cap = rx->cap > 0U ? rx->cap : 4096U;
        while (new_cap < rx->len + add + 1U) {
            new_cap *= 2U;
        }
        if (new_cap > YAMI_CLOUD_AI_JSON_BUF_SIZE) {
            new_cap = YAMI_CLOUD_AI_JSON_BUF_SIZE;
        }
        char *nb = (char *)ai_psram_realloc(rx->buf, new_cap);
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

static esp_err_t ai_https_post_json(
    const yami_config_t *cfg,
    const char *body,
    int timeout_ms,
    char **out_resp,
    int *out_status
)
{
    *out_resp = NULL;
    if (out_status) {
        *out_status = 0;
    }
    if (!cfg || !body) {
        return ESP_ERR_INVALID_ARG;
    }

    char url[224];
    esp_err_t uerr = ai_build_chat_url(cfg, url, sizeof(url));
    if (uerr != ESP_OK) {
        return uerr;
    }

    char auth_hdr[192];
    if (cfg->llm_api_key[0]) {
        snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", cfg->llm_api_key);
    } else {
        auth_hdr[0] = '\0';
    }

#ifdef YAMI_HOST_TEST
    (void)timeout_ms;
    if (!s_host_http_fn) {
        return ESP_FAIL;
    }
    int status = 0;
    int rc = s_host_http_fn(url, auth_hdr, body, out_resp, &status, s_host_http_ctx);
    if (out_status) {
        *out_status = status;
    }
    return (rc == 0) ? ESP_OK : ESP_FAIL;
#else
    ai_http_json_rx_t rx = {
        .buf = (char *)ai_psram_malloc(4096U),
        .len = 0U,
        .cap = 4096U,
        .oom = false,
    };
    if (!rx.buf) {
        return ESP_ERR_NO_MEM;
    }
    rx.buf[0] = '\0';

    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms > 0 ? timeout_ms : 20000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .event_handler = ai_http_json_event_cb,
        .user_data = &rx,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        free(rx.buf);
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (auth_hdr[0]) {
        esp_http_client_set_header(client, "Authorization", auth_hdr);
    }
    esp_http_client_set_post_field(client, body, (int)strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (out_status) {
        *out_status = status;
    }
    if (err != ESP_OK || rx.oom) {
        ESP_LOGW(TAG, "POST %s failed (err=0x%x, status=%d, oom=%d)", url, err, status, rx.oom ? 1 : 0);
        free(rx.buf);
        return rx.oom ? ESP_ERR_NO_MEM : err;
    }
    *out_resp = rx.buf;
    return ESP_OK;
#endif
}

/* ---------------- Bounded Image Stream Downloader ---------------- */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    size_t max_bytes;
    bool aborted_size;
    bool aborted_oom;
} ai_bounded_rx_t;

static esp_err_t ai_bounded_rx_append(ai_bounded_rx_t *rx, const uint8_t *data, size_t chunk_len)
{
    if (!rx) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rx->aborted_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (rx->aborted_oom) {
        return ESP_ERR_NO_MEM;
    }
    if (chunk_len == 0U) {
        return ESP_OK;
    }
    if (!data) {
        return ESP_ERR_INVALID_ARG;
    }
    if (chunk_len > rx->max_bytes || rx->len > rx->max_bytes - chunk_len) {
        free(rx->buf);
        rx->buf = NULL;
        rx->len = 0U;
        rx->cap = 0U;
        rx->aborted_size = true;
        return ESP_ERR_INVALID_SIZE;
    }

    size_t needed = rx->len + chunk_len;
    if (needed > rx->cap) {
        size_t new_cap = rx->cap > 0U ? rx->cap : 16384U;
        while (new_cap < needed) {
            if (new_cap > rx->max_bytes / 2U) {
                new_cap = rx->max_bytes;
                break;
            }
            new_cap *= 2U;
        }
        if (new_cap > rx->max_bytes) {
            new_cap = rx->max_bytes;
        }
        if (new_cap < needed) {
            new_cap = needed;
        }
        uint8_t *nb = (uint8_t *)ai_psram_realloc(rx->buf, new_cap);
        if (!nb) {
            free(rx->buf);
            rx->buf = NULL;
            rx->len = 0U;
            rx->cap = 0U;
            rx->aborted_oom = true;
            return ESP_ERR_NO_MEM;
        }
        rx->buf = nb;
        rx->cap = new_cap;
    }

    memcpy(rx->buf + rx->len, data, chunk_len);
    rx->len += chunk_len;
    return ESP_OK;
}

#ifdef YAMI_HOST_TEST
static esp_err_t ai_bounded_rx_chunk_cb(const uint8_t *chunk, size_t len, void *ctx)
{
    return ai_bounded_rx_append((ai_bounded_rx_t *)ctx, chunk, len);
}
#else
static esp_err_t ai_bounded_http_event_cb(esp_http_client_event_t *evt)
{
    ai_bounded_rx_t *rx = (ai_bounded_rx_t *)evt->user_data;
    if (!rx) {
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_REDIRECT) {
        free(rx->buf);
        rx->buf = NULL;
        rx->len = 0U;
        rx->cap = 0U;
        rx->aborted_size = false;
        rx->aborted_oom = false;
        return ESP_OK;
    }
    int status = evt->client ? esp_http_client_get_status_code(evt->client) : 0;
    if (status >= 300 && status < 400) {
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_HEADER) {
        if (evt->header_key && evt->header_value &&
            strcasecmp(evt->header_key, "Content-Length") == 0) {
            unsigned long long clen = strtoull(evt->header_value, NULL, 10);
            if (clen > (unsigned long long)rx->max_bytes) {
                free(rx->buf);
                rx->buf = NULL;
                rx->len = 0U;
                rx->cap = 0U;
                rx->aborted_size = true;
                return ESP_ERR_INVALID_SIZE;
            }
            if (clen > 0ULL && !rx->buf) {
                uint8_t *pre = (uint8_t *)ai_psram_malloc((size_t)clen);
                if (pre) {
                    rx->buf = pre;
                    rx->cap = (size_t)clen;
                }
            }
        }
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        return ai_bounded_rx_append(rx, (const uint8_t *)evt->data, (size_t)evt->data_len);
    }
    return ESP_OK;
}
#endif

esp_err_t yami_cloud_ai_stream_download_bounded(
    const char *url,
    size_t max_bytes,
    uint8_t **out_buf,
    size_t *out_len,
    int *out_http_status
)
{
    if (out_buf) {
        *out_buf = NULL;
    }
    if (out_len) {
        *out_len = 0U;
    }
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!url || !url[0] || max_bytes == 0U || !out_buf || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ai_bounded_rx_t rx = {
        .buf = NULL,
        .len = 0U,
        .cap = 0U,
        .max_bytes = max_bytes,
        .aborted_size = false,
        .aborted_oom = false,
    };

    int status = 0;
    esp_err_t err = ESP_FAIL;

#ifdef YAMI_HOST_TEST
    if (!s_host_download_fn) {
        return ESP_FAIL;
    }
    err = s_host_download_fn(url, max_bytes, ai_bounded_rx_chunk_cb, &rx, &status, s_host_download_ctx);
#else
    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 20000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = false,
        .event_handler = ai_bounded_http_event_cb,
        .user_data = &rx,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        return ESP_FAIL;
    }
    err = esp_http_client_perform(client);
    status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (rx.aborted_size) {
        ESP_LOGW(TAG, "Image download aborted: exceeds %u bytes", (unsigned)max_bytes);
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "Image download failed (err=0x%x, status=%d)", err, status);
    }
#endif

    if (out_http_status) {
        *out_http_status = status;
    }
    if (rx.aborted_size) {
        free(rx.buf);
        return ESP_ERR_INVALID_SIZE;
    }
    if (rx.aborted_oom) {
        free(rx.buf);
        return ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        free(rx.buf);
        return err;
    }
    if (status < 200 || status >= 300 || !rx.buf || rx.len == 0U) {
        free(rx.buf);
        return ESP_FAIL;
    }

    *out_buf = rx.buf;
    *out_len = rx.len;
    return ESP_OK;
}

/* ---------------- JSON Object Extractor ---------------- */

static esp_err_t try_extract_json_at(
    const char *start,
    const char *limit,
    char *out_json,
    size_t json_cap
)
{
    if (!start || *start != '{' || !limit || start >= limit) {
        return ESP_ERR_NOT_FOUND;
    }
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    const char *p = start;

    while (p < limit && *p != '\0') {
        char ch = *p;
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (ch == '\\') {
                esc = true;
            } else if (ch == '"') {
                in_str = false;
            }
        } else {
            if (ch == '"') {
                in_str = true;
            } else if (ch == '{') {
                depth++;
            } else if (ch == '}') {
                depth--;
                if (depth == 0) {
                    size_t span_len = (size_t)(p - start + 1);
                    cJSON *obj = cJSON_ParseWithLength(start, span_len);
                    bool is_obj = (obj != NULL && cJSON_IsObject(obj));
                    cJSON_Delete(obj);
                    if (is_obj) {
                        if (span_len >= json_cap) {
                            return ESP_ERR_INVALID_SIZE;
                        }
                        memcpy(out_json, start, span_len);
                        out_json[span_len] = '\0';
                        return ESP_OK;
                    }
                    return ESP_ERR_NOT_FOUND;
                }
            }
        }
        p++;
    }
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t scan_json_in_range(
    const char *begin,
    const char *end,
    char *out_json,
    size_t json_cap
)
{
    for (const char *p = begin; p < end && *p != '\0'; p++) {
        if (*p == '{') {
            esp_err_t rc = try_extract_json_at(p, end, out_json, json_cap);
            if (rc == ESP_OK || rc == ESP_ERR_INVALID_SIZE) {
                return rc;
            }
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t yami_cloud_ai_extract_json_obj(const char *raw, char *out_json, size_t json_cap)
{
    if (!out_json || json_cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    out_json[0] = '\0';
    if (!raw || !raw[0]) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *raw_end = raw + strlen(raw);

    /* Pass 1: prioritize ```json / ``` fenced blocks */
    const char *cursor = raw;
    while ((cursor = strstr(cursor, "```")) != NULL) {
        const char *hdr = cursor + 3;
        const char *nl = strchr(hdr, '\n');
        if (!nl) {
            break;
        }
        const char *body_start = nl + 1;
        const char *close_fence = strstr(body_start, "```");
        const char *body_end = close_fence ? close_fence : raw_end;
        esp_err_t rc = scan_json_in_range(body_start, body_end, out_json, json_cap);
        if (rc == ESP_OK || rc == ESP_ERR_INVALID_SIZE) {
            return rc;
        }
        if (!close_fence) {
            break;
        }
        cursor = close_fence + 3;
    }

    /* Pass 2: fallback scan across entire text */
    return scan_json_in_range(raw, raw_end, out_json, json_cap);
}

/* ---------------- OpenAI Response Parsing ---------------- */

static bool ai_parse_chat_message(const char *resp_json, cJSON **out_root, cJSON **out_msg)
{
    *out_root = NULL;
    *out_msg = NULL;
    if (!resp_json || !resp_json[0]) {
        return false;
    }
    cJSON *root = cJSON_Parse(resp_json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    if (!cJSON_IsArray(choices) || cJSON_GetArraySize(choices) <= 0) {
        cJSON_Delete(root);
        return false;
    }
    cJSON *c0 = cJSON_GetArrayItem(choices, 0);
    cJSON *msg = cJSON_GetObjectItemCaseSensitive(c0, "message");
    if (!cJSON_IsObject(msg)) {
        cJSON_Delete(root);
        return false;
    }
    *out_root = root;
    *out_msg = msg;
    return true;
}

static const char *ai_detect_image_mime(const uint8_t *buf, size_t len)
{
    if (buf && len >= 8U && memcmp(buf, "\x89PNG\r\n\x1a\n", 8) == 0) {
        return "image/png";
    }
    if (buf && len >= 12U && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WEBP", 4) == 0) {
        return "image/webp";
    }
    return "image/jpeg";
}

static char *ai_build_multimodal_b64_payload(
    const char *model,
    const char *system_prompt,
    const char *user_prompt,
    const uint8_t *img_bytes,
    size_t img_len,
    double temperature,
    int max_tokens
)
{
    if (!model || !system_prompt || !user_prompt || !img_bytes || img_len == 0U) {
        return NULL;
    }

    cJSON *req = cJSON_CreateObject();
    cJSON *msgs = cJSON_AddArrayToObject(req, "messages");
    cJSON *sys_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_msg, "role", "system");
    cJSON_AddStringToObject(sys_msg, "content", system_prompt);
    cJSON_AddItemToArray(msgs, sys_msg);

    cJSON *usr_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(usr_msg, "role", "user");
    cJSON *parts = cJSON_AddArrayToObject(usr_msg, "content");

    cJSON *img_part = cJSON_CreateObject();
    cJSON_AddStringToObject(img_part, "type", "image_url");
    cJSON *img_url = cJSON_CreateObject();
    cJSON_AddStringToObject(img_url, "url", AI_B64_PLACEHOLDER);
    cJSON_AddItemToObject(img_part, "image_url", img_url);
    cJSON_AddItemToArray(parts, img_part);

    cJSON *txt_part = cJSON_CreateObject();
    cJSON_AddStringToObject(txt_part, "type", "text");
    cJSON_AddStringToObject(txt_part, "text", user_prompt);
    cJSON_AddItemToArray(parts, txt_part);

    cJSON_AddItemToArray(msgs, usr_msg);
    cJSON_AddStringToObject(req, "model", model);
    cJSON_AddNumberToObject(req, "temperature", temperature);
    cJSON_AddNumberToObject(req, "max_tokens", max_tokens);

    char *tpl = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!tpl) {
        return NULL;
    }

    const char *ph = strstr(tpl, AI_B64_PLACEHOLDER);
    if (!ph) {
        cJSON_free(tpl);
        return NULL;
    }

    const char *mime = ai_detect_image_mime(img_bytes, img_len);
    char data_hdr[48];
    int dh_len = snprintf(data_hdr, sizeof(data_hdr), "data:%s;base64,", mime);
    if (dh_len <= 0 || (size_t)dh_len >= sizeof(data_hdr)) {
        cJSON_free(tpl);
        return NULL;
    }

    size_t tpl_len = strlen(tpl);
    size_t ph_len = strlen(AI_B64_PLACEHOLDER);
    size_t prefix_len = (size_t)(ph - tpl);
    const char *suffix_ptr = ph + ph_len;
    size_t suffix_len = tpl_len - prefix_len - ph_len;
    size_t b64_len = ((img_len + 2U) / 3U) * 4U;

    size_t total_size = prefix_len + (size_t)dh_len + b64_len + suffix_len + 1U;
    char *body = (char *)ai_psram_malloc(total_size);
    if (!body) {
        cJSON_free(tpl);
        return NULL;
    }

    size_t pos = 0U;
    memcpy(body + pos, tpl, prefix_len);
    pos += prefix_len;
    memcpy(body + pos, data_hdr, (size_t)dh_len);
    pos += (size_t)dh_len;

    yami_tc_b64_stream_t st;
    yami_tc_b64_stream_init(&st, body + pos, b64_len + 1U);
    size_t off = 0U;
    while (off < img_len) {
        size_t step = img_len - off;
        if (step > 4096U) {
            step = 4096U;
        }
        if (yami_tc_b64_stream_update(&st, img_bytes + off, step) != ESP_OK) {
            free(body);
            cJSON_free(tpl);
            return NULL;
        }
        off += step;
    }
    size_t b64_written = 0U;
    if (yami_tc_b64_stream_finish(&st, &b64_written) != ESP_OK) {
        free(body);
        cJSON_free(tpl);
        return NULL;
    }
    pos += b64_written;

    memcpy(body + pos, suffix_ptr, suffix_len);
    pos += suffix_len;
    body[pos] = '\0';

    cJSON_free(tpl);
    return body;
}

/* ---------------- Vision JPEG Core ---------------- */

static esp_err_t ai_vision_jpeg_locked(
    const yami_config_t *cfg,
    const uint8_t *jpeg,
    size_t jpeg_len,
    bool is_submission,
    const char *asg_id,
    const char *hint,
    bool is_desk_check,
    char *out_spoken,
    size_t spoken_cap,
    int *out_http_status
)
{
    if (out_spoken && spoken_cap > 0U) {
        out_spoken[0] = '\0';
    }
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!cfg || !cfg->llm_base_url[0] || !cfg->llm_api_key[0] ||
        !jpeg || jpeg_len < 16U || !out_spoken || spoken_cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *model = cfg->llm_vision_model[0] ? cfg->llm_vision_model
                        : (cfg->llm_model[0] ? cfg->llm_model : "hunyuan-turbos-vision");

    const char *sys_prompt = NULL;
    char user_prompt[256];

    if (is_desk_check) {
        sys_prompt =
            "你是家庭学习助手芽米。请观察书桌照片，用1句不超过30字的口语简要说明孩子是否在书桌前专心学习，不要使用Markdown。";
        snprintf(user_prompt, sizeof(user_prompt), "%s",
                 (hint && hint[0]) ? hint : "请看下书桌前的学习状态。");
    } else if (is_submission) {
        sys_prompt =
            "你是小学孩子的学习伙伴芽米。孩子拍了一页手写完成的作业照片，请用1句不超过35字的温暖口语夸奖并确认收到，不要使用Markdown。";
        snprintf(user_prompt, sizeof(user_prompt), "%s",
                 (hint && hint[0]) ? hint : "我写完这一页作业啦！");
    } else {
        sys_prompt =
            "你是小学三四年级孩子的作业伙伴芽米。请看这张纸面作业照片，只给1句不超过35字的温和苏格拉底第一步思路提示，"
            "绝对不要直接说出最终答案或完整算式，不要使用Markdown。";
        if (hint && hint[0]) {
            snprintf(user_prompt, sizeof(user_prompt), "孩子提问：%.180s", hint);
        } else {
            snprintf(user_prompt, sizeof(user_prompt), "这道题不太会，帮我看看第一步怎么想");
        }
    }

    char *body = ai_build_multimodal_b64_payload(
        model, sys_prompt, user_prompt, jpeg, jpeg_len, 0.2, 110
    );
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    char *resp = NULL;
    int status = 0;
    esp_err_t err = ai_https_post_json(cfg, body, 25000, &resp, &status);
    free(body);

    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK || status < 200 || status >= 300 || !resp) {
        free(resp);
        return (err != ESP_OK) ? err : ESP_FAIL;
    }

    cJSON *root = NULL;
    cJSON *msg = NULL;
    if (!ai_parse_chat_message(resp, &root, &msg)) {
        free(resp);
        return ESP_FAIL;
    }
    free(resp);

    const cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
    const char *raw_txt = (cJSON_IsString(content) && content->valuestring) ? content->valuestring : "";
    bool allow_direct = is_submission || is_desk_check;
    ai_apply_voice_output_safety(raw_txt, allow_direct, out_spoken, spoken_cap);
    cJSON_Delete(root);

    if (!out_spoken[0]) {
        ai_utf8_copy_safe(
            out_spoken, spoken_cap,
            is_submission ? "作业照片收到啦，真棒！" : "题目拍清楚啦，我们先圈出已知条件看看吧！"
        );
    }

    if (is_submission && asg_id && asg_id[0]) {
        cJSON *act = cJSON_CreateObject();
        cJSON_AddStringToObject(act, "type", "mark_assignment_completed");
        cJSON_AddStringToObject(act, "assignment_id", asg_id);
        char *act_str = cJSON_PrintUnformatted(act);
        cJSON_Delete(act);
        if (act_str) {
            char act_reply[256];
            (void)yami_local_execute_action(act_str, "vision_submission", true, act_reply, sizeof(act_reply));
            cJSON_free(act_str);
        }
    }

    return ESP_OK;
}

esp_err_t yami_cloud_ai_vision_jpeg(
    const yami_config_t *cfg,
    const uint8_t *jpeg,
    size_t jpeg_len,
    bool is_submission,
    const char *asg_id,
    char *out_spoken,
    size_t spoken_cap,
    int *out_http_status
)
{
    if (!yami_cloud_ai_lock(30000)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ai_vision_jpeg_locked(
        cfg, jpeg, jpeg_len, is_submission, asg_id, NULL, false,
        out_spoken, spoken_cap, out_http_status
    );
    yami_cloud_ai_unlock();
    return err;
}

/* ---------------- Voice LLM Tool Schema & Execution ---------------- */

typedef struct {
    const char *name;
    const char *desc;
    const char *prop1_name;
    const char *prop1_type;
    const char *prop1_desc;
    bool prop1_req;
    const char *prop2_name;
    const char *prop2_type;
    const char *prop2_desc;
} ai_tool_spec_t;

static const ai_tool_spec_t k_voice_tools[] = {
    {"get_today_assignments", "查询当前学生今日作业列表与完成状态", "subject", "string", "可选学科：数学、语文、英语", false, NULL, NULL, NULL},
    {"mark_assignment_completed", "孩子说某科作业写完时标记完成并发宠粮币", "subject", "string", "学科：数学、语文、英语", true, "assignment_id", "string", "可选作业ID"},
    {"start_assignment_pomodoro", "在屏幕启动作业专注番茄钟", "subject", "string", "学科名称", false, "minutes", "integer", "时长分钟(1-60)"},
    {"switch_student", "切换到家里另一位学生并隔离记忆", "student_name", "string", "目标学生姓名或next", false, NULL, NULL, NULL},
    {"get_pet_status", "查询当前学生的桌宠状态与宠粮币", NULL, NULL, NULL, false, NULL, NULL, NULL},
    {"adopt_pet", "领养或更换桌宠品种", "breed", "string", "品种名称或代号", true, "nickname", "string", "可选昵称"},
    {"feed_pet", "消耗宠粮币给宠物喂食", "food", "string", "食物名称或槽位", true, NULL, NULL, NULL},
    {"play_with_pet", "陪宠物玩耍增加开心度", NULL, NULL, NULL, false, NULL, NULL, NULL},
    {"upgrade_pet_habitat", "消耗宠粮币升级宠物住宿环境", NULL, NULL, NULL, false, NULL, NULL, NULL},
    {"recall_pet", "花费100宠粮币召回离家出走的宠物", NULL, NULL, NULL, false, NULL, NULL, NULL},
    {"start_curriculum_dictation", "启动本地词库语音听写", "utterance", "string", "听写要求原文", true, NULL, NULL, NULL},
    {"control_dictation", "控制进行中的听写：再读一遍、下一个、跳过、上一个", "command", "string", "听写口令", true, NULL, NULL, NULL},
    {"get_review_queue", "查询待巩固听写错词队列", NULL, NULL, NULL, false, NULL, NULL, NULL},
    {"list_family_students", "查询家庭全部学生名单", NULL, NULL, NULL, false, NULL, NULL, NULL},
    {"save_student_preference", "保存孩子明确表达的学习偏好记忆", "summary", "string", "一句话记忆摘要", true, NULL, NULL, NULL},
    {"capture_device_photo", "触发摄像头抓拍：帮看题传purpose='question'；看书桌传purpose='desk_check'", "purpose", "string", "question或desk_check", true, "hint", "string", "孩子对题目的口头补充"},
};

static cJSON *ai_build_voice_tools_array(void)
{
    cJSON *arr = cJSON_CreateArray();
    size_t count = sizeof(k_voice_tools) / sizeof(k_voice_tools[0]);
    for (size_t i = 0U; i < count; i++) {
        const ai_tool_spec_t *sp = &k_voice_tools[i];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "type", "function");
        cJSON *fn = cJSON_AddObjectToObject(item, "function");
        cJSON_AddStringToObject(fn, "name", sp->name);
        cJSON_AddStringToObject(fn, "description", sp->desc);

        cJSON *params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(params, "properties");

        if (sp->prop1_name) {
            cJSON *p1 = cJSON_AddObjectToObject(props, sp->prop1_name);
            cJSON_AddStringToObject(p1, "type", sp->prop1_type);
            cJSON_AddStringToObject(p1, "description", sp->prop1_desc);
            if (strcmp(sp->name, "capture_device_photo") == 0) {
                cJSON *en = cJSON_AddArrayToObject(p1, "enum");
                cJSON_AddItemToArray(en, cJSON_CreateString("question"));
                cJSON_AddItemToArray(en, cJSON_CreateString("desk_check"));
            }
            if (sp->prop1_req) {
                cJSON *req_arr = cJSON_AddArrayToObject(params, "required");
                cJSON_AddItemToArray(req_arr, cJSON_CreateString(sp->prop1_name));
            }
        }
        if (sp->prop2_name) {
            cJSON *p2 = cJSON_AddObjectToObject(props, sp->prop2_name);
            cJSON_AddStringToObject(p2, "type", sp->prop2_type);
            cJSON_AddStringToObject(p2, "description", sp->prop2_desc);
        }

        cJSON_AddItemToArray(arr, item);
    }
    return arr;
}

static esp_err_t ai_capture_camera_jpeg(uint8_t **out_jpeg, size_t *out_size)
{
#ifdef YAMI_HOST_TEST
    if (!s_host_camera_fn) {
        return ESP_ERR_NOT_FOUND;
    }
    return s_host_camera_fn(out_jpeg, out_size, s_host_camera_ctx);
#else
    return yami_camera_capture_jpeg(out_jpeg, out_size);
#endif
}

static void ai_write_tool_json_safe(
    cJSON *res,
    char *out_tool_json,
    size_t out_cap,
    const char *fallback_json
)
{
    if (!out_tool_json || out_cap == 0U) {
        return;
    }
    if (res && cJSON_PrintPreallocated(res, out_tool_json, (int)out_cap, 0)) {
        return;
    }
    ai_utf8_copy_safe(out_tool_json, out_cap, fallback_json ? fallback_json : "{\"ok\":false}");
}

static void ai_execute_capture_photo_tool(
    const yami_config_t *cfg,
    const cJSON *args,
    char *out_tool_json,
    size_t out_cap,
    bool *out_captured_photo
)
{
    const char *purpose = "question";
    const char *hint = "";
    bool invalid_purpose = false;
    if (cJSON_IsObject(args)) {
        const cJSON *p = cJSON_GetObjectItemCaseSensitive(args, "purpose");
        if (p != NULL) {
            if (cJSON_IsString(p) && p->valuestring) {
                if (p->valuestring[0]) {
                    purpose = p->valuestring;
                }
            } else if (!cJSON_IsNull(p)) {
                invalid_purpose = true;
            }
        }
        const cJSON *h = cJSON_GetObjectItemCaseSensitive(args, "hint");
        if (cJSON_IsString(h) && h->valuestring) {
            hint = h->valuestring;
        }
    }

    bool is_question = !invalid_purpose && (strcasecmp(purpose, "question") == 0);
    bool is_desk = !invalid_purpose && (strcasecmp(purpose, "desk_check") == 0);
    if (!is_question && !is_desk) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "allowed", false);
        cJSON_AddBoolToObject(res, "captured", false);
        cJSON_AddStringToObject(res, "error", "invalid_purpose");
        cJSON_AddStringToObject(res, "message", "不支持的拍照用途，请指定 question 或 desk_check。");
        ai_write_tool_json_safe(res, out_tool_json, out_cap,
                                "{\"allowed\":false,\"captured\":false,\"error\":\"invalid_purpose\"}");
        cJSON_Delete(res);
        return;
    }

    if (is_desk && !cfg->desk_chk_ok) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "allowed", false);
        cJSON_AddBoolToObject(res, "captured", false);
        cJSON_AddStringToObject(res, "error", "camera_consent_required");
        cJSON_AddStringToObject(res, "message", "书桌查看权限尚未开启，请先在家长配置页开启授权。");
        ai_write_tool_json_safe(res, out_tool_json, out_cap,
                                "{\"allowed\":false,\"captured\":false,\"error\":\"camera_consent_required\"}");
        cJSON_Delete(res);
        return;
    }

    uint8_t *jpeg = NULL;
    size_t jpeg_len = 0U;
    esp_err_t cerr = ai_capture_camera_jpeg(&jpeg, &jpeg_len);
    if (cerr != ESP_OK || !jpeg || jpeg_len < 64U) {
        free(jpeg);
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "allowed", true);
        cJSON_AddBoolToObject(res, "captured", false);
        cJSON_AddStringToObject(res, "message", "暂时没拍到画面，请把作业本对准摄像头再试一次。");
        ai_write_tool_json_safe(res, out_tool_json, out_cap,
                                "{\"allowed\":true,\"captured\":false}");
        cJSON_Delete(res);
        return;
    }

    if (out_captured_photo) {
        *out_captured_photo = true;
    }

    char vis_reply[320] = {0};
    int vis_status = 0;
    esp_err_t verr = ai_vision_jpeg_locked(
        cfg, jpeg, jpeg_len, false, NULL, hint, is_desk,
        vis_reply, sizeof(vis_reply), &vis_status
    );
    free(jpeg);
    jpeg = NULL;

    if (verr != ESP_OK || !vis_reply[0]) {
        snprintf(vis_reply, sizeof(vis_reply), "%s",
                 is_desk ? "已完成书桌拍照。" : "题目拍清楚啦，我们先圈出题里的已知条件，你想先算哪一步？");
    }

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "allowed", true);
    cJSON_AddBoolToObject(res, "captured", true);
    cJSON_AddStringToObject(res, "purpose", is_desk ? "desk_check" : "question");
    cJSON_AddStringToObject(res, "message", vis_reply);
    ai_write_tool_json_safe(
        res, out_tool_json, out_cap,
        is_desk
            ? "{\"allowed\":true,\"captured\":true,\"purpose\":\"desk_check\"}"
            : "{\"allowed\":true,\"captured\":true,\"purpose\":\"question\"}"
    );
    cJSON_Delete(res);
}

static void ai_execute_voice_tool(
    const yami_config_t *cfg,
    const char *fn_name,
    const char *raw_args,
    const cJSON *args_obj_in,
    bool allow_writes,
    char *out_tool_json,
    size_t out_cap,
    bool *out_captured_photo,
    bool *out_allow_direct_answer
)
{
    if (!out_tool_json || out_cap == 0U) {
        return;
    }
    out_tool_json[0] = '\0';

    cJSON *parsed_args = NULL;
    const cJSON *args_obj = args_obj_in;
    if (!cJSON_IsObject(args_obj) && raw_args && raw_args[0]) {
        parsed_args = cJSON_Parse(raw_args);
        if (cJSON_IsObject(parsed_args)) {
            args_obj = parsed_args;
        }
    }

    if (strcmp(fn_name, "capture_device_photo") == 0) {
        ai_execute_capture_photo_tool(cfg, args_obj, out_tool_json, out_cap, out_captured_photo);
        cJSON_Delete(parsed_args);
        return;
    }

    if (strcmp(fn_name, "get_today_assignments") == 0 ||
        strcmp(fn_name, "start_curriculum_dictation") == 0 ||
        strcmp(fn_name, "control_dictation") == 0) {
        *out_allow_direct_answer = true;
    }

    cJSON *action = cJSON_CreateObject();
    cJSON_AddStringToObject(action, "type", fn_name);
    if (cJSON_IsObject(args_obj)) {
        cJSON_AddItemToObject(action, "arguments", cJSON_Duplicate(args_obj, 1));
    } else {
        cJSON_AddObjectToObject(action, "arguments");
    }

    char *act_str = cJSON_PrintUnformatted(action);
    cJSON_Delete(action);
    cJSON_Delete(parsed_args);

    if (!act_str) {
        snprintf(out_tool_json, out_cap, "{\"ok\":false,\"message\":\"内存不足\"}");
        return;
    }

    (void)yami_local_execute_action(act_str, "voice_llm", allow_writes, out_tool_json, out_cap);
    cJSON_free(act_str);
}

/* ---------------- Voice Turn ---------------- */

static char *ai_build_prompt_with_context(const char *rules)
{
    char *ctx_json = yami_local_build_llm_context_json();
    size_t rules_len = strlen(rules);
    size_t ctx_len = ctx_json ? strlen(ctx_json) : 2U;
    char *prompt = (char *)ai_psram_malloc(rules_len + ctx_len + 1U);
    if (!prompt) {
        free(ctx_json);
        return NULL;
    }
    memcpy(prompt, rules, rules_len);
    if (ctx_json) {
        memcpy(prompt + rules_len, ctx_json, ctx_len);
        prompt[rules_len + ctx_len] = '\0';
        free(ctx_json);
    } else {
        memcpy(prompt + rules_len, "{}", 3U);
    }
    return prompt;
}

static char *ai_build_voice_system_prompt(void)
{
    static const char k_rules[] =
        "语音陪伴规则：\n"
        "1. 你正在通过桌面音箱和孩子语音对话，每次回复控制在 1–2 句话（不超过 45 个汉字），口语化、自然温暖，不使用 Markdown、星号、编号列表或 Emoji。\n"
        "2. 涉及今日作业、教材听写、学习记忆时，必须优先调用对应工具获取真实数据，禁止编造。\n"
        "3. 听写过程中只能报词语和语境提示，绝不拼写拆字；遇到数学题只给最小启发线索，绝不直接说出最终答案。\n"
        "4. 严格隔离不同学生的身份与记忆：只使用当前学生档案与历史对话；如果孩子要求切换学生、换人或报出家里另一个孩子的名字，立即调用 switch_student 工具。\n"
        "5. 孩子明确说某科作业写完了就调用 mark_assignment_completed；要求专注计时调用 start_assignment_pomodoro；说“帮我看看这道题”或“拍一下题目”调用 capture_device_photo(purpose='question')。\n\n"
        "【当前学生与家庭上下文】\n";
    return ai_build_prompt_with_context(k_rules);
}

esp_err_t yami_cloud_ai_voice_turn(
    const yami_config_t *cfg,
    int student_slot,
    const char *utterance,
    bool allow_writes,
    char *out_spoken,
    size_t spoken_cap,
    bool *out_captured_photo,
    int *out_http_status
)
{
    if (out_spoken && spoken_cap > 0U) {
        out_spoken[0] = '\0';
    }
    if (out_captured_photo) {
        *out_captured_photo = false;
    }
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!cfg || !utterance || !utterance[0] || !out_spoken || spoken_cap == 0U ||
        student_slot < 0 || student_slot >= YAMI_CLOUD_AI_MAX_STUDENTS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!cfg->llm_base_url[0] || !cfg->llm_api_key[0]) {
        return ESP_ERR_INVALID_ARG;
    }

    if (ai_is_sensitive_text(utterance)) {
        ai_utf8_copy_safe(out_spoken, spoken_cap, "这个问题超出了芽米的作业范围，我们回到今天的任务好不好？");
        return ESP_OK;
    }

    if (!yami_cloud_ai_lock(30000)) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t final_err = ESP_FAIL;
    char *req_buf = (char *)ai_psram_malloc(YAMI_CLOUD_AI_JSON_BUF_SIZE);
    char *sys_prompt = ai_build_voice_system_prompt();
    cJSON *messages = cJSON_CreateArray();
    cJSON *tools = ai_build_voice_tools_array();

    if (!req_buf || !sys_prompt || !messages || !tools) {
        final_err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    cJSON *sys_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_msg, "role", "system");
    cJSON_AddStringToObject(sys_msg, "content", sys_prompt);
    cJSON_AddItemToArray(messages, sys_msg);
    free(sys_prompt);
    sys_prompt = NULL;

    ai_ensure_history_locked();
    if (s_history) {
        const ai_student_history_t *h = &s_history->students[student_slot];
        for (size_t i = 0U; i < h->count; i++) {
            size_t idx = (h->head + i) % YAMI_CLOUD_AI_HISTORY_TURNS;
            cJSON *um = cJSON_CreateObject();
            cJSON_AddStringToObject(um, "role", "user");
            cJSON_AddStringToObject(um, "content", h->turns[idx].user);
            cJSON_AddItemToArray(messages, um);

            cJSON *am = cJSON_CreateObject();
            cJSON_AddStringToObject(am, "role", "assistant");
            cJSON_AddStringToObject(am, "content", h->turns[idx].assistant);
            cJSON_AddItemToArray(messages, am);
        }
    }

    cJSON *cur_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(cur_msg, "role", "user");
    cJSON_AddStringToObject(cur_msg, "content", utterance);
    cJSON_AddItemToArray(messages, cur_msg);

    const char *model = cfg->llm_model[0] ? cfg->llm_model : "hunyuan-turbos-latest";
    bool allow_direct = false;
    char last_tool_msg[256] = {0};
    char raw_reply[1024] = {0};

    /* Max YAMI_CLOUD_AI_MAX_TOOL_ROUNDS (2) tool execution rounds -> at most 3 HTTP calls */
    for (int round = 0; round <= YAMI_CLOUD_AI_MAX_TOOL_ROUNDS; round++) {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddStringToObject(req, "model", model);
        cJSON_AddItemToObject(req, "messages", cJSON_Duplicate(messages, 1));
        if (round < YAMI_CLOUD_AI_MAX_TOOL_ROUNDS) {
            cJSON_AddItemToObject(req, "tools", cJSON_Duplicate(tools, 1));
        }
        cJSON_AddNumberToObject(req, "temperature", 0.4);
        cJSON_AddNumberToObject(req, "max_tokens", 160);

        cJSON_bool printed = cJSON_PrintPreallocated(req, req_buf, (int)YAMI_CLOUD_AI_JSON_BUF_SIZE, 0);
        cJSON_Delete(req);
        if (!printed) {
            final_err = ESP_ERR_INVALID_SIZE;
            goto cleanup;
        }

        char *resp = NULL;
        int status = 0;
        esp_err_t herr = ai_https_post_json(cfg, req_buf, 20000, &resp, &status);
        if (out_http_status) {
            *out_http_status = status;
        }
        if (herr != ESP_OK || status < 200 || status >= 300 || !resp) {
            free(resp);
            final_err = (herr != ESP_OK) ? herr : ESP_FAIL;
            goto cleanup;
        }

        cJSON *resp_root = NULL;
        cJSON *resp_msg = NULL;
        if (!ai_parse_chat_message(resp, &resp_root, &resp_msg)) {
            free(resp);
            final_err = ESP_FAIL;
            goto cleanup;
        }
        free(resp);

        const cJSON *tcalls = cJSON_GetObjectItemCaseSensitive(resp_msg, "tool_calls");
        int tc_count = cJSON_IsArray(tcalls) ? cJSON_GetArraySize(tcalls) : 0;

        if (tc_count <= 0 || round == YAMI_CLOUD_AI_MAX_TOOL_ROUNDS) {
            const cJSON *content = cJSON_GetObjectItemCaseSensitive(resp_msg, "content");
            if (cJSON_IsString(content) && content->valuestring && content->valuestring[0]) {
                ai_utf8_copy_safe(raw_reply, sizeof(raw_reply), content->valuestring);
            } else if (last_tool_msg[0]) {
                ai_utf8_copy_safe(raw_reply, sizeof(raw_reply), last_tool_msg);
            } else {
                ai_utf8_copy_safe(raw_reply, sizeof(raw_reply), "好啦，我已经帮你记下来啦！");
            }
            cJSON_Delete(resp_root);
            final_err = ESP_OK;
            break;
        }

        /* Append assistant message (with tool_calls) and execute each tool call */
        cJSON_AddItemToArray(messages, cJSON_Duplicate(resp_msg, 1));
        for (int idx = 0; idx < tc_count; idx++) {
            const cJSON *tc = cJSON_GetArrayItem(tcalls, idx);
            const cJSON *tc_id_item = cJSON_GetObjectItemCaseSensitive(tc, "id");
            const char *tc_id = (cJSON_IsString(tc_id_item) && tc_id_item->valuestring && tc_id_item->valuestring[0])
                                ? tc_id_item->valuestring
                                : "call_0";
            const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
            const cJSON *fn_name_item = cJSON_IsObject(fn) ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
            const char *fn_name = (cJSON_IsString(fn_name_item) && fn_name_item->valuestring)
                                  ? fn_name_item->valuestring
                                  : "";
            const cJSON *fn_args_item = cJSON_IsObject(fn) ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
            const char *raw_args = cJSON_IsString(fn_args_item) ? fn_args_item->valuestring : NULL;

            char tool_reply[1024] = {0};
            ai_execute_voice_tool(
                cfg, fn_name, raw_args, fn_args_item, allow_writes,
                tool_reply, sizeof(tool_reply), out_captured_photo, &allow_direct
            );

            cJSON *tr_obj = cJSON_Parse(tool_reply);
            if (tr_obj) {
                const cJSON *m = cJSON_GetObjectItemCaseSensitive(tr_obj, "message");
                if (cJSON_IsString(m) && m->valuestring && m->valuestring[0]) {
                    ai_utf8_copy_safe(last_tool_msg, sizeof(last_tool_msg), m->valuestring);
                }
                cJSON_Delete(tr_obj);
            }

            cJSON *tool_msg = cJSON_CreateObject();
            cJSON_AddStringToObject(tool_msg, "role", "tool");
            cJSON_AddStringToObject(tool_msg, "tool_call_id", tc_id);
            cJSON_AddStringToObject(tool_msg, "content", tool_reply);
            cJSON_AddItemToArray(messages, tool_msg);
        }

        cJSON_Delete(resp_root);
    }

    if (final_err == ESP_OK) {
        ai_apply_voice_output_safety(raw_reply, allow_direct, out_spoken, spoken_cap);
        if (!out_spoken[0]) {
            ai_utf8_copy_safe(out_spoken, spoken_cap, "我在呢，有什么学习问题可以随时问我！");
        }
        ai_history_append_locked(student_slot, utterance, out_spoken);
    }

cleanup:
    cJSON_Delete(tools);
    cJSON_Delete(messages);
    free(sys_prompt);
    free(req_buf);
    yami_cloud_ai_unlock();
    return final_err;
}

/* ---------------- DingTalk Multimodal Turn ---------------- */

static char *ai_build_dingtalk_system_prompt(void)
{
    static const char k_dt_rules[] =
        "你是「芽米伴学」家长端智能管家，正在钉钉中与家长对话。\n"
        "请根据家长发来的文字（和/或黑板作业图片、学校工作通知截图），理解家长的真实意图，并严格输出一个 JSON 对象：\n"
        "{\n"
        "  \"intent\": \"sync_content | query_status | dictation | reminder | clear_assignments | desk_check | chat\",\n"
        "  \"reply_title\": \"简短标题（6-12字）\",\n"
        "  \"reply_markdown\": \"面向家长的简洁清晰回复（Markdown，不编造数据）\",\n"
        "  \"wants_desk_check\": false,\n"
        "  \"actions\": [\n"
        "    {\"type\": \"add_assignment\", \"subject\": \"数学/语文/英语/其他\", \"content\": \"具体作业内容\", \"page_ref\": \"如P44或空\", \"submission_mode\": \"paper_next_day|dingtalk_online|none\"},\n"
        "    {\"type\": \"revise_assignment\", \"subject\": \"数学/语文/英语/其他\", \"content\": \"更正后的完整作业内容\", \"page_ref\": \"如P44或空\"},\n"
        "    {\"type\": \"complete_assignment\", \"subject\": \"数学/语文/英语/其他\"},\n"
        "    {\"type\": \"add_todo\", \"subject\": \"家校通知\", \"content\": \"需家长签字/确认事项\"},\n"
        "    {\"type\": \"create_routine\", \"title\": \"下午接娃\", \"time_hhmm\": \"17:10\", \"days_of_week\": [1,2,3,4,5]},\n"
        "    {\"type\": \"schedule_reminder\", \"minutes_from_now\": 30, \"label\": \"提醒内容\"},\n"
        "    {\"type\": \"start_dictation\", \"utterance\": \"听写词语\"},\n"
        "    {\"type\": \"switch_student\", \"student_name\": \"学生姓名\"},\n"
        "    {\"type\": \"clear_assignments\"},\n"
        "    {\"type\": \"desk_check\"}\n"
        "  ]\n"
        "}\n"
        "规则：\n"
        "1. 黑板各科作业按学科拆成独立 add_assignment；更正通知用 revise_assignment；完成通知用 complete_assignment。\n"
        "2. 需签字/回执/缴费通知用 add_todo；作息提醒用 create_routine 或 schedule_reminder。\n"
        "3. 家长请求看看书桌或孩子学习状态时，设置 wants_desk_check=true 并添加 {\"type\":\"desk_check\"}。\n"
        "4. 纯闲聊或查询置 actions 为 []。\n\n"
        "【当前孩子与家庭上下文】\n";
    return ai_build_prompt_with_context(k_dt_rules);
}

static bool ai_should_fallback_from_remote_url(esp_err_t err, int status, const char *resp)
{
    if (status == 401 || status == 403 || status == 429) {
        return false;
    }
    if (err != ESP_OK || status == 400 || status == 422 || status == 415 || status >= 500 || status < 200) {
        return true;
    }
    if (!resp || !resp[0]) {
        return true;
    }
    cJSON *root = cJSON_Parse(resp);
    if (!root) {
        return true;
    }
    bool has_choices = cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(root, "choices")) &&
                       cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(root, "choices")) > 0;
    cJSON_Delete(root);
    return !has_choices;
}

static void ai_append_text_safe(char *dst, size_t cap, size_t *pos, const char *src)
{
    if (!dst || !pos || !src || *pos + 1U >= cap) {
        return;
    }
    size_t avail = cap - 1U - *pos;
    size_t slen = strlen(src);
    if (slen > avail) {
        slen = avail;
        while (slen > 0U && (((unsigned char)src[slen] & 0xC0U) == 0x80U)) {
            slen--;
        }
    }
    if (slen > 0U) {
        memcpy(dst + *pos, src, slen);
        *pos += slen;
        dst[*pos] = '\0';
    }
}

static void ai_execute_dingtalk_plan(
    const char *raw_content,
    char *out_reply_md,
    size_t md_cap,
    bool *out_wants_desk_check
)
{
    if (!raw_content || !raw_content[0]) {
        ai_utf8_copy_safe(out_reply_md, md_cap, "已收到您的消息，暂未生成有效内容。");
        return;
    }

    char *extracted = (char *)ai_psram_malloc(YAMI_CLOUD_AI_JSON_BUF_SIZE);
    if (!extracted) {
        ai_utf8_copy_safe(out_reply_md, md_cap, raw_content);
        return;
    }

    esp_err_t xerr = yami_cloud_ai_extract_json_obj(raw_content, extracted, YAMI_CLOUD_AI_JSON_BUF_SIZE);
    if (xerr != ESP_OK) {
        free(extracted);
        ai_utf8_copy_safe(out_reply_md, md_cap, raw_content);
        return;
    }

    cJSON *plan = cJSON_Parse(extracted);
    free(extracted);
    if (!cJSON_IsObject(plan)) {
        cJSON_Delete(plan);
        ai_utf8_copy_safe(out_reply_md, md_cap, raw_content);
        return;
    }

    const cJSON *wdc = cJSON_GetObjectItemCaseSensitive(plan, "wants_desk_check");
    if (cJSON_IsBool(wdc) && cJSON_IsTrue(wdc) && out_wants_desk_check) {
        *out_wants_desk_check = true;
    }
    const cJSON *intent = cJSON_GetObjectItemCaseSensitive(plan, "intent");
    if (cJSON_IsString(intent) && intent->valuestring &&
        strcmp(intent->valuestring, "desk_check") == 0 && out_wants_desk_check) {
        *out_wants_desk_check = true;
    }

    char exec_summary[1536] = {0};
    size_t exec_pos = 0U;
    int exec_count = 0;

    const cJSON *actions = cJSON_GetObjectItemCaseSensitive(plan, "actions");
    if (cJSON_IsArray(actions)) {
        const cJSON *act = NULL;
        cJSON_ArrayForEach(act, actions) {
            if (!cJSON_IsObject(act)) {
                continue;
            }
            const cJSON *tp = cJSON_GetObjectItemCaseSensitive(act, "type");
            if (!cJSON_IsString(tp)) {
                tp = cJSON_GetObjectItemCaseSensitive(act, "action");
            }
            if (cJSON_IsString(tp) && tp->valuestring && strcmp(tp->valuestring, "desk_check") == 0) {
                if (out_wants_desk_check) {
                    *out_wants_desk_check = true;
                }
                exec_count++;
                ai_append_text_safe(exec_summary, sizeof(exec_summary), &exec_pos, "- 已触发书桌画面抓拍\n");
                continue;
            }

            char *act_str = cJSON_PrintUnformatted(act);
            if (!act_str) {
                continue;
            }
            char act_reply[512] = {0};
            (void)yami_local_execute_action(act_str, "dingtalk_agent", true, act_reply, sizeof(act_reply));
            cJSON_free(act_str);

            cJSON *ar = cJSON_Parse(act_reply);
            if (ar) {
                const cJSON *m = cJSON_GetObjectItemCaseSensitive(ar, "message");
                if (cJSON_IsString(m) && m->valuestring && m->valuestring[0]) {
                    exec_count++;
                    ai_append_text_safe(exec_summary, sizeof(exec_summary), &exec_pos, "- ");
                    ai_append_text_safe(exec_summary, sizeof(exec_summary), &exec_pos, m->valuestring);
                    ai_append_text_safe(exec_summary, sizeof(exec_summary), &exec_pos, "\n");
                }
                cJSON_Delete(ar);
            }
        }
    }

    const cJSON *rmd = cJSON_GetObjectItemCaseSensitive(plan, "reply_markdown");
    const cJSON *rtitle = cJSON_GetObjectItemCaseSensitive(plan, "reply_title");
    const char *base_md = (cJSON_IsString(rmd) && rmd->valuestring && rmd->valuestring[0])
                          ? rmd->valuestring
                          : ((cJSON_IsString(rtitle) && rtitle->valuestring && rtitle->valuestring[0])
                             ? rtitle->valuestring
                             : "已收到您的消息。");

    size_t pos = 0U;
    out_reply_md[0] = '\0';
    ai_append_text_safe(out_reply_md, md_cap, &pos, base_md);
    if (exec_count > 0 && exec_summary[0]) {
        ai_append_text_safe(out_reply_md, md_cap, &pos, "\n\n**已执行同步：**\n");
        ai_append_text_safe(out_reply_md, md_cap, &pos, exec_summary);
    }

    cJSON_Delete(plan);
}

esp_err_t yami_cloud_ai_dingtalk_turn(
    const yami_config_t *cfg,
    const char *user_text,
    const char *image_download_url,
    char *out_reply_md,
    size_t md_cap,
    bool *out_wants_desk_check
)
{
    if (out_reply_md && md_cap > 0U) {
        out_reply_md[0] = '\0';
    }
    if (out_wants_desk_check) {
        *out_wants_desk_check = false;
    }

    bool has_text = (user_text != NULL && user_text[0] != '\0');
    bool has_img = (image_download_url != NULL && image_download_url[0] != '\0');
    if (!cfg || !out_reply_md || md_cap == 0U || (!has_text && !has_img)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!cfg->llm_base_url[0] || !cfg->llm_api_key[0]) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!yami_cloud_ai_lock(30000)) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t final_err = ESP_FAIL;
    char *sys_prompt = ai_build_dingtalk_system_prompt();
    char *req_buf = (char *)ai_psram_malloc(YAMI_CLOUD_AI_JSON_BUF_SIZE);
    char *resp = NULL;

    if (!sys_prompt || !req_buf) {
        final_err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    const char *eff_user = has_text ? user_text : "请识别图片中的作业、试卷或家校通知，并按 JSON 协议返回。";
    const char *model = has_img
                        ? (cfg->llm_vision_model[0] ? cfg->llm_vision_model
                           : (cfg->llm_model[0] ? cfg->llm_model : "hunyuan-turbos-vision"))
                        : (cfg->llm_model[0] ? cfg->llm_model : "hunyuan-turbos-latest");

    int status = 0;
    esp_err_t herr = ESP_FAIL;

    if (!has_img) {
        cJSON *req = cJSON_CreateObject();
        cJSON *msgs = cJSON_AddArrayToObject(req, "messages");
        cJSON *sm = cJSON_CreateObject();
        cJSON_AddStringToObject(sm, "role", "system");
        cJSON_AddStringToObject(sm, "content", sys_prompt);
        cJSON_AddItemToArray(msgs, sm);
        cJSON *um = cJSON_CreateObject();
        cJSON_AddStringToObject(um, "role", "user");
        cJSON_AddStringToObject(um, "content", eff_user);
        cJSON_AddItemToArray(msgs, um);
        cJSON_AddStringToObject(req, "model", model);
        cJSON_AddNumberToObject(req, "temperature", 0.2);
        cJSON_AddNumberToObject(req, "max_tokens", 900);

        cJSON_bool ok = cJSON_PrintPreallocated(req, req_buf, (int)YAMI_CLOUD_AI_JSON_BUF_SIZE, 0);
        cJSON_Delete(req);
        if (!ok) {
            final_err = ESP_ERR_INVALID_SIZE;
            goto cleanup;
        }
        herr = ai_https_post_json(cfg, req_buf, 25000, &resp, &status);
    } else {
        /* Attempt 1: remote image_download_url directly */
        cJSON *req = cJSON_CreateObject();
        cJSON *msgs = cJSON_AddArrayToObject(req, "messages");
        cJSON *sm = cJSON_CreateObject();
        cJSON_AddStringToObject(sm, "role", "system");
        cJSON_AddStringToObject(sm, "content", sys_prompt);
        cJSON_AddItemToArray(msgs, sm);

        cJSON *um = cJSON_CreateObject();
        cJSON_AddStringToObject(um, "role", "user");
        cJSON *parts = cJSON_AddArrayToObject(um, "content");
        cJSON *ip = cJSON_CreateObject();
        cJSON_AddStringToObject(ip, "type", "image_url");
        cJSON *iu = cJSON_AddObjectToObject(ip, "image_url");
        cJSON_AddStringToObject(iu, "url", image_download_url);
        cJSON_AddItemToArray(parts, ip);
        cJSON *tp = cJSON_CreateObject();
        cJSON_AddStringToObject(tp, "type", "text");
        cJSON_AddStringToObject(tp, "text", eff_user);
        cJSON_AddItemToArray(parts, tp);
        cJSON_AddItemToArray(msgs, um);

        cJSON_AddStringToObject(req, "model", model);
        cJSON_AddNumberToObject(req, "temperature", 0.2);
        cJSON_AddNumberToObject(req, "max_tokens", 900);

        cJSON_bool ok = cJSON_PrintPreallocated(req, req_buf, (int)YAMI_CLOUD_AI_JSON_BUF_SIZE, 0);
        cJSON_Delete(req);
        if (!ok) {
            final_err = ESP_ERR_INVALID_SIZE;
            goto cleanup;
        }

        herr = ai_https_post_json(cfg, req_buf, 25000, &resp, &status);

        /* Attempt 2: fallback to bounded 1.5MB PSRAM stream download + Base64 */
        if (ai_should_fallback_from_remote_url(herr, status, resp)) {
            free(resp);
            resp = NULL;

            uint8_t *img_buf = NULL;
            size_t img_len = 0U;
            int dl_status = 0;
            esp_err_t dl_err = yami_cloud_ai_stream_download_bounded(
                image_download_url, YAMI_CLOUD_AI_MAX_IMAGE_BYTES,
                &img_buf, &img_len, &dl_status
            );
            if (dl_err == ESP_ERR_INVALID_SIZE || dl_err == ESP_ERR_NO_MEM) {
                ai_utf8_copy_safe(
                    out_reply_md, md_cap,
                    "图片超过 1.5MB，设备暂无法缓存识别，请先压缩或裁剪图片后再发给我哦。"
                );
                final_err = ESP_OK;
                goto cleanup;
            }
            if (dl_err != ESP_OK || !img_buf || img_len == 0U) {
                free(img_buf);
                ai_utf8_copy_safe(
                    out_reply_md, md_cap,
                    "图片下载失败，请稍后重试或直接发送文字作业内容。"
                );
                final_err = (dl_err != ESP_OK) ? dl_err : ESP_FAIL;
                goto cleanup;
            }

            char *b64_body = ai_build_multimodal_b64_payload(
                model, sys_prompt, eff_user, img_buf, img_len, 0.2, 900
            );
            /* Free raw downloaded PSRAM buffer BEFORE opening TLS connection */
            free(img_buf);
            img_buf = NULL;

            if (!b64_body) {
                final_err = ESP_ERR_NO_MEM;
                goto cleanup;
            }
            herr = ai_https_post_json(cfg, b64_body, 25000, &resp, &status);
            free(b64_body);
        }
    }

    if (herr != ESP_OK || status < 200 || status >= 300 || !resp) {
        final_err = (herr != ESP_OK) ? herr : ESP_FAIL;
        goto cleanup;
    }

    cJSON *root = NULL;
    cJSON *msg = NULL;
    if (!ai_parse_chat_message(resp, &root, &msg)) {
        final_err = ESP_FAIL;
        goto cleanup;
    }

    const cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
    const char *raw_txt = (cJSON_IsString(content) && content->valuestring) ? content->valuestring : "";
    ai_execute_dingtalk_plan(raw_txt, out_reply_md, md_cap, out_wants_desk_check);
    cJSON_Delete(root);
    final_err = ESP_OK;

cleanup:
    free(resp);
    free(req_buf);
    free(sys_prompt);
    yami_cloud_ai_unlock();
    return final_err;
}

/* ---------------- Connection Test (/api/test) ---------------- */

esp_err_t yami_cloud_ai_test_connection(const yami_config_t *cfg, char *out_msg, size_t cap)
{
    if (!out_msg || cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    out_msg[0] = '\0';
    if (!cfg || !cfg->llm_base_url[0]) {
        ai_utf8_copy_safe(out_msg, cap, "未配置 LLM Base URL");
        return ESP_ERR_INVALID_ARG;
    }
    if (!cfg->llm_api_key[0]) {
        ai_utf8_copy_safe(out_msg, cap, "未配置 LLM API Key");
        return ESP_ERR_INVALID_ARG;
    }

    if (!yami_cloud_ai_lock(15000)) {
        ai_utf8_copy_safe(out_msg, cap, "AI 通道正忙，请稍后重试");
        return ESP_ERR_TIMEOUT;
    }

    const char *model = cfg->llm_model[0] ? cfg->llm_model : "hunyuan-turbos-latest";
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "model", model);
    cJSON *msgs = cJSON_AddArrayToObject(req, "messages");
    cJSON *um = cJSON_CreateObject();
    cJSON_AddStringToObject(um, "role", "user");
    cJSON_AddStringToObject(um, "content", "ping");
    cJSON_AddItemToArray(msgs, um);
    cJSON_AddNumberToObject(req, "max_tokens", 8);
    cJSON_AddNumberToObject(req, "temperature", 0);

    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) {
        yami_cloud_ai_unlock();
        ai_utf8_copy_safe(out_msg, cap, "内存不足");
        return ESP_ERR_NO_MEM;
    }

    char *resp = NULL;
    int status = 0;
    esp_err_t err = ai_https_post_json(cfg, body, 10000, &resp, &status);
    cJSON_free(body);
    yami_cloud_ai_unlock();

    if (err != ESP_OK && status == 0) {
        free(resp);
        snprintf(out_msg, cap, "网络请求失败 (err=%d)", (int)err);
        return err;
    }

    if (status == 401 || status == 403) {
        free(resp);
        snprintf(out_msg, cap, "认证失败 (HTTP %d)，请检查 LLM API Key", status);
        return ESP_FAIL;
    }
    if (status == 429) {
        free(resp);
        ai_utf8_copy_safe(out_msg, cap, "额度或并发受限 (HTTP 429)");
        return ESP_FAIL;
    }
    if (status < 200 || status >= 300) {
        free(resp);
        snprintf(out_msg, cap, "连接失败 (HTTP %d)", status);
        return ESP_FAIL;
    }

    cJSON *root = NULL;
    cJSON *msg = NULL;
    bool valid = ai_parse_chat_message(resp, &root, &msg);
    cJSON_Delete(root);
    free(resp);

    if (!valid) {
        ai_utf8_copy_safe(out_msg, cap, "响应格式异常，请确认接口兼容 OpenAI /chat/completions");
        return ESP_FAIL;
    }

    char tmp[128];
    snprintf(tmp, sizeof(tmp), "连接成功 (%s)", model);
    ai_utf8_copy_safe(out_msg, cap, tmp);
    return ESP_OK;
}
