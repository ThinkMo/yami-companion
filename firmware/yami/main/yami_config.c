// SPDX-License-Identifier: Apache-2.0
#include "yami_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef YAMI_HOST_TEST
#include "yami_nvs.h"
#endif

#define YAMI_DEFAULT_LLM_BASE_URL     "https://api.hunyuan.cloud.tencent.com/v1"
#define YAMI_DEFAULT_LLM_MODEL        "hunyuan-turbos-latest"
#define YAMI_DEFAULT_LLM_VISION_MODEL "hunyuan-turbos-vision"
#define YAMI_DEFAULT_TC_VOICE_TYPE    101001

#ifdef YAMI_HOST_TEST
#define HOST_CFG_MAX_ENTRIES 64
typedef struct {
    bool used;
    char key[16];
    char val[256];
} host_cfg_entry_t;

static host_cfg_entry_t s_host_nvs[HOST_CFG_MAX_ENTRIES];

void yami_config_host_nvs_reset(void)
{
    memset(s_host_nvs, 0, sizeof(s_host_nvs));
}

static bool cfg_nvs_load_str(const char *key, char *out, size_t cap)
{
    if (!key || !out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    for (size_t i = 0; i < HOST_CFG_MAX_ENTRIES; i++) {
        if (s_host_nvs[i].used && strcmp(s_host_nvs[i].key, key) == 0) {
            snprintf(out, cap, "%s", s_host_nvs[i].val);
            return out[0] != '\0';
        }
    }
    return false;
}

static bool cfg_nvs_save_str(const char *key, const char *val)
{
    if (!key || !val || val[0] == '\0') {
        return false;
    }
    int free_idx = -1;
    for (int i = 0; i < HOST_CFG_MAX_ENTRIES; i++) {
        if (s_host_nvs[i].used && strcmp(s_host_nvs[i].key, key) == 0) {
            snprintf(s_host_nvs[i].val, sizeof(s_host_nvs[i].val), "%s", val);
            return true;
        }
        if (!s_host_nvs[i].used && free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0) {
        return false;
    }
    s_host_nvs[free_idx].used = true;
    snprintf(s_host_nvs[free_idx].key, sizeof(s_host_nvs[free_idx].key), "%s", key);
    snprintf(s_host_nvs[free_idx].val, sizeof(s_host_nvs[free_idx].val), "%s", val);
    return true;
}

static bool cfg_nvs_erase_key(const char *key)
{
    if (!key) {
        return false;
    }
    for (size_t i = 0; i < HOST_CFG_MAX_ENTRIES; i++) {
        if (s_host_nvs[i].used && strcmp(s_host_nvs[i].key, key) == 0) {
            s_host_nvs[i].used = false;
            s_host_nvs[i].key[0] = '\0';
            s_host_nvs[i].val[0] = '\0';
        }
    }
    return true;
}
#else
static bool cfg_nvs_load_str(const char *key, char *out, size_t cap)
{
    return yami_nvs_load_str(key, out, cap);
}

static bool cfg_nvs_save_str(const char *key, const char *val)
{
    return yami_nvs_save_str(key, val);
}

static bool cfg_nvs_erase_key(const char *key)
{
    return yami_nvs_erase_key(key);
}
#endif

typedef struct {
    const char *nvs_key;
    size_t offset;
    size_t cap;
    bool is_secret;
} cfg_str_field_t;

static const cfg_str_field_t s_str_fields[] = {
    {"llm_base_url",  offsetof(yami_config_t, llm_base_url),     sizeof(((yami_config_t *)0)->llm_base_url),     false},
    {"llm_api_key",   offsetof(yami_config_t, llm_api_key),      sizeof(((yami_config_t *)0)->llm_api_key),      true},
    {"llm_model",     offsetof(yami_config_t, llm_model),        sizeof(((yami_config_t *)0)->llm_model),        false},
    {"llm_vis_model", offsetof(yami_config_t, llm_vision_model), sizeof(((yami_config_t *)0)->llm_vision_model), false},
    {"tc_secret_id",  offsetof(yami_config_t, tc_secret_id),     sizeof(((yami_config_t *)0)->tc_secret_id),     true},
    {"tc_secret_key", offsetof(yami_config_t, tc_secret_key),    sizeof(((yami_config_t *)0)->tc_secret_key),    true},
    {"tc_app_id",     offsetof(yami_config_t, tc_app_id),        sizeof(((yami_config_t *)0)->tc_app_id),        false},
    {"dt_client_id",  offsetof(yami_config_t, dt_client_id),     sizeof(((yami_config_t *)0)->dt_client_id),     false},
    {"dt_cli_secret", offsetof(yami_config_t, dt_client_secret), sizeof(((yami_config_t *)0)->dt_client_secret), true},
    {"dt_guardians",  offsetof(yami_config_t, dt_guardian_ids),  sizeof(((yami_config_t *)0)->dt_guardian_ids),  false},
    {"rt_ws_url",     offsetof(yami_config_t, rt_ws_url),        sizeof(((yami_config_t *)0)->rt_ws_url),        false},
    {"rt_api_key",    offsetof(yami_config_t, rt_api_key),       sizeof(((yami_config_t *)0)->rt_api_key),       true},
    {"rt_model",      offsetof(yami_config_t, rt_model),         sizeof(((yami_config_t *)0)->rt_model),         false},
    {"web_pin",       offsetof(yami_config_t, web_pin),          sizeof(((yami_config_t *)0)->web_pin),          true},
};

static bool is_placeholder_backend(const char *url)
{
    if (!url || url[0] == '\0') {
        return true;
    }
    return strstr(url, "yami.local") != NULL;
}

static bool is_masked_secret(const char *s)
{
    return s != NULL && strncmp(s, "****", 4) == 0;
}

static bool load_bool_key(const char *key, bool def_val)
{
    char buf[8];
    if (!cfg_nvs_load_str(key, buf, sizeof(buf))) {
        return def_val;
    }
    return strcmp(buf, "1") == 0;
}

static bool save_bool_key(const char *key, bool val)
{
    return cfg_nvs_save_str(key, val ? "1" : "0");
}

void yami_config_init_defaults(yami_config_t *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = YAMI_MODE_AUTO;
    cfg->backend_cleared = false;
    snprintf(cfg->llm_base_url, sizeof(cfg->llm_base_url), "%s", YAMI_DEFAULT_LLM_BASE_URL);
    snprintf(cfg->llm_model, sizeof(cfg->llm_model), "%s", YAMI_DEFAULT_LLM_MODEL);
    snprintf(cfg->llm_vision_model, sizeof(cfg->llm_vision_model), "%s", YAMI_DEFAULT_LLM_VISION_MODEL);
    cfg->tc_voice_type = YAMI_DEFAULT_TC_VOICE_TYPE;
}

void yami_config_load(yami_config_t *cfg, const char *compile_backend_url)
{
    if (!cfg) {
        return;
    }
    yami_config_init_defaults(cfg);

    char buf[32];
    if (cfg_nvs_load_str("mode", buf, sizeof(buf))) {
        int m = atoi(buf);
        if (m >= YAMI_MODE_AUTO && m <= YAMI_MODE_STANDALONE) {
            cfg->mode = (yami_mode_pref_t)m;
        }
    }

    cfg->backend_cleared = load_bool_key("backend_clr", false);
    if (!cfg_nvs_load_str("backend_url", cfg->backend_url, sizeof(cfg->backend_url))) {
        if (!cfg->backend_cleared && !is_placeholder_backend(compile_backend_url)) {
            snprintf(cfg->backend_url, sizeof(cfg->backend_url), "%s", compile_backend_url);
        }
    }

    for (size_t i = 0; i < sizeof(s_str_fields) / sizeof(s_str_fields[0]); i++) {
        char *dst = (char *)cfg + s_str_fields[i].offset;
        char tmp[256];
        if (cfg_nvs_load_str(s_str_fields[i].nvs_key, tmp, sizeof(tmp))) {
            snprintf(dst, s_str_fields[i].cap, "%.*s", (int)(s_str_fields[i].cap - 1), tmp);
        }
    }

    if (cfg_nvs_load_str("tc_voice_type", buf, sizeof(buf))) {
        int vt = atoi(buf);
        if (vt > 0) {
            cfg->tc_voice_type = vt;
        }
    }

    cfg->dt_enabled = load_bool_key("dt_enabled", false);
    cfg->fallback_cloud = load_bool_key("fallback_cld", false);
    cfg->desk_chk_ok = load_bool_key("desk_chk_ok", false);
}

esp_err_t yami_config_save(const yami_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }

    bool ok = true;
    int m = (int)cfg->mode;
    if (m < YAMI_MODE_AUTO || m > YAMI_MODE_STANDALONE) {
        m = YAMI_MODE_AUTO;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", m);
    ok &= cfg_nvs_save_str("mode", buf);

    if (cfg->backend_url[0] == '\0') {
        ok &= cfg_nvs_erase_key("backend_url");
        ok &= save_bool_key("backend_clr", true);
    } else {
        ok &= cfg_nvs_save_str("backend_url", cfg->backend_url);
        ok &= save_bool_key("backend_clr", cfg->backend_cleared);
    }

    for (size_t i = 0; i < sizeof(s_str_fields) / sizeof(s_str_fields[0]); i++) {
        const char *val = (const char *)cfg + s_str_fields[i].offset;
        if (s_str_fields[i].is_secret && is_masked_secret(val)) {
            continue;
        }
        if (val[0] == '\0') {
            ok &= cfg_nvs_erase_key(s_str_fields[i].nvs_key);
        } else {
            ok &= cfg_nvs_save_str(s_str_fields[i].nvs_key, val);
        }
    }

    if (cfg->tc_voice_type > 0) {
        snprintf(buf, sizeof(buf), "%d", cfg->tc_voice_type);
        ok &= cfg_nvs_save_str("tc_voice_type", buf);
    } else {
        ok &= cfg_nvs_erase_key("tc_voice_type");
    }

    ok &= save_bool_key("dt_enabled", cfg->dt_enabled);
    ok &= save_bool_key("fallback_cld", cfg->fallback_cloud);
    ok &= save_bool_key("desk_chk_ok", cfg->desk_chk_ok);

    return ok ? ESP_OK : ESP_FAIL;
}

yami_active_mode_t yami_config_resolve_mode(
    const yami_config_t *cfg,
    const char *compile_backend_url,
    char *out_eff_backend,
    size_t cap
)
{
    if (out_eff_backend && cap > 0) {
        out_eff_backend[0] = '\0';
    }
    if (!cfg || cfg->mode == YAMI_MODE_STANDALONE) {
        return YAMI_ACTIVE_STANDALONE;
    }

    const char *cand = "";
    if (cfg->backend_url[0] != '\0') {
        cand = cfg->backend_url;
    } else if (!cfg->backend_cleared && compile_backend_url && compile_backend_url[0] != '\0') {
        cand = compile_backend_url;
    }

    if (cfg->mode == YAMI_MODE_SERVER) {
        if (out_eff_backend && cap > 0) {
            snprintf(out_eff_backend, cap, "%s", cand);
        }
        return YAMI_ACTIVE_SERVER;
    }

    /* YAMI_MODE_AUTO */
    if (!is_placeholder_backend(cand)) {
        if (out_eff_backend && cap > 0) {
            snprintf(out_eff_backend, cap, "%s", cand);
        }
        return YAMI_ACTIVE_SERVER;
    }
    return YAMI_ACTIVE_STANDALONE;
}

void yami_config_mask_secret(const char *raw, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    if (!raw || raw[0] == '\0') {
        out[0] = '\0';
        return;
    }
    size_t len = strlen(raw);
    if (len <= 4) {
        snprintf(out, cap, "****");
    } else {
        snprintf(out, cap, "****%s", raw + (len - 4));
    }
}
