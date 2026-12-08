// SPDX-License-Identifier: Apache-2.0
#include "yami_cloud_tc3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "yami_ws_codec.h"

#ifndef YAMI_HOST_TEST
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include "yami_ws.h"
#endif

#define YAMI_MIN_SYNCED_EPOCH      1700000000LL
#define YAMI_TC_MAX_HTTP_RESP      (1572864U) /* 1.5 MB */
#define YAMI_TC_TTS_CHUNK_BYTES    2048U
#define YAMI_TC_WS_RX_BUF_BYTES    32768U

#ifndef YAMI_HOST_TEST
static const char *TAG = "yami_tc3";
#endif

static uint32_t s_sid_counter = 1U;

#ifdef YAMI_HOST_TEST
static bool s_host_time_set = false;
static int64_t s_host_time_epoch = 0;

static yami_tc_host_http_fn s_host_http_fn = NULL;
static void *s_host_http_ctx = NULL;

static yami_tc_host_ws_connect_fn s_host_ws_connect = NULL;
static yami_tc_host_ws_recv_fn s_host_ws_recv = NULL;
static yami_tc_host_ws_close_fn s_host_ws_close = NULL;
static void *s_host_ws_ctx = NULL;

void yami_tc_host_set_time(int64_t now_epoch)
{
    s_host_time_epoch = now_epoch;
    s_host_time_set = true;
}

void yami_tc_host_clear_time(void)
{
    s_host_time_set = false;
    s_host_time_epoch = 0;
}

void yami_tc_host_set_http_mock(yami_tc_host_http_fn fn, void *user_ctx)
{
    s_host_http_fn = fn;
    s_host_http_ctx = user_ctx;
}

void yami_tc_host_set_ws_mock(
    yami_tc_host_ws_connect_fn connect_fn,
    yami_tc_host_ws_recv_fn recv_fn,
    yami_tc_host_ws_close_fn close_fn,
    void *ctx
)
{
    s_host_ws_connect = connect_fn;
    s_host_ws_recv = recv_fn;
    s_host_ws_close = close_fn;
    s_host_ws_ctx = ctx;
}
#endif

static int64_t tc_now_epoch(void)
{
#ifdef YAMI_HOST_TEST
    if (s_host_time_set) {
        return s_host_time_epoch;
    }
#endif
    return (int64_t)time(NULL);
}

void yami_time_sntp_start(void)
{
#ifndef YAMI_HOST_TEST
    if (!esp_sntp_enabled()) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "ntp.aliyun.com");
        esp_sntp_init();
        ESP_LOGI(TAG, "SNTP started (ntp.aliyun.com)");
    }
#endif
}

bool yami_time_is_synced(void)
{
    return tc_now_epoch() >= YAMI_MIN_SYNCED_EPOCH;
}

static void *tc_psram_malloc(size_t sz)
{
#ifdef YAMI_HOST_TEST
    return malloc(sz);
#else
    return heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
}

#ifndef YAMI_HOST_TEST
static void *tc_psram_realloc(void *ptr, size_t sz)
{
    return heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
#endif

static uint32_t tc_next_rand(void)
{
    uint32_t seq = s_sid_counter++;
#ifdef YAMI_HOST_TEST
    return seq ^ 0x5A5A1234U;
#else
    return esp_random() ^ seq;
#endif
}

static void tc_gen_session_id(char out[64], int64_t ts)
{
    snprintf(out, 64, "yami-%lld-%08x", (long long)ts, (unsigned)tc_next_rand());
}

/* ---------------- HTTPS POST Helper ---------------- */

#ifndef YAMI_HOST_TEST
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool oom;
} tc_http_buf_t;

static esp_err_t tc_http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || !evt->user_data || evt->data_len <= 0) {
        return ESP_OK;
    }
    tc_http_buf_t *hb = (tc_http_buf_t *)evt->user_data;
    if (hb->oom) {
        return ESP_ERR_NO_MEM;
    }
    size_t add = (size_t)evt->data_len;
    if (hb->len + add + 1U > YAMI_TC_MAX_HTTP_RESP) {
        hb->oom = true;
        return ESP_ERR_NO_MEM;
    }
    if (hb->len + add + 1U > hb->cap) {
        size_t new_cap = hb->cap > 0U ? hb->cap : 4096U;
        while (new_cap < hb->len + add + 1U) {
            new_cap *= 2U;
        }
        if (new_cap > YAMI_TC_MAX_HTTP_RESP) {
            new_cap = YAMI_TC_MAX_HTTP_RESP;
        }
        char *nb = (char *)tc_psram_realloc(hb->buf, new_cap);
        if (!nb) {
            hb->oom = true;
            return ESP_ERR_NO_MEM;
        }
        hb->buf = nb;
        hb->cap = new_cap;
    }
    memcpy(hb->buf + hb->len, evt->data, add);
    hb->len += add;
    hb->buf[hb->len] = '\0';
    return ESP_OK;
}
#endif

static esp_err_t tc3_https_post(
    const yami_config_t *cfg,
    const char *service,
    const char *host,
    const char *action,
    const char *version,
    const char *body,
    int timeout_ms,
    char **out_resp,
    int *out_http_status
)
{
    *out_resp = NULL;
    if (out_http_status) {
        *out_http_status = 0;
    }

    int64_t ts = tc_now_epoch();
    if (ts < YAMI_MIN_SYNCED_EPOCH) {
        return ESP_ERR_INVALID_STATE;
    }

    char auth[512];
    esp_err_t serr = yami_tc3_sign_request(
        service,
        host,
        action,
        body,
        ts,
        cfg->tc_secret_id,
        cfg->tc_secret_key,
        auth,
        sizeof(auth)
    );
    if (serr != ESP_OK) {
        return serr;
    }

    char url[160];
    int ulen = snprintf(url, sizeof(url), "https://%s/", host);
    if (ulen <= 0 || (size_t)ulen >= sizeof(url)) {
        return ESP_ERR_INVALID_ARG;
    }

    char ts_str[32];
    snprintf(ts_str, sizeof(ts_str), "%lld", (long long)ts);
    const char *region = "ap-beijing";

#ifdef YAMI_HOST_TEST
    (void)timeout_ms;
    if (!s_host_http_fn) {
        return ESP_FAIL;
    }
    int status = 0;
    int rc = s_host_http_fn(
        url, auth, action, version, region, ts_str, body, out_resp, &status, s_host_http_ctx
    );
    if (out_http_status) {
        *out_http_status = status;
    }
    return rc == 0 ? ESP_OK : ESP_FAIL;
#else
    tc_http_buf_t hb = {
        .buf = (char *)tc_psram_malloc(4096U),
        .len = 0U,
        .cap = 4096U,
        .oom = false,
    };
    if (!hb.buf) {
        return ESP_ERR_NO_MEM;
    }
    hb.buf[0] = '\0';

    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms > 0 ? timeout_ms : 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .event_handler = tc_http_event_handler,
        .user_data = &hb,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        free(hb.buf);
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Content-Type", "application/json; charset=utf-8");
    esp_http_client_set_header(client, "Host", host);
    esp_http_client_set_header(client, "X-TC-Action", action);
    esp_http_client_set_header(client, "X-TC-Timestamp", ts_str);
    esp_http_client_set_header(client, "X-TC-Version", version);
    esp_http_client_set_header(client, "X-TC-Region", region);
    esp_http_client_set_post_field(client, body, (int)strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK || hb.oom) {
        free(hb.buf);
        return hb.oom ? ESP_ERR_NO_MEM : err;
    }
    *out_resp = hb.buf;
    return ESP_OK;
#endif
}

/* ---------------- ASR Client ---------------- */

static void trim_copy_utf8(const char *src, char *dst, size_t dst_cap)
{
    if (!dst || dst_cap == 0U) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') {
        src++;
    }
    size_t len = strlen(src);
    while (len > 0U &&
           (src[len - 1U] == ' ' || src[len - 1U] == '\t' ||
            src[len - 1U] == '\r' || src[len - 1U] == '\n')) {
        len--;
    }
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

esp_err_t yami_tc_asr_pcm(
    const yami_config_t *cfg,
    const uint8_t *pcm,
    size_t pcm_len,
    char *out_text,
    size_t text_cap,
    int *out_http_status
)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (out_text && text_cap > 0U) {
        out_text[0] = '\0';
    }
    if (!cfg || !pcm || pcm_len == 0U || !out_text || text_cap == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!yami_time_is_synced()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!cfg->tc_secret_id[0] || !cfg->tc_secret_key[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pcm_len > (16U * 1024U * 1024U)) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint32_t wav_len = 44U + (uint32_t)pcm_len;
    size_t b64_cap = (((size_t)wav_len + 2U) / 3U) * 4U + 1U;
    static const char k_prefix[] =
        "{\"EngSerViceType\":\"16k_zh\",\"SourceType\":1,\"VoiceFormat\":\"wav\",\"Data\":\"";
    size_t prefix_len = sizeof(k_prefix) - 1U;
    char suffix[64];
    int suffix_len = snprintf(suffix, sizeof(suffix), "\",\"DataLen\":%u}", (unsigned)wav_len);
    if (suffix_len <= 0 || (size_t)suffix_len >= sizeof(suffix)) {
        return ESP_FAIL;
    }

    size_t body_cap = prefix_len + b64_cap + (size_t)suffix_len + 1U;
    char *body = (char *)tc_psram_malloc(body_cap);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(body, k_prefix, prefix_len);

    uint8_t wav_hdr[44];
    yami_tc_write_wav_header(wav_hdr, (uint32_t)pcm_len, 16000U);

    yami_tc_b64_stream_t b64;
    yami_tc_b64_stream_init(&b64, body + prefix_len, b64_cap);
    size_t b64_written = 0U;
    if (yami_tc_b64_stream_update(&b64, wav_hdr, sizeof(wav_hdr)) != ESP_OK ||
        yami_tc_b64_stream_update(&b64, pcm, pcm_len) != ESP_OK ||
        yami_tc_b64_stream_finish(&b64, &b64_written) != ESP_OK) {
        free(body);
        return ESP_FAIL;
    }
    memcpy(body + prefix_len + b64_written, suffix, (size_t)suffix_len + 1U);

    char *resp = NULL;
    int status = 0;
    esp_err_t err = tc3_https_post(
        cfg,
        "asr",
        "asr.tencentcloudapi.com",
        "SentenceRecognition",
        "2019-06-14",
        body,
        12000,
        &resp,
        &status
    );
    free(body);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK || !resp) {
        free(resp);
        return err != ESP_OK ? err : ESP_FAIL;
    }
    if (status != 200) {
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) {
        return ESP_FAIL;
    }
    cJSON *robj = cJSON_GetObjectItemCaseSensitive(root, "Response");
    if (!robj || cJSON_GetObjectItemCaseSensitive(robj, "Error") != NULL) {
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    const char *res_str = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(robj, "Result"));
    if (res_str) {
        trim_copy_utf8(res_str, out_text, text_cap);
    }
    cJSON_Delete(root);
    return ESP_OK;
}

/* ---------------- TTS Client (WSS + HTTP) ---------------- */

static int count_ascii_letters_and_codepoints(const char *s, int *out_codepoints)
{
    int letters = 0;
    int cps = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p & 0xC0U) != 0x80U) {
            cps++;
        }
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) {
            letters++;
        }
    }
    if (out_codepoints) {
        *out_codepoints = cps;
    }
    return letters;
}

static bool feed_pcm_chunked(
    const uint8_t *pcm,
    size_t len,
    uint8_t *pending_byte,
    bool *has_pending,
    bool (*write_pcm_cb)(const void *pcm, size_t len, void *ctx),
    bool (*is_cancelled_cb)(void *ctx),
    void *ctx,
    bool *out_cancelled
)
{
    if (!pcm || len == 0U) {
        return true;
    }
    size_t off = 0U;
    if (*has_pending) {
        uint8_t pair[2] = {*pending_byte, pcm[0]};
        *has_pending = false;
        if (is_cancelled_cb && is_cancelled_cb(ctx)) {
            if (out_cancelled) *out_cancelled = true;
            return false;
        }
        if (!write_pcm_cb(pair, 2U, ctx)) {
            return false;
        }
        off = 1U;
    }
    size_t rem = len - off;
    if ((rem & 1U) != 0U) {
        *pending_byte = pcm[len - 1U];
        *has_pending = true;
        rem -= 1U;
    }
    while (rem > 0U) {
        if (is_cancelled_cb && is_cancelled_cb(ctx)) {
            if (out_cancelled) *out_cancelled = true;
            return false;
        }
        size_t step = (rem > YAMI_TC_TTS_CHUNK_BYTES) ? YAMI_TC_TTS_CHUNK_BYTES : rem;
        if (!write_pcm_cb(pcm + off, step, ctx)) {
            return false;
        }
        off += step;
        rem -= step;
    }
    return true;
}

static esp_err_t tts_play_ws(
    const yami_config_t *cfg,
    const char *app_id,
    const char *text,
    bool (*write_pcm_cb)(const void *pcm, size_t len, void *ctx),
    bool (*is_cancelled_cb)(void *ctx),
    void *ctx,
    int *out_http_status
)
{
    char *ws_url = (char *)tc_psram_malloc(YAMI_WS_HANDSHAKE_BUF_SIZE);
    uint8_t *rx_buf = (uint8_t *)tc_psram_malloc(YAMI_TC_WS_RX_BUF_BYTES);
    if (!ws_url || !rx_buf) {
        free(ws_url);
        free(rx_buf);
        return ESP_ERR_NO_MEM;
    }

    int64_t ts = tc_now_epoch();
    char sid[64];
    tc_gen_session_id(sid, ts);
    esp_err_t err = yami_tc_build_tts_ws_url(
        app_id,
        cfg->tc_secret_id,
        cfg->tc_secret_key,
        cfg->tc_voice_type,
        text,
        sid,
        ts,
        ws_url,
        YAMI_WS_HANDSHAKE_BUF_SIZE
    );
    if (err != ESP_OK) {
        free(ws_url);
        free(rx_buf);
        return err;
    }

#ifdef YAMI_HOST_TEST
    if (!s_host_ws_connect || !s_host_ws_recv || !s_host_ws_close) {
        free(ws_url);
        free(rx_buf);
        return ESP_FAIL;
    }
    if (s_host_ws_connect(ws_url, s_host_ws_ctx) != 0) {
        free(ws_url);
        free(rx_buf);
        return ESP_FAIL;
    }
#else
    yami_ws_t ws = {.sock = -1, .connected = false, .tls = NULL};
    if (yami_ws_connect_url(&ws, ws_url, NULL, 5000) != 0) {
        free(ws_url);
        free(rx_buf);
        return ESP_FAIL;
    }
#endif
    free(ws_url);

    if (out_http_status) {
        *out_http_status = 101;
    }

    bool cancelled = false;
    bool got_audio = false;
    bool got_final = false;
    bool got_err = false;
    uint8_t pending_byte = 0;
    bool has_pending = false;
    int idle_ms = 0;

    for (;;) {
        if (is_cancelled_cb && is_cancelled_cb(ctx)) {
            cancelled = true;
            break;
        }
        uint8_t opcode = 0;
        size_t rx_len = 0;
#ifdef YAMI_HOST_TEST
        int rc = s_host_ws_recv(&opcode, rx_buf, YAMI_TC_WS_RX_BUF_BYTES, &rx_len, s_host_ws_ctx);
#else
        int rc = yami_ws_recv_frame(&ws, &opcode, rx_buf, YAMI_TC_WS_RX_BUF_BYTES, &rx_len, 250);
#endif
        if (rc == 0) {
            idle_ms += 250;
            if (idle_ms >= 15000) {
                got_err = true;
                break;
            }
            continue;
        }
        if (rc < 0) {
            break;
        }
        idle_ms = 0;

        if (opcode == YAMI_WS_OP_BINARY && rx_len > 0U) {
            got_audio = true;
            if (!feed_pcm_chunked(
                    rx_buf,
                    rx_len,
                    &pending_byte,
                    &has_pending,
                    write_pcm_cb,
                    is_cancelled_cb,
                    ctx,
                    &cancelled)) {
                break;
            }
        } else if (opcode == YAMI_WS_OP_TEXT && rx_len > 0U) {
            cJSON *msg = cJSON_ParseWithLength((const char *)rx_buf, rx_len);
            if (msg) {
                cJSON *code = cJSON_GetObjectItemCaseSensitive(msg, "code");
                cJSON *fin = cJSON_GetObjectItemCaseSensitive(msg, "final");
                if (cJSON_IsNumber(code) && code->valueint != 0) {
                    got_err = true;
                    if (out_http_status) {
                        *out_http_status = 400;
                    }
                    cJSON_Delete(msg);
                    break;
                }
                if (cJSON_IsNumber(fin) && fin->valueint == 1) {
                    got_final = true;
                    if (out_http_status) {
                        *out_http_status = 200;
                    }
                    cJSON_Delete(msg);
                    break;
                }
                cJSON_Delete(msg);
            }
        }
    }

#ifdef YAMI_HOST_TEST
    s_host_ws_close(s_host_ws_ctx);
#else
    yami_ws_close(&ws);
#endif
    free(rx_buf);

    if (cancelled) {
        return ESP_OK;
    }
    if (got_err) {
        return ESP_FAIL;
    }
    if (got_final || got_audio) {
        if (out_http_status && *out_http_status == 101) {
            *out_http_status = 200;
        }
        return ESP_OK;
    }
    return ESP_FAIL;
}

static esp_err_t tts_play_http(
    const yami_config_t *cfg,
    const char *spoken,
    bool (*write_pcm_cb)(const void *pcm, size_t len, void *ctx),
    bool (*is_cancelled_cb)(void *ctx),
    void *ctx,
    int *out_http_status
)
{
    int cps = 0;
    int letters = count_ascii_letters_and_codepoints(spoken, &cps);
    int half_cps = cps / 2;
    int threshold = (half_cps > 6) ? half_cps : 6;
    int primary_lang = (letters >= threshold) ? 2 : 1;

    char sid[64];
    tc_gen_session_id(sid, tc_now_epoch());

    cJSON *payload = cJSON_CreateObject();
    if (!payload) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(payload, "Text", spoken);
    cJSON_AddStringToObject(payload, "SessionId", sid);
    cJSON_AddNumberToObject(payload, "Volume", 8);
    cJSON_AddNumberToObject(payload, "Speed", 0);
    cJSON_AddNumberToObject(payload, "VoiceType", cfg->tc_voice_type > 0 ? cfg->tc_voice_type : 101001);
    cJSON_AddNumberToObject(payload, "PrimaryLanguage", primary_lang);
    cJSON_AddNumberToObject(payload, "SampleRate", 16000);
    cJSON_AddStringToObject(payload, "Codec", "pcm");

    char *body = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    char *resp = NULL;
    int status = 0;
    esp_err_t err = tc3_https_post(
        cfg,
        "tts",
        "tts.tencentcloudapi.com",
        "TextToVoice",
        "2019-08-23",
        body,
        12000,
        &resp,
        &status
    );
    free(body);
    if (out_http_status) {
        *out_http_status = status;
    }
    if (err != ESP_OK || !resp) {
        free(resp);
        return err != ESP_OK ? err : ESP_FAIL;
    }
    if (status != 200) {
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) {
        return ESP_FAIL;
    }
    cJSON *robj = cJSON_GetObjectItemCaseSensitive(root, "Response");
    if (!robj || cJSON_GetObjectItemCaseSensitive(robj, "Error") != NULL) {
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    const char *audio_b64 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(robj, "Audio"));
    if (!audio_b64 || audio_b64[0] == '\0') {
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    size_t b64_len = strlen(audio_b64);
    size_t pcm_cap = (b64_len / 4U + 1U) * 3U + 4U;
    uint8_t *pcm = (uint8_t *)tc_psram_malloc(pcm_cap);
    if (!pcm) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    size_t pcm_len = 0U;
    esp_err_t derr = yami_tc_base64_decode(audio_b64, b64_len, pcm, pcm_cap, &pcm_len);
    cJSON_Delete(root);
    if (derr != ESP_OK) {
        free(pcm);
        return derr;
    }

    pcm_len &= ~(size_t)1U;
    yami_tc_boost_pcm_loudness((int16_t *)(void *)pcm, pcm_len / 2U);

    size_t off = 0U;
    while (off < pcm_len) {
        if (is_cancelled_cb && is_cancelled_cb(ctx)) {
            break;
        }
        size_t step = (pcm_len - off > YAMI_TC_TTS_CHUNK_BYTES) ? YAMI_TC_TTS_CHUNK_BYTES : (pcm_len - off);
        if (!write_pcm_cb(pcm + off, step, ctx)) {
            break;
        }
        off += step;
    }

    free(pcm);
    return ESP_OK;
}

esp_err_t yami_tc_tts_play(
    const yami_config_t *cfg,
    const char *text,
    bool (*write_pcm_cb)(const void *pcm, size_t len, void *ctx),
    bool (*is_cancelled_cb)(void *ctx),
    void *ctx,
    int *out_http_status
)
{
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (!cfg || !text || !write_pcm_cb) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!yami_time_is_synced()) {
        return ESP_ERR_INVALID_STATE;
    }

    size_t norm_cap = strlen(text) * 4U + 64U;
    char *norm = (char *)tc_psram_malloc(norm_cap);
    if (!norm) {
        return ESP_ERR_NO_MEM;
    }
    (void)yami_tc_normalize_cn_tts(text, norm, norm_cap);

    char *spoken = (char *)tc_psram_malloc(norm_cap);
    if (!spoken) {
        free(norm);
        return ESP_ERR_NO_MEM;
    }
    trim_copy_utf8(norm, spoken, norm_cap);
    free(norm);

    if (spoken[0] == '\0') {
        free(spoken);
        return ESP_OK;
    }
    if (!cfg->tc_secret_id[0] || !cfg->tc_secret_key[0]) {
        free(spoken);
        return ESP_ERR_INVALID_ARG;
    }

    char app_id_clean[32];
    trim_copy_utf8(cfg->tc_app_id, app_id_clean, sizeof(app_id_clean));

    esp_err_t err;
    if (app_id_clean[0] != '\0') {
        err = tts_play_ws(cfg, app_id_clean, text, write_pcm_cb, is_cancelled_cb, ctx, out_http_status);
        if (err == ESP_ERR_INVALID_SIZE) {
            err = tts_play_http(cfg, spoken, write_pcm_cb, is_cancelled_cb, ctx, out_http_status);
        }
    } else {
        err = tts_play_http(cfg, spoken, write_pcm_cb, is_cancelled_cb, ctx, out_http_status);
    }
    free(spoken);
    return err;
}
