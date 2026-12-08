// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "yami_cloud_ai.h"
#include "yami_config.h"
#include "yami_local_engine.h"
#include "yami_storage.h"

/* ---------------- Test Utilities ---------------- */

static void make_temp_dir(char *buf, size_t cap)
{
    snprintf(buf, cap, "/tmp/yami_cloud_ai_test_XXXXXX");
    char *dir = mkdtemp(buf);
    assert(dir != NULL);
}

static void cleanup_dir(const char *dir)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/state.json", dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/state.json.tmp", dir);
    unlink(p);
    rmdir(dir);
}

static void init_test_cfg(yami_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = YAMI_MODE_STANDALONE;
    snprintf(cfg->llm_base_url, sizeof(cfg->llm_base_url), "https://api.hunyuan.cloud.tencent.com/v1");
    snprintf(cfg->llm_api_key, sizeof(cfg->llm_api_key), "sk-test-hunyuan-key");
    snprintf(cfg->llm_model, sizeof(cfg->llm_model), "hunyuan-turbos-latest");
    snprintf(cfg->llm_vision_model, sizeof(cfg->llm_vision_model), "hunyuan-turbos-vision");
    cfg->desk_chk_ok = false;
}

/* ---------------- HTTP / Download / Camera Mocks ---------------- */

#define MAX_MOCK_QUEUE 16

typedef struct {
    int status;
    int rc;
    char *resp;
} mock_http_reply_t;

typedef struct {
    int call_count;
    char last_url[256];
    char last_auth[256];
    char *bodies[MAX_MOCK_QUEUE];
    mock_http_reply_t queue[MAX_MOCK_QUEUE];
    int queue_len;
    int queue_pos;
    bool repeat_last;
} mock_http_ctx_t;

static void mock_http_reset(mock_http_ctx_t *m)
{
    for (int i = 0; i < MAX_MOCK_QUEUE; i++) {
        free(m->bodies[i]);
        free(m->queue[i].resp);
    }
    memset(m, 0, sizeof(*m));
}

static void mock_http_push(mock_http_ctx_t *m, int rc, int status, const char *resp_json)
{
    assert(m->queue_len < MAX_MOCK_QUEUE);
    m->queue[m->queue_len].rc = rc;
    m->queue[m->queue_len].status = status;
    m->queue[m->queue_len].resp = resp_json ? strdup(resp_json) : NULL;
    m->queue_len++;
}

static int mock_http_cb(
    const char *url,
    const char *auth_header,
    const char *body,
    char **out_resp,
    int *out_status,
    void *user_ctx
)
{
    mock_http_ctx_t *m = (mock_http_ctx_t *)user_ctx;
    int idx = m->call_count;
    if (idx < MAX_MOCK_QUEUE) {
        free(m->bodies[idx]);
        m->bodies[idx] = body ? strdup(body) : NULL;
    }
    m->call_count++;
    snprintf(m->last_url, sizeof(m->last_url), "%s", url ? url : "");
    snprintf(m->last_auth, sizeof(m->last_auth), "%s", auth_header ? auth_header : "");

    int qi = m->queue_pos;
    if (qi >= m->queue_len) {
        if (m->repeat_last && m->queue_len > 0) {
            qi = m->queue_len - 1;
        } else {
            *out_status = 500;
            *out_resp = NULL;
            return -1;
        }
    } else {
        m->queue_pos++;
    }

    *out_status = m->queue[qi].status;
    *out_resp = m->queue[qi].resp ? strdup(m->queue[qi].resp) : NULL;
    return m->queue[qi].rc;
}

typedef struct {
    int calls;
    size_t total_to_send;
    size_t chunk_size;
    size_t chunks_attempted;
    size_t bytes_sent;
    esp_err_t last_chunk_err;
    int http_status;
    esp_err_t return_err;
    uint8_t fill_byte;
    bool use_png_header;
} mock_dl_ctx_t;

static esp_err_t mock_download_cb(
    const char *url,
    size_t max_bytes,
    yami_cloud_ai_host_stream_chunk_cb_t on_chunk,
    void *chunk_ctx,
    int *out_status,
    void *user_ctx
)
{
    (void)url;
    (void)max_bytes;
    mock_dl_ctx_t *d = (mock_dl_ctx_t *)user_ctx;
    d->calls++;
    d->chunks_attempted = 0;
    d->bytes_sent = 0;
    d->last_chunk_err = ESP_OK;
    if (out_status) {
        *out_status = d->http_status;
    }
    if (d->return_err != ESP_OK) {
        return d->return_err;
    }

    size_t csz = d->chunk_size > 0 ? d->chunk_size : 4096U;
    uint8_t *tmp = (uint8_t *)malloc(csz);
    assert(tmp != NULL);
    memset(tmp, d->fill_byte, csz);
    if (d->use_png_header && d->total_to_send >= 8) {
        memcpy(tmp, "\x89PNG\r\n\x1a\n", 8);
    } else if (d->total_to_send >= 4) {
        tmp[0] = 0xFF;
        tmp[1] = 0xD8;
        tmp[2] = 0xFF;
        tmp[3] = 0xE0;
    }

    size_t rem = d->total_to_send;
    while (rem > 0) {
        size_t step = rem > csz ? csz : rem;
        d->chunks_attempted++;
        esp_err_t cerr = on_chunk(tmp, step, chunk_ctx);
        d->last_chunk_err = cerr;
        if (cerr != ESP_OK) {
            free(tmp);
            return cerr;
        }
        d->bytes_sent += step;
        rem -= step;
        memset(tmp, d->fill_byte, csz);
    }

    free(tmp);
    return ESP_OK;
}

typedef struct {
    int calls;
    esp_err_t next_err;
    uint8_t fake_jpeg[128];
} mock_cam_ctx_t;

static esp_err_t mock_camera_cb(uint8_t **out_jpeg, size_t *out_size, void *user_ctx)
{
    mock_cam_ctx_t *c = (mock_cam_ctx_t *)user_ctx;
    c->calls++;
    if (c->next_err != ESP_OK) {
        *out_jpeg = NULL;
        *out_size = 0;
        return c->next_err;
    }
    uint8_t *buf = (uint8_t *)malloc(sizeof(c->fake_jpeg));
    assert(buf != NULL);
    memcpy(buf, c->fake_jpeg, sizeof(c->fake_jpeg));
    *out_jpeg = buf;
    *out_size = sizeof(c->fake_jpeg);
    return ESP_OK;
}

/* ---------------- Tests ---------------- */

typedef struct {
    int phase;
} lock_thread_arg_t;

static void *lock_worker_thread(void *arg)
{
    lock_thread_arg_t *st = (lock_thread_arg_t *)arg;
    assert(yami_cloud_ai_lock(2000) == true);
    assert(st->phase == 1);
    st->phase = 2;
    yami_cloud_ai_unlock();
    return NULL;
}

static void test_lock_and_connection(void)
{
    yami_cloud_ai_init();

    assert(yami_cloud_ai_lock(0) == true);
    assert(yami_cloud_ai_lock(15) == false);

    lock_thread_arg_t targ = {.phase = 0};
    pthread_t th;
    assert(pthread_create(&th, NULL, lock_worker_thread, &targ) == 0);
    usleep(30000);
    assert(targ.phase == 0);
    targ.phase = 1;
    yami_cloud_ai_unlock();
    assert(pthread_join(th, NULL) == 0);
    assert(targ.phase == 2);

    assert(yami_cloud_ai_lock(0) == true);
    yami_cloud_ai_unlock();

    yami_config_t cfg;
    init_test_cfg(&cfg);
    char msg[128] = {0};

    yami_config_t no_key = cfg;
    no_key.llm_api_key[0] = '\0';
    assert(yami_cloud_ai_test_connection(&no_key, msg, sizeof(msg)) != ESP_OK);
    assert(msg[0] != '\0');

    mock_http_ctx_t http = {0};
    yami_cloud_ai_host_set_http_mock(mock_http_cb, &http);
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"pong\"}}]}");
    assert(yami_cloud_ai_test_connection(&cfg, msg, sizeof(msg)) == ESP_OK);
    assert(strstr(msg, "hunyuan-turbos-latest") != NULL);
    assert(strcmp(http.last_url, "https://api.hunyuan.cloud.tencent.com/v1/chat/completions") == 0);
    assert(strcmp(http.last_auth, "Bearer sk-test-hunyuan-key") == 0);

    mock_http_push(&http, 0, 401, "{\"error\":{\"message\":\"invalid api key\"}}");
    assert(yami_cloud_ai_test_connection(&cfg, msg, sizeof(msg)) != ESP_OK);
    assert(strstr(msg, "401") != NULL);

    mock_http_reset(&http);
    yami_cloud_ai_host_set_http_mock(NULL, NULL);
}

static void test_request_schema_and_6_turn_slot_isolation(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    yami_cloud_ai_init();
    yami_cloud_ai_clear_history(-1);

    yami_config_t cfg;
    init_test_cfg(&cfg);

    mock_http_ctx_t http = {0};
    yami_cloud_ai_host_set_http_mock(mock_http_cb, &http);

    char spoken[256] = {0};
    bool cap = false;
    int status = 0;

    /* Run 7 turns on slot 0 */
    for (int t = 1; t <= 7; t++) {
        char utt[64];
        char reply[128];
        snprintf(utt, sizeof(utt), "slot0_user_%d", t);
        snprintf(reply, sizeof(reply), "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"slot0-ai-%d\"}}]}", t);
        mock_http_push(&http, 0, 200, reply);

        esp_err_t err = yami_cloud_ai_voice_turn(&cfg, 0, utt, true, spoken, sizeof(spoken), &cap, &status);
        assert(err == ESP_OK);
        assert(status == 200);
        assert(cap == false);
    }

    /* 8th turn ensures turn 1 is evicted by 6-turn ring buffer */
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"slot0-ai-8\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "slot0_user_8", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(http.call_count == 8);

    cJSON *req8 = cJSON_Parse(http.bodies[7]);
    assert(req8 != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(req8, "model")->valuestring, "hunyuan-turbos-latest") == 0);

    cJSON *tools = cJSON_GetObjectItemCaseSensitive(req8, "tools");
    assert(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) >= 10);
    bool has_mark = false, has_photo = false;
    cJSON *tool_it = NULL;
    cJSON_ArrayForEach(tool_it, tools) {
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(tool_it, "function");
        const char *fname = cJSON_GetObjectItemCaseSensitive(fn, "name")->valuestring;
        if (strcmp(fname, "mark_assignment_completed") == 0) has_mark = true;
        if (strcmp(fname, "capture_device_photo") == 0) has_photo = true;
    }
    assert(has_mark && has_photo);

    /* Verify 6-turn ring buffer: system(1) + 6*2(12) + current_user(1) = 14 messages */
    cJSON *msgs = cJSON_GetObjectItemCaseSensitive(req8, "messages");
    assert(cJSON_IsArray(msgs));
    assert(cJSON_GetArraySize(msgs) == 14);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs, 0), "role")->valuestring, "system") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs, 1), "content")->valuestring, "slot0_user_2") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs, 2), "content")->valuestring, "slot0-ai-2") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs, 11), "content")->valuestring, "slot0_user_7") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs, 12), "content")->valuestring, "slot0-ai-7") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs, 13), "content")->valuestring, "slot0_user_8") == 0);
    cJSON_Delete(req8);

    /* Slot 1 must be completely isolated from slot 0 */
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"slot1-ai-1\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 1, "slot1_user_1", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    cJSON *req_s1 = cJSON_Parse(http.bodies[8]);
    assert(req_s1 != NULL);
    cJSON *msgs_s1 = cJSON_GetObjectItemCaseSensitive(req_s1, "messages");
    assert(cJSON_GetArraySize(msgs_s1) == 2);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs_s1, 1), "content")->valuestring, "slot1_user_1") == 0);
    cJSON_Delete(req_s1);

    /* Clear slot 0 only; slot 1 still retains slot1_user_1 */
    yami_cloud_ai_clear_history(0);
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"slot0-fresh\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "slot0_after_clear", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    cJSON *req_s0_clr = cJSON_Parse(http.bodies[9]);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(req_s0_clr, "messages")) == 2);
    cJSON_Delete(req_s0_clr);

    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"slot1-ai-2\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 1, "slot1_user_2", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    cJSON *req_s1_2 = cJSON_Parse(http.bodies[10]);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(req_s1_2, "messages")) == 4);
    cJSON_Delete(req_s1_2);

    mock_http_reset(&http);
    yami_cloud_ai_host_set_http_mock(NULL, NULL);
    cleanup_dir(dir);
}

static void test_tool_calls_allow_writes_and_max_2_rounds(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    char action_reply[256] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"练习册P44\"}",
        "test", true, action_reply, sizeof(action_reply)));

    yami_cloud_ai_init();
    yami_cloud_ai_clear_history(-1);

    yami_config_t cfg;
    init_test_cfg(&cfg);

    mock_http_ctx_t http = {0};
    yami_cloud_ai_host_set_http_mock(mock_http_cb, &http);

    const char *mark_tc_resp =
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
        "\"tool_calls\":[{\"id\":\"call_mark_1\",\"type\":\"function\","
        "\"function\":{\"name\":\"mark_assignment_completed\",\"arguments\":\"{\\\"subject\\\":\\\"数学\\\"}\"}}]}}]}";

    /* 1. allow_writes=false must block mark_assignment_completed */
    mock_http_push(&http, 0, 200, mark_tc_resp);
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"当前只读模式哦，等连好网关再记完成吧。\"}}]}");

    char spoken[256] = {0};
    bool cap = false;
    int status = 0;
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "我数学写完了", false, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(http.call_count == 2);

    cJSON *ro_req = cJSON_Parse(http.bodies[1]);
    cJSON *ro_msgs = cJSON_GetObjectItemCaseSensitive(ro_req, "messages");
    cJSON *ro_tool_msg = cJSON_GetArrayItem(ro_msgs, cJSON_GetArraySize(ro_msgs) - 1);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ro_tool_msg, "role")->valuestring, "tool") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ro_tool_msg, "tool_call_id")->valuestring, "call_mark_1") == 0);
    assert(strstr(cJSON_GetObjectItemCaseSensitive(ro_tool_msg, "content")->valuestring, "\"ok\":false") != NULL);
    cJSON_Delete(ro_req);

    int slot = -1, pending = -1;
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 1);

    /* 2. allow_writes=true must execute mark_assignment_completed and award coins */
    mock_http_reset(&http);
    mock_http_push(&http, 0, 200, mark_tc_resp);
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"**太棒了！**数学作业已完成，奖励你20枚宠粮币！\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "数学作业写完啦", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(http.call_count == 2);
    assert(strchr(spoken, '*') == NULL);
    assert(strstr(spoken, "太棒了") != NULL);

    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 0);

    /* 3. Enforce max 2 tool rounds even if LLM endlessly returns tool_calls */
    mock_http_reset(&http);
    const char *loop_tc_resp =
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"查询中\","
        "\"tool_calls\":[{\"id\":\"call_loop\",\"type\":\"function\","
        "\"function\":{\"name\":\"get_pet_status\",\"arguments\":\"{}\"}}]}}]}";
    mock_http_push(&http, 0, 200, loop_tc_resp);
    http.repeat_last = true;
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "看看宠物", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(http.call_count == 3);
    cJSON *req3 = cJSON_Parse(http.bodies[2]);
    assert(cJSON_GetObjectItemCaseSensitive(req3, "tools") == NULL);
    cJSON_Delete(req3);

    mock_http_reset(&http);
    yami_cloud_ai_host_set_http_mock(NULL, NULL);
    cleanup_dir(dir);
}

static void test_voice_camera_question_and_desk_check_gate(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    yami_cloud_ai_init();
    yami_cloud_ai_clear_history(-1);

    yami_config_t cfg;
    init_test_cfg(&cfg);
    cfg.desk_chk_ok = false;

    mock_http_ctx_t http = {0};
    mock_cam_ctx_t cam = {.next_err = ESP_OK};
    memset(cam.fake_jpeg, 0xAB, sizeof(cam.fake_jpeg));
    cam.fake_jpeg[0] = 0xFF;
    cam.fake_jpeg[1] = 0xD8;
    cam.fake_jpeg[2] = 0xFF;
    cam.fake_jpeg[3] = 0xE0;

    yami_cloud_ai_host_set_http_mock(mock_http_cb, &http);
    yami_cloud_ai_host_set_camera_mock(mock_camera_cb, &cam);

    char spoken[256] = {0};
    bool cap = false;
    int status = 0;

    /* 1. desk_check MUST reject when cfg.desk_chk_ok == false without touching camera */
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
        "\"tool_calls\":[{\"id\":\"call_dc\",\"type\":\"function\","
        "\"function\":{\"name\":\"capture_device_photo\",\"arguments\":\"{\\\"purpose\\\":\\\"desk_check\\\"}\"}}]}}]}");
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"需要先请家长开启书桌查看权限哦。\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "看看我书桌", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(cam.calls == 0);
    assert(cap == false);
    cJSON *dc_req = cJSON_Parse(http.bodies[1]);
    cJSON *dc_msgs = cJSON_GetObjectItemCaseSensitive(dc_req, "messages");
    const char *dc_tool_out = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetArrayItem(dc_msgs, cJSON_GetArraySize(dc_msgs) - 1), "content")->valuestring;
    assert(strstr(dc_tool_out, "camera_consent_required") != NULL);
    cJSON_Delete(dc_req);

    /* 1b. Non-canonical "DESK_CHECK" MUST NOT bypass desk_chk_ok == false */
    mock_http_reset(&http);
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
        "\"tool_calls\":[{\"id\":\"call_dc_upper\",\"type\":\"function\","
        "\"function\":{\"name\":\"capture_device_photo\",\"arguments\":\"{\\\"purpose\\\":\\\"DESK_CHECK\\\"}\"}}]}}]}");
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"书桌授权尚未开启。\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "检查书桌", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(cam.calls == 0);
    assert(cap == false);
    cJSON *dcu_req = cJSON_Parse(http.bodies[1]);
    cJSON *dcu_msgs = cJSON_GetObjectItemCaseSensitive(dcu_req, "messages");
    const char *dcu_tool_out = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetArrayItem(dcu_msgs, cJSON_GetArraySize(dcu_msgs) - 1), "content")->valuestring;
    assert(strstr(dcu_tool_out, "camera_consent_required") != NULL);
    cJSON_Delete(dcu_req);

    /* 1c. Unrecognized "unknown_purpose" MUST be rejected without calling camera */
    mock_http_reset(&http);
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
        "\"tool_calls\":[{\"id\":\"call_unk\",\"type\":\"function\","
        "\"function\":{\"name\":\"capture_device_photo\",\"arguments\":\"{\\\"purpose\\\":\\\"unknown_purpose\\\"}\"}}]}}]}");
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"不支持该拍照类型。\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "随便拍张照", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(cam.calls == 0);
    assert(cap == false);
    cJSON *unk_req = cJSON_Parse(http.bodies[1]);
    cJSON *unk_msgs = cJSON_GetObjectItemCaseSensitive(unk_req, "messages");
    const char *unk_tool_out = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetArrayItem(unk_msgs, cJSON_GetArraySize(unk_msgs) - 1), "content")->valuestring;
    assert(strstr(unk_tool_out, "invalid_purpose") != NULL);
    cJSON_Delete(unk_req);

    /* 2. purpose="question" MUST work even when desk_chk_ok == false */
    mock_http_reset(&http);
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
        "\"tool_calls\":[{\"id\":\"call_q\",\"type\":\"function\","
        "\"function\":{\"name\":\"capture_device_photo\",\"arguments\":\"{\\\"purpose\\\":\\\"question\\\",\\\"hint\\\":\\\"不会算面积\\\"}\"}}]}}]}");
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"先找出长方形的长和宽各是多少厘米哦。\"}}]}");
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"先找出长方形的长和宽，再想想怎么算面积？\"}}]}");

    assert(yami_cloud_ai_voice_turn(&cfg, 0, "帮我看看这道题", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(cam.calls == 1);
    assert(cap == true);
    assert(http.call_count == 3);

    cJSON *vis_req = cJSON_Parse(http.bodies[1]);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(vis_req, "model")->valuestring, "hunyuan-turbos-vision") == 0);
    assert(strstr(http.bodies[1], "data:image/jpeg;base64,") != NULL);
    cJSON_Delete(vis_req);
    assert(strstr(spoken, "长和宽") != NULL);

    /* 3. desk_check MUST capture when cfg.desk_chk_ok == true */
    mock_http_reset(&http);
    cfg.desk_chk_ok = true;
    cap = false;
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
        "\"tool_calls\":[{\"id\":\"call_dc2\",\"type\":\"function\","
        "\"function\":{\"name\":\"capture_device_photo\",\"arguments\":\"{\\\"purpose\\\":\\\"desk_check\\\"}\"}}]}}]}");
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"孩子正在书桌前认真写作业。\"}}]}");
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"你在书桌前很专心哦，加油！\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "看看我坐得好不好", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(cam.calls == 2);
    assert(cap == true);
    assert(strstr(spoken, "专心") != NULL);

    mock_http_reset(&http);
    yami_cloud_ai_host_set_http_mock(NULL, NULL);
    yami_cloud_ai_host_set_camera_mock(NULL, NULL);
    cleanup_dir(dir);
}

static void test_extract_fenced_json(void)
{
    const char *fenced =
        "好的，已经为您整理 {请核对}：\n"
        "```json\n"
        "{\n"
        "  \"intent\": \"sync_content\",\n"
        "  \"reply_title\": \"已同步作业\",\n"
        "  \"reply_markdown\": \"已记录数学作业 {P44}\",\n"
        "  \"actions\": [{\"type\": \"add_assignment\", \"subject\": \"数学\", \"content\": \"练习册P44\"}]\n"
        "}\n"
        "```\n"
        "祝学习愉快 }";

    char out[2048] = {0};
    assert(yami_cloud_ai_extract_json_obj(fenced, out, sizeof(out)) == ESP_OK);

    cJSON *parsed = cJSON_Parse(out);
    assert(parsed != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(parsed, "intent")->valuestring, "sync_content") == 0);
    cJSON *acts = cJSON_GetObjectItemCaseSensitive(parsed, "actions");
    assert(cJSON_IsArray(acts) && cJSON_GetArraySize(acts) == 1);
    cJSON_Delete(parsed);

    assert(yami_cloud_ai_extract_json_obj("没有JSON的纯文本回复", out, sizeof(out)) == ESP_ERR_NOT_FOUND);
    assert(yami_cloud_ai_extract_json_obj(fenced, out, 16) == ESP_ERR_INVALID_SIZE);
}

static void test_bounded_stream_download(void)
{
    mock_dl_ctx_t dl = {
        .total_to_send = YAMI_CLOUD_AI_MAX_IMAGE_BYTES + 1U, /* 1572865 bytes */
        .chunk_size = 16384U,
        .http_status = 200,
        .return_err = ESP_OK,
        .fill_byte = 0x55,
    };
    yami_cloud_ai_host_set_download_mock(mock_download_cb, &dl);

    uint8_t *buf = (uint8_t *)0x1;
    size_t len = 999;
    int status = 0;

    esp_err_t err = yami_cloud_ai_stream_download_bounded(
        "https://cdn.dingtalk.com/huge.jpg",
        YAMI_CLOUD_AI_MAX_IMAGE_BYTES,
        &buf,
        &len,
        &status
    );
    assert(err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_NO_MEM);
    assert(buf == NULL);
    assert(len == 0);
    assert(dl.last_chunk_err == ESP_ERR_INVALID_SIZE);

    dl.total_to_send = YAMI_CLOUD_AI_MAX_IMAGE_BYTES;
    err = yami_cloud_ai_stream_download_bounded(
        "https://cdn.dingtalk.com/exact.jpg",
        YAMI_CLOUD_AI_MAX_IMAGE_BYTES,
        &buf,
        &len,
        &status
    );
    assert(err == ESP_OK);
    assert(buf != NULL);
    assert(len == YAMI_CLOUD_AI_MAX_IMAGE_BYTES);
    assert(buf[0] == 0xFF && buf[1] == 0xD8 && buf[len - 1] == 0x55);
    free(buf);

    yami_cloud_ai_host_set_download_mock(NULL, NULL);
}

static void test_dingtalk_turn_remote_fallback_and_oversize(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    yami_cloud_ai_init();

    yami_config_t cfg;
    init_test_cfg(&cfg);

    mock_http_ctx_t http = {0};
    mock_dl_ctx_t dl = {
        .total_to_send = 2048U,
        .chunk_size = 512U,
        .http_status = 200,
        .return_err = ESP_OK,
        .fill_byte = 0x33,
        .use_png_header = true,
    };
    yami_cloud_ai_host_set_http_mock(mock_http_cb, &http);
    yami_cloud_ai_host_set_download_mock(mock_download_cb, &dl);

    char reply_md[1024] = {0};
    bool wants_desk = true;

    /* 1. Remote URL rejected with 422 -> fallback to bounded download + Base64 upload (PNG detected) */
    mock_http_push(&http, 0, 422, "{\"error\":{\"message\":\"failed to fetch image_url\"}}");
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\""
        "```json\\n{\\\"intent\\\":\\\"sync_content\\\",\\\"reply_title\\\":\\\"已识别黑板作业\\\","
        "\\\"reply_markdown\\\":\\\"已录入今日语文作业\\\",\\\"actions\\\":[{\\\"type\\\":\\\"add_assignment\\\","
        "\\\"subject\\\":\\\"语文\\\",\\\"content\\\":\\\"抄写第5课生字\\\"}]}\\n```\"}}]}");

    assert(yami_cloud_ai_dingtalk_turn(
        &cfg, "帮我记一下作业", "https://static.dingtalk.com/board.png",
        reply_md, sizeof(reply_md), &wants_desk) == ESP_OK);
    assert(wants_desk == false);
    assert(dl.calls == 1);
    assert(http.call_count == 2);
    assert(strstr(http.bodies[0], "https://static.dingtalk.com/board.png") != NULL);
    assert(strstr(http.bodies[1], "data:image/png;base64,") != NULL);
    assert(strstr(reply_md, "已录入今日语文作业") != NULL);
    assert(strstr(reply_md, "抄写第5课生字") != NULL);

    int slot = -1, pending = -1;
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 1);

    /* 2. Remote URL rejected with 400 + download > 1.5MB -> friendly compression prompt */
    mock_http_reset(&http);
    dl.calls = 0;
    dl.use_png_header = false;
    dl.total_to_send = YAMI_CLOUD_AI_MAX_IMAGE_BYTES + 1U;
    mock_http_push(&http, 0, 400, "{\"error\":{\"message\":\"invalid url\"}}");
    assert(yami_cloud_ai_dingtalk_turn(
        &cfg, "看下作业图", "https://static.dingtalk.com/huge.jpg",
        reply_md, sizeof(reply_md), &wants_desk) == ESP_OK);
    assert(dl.calls == 1);
    assert(http.call_count == 1);
    assert(strstr(reply_md, "1.5MB") != NULL);
    assert(strstr(reply_md, "压缩") != NULL || strstr(reply_md, "裁剪") != NULL);

    /* 3. Text-only desk_check intent sets wants_desk_check=true */
    mock_http_reset(&http);
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
        "\"{\\\"intent\\\":\\\"desk_check\\\",\\\"wants_desk_check\\\":true,"
        "\\\"reply_title\\\":\\\"书桌查看\\\",\\\"reply_markdown\\\":\\\"正在为您抓拍书桌画面。\\\","
        "\\\"actions\\\":[{\\\"type\\\":\\\"desk_check\\\"}]}\"}}]}");
    assert(yami_cloud_ai_dingtalk_turn(
        &cfg, "看看孩子在书桌前写作业没", NULL,
        reply_md, sizeof(reply_md), &wants_desk) == ESP_OK);
    assert(wants_desk == true);
    assert(strstr(reply_md, "抓拍书桌") != NULL);

    /* 4. Remote URL succeeds immediately on HTTP 200 -> downloader NOT called */
    mock_http_reset(&http);
    dl.calls = 0;
    mock_http_push(&http, 0, 200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
        "\"{\\\"intent\\\":\\\"sync_content\\\",\\\"reply_title\\\":\\\"已录入\\\","
        "\\\"reply_markdown\\\":\\\"已录入数学作业\\\",\\\"actions\\\":[{\\\"type\\\":\\\"add_assignment\\\","
        "\\\"subject\\\":\\\"数学\\\",\\\"content\\\":\\\"练习册P45第1-4题\\\"}]}\"}}]}");
    assert(yami_cloud_ai_dingtalk_turn(
        &cfg, "数学作业P45", "https://static.dingtalk.com/ok.jpg",
        reply_md, sizeof(reply_md), &wants_desk) == ESP_OK);
    assert(dl.calls == 0);
    assert(http.call_count == 1);
    assert(strstr(reply_md, "已录入数学作业") != NULL);

    /* 5. HTTP 401 does NOT fall back to download */
    mock_http_reset(&http);
    dl.calls = 0;
    mock_http_push(&http, 0, 401, "{\"error\":{\"message\":\"unauthorized\"}}");
    assert(yami_cloud_ai_dingtalk_turn(
        &cfg, "看下作业", "https://static.dingtalk.com/unauth.jpg",
        reply_md, sizeof(reply_md), &wants_desk) != ESP_OK);
    assert(dl.calls == 0);

    mock_http_reset(&http);
    yami_cloud_ai_host_set_http_mock(NULL, NULL);
    yami_cloud_ai_host_set_download_mock(NULL, NULL);
    cleanup_dir(dir);
}

static void test_direct_vision_and_safety_guards(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    char act_reply[256] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"英语\",\"content\":\"背诵Unit1\"}",
        "test", true, act_reply, sizeof(act_reply)));
    char *asgs_json = yami_local_export_assignments_json(0);
    assert(asgs_json != NULL);
    cJSON *aroot = cJSON_Parse(asgs_json);
    free(asgs_json);
    cJSON *aarr = cJSON_GetObjectItemCaseSensitive(aroot, "assignments");
    assert(cJSON_GetArraySize(aarr) == 1);
    char asg_id[64] = {0};
    snprintf(asg_id, sizeof(asg_id), "%s",
             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(aarr, 0), "id")->valuestring);
    cJSON_Delete(aroot);

    yami_cloud_ai_init();
    yami_cloud_ai_clear_history(-1);

    yami_config_t cfg;
    init_test_cfg(&cfg);
    mock_http_ctx_t http = {0};
    yami_cloud_ai_host_set_http_mock(mock_http_cb, &http);

    char spoken[256] = {0};
    bool cap = false;
    int status = 0;
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "告诉我银行卡密码", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(http.call_count == 0);
    assert(strstr(spoken, "作业范围") != NULL);

    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"正确答案就是42\"}}]}");
    assert(yami_cloud_ai_voice_turn(&cfg, 0, "这道题选什么", true, spoken, sizeof(spoken), &cap, &status) == ESP_OK);
    assert(http.call_count == 1);
    assert(strstr(spoken, "42") == NULL);
    assert(strstr(spoken, "小线索") != NULL);

    uint8_t jpeg[96];
    memset(jpeg, 0x22, sizeof(jpeg));
    jpeg[0] = 0xFF;
    jpeg[1] = 0xD8;
    jpeg[2] = 0xFF;
    jpeg[3] = 0xE0;

    mock_http_reset(&http);
    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"正确答案就是18\"}}]}");
    assert(yami_cloud_ai_vision_jpeg(&cfg, jpeg, sizeof(jpeg), false, NULL, spoken, sizeof(spoken), &status) == ESP_OK);
    assert(strstr(spoken, "小线索") != NULL);

    mock_http_push(&http, 0, 200, "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"英语作业写得很工整，太棒了！\"}}]}");
    assert(yami_cloud_ai_vision_jpeg(&cfg, jpeg, sizeof(jpeg), true, asg_id, spoken, sizeof(spoken), &status) == ESP_OK);
    assert(strstr(spoken, "英语作业") != NULL);
    int slot = -1, pending = -1;
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 0);

    mock_http_reset(&http);
    yami_cloud_ai_host_set_http_mock(NULL, NULL);
    cleanup_dir(dir);
}

int main(void)
{
    test_lock_and_connection();
    test_request_schema_and_6_turn_slot_isolation();
    test_tool_calls_allow_writes_and_max_2_rounds();
    test_voice_camera_question_and_desk_check_gate();
    test_extract_fenced_json();
    test_bounded_stream_download();
    test_dingtalk_turn_remote_fallback_and_oversize();
    test_direct_vision_and_safety_guards();
    printf("ALL_CLOUD_AI_TESTS_PASSED\n");
    return 0;
}
