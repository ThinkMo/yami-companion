// SPDX-License-Identifier: Apache-2.0
#include "yami_web.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "yami_local_engine.h"

#ifndef YAMI_HOST_TEST
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "yami_cloud_ai.h"
#include "yami_cloud_tc3.h"
#include "yami_dingtalk.h"

static const char *TAG = "yami_web";

extern const uint8_t web_ui_html_gz_start[] asm("_binary_web_ui_html_gz_start");
extern const uint8_t web_ui_html_gz_end[] asm("_binary_web_ui_html_gz_end");

static httpd_handle_t s_httpd = NULL;
static bool s_mdns_started = false;
#endif

#define YAMI_WEB_MAX_REQ_BODY 131072U /* 128 KB max JSON/backup body */
#define YAMI_WEB_REPLY_CAP    2048U

static yami_web_apply_mode_cb_t s_apply_mode_cb = NULL;
static char s_compile_backend_url[128] = "";

#ifdef YAMI_HOST_TEST
static yami_web_host_test_hooks_t s_host_hooks = {0};
static bool s_host_hooks_active = false;

void yami_web_host_set_hooks(const yami_web_host_test_hooks_t *hooks)
{
    if (hooks) {
        s_host_hooks = *hooks;
        s_host_hooks_active = true;
    } else {
        memset(&s_host_hooks, 0, sizeof(s_host_hooks));
        s_host_hooks_active = false;
    }
}
#endif

static void *web_alloc(size_t sz)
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

static void web_copy_str(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0U) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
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

static char *web_strdup_psram(const char *s)
{
    if (!s) {
        s = "";
    }
    size_t n = strlen(s);
    char *p = (char *)web_alloc(n + 1U);
    if (!p) {
        return NULL;
    }
    memcpy(p, s, n + 1U);
    return p;
}

static char *web_print_cjson_psram(cJSON *root)
{
    if (!root) {
        return NULL;
    }
    char *raw = cJSON_PrintUnformatted(root);
    if (!raw) {
        return NULL;
    }
    char *out = web_strdup_psram(raw);
    cJSON_free(raw);
    return out;
}

static esp_err_t web_set_json_buf(yami_web_response_t *out, int status, char *owned_json)
{
    if (!out) {
        free(owned_json);
        return ESP_ERR_INVALID_ARG;
    }
    if (!owned_json) {
        return ESP_ERR_NO_MEM;
    }
    out->status_code = status;
    web_copy_str(out->content_type, sizeof(out->content_type), "application/json; charset=utf-8");
    out->body = owned_json;
    out->body_len = strlen(owned_json);
    return ESP_OK;
}

static esp_err_t web_set_cjson_resp(yami_web_response_t *out, int status, cJSON *root)
{
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    char *buf = web_print_cjson_psram(root);
    cJSON_Delete(root);
    return web_set_json_buf(out, status, buf);
}

static esp_err_t web_set_error_resp(yami_web_response_t *out, int status,
                                    const char *err_code, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(root, "ok", false);
    if (err_code && err_code[0]) {
        cJSON_AddStringToObject(root, "error", err_code);
    }
    if (msg && msg[0]) {
        cJSON_AddStringToObject(root, "message", msg);
    }
    return web_set_cjson_resp(out, status, root);
}

static const char *mode_pref_to_str(yami_mode_pref_t m)
{
    switch (m) {
    case YAMI_MODE_SERVER:     return "server";
    case YAMI_MODE_STANDALONE: return "standalone";
    case YAMI_MODE_AUTO:
    default:                   return "auto";
    }
}

static const char *active_mode_to_str(yami_active_mode_t m)
{
    return (m == YAMI_ACTIVE_SERVER) ? "server" : "standalone";
}

static bool parse_mode_pref(const cJSON *item, yami_mode_pref_t *out_mode)
{
    if (!item || !out_mode) {
        return false;
    }
    if (cJSON_IsNumber(item)) {
        if (item->valueint >= YAMI_MODE_AUTO && item->valueint <= YAMI_MODE_STANDALONE) {
            *out_mode = (yami_mode_pref_t)item->valueint;
            return true;
        }
        return false;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        if (strcasecmp(item->valuestring, "auto") == 0) {
            *out_mode = YAMI_MODE_AUTO;
            return true;
        }
        if (strcasecmp(item->valuestring, "server") == 0) {
            *out_mode = YAMI_MODE_SERVER;
            return true;
        }
        if (strcasecmp(item->valuestring, "standalone") == 0) {
            *out_mode = YAMI_MODE_STANDALONE;
            return true;
        }
    }
    return false;
}

static bool is_masked_value(const char *s)
{
    return s != NULL && strncmp(s, "****", 4) == 0;
}

static cJSON *parse_json_body(const char *body, size_t body_len, bool allow_empty)
{
    if (!body || body_len == 0U) {
        return allow_empty ? cJSON_CreateObject() : NULL;
    }
    cJSON *root = cJSON_ParseWithLength(body, body_len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static void apply_str_if_present(const cJSON *root, const char *key, char *dst, size_t cap)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(it) && it->valuestring) {
        web_copy_str(dst, cap, it->valuestring);
    }
}

static void apply_secret_if_present(const cJSON *root, const char *key, char *dst, size_t cap)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(it) && it->valuestring) {
        if (is_masked_value(it->valuestring)) {
            return;
        }
        web_copy_str(dst, cap, it->valuestring);
    }
}

static void apply_bool_if_present(const cJSON *root, const char *key, bool *dst)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsBool(it)) {
        *dst = cJSON_IsTrue(it);
    }
}

static void get_network_info(char *ssid, size_t ssid_cap, char *ip_str, size_t ip_cap)
{
    web_copy_str(ssid, ssid_cap, "");
    web_copy_str(ip_str, ip_cap, "");
#ifdef YAMI_HOST_TEST
    if (s_host_hooks_active) {
        if (s_host_hooks.wifi_ssid) {
            web_copy_str(ssid, ssid_cap, s_host_hooks.wifi_ssid);
        }
        if (s_host_hooks.ip_addr) {
            web_copy_str(ip_str, ip_cap, s_host_hooks.ip_addr);
        }
    } else {
        web_copy_str(ip_str, ip_cap, "127.0.0.1");
    }
#else
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        web_copy_str(ssid, ssid_cap, (const char *)ap.ssid);
    }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t ip_info = {0};
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
            snprintf(ip_str, ip_cap, IPSTR, IP2STR(&ip_info.ip));
        }
    }
#endif
}

static bool get_time_synced(void)
{
#ifdef YAMI_HOST_TEST
    return s_host_hooks_active ? s_host_hooks.time_synced : true;
#else
    return yami_time_is_synced();
#endif
}

static bool get_dingtalk_connected(void)
{
#ifdef YAMI_HOST_TEST
    return s_host_hooks_active ? s_host_hooks.dt_connected : false;
#else
    return yami_dingtalk_is_connected();
#endif
}

#ifndef YAMI_HOST_TEST
typedef struct {
    size_t pcm_bytes;
} tc_test_ctx_t;

static bool tc_test_write_pcm(const void *pcm, size_t len, void *ctx)
{
    (void)pcm;
    tc_test_ctx_t *t = (tc_test_ctx_t *)ctx;
    if (t) {
        t->pcm_bytes += len;
    }
    return true;
}
#endif

static esp_err_t exec_action_and_respond(cJSON *action_obj, yami_web_response_t *out_resp)
{
    if (!action_obj) {
        return ESP_ERR_NO_MEM;
    }
    char *action_str = cJSON_PrintUnformatted(action_obj);
    cJSON_Delete(action_obj);
    if (!action_str) {
        return ESP_ERR_NO_MEM;
    }

    char *reply = (char *)web_alloc(YAMI_WEB_REPLY_CAP);
    if (!reply) {
        cJSON_free(action_str);
        return ESP_ERR_NO_MEM;
    }
    reply[0] = '\0';

    bool ok = yami_local_execute_action(action_str, "web", true, reply, YAMI_WEB_REPLY_CAP);
    cJSON_free(action_str);

    if (reply[0] == '\0') {
        free(reply);
        return web_set_error_resp(out_resp, ok ? 200 : 400, ok ? NULL : "action_failed",
                                  ok ? "ok" : "操作失败");
    }
    return web_set_json_buf(out_resp, ok ? 200 : 400, reply);
}

/* ==================== Public Helpers ==================== */

void yami_web_set_apply_mode_cb(yami_web_apply_mode_cb_t cb)
{
    s_apply_mode_cb = cb;
}

void yami_web_set_compile_backend_url(const char *url)
{
    web_copy_str(s_compile_backend_url, sizeof(s_compile_backend_url), url ? url : "");
}

bool yami_web_check_pin(const yami_config_t *cfg, const char *hdr_pin)
{
    if (!cfg || cfg->web_pin[0] == '\0') {
        return true;
    }
    if (!hdr_pin) {
        return false;
    }
    size_t expected_len = strlen(cfg->web_pin);
    size_t got_len = strlen(hdr_pin);
    if (expected_len != got_len) {
        return false;
    }
    unsigned char diff = 0U;
    for (size_t i = 0; i < expected_len; i++) {
        diff |= (unsigned char)(cfg->web_pin[i] ^ hdr_pin[i]);
    }
    return diff == 0U;
}

void yami_web_response_free(yami_web_response_t *resp)
{
    if (!resp) {
        return;
    }
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0U;
    resp->status_code = 0;
    resp->content_type[0] = '\0';
}

/* ==================== Endpoint Handlers ==================== */

esp_err_t yami_web_handle_status(yami_web_response_t *out_resp)
{
    yami_config_t cfg;
    yami_config_load(&cfg, s_compile_backend_url);

    char eff_backend[128] = {0};
    yami_active_mode_t active = yami_config_resolve_mode(
        &cfg, s_compile_backend_url, eff_backend, sizeof(eff_backend)
    );

    char ssid[40] = {0};
    char ip_str[32] = {0};
    get_network_info(ssid, sizeof(ssid), ip_str, sizeof(ip_str));

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "mode_pref", mode_pref_to_str(cfg.mode));
    cJSON_AddStringToObject(root, "active_mode", active_mode_to_str(active));
    cJSON_AddStringToObject(root, "effective_backend_url", eff_backend);
    cJSON_AddBoolToObject(root, "backend_cleared", cfg.backend_cleared);
    cJSON_AddBoolToObject(root, "pin_required", cfg.web_pin[0] != '\0');
    cJSON_AddBoolToObject(root, "time_synced", get_time_synced());
    cJSON_AddBoolToObject(root, "dt_enabled", cfg.dt_enabled);
    cJSON_AddBoolToObject(root, "dingtalk_connected", get_dingtalk_connected());
    cJSON_AddStringToObject(root, "wifi_ssid", ssid);
    cJSON_AddStringToObject(root, "ip_addr", ip_str);
    cJSON_AddStringToObject(root, "mdns_host", "yami-device.local");

    char *local_json = yami_local_export_status_json();
    if (local_json) {
        cJSON *lobj = cJSON_Parse(local_json);
        free(local_json);
        if (lobj) {
            cJSON_AddItemToObject(root, "local", lobj);
        }
    }

    return web_set_cjson_resp(out_resp, 200, root);
}

esp_err_t yami_web_handle_get_config(yami_web_response_t *out_resp)
{
    yami_config_t cfg;
    yami_config_load(&cfg, s_compile_backend_url);

    char m_llm[32], m_tc_id[32], m_tc_key[32], m_dt_sec[32], m_rt_key[32], m_pin[16];
    yami_config_mask_secret(cfg.llm_api_key, m_llm, sizeof(m_llm));
    yami_config_mask_secret(cfg.tc_secret_id, m_tc_id, sizeof(m_tc_id));
    yami_config_mask_secret(cfg.tc_secret_key, m_tc_key, sizeof(m_tc_key));
    yami_config_mask_secret(cfg.dt_client_secret, m_dt_sec, sizeof(m_dt_sec));
    yami_config_mask_secret(cfg.rt_api_key, m_rt_key, sizeof(m_rt_key));
    yami_config_mask_secret(cfg.web_pin, m_pin, sizeof(m_pin));

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "mode", mode_pref_to_str(cfg.mode));
    cJSON_AddStringToObject(root, "backend_url", cfg.backend_url);
    cJSON_AddBoolToObject(root, "backend_cleared", cfg.backend_cleared);
    cJSON_AddStringToObject(root, "llm_base_url", cfg.llm_base_url);
    cJSON_AddStringToObject(root, "llm_api_key", m_llm);
    cJSON_AddStringToObject(root, "llm_model", cfg.llm_model);
    cJSON_AddStringToObject(root, "llm_vision_model", cfg.llm_vision_model);
    cJSON_AddStringToObject(root, "tc_secret_id", m_tc_id);
    cJSON_AddStringToObject(root, "tc_secret_key", m_tc_key);
    cJSON_AddStringToObject(root, "tc_app_id", cfg.tc_app_id);
    cJSON_AddNumberToObject(root, "tc_voice_type", cfg.tc_voice_type);
    cJSON_AddStringToObject(root, "dt_client_id", cfg.dt_client_id);
    cJSON_AddStringToObject(root, "dt_client_secret", m_dt_sec);
    cJSON_AddStringToObject(root, "dt_guardian_ids", cfg.dt_guardian_ids);
    cJSON_AddBoolToObject(root, "dt_enabled", cfg.dt_enabled);
    cJSON_AddStringToObject(root, "rt_ws_url", cfg.rt_ws_url);
    cJSON_AddStringToObject(root, "rt_api_key", m_rt_key);
    cJSON_AddStringToObject(root, "rt_model", cfg.rt_model);
    cJSON_AddBoolToObject(root, "fallback_cloud", cfg.fallback_cloud);
    cJSON_AddStringToObject(root, "web_pin", m_pin);
    cJSON_AddBoolToObject(root, "desk_chk_ok", cfg.desk_chk_ok);

    return web_set_cjson_resp(out_resp, 200, root);
}

esp_err_t yami_web_handle_post_config(const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    cJSON *in = parse_json_body(body, body_len, false);
    if (!in) {
        return web_set_error_resp(out_resp, 400, "invalid_json", "配置 JSON 格式无效");
    }

    yami_config_t cfg;
    yami_config_load(&cfg, s_compile_backend_url);

    const cJSON *mode_item = cJSON_GetObjectItemCaseSensitive(in, "mode");
    if (mode_item) {
        yami_mode_pref_t parsed_mode = cfg.mode;
        if (!parse_mode_pref(mode_item, &parsed_mode)) {
            cJSON_Delete(in);
            return web_set_error_resp(out_resp, 400, "invalid_mode", "无效的模式 (auto/server/standalone)");
        }
        cfg.mode = parsed_mode;
    }

    const cJSON *backend_item = cJSON_GetObjectItemCaseSensitive(in, "backend_url");
    if (cJSON_IsString(backend_item) && backend_item->valuestring) {
        const char *u = backend_item->valuestring;
        while (*u == ' ' || *u == '\t') {
            u++;
        }
        if (u[0] == '\0') {
            cfg.backend_url[0] = '\0';
            cfg.backend_cleared = true;
        } else {
            web_copy_str(cfg.backend_url, sizeof(cfg.backend_url), u);
            size_t len = strlen(cfg.backend_url);
            while (len > 0U && (cfg.backend_url[len - 1U] == ' ' || cfg.backend_url[len - 1U] == '\t')) {
                cfg.backend_url[--len] = '\0';
            }
            cfg.backend_cleared = (cfg.backend_url[0] == '\0');
        }
    }

    apply_str_if_present(in, "llm_base_url", cfg.llm_base_url, sizeof(cfg.llm_base_url));
    apply_secret_if_present(in, "llm_api_key", cfg.llm_api_key, sizeof(cfg.llm_api_key));
    apply_str_if_present(in, "llm_model", cfg.llm_model, sizeof(cfg.llm_model));
    apply_str_if_present(in, "llm_vision_model", cfg.llm_vision_model, sizeof(cfg.llm_vision_model));

    apply_secret_if_present(in, "tc_secret_id", cfg.tc_secret_id, sizeof(cfg.tc_secret_id));
    apply_secret_if_present(in, "tc_secret_key", cfg.tc_secret_key, sizeof(cfg.tc_secret_key));
    apply_str_if_present(in, "tc_app_id", cfg.tc_app_id, sizeof(cfg.tc_app_id));
    const cJSON *vt = cJSON_GetObjectItemCaseSensitive(in, "tc_voice_type");
    if (cJSON_IsNumber(vt) && vt->valueint > 0) {
        cfg.tc_voice_type = vt->valueint;
    }

    apply_str_if_present(in, "dt_client_id", cfg.dt_client_id, sizeof(cfg.dt_client_id));
    apply_secret_if_present(in, "dt_client_secret", cfg.dt_client_secret, sizeof(cfg.dt_client_secret));
    apply_str_if_present(in, "dt_guardian_ids", cfg.dt_guardian_ids, sizeof(cfg.dt_guardian_ids));
    apply_bool_if_present(in, "dt_enabled", &cfg.dt_enabled);

    apply_str_if_present(in, "rt_ws_url", cfg.rt_ws_url, sizeof(cfg.rt_ws_url));
    apply_secret_if_present(in, "rt_api_key", cfg.rt_api_key, sizeof(cfg.rt_api_key));
    apply_str_if_present(in, "rt_model", cfg.rt_model, sizeof(cfg.rt_model));
    apply_bool_if_present(in, "fallback_cloud", &cfg.fallback_cloud);
    apply_secret_if_present(in, "web_pin", cfg.web_pin, sizeof(cfg.web_pin));
    apply_bool_if_present(in, "desk_chk_ok", &cfg.desk_chk_ok);

    cJSON_Delete(in);

    if (yami_config_save(&cfg) != ESP_OK) {
        return web_set_error_resp(out_resp, 500, "save_failed", "保存配置到 NVS 失败");
    }

    esp_err_t apply_err = ESP_OK;
    if (s_apply_mode_cb) {
        apply_err = s_apply_mode_cb();
    }

    char eff_backend[128] = {0};
    yami_active_mode_t active = yami_config_resolve_mode(
        &cfg, s_compile_backend_url, eff_backend, sizeof(eff_backend)
    );

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddBoolToObject(res, "saved", true);
    cJSON_AddBoolToObject(res, "mode_applied", apply_err == ESP_OK);
    cJSON_AddStringToObject(res, "mode_pref", mode_pref_to_str(cfg.mode));
    cJSON_AddStringToObject(res, "active_mode", active_mode_to_str(active));
    cJSON_AddStringToObject(res, "effective_backend_url", eff_backend);
    cJSON_AddBoolToObject(res, "backend_cleared", cfg.backend_cleared);
    cJSON_AddStringToObject(res, "message", "配置已保存并生效");
    return web_set_cjson_resp(out_resp, 200, res);
}

esp_err_t yami_web_handle_students(const char *method, const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    if (strcmp(method, "GET") == 0) {
        char *json = yami_local_export_students_json();
        if (!json) {
            return web_set_error_resp(out_resp, 500, "engine_not_ready", "本地引擎未就绪");
        }
        return web_set_json_buf(out_resp, 200, json);
    }
    if (strcmp(method, "POST") == 0) {
        cJSON *in = parse_json_body(body, body_len, false);
        if (!in) {
            return web_set_error_resp(out_resp, 400, "invalid_json", "请求 JSON 无效");
        }
        const cJSON *act = cJSON_GetObjectItemCaseSensitive(in, "action");
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(in, "type");
        const char *kind = cJSON_IsString(type) ? type->valuestring :
                           (cJSON_IsString(act) ? act->valuestring : NULL);
        const cJSON *sw_item = cJSON_GetObjectItemCaseSensitive(in, "switch_slot");
        if (kind && (strcmp(kind, "switch") == 0 || strcmp(kind, "switch_student") == 0)) {
            cJSON_DeleteItemFromObjectCaseSensitive(in, "type");
            cJSON_AddStringToObject(in, "type", "switch_student");
        } else if (cJSON_IsNumber(sw_item)) {
            int sw = sw_item->valueint;
            cJSON_DeleteItemFromObjectCaseSensitive(in, "type");
            cJSON_AddStringToObject(in, "type", "switch_student");
            cJSON_AddNumberToObject(in, "slot", sw);
        } else {
            cJSON_DeleteItemFromObjectCaseSensitive(in, "type");
            cJSON_AddStringToObject(in, "type", "update_student");
        }
        return exec_action_and_respond(in, out_resp);
    }
    return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
}

esp_err_t yami_web_handle_assignments(const char *method, const char *subpath, int slot,
                                      const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    if (strcmp(method, "GET") == 0) {
        char *json = yami_local_export_assignments_json(slot);
        if (!json) {
            return web_set_error_resp(out_resp, 404, "not_found", "未找到对应学生作业");
        }
        return web_set_json_buf(out_resp, 200, json);
    }
    if (strcmp(method, "DELETE") == 0) {
        cJSON *act = cJSON_CreateObject();
        if (!act) {
            return ESP_ERR_NO_MEM;
        }
        cJSON_AddStringToObject(act, "type", "clear_assignments");
        return exec_action_and_respond(act, out_resp);
    }
    if (strcmp(method, "POST") == 0) {
        /* Check /<id>/complete */
        if (subpath && subpath[0] == '/') {
            const char *p = subpath + 1;
            const char *slash = strchr(p, '/');
            if (slash && strcmp(slash, "/complete") == 0 && slash > p) {
                char asg_id[64];
                size_t id_len = (size_t)(slash - p);
                if (id_len >= sizeof(asg_id)) {
                    id_len = sizeof(asg_id) - 1U;
                }
                memcpy(asg_id, p, id_len);
                asg_id[id_len] = '\0';

                cJSON *act = cJSON_CreateObject();
                if (!act) {
                    return ESP_ERR_NO_MEM;
                }
                cJSON_AddStringToObject(act, "type", "mark_assignment_completed");
                cJSON_AddStringToObject(act, "assignment_id", asg_id);
                return exec_action_and_respond(act, out_resp);
            }
            return web_set_error_resp(out_resp, 404, "not_found", "未知的作业子路径");
        }

        cJSON *in = parse_json_body(body, body_len, false);
        if (!in) {
            return web_set_error_resp(out_resp, 400, "invalid_json", "请求 JSON 无效");
        }
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(in, "type");
        const cJSON *act = cJSON_GetObjectItemCaseSensitive(in, "action");
        if (!cJSON_IsString(type) || !type->valuestring[0]) {
            const char *atype = (cJSON_IsString(act) && act->valuestring[0]) ?
                                act->valuestring : "add_assignment";
            cJSON_AddStringToObject(in, "type", atype);
        }
        return exec_action_and_respond(in, out_resp);
    }
    return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
}

esp_err_t yami_web_handle_dictations(const char *method, int slot,
                                     const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    if (strcmp(method, "GET") == 0) {
        char *json = yami_local_export_dictations_json(slot);
        if (!json) {
            return web_set_error_resp(out_resp, 404, "not_found", "未找到对应学生听写数据");
        }
        return web_set_json_buf(out_resp, 200, json);
    }
    if (strcmp(method, "POST") == 0) {
        cJSON *in = parse_json_body(body, body_len, false);
        if (!in) {
            return web_set_error_resp(out_resp, 400, "invalid_json", "请求 JSON 无效");
        }
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(in, "type");
        const cJSON *act = cJSON_GetObjectItemCaseSensitive(in, "action");
        if (!cJSON_IsString(type) || !type->valuestring[0]) {
            if (cJSON_IsString(act) && act->valuestring[0]) {
                const char *a = act->valuestring;
                if (strcmp(a, "control") == 0) {
                    cJSON_AddStringToObject(in, "type", "control_dictation");
                } else if (strcmp(a, "complete") == 0) {
                    cJSON_AddStringToObject(in, "type", "complete_dictation");
                } else if (strcmp(a, "start") == 0) {
                    cJSON_AddStringToObject(in, "type", "start_dictation");
                } else {
                    cJSON_AddStringToObject(in, "type", a);
                }
            } else if (cJSON_GetObjectItemCaseSensitive(in, "command") != NULL &&
                       cJSON_GetObjectItemCaseSensitive(in, "words") == NULL &&
                       cJSON_GetObjectItemCaseSensitive(in, "utterance") == NULL) {
                cJSON_AddStringToObject(in, "type", "control_dictation");
            } else {
                cJSON_AddStringToObject(in, "type", "start_dictation");
            }
        }
        /* Allow string "words": "a, b, c" by copying into "utterance" if words is a string */
        const cJSON *w = cJSON_GetObjectItemCaseSensitive(in, "words");
        if (cJSON_IsString(w) && w->valuestring &&
            cJSON_GetObjectItemCaseSensitive(in, "utterance") == NULL) {
            cJSON_AddStringToObject(in, "utterance", w->valuestring);
        }
        return exec_action_and_respond(in, out_resp);
    }
    return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
}

esp_err_t yami_web_handle_routines(const char *method, const char *subpath,
                                   const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    if (strcmp(method, "GET") == 0) {
        char *json = yami_local_export_routines_json();
        if (!json) {
            return web_set_error_resp(out_resp, 500, "engine_not_ready", "本地引擎未就绪");
        }
        return web_set_json_buf(out_resp, 200, json);
    }
    if (strcmp(method, "DELETE") == 0) {
        if (!subpath || subpath[0] != '/' || subpath[1] == '\0') {
            return web_set_error_resp(out_resp, 400, "missing_id", "缺少提醒 ID");
        }
        cJSON *act = cJSON_CreateObject();
        if (!act) {
            return ESP_ERR_NO_MEM;
        }
        cJSON_AddStringToObject(act, "type", "delete_routine");
        cJSON_AddStringToObject(act, "id", subpath + 1);
        return exec_action_and_respond(act, out_resp);
    }
    if (strcmp(method, "POST") == 0) {
        cJSON *in = parse_json_body(body, body_len, false);
        if (!in) {
            return web_set_error_resp(out_resp, 400, "invalid_json", "请求 JSON 无效");
        }
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(in, "type");
        const cJSON *act = cJSON_GetObjectItemCaseSensitive(in, "action");
        if (!cJSON_IsString(type) || !type->valuestring[0]) {
            const char *atype = (cJSON_IsString(act) && act->valuestring[0]) ?
                                act->valuestring : "create_routine";
            cJSON_AddStringToObject(in, "type", atype);
        }
        return exec_action_and_respond(in, out_resp);
    }
    return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
}

esp_err_t yami_web_handle_pet(const char *method, int slot,
                              const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    if (strcmp(method, "GET") == 0) {
        char *json = yami_local_export_pet_json(slot);
        if (!json) {
            return web_set_error_resp(out_resp, 404, "not_found", "未找到对应宠物档案");
        }
        return web_set_json_buf(out_resp, 200, json);
    }
    if (strcmp(method, "POST") == 0) {
        cJSON *in = parse_json_body(body, body_len, false);
        if (!in) {
            return web_set_error_resp(out_resp, 400, "invalid_json", "请求 JSON 无效");
        }
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(in, "type");
        const cJSON *act = cJSON_GetObjectItemCaseSensitive(in, "action");
        if (!cJSON_IsString(type) || !type->valuestring[0]) {
            const char *a = (cJSON_IsString(act) && act->valuestring[0]) ? act->valuestring : "play";
            const char *mapped = a;
            if (strcmp(a, "feed") == 0) mapped = "feed_pet";
            else if (strcmp(a, "play") == 0) mapped = "play_with_pet";
            else if (strcmp(a, "upgrade") == 0) mapped = "upgrade_pet_habitat";
            else if (strcmp(a, "recall") == 0) mapped = "recall_pet";
            else if (strcmp(a, "adopt") == 0) mapped = "adopt_pet";
            cJSON_AddStringToObject(in, "type", mapped);
        }
        return exec_action_and_respond(in, out_resp);
    }
    return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
}

esp_err_t yami_web_handle_backup(const char *method, const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    if (strcmp(method, "GET") == 0) {
        char *bundle = yami_local_export_migration_v1();
        if (!bundle) {
            return web_set_error_resp(out_resp, 500, "export_failed", "导出家庭数据包失败");
        }
        return web_set_json_buf(out_resp, 200, bundle);
    }
    if (strcmp(method, "POST") == 0) {
        if (!body || body_len == 0U) {
            return web_set_error_resp(out_resp, 400, "empty_body", "请提供 migration v1 JSON 数据");
        }
        char *buf = (char *)web_alloc(body_len + 1U);
        if (!buf) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(buf, body, body_len);
        buf[body_len] = '\0';

        esp_err_t err = yami_local_import_migration_v1(buf);
        free(buf);
        if (err != ESP_OK) {
            return web_set_error_resp(out_resp, 400, "import_failed",
                                      "导入失败，请确认 JSON 符合 schema_version: 1");
        }

        cJSON *res = cJSON_CreateObject();
        if (!res) {
            return ESP_ERR_NO_MEM;
        }
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "message", "家庭数据导入成功");
        return web_set_cjson_resp(out_resp, 200, res);
    }
    return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
}

esp_err_t yami_web_handle_test(const char *body, size_t body_len, yami_web_response_t *out_resp)
{
    cJSON *in = parse_json_body(body, body_len, true);
    if (!in) {
        return web_set_error_resp(out_resp, 400, "invalid_json", "请求 JSON 无效");
    }
    const cJSON *titem = cJSON_GetObjectItemCaseSensitive(in, "target");
    if (!cJSON_IsString(titem) || !titem->valuestring[0]) {
        cJSON_Delete(in);
        return web_set_error_resp(out_resp, 400, "missing_target", "缺少测试目标 target (llm/tencent/dingtalk)");
    }

    char target[24];
    web_copy_str(target, sizeof(target), titem->valuestring);

    yami_config_t test_cfg;
    yami_config_load(&test_cfg, s_compile_backend_url);

    /* Overlay unsaved non-masked fields if provided in test payload */
    apply_str_if_present(in, "llm_base_url", test_cfg.llm_base_url, sizeof(test_cfg.llm_base_url));
    apply_secret_if_present(in, "llm_api_key", test_cfg.llm_api_key, sizeof(test_cfg.llm_api_key));
    apply_str_if_present(in, "llm_model", test_cfg.llm_model, sizeof(test_cfg.llm_model));
    apply_secret_if_present(in, "tc_secret_id", test_cfg.tc_secret_id, sizeof(test_cfg.tc_secret_id));
    apply_secret_if_present(in, "tc_secret_key", test_cfg.tc_secret_key, sizeof(test_cfg.tc_secret_key));
    apply_str_if_present(in, "tc_app_id", test_cfg.tc_app_id, sizeof(test_cfg.tc_app_id));
    const cJSON *vt = cJSON_GetObjectItemCaseSensitive(in, "tc_voice_type");
    if (cJSON_IsNumber(vt) && vt->valueint > 0) {
        test_cfg.tc_voice_type = vt->valueint;
    }
    apply_str_if_present(in, "dt_client_id", test_cfg.dt_client_id, sizeof(test_cfg.dt_client_id));
    apply_secret_if_present(in, "dt_client_secret", test_cfg.dt_client_secret, sizeof(test_cfg.dt_client_secret));
    cJSON_Delete(in);

    char msg[192] = {0};
    esp_err_t err = ESP_FAIL;

    if (strcmp(target, "llm") == 0) {
#ifdef YAMI_HOST_TEST
        if (s_host_hooks_active && s_host_hooks.test_llm) {
            err = s_host_hooks.test_llm(&test_cfg, msg, sizeof(msg), s_host_hooks.ctx);
        } else {
            web_copy_str(msg, sizeof(msg), "host mock unset");
            err = ESP_ERR_INVALID_STATE;
        }
#else
        err = yami_cloud_ai_test_connection(&test_cfg, msg, sizeof(msg));
#endif
    } else if (strcmp(target, "tencent") == 0) {
#ifdef YAMI_HOST_TEST
        if (s_host_hooks_active && s_host_hooks.test_tencent) {
            err = s_host_hooks.test_tencent(&test_cfg, msg, sizeof(msg), s_host_hooks.ctx);
        } else {
            web_copy_str(msg, sizeof(msg), "host mock unset");
            err = ESP_ERR_INVALID_STATE;
        }
#else
        if (!yami_time_is_synced()) {
            web_copy_str(msg, sizeof(msg), "系统时间未同步 (SNTP)，请先确保设备联网");
            err = ESP_ERR_INVALID_STATE;
        } else {
            tc_test_ctx_t tctx = {0};
            int http_status = 0;
            err = yami_tc_tts_play(&test_cfg, "你好", tc_test_write_pcm, NULL, &tctx, &http_status);
            if (err == ESP_OK && tctx.pcm_bytes > 0U) {
                snprintf(msg, sizeof(msg), "腾讯云语音合成测试成功 (%u 字节)", (unsigned)tctx.pcm_bytes);
            } else {
                if (err == ESP_OK) {
                    err = ESP_FAIL;
                }
                snprintf(msg, sizeof(msg), "腾讯云语音合成测试失败 (HTTP %d, err=%d)", http_status, (int)err);
            }
        }
#endif
    } else if (strcmp(target, "dingtalk") == 0) {
#ifdef YAMI_HOST_TEST
        if (s_host_hooks_active && s_host_hooks.test_dingtalk) {
            err = s_host_hooks.test_dingtalk(test_cfg.dt_client_id, test_cfg.dt_client_secret,
                                             msg, sizeof(msg), s_host_hooks.ctx);
        } else {
            web_copy_str(msg, sizeof(msg), "host mock unset");
            err = ESP_ERR_INVALID_STATE;
        }
#else
        err = yami_dingtalk_test_token(test_cfg.dt_client_id, test_cfg.dt_client_secret, msg, sizeof(msg));
#endif
    } else {
        return web_set_error_resp(out_resp, 400, "unknown_target", "未知测试目标，仅支持 llm/tencent/dingtalk");
    }

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(res, "ok", err == ESP_OK);
    cJSON_AddStringToObject(res, "target", target);
    cJSON_AddStringToObject(res, "message", msg[0] ? msg : (err == ESP_OK ? "连接成功" : "测试失败"));
    return web_set_cjson_resp(out_resp, 200, res);
}

/* ==================== Central REST Dispatcher ==================== */

static int parse_slot_query(const char *query)
{
    if (!query || !query[0]) {
        return -1;
    }
    const char *cur = query;
    while (cur && *cur) {
        if (strncmp(cur, "slot=", 5) == 0 && isdigit((unsigned char)cur[5])) {
            return atoi(cur + 5);
        }
        const char *amp = strchr(cur, '&');
        cur = amp ? (amp + 1) : NULL;
    }
    return -1;
}

esp_err_t yami_web_handle_api_request(
    const char *method,
    const char *uri,
    const char *hdr_pin,
    const char *body,
    size_t body_len,
    yami_web_response_t *out_resp
)
{
    if (!method || !uri || !out_resp) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_resp, 0, sizeof(*out_resp));

    if (strcmp(method, "OPTIONS") == 0) {
        return web_set_json_buf(out_resp, 200, web_strdup_psram("{}"));
    }

    /* Split path and query string */
    char path[256];
    const char *qmark = strchr(uri, '?');
    const char *query = qmark ? (qmark + 1) : "";
    size_t path_len = qmark ? (size_t)(qmark - uri) : strlen(uri);
    if (path_len >= sizeof(path)) {
        path_len = sizeof(path) - 1U;
    }
    memcpy(path, uri, path_len);
    path[path_len] = '\0';

    /* Public status route */
    if (strcmp(path, "/api/status") == 0) {
        if (strcmp(method, "GET") != 0) {
            return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
        }
        return yami_web_handle_status(out_resp);
    }

    /* PIN enforcement for all other /api/... routes */
    yami_config_t cfg;
    yami_config_load(&cfg, s_compile_backend_url);
    if (!yami_web_check_pin(&cfg, hdr_pin)) {
        return web_set_error_resp(out_resp, 401, "pin_required", "请输入正确的管理 PIN (X-Yami-Pin)");
    }

    int slot = parse_slot_query(query);

    if (strcmp(path, "/api/config") == 0) {
        if (strcmp(method, "GET") == 0) {
            return yami_web_handle_get_config(out_resp);
        }
        if (strcmp(method, "POST") == 0) {
            return yami_web_handle_post_config(body, body_len, out_resp);
        }
        return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
    }

    if (strcmp(path, "/api/students") == 0) {
        return yami_web_handle_students(method, body, body_len, out_resp);
    }

    if (strcmp(path, "/api/assignments") == 0 || strncmp(path, "/api/assignments/", 17) == 0) {
        const char *sub = path + 16; /* "" or "/<id>/complete" */
        return yami_web_handle_assignments(method, sub, slot, body, body_len, out_resp);
    }

    if (strcmp(path, "/api/dictations") == 0) {
        return yami_web_handle_dictations(method, slot, body, body_len, out_resp);
    }

    if (strcmp(path, "/api/routines") == 0 || strncmp(path, "/api/routines/", 14) == 0) {
        const char *sub = path + 13; /* "" or "/<id>" */
        return yami_web_handle_routines(method, sub, body, body_len, out_resp);
    }

    if (strcmp(path, "/api/pet") == 0) {
        return yami_web_handle_pet(method, slot, body, body_len, out_resp);
    }

    if (strcmp(path, "/api/backup") == 0) {
        return yami_web_handle_backup(method, body, body_len, out_resp);
    }

    if (strcmp(path, "/api/test") == 0) {
        if (strcmp(method, "POST") != 0) {
            return web_set_error_resp(out_resp, 405, "method_not_allowed", "不支持的 HTTP 方法");
        }
        return yami_web_handle_test(body, body_len, out_resp);
    }

    return web_set_error_resp(out_resp, 404, "not_found", "未找到 API 路径");
}

/* ==================== ESP-IDF HTTP Server & mDNS ==================== */

#ifndef YAMI_HOST_TEST

static const char *http_status_str(int code)
{
    switch (code) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 401: return "401 Unauthorized";
    case 404: return "404 Not Found";
    case 405: return "405 Method Not Allowed";
    case 413: return "413 Payload Too Large";
    default:  return "500 Internal Server Error";
    }
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    const ssize_t gz_len = (ssize_t)(web_ui_html_gz_end - web_ui_html_gz_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)web_ui_html_gz_start, gz_len);
}

static esp_err_t api_httpd_handler(httpd_req_t *req)
{
    const char *method_str = "GET";
    switch (req->method) {
    case HTTP_GET:     method_str = "GET"; break;
    case HTTP_POST:    method_str = "POST"; break;
    case HTTP_DELETE:  method_str = "DELETE"; break;
    case HTTP_OPTIONS: method_str = "OPTIONS"; break;
    default:           method_str = "UNKNOWN"; break;
    }

    if (req->content_len > YAMI_WEB_MAX_REQ_BODY) {
        httpd_resp_set_hdr(req, "Connection", "close");
        yami_web_response_t err_resp = {0};
        if (web_set_error_resp(&err_resp, 413, "payload_too_large", "请求体过大") == ESP_OK) {
            httpd_resp_set_status(req, http_status_str(413));
            httpd_resp_set_type(req, err_resp.content_type);
            httpd_resp_send(req, err_resp.body, (ssize_t)err_resp.body_len);
            yami_web_response_free(&err_resp);
        } else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Payload too large");
        }
        return ESP_OK;
    }

    char pin_buf[24] = {0};
    size_t pin_len = httpd_req_get_hdr_value_len(req, "X-Yami-Pin");
    if (pin_len > 0U && pin_len < sizeof(pin_buf)) {
        if (httpd_req_get_hdr_value_str(req, "X-Yami-Pin", pin_buf, sizeof(pin_buf)) != ESP_OK) {
            pin_buf[0] = '\0';
        }
    }

    char *body = NULL;
    size_t body_len = 0U;
    if (req->content_len > 0) {
        body = (char *)web_alloc((size_t)req->content_len + 1U);
        if (!body) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
            return ESP_ERR_NO_MEM;
        }
        size_t total = 0U;
        int timeouts = 0;
        while (total < (size_t)req->content_len) {
            int r = httpd_req_recv(req, body + total, (size_t)req->content_len - total);
            if (r <= 0) {
                if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 5) {
                    continue;
                }
                free(body);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete body");
                return ESP_FAIL;
            }
            timeouts = 0;
            total += (size_t)r;
        }
        body[total] = '\0';
        body_len = total;
    }

    yami_web_response_t resp = {0};
    esp_err_t err = yami_web_handle_api_request(method_str, req->uri, pin_buf, body, body_len, &resp);
    free(body);

    if (err != ESP_OK || !resp.body) {
        yami_web_response_free(&resp);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Internal error");
        return ESP_FAIL;
    }

    httpd_resp_set_status(req, http_status_str(resp.status_code));
    httpd_resp_set_type(req, resp.content_type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t send_err = httpd_resp_send(req, resp.body, (ssize_t)resp.body_len);
    yami_web_response_free(&resp);
    return send_err;
}

esp_err_t yami_web_start(void)
{
    if (!s_mdns_started) {
        esp_err_t merr = mdns_init();
        if (merr == ESP_OK || merr == ESP_ERR_INVALID_STATE) {
            (void)mdns_hostname_set("yami-device");
            (void)mdns_instance_name_set("Yami Learning Companion");
            (void)mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
            s_mdns_started = (merr == ESP_OK);
            ESP_LOGI(TAG, "mDNS registered: http://yami-device.local/");
        } else {
            ESP_LOGW(TAG, "mdns_init failed: 0x%x", merr);
        }
    }

    if (s_httpd) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    config.stack_size = 8192;
    config.max_uri_handlers = 8;
    config.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_httpd, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: 0x%x", err);
        return err;
    }

    const httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t api_get_uri = {
        .uri = "/api/*",
        .method = HTTP_GET,
        .handler = api_httpd_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t api_post_uri = {
        .uri = "/api/*",
        .method = HTTP_POST,
        .handler = api_httpd_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t api_del_uri = {
        .uri = "/api/*",
        .method = HTTP_DELETE,
        .handler = api_httpd_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t api_opt_uri = {
        .uri = "/api/*",
        .method = HTTP_OPTIONS,
        .handler = api_httpd_handler,
        .user_ctx = NULL,
    };

    httpd_register_uri_handler(s_httpd, &root_uri);
    httpd_register_uri_handler(s_httpd, &api_get_uri);
    httpd_register_uri_handler(s_httpd, &api_post_uri);
    httpd_register_uri_handler(s_httpd, &api_del_uri);
    httpd_register_uri_handler(s_httpd, &api_opt_uri);

    ESP_LOGI(TAG, "LAN Web Server started on port 80");
    return ESP_OK;
}

void yami_web_stop(void)
{
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    if (s_mdns_started) {
        mdns_free();
        s_mdns_started = false;
    }
}

#else

esp_err_t yami_web_start(void)
{
    return ESP_OK;
}

void yami_web_stop(void)
{
}

#endif
