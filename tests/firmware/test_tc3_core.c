// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "yami_cloud_tc3.h"
#include "yami_cloud_tc3_core.h"

/* ---------------- Helpers ---------------- */

static size_t read_all_stdin(char **out_buf)
{
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    assert(buf != NULL);
    for (;;) {
        if (len + 1024 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            assert(nb != NULL);
            buf = nb;
        }
        size_t n = fread(buf + len, 1, 1024, stdin);
        len += n;
        if (n < 1024) {
            break;
        }
    }
    buf[len] = '\0';
    *out_buf = buf;
    return len;
}

/* ---------------- Host Transport Mocks ---------------- */

typedef struct {
    int calls;
    char last_url[256];
    char last_auth[512];
    char last_action[64];
    char last_version[32];
    char last_region[32];
    char last_ts[32];
    char *last_body;

    int next_status;
    const char *next_resp;
} mock_http_t;

static int mock_http_handler(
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
    mock_http_t *m = (mock_http_t *)user_ctx;
    m->calls++;
    snprintf(m->last_url, sizeof(m->last_url), "%s", url ? url : "");
    snprintf(m->last_auth, sizeof(m->last_auth), "%s", auth ? auth : "");
    snprintf(m->last_action, sizeof(m->last_action), "%s", action ? action : "");
    snprintf(m->last_version, sizeof(m->last_version), "%s", version ? version : "");
    snprintf(m->last_region, sizeof(m->last_region), "%s", region ? region : "");
    snprintf(m->last_ts, sizeof(m->last_ts), "%s", ts_str ? ts_str : "");
    free(m->last_body);
    m->last_body = body ? strdup(body) : NULL;

    *out_status = m->next_status;
    if (m->next_resp) {
        *out_resp = strdup(m->next_resp);
        return 0;
    }
    *out_resp = NULL;
    return -1;
}

typedef struct {
    uint8_t opcode;
    uint8_t data[4096];
    size_t len;
} mock_ws_frame_t;

typedef struct {
    int connect_calls;
    char last_url[2048];
    int connect_rc;
    mock_ws_frame_t frames[16];
    size_t frame_count;
    size_t frame_idx;
    bool closed;
} mock_ws_t;

static int mock_ws_connect(const char *full_url, void *ctx)
{
    mock_ws_t *m = (mock_ws_t *)ctx;
    m->connect_calls++;
    snprintf(m->last_url, sizeof(m->last_url), "%s", full_url ? full_url : "");
    m->frame_idx = 0;
    m->closed = false;
    return m->connect_rc;
}

static int mock_ws_recv(uint8_t *out_opcode, uint8_t *buf, size_t cap, size_t *out_len, void *ctx)
{
    mock_ws_t *m = (mock_ws_t *)ctx;
    if (m->frame_idx >= m->frame_count) {
        return -1;
    }
    const mock_ws_frame_t *f = &m->frames[m->frame_idx++];
    if (f->len > cap) {
        return -1;
    }
    *out_opcode = f->opcode;
    if (f->len > 0) {
        memcpy(buf, f->data, f->len);
    }
    *out_len = f->len;
    return 1;
}

static void mock_ws_close(void *ctx)
{
    mock_ws_t *m = (mock_ws_t *)ctx;
    m->closed = true;
}

typedef struct {
    uint8_t pcm[65536];
    size_t total_len;
    size_t chunk_lens[128];
    size_t chunk_count;
    int cancel_after_chunks;
    bool cancelled;
} pcm_sink_t;

static bool sink_write_pcm(const void *pcm, size_t len, void *ctx)
{
    pcm_sink_t *s = (pcm_sink_t *)ctx;
    assert(s->chunk_count < 128);
    assert(s->total_len + len <= sizeof(s->pcm));
    s->chunk_lens[s->chunk_count++] = len;
    memcpy(s->pcm + s->total_len, pcm, len);
    s->total_len += len;
    if (s->cancel_after_chunks > 0 && (int)s->chunk_count >= s->cancel_after_chunks) {
        s->cancelled = true;
    }
    return true;
}

static bool sink_is_cancelled(void *ctx)
{
    const pcm_sink_t *s = (const pcm_sink_t *)ctx;
    return s->cancelled;
}

/* ---------------- Unit Tests ---------------- */

static void test_time_sync_and_unsynced_guard(void)
{
    yami_time_sntp_start();

    yami_tc_host_set_time(0);
    assert(yami_time_is_synced() == false);

    yami_tc_host_set_time(120);
    assert(yami_time_is_synced() == false);

    yami_tc_host_set_time(1699999999LL);
    assert(yami_time_is_synced() == false);

    yami_tc_host_set_time(1700000000LL);
    assert(yami_time_is_synced() == true);

    /* Unsynced clock MUST return ESP_ERR_INVALID_STATE before touching network */
    mock_http_t http = {.next_status = 200, .next_resp = "{\"Response\":{\"Result\":\"bad\"}}"};
    mock_ws_t ws = {.connect_rc = 0};
    yami_tc_host_set_http_mock(mock_http_handler, &http);
    yami_tc_host_set_ws_mock(mock_ws_connect, mock_ws_recv, mock_ws_close, &ws);

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "%s", "AKID_TEST");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "%s", "KEY_TEST");

    yami_tc_host_set_time(120);
    uint8_t dummy_pcm[64] = {1, 2, 3, 4};
    char text_out[128] = "dirty";
    int http_status = 999;
    assert(yami_tc_asr_pcm(&cfg, dummy_pcm, sizeof(dummy_pcm), text_out, sizeof(text_out), &http_status) ==
           ESP_ERR_INVALID_STATE);
    assert(http.calls == 0);
    assert(http_status == 0);

    pcm_sink_t sink = {0};
    http_status = 999;
    assert(yami_tc_tts_play(&cfg, "你好", sink_write_pcm, sink_is_cancelled, &sink, &http_status) ==
           ESP_ERR_INVALID_STATE);
    assert(http.calls == 0);
    assert(ws.connect_calls == 0);
    assert(http_status == 0);

    snprintf(cfg.tc_app_id, sizeof(cfg.tc_app_id), "%s", "1300000001");
    assert(yami_tc_tts_play(&cfg, "你好", sink_write_pcm, sink_is_cancelled, &sink, &http_status) ==
           ESP_ERR_INVALID_STATE);
    assert(ws.connect_calls == 0);

    yami_tc_host_set_http_mock(NULL, NULL);
    yami_tc_host_set_ws_mock(NULL, NULL, NULL, NULL);
    yami_tc_host_clear_time();
}

static void test_normalizer(void)
{
    char out[256];
    size_t n = yami_tc_normalize_cn_tts("练习册第 24 页 1–5 题，比较 1/6 和 1/8", out, sizeof(out));
    const char *exp = "练习册第二十四页 第一题到第五题，比较 六分之一 和 八分之一";
    assert(n == strlen(exp));
    assert(strcmp(out, exp) == 0);

    yami_tc_normalize_cn_tts("1-5题", out, sizeof(out));
    assert(strcmp(out, "第一题到第五题") == 0);

    yami_tc_normalize_cn_tts("10~19题", out, sizeof(out));
    assert(strcmp(out, "第十题到第十九题") == 0);

    yami_tc_normalize_cn_tts("第100页", out, sizeof(out));
    assert(strcmp(out, "第100页") == 0);

    yami_tc_normalize_cn_tts("123/4 和 1/234", out, sizeof(out));
    assert(strcmp(out, "123/4 和 1/234") == 0);

    yami_tc_normalize_cn_tts("第0页 0/10", out, sizeof(out));
    assert(strcmp(out, "第零页 十分之零") == 0);

    /* Truncation safety */
    char tiny[8];
    size_t tn = yami_tc_normalize_cn_tts("1/6", tiny, sizeof(tiny));
    assert(tn < sizeof(tiny));
    assert(tiny[tn] == '\0');
}

static void test_tc3_signer_and_ws_url(void)
{
    char auth[512];
    const char *body = "{\"Text\":\"你好\"}";
    esp_err_t err = yami_tc3_sign_request(
        "tts",
        "tts.tencentcloudapi.com",
        "TextToVoice",
        body,
        1700000000LL,
        "AKID_DEMO",
        "SECRET_DEMO",
        auth,
        sizeof(auth)
    );
    const char *auth_prefix =
        "TC3-HMAC-SHA256 Credential=AKID_DEMO/2023-11-14/tts/tc3_request, "
        "SignedHeaders=content-type;host;x-tc-action, Signature=";
    assert(err == ESP_OK);
    assert(strncmp(auth, auth_prefix, strlen(auth_prefix)) == 0);
    assert(strlen(auth) == strlen(auth_prefix) + 64U);

    /* Truncation & invalid args */
    assert(yami_tc3_sign_request("tts", "tts.tencentcloudapi.com", "TextToVoice", body, 1700000000LL,
                                 "AKID_DEMO", "SECRET_DEMO", auth, 32) == ESP_ERR_INVALID_SIZE);
    assert(yami_tc3_sign_request(NULL, "tts.tencentcloudapi.com", "TextToVoice", body, 1700000000LL,
                                 "AKID_DEMO", "SECRET_DEMO", auth, sizeof(auth)) == ESP_ERR_INVALID_ARG);

    char url[1024];
    err = yami_tc_build_tts_ws_url(
        "1300000001",
        "AKID_DEMO",
        "SECRET_DEMO",
        101001,
        "比较 1/6 和 1/8",
        "sess-test-1",
        1700000000LL,
        url,
        sizeof(url)
    );
    const char *ws_prefix = "wss://tts.cloud.tencent.com/stream_ws?";
    assert(err == ESP_OK);
    assert(strncmp(url, ws_prefix, strlen(ws_prefix)) == 0);
    assert(strstr(url, "Action=TextToStreamAudioWS") != NULL);
    assert(strstr(url, "AppId=1300000001") != NULL);
    assert(strstr(url, "Expired=1700000300") != NULL);
    assert(strstr(url, "Speed=0.0") != NULL);
    assert(strstr(url, "Volume=0.0") != NULL);
    assert(strstr(url, "&Signature=") != NULL);
}

static void test_wav_header_and_base64_and_loudness(void)
{
    uint8_t hdr[44];
    yami_tc_write_wav_header(hdr, 32000, 16000);
    assert(memcmp(hdr, "RIFF", 4) == 0);
    uint32_t riff_sz = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
    assert(riff_sz == 32036U);
    assert(memcmp(hdr + 8, "WAVEfmt ", 8) == 0);
    assert(memcmp(hdr + 36, "data", 4) == 0);
    uint32_t data_sz = (uint32_t)hdr[40] | ((uint32_t)hdr[41] << 8) | ((uint32_t)hdr[42] << 16) | ((uint32_t)hdr[43] << 24);
    assert(data_sz == 32000U);

    /* Base64 roundtrip & streaming */
    const uint8_t sample_raw[7] = {'M', 'a', 'n', '!', 0x00, 0xFF, 0x7A};
    char b64[32];
    size_t b64_len = 0;
    assert(yami_tc_base64_encode(sample_raw, sizeof(sample_raw), b64, sizeof(b64), &b64_len) == ESP_OK);

    yami_tc_b64_stream_t st;
    char sb64[32];
    yami_tc_b64_stream_init(&st, sb64, sizeof(sb64));
    assert(yami_tc_b64_stream_update(&st, sample_raw, 2) == ESP_OK);
    assert(yami_tc_b64_stream_update(&st, sample_raw + 2, 3) == ESP_OK);
    assert(yami_tc_b64_stream_update(&st, sample_raw + 5, 2) == ESP_OK);
    size_t sb64_len = 0;
    assert(yami_tc_b64_stream_finish(&st, &sb64_len) == ESP_OK);
    assert(sb64_len == b64_len);
    assert(strcmp(sb64, b64) == 0);

    uint8_t dec[16];
    size_t dec_len = 0;
    assert(yami_tc_base64_decode(b64, b64_len, dec, sizeof(dec), &dec_len) == ESP_OK);
    assert(dec_len == sizeof(sample_raw));
    assert(memcmp(dec, sample_raw, sizeof(sample_raw)) == 0);

    /* Loudness: near-silent untouched */
    int16_t quiet_zero[8] = {0, 3, -3, 2, -2, 0, 1, -1};
    yami_tc_boost_pcm_loudness(quiet_zero, 8);
    assert(quiet_zero[1] == 3);

    /* Loudness: audible low amplitude gets boosted smoothly */
    int16_t low[100];
    for (size_t i = 0; i < 100; i++) {
        low[i] = (i & 1) ? 400 : -400;
    }
    yami_tc_boost_pcm_loudness(low, 100);
    assert(low[0] < -1500 && low[1] > 1500);
}

static void test_asr_and_tts_clients(void)
{
    yami_tc_host_set_time(1765161600LL);

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "%s", "AKID_DEMO");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "%s", "SECRET_DEMO");

    /* 1. ASR SentenceRecognition */
    mock_http_t http = {
        .next_status = 200,
        .next_resp = "{\"Response\":{\"Result\":\"  今天有数学作业  \",\"RequestId\":\"req-1\"}}",
    };
    yami_tc_host_set_http_mock(mock_http_handler, &http);

    uint8_t pcm_in[320];
    for (size_t i = 0; i < sizeof(pcm_in); i++) {
        pcm_in[i] = (uint8_t)((i * 37U) & 0xFFU);
    }
    char asr_out[128] = {0};
    int status = 0;
    assert(yami_tc_asr_pcm(&cfg, pcm_in, sizeof(pcm_in), asr_out, sizeof(asr_out), &status) == ESP_OK);
    assert(status == 200);
    assert(http.calls == 1);
    assert(strcmp(http.last_url, "https://asr.tencentcloudapi.com/") == 0);
    assert(strcmp(http.last_action, "SentenceRecognition") == 0);
    assert(strcmp(http.last_version, "2019-06-14") == 0);
    assert(strcmp(asr_out, "今天有数学作业") == 0);
    assert(http.last_body != NULL);

    /* Verify JSON payload contains exact 44B WAV + input PCM */
    cJSON *req = cJSON_Parse(http.last_body);
    assert(req != NULL);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "EngSerViceType")), "16k_zh") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(req, "SourceType")->valueint == 1);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "VoiceFormat")), "wav") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(req, "DataLen")->valueint == (int)(44 + sizeof(pcm_in)));
    const char *b64_data = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "Data"));
    assert(b64_data != NULL);
    uint8_t wav_dec[44 + sizeof(pcm_in) + 16];
    size_t wav_dec_len = 0;
    assert(yami_tc_base64_decode(b64_data, strlen(b64_data), wav_dec, sizeof(wav_dec), &wav_dec_len) == ESP_OK);
    assert(wav_dec_len == 44 + sizeof(pcm_in));
    uint8_t exp_hdr[44];
    yami_tc_write_wav_header(exp_hdr, sizeof(pcm_in), 16000);
    assert(memcmp(wav_dec, exp_hdr, 44) == 0);
    assert(memcmp(wav_dec + 44, pcm_in, sizeof(pcm_in)) == 0);
    cJSON_Delete(req);

    /* 2. HTTP TTS TextToVoice + loudness boost + 2048B chunking + Barge-In cancel */
    int16_t raw_tts[2560]; /* 5120 bytes -> 2 chunks of 2048B + 1 chunk of 1024B */
    for (size_t i = 0; i < 2560; i++) {
        raw_tts[i] = (i & 1) ? 500 : -500;
    }
    char audio_b64[8192];
    size_t audio_b64_len = 0;
    assert(yami_tc_base64_encode((const uint8_t *)raw_tts, sizeof(raw_tts), audio_b64, sizeof(audio_b64), &audio_b64_len) == ESP_OK);

    char tts_resp[9000];
    snprintf(tts_resp, sizeof(tts_resp), "{\"Response\":{\"Audio\":\"%s\",\"RequestId\":\"tts-1\"}}", audio_b64);
    http.next_resp = tts_resp;
    http.calls = 0;

    pcm_sink_t sink = {0};
    status = 0;
    assert(yami_tc_tts_play(&cfg, "1/6 和第24页", sink_write_pcm, sink_is_cancelled, &sink, &status) == ESP_OK);
    assert(status == 200);
    assert(http.calls == 1);
    assert(strcmp(http.last_url, "https://tts.tencentcloudapi.com/") == 0);
    assert(strcmp(http.last_action, "TextToVoice") == 0);
    assert(strcmp(http.last_version, "2019-08-23") == 0);
    assert(strstr(http.last_body, "六分之一") != NULL);
    assert(strstr(http.last_body, "第二十四页") != NULL);
    assert(sink.chunk_count == 3);
    assert(sink.chunk_lens[0] == 2048);
    assert(sink.chunk_lens[1] == 2048);
    assert(sink.chunk_lens[2] == 1024);
    assert(sink.total_len == sizeof(raw_tts));
    /* Verify loudness boost was applied */
    int16_t first_out = 0;
    memcpy(&first_out, sink.pcm, sizeof(first_out));
    assert(first_out < -1500);

    /* Barge-In cancel after 1 chunk stops before chunk 2 */
    pcm_sink_t cancel_sink = {.cancel_after_chunks = 1};
    assert(yami_tc_tts_play(&cfg, "你好", sink_write_pcm, sink_is_cancelled, &cancel_sink, &status) == ESP_OK);
    assert(cancel_sink.chunk_count == 1);
    assert(cancel_sink.total_len == 2048);

    /* 3. Stream WS TTS when tc_app_id is non-empty */
    snprintf(cfg.tc_app_id, sizeof(cfg.tc_app_id), "%s", "1300000001");
    mock_ws_t ws = {.connect_rc = 0, .frame_count = 3};
    ws.frames[0].opcode = 0x2; /* BINARY */
    ws.frames[0].len = 3000;
    memset(ws.frames[0].data, 0x11, 3000);
    ws.frames[1].opcode = 0x2; /* BINARY */
    ws.frames[1].len = 1000;
    memset(ws.frames[1].data, 0x22, 1000);
    ws.frames[2].opcode = 0x1; /* TEXT final */
    const char *final_json = "{\"code\":0,\"message\":\"success\",\"final\":1}";
    ws.frames[2].len = strlen(final_json);
    memcpy(ws.frames[2].data, final_json, ws.frames[2].len);

    yami_tc_host_set_ws_mock(mock_ws_connect, mock_ws_recv, mock_ws_close, &ws);
    pcm_sink_t ws_sink = {0};
    status = 0;
    assert(yami_tc_tts_play(&cfg, "比较 1/6", sink_write_pcm, sink_is_cancelled, &ws_sink, &status) == ESP_OK);
    assert(ws.connect_calls == 1);
    assert(ws.closed == true);
    assert(status == 200);
    const char *ws_prefix = "wss://tts.cloud.tencent.com/stream_ws?";
    assert(strncmp(ws.last_url, ws_prefix, strlen(ws_prefix)) == 0);
    assert(ws_sink.total_len == 4000);
    assert(ws_sink.chunk_lens[0] == 2048);
    assert(ws_sink.chunk_lens[1] == 952);
    assert(ws_sink.chunk_lens[2] == 1000);

    /* 4. ASR Response.Error and HTTP 500 error handling */
    http.next_status = 200;
    http.next_resp = "{\"Response\":{\"Error\":{\"Code\":\"AuthFailure.SignatureFailure\",\"Message\":\"bad\"}}}";
    assert(yami_tc_asr_pcm(&cfg, pcm_in, sizeof(pcm_in), asr_out, sizeof(asr_out), &status) == ESP_FAIL);
    assert(status == 200);
    assert(asr_out[0] == '\0');

    http.next_status = 500;
    http.next_resp = "internal error";
    assert(yami_tc_asr_pcm(&cfg, pcm_in, sizeof(pcm_in), asr_out, sizeof(asr_out), &status) == ESP_FAIL);
    assert(status == 500);

    /* 5. WS TTS error JSON frame & odd-byte alignment & Barge-In cancel */
    mock_ws_t ws_err = {.connect_rc = 0, .frame_count = 1};
    const char *err_json = "{\"code\":10001,\"message\":\"bad appid\"}";
    ws_err.frames[0].opcode = 0x1;
    ws_err.frames[0].len = strlen(err_json);
    memcpy(ws_err.frames[0].data, err_json, ws_err.frames[0].len);
    yami_tc_host_set_ws_mock(mock_ws_connect, mock_ws_recv, mock_ws_close, &ws_err);
    pcm_sink_t err_sink = {0};
    assert(yami_tc_tts_play(&cfg, "你好", sink_write_pcm, sink_is_cancelled, &err_sink, &status) == ESP_FAIL);
    assert(ws_err.closed == true);
    assert(status == 400);

    mock_ws_t ws_odd = {.connect_rc = 0, .frame_count = 3};
    ws_odd.frames[0].opcode = 0x2;
    ws_odd.frames[0].len = 2049;
    memset(ws_odd.frames[0].data, 0x33, 2049);
    ws_odd.frames[1].opcode = 0x2;
    ws_odd.frames[1].len = 1;
    ws_odd.frames[1].data[0] = 0x44;
    ws_odd.frames[2].opcode = 0x1;
    ws_odd.frames[2].len = strlen(final_json);
    memcpy(ws_odd.frames[2].data, final_json, ws_odd.frames[2].len);
    yami_tc_host_set_ws_mock(mock_ws_connect, mock_ws_recv, mock_ws_close, &ws_odd);
    pcm_sink_t odd_sink = {0};
    assert(yami_tc_tts_play(&cfg, "你好", sink_write_pcm, sink_is_cancelled, &odd_sink, &status) == ESP_OK);
    assert(odd_sink.total_len == 2050);
    assert(odd_sink.chunk_lens[0] == 2048);
    assert(odd_sink.chunk_lens[1] == 2);
    assert(odd_sink.pcm[2048] == 0x33 && odd_sink.pcm[2049] == 0x44);

    mock_ws_t ws_cancel = {.connect_rc = 0, .frame_count = 3};
    ws_cancel.frames[0].opcode = 0x2;
    ws_cancel.frames[0].len = 3000;
    ws_cancel.frames[1].opcode = 0x2;
    ws_cancel.frames[1].len = 1000;
    ws_cancel.frames[2].opcode = 0x1;
    ws_cancel.frames[2].len = strlen(final_json);
    memcpy(ws_cancel.frames[2].data, final_json, ws_cancel.frames[2].len);
    yami_tc_host_set_ws_mock(mock_ws_connect, mock_ws_recv, mock_ws_close, &ws_cancel);
    pcm_sink_t ws_cancel_sink = {.cancel_after_chunks = 1};
    assert(yami_tc_tts_play(&cfg, "你好", sink_write_pcm, sink_is_cancelled, &ws_cancel_sink, &status) == ESP_OK);
    assert(ws_cancel.closed == true);
    assert(ws_cancel_sink.chunk_count == 1);
    assert(ws_cancel_sink.total_len == 2048);

    /* 6. WS URL cap (>~175 CJK chars) seamlessly falls back to HTTP TextToVoice */
    char long_cjk[1024];
    size_t long_off = 0U;
    for (int i = 0; i < 125; i++) {
        memcpy(long_cjk + long_off, "你好", 6U);
        long_off += 6U;
    }
    long_cjk[long_off] = '\0';

    mock_ws_t ws_long = {.connect_rc = 0, .frame_count = 0};
    yami_tc_host_set_ws_mock(mock_ws_connect, mock_ws_recv, mock_ws_close, &ws_long);
    http.next_status = 200;
    http.next_resp = tts_resp;
    http.calls = 0;
    pcm_sink_t long_sink = {0};
    status = 0;
    assert(yami_tc_tts_play(&cfg, long_cjk, sink_write_pcm, sink_is_cancelled, &long_sink, &status) == ESP_OK);
    assert(ws_long.connect_calls == 0);
    assert(http.calls == 1);
    assert(strcmp(http.last_action, "TextToVoice") == 0);
    assert(status == 200);
    assert(long_sink.chunk_count == 3);
    assert(long_sink.chunk_lens[0] == 2048);
    assert(long_sink.chunk_lens[1] == 2048);
    assert(long_sink.chunk_lens[2] == 1024);
    assert(long_sink.total_len == sizeof(raw_tts));
    int16_t long_first = 0;
    memcpy(&long_first, long_sink.pcm, sizeof(long_first));
    assert(long_first < -1500);

    free(http.last_body);
    yami_tc_host_set_http_mock(NULL, NULL);
    yami_tc_host_set_ws_mock(NULL, NULL, NULL, NULL);
    yami_tc_host_clear_time();
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--cli") == 0) {
        if (strcmp(argv[2], "tc3-auth") == 0 && argc >= 9) {
            char *body = NULL;
            (void)read_all_stdin(&body);
            char auth[512];
            int64_t ts = strtoll(argv[6], NULL, 10);
            esp_err_t rc = yami_tc3_sign_request(
                argv[3], argv[4], argv[5], body, ts, argv[7], argv[8], auth, sizeof(auth)
            );
            free(body);
            assert(rc == ESP_OK);
            printf("%s", auth);
            return 0;
        }
        if (strcmp(argv[2], "ws-url") == 0 && argc >= 9) {
            char *text = NULL;
            (void)read_all_stdin(&text);
            char url[2048];
            int vt = atoi(argv[6]);
            int64_t ts = strtoll(argv[8], NULL, 10);
            esp_err_t rc = yami_tc_build_tts_ws_url(
                argv[3], argv[4], argv[5], vt, text, argv[7], ts, url, sizeof(url)
            );
            free(text);
            assert(rc == ESP_OK);
            printf("%s", url);
            return 0;
        }
        if (strcmp(argv[2], "normalize") == 0) {
            char *text = NULL;
            (void)read_all_stdin(&text);
            size_t cap = strlen(text) * 4 + 64;
            char *out = (char *)malloc(cap);
            assert(out != NULL);
            yami_tc_normalize_cn_tts(text, out, cap);
            printf("%s", out);
            free(out);
            free(text);
            return 0;
        }
        if (strcmp(argv[2], "wav-hdr") == 0 && argc >= 4) {
            uint32_t pcm_len = (uint32_t)strtoul(argv[3], NULL, 10);
            uint8_t hdr[44];
            yami_tc_write_wav_header(hdr, pcm_len, 16000);
            fwrite(hdr, 1, 44, stdout);
            return 0;
        }
        if (strcmp(argv[2], "boost-pcm") == 0) {
            char *raw = NULL;
            size_t raw_len = read_all_stdin(&raw);
            size_t count = raw_len / 2;
            yami_tc_boost_pcm_loudness((int16_t *)raw, count);
            fwrite(raw, 1, count * 2, stdout);
            free(raw);
            return 0;
        }
        fprintf(stderr, "Unknown --cli command\n");
        return 2;
    }

    test_time_sync_and_unsynced_guard();
    test_normalizer();
    test_tc3_signer_and_ws_url();
    test_wav_header_and_base64_and_loudness();
    test_asr_and_tts_clients();
    printf("ALL_TC3_TESTS_PASSED\n");
    return 0;
}
