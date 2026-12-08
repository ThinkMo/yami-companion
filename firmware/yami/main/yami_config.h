// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef YAMI_HOST_TEST
#ifndef YAMI_ESP_ERR_T_DEFINED
#define YAMI_ESP_ERR_T_DEFINED
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NOT_FOUND 0x105
#endif
#else
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    YAMI_MODE_AUTO = 0,
    YAMI_MODE_SERVER = 1,
    YAMI_MODE_STANDALONE = 2,
} yami_mode_pref_t;

typedef enum {
    YAMI_ACTIVE_SERVER = 0,
    YAMI_ACTIVE_STANDALONE = 1,
} yami_active_mode_t;

typedef struct {
    yami_mode_pref_t mode;
    char backend_url[128];
    bool backend_cleared;
    char llm_base_url[160];
    char llm_api_key[160];
    char llm_model[64];
    char llm_vision_model[64];
    char tc_secret_id[96];
    char tc_secret_key[96];
    char tc_app_id[32];
    int tc_voice_type;
    char dt_client_id[64];
    char dt_client_secret[96];
    char dt_guardian_ids[256];
    bool dt_enabled;
    char rt_ws_url[160];
    char rt_api_key[160];
    char rt_model[64];
    bool fallback_cloud;
    char web_pin[12];
    bool desk_chk_ok;
} yami_config_t;

/** Initialize cfg with compile-time defaults (Tencent Hunyuan + AUTO mode). */
void yami_config_init_defaults(yami_config_t *cfg);

/** Load configuration from NVS, overlaying defaults and compile-time backend URL. */
void yami_config_load(yami_config_t *cfg, const char *compile_backend_url);

/** Persist configuration to NVS; masked secrets ("****...") remain unchanged. */
esp_err_t yami_config_save(const yami_config_t *cfg);

/** Resolve effective runtime mode (SERVER vs STANDALONE) and effective backend URL. */
yami_active_mode_t yami_config_resolve_mode(
    const yami_config_t *cfg,
    const char *compile_backend_url,
    char *out_eff_backend,
    size_t cap
);

/** Mask a secret string for UI/API display ("sk-abcdef1234" -> "****1234"). */
void yami_config_mask_secret(const char *raw, char *out, size_t cap);

#ifdef YAMI_HOST_TEST
/** Reset the in-memory host NVS stub (for isolated unit tests). */
void yami_config_host_nvs_reset(void);
#endif

#ifdef __cplusplus
}
#endif
