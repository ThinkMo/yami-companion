// SPDX-License-Identifier: Apache-2.0
#include "yami_voice_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "yami_cloud_ai.h"
#include "yami_cloud_tc3.h"

#ifdef YAMI_HOST_TEST
#include <pthread.h>
#else
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#ifndef YAMI_HOST_TEST
static const char *TAG = "yami_ve_pipe";
static portMUX_TYPE s_pipe_spin = portMUX_INITIALIZER_UNLOCKED;
#else
static pthread_mutex_t s_pipe_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

static yami_config_t s_pipe_cfg;
static bool s_pipe_has_cfg = false;
static int s_pipe_slot = 0;
static int s_last_err_reason = YAMI_ERR_NONE;

static void pipe_lock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&s_pipe_mutex);
#else
    taskENTER_CRITICAL(&s_pipe_spin);
#endif
}

static void pipe_unlock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_unlock(&s_pipe_mutex);
#else
    taskEXIT_CRITICAL(&s_pipe_spin);
#endif
}

static void *pipe_psram_alloc(size_t sz)
{
#ifdef YAMI_HOST_TEST
    return calloc(1U, sz);
#else
    void *p = heap_caps_calloc(1U, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = calloc(1U, sz);
    }
    return p;
#endif
}

static void pipe_set_state(const yami_voice_sink_t *sink, int state)
{
    if (sink && sink->set_voice_state) {
        sink->set_voice_state(state, sink->ctx);
    }
}

static bool pipe_is_cancelled(const yami_voice_sink_t *sink)
{
    return sink && sink->is_cancelled && sink->is_cancelled(sink->ctx);
}

static bool pipe_has_required_keys(const yami_config_t *cfg)
{
    return cfg &&
           cfg->llm_base_url[0] != '\0' &&
           cfg->llm_api_key[0] != '\0' &&
           cfg->tc_secret_id[0] != '\0' &&
           cfg->tc_secret_key[0] != '\0';
}

static int pipe_map_err_reason(esp_err_t err, int http_status)
{
    if (http_status == 401 || http_status == 403 || http_status == 429) {
        return YAMI_ERR_AUTH_QUOTA;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return YAMI_ERR_TIME_UNSYNCED;
    }
    if (err == ESP_ERR_NO_MEM) {
        return YAMI_ERR_INTERNAL;
    }
    return YAMI_ERR_NETWORK;
}

typedef struct {
    const yami_voice_sink_t *sink;
    bool speaking_notified;
} pipe_tts_ctx_t;

static bool pipe_tts_write_cb(const void *pcm, size_t len, void *ctx)
{
    pipe_tts_ctx_t *p = (pipe_tts_ctx_t *)ctx;
    if (!p || !p->sink || !p->sink->write_pcm) {
        return false;
    }
    if (!p->speaking_notified) {
        p->speaking_notified = true;
        pipe_set_state(p->sink, YAMI_VE_STATE_SPEAKING);
    }
    return p->sink->write_pcm(pcm, len, p->sink->ctx);
}

static bool pipe_tts_cancel_cb(void *ctx)
{
    pipe_tts_ctx_t *p = (pipe_tts_ctx_t *)ctx;
    return p ? pipe_is_cancelled(p->sink) : false;
}

void yami_voice_engine_pipeline_set_config(const yami_config_t *cfg, int student_slot)
{
    pipe_lock();
    if (cfg) {
        s_pipe_cfg = *cfg;
        s_pipe_has_cfg = true;
    } else {
        memset(&s_pipe_cfg, 0, sizeof(s_pipe_cfg));
        s_pipe_has_cfg = false;
    }
    if (student_slot >= 0 && student_slot < YAMI_CLOUD_AI_MAX_STUDENTS) {
        s_pipe_slot = student_slot;
    } else {
        s_pipe_slot = 0;
    }
    pipe_unlock();
}

void yami_voice_engine_pipeline_set_student_slot(int student_slot)
{
    if (student_slot < 0 || student_slot >= YAMI_CLOUD_AI_MAX_STUDENTS) {
        return;
    }
    pipe_lock();
    s_pipe_slot = student_slot;
    pipe_unlock();
}

const yami_config_t *yami_voice_engine_pipeline_get_config(void)
{
    return s_pipe_has_cfg ? &s_pipe_cfg : NULL;
}

int yami_voice_engine_pipeline_last_err_reason(void)
{
    pipe_lock();
    int r = s_last_err_reason;
    pipe_unlock();
    return r;
}

static esp_err_t pipeline_validate_ready(
    yami_config_t *out_cfg,
    int *out_slot,
    const yami_voice_sink_t *sink,
    int *out_err_reason
)
{
    pipe_lock();
    bool has_cfg = s_pipe_has_cfg;
    if (has_cfg) {
        *out_cfg = s_pipe_cfg;
    } else {
        memset(out_cfg, 0, sizeof(*out_cfg));
    }
    if (out_slot) {
        *out_slot = s_pipe_slot;
    }
    s_last_err_reason = YAMI_ERR_NONE;
    pipe_unlock();

    if (!has_cfg || !pipe_has_required_keys(out_cfg)) {
        if (out_err_reason) {
            *out_err_reason = YAMI_ERR_MISSING_KEY;
        }
        pipe_lock();
        s_last_err_reason = YAMI_ERR_MISSING_KEY;
        pipe_unlock();
        pipe_set_state(sink, YAMI_VE_STATE_ERROR);
        return ESP_ERR_INVALID_ARG;
    }

    if (!yami_time_is_synced()) {
        if (out_err_reason) {
            *out_err_reason = YAMI_ERR_TIME_UNSYNCED;
        }
        pipe_lock();
        s_last_err_reason = YAMI_ERR_TIME_UNSYNCED;
        pipe_unlock();
        pipe_set_state(sink, YAMI_VE_STATE_ERROR);
        return ESP_ERR_INVALID_STATE;
    }

    return ESP_OK;
}

typedef struct {
    yami_config_t cfg;
    char utterance[1024];
    char spoken[512];
} pipe_audio_scratch_t;

static esp_err_t pipeline_run_audio_turn(
    const uint8_t *pcm,
    size_t pcm_len,
    bool allow_writes,
    const yami_voice_sink_t *sink,
    int *out_err_reason
)
{
    if (out_err_reason) {
        *out_err_reason = YAMI_ERR_NONE;
    }

    pipe_audio_scratch_t *sc = (pipe_audio_scratch_t *)pipe_psram_alloc(sizeof(*sc));
    if (!sc) {
        if (out_err_reason) {
            *out_err_reason = YAMI_ERR_INTERNAL;
        }
        pipe_set_state(sink, YAMI_VE_STATE_ERROR);
        return ESP_ERR_NO_MEM;
    }

    int slot = 0;
    esp_err_t err = pipeline_validate_ready(&sc->cfg, &slot, sink, out_err_reason);
    if (err != ESP_OK) {
        free(sc);
        return err;
    }

    if (!pcm || pcm_len == 0U) {
        if (out_err_reason) {
            *out_err_reason = YAMI_ERR_INTERNAL;
        }
        free(sc);
        return ESP_ERR_INVALID_ARG;
    }

    if (pipe_is_cancelled(sink)) {
        free(sc);
        return ESP_OK;
    }

    pipe_set_state(sink, YAMI_VE_STATE_THINKING);

    /* 1. ASR (serialized via global TLS mutex) */
    int http_status = 0;
    if (!yami_cloud_ai_lock(15000)) {
        if (out_err_reason) {
            *out_err_reason = YAMI_ERR_NETWORK;
        }
        pipe_set_state(sink, YAMI_VE_STATE_ERROR);
        free(sc);
        return ESP_ERR_TIMEOUT;
    }
    err = yami_tc_asr_pcm(
        &sc->cfg, pcm, pcm_len, sc->utterance, sizeof(sc->utterance), &http_status
    );
    yami_cloud_ai_unlock();

    if (err != ESP_OK) {
        int reason = pipe_map_err_reason(err, http_status);
        if (out_err_reason) {
            *out_err_reason = reason;
        }
        pipe_lock();
        s_last_err_reason = reason;
        pipe_unlock();
#ifndef YAMI_HOST_TEST
        ESP_LOGW(TAG, "Pipeline ASR failed (err=0x%x, http=%d, reason=%d)", err, http_status, reason);
#endif
        pipe_set_state(sink, YAMI_VE_STATE_ERROR);
        free(sc);
        return err;
    }

    if (pipe_is_cancelled(sink)) {
        free(sc);
        return ESP_OK;
    }

    /* 2. LLM Voice Turn (or gentle prompt on empty ASR) */
    if (sc->utterance[0] == '\0') {
        snprintf(sc->spoken, sizeof(sc->spoken), "没听清呀，再说一遍好吗？");
    } else {
        bool captured_photo = false;
        http_status = 0;
        err = yami_cloud_ai_voice_turn(
            &sc->cfg,
            slot,
            sc->utterance,
            allow_writes,
            sc->spoken,
            sizeof(sc->spoken),
            &captured_photo,
            &http_status
        );
        if (err != ESP_OK) {
            int reason = pipe_map_err_reason(err, http_status);
            if (out_err_reason) {
                *out_err_reason = reason;
            }
            pipe_lock();
            s_last_err_reason = reason;
            pipe_unlock();
#ifndef YAMI_HOST_TEST
            ESP_LOGW(TAG, "Pipeline LLM failed (err=0x%x, http=%d, reason=%d)", err, http_status, reason);
#endif
            pipe_set_state(sink, YAMI_VE_STATE_ERROR);
            free(sc);
            return err;
        }
    }

    if (pipe_is_cancelled(sink)) {
        free(sc);
        return ESP_OK;
    }

    /* 3. TTS Playback (serialized via global TLS mutex, honoring Barge-In) */
    if (sink && sink->write_pcm && sc->spoken[0] != '\0') {
        pipe_tts_ctx_t tts_ctx = {.sink = sink, .speaking_notified = false};
        http_status = 0;
        if (!yami_cloud_ai_lock(15000)) {
            if (out_err_reason) {
                *out_err_reason = YAMI_ERR_NETWORK;
            }
            pipe_set_state(sink, YAMI_VE_STATE_ERROR);
            free(sc);
            return ESP_ERR_TIMEOUT;
        }
        err = yami_tc_tts_play(
            &sc->cfg,
            sc->spoken,
            pipe_tts_write_cb,
            pipe_tts_cancel_cb,
            &tts_ctx,
            &http_status
        );
        yami_cloud_ai_unlock();

        if (err != ESP_OK && !pipe_is_cancelled(sink)) {
            int reason = pipe_map_err_reason(err, http_status);
            if (out_err_reason) {
                *out_err_reason = reason;
            }
            pipe_lock();
            s_last_err_reason = reason;
            pipe_unlock();
#ifndef YAMI_HOST_TEST
            ESP_LOGW(TAG, "Pipeline TTS failed (err=0x%x, http=%d, reason=%d)", err, http_status, reason);
#endif
            pipe_set_state(sink, YAMI_VE_STATE_ERROR);
            free(sc);
            return err;
        }
    }

    free(sc);
    return ESP_OK;
}

typedef struct {
    yami_config_t cfg;
    char spoken[512];
} pipe_vision_scratch_t;

static esp_err_t pipeline_run_vision_turn(
    const uint8_t *jpeg,
    size_t jpeg_len,
    bool is_submission,
    const char *asg_id,
    const yami_voice_sink_t *sink
)
{
    pipe_vision_scratch_t *sc = (pipe_vision_scratch_t *)pipe_psram_alloc(sizeof(*sc));
    if (!sc) {
        pipe_lock();
        s_last_err_reason = YAMI_ERR_INTERNAL;
        pipe_unlock();
        pipe_set_state(sink, YAMI_VE_STATE_ERROR);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = pipeline_validate_ready(&sc->cfg, NULL, sink, NULL);
    if (err != ESP_OK) {
        free(sc);
        return err;
    }

    if (!jpeg || jpeg_len < 16U) {
        pipe_lock();
        s_last_err_reason = YAMI_ERR_INTERNAL;
        pipe_unlock();
        free(sc);
        return ESP_ERR_INVALID_ARG;
    }

    if (pipe_is_cancelled(sink)) {
        free(sc);
        return ESP_OK;
    }

    pipe_set_state(sink, YAMI_VE_STATE_THINKING);

    int http_status = 0;
    err = yami_cloud_ai_vision_jpeg(
        &sc->cfg,
        jpeg,
        jpeg_len,
        is_submission,
        asg_id,
        sc->spoken,
        sizeof(sc->spoken),
        &http_status
    );
    if (err != ESP_OK) {
        int reason = pipe_map_err_reason(err, http_status);
        pipe_lock();
        s_last_err_reason = reason;
        pipe_unlock();
#ifndef YAMI_HOST_TEST
        ESP_LOGW(TAG, "Pipeline Vision failed (err=0x%x, http=%d, reason=%d)", err, http_status, reason);
#endif
        pipe_set_state(sink, YAMI_VE_STATE_ERROR);
        free(sc);
        return err;
    }

    if (pipe_is_cancelled(sink)) {
        free(sc);
        return ESP_OK;
    }

    if (sink && sink->write_pcm && sc->spoken[0] != '\0') {
        pipe_tts_ctx_t tts_ctx = {.sink = sink, .speaking_notified = false};
        http_status = 0;
        if (!yami_cloud_ai_lock(15000)) {
            pipe_lock();
            s_last_err_reason = YAMI_ERR_NETWORK;
            pipe_unlock();
            pipe_set_state(sink, YAMI_VE_STATE_ERROR);
            free(sc);
            return ESP_ERR_TIMEOUT;
        }
        err = yami_tc_tts_play(
            &sc->cfg,
            sc->spoken,
            pipe_tts_write_cb,
            pipe_tts_cancel_cb,
            &tts_ctx,
            &http_status
        );
        yami_cloud_ai_unlock();

        if (err != ESP_OK && !pipe_is_cancelled(sink)) {
            int reason = pipe_map_err_reason(err, http_status);
            pipe_lock();
            s_last_err_reason = reason;
            pipe_unlock();
#ifndef YAMI_HOST_TEST
            ESP_LOGW(TAG, "Pipeline Vision TTS failed (err=0x%x, http=%d, reason=%d)", err, http_status, reason);
#endif
            pipe_set_state(sink, YAMI_VE_STATE_ERROR);
            free(sc);
            return err;
        }
    }

    free(sc);
    return ESP_OK;
}

static const yami_voice_engine_t s_pipeline_engine = {
    .name = "pipeline",
    .run_audio_turn = pipeline_run_audio_turn,
    .run_vision_turn = pipeline_run_vision_turn,
};

const yami_voice_engine_t *yami_voice_engine_pipeline(void)
{
    return &s_pipeline_engine;
}
