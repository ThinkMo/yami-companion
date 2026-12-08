// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "yami_voice_engine.h"
#include "yami_cloud_ai.h"
#include "yami_cloud_tc3.h"

#ifdef TEST_AUDIO_AND_SERVER
#include "yami_audio.h"
#endif

static int s_tests_run = 0;

#define RUN_TEST(fn)                                                           \
    do {                                                                       \
        fn();                                                                  \
        s_tests_run++;                                                         \
    } while (0)

typedef struct {
    size_t pcm_bytes;
    int pcm_chunks;
    int cancel_after_chunks;
    bool cancelled;
    int last_state;
    bool saw_thinking;
    bool saw_speaking;
    bool saw_error;
} test_sink_ctx_t;

static bool test_sink_write_pcm(const void *pcm, size_t len, void *ctx)
{
    test_sink_ctx_t *sc = (test_sink_ctx_t *)ctx;
    (void)pcm;
    sc->pcm_bytes += len;
    sc->pcm_chunks++;
    if (sc->cancel_after_chunks > 0 && sc->pcm_chunks >= sc->cancel_after_chunks) {
        sc->cancelled = true;
    }
    return true;
}

static bool test_sink_is_cancelled(void *ctx)
{
    const test_sink_ctx_t *sc = (const test_sink_ctx_t *)ctx;
    return sc->cancelled;
}

static void test_sink_set_state(int state, void *ctx)
{
    test_sink_ctx_t *sc = (test_sink_ctx_t *)ctx;
    sc->last_state = state;
    if (state == YAMI_VE_STATE_THINKING) {
        sc->saw_thinking = true;
    } else if (state == YAMI_VE_STATE_SPEAKING) {
        sc->saw_speaking = true;
    } else if (state == YAMI_VE_STATE_ERROR) {
        sc->saw_error = true;
    }
}

static yami_voice_sink_t make_sink(test_sink_ctx_t *ctx)
{
    yami_voice_sink_t s = {
        .write_pcm = test_sink_write_pcm,
        .is_cancelled = test_sink_is_cancelled,
        .set_voice_state = test_sink_set_state,
        .ctx = ctx,
    };
    return s;
}

static yami_config_t make_valid_cfg(void)
{
    yami_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = YAMI_MODE_STANDALONE;
    snprintf(cfg.llm_base_url, sizeof(cfg.llm_base_url), "https://api.hunyuan.cloud.tencent.com/v1");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-test-key");
    snprintf(cfg.llm_model, sizeof(cfg.llm_model), "hunyuan-turbos-latest");
    snprintf(cfg.llm_vision_model, sizeof(cfg.llm_vision_model), "hunyuan-turbos-vision");
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "AKID_TEST");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "SECRET_TEST");
    cfg.tc_voice_type = 101001;
    return cfg;
}

#ifndef TEST_AUDIO_AND_SERVER

/* ---------------- Host Mocks for Pipeline Dispatch Tests ---------------- */

static bool g_time_synced = true;
static int g_lock_depth = 0;
static int g_asr_calls = 0;
static int g_llm_calls = 0;
static int g_vision_calls = 0;
static int g_tts_calls = 0;

static esp_err_t g_asr_err = ESP_OK;
static int g_asr_http = 200;
static char g_asr_text[256] = "数学作业写完了";

static esp_err_t g_llm_err = ESP_OK;
static int g_llm_http = 200;
static char g_llm_spoken[256] = "真棒，奖励你二十宠粮币！";
static bool g_last_allow_writes = true;
static int g_last_slot = -1;
static char g_last_utterance[256] = {0};

static esp_err_t g_vision_err = ESP_OK;
static int g_vision_http = 200;
static char g_vision_spoken[256] = "先看看题目给了什么条件。";
static bool g_last_vis_sub = false;
static char g_last_vis_asg[64] = {0};

static esp_err_t g_tts_err = ESP_OK;
static int g_tts_http = 200;
static int g_tts_total_chunks = 3;
static char g_last_tts_text[256] = {0};

static void reset_mocks(void)
{
    g_time_synced = true;
    g_lock_depth = 0;
    g_asr_calls = 0;
    g_llm_calls = 0;
    g_vision_calls = 0;
    g_tts_calls = 0;

    g_asr_err = ESP_OK;
    g_asr_http = 200;
    snprintf(g_asr_text, sizeof(g_asr_text), "数学作业写完了");

    g_llm_err = ESP_OK;
    g_llm_http = 200;
    snprintf(g_llm_spoken, sizeof(g_llm_spoken), "真棒，奖励你二十宠粮币！");
    g_last_allow_writes = true;
    g_last_slot = -1;
    g_last_utterance[0] = '\0';

    g_vision_err = ESP_OK;
    g_vision_http = 200;
    snprintf(g_vision_spoken, sizeof(g_vision_spoken), "先看看题目给了什么条件。");
    g_last_vis_sub = false;
    g_last_vis_asg[0] = '\0';

    g_tts_err = ESP_OK;
    g_tts_http = 200;
    g_tts_total_chunks = 3;
    g_last_tts_text[0] = '\0';
}

bool yami_time_is_synced(void)
{
    return g_time_synced;
}

bool yami_cloud_ai_lock(int timeout_ms)
{
    (void)timeout_ms;
    assert(g_lock_depth == 0);
    g_lock_depth++;
    return true;
}

void yami_cloud_ai_unlock(void)
{
    assert(g_lock_depth == 1);
    g_lock_depth--;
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
    (void)cfg;
    (void)pcm;
    (void)pcm_len;
    g_asr_calls++;
    if (out_http_status) {
        *out_http_status = g_asr_http;
    }
    if (out_text && text_cap > 0U) {
        snprintf(out_text, text_cap, "%s", g_asr_text);
    }
    return g_asr_err;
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
    (void)cfg;
    assert(g_lock_depth == 0);
    g_llm_calls++;
    g_last_slot = student_slot;
    g_last_allow_writes = allow_writes;
    snprintf(g_last_utterance, sizeof(g_last_utterance), "%s", utterance ? utterance : "");
    if (out_captured_photo) {
        *out_captured_photo = false;
    }
    if (out_http_status) {
        *out_http_status = g_llm_http;
    }
    if (out_spoken && spoken_cap > 0U) {
        snprintf(out_spoken, spoken_cap, "%s", g_llm_spoken);
    }
    return g_llm_err;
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
    (void)cfg;
    (void)jpeg;
    (void)jpeg_len;
    assert(g_lock_depth == 0);
    g_vision_calls++;
    g_last_vis_sub = is_submission;
    snprintf(g_last_vis_asg, sizeof(g_last_vis_asg), "%s", asg_id ? asg_id : "");
    if (out_http_status) {
        *out_http_status = g_vision_http;
    }
    if (out_spoken && spoken_cap > 0U) {
        snprintf(out_spoken, spoken_cap, "%s", g_vision_spoken);
    }
    return g_vision_err;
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
    (void)cfg;
    g_tts_calls++;
    snprintf(g_last_tts_text, sizeof(g_last_tts_text), "%s", text ? text : "");
    if (out_http_status) {
        *out_http_status = g_tts_http;
    }
    if (g_tts_err != ESP_OK) {
        return g_tts_err;
    }
    uint8_t dummy_pcm[64];
    memset(dummy_pcm, 0x11, sizeof(dummy_pcm));
    for (int i = 0; i < g_tts_total_chunks; i++) {
        if (is_cancelled_cb && is_cancelled_cb(ctx)) {
            break;
        }
        if (write_pcm_cb && !write_pcm_cb(dummy_pcm, sizeof(dummy_pcm), ctx)) {
            break;
        }
    }
    return ESP_OK;
}

static void test_pipeline_missing_key_rejected(void)
{
    const yami_voice_engine_t *eng = yami_voice_engine_pipeline();
    assert(eng != NULL);
    assert(strcmp(eng->name, "pipeline") == 0);

    const uint8_t pcm[320] = {0};
    const uint8_t jpeg[64] = {0xFF, 0xD8};

    /* Case A: empty llm_api_key */
    reset_mocks();
    yami_config_t cfg = make_valid_cfg();
    cfg.llm_api_key[0] = '\0';
    yami_voice_engine_pipeline_set_config(&cfg, 0);

    test_sink_ctx_t sctx = {0};
    yami_voice_sink_t sink = make_sink(&sctx);
    int reason = YAMI_ERR_NONE;
    esp_err_t err = eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason);
    assert(err == ESP_ERR_INVALID_ARG);
    assert(reason == YAMI_ERR_MISSING_KEY);
    assert(g_asr_calls == 0 && g_llm_calls == 0 && g_tts_calls == 0);
    assert(sctx.saw_error);

    /* Case B: empty tc_secret_id */
    reset_mocks();
    cfg = make_valid_cfg();
    cfg.tc_secret_id[0] = '\0';
    yami_voice_engine_pipeline_set_config(&cfg, 0);

    memset(&sctx, 0, sizeof(sctx));
    reason = YAMI_ERR_NONE;
    err = eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason);
    assert(err == ESP_ERR_INVALID_ARG);
    assert(reason == YAMI_ERR_MISSING_KEY);
    assert(g_asr_calls == 0 && g_llm_calls == 0 && g_tts_calls == 0);

    /* Case C: empty tc_secret_key */
    reset_mocks();
    cfg = make_valid_cfg();
    cfg.tc_secret_key[0] = '\0';
    yami_voice_engine_pipeline_set_config(&cfg, 0);

    reason = YAMI_ERR_NONE;
    err = eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason);
    assert(err == ESP_ERR_INVALID_ARG);
    assert(reason == YAMI_ERR_MISSING_KEY);
    assert(g_asr_calls == 0);

    /* Case D: NULL config + vision turn */
    reset_mocks();
    yami_voice_engine_pipeline_set_config(NULL, 0);
    err = eng->run_vision_turn(jpeg, sizeof(jpeg), false, NULL, &sink);
    assert(err == ESP_ERR_INVALID_ARG);
    assert(yami_voice_engine_pipeline_last_err_reason() == YAMI_ERR_MISSING_KEY);
    assert(g_vision_calls == 0 && g_tts_calls == 0);
}

static void test_pipeline_time_unsynced_rejected(void)
{
    const yami_voice_engine_t *eng = yami_voice_engine_pipeline();
    const uint8_t pcm[320] = {0};
    const uint8_t jpeg[64] = {0xFF, 0xD8};

    reset_mocks();
    g_time_synced = false;
    yami_config_t cfg = make_valid_cfg();
    yami_voice_engine_pipeline_set_config(&cfg, 0);

    test_sink_ctx_t sctx = {0};
    yami_voice_sink_t sink = make_sink(&sctx);
    int reason = YAMI_ERR_NONE;
    esp_err_t err = eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason);
    assert(err == ESP_ERR_INVALID_STATE);
    assert(reason == YAMI_ERR_TIME_UNSYNCED);
    assert(g_asr_calls == 0 && g_llm_calls == 0 && g_tts_calls == 0);
    assert(sctx.saw_error);

    err = eng->run_vision_turn(jpeg, sizeof(jpeg), false, NULL, &sink);
    assert(err == ESP_ERR_INVALID_STATE);
    assert(yami_voice_engine_pipeline_last_err_reason() == YAMI_ERR_TIME_UNSYNCED);
    assert(g_vision_calls == 0 && g_tts_calls == 0);
}

static void test_pipeline_forwards_allow_writes_and_slot(void)
{
    const yami_voice_engine_t *eng = yami_voice_engine_pipeline();
    const uint8_t pcm[640] = {1, 2, 3, 4};

    /* Read-only Server fallback mode: allow_writes = false */
    reset_mocks();
    yami_config_t cfg = make_valid_cfg();
    yami_voice_engine_pipeline_set_config(&cfg, 1);

    test_sink_ctx_t sctx = {0};
    yami_voice_sink_t sink = make_sink(&sctx);
    int reason = -1;
    esp_err_t err = eng->run_audio_turn(pcm, sizeof(pcm), false, &sink, &reason);
    assert(err == ESP_OK);
    assert(reason == YAMI_ERR_NONE);
    assert(g_asr_calls == 1);
    assert(g_llm_calls == 1);
    assert(g_tts_calls == 1);
    assert(g_last_allow_writes == false);
    assert(g_last_slot == 1);
    assert(strcmp(g_last_utterance, g_asr_text) == 0);
    assert(strcmp(g_last_tts_text, g_llm_spoken) == 0);
    assert(sctx.saw_thinking && sctx.saw_speaking);
    assert(sctx.pcm_chunks == 3);
    assert(sctx.pcm_bytes == 3U * 64U);
    assert(g_lock_depth == 0);

    /* Standalone write mode: allow_writes = true */
    reset_mocks();
    yami_voice_engine_pipeline_set_student_slot(0);
    memset(&sctx, 0, sizeof(sctx));
    err = eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason);
    assert(err == ESP_OK);
    assert(g_last_allow_writes == true);
    assert(g_last_slot == 0);
}

static void test_realtime_stub_returns_not_supported(void)
{
    const yami_voice_engine_t *rt = yami_voice_engine_realtime();
    assert(rt != NULL);
    assert(strcmp(rt->name, "realtime") == 0);

    const uint8_t pcm[320] = {0};
    const uint8_t jpeg[64] = {0xFF, 0xD8};
    test_sink_ctx_t sctx = {0};
    yami_voice_sink_t sink = make_sink(&sctx);
    int reason = YAMI_ERR_NONE;

    assert(rt->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason) == ESP_ERR_NOT_SUPPORTED);
    assert(rt->run_vision_turn(jpeg, sizeof(jpeg), false, NULL, &sink) == ESP_ERR_NOT_SUPPORTED);
}

static void test_pipeline_auth_quota_and_barge_in(void)
{
    const yami_voice_engine_t *eng = yami_voice_engine_pipeline();
    const uint8_t pcm[320] = {1};
    const uint8_t jpeg[64] = {0xFF, 0xD8};
    yami_config_t cfg = make_valid_cfg();
    yami_voice_engine_pipeline_set_config(&cfg, 0);

    /* ASR HTTP 401 -> YAMI_ERR_AUTH_QUOTA */
    reset_mocks();
    g_asr_err = ESP_FAIL;
    g_asr_http = 401;
    test_sink_ctx_t sctx = {0};
    yami_voice_sink_t sink = make_sink(&sctx);
    int reason = YAMI_ERR_NONE;
    assert(eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason) == ESP_FAIL);
    assert(reason == YAMI_ERR_AUTH_QUOTA);
    assert(g_llm_calls == 0);
    assert(sctx.saw_error);

    /* LLM HTTP 429 -> YAMI_ERR_AUTH_QUOTA */
    reset_mocks();
    g_llm_err = ESP_FAIL;
    g_llm_http = 429;
    memset(&sctx, 0, sizeof(sctx));
    assert(eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason) == ESP_FAIL);
    assert(reason == YAMI_ERR_AUTH_QUOTA);
    assert(g_tts_calls == 0);
    assert(sctx.saw_error);

    /* TTS HTTP 403 -> YAMI_ERR_AUTH_QUOTA */
    reset_mocks();
    g_tts_err = ESP_FAIL;
    g_tts_http = 403;
    memset(&sctx, 0, sizeof(sctx));
    assert(eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason) == ESP_FAIL);
    assert(reason == YAMI_ERR_AUTH_QUOTA);
    assert(sctx.saw_error);

    /* Network 502 -> YAMI_ERR_NETWORK */
    reset_mocks();
    g_asr_err = ESP_FAIL;
    g_asr_http = 502;
    memset(&sctx, 0, sizeof(sctx));
    assert(eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason) == ESP_FAIL);
    assert(reason == YAMI_ERR_NETWORK);

    /* Barge-in mid-TTS stops after 1 chunk */
    reset_mocks();
    g_tts_total_chunks = 5;
    memset(&sctx, 0, sizeof(sctx));
    sctx.cancel_after_chunks = 1;
    assert(eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason) == ESP_OK);
    assert(sctx.pcm_chunks == 1);
    assert(sctx.cancelled);

    /* Empty ASR text speaks gentle retry without calling LLM */
    reset_mocks();
    g_asr_text[0] = '\0';
    memset(&sctx, 0, sizeof(sctx));
    assert(eng->run_audio_turn(pcm, sizeof(pcm), true, &sink, &reason) == ESP_OK);
    assert(g_llm_calls == 0);
    assert(g_tts_calls == 1);
    assert(g_last_tts_text[0] != '\0');

    /* Vision turn delegates & plays TTS */
    reset_mocks();
    memset(&sctx, 0, sizeof(sctx));
    assert(eng->run_vision_turn(jpeg, sizeof(jpeg), true, "asg_99", &sink) == ESP_OK);
    assert(g_vision_calls == 1);
    assert(g_last_vis_sub == true);
    assert(strcmp(g_last_vis_asg, "asg_99") == 0);
    assert(g_tts_calls == 1);
    assert(strcmp(g_last_tts_text, g_vision_spoken) == 0);
    assert(sctx.pcm_chunks == 3);
}

#else /* TEST_AUDIO_AND_SERVER */

typedef struct {
    size_t spk_bytes;
    int tone_count;
    float tone_freqs[8];
    int last_ui_state;
    int error_ui_calls;
} audio_host_spy_t;

static audio_host_spy_t g_audio_spy;

static bool host_spk_write(const void *pcm, size_t len, void *ctx)
{
    (void)pcm;
    audio_host_spy_t *spy = (audio_host_spy_t *)ctx;
    spy->spk_bytes += len;
    return true;
}

static void host_tone_cb(float freq_hz, int duration_ms, int16_t amplitude, void *ctx)
{
    (void)duration_ms;
    (void)amplitude;
    audio_host_spy_t *spy = (audio_host_spy_t *)ctx;
    if (spy->tone_count < 8) {
        spy->tone_freqs[spy->tone_count] = freq_hz;
    }
    spy->tone_count++;
}

static void host_voice_state_cb(int state, void *ctx)
{
    audio_host_spy_t *spy = (audio_host_spy_t *)ctx;
    spy->last_ui_state = state;
    if (state == YAMI_VE_STATE_ERROR) {
        spy->error_ui_calls++;
    }
}

static int g_tc_http_status = 200;

static int mock_tc_http(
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
)
{
    (void)url;
    (void)auth;
    (void)action;
    (void)version;
    (void)region;
    (void)ts_str;
    (void)body;
    (void)user_ctx;
    *out_status = g_tc_http_status;
    if (g_tc_http_status == 200) {
        *out_resp = strdup("{\"Response\":{\"Audio\":\"AAECAwQFBgc=\"}}");
    } else {
        *out_resp = strdup("{\"Response\":{\"Error\":{\"Code\":\"AuthFailure\"}}}");
    }
    return 0;
}

static void test_audio_speak_wait_idle_and_chimes(void)
{
    const yami_voice_engine_t *srv = yami_voice_engine_server();
    assert(srv != NULL && strcmp(srv->name, "server") == 0);
    assert(srv->run_audio_turn != NULL && srv->run_vision_turn != NULL);

    /* Default active engine in yami_audio is server with allow_writes=true */
    const yami_voice_engine_t *active_eng = NULL;
    bool active_writes = false;
    yami_audio_host_get_engine(&active_eng, &active_writes);
    assert(active_eng == srv);
    assert(active_writes == true);

    /* Server engine without backend URL cleanly rejects invalid args */
    test_sink_ctx_t sctx = {0};
    yami_voice_sink_t sink = make_sink(&sctx);
    const uint8_t pcm[32] = {0};
    const uint8_t jpeg[32] = {0xFF, 0xD8};
    int srv_err = YAMI_ERR_NONE;
    yami_voice_engine_server_set_backend_url(NULL);
    assert(srv->run_audio_turn(pcm, sizeof(pcm), false, &sink, &srv_err) == ESP_ERR_INVALID_ARG);
    assert(srv_err == YAMI_ERR_NETWORK);
    assert(srv->run_vision_turn(jpeg, sizeof(jpeg), false, NULL, &sink) == ESP_ERR_INVALID_ARG);

    yami_voice_engine_server_set_backend_url("http://127.0.0.1:8000");
    assert(srv->run_audio_turn(pcm, sizeof(pcm), false, &sink, &srv_err) == ESP_ERR_NOT_FOUND);
    assert(srv->run_vision_turn(jpeg, sizeof(jpeg), false, NULL, &sink) == ESP_ERR_NOT_FOUND);

    memset(&g_audio_spy, 0, sizeof(g_audio_spy));
    yami_audio_host_set_spk_mock(host_spk_write, &g_audio_spy);
    yami_audio_host_set_tone_mock(host_tone_cb, &g_audio_spy);
    yami_audio_host_set_state_mock(host_voice_state_cb, &g_audio_spy);
    yami_tc_host_set_http_mock(mock_tc_http, NULL);

    /* Wait idle returns immediately when idle */
    assert(yami_audio_wait_idle(50) == true);

    /* Set pipeline engine with allow_writes=false */
    yami_audio_set_engine(yami_voice_engine_pipeline(), false);
    yami_audio_host_get_engine(&active_eng, &active_writes);
    assert(active_eng == yami_voice_engine_pipeline());
    assert(active_writes == false);

    /* Missing key triggers missing-key chime (2 notes: C5 -> F4) */
    yami_config_t cfg = make_valid_cfg();
    cfg.tc_secret_id[0] = '\0';
    yami_voice_engine_pipeline_set_config(&cfg, 0);
    yami_tc_host_set_time(1760000000LL);
    memset(&g_audio_spy, 0, sizeof(g_audio_spy));
    assert(yami_audio_speak_text("记得写作业") == ESP_ERR_INVALID_ARG);
    assert(g_audio_spy.tone_count == 2);
    assert(g_audio_spy.tone_freqs[0] > 500.0f && g_audio_spy.tone_freqs[1] < 400.0f);
    assert(g_audio_spy.error_ui_calls == 1);
    assert(yami_audio_wait_idle(0) == true);

    /* Unsynced time triggers unsynced-SNTP chime (2 notes: A4 -> A4) */
    cfg = make_valid_cfg();
    yami_voice_engine_pipeline_set_config(&cfg, 0);
    yami_tc_host_set_time(1000LL);
    memset(&g_audio_spy, 0, sizeof(g_audio_spy));
    assert(yami_audio_speak_text("记得写作业") == ESP_ERR_INVALID_STATE);
    assert(g_audio_spy.tone_count == 2);
    assert(g_audio_spy.tone_freqs[0] > 430.0f && g_audio_spy.tone_freqs[0] < 450.0f);
    assert(g_audio_spy.tone_freqs[1] > 430.0f && g_audio_spy.tone_freqs[1] < 450.0f);
    assert(g_audio_spy.error_ui_calls == 1);

    /* HTTP 429 triggers auth/quota chime (3 notes descending) */
    yami_tc_host_set_time(1760000000LL);
    g_tc_http_status = 429;
    memset(&g_audio_spy, 0, sizeof(g_audio_spy));
    assert(yami_audio_speak_text("记得写作业") == ESP_FAIL);
    assert(g_audio_spy.tone_count == 3);
    assert(g_audio_spy.tone_freqs[0] > g_audio_spy.tone_freqs[1]);
    assert(g_audio_spy.tone_freqs[1] > g_audio_spy.tone_freqs[2]);
    assert(g_audio_spy.error_ui_calls == 1);

    /* Valid speak_text plays PCM to speaker */
    g_tc_http_status = 200;
    memset(&g_audio_spy, 0, sizeof(g_audio_spy));
    assert(yami_audio_speak_text("记得写作业") == ESP_OK);
    assert(g_audio_spy.spk_bytes > 0U);
    assert(g_audio_spy.last_ui_state == YAMI_VE_STATE_IDLE);
    assert(yami_audio_wait_idle(0) == true);
}

#endif /* TEST_AUDIO_AND_SERVER */

int main(void)
{
#ifndef TEST_AUDIO_AND_SERVER
    RUN_TEST(test_pipeline_missing_key_rejected);
    RUN_TEST(test_pipeline_time_unsynced_rejected);
    RUN_TEST(test_pipeline_forwards_allow_writes_and_slot);
    RUN_TEST(test_realtime_stub_returns_not_supported);
    RUN_TEST(test_pipeline_auth_quota_and_barge_in);
#else
    RUN_TEST(test_audio_speak_wait_idle_and_chimes);
#endif
    printf("ALL_VOICE_ENGINE_TESTS_PASSED (%d tests)\n", s_tests_run);
    return 0;
}
