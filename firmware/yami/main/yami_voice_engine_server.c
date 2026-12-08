// SPDX-License-Identifier: Apache-2.0
#include "yami_voice_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef YAMI_HOST_TEST
#include <pthread.h>
#else
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "yami_nvs.h"
#include "yami_ws.h"
#endif

#ifndef YAMI_HOST_TEST
static const char *TAG = "yami_ve_srv";
static portMUX_TYPE s_srv_spin = portMUX_INITIALIZER_UNLOCKED;
#else
static pthread_mutex_t s_srv_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

static char s_backend_url[128] = {0};
static yami_server_capture_photo_cb_t s_on_capture_photo = NULL;
static yami_server_pomodoro_cb_t s_on_pomodoro = NULL;
static void *s_cb_ctx = NULL;

struct yami_server_stream {
#ifndef YAMI_HOST_TEST
    yami_ws_t ws;
#endif
    bool ws_ready;
};

static void srv_lock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&s_srv_mutex);
#else
    taskENTER_CRITICAL(&s_srv_spin);
#endif
}

static void srv_unlock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_unlock(&s_srv_mutex);
#else
    taskEXIT_CRITICAL(&s_srv_spin);
#endif
}

static void srv_copy_backend_url(char *out, size_t cap)
{
    if (!out || cap == 0U) {
        return;
    }
    srv_lock();
    snprintf(out, cap, "%s", s_backend_url);
    srv_unlock();
#ifndef YAMI_HOST_TEST
    if (out[0] == '\0') {
        (void)yami_nvs_load_backend_url(out, cap);
    }
#endif
}

static bool srv_is_cancelled(const yami_voice_sink_t *sink)
{
    return sink && sink->is_cancelled && sink->is_cancelled(sink->ctx);
}

#ifndef YAMI_HOST_TEST
static bool srv_write_pcm(const yami_voice_sink_t *sink, const void *pcm, size_t len)
{
    if (!sink || !sink->write_pcm) {
        return false;
    }
    return sink->write_pcm(pcm, len, sink->ctx);
}

static void srv_set_state(const yami_voice_sink_t *sink, int state)
{
    if (sink && sink->set_voice_state) {
        sink->set_voice_state(state, sink->ctx);
    }
}
#endif

void yami_voice_engine_server_set_backend_url(const char *backend_url)
{
    srv_lock();
    if (backend_url) {
        snprintf(s_backend_url, sizeof(s_backend_url), "%s", backend_url);
    } else {
        s_backend_url[0] = '\0';
    }
    srv_unlock();
}

void yami_voice_engine_server_get_backend_url(char *out, size_t cap)
{
    srv_copy_backend_url(out, cap);
}

void yami_voice_engine_server_set_callbacks(
    yami_server_capture_photo_cb_t on_capture_photo,
    yami_server_pomodoro_cb_t on_pomodoro,
    void *ctx
)
{
    srv_lock();
    s_on_capture_photo = on_capture_photo;
    s_on_pomodoro = on_pomodoro;
    s_cb_ctx = ctx;
    srv_unlock();
}

#ifndef YAMI_HOST_TEST
static void set_device_headers(esp_http_client_handle_t client)
{
    char uid[32] = {0};
    char token[96] = {0};
    yami_nvs_get_hardware_uid(uid, sizeof(uid));
    esp_http_client_set_header(client, "X-Hardware-Uid", uid);
    if (yami_nvs_load_device_token(token, sizeof(token))) {
        esp_http_client_set_header(client, "X-Device-Token", token);
    }
}

static esp_err_t voice_response_header(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value &&
        strcasecmp(event->header_key, "X-Yami-Audio-Source") == 0) {
        *(bool *)event->user_data = strcmp(event->header_value, "local_chime") != 0;
    }
    return ESP_OK;
}

static void extract_json_str_field(const char *json, const char *key_quoted, char *out, size_t cap)
{
    if (!json || !key_quoted || !out || cap == 0U) {
        return;
    }
    out[0] = '\0';
    const char *k = strstr(json, key_quoted);
    if (!k) {
        return;
    }
    const char *colon = strchr(k, ':');
    const char *q1 = colon ? strchr(colon, '"') : NULL;
    const char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
    if (q1 && q2 && (size_t)(q2 - q1 - 1) < cap) {
        size_t len = (size_t)(q2 - q1 - 1);
        memcpy(out, q1 + 1, len);
        out[len] = '\0';
    }
}
#endif

static esp_err_t server_run_audio_turn(
    const uint8_t *pcm,
    size_t pcm_len,
    bool allow_writes,
    const yami_voice_sink_t *sink,
    int *out_err_reason
)
{
    (void)allow_writes;
    if (out_err_reason) {
        *out_err_reason = YAMI_ERR_NONE;
    }

    char base_url[128] = {0};
    srv_copy_backend_url(base_url, sizeof(base_url));
    if (!base_url[0] || !pcm || pcm_len == 0U) {
        if (out_err_reason) {
            *out_err_reason = YAMI_ERR_NETWORK;
        }
        return ESP_ERR_INVALID_ARG;
    }

#ifdef YAMI_HOST_TEST
    (void)sink;
    if (out_err_reason) {
        *out_err_reason = YAMI_ERR_NETWORK;
    }
    return ESP_ERR_NOT_FOUND;
#else
    char url[192];
    snprintf(url, sizeof(url), "%s/v1/voice/audio-turn", base_url);
    bool speech_available = true;
    bool played = false;
    int status = 0;

    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 25000,
        .event_handler = voice_response_header,
        .user_data = &speech_available,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        if (out_err_reason) {
            *out_err_reason = YAMI_ERR_NETWORK;
        }
        return ESP_FAIL;
    }
    esp_http_client_set_header(client, "Content-Type", "audio/pcm");
    set_device_headers(client);

    esp_err_t err = esp_http_client_open(client, (int)pcm_len);
    if (err == ESP_OK) {
        size_t sent = 0U;
        while (sent < pcm_len) {
            size_t step = (pcm_len - sent > 4096U) ? 4096U : (pcm_len - sent);
            int w = esp_http_client_write(client, (const char *)(pcm + sent), (int)step);
            if (w <= 0) {
                err = ESP_FAIL;
                break;
            }
            sent += (size_t)w;
        }
    }
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
        if (status == 200 && speech_available) {
            uint8_t rx_pcm[2048];
            size_t pending = 0U;
            bool speaking = false;
            while (!srv_is_cancelled(sink)) {
                const int count = esp_http_client_read(
                    client, (char *)rx_pcm + pending, (int)(sizeof(rx_pcm) - pending)
                );
                if (count <= 0) {
                    played = (count == 0) && speaking && (pending == 0U) &&
                             esp_http_client_is_complete_data_received(client);
                    break;
                }
                const size_t bytes = pending + (size_t)count;
                const size_t aligned = bytes & ~(size_t)1U;
                if (aligned > 0U && !speaking) {
                    srv_set_state(sink, YAMI_VE_STATE_SPEAKING);
                    speaking = true;
                }
                if (aligned > 0U && !srv_write_pcm(sink, rx_pcm, aligned)) {
                    break;
                }
                pending = bytes - aligned;
                if (pending > 0U) {
                    rx_pcm[0] = rx_pcm[aligned];
                }
            }
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (played || srv_is_cancelled(sink)) {
        return ESP_OK;
    }
    if (out_err_reason) {
        *out_err_reason = (status == 401 || status == 403 || status == 429)
                              ? YAMI_ERR_AUTH_QUOTA
                              : YAMI_ERR_NETWORK;
    }
    return (err != ESP_OK) ? err : ESP_FAIL;
#endif
}

static esp_err_t server_run_vision_turn(
    const uint8_t *jpeg,
    size_t jpeg_len,
    bool is_submission,
    const char *asg_id,
    const yami_voice_sink_t *sink
)
{
    char base_url[128] = {0};
    srv_copy_backend_url(base_url, sizeof(base_url));
    if (!base_url[0] || !jpeg || jpeg_len < 16U) {
        return ESP_ERR_INVALID_ARG;
    }

#ifdef YAMI_HOST_TEST
    (void)is_submission;
    (void)asg_id;
    (void)sink;
    return ESP_ERR_NOT_FOUND;
#else
    char url[320];
    const bool has_asg = is_submission && asg_id && asg_id[0] != '\0';
    snprintf(
        url, sizeof(url), "%s/v1/vision/capture-turn?purpose=%s%s%s",
        base_url,
        is_submission ? "submission" : "question",
        has_asg ? "&assignment_id=" : "",
        has_asg ? asg_id : ""
    );

    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return ESP_FAIL;
    }

    esp_err_t result = ESP_FAIL;
    esp_http_client_set_header(client, "Content-Type", "image/jpeg");
    set_device_headers(client);
    esp_http_client_set_post_field(client, (const char *)jpeg, (int)jpeg_len);
    if (esp_http_client_open(client, (int)jpeg_len) == ESP_OK &&
        esp_http_client_write(client, (const char *)jpeg, (int)jpeg_len) == (int)jpeg_len) {
        (void)esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            size_t alloc_sz = 256U * 1024U;
            uint8_t *pcm_buf = heap_caps_malloc(alloc_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (pcm_buf) {
                size_t total_rx = 0U;
                while (total_rx < alloc_sz) {
                    size_t want = (alloc_sz - total_rx > 4096U) ? 4096U : (alloc_sz - total_rx);
                    int r = esp_http_client_read(client, (char *)(pcm_buf + total_rx), (int)want);
                    if (r <= 0) {
                        break;
                    }
                    total_rx += (size_t)r;
                }
                const size_t aligned = total_rx & ~(size_t)1U;
                if (aligned > 0U) {
                    srv_set_state(sink, YAMI_VE_STATE_SPEAKING);
                    for (size_t off = 0U; off < aligned;) {
                        if (srv_is_cancelled(sink)) {
                            break;
                        }
                        size_t step = (aligned - off > 4096U) ? 4096U : (aligned - off);
                        if (!srv_write_pcm(sink, pcm_buf + off, step)) {
                            break;
                        }
                        off += step;
                    }
                }
                free(pcm_buf);
                result = ESP_OK;
            } else {
                result = ESP_ERR_NO_MEM;
            }
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return result;
#endif
}

esp_err_t yami_voice_engine_server_stream_begin(yami_server_stream_t **out_stream)
{
    if (!out_stream) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_stream = NULL;
    yami_server_stream_t *st = (yami_server_stream_t *)calloc(1U, sizeof(*st));
    if (!st) {
        return ESP_ERR_NO_MEM;
    }
#ifndef YAMI_HOST_TEST
    st->ws.sock = -1;
    st->ws.connected = false;
    char base_url[128] = {0};
    srv_copy_backend_url(base_url, sizeof(base_url));
    if (base_url[0] != '\0') {
        st->ws_ready = (yami_ws_connect(&st->ws, base_url, "/v1/ws/voice", 3500) == 0);
        if (st->ws_ready) {
            ESP_LOGI(TAG, "Full-duplex WS connected: %s/v1/ws/voice", base_url);
        }
    }
#else
    st->ws_ready = false;
#endif
    *out_stream = st;
    return ESP_OK;
}

esp_err_t yami_voice_engine_server_stream_send(
    yami_server_stream_t *stream,
    const uint8_t *pcm,
    size_t len
)
{
    if (!stream || !pcm || len == 0U) {
        return ESP_OK;
    }
#ifndef YAMI_HOST_TEST
    if (stream->ws_ready && yami_ws_send_binary(&stream->ws, pcm, len) != 0) {
        yami_ws_close(&stream->ws);
        stream->ws_ready = false;
        return ESP_FAIL;
    }
#endif
    return ESP_OK;
}

void yami_voice_engine_server_stream_cancel(yami_server_stream_t *stream)
{
    if (!stream) {
        return;
    }
#ifndef YAMI_HOST_TEST
    if (stream->ws_ready) {
        (void)yami_ws_send_text(&stream->ws, "{\"type\":\"cancel\"}");
        yami_ws_close(&stream->ws);
        stream->ws_ready = false;
    }
#endif
    free(stream);
}

esp_err_t yami_voice_engine_server_stream_finish(
    yami_server_stream_t *stream,
    const uint8_t *backup_pcm,
    size_t captured_len,
    const yami_voice_sink_t *sink,
    bool *out_replied
)
{
    if (out_replied) {
        *out_replied = false;
    }
    if (!stream) {
        return ESP_ERR_INVALID_ARG;
    }

    bool replied = false;
    bool ws_turn_sent = false;

#ifndef YAMI_HOST_TEST
    srv_lock();
    yami_server_capture_photo_cb_t cap_cb = s_on_capture_photo;
    yami_server_pomodoro_cb_t pomo_cb = s_on_pomodoro;
    void *cb_ctx = s_cb_ctx;
    srv_unlock();

    if (stream->ws_ready) {
        const char *eot = "{\"type\":\"end_of_turn\"}";
        if (yami_ws_send_text(&stream->ws, eot) == 0) {
            ws_turn_sent = true;
            size_t eff_cap = 256U * 1024U;
            uint8_t *rx_buf = heap_caps_malloc(eff_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!rx_buf) {
                eff_cap = 48U * 1024U;
                rx_buf = heap_caps_malloc(eff_cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            }
            if (!rx_buf) {
                eff_cap = 0U;
            }
            bool speaking_started = false;
            bool played = false;
            int idle_timeouts = 0;

            while (rx_buf && idle_timeouts < 120) {
                if (srv_is_cancelled(sink)) {
                    (void)yami_ws_send_text(&stream->ws, "{\"type\":\"cancel\"}");
                    break;
                }
                uint8_t opcode = 0;
                size_t flen = 0;
                int rr = yami_ws_recv_frame(&stream->ws, &opcode, rx_buf, eff_cap - 1U, &flen, 150);
                if (rr == 0) {
                    idle_timeouts++;
                    continue;
                }
                if (rr < 0) {
                    break;
                }
                idle_timeouts = 0;

                if (opcode == YAMI_WS_OP_TEXT) {
                    rx_buf[flen] = '\0';
                    if (strstr((const char *)rx_buf, "\"capture_photo\"") != NULL) {
                        char req_id[48] = {0};
                        extract_json_str_field((const char *)rx_buf, "\"req_id\"", req_id, sizeof(req_id));
                        if (cap_cb) {
                            cap_cb(req_id, cb_ctx);
                        }
                        continue;
                    }
                    if (strstr((const char *)rx_buf, "\"pomodoro_start\"") != NULL) {
                        char asg_id[65] = {0};
                        char ptitle[40] = {0};
                        int mins = 25;
                        extract_json_str_field((const char *)rx_buf, "\"assignment_id\"", asg_id, sizeof(asg_id));
                        extract_json_str_field((const char *)rx_buf, "\"title\"", ptitle, sizeof(ptitle));
                        const char *mk = strstr((const char *)rx_buf, "\"minutes\"");
                        if (mk) {
                            const char *c = strchr(mk, ':');
                            if (c) {
                                mins = atoi(c + 1);
                            }
                        }
                        if (pomo_cb) {
                            pomo_cb(asg_id, ptitle, mins, cb_ctx);
                        }
                        continue;
                    }
                    cJSON *event = cJSON_Parse((const char *)rx_buf);
                    const char *type = cJSON_GetStringValue(
                        cJSON_GetObjectItemCaseSensitive(event, "type")
                    );
                    const bool done = type && strcmp(type, "turn_done") == 0;
                    const bool cancelled = type && strcmp(type, "cancelled") == 0;
                    if (done) {
                        replied = played && !cJSON_IsFalse(
                            cJSON_GetObjectItemCaseSensitive(event, "audio_available")
                        );
                    }
                    cJSON_Delete(event);
                    if (done || cancelled) {
                        break;
                    }
                } else if (opcode == YAMI_WS_OP_BINARY && flen >= 2U) {
                    if (!speaking_started) {
                        speaking_started = true;
                        srv_set_state(sink, YAMI_VE_STATE_SPEAKING);
                    }
                    const size_t aligned = flen & ~(size_t)1U;
                    for (size_t off = 0U; off < aligned;) {
                        if (srv_is_cancelled(sink)) {
                            (void)yami_ws_send_text(&stream->ws, "{\"type\":\"cancel\"}");
                            goto ws_finish;
                        }
                        size_t step = (aligned - off > 2048U) ? 2048U : (aligned - off);
                        if (!srv_write_pcm(sink, rx_buf + off, step)) {
                            goto ws_finish;
                        }
                        off += step;
                    }
                    played = true;
                }
            }
ws_finish:
            free(rx_buf);
        }
        yami_ws_close(&stream->ws);
        stream->ws_ready = false;
    }
#endif

    free(stream);

    /* Once the turn was sent over WS, the server may have already applied its actions. */
    if (!ws_turn_sent && backup_pcm && captured_len > 1000U && !srv_is_cancelled(sink)) {
#ifndef YAMI_HOST_TEST
        ESP_LOGW(TAG, "WS unavailable; running HTTP fallback (%u bytes)", (unsigned)captured_len);
#endif
        int fb_reason = YAMI_ERR_NONE;
        replied = (server_run_audio_turn(backup_pcm, captured_len, false, sink, &fb_reason) == ESP_OK);
    }

    if (out_replied) {
        *out_replied = replied;
    }
    return (replied || srv_is_cancelled(sink)) ? ESP_OK : ESP_FAIL;
}

static const yami_voice_engine_t s_server_engine = {
    .name = "server",
    .run_audio_turn = server_run_audio_turn,
    .run_vision_turn = server_run_vision_turn,
};

const yami_voice_engine_t *yami_voice_engine_server(void)
{
    return &s_server_engine;
}
