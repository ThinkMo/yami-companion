// SPDX-License-Identifier: Apache-2.0
#include "yami_audio.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "bsp/esp_mosaico.h"
#include "cJSON.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_codec_dev.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "model_path.h"
#include "yami_camera.h"
#include "yami_net.h"
#include "yami_nvs.h"
#include "yami_ws.h"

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

static const char *TAG = "yami_audio";

#define YAMI_SAMPLE_RATE        16000
#define YAMI_MAX_RECORD_SECONDS 8
#define YAMI_MAX_RECORD_BYTES   (YAMI_SAMPLE_RATE * YAMI_MAX_RECORD_SECONDS * sizeof(int16_t))
#define YAMI_MIN_RECORD_MS      600
#define YAMI_VAD_SILENCE_MS     850  /* Child-friendly End-of-Turn silence window after speech */
#define YAMI_NO_SPEECH_MS       4500 /* Wait up to 4.5s for child to begin speaking after wake */

/* Lock-free single-producer / single-consumer ringbuffer for AEC playback ref & WS uplink */
#define YAMI_REF_RB_BYTES       (32 * 1024)
#define YAMI_UP_RB_BYTES        (96 * 1024)

typedef enum {
    YAMI_TURN_IDLE = 0,
    YAMI_TURN_RECORDING = 1,
    YAMI_TURN_THINKING = 2,
    YAMI_TURN_SPEAKING = 3,
} yami_turn_phase_t;

typedef struct {
    uint8_t *buf;
    size_t cap;
    volatile size_t head;
    volatile size_t tail;
    portMUX_TYPE mux;
} yami_rb_t;

typedef struct {
    char request_id[YAMI_CAMERA_REQUEST_ID_SIZE];
    int student_slot;
    TickType_t queued_at;
} yami_camera_request_t;

static QueueHandle_t s_camera_requests;

static struct {
    app_hello_handle_t controller;
    char backend_url[128];
    esp_codec_dev_handle_t spk;
    esp_codec_dev_handle_t mic;
    SemaphoreHandle_t interact_ready_sem;
    SemaphoreHandle_t turn_start_sem;

    /* ESP-SR Multi-Core Full-Duplex AFE (Core 0 feed, Core 1 SE/AEC/NS/WakeNet + fetch) */
    const esp_afe_sr_iface_t *afe_handle;
    esp_afe_sr_data_t *afe_data;

    yami_rb_t ref_rb; /* Playback reference PCM -> AFE channel R for Full-Duplex AEC */
    yami_rb_t up_rb;  /* AFE-denoised PCM -> WebSocket uplink task */

    volatile yami_turn_phase_t phase;
    volatile bool busy;
    volatile bool ptt_held;
    volatile bool ptt_trigger;
    volatile bool turn_from_ptt;
    volatile bool turn_eof;
    volatile bool barge_in;
    volatile bool barge_in_retrigger;
    volatile bool vision_trigger;
    volatile bool vision_is_submission;
    volatile bool desk_check_trigger;
    int volume_idx;
} s_audio;

static const int k_volume_steps[4] = {60, 82, 95, 45};

/* ---------------- RingBuffer helpers ---------------- */

static bool rb_init(yami_rb_t *rb, size_t cap, uint32_t caps)
{
    rb->buf = heap_caps_malloc(cap, caps);
    if (!rb->buf) {
        rb->buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!rb->buf) {
        return false;
    }
    rb->cap = cap;
    rb->head = 0;
    rb->tail = 0;
    portMUX_INITIALIZE(&rb->mux);
    return true;
}

static void rb_reset(yami_rb_t *rb)
{
    if (!rb->buf) {
        return;
    }
    taskENTER_CRITICAL(&rb->mux);
    rb->head = 0;
    rb->tail = 0;
    taskEXIT_CRITICAL(&rb->mux);
}

static size_t rb_available(yami_rb_t *rb)
{
    if (!rb->buf) {
        return 0;
    }
    taskENTER_CRITICAL(&rb->mux);
    size_t avail = (rb->head >= rb->tail) ? (rb->head - rb->tail) : (rb->cap - rb->tail + rb->head);
    taskEXIT_CRITICAL(&rb->mux);
    return avail;
}

static size_t rb_push(yami_rb_t *rb, const uint8_t *data, size_t len)
{
    if (!rb->buf || !data || len == 0) {
        return 0;
    }
    taskENTER_CRITICAL(&rb->mux);
    size_t used = (rb->head >= rb->tail) ? (rb->head - rb->tail) : (rb->cap - rb->tail + rb->head);
    size_t free_sz = (rb->cap - 1) - used;
    if (len > free_sz) {
        /* Drop oldest samples so AEC reference & live audio always stay fresh */
        size_t drop = len - free_sz;
        rb->tail = (rb->tail + drop) % rb->cap;
    }
    size_t first = rb->cap - rb->head;
    if (first > len) {
        first = len;
    }
    memcpy(rb->buf + rb->head, data, first);
    if (len > first) {
        memcpy(rb->buf, data + first, len - first);
    }
    rb->head = (rb->head + len) % rb->cap;
    taskEXIT_CRITICAL(&rb->mux);
    return len;
}

static size_t rb_pop(yami_rb_t *rb, uint8_t *out, size_t max_len)
{
    if (!rb->buf || !out || max_len == 0) {
        return 0;
    }
    taskENTER_CRITICAL(&rb->mux);
    size_t avail = (rb->head >= rb->tail) ? (rb->head - rb->tail) : (rb->cap - rb->tail + rb->head);
    size_t take = (avail < max_len) ? avail : max_len;
    if (take > 0) {
        size_t first = rb->cap - rb->tail;
        if (first > take) {
            first = take;
        }
        memcpy(out, rb->buf + rb->tail, first);
        if (take > first) {
            memcpy(out + first, rb->buf, take - first);
        }
        rb->tail = (rb->tail + take) % rb->cap;
    }
    taskEXIT_CRITICAL(&rb->mux);
    return take;
}

/* ---------------- Speaker output + AEC Reference capture ---------------- */

static bool spk_write_with_ref(const void *pcm, size_t bytes)
{
    if (!s_audio.spk || !pcm || bytes == 0) {
        return false;
    }
    /* Feed playback signal into AEC reference ringbuffer before I2S DMA write */
    (void)rb_push(&s_audio.ref_rb, (const uint8_t *)pcm, bytes);
    return esp_codec_dev_write(s_audio.spk, (void *)pcm, (int)bytes) == ESP_CODEC_DEV_OK;
}

static void play_tone_hz(float freq_hz, int duration_ms, int16_t amplitude)
{
    if (!s_audio.spk) {
        return;
    }
    const int total_samples = (YAMI_SAMPLE_RATE * duration_ms) / 1000;
    int16_t chunk[256];
    int generated = 0;
    while (generated < total_samples) {
        int n = total_samples - generated;
        if (n > 256) {
            n = 256;
        }
        for (int i = 0; i < n; i++) {
            const int idx = generated + i;
            const float t = (float)idx / (float)YAMI_SAMPLE_RATE;
            float env = 1.0f - ((float)idx / (float)total_samples);
            if (idx < 120) {
                env *= (float)idx / 120.0f;
            }
            chunk[i] = (int16_t)((float)amplitude * env * sinf(6.2831853f * freq_hz * t));
        }
        spk_write_with_ref(chunk, (size_t)n * sizeof(int16_t));
        generated += n;
    }
}

/* ---------------- Core 1 Task: Direct WakeNet9 + Energy VAD (Rock-Solid on ESP32-S31) ---------------- */

typedef struct {
    const esp_wn_iface_t *wn;
    model_iface_data_t *wn_data;
} direct_wn_ctx_t;

static void direct_wakenet_task(void *arg)
{
    direct_wn_ctx_t *ctx = (direct_wn_ctx_t *)arg;
    const esp_wn_iface_t *wn = ctx ? ctx->wn : NULL;
    model_iface_data_t *wn_data = ctx ? ctx->wn_data : NULL;
    free(ctx);

    const int chunk = (wn && wn_data) ? wn->get_samp_chunksize(wn_data) : 512;
    const size_t chunk_bytes = (size_t)chunk * sizeof(int16_t);
    const int frame_ms = (chunk * 1000) / YAMI_SAMPLE_RATE;

    int16_t *mic_buf = heap_caps_malloc(chunk_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!mic_buf) {
        ESP_LOGE(TAG, "direct_wakenet_task OOM");
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Direct WakeNet9 task running on Core %d (chunk=%d samples, %dms)",
             xPortGetCoreID(), chunk, frame_ms);

    int elapsed_ms = 0;
    int silence_ms = 0;
    bool heard_speech = false;

    for (;;) {
        if (esp_codec_dev_read(s_audio.mic, mic_buf, (int)chunk_bytes) != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        const bool ptt_hit = s_audio.ptt_trigger;
        bool wn_hit = false;
        if (s_audio.phase == YAMI_TURN_IDLE && wn && wn_data) {
            wn_hit = (wn->detect(wn_data, mic_buf) == WAKENET_DETECTED);
        }

        if (s_audio.phase == YAMI_TURN_IDLE) {
            if (wn_hit || ptt_hit) {
                s_audio.ptt_trigger = false;
                s_audio.turn_from_ptt = ptt_hit;
                s_audio.barge_in = false;
                s_audio.turn_eof = false;
                s_audio.busy = true;
                rb_reset(&s_audio.up_rb);
                elapsed_ms = 0;
                silence_ms = 0;
                heard_speech = false;
                s_audio.phase = YAMI_TURN_RECORDING;
                ESP_LOGI(TAG, "Voice turn started (%s)", wn_hit ? "Direct-WakeNet9" : "PTT");
                xSemaphoreGive(s_audio.turn_start_sem);
            }
            vTaskDelay(1);
            continue;
        }

        if (s_audio.phase == YAMI_TURN_RECORDING) {
            (void)rb_push(&s_audio.up_rb, (const uint8_t *)mic_buf, chunk_bytes);

            int64_t sum_abs = 0;
            for (int i = 0; i < chunk; i++) {
                int v = mic_buf[i];
                sum_abs += (v < 0) ? -v : v;
            }
            const int avg_amp = (int)(sum_abs / chunk);

            elapsed_ms += frame_ms;
            if (avg_amp >= 420) {
                heard_speech = true;
                silence_ms = 0;
            } else if (heard_speech) {
                silence_ms += frame_ms;
            }

            const bool ptt_released = s_audio.turn_from_ptt && (elapsed_ms >= YAMI_MIN_RECORD_MS) && !s_audio.ptt_held;
            const bool vad_done = heard_speech && (elapsed_ms >= YAMI_MIN_RECORD_MS) && (silence_ms >= YAMI_VAD_SILENCE_MS);
            const bool max_reached = (elapsed_ms >= YAMI_MAX_RECORD_SECONDS * 1000);
            const bool no_speech_timeout = (!s_audio.turn_from_ptt && !heard_speech && elapsed_ms >= YAMI_NO_SPEECH_MS);

            if (ptt_released || vad_done || max_reached || no_speech_timeout) {
                ESP_LOGI(TAG, "Recording finished: %dms (heard=%d, silence=%dms, timeout=%d)",
                         elapsed_ms, (int)heard_speech, silence_ms, (int)no_speech_timeout);
                if (no_speech_timeout) {
                    s_audio.barge_in = true;
                }
                s_audio.turn_eof = true;
                s_audio.phase = YAMI_TURN_THINKING;
            }
            vTaskDelay(1);
            continue;
        }

        if (ptt_hit) {
            s_audio.ptt_trigger = false;
            s_audio.barge_in = true;
            ESP_LOGI(TAG, "PTT Barge-In triggered");
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* ---------------- Core 0 Task: AFE Feed (Mic + Playback Reference) ---------------- */

static void afe_feed_task(void *arg)
{
    (void)arg;
    const esp_afe_sr_iface_t *afe = s_audio.afe_handle;
    esp_afe_sr_data_t *afe_data = s_audio.afe_data;

    const int feed_chunksize = afe->get_feed_chunksize(afe_data);
    const int feed_nch = afe->get_feed_channel_num(afe_data);
    const size_t mic_bytes = (size_t)feed_chunksize * sizeof(int16_t);
    const size_t feed_bytes = (size_t)feed_chunksize * (size_t)feed_nch * sizeof(int16_t);

    int16_t *mic_buf = heap_caps_malloc(mic_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t *ref_buf = heap_caps_malloc(mic_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t *interleaved = heap_caps_malloc(feed_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!mic_buf || !ref_buf || !interleaved) {
        ESP_LOGE(TAG, "afe_feed_task OOM");
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "afe_feed_task running on Core %d (chunk=%d, ch=%d)",
             xPortGetCoreID(), feed_chunksize, feed_nch);

    for (;;) {
        if (esp_codec_dev_read(s_audio.mic, mic_buf, (int)mic_bytes) != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (feed_nch >= 2) {
            size_t got_ref = rb_pop(&s_audio.ref_rb, (uint8_t *)ref_buf, mic_bytes);
            if (got_ref < mic_bytes) {
                memset(((uint8_t *)ref_buf) + got_ref, 0, mic_bytes - got_ref);
            }
            /* Interleave M (channel 0) + R (channel 1) for Full-Duplex AEC */
            for (int i = 0; i < feed_chunksize; i++) {
                interleaved[i * feed_nch + 0] = mic_buf[i];
                interleaved[i * feed_nch + 1] = ref_buf[i];
                for (int c = 2; c < feed_nch; c++) {
                    interleaved[i * feed_nch + c] = 0;
                }
            }
            afe->feed(afe_data, interleaved);
        } else {
            afe->feed(afe_data, mic_buf);
        }
        vTaskDelay(1);
    }
}

/* ---------------- Core 1 Task: AFE Fetch (WakeNet + VAD + Full-Duplex Barge-In) ---------------- */

static void afe_fetch_task(void *arg)
{
    (void)arg;
    const esp_afe_sr_iface_t *afe = s_audio.afe_handle;
    esp_afe_sr_data_t *afe_data = s_audio.afe_data;

    ESP_LOGI(TAG, "afe_fetch_task running on Core %d (fetch_chunk=%d)",
             xPortGetCoreID(), afe->get_fetch_chunksize(afe_data));

    int elapsed_ms = 0;
    int silence_ms = 0;
    bool heard_speech = false;
    bool cache_pushed = false;

    for (;;) {
        afe_fetch_result_t *res = afe->fetch_with_delay(afe_data, pdMS_TO_TICKS(100));
        const int frame_ms = (res && res->data_size > 0)
                                 ? (res->data_size * 1000) / (YAMI_SAMPLE_RATE * 2)
                                 : 32;

        /* 1. Check Right-Key PTT trigger or WakeNet detection */
        const bool wn_hit = (res && res->ret_value != ESP_FAIL && res->wakeup_state == WAKENET_DETECTED);
        const bool ptt_hit = s_audio.ptt_trigger;

        if (s_audio.phase == YAMI_TURN_IDLE) {
            if (wn_hit || ptt_hit) {
                s_audio.ptt_trigger = false;
                s_audio.turn_from_ptt = ptt_hit;
                s_audio.barge_in = false;
                s_audio.turn_eof = false;
                s_audio.busy = true;
                rb_reset(&s_audio.up_rb);
                elapsed_ms = 0;
                silence_ms = 0;
                heard_speech = false;
                cache_pushed = false;
                s_audio.phase = YAMI_TURN_RECORDING;
                ESP_LOGI(TAG, "Voice turn started (%s)", wn_hit ? "WakeNet9-AFE" : "PTT");
                xSemaphoreGive(s_audio.turn_start_sem);
            }
            continue;
        }

        /* 2. Full-Duplex Barge-In while THINKING or SPEAKING!
         *    Because AFE runs AEC on Core 1 continuously, WakeNet9 detects the child's
         *    voice even while the speaker is actively playing TTS audio. */
        if (s_audio.phase == YAMI_TURN_THINKING || s_audio.phase == YAMI_TURN_SPEAKING) {
            if (wn_hit || ptt_hit || (!s_audio.turn_from_ptt && s_audio.ptt_held)) {
                ESP_LOGI(TAG, "Full-duplex Barge-In (%s) -> cancelling playback & re-entering listen!",
                         wn_hit ? "WakeNet-AEC" : "PTT");
                s_audio.barge_in = true;
                s_audio.barge_in_retrigger = true;
                s_audio.ptt_trigger = false;
                s_audio.turn_from_ptt = !wn_hit;
                elapsed_ms = 0;
                silence_ms = 0;
                heard_speech = false;
                cache_pushed = false;
            }
            continue;
        }

        /* 3. RECORDING state: stream AFE-denoised PCM (plus vad_cache) into up_rb */
        if (s_audio.phase == YAMI_TURN_RECORDING && res && res->ret_value != ESP_FAIL) {
            if (!cache_pushed && res->vad_cache && res->vad_cache_size > 0) {
                (void)rb_push(&s_audio.up_rb, (const uint8_t *)res->vad_cache, (size_t)res->vad_cache_size);
                cache_pushed = true;
            }
            if (res->data && res->data_size > 0) {
                (void)rb_push(&s_audio.up_rb, (const uint8_t *)res->data, (size_t)res->data_size);
            }

            elapsed_ms += frame_ms;
            if (res->vad_state == VAD_SPEECH) {
                heard_speech = true;
                silence_ms = 0;
            } else if (heard_speech) {
                silence_ms += frame_ms;
            }

            const bool ptt_released = s_audio.turn_from_ptt && (elapsed_ms >= YAMI_MIN_RECORD_MS) && !s_audio.ptt_held;
            const bool vad_done = heard_speech && (elapsed_ms >= YAMI_MIN_RECORD_MS) && (silence_ms >= YAMI_VAD_SILENCE_MS);
            const bool max_reached = (elapsed_ms >= YAMI_MAX_RECORD_SECONDS * 1000);
            const bool no_speech_timeout = (!s_audio.turn_from_ptt && !heard_speech && elapsed_ms >= YAMI_NO_SPEECH_MS);

            if (ptt_released || vad_done || max_reached || no_speech_timeout) {
                ESP_LOGI(TAG, "Recording finished: %dms (heard=%d, silence=%dms, timeout=%d)",
                         elapsed_ms, (int)heard_speech, silence_ms, (int)no_speech_timeout);
                if (no_speech_timeout) {
                    s_audio.barge_in = true; /* Cancel empty wake cleanly */
                }
                s_audio.turn_eof = true;
                s_audio.phase = YAMI_TURN_THINKING;
            }
        }
    }
}

/* ---------------- Core 0 Task: Full-Duplex WebSocket Voice + Vision ---------------- */

static esp_err_t voice_response_header(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value &&
        strcasecmp(event->header_key, "X-Yami-Audio-Source") == 0) {
        *(bool *)event->user_data = strcmp(event->header_value, "local_chime") != 0;
    }
    return ESP_OK;
}

static bool run_http_fallback_turn(const uint8_t *rec_buf, size_t captured)
{
    char url[192];
    snprintf(url, sizeof(url), "%s/v1/voice/audio-turn", s_audio.backend_url);
    bool speech_available = true;
    bool played = false;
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
        return false;
    }
    esp_http_client_set_header(client, "Content-Type", "audio/pcm");
    set_device_headers(client);

    esp_err_t err = esp_http_client_open(client, (int)captured);
    if (err == ESP_OK) {
        size_t sent = 0;
        while (sent < captured) {
            size_t step = (captured - sent > 4096) ? 4096 : (captured - sent);
            int w = esp_http_client_write(client, (const char *)(rec_buf + sent), (int)step);
            if (w <= 0) {
                err = ESP_FAIL;
                break;
            }
            sent += (size_t)w;
        }
    }
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200 && speech_available) {
            uint8_t pcm[2048];
            size_t pending = 0;
            bool speaking = false;
            while (!s_audio.barge_in) {
                const int count = esp_http_client_read(client, (char *)pcm + pending, (int)(sizeof(pcm) - pending));
                if (count <= 0) {
                    played = count == 0 && speaking && pending == 0 && esp_http_client_is_complete_data_received(client);
                    break;
                }
                const size_t bytes = pending + (size_t)count;
                const size_t aligned = bytes & ~(size_t)1;
                if (aligned && !speaking) {
                    s_audio.phase = YAMI_TURN_SPEAKING;
                    app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_SPEAKING);
                    speaking = true;
                }
                if (aligned && !spk_write_with_ref(pcm, aligned)) {
                    break;
                }
                pending = bytes - aligned;
                if (pending) {
                    pcm[0] = pcm[aligned];
                }
            }
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return played;
}

static void upload_camera_tool_photo(const char *req_id);

static void run_full_duplex_ws_turn(uint8_t *backup_buf)
{
    app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_LISTENING);
    play_tone_hz(659.25f, 80, 6800);

    yami_ws_t ws = {.sock = -1, .connected = false};
    bool ws_ready = (yami_ws_connect(&ws, s_audio.backend_url, "/v1/ws/voice", 3500) == 0);
    if (ws_ready) {
        ESP_LOGI(TAG, "Full-duplex WS connected: %s/v1/ws/voice", s_audio.backend_url);
    }

    size_t captured = 0;
    uint8_t chunk[2048];
    while (s_audio.phase == YAMI_TURN_RECORDING || rb_available(&s_audio.up_rb) > 0) {
        size_t n = rb_pop(&s_audio.up_rb, chunk, sizeof(chunk));
        if (n > 0) {
            if (backup_buf && captured + n <= YAMI_MAX_RECORD_BYTES) {
                memcpy(backup_buf + captured, chunk, n);
            }
            captured += n;
            if (ws_ready && yami_ws_send_binary(&ws, chunk, n) != 0) {
                yami_ws_close(&ws);
                ws_ready = false;
            }
        } else if (s_audio.turn_eof) {
            break;
        } else {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }

    if (s_audio.barge_in && captured < 4096) {
        /* Empty wake timeout */
        if (ws_ready) {
            (void)yami_ws_send_text(&ws, "{\"type\":\"cancel\"}");
            yami_ws_close(&ws);
        }
        s_audio.phase = YAMI_TURN_IDLE;
        s_audio.busy = false;
        app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_IDLE);
        return;
    }

    app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_THINKING);
    play_tone_hz(523.25f, 55, 4800);

    bool replied = false;
    bool ws_turn_sent = false;
    if (ws_ready) {
        const char *eot = "{\"type\":\"end_of_turn\"}";
        if (yami_ws_send_text(&ws, eot) == 0) {
            ws_turn_sent = true;
            size_t eff_cap = 256 * 1024;
            uint8_t *rx_buf = heap_caps_malloc(eff_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!rx_buf) {
                eff_cap = 48 * 1024;
                rx_buf = heap_caps_malloc(eff_cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            }
            if (!rx_buf) {
                eff_cap = 0;
            }
            bool speaking_started = false;
            bool played = false;
            int idle_timeouts = 0;

            while (rx_buf && idle_timeouts < 120) {
                if (s_audio.barge_in) {
                    (void)yami_ws_send_text(&ws, "{\"type\":\"cancel\"}");
                    break;
                }
                uint8_t opcode = 0;
                size_t flen = 0;
                int rr = yami_ws_recv_frame(&ws, &opcode, rx_buf, eff_cap - 1, &flen, 150);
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
                        const char *rk = strstr((const char *)rx_buf, "\"req_id\"");
                        if (rk) {
                            const char *colon = strchr(rk, ':');
                            const char *q1 = colon ? strchr(colon, '"') : NULL;
                            const char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
                            if (q1 && q2 && (size_t)(q2 - q1 - 1) < sizeof(req_id)) {
                                memcpy(req_id, q1 + 1, (size_t)(q2 - q1 - 1));
                                req_id[q2 - q1 - 1] = '\0';
                            }
                        }
                        upload_camera_tool_photo(req_id);
                        continue;
                    }
                    if (strstr((const char *)rx_buf, "\"pomodoro_start\"") != NULL) {
                        char asg_id[65] = {0};
                        char ptitle[40] = {0};
                        int mins = 25;
                        const char *ak = strstr((const char *)rx_buf, "\"assignment_id\"");
                        if (ak) {
                            const char *c = strchr(ak, ':');
                            const char *q1 = c ? strchr(c, '"') : NULL;
                            const char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
                            if (q1 && q2 && (size_t)(q2 - q1 - 1) < sizeof(asg_id)) {
                                memcpy(asg_id, q1 + 1, (size_t)(q2 - q1 - 1));
                                asg_id[q2 - q1 - 1] = '\0';
                            }
                        }
                        const char *tk = strstr((const char *)rx_buf, "\"title\"");
                        if (tk) {
                            const char *c = strchr(tk, ':');
                            const char *q1 = c ? strchr(c, '"') : NULL;
                            const char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
                            if (q1 && q2 && (size_t)(q2 - q1 - 1) < sizeof(ptitle)) {
                                memcpy(ptitle, q1 + 1, (size_t)(q2 - q1 - 1));
                                ptitle[q2 - q1 - 1] = '\0';
                            }
                        }
                        const char *mk = strstr((const char *)rx_buf, "\"minutes\"");
                        if (mk) {
                            const char *c = strchr(mk, ':');
                            if (c) {
                                mins = atoi(c + 1);
                            }
                        }
                        app_hello_start_pomodoro(s_audio.controller, asg_id, ptitle, mins);
                        continue;
                    }
                    cJSON *event = cJSON_Parse((const char *)rx_buf);
                    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(event, "type"));
                    const bool done = type && strcmp(type, "turn_done") == 0;
                    const bool cancelled = type && strcmp(type, "cancelled") == 0;
                    if (done) {
                        replied = played && !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(event, "audio_available"));
                    }
                    cJSON_Delete(event);
                    if (done || cancelled) {
                        break;
                    }
                } else if (opcode == YAMI_WS_OP_BINARY && flen >= 2) {
                    if (!speaking_started) {
                        speaking_started = true;
                        s_audio.phase = YAMI_TURN_SPEAKING;
                        app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_SPEAKING);
                    }
                    const size_t aligned = flen & ~(size_t)1;
                    for (size_t off = 0; off < aligned;) {
                        if (s_audio.barge_in) {
                            (void)yami_ws_send_text(&ws, "{\"type\":\"cancel\"}");
                            goto ws_finish;
                        }
                        size_t step = (aligned - off > 2048) ? 2048 : (aligned - off);
                        if (!spk_write_with_ref(rx_buf + off, step)) {
                            goto ws_finish;
                        }
                        off += step;
                    }
                    played = true;
                }
            }
ws_finish:
            if (rx_buf) {
                free(rx_buf);
            }
        }
        yami_ws_close(&ws);
    }

    /* Once the turn was sent, the server may have already applied its actions. */
    if (!ws_turn_sent && backup_buf && captured > 1000 && captured <= YAMI_MAX_RECORD_BYTES && !s_audio.barge_in) {
        ESP_LOGW(TAG, "WS unavailable; running HTTP fallback (%u bytes)", (unsigned)captured);
        replied = run_http_fallback_turn(backup_buf, captured);
    }

    if (s_audio.barge_in_retrigger) {
        s_audio.barge_in = false;
        s_audio.barge_in_retrigger = false;
        s_audio.turn_eof = false;
        rb_reset(&s_audio.up_rb);
        s_audio.phase = YAMI_TURN_RECORDING;
        xSemaphoreGive(s_audio.turn_start_sem);
        return;
    }

    s_audio.phase = YAMI_TURN_IDLE;
    s_audio.busy = false;
    app_hello_set_voice_state(s_audio.controller, replied || s_audio.barge_in ? YAMI_VOICE_IDLE : YAMI_VOICE_ERROR);
    yami_net_request_sync();
}

static void capture_and_run_vision_turn(bool is_submission)
{
    char assignment[65] = {0};
    if (is_submission) {
        app_hello_get_submission_assignment(s_audio.controller, assignment, sizeof(assignment));
        if (!assignment[0]) {
            return;
        }
    }
    s_audio.busy = true;
    app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_THINKING);
    play_tone_hz(880.0f, 65, 6500);

    uint8_t *jpeg = NULL;
    size_t jpeg_size = 0;
    esp_err_t cam_err = yami_camera_capture_jpeg(&jpeg, &jpeg_size);
    if (cam_err != ESP_OK || !jpeg || jpeg_size < 64) {
        ESP_LOGW(TAG, "Camera capture failed (0x%x)", cam_err);
        play_tone_hz(330.0f, 180, 6500);
        if (jpeg) {
            free(jpeg);
        }
        app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_IDLE);
        s_audio.busy = false;
        return;
    }

    char url[320];
    snprintf(url, sizeof(url), "%s/v1/vision/capture-turn?purpose=%s%s%s",
             s_audio.backend_url, is_submission ? "submission" : "question",
             assignment[0] ? "&assignment_id=" : "", assignment);
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client) {
        esp_http_client_set_header(client, "Content-Type", "image/jpeg");
        set_device_headers(client);
        esp_http_client_set_post_field(client, (const char *)jpeg, (int)jpeg_size);
        if (esp_http_client_open(client, (int)jpeg_size) == ESP_OK &&
            esp_http_client_write(client, (const char *)jpeg, (int)jpeg_size) == (int)jpeg_size) {
            (void)esp_http_client_fetch_headers(client);
            if (esp_http_client_get_status_code(client) == 200) {
                size_t alloc_sz = 256 * 1024;
                uint8_t *pcm_buf = heap_caps_malloc(alloc_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (pcm_buf) {
                    size_t total_rx = 0;
                    while (total_rx < alloc_sz) {
                        size_t want = (alloc_sz - total_rx > 4096) ? 4096 : (alloc_sz - total_rx);
                        int r = esp_http_client_read(client, (char *)(pcm_buf + total_rx), (int)want);
                        if (r <= 0) {
                            break;
                        }
                        total_rx += (size_t)r;
                    }
                    const size_t aligned = total_rx & ~(size_t)1;
                    app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_SPEAKING);
                    for (size_t off = 0; off < aligned;) {
                        size_t step = (aligned - off > 4096) ? 4096 : (aligned - off);
                        spk_write_with_ref(pcm_buf + off, step);
                        off += step;
                    }
                    free(pcm_buf);
                }
            }
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(jpeg);
    app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_IDLE);
    s_audio.busy = false;
    yami_net_request_sync();
}

static void upload_camera_tool_photo(const char *req_id)
{
    play_tone_hz(880.0f, 80, 4800);
    uint8_t *jpeg = NULL;
    size_t jpeg_size = 0;
    const esp_err_t cap_err = yami_camera_capture_jpeg(&jpeg, &jpeg_size);
    if (cap_err == ESP_OK && jpeg && jpeg_size >= 64) {
        char url[288];
        if (req_id && req_id[0]) {
            snprintf(url, sizeof(url), "%s/v1/devices/camera/upload?req_id=%s", s_audio.backend_url, req_id);
        } else {
            snprintf(url, sizeof(url), "%s/v1/devices/camera/upload", s_audio.backend_url);
        }
        esp_http_client_config_t cfg = {
            .disable_auto_redirect = true,
            .url = url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = 20000,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            esp_http_client_set_header(client, "Content-Type", "image/jpeg");
            set_device_headers(client);
            esp_http_client_set_post_field(client, (const char *)jpeg, (int)jpeg_size);
            const esp_err_t http_err = esp_http_client_perform(client);
            const int status = esp_http_client_get_status_code(client);
            if (http_err != ESP_OK || status != 200) {
                ESP_LOGW(TAG, "Camera tool upload failed (req=%s, err=0x%x, status=%d)",
                         req_id ? req_id : "", http_err, status);
            } else {
                ESP_LOGI(TAG, "Camera tool photo uploaded (req=%s, bytes=%u)",
                         req_id ? req_id : "", (unsigned)jpeg_size);
            }
            esp_http_client_cleanup(client);
        }
    } else {
        ESP_LOGW(TAG, "Camera tool capture failed (req=%s, err=0x%x)", req_id ? req_id : "", cap_err);
    }
    if (jpeg) {
        free(jpeg);
    }
}

static void capture_and_run_desk_check(void)
{
    s_audio.busy = true;
    play_tone_hz(880.0f, 80, 4800);
    uint8_t *jpeg = NULL;
    size_t jpeg_size = 0;
    if (yami_camera_capture_jpeg(&jpeg, &jpeg_size) == ESP_OK && jpeg && jpeg_size >= 64) {
        char url[256];
        snprintf(url, sizeof(url), "%s/v1/vision/desk-check", s_audio.backend_url);
        esp_http_client_config_t cfg = {
            .disable_auto_redirect = true,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .url = url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = 20000,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            esp_http_client_set_header(client, "Content-Type", "image/jpeg");
            set_device_headers(client);
            esp_http_client_set_post_field(client, (const char *)jpeg, (int)jpeg_size);
            (void)esp_http_client_perform(client);
            esp_http_client_cleanup(client);
        }
    }
    if (jpeg) {
        free(jpeg);
    }
    s_audio.busy = false;
}

#define YAMI_REMINDER_ID_SIZE 65
#define YAMI_REMINDER_MAX_BYTES (1024 * 1024)
typedef struct {
    char id[YAMI_REMINDER_ID_SIZE];
    uint8_t *pcm;
    size_t size;
    int slot;
    TickType_t received_at;
} yami_reminder_audio_t;

static QueueHandle_t s_reminder_audio;
static QueueHandle_t s_reminder_receipts;
static char s_last_played_reminder[YAMI_REMINDER_ID_SIZE];

static bool reminder_playback_available(void)
{
    return s_audio.spk && !s_audio.busy && !s_audio.ptt_held &&
           !s_audio.ptt_trigger && app_hello_is_home(s_audio.controller);
}

static esp_err_t reminder_response_header(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_HEADER ||
        !event->header_key || strcasecmp(event->header_key, "X-Yami-Reminder-Id") != 0) {
        return ESP_OK;
    }
    yami_reminder_audio_t *reminder = event->user_data;
    const char *id = event->header_value;
    if (id && strlen(id) == 16 && strncmp(id, "rem_", 4) == 0 &&
        strspn(id + 4, "0123456789abcdef") == 12) {
        strlcpy(reminder->id, id, sizeof(reminder->id));
    }
    return ESP_OK;
}

static void fetch_scheduled_reminder(void)
{
    yami_reminder_audio_t reminder = {.slot = app_hello_get_student_slot(s_audio.controller)};
    char url[240];
    snprintf(url, sizeof(url), "%s/v1/devices/reminders/claim?slot=%d", s_audio.backend_url, reminder.slot);
    const esp_http_client_config_t config = {
        .disable_auto_redirect = true,
        .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 12000,
        .event_handler = reminder_response_header, .user_data = &reminder,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return;
    }
    set_device_headers(client);
    if (esp_http_client_open(client, 0) == ESP_OK) {
        const int64_t length = esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200 && reminder.id[0] &&
            length >= 2 && length <= YAMI_REMINDER_MAX_BYTES && (length % 2) == 0) {
            reminder.pcm = heap_caps_malloc((size_t)length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            while (reminder.pcm && reminder.size < (size_t)length) {
                const int count = esp_http_client_read(client, (char *)reminder.pcm + reminder.size,
                                                       (int)((size_t)length - reminder.size));
                if (count <= 0) {
                    break;
                }
                reminder.size += (size_t)count;
            }
            if (reminder.pcm && reminder.size == (size_t)length) {
                reminder.received_at = xTaskGetTickCount();
                if (xQueueSend(s_reminder_audio, &reminder, 0) == pdTRUE) {
                    reminder.pcm = NULL;
                }
            }
        }
    }
    free(reminder.pcm);
    esp_http_client_cleanup(client);
}

static bool post_reminder_receipt(const char *id)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/reminders/%s/played", s_audio.backend_url, id);
    const esp_http_client_config_t config = {
        .disable_auto_redirect = true,
        .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 2500,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return false;
    }
    set_device_headers(client);
    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return err == ESP_OK && (status == 204 || status == 404 || status == 401);
}

static void reminder_net_task(void *arg)
{
    (void)arg;
    char pending_receipt[YAMI_REMINDER_ID_SIZE];
    strlcpy(pending_receipt, s_last_played_reminder, sizeof(pending_receipt));
    for (;;) {
        if (pending_receipt[0] && post_reminder_receipt(pending_receipt)) {
            pending_receipt[0] = '\0';
        }
        if (!pending_receipt[0] && reminder_playback_available() &&
            uxQueueMessagesWaiting(s_reminder_audio) == 0) {
            fetch_scheduled_reminder();
        }
        char played[YAMI_REMINDER_ID_SIZE];
        if (xQueueReceive(s_reminder_receipts, played, pdMS_TO_TICKS(15000)) == pdTRUE) {
            strlcpy(pending_receipt, played, sizeof(pending_receipt));
        }
    }
}

static void play_scheduled_reminder(yami_reminder_audio_t *reminder)
{
    if (!reminder_playback_available() || reminder->slot != app_hello_get_student_slot(s_audio.controller) ||
        xTaskGetTickCount() - reminder->received_at > pdMS_TO_TICKS(10000)) {
        free(reminder->pcm);
        return;
    }

    bool played = strcmp(s_last_played_reminder, reminder->id) == 0;
    if (!played) {
        s_audio.busy = true;
        s_audio.barge_in = false;
        s_audio.phase = YAMI_TURN_SPEAKING;
        app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_SPEAKING);
        size_t offset = 0;
        while (offset < reminder->size && !s_audio.barge_in &&
               reminder->slot == app_hello_get_student_slot(s_audio.controller)) {
            const size_t remaining = reminder->size - offset;
            const size_t bytes = remaining < 2048 ? remaining : 2048;
            if (!spk_write_with_ref(reminder->pcm + offset, bytes)) {
                break;
            }
            offset += bytes;
        }
        played = offset == reminder->size;
        s_audio.phase = YAMI_TURN_IDLE;
        s_audio.busy = false;
        s_audio.barge_in = false;
        if (s_audio.ptt_held) {
            s_audio.ptt_trigger = true;
        }
        app_hello_set_voice_state(s_audio.controller, YAMI_VOICE_IDLE);
    }
    free(reminder->pcm);
    if (played) {
        if (strcmp(s_last_played_reminder, reminder->id) != 0) {
            strlcpy(s_last_played_reminder, reminder->id, sizeof(s_last_played_reminder));
            if (!yami_nvs_save_last_played_reminder(reminder->id)) {
                ESP_LOGW(TAG, "Could not persist reminder playback receipt");
            }
        }
        xQueueOverwrite(s_reminder_receipts, s_last_played_reminder);
    }
}

static void yami_voice_net_task(void *arg)
{
    (void)arg;
    if (s_audio.interact_ready_sem) {
        (void)xSemaphoreTake(s_audio.interact_ready_sem, pdMS_TO_TICKS(7000));
    }
    vTaskDelay(pdMS_TO_TICKS(400));

    s_audio.spk = bsp_audio_codec_speaker_init();
    if (s_audio.spk) {
        esp_codec_dev_sample_info_t out = {
            .sample_rate = YAMI_SAMPLE_RATE,
            .bits_per_sample = 16,
            .channel = 1,
            .channel_mask = 0,
        };
        if (esp_codec_dev_open(s_audio.spk, &out) == ESP_CODEC_DEV_OK) {
            s_audio.volume_idx = 1;
            (void)esp_codec_dev_set_out_vol(s_audio.spk, k_volume_steps[s_audio.volume_idx]);
            play_tone_hz(523.25f, 110, 6000);
            play_tone_hz(659.25f, 150, 6000);
        } else {
            s_audio.spk = NULL;
        }
    }

    s_audio.mic = bsp_audio_codec_microphone_init();
    if (s_audio.mic) {
        esp_codec_dev_sample_info_t in = {
            .sample_rate = YAMI_SAMPLE_RATE,
            .bits_per_sample = 16,
            .channel = 1,
            .channel_mask = 0,
        };
        if (esp_codec_dev_open(s_audio.mic, &in) == ESP_CODEC_DEV_OK) {
            (void)esp_codec_dev_set_in_gain(s_audio.mic, 30.0f);
        } else {
            s_audio.mic = NULL;
        }
    }

    uint8_t *backup_buf = heap_caps_malloc(YAMI_MAX_RECORD_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    (void)rb_init(&s_audio.ref_rb, YAMI_REF_RB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    (void)rb_init(&s_audio.up_rb, YAMI_UP_RB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    /* Direct WakeNet9 single-task on Core 1 (avoids ESP32-S31 AFE internal task WDT hang) */
    if (s_audio.mic) {
        srmodel_list_t *models = esp_srmodel_init("model");
        const esp_wn_iface_t *wn = NULL;
        model_iface_data_t *wn_data = NULL;
        if (models) {
            char *wn_name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
            if (wn_name) {
                wn = esp_wn_handle_from_name(wn_name);
                if (wn) {
                    wn_data = wn->create(wn_name, DET_MODE_95);
                    if (wn_data) {
                        ESP_LOGI(TAG, "Direct WakeNet9 (%s) ready (chunk=%d samples, single-task Core 1)",
                                 wn_name, wn->get_samp_chunksize(wn_data));
                    }
                }
            }
        }
        direct_wn_ctx_t *ctx = calloc(1, sizeof(direct_wn_ctx_t));
        if (ctx) {
            ctx->wn = wn;
            ctx->wn_data = wn_data;
            xTaskCreatePinnedToCore(direct_wakenet_task, "yami_wn_direct", 8 * 1024, ctx, 3, NULL, 1);
        }
    }

    if (s_audio.spk) {
        s_reminder_audio = xQueueCreate(1, sizeof(yami_reminder_audio_t));
        s_reminder_receipts = xQueueCreate(1, YAMI_REMINDER_ID_SIZE);
        (void)yami_nvs_load_last_played_reminder(s_last_played_reminder, sizeof(s_last_played_reminder));
        if (!s_reminder_audio || !s_reminder_receipts ||
            xTaskCreatePinnedToCore(reminder_net_task, "yami_reminders", 6144, NULL, 2, NULL, 0) != pdPASS) {
            if (s_reminder_audio) {
                vQueueDelete(s_reminder_audio);
                s_reminder_audio = NULL;
            }
            if (s_reminder_receipts) {
                vQueueDelete(s_reminder_receipts);
                s_reminder_receipts = NULL;
            }
            ESP_LOGW(TAG, "Could not start reminder polling");
        }
    }

    for (;;) {
        if (xSemaphoreTake(s_audio.turn_start_sem, pdMS_TO_TICKS(50)) == pdTRUE) {
            run_full_duplex_ws_turn(backup_buf);
            continue;
        }
        if (s_audio.vision_trigger && !s_audio.busy) {
            const bool is_sub = s_audio.vision_is_submission;
            s_audio.vision_trigger = false;
            capture_and_run_vision_turn(is_sub);
            continue;
        }
        yami_camera_request_t capture;
        if (!s_audio.busy && s_camera_requests && xQueueReceive(s_camera_requests, &capture, 0) == pdTRUE) {
            if (capture.student_slot == app_hello_get_student_slot(s_audio.controller) &&
                xTaskGetTickCount() - capture.queued_at <= pdMS_TO_TICKS(1000)) {
                s_audio.busy = true;
                upload_camera_tool_photo(capture.request_id);
                s_audio.busy = false;
                yami_net_request_sync();
            }
            continue;
        }
        if (s_audio.desk_check_trigger && !s_audio.busy) {
            s_audio.desk_check_trigger = false;
            capture_and_run_desk_check();
            continue;
        }
        yami_reminder_audio_t reminder;
        if (s_reminder_audio && reminder_playback_available() &&
            xQueueReceive(s_reminder_audio, &reminder, 0) == pdTRUE) {
            play_scheduled_reminder(&reminder);
        }
    }
}

esp_err_t yami_audio_start(app_hello_handle_t controller, const char *backend_base_url)
{
    if (!backend_base_url) {
        return ESP_ERR_INVALID_ARG;
    }
    s_audio.controller = controller;
    if (!yami_nvs_load_backend_url(s_audio.backend_url, sizeof(s_audio.backend_url))) {
        snprintf(s_audio.backend_url, sizeof(s_audio.backend_url), "%s", backend_base_url);
    }
    ESP_LOGI(TAG, "Audio/vision backend URL: %s", s_audio.backend_url);
    s_audio.interact_ready_sem = xSemaphoreCreateBinary();
    s_audio.turn_start_sem = xSemaphoreCreateBinary();
    s_camera_requests = xQueueCreate(1, sizeof(yami_camera_request_t));
    s_audio.phase = YAMI_TURN_IDLE;
    /* Core 0: WebSocket voice & vision I/O (Priority 4, decoupled from Core 1 AFE/WakeNet DSP) */
    xTaskCreatePinnedToCore(yami_voice_net_task, "yami_voice_net", 12 * 1024, NULL, 4, NULL, 0);
    return ESP_OK;
}

void yami_audio_notify_interact_ready(void)
{
    if (s_audio.interact_ready_sem) {
        xSemaphoreGive(s_audio.interact_ready_sem);
    }
}

void yami_audio_trigger_voice_turn(void)
{
    s_audio.ptt_trigger = true;
}

void yami_audio_trigger_vision_turn(bool is_submission)
{
    if (!s_audio.busy) {
        s_audio.vision_is_submission = is_submission;
        s_audio.vision_trigger = true;
    }
}

void yami_audio_trigger_desk_check(void)
{
    if (!s_audio.busy) {
        s_audio.desk_check_trigger = true;
    }
}

bool yami_audio_queue_camera_capture(const char *request_id, int student_slot)
{
    const char *prefix = "cam_wb_";
    const size_t prefix_len = strlen(prefix);
    if (!s_camera_requests || s_audio.busy || student_slot != app_hello_get_student_slot(s_audio.controller) ||
        strncmp(request_id, prefix, prefix_len) != 0 ||
        strlen(request_id) != prefix_len + 32 || strspn(request_id + prefix_len, "0123456789abcdef") != 32) {
        return false;
    }
    yami_camera_request_t capture = {.student_slot = student_slot, .queued_at = xTaskGetTickCount()};
    snprintf(capture.request_id, sizeof(capture.request_id), "%s", request_id);
    return xQueueSend(s_camera_requests, &capture, 0) == pdTRUE;
}

void yami_audio_set_ptt_held(bool held)
{
    s_audio.ptt_held = held;
}

bool yami_audio_is_busy(void)
{
    return s_audio.busy;
}

int yami_audio_cycle_volume(void)
{
    s_audio.volume_idx = (s_audio.volume_idx + 1) % 4;
    const int vol = k_volume_steps[s_audio.volume_idx];
    if (s_audio.spk) {
        (void)esp_codec_dev_set_out_vol(s_audio.spk, vol);
    }
    play_tone_hz(659.25f, 70, 5000);
    return vol;
}
