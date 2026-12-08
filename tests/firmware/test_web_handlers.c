// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"
#include "yami_config.h"
#include "yami_local_engine.h"
#include "yami_storage.h"
#include "yami_web.h"

static char s_test_dir[128] = {0};

static void setup_temp_dir(void)
{
    if (s_test_dir[0] == '\0') {
        snprintf(s_test_dir, sizeof(s_test_dir), "/tmp/yami_web_test_XXXXXX");
        char *d = mkdtemp(s_test_dir);
        assert(d != NULL);
    }
}

static int s_apply_mode_calls = 0;

static esp_err_t test_apply_mode_cb(void)
{
    s_apply_mode_calls++;
    return ESP_OK;
}

typedef struct {
    int llm_calls;
    int tc_calls;
    int dt_calls;
    char last_llm_key[160];
    char last_tc_id[96];
    char last_dt_id[64];
} test_api_mock_ctx_t;

static esp_err_t mock_test_llm(const yami_config_t *cfg, char *out_msg, size_t cap, void *ctx)
{
    test_api_mock_ctx_t *m = (test_api_mock_ctx_t *)ctx;
    m->llm_calls++;
    snprintf(m->last_llm_key, sizeof(m->last_llm_key), "%s", cfg ? cfg->llm_api_key : "");
    if (!cfg || !cfg->llm_api_key[0]) {
        snprintf(out_msg, cap, "missing llm key");
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(out_msg, cap, "连接成功 (%s)", cfg->llm_model);
    return ESP_OK;
}

static esp_err_t mock_test_tencent(const yami_config_t *cfg, char *out_msg, size_t cap, void *ctx)
{
    test_api_mock_ctx_t *m = (test_api_mock_ctx_t *)ctx;
    m->tc_calls++;
    snprintf(m->last_tc_id, sizeof(m->last_tc_id), "%s", cfg ? cfg->tc_secret_id : "");
    if (!cfg || !cfg->tc_secret_id[0] || !cfg->tc_secret_key[0]) {
        snprintf(out_msg, cap, "missing tencent credentials");
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(out_msg, cap, "腾讯云语音合成测试成功");
    return ESP_OK;
}

static esp_err_t mock_test_dingtalk(const char *client_id, const char *client_secret,
                                    char *out_msg, size_t cap, void *ctx)
{
    test_api_mock_ctx_t *m = (test_api_mock_ctx_t *)ctx;
    m->dt_calls++;
    snprintf(m->last_dt_id, sizeof(m->last_dt_id), "%s", client_id ? client_id : "");
    if (!client_id || !client_id[0] || !client_secret || !client_secret[0]) {
        snprintf(out_msg, cap, "missing dingtalk credentials");
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(out_msg, cap, "钉钉凭证有效");
    return ESP_OK;
}

static void reset_env(const char *state_name)
{
    setup_temp_dir();
    assert(yami_storage_init(s_test_dir) == ESP_OK);
    char full[256];
    snprintf(full, sizeof(full), "%s/%s", s_test_dir, state_name);
    unlink(full);
    yami_config_host_nvs_reset();
    yami_local_host_set_time(1765190400LL); /* 2025-12-08 18:40 CST */
    assert(yami_local_init(state_name) == ESP_OK);
    s_apply_mode_calls = 0;
    yami_web_set_apply_mode_cb(test_apply_mode_cb);
    yami_web_set_compile_backend_url("");
}

static void test_pin_helper(void)
{
    yami_config_t cfg;
    yami_config_init_defaults(&cfg);

    /* Empty PIN allows all */
    assert(yami_web_check_pin(&cfg, NULL) == true);
    assert(yami_web_check_pin(&cfg, "") == true);
    assert(yami_web_check_pin(&cfg, "1234") == true);

    /* Configured PIN enforces exact match */
    snprintf(cfg.web_pin, sizeof(cfg.web_pin), "2580");
    assert(yami_web_check_pin(&cfg, NULL) == false);
    assert(yami_web_check_pin(&cfg, "") == false);
    assert(yami_web_check_pin(&cfg, "258") == false);
    assert(yami_web_check_pin(&cfg, "25801") == false);
    assert(yami_web_check_pin(&cfg, "0000") == false);
    assert(yami_web_check_pin(&cfg, "2580") == true);
}

static void test_pin_enforcement_and_secret_masking(void)
{
    reset_env("state1.json");

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    cfg.mode = YAMI_MODE_AUTO;
    snprintf(cfg.backend_url, sizeof(cfg.backend_url), "http://192.168.1.50:8000");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-test-12345678");
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "AKID9999ABCD");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "TCSK7777WXYZ");
    snprintf(cfg.dt_client_id, sizeof(cfg.dt_client_id), "ding_client_1");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "DTSEC0000MNOP");
    snprintf(cfg.rt_api_key, sizeof(cfg.rt_api_key), "rt-key-5678");
    snprintf(cfg.web_pin, sizeof(cfg.web_pin), "4321");
    assert(yami_config_save(&cfg) == ESP_OK);

    yami_web_response_t resp = {0};

    /* GET /api/status is accessible without PIN and never leaks secrets */
    assert(yami_web_handle_api_request("GET", "/api/status", NULL, NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(strstr(resp.body, "sk-test-12345678") == NULL);
    assert(strstr(resp.body, "4321") == NULL);
    cJSON *st = cJSON_Parse(resp.body);
    assert(st != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(st, "pin_required")));
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(st, "active_mode")), "server") == 0);
    cJSON_Delete(st);
    yami_web_response_free(&resp);

    /* Protected GET and POST endpoints reject missing/wrong PIN with 401 */
    const char *protected_gets[] = {
        "/api/config", "/api/backup", "/api/students", "/api/assignments",
        "/api/dictations", "/api/routines", "/api/pet"
    };
    for (size_t i = 0; i < sizeof(protected_gets) / sizeof(protected_gets[0]); i++) {
        assert(yami_web_handle_api_request("GET", protected_gets[i], NULL, NULL, 0, &resp) == ESP_OK);
        assert(resp.status_code == 401);
        yami_web_response_free(&resp);

        assert(yami_web_handle_api_request("GET", protected_gets[i], "0000", NULL, 0, &resp) == ESP_OK);
        assert(resp.status_code == 401);
        yami_web_response_free(&resp);
    }

    assert(yami_web_handle_api_request("POST", "/api/config", "9999", "{\"mode\":\"standalone\"}", 21, &resp) == ESP_OK);
    assert(resp.status_code == 401);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("DELETE", "/api/assignments", NULL, NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 401);
    yami_web_response_free(&resp);

    /* GET /api/config with valid PIN returns masked secrets only */
    assert(yami_web_handle_api_request("GET", "/api/config", "4321", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(strstr(resp.body, "sk-test-12345678") == NULL);
    assert(strstr(resp.body, "AKID9999ABCD") == NULL);
    assert(strstr(resp.body, "TCSK7777WXYZ") == NULL);
    assert(strstr(resp.body, "DTSEC0000MNOP") == NULL);
    assert(strstr(resp.body, "rt-key-5678") == NULL);
    assert(strstr(resp.body, "4321") == NULL);

    cJSON *gc = cJSON_Parse(resp.body);
    assert(gc != NULL);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(gc, "llm_api_key")), "****5678") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(gc, "tc_secret_id")), "****ABCD") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(gc, "tc_secret_key")), "****WXYZ") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(gc, "dt_client_secret")), "****MNOP") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(gc, "rt_api_key")), "****5678") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(gc, "web_pin")), "****") == 0);
    cJSON_Delete(gc);
    yami_web_response_free(&resp);
}

static void test_post_config_preserves_masked_secrets_and_backend_cleared(void)
{
    reset_env("state2.json");

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    snprintf(cfg.backend_url, sizeof(cfg.backend_url), "http://192.168.1.50:8000");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-test-12345678");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "TCSK7777WXYZ");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "DTSEC0000MNOP");
    snprintf(cfg.web_pin, sizeof(cfg.web_pin), "4321");
    assert(yami_config_save(&cfg) == ESP_OK);

    /* Clear backend_url, keep masked secrets, update dt_client_secret */
    const char *post_body =
        "{\"mode\":\"standalone\",\"backend_url\":\"\","
        "\"llm_api_key\":\"****5678\",\"tc_secret_key\":\"****WXYZ\","
        "\"web_pin\":\"****\",\"dt_client_secret\":\"new-dt-secret-9999\"}";
    yami_web_response_t resp = {0};
    assert(yami_web_handle_api_request("POST", "/api/config", "4321", post_body, strlen(post_body), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);
    assert(s_apply_mode_calls == 1);

    /* Compile-time backend URL must NOT override cleared backend_url */
    yami_config_t reloaded;
    yami_config_load(&reloaded, "http://192.168.1.99:8000");
    assert(reloaded.mode == YAMI_MODE_STANDALONE);
    assert(reloaded.backend_url[0] == '\0');
    assert(reloaded.backend_cleared == true);
    assert(strcmp(reloaded.llm_api_key, "sk-test-12345678") == 0);
    assert(strcmp(reloaded.tc_secret_key, "TCSK7777WXYZ") == 0);
    assert(strcmp(reloaded.web_pin, "4321") == 0);
    assert(strcmp(reloaded.dt_client_secret, "new-dt-secret-9999") == 0);

    /* Restoring non-empty backend_url clears backend_cleared flag */
    const char *restore_body = "{\"mode\":\"auto\",\"backend_url\":\"http://192.168.1.88:8000\"}";
    assert(yami_web_handle_api_request("POST", "/api/config", "4321", restore_body, strlen(restore_body), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);
    assert(s_apply_mode_calls == 2);

    yami_config_load(&reloaded, "");
    assert(reloaded.mode == YAMI_MODE_AUTO);
    assert(reloaded.backend_cleared == false);
    assert(strcmp(reloaded.backend_url, "http://192.168.1.88:8000") == 0);
}

static void test_crud_and_backup_zero_secrets(void)
{
    reset_env("state3.json");

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-secret-keep-out-of-backup");
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "AKID_SECRET_BACKUP");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "TCSK_SECRET_BACKUP");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "DTSEC_SECRET_BACKUP");
    snprintf(cfg.rt_api_key, sizeof(cfg.rt_api_key), "RTKEY_SECRET_BACKUP");
    snprintf(cfg.web_pin, sizeof(cfg.web_pin), "8888");
    assert(yami_config_save(&cfg) == ESP_OK);

    yami_web_response_t resp = {0};

    /* Add and complete assignment */
    const char *asg_body = "{\"subject\":\"数学\",\"content\":\"口算练习 P12\",\"page_ref\":\"P12\"}";
    assert(yami_web_handle_api_request("POST", "/api/assignments", "8888", asg_body, strlen(asg_body), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("GET", "/api/assignments", "8888", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    cJSON *asg_list = cJSON_Parse(resp.body);
    assert(asg_list != NULL);
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(asg_list, "assignments");
    assert(cJSON_IsArray(arr) && cJSON_GetArraySize(arr) == 1);
    const char *asg_id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(arr, 0), "id"));
    assert(asg_id != NULL && asg_id[0] != '\0');
    char complete_uri[96];
    snprintf(complete_uri, sizeof(complete_uri), "/api/assignments/%s/complete", asg_id);
    cJSON_Delete(asg_list);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("POST", complete_uri, "8888", "{}", 2, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    /* Switch student */
    assert(yami_web_handle_api_request("POST", "/api/students", "8888", "{\"action\":\"switch\",\"slot\":1}", 29, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    /* Non-numeric switch_slot must NOT switch slot to 0 */
    const char *bad_sw = "{\"switch_slot\":\"bad\",\"name\":\"乐乐改\"}";
    assert(yami_web_handle_api_request("POST", "/api/students", "8888", bad_sw, strlen(bad_sw), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("GET", "/api/students", "8888", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    cJSON *stus = cJSON_Parse(resp.body);
    assert(cJSON_GetObjectItemCaseSensitive(stus, "active_slot")->valueint == 1);
    cJSON_Delete(stus);
    yami_web_response_free(&resp);

    /* Dictation start + complete */
    const char *dict_body = "{\"subject\":\"英语\",\"title\":\"Unit 1\",\"words\":[\"apple\",\"banana\"]}";
    assert(yami_web_handle_api_request("POST", "/api/dictations", "8888", dict_body, strlen(dict_body), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("GET", "/api/dictations", "8888", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(strstr(resp.body, "apple") != NULL);
    yami_web_response_free(&resp);

    /* Routine create + delete */
    const char *rtn_body = "{\"title\":\"晚间阅读\",\"time_hhmm\":\"19:30\",\"days_of_week\":[1,2,3,4,5]}";
    assert(yami_web_handle_api_request("POST", "/api/routines", "8888", rtn_body, strlen(rtn_body), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("GET", "/api/routines", "8888", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    cJSON *rroot = cJSON_Parse(resp.body);
    cJSON *rarr = cJSON_GetObjectItemCaseSensitive(rroot, "routines");
    assert(cJSON_IsArray(rarr) && cJSON_GetArraySize(rarr) == 1);
    const char *rid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(rarr, 0), "id"));
    char rdel_uri[96];
    snprintf(rdel_uri, sizeof(rdel_uri), "/api/routines/%s", rid);
    cJSON_Delete(rroot);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("DELETE", rdel_uri, "8888", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    /* Pet play */
    assert(yami_web_handle_api_request("POST", "/api/pet", "8888", "{\"action\":\"play\"}", 17, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("GET", "/api/pet", "8888", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(strstr(resp.body, "happiness") != NULL);
    yami_web_response_free(&resp);

    /* Backup export MUST contain zero secrets */
    assert(yami_web_handle_api_request("GET", "/api/backup", "8888", NULL, 0, &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(strstr(resp.body, "sk-secret-keep-out-of-backup") == NULL);
    assert(strstr(resp.body, "AKID_SECRET_BACKUP") == NULL);
    assert(strstr(resp.body, "TCSK_SECRET_BACKUP") == NULL);
    assert(strstr(resp.body, "DTSEC_SECRET_BACKUP") == NULL);
    assert(strstr(resp.body, "RTKEY_SECRET_BACKUP") == NULL);
    assert(strstr(resp.body, "8888") == NULL);

    cJSON *bk = cJSON_Parse(resp.body);
    assert(bk != NULL);
    assert(cJSON_GetObjectItemCaseSensitive(bk, "schema_version")->valueint == 1);
    assert(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(bk, "students")));
    cJSON_Delete(bk);

    /* Backup import round-trip */
    char *saved_bundle = strdup(resp.body);
    yami_web_response_free(&resp);

    assert(yami_web_handle_api_request("POST", "/api/backup", "8888", saved_bundle, strlen(saved_bundle), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    yami_web_response_free(&resp);
    free(saved_bundle);
}

static void test_api_connection_tests(void)
{
    reset_env("state4.json");

    test_api_mock_ctx_t m = {0};
    yami_web_host_test_hooks_t hooks = {
        .test_llm = mock_test_llm,
        .test_tencent = mock_test_tencent,
        .test_dingtalk = mock_test_dingtalk,
        .time_synced = true,
        .dt_connected = true,
        .ctx = &m,
    };
    yami_web_host_set_hooks(&hooks);

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-saved-1111");
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "AKID_SAVED");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "TCSK_SAVED");
    snprintf(cfg.dt_client_id, sizeof(cfg.dt_client_id), "ding_saved");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "ding_sec_saved");
    assert(yami_config_save(&cfg) == ESP_OK);

    yami_web_response_t resp = {0};

    /* Testing LLM with masked key keeps saved key */
    const char *t_llm = "{\"target\":\"llm\",\"llm_api_key\":\"****1111\"}";
    assert(yami_web_handle_api_request("POST", "/api/test", NULL, t_llm, strlen(t_llm), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(m.llm_calls == 1);
    assert(strcmp(m.last_llm_key, "sk-saved-1111") == 0);
    cJSON *r1 = cJSON_Parse(resp.body);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r1, "ok")));
    cJSON_Delete(r1);
    yami_web_response_free(&resp);

    /* Testing Tencent with override */
    const char *t_tc = "{\"target\":\"tencent\",\"tc_secret_id\":\"AKID_OVERRIDE\"}";
    assert(yami_web_handle_api_request("POST", "/api/test", NULL, t_tc, strlen(t_tc), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(m.tc_calls == 1);
    assert(strcmp(m.last_tc_id, "AKID_OVERRIDE") == 0);
    yami_web_response_free(&resp);

    /* Testing DingTalk */
    const char *t_dt = "{\"target\":\"dingtalk\"}";
    assert(yami_web_handle_api_request("POST", "/api/test", NULL, t_dt, strlen(t_dt), &resp) == ESP_OK);
    assert(resp.status_code == 200);
    assert(m.dt_calls == 1);
    assert(strcmp(m.last_dt_id, "ding_saved") == 0);
    yami_web_response_free(&resp);

    yami_web_host_set_hooks(NULL);
}

int main(void)
{
    test_pin_helper();
    test_pin_enforcement_and_secret_masking();
    test_post_config_preserves_masked_secrets_and_backend_cleared();
    test_crud_and_backup_zero_secrets();
    test_api_connection_tests();
    if (s_test_dir[0]) {
        const char *names[] = {"state1.json", "state2.json", "state3.json", "state4.json"};
        for (size_t i = 0; i < 4; i++) {
            char p[256];
            snprintf(p, sizeof(p), "%s/%s", s_test_dir, names[i]);
            unlink(p);
        }
        rmdir(s_test_dir);
    }
    printf("test_web_handlers: ALL PASSED\n");
    return 0;
}
