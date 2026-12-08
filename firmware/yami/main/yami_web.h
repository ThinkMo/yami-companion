// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "yami_config.h"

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
#ifndef ESP_ERR_INVALID_STATE
#define ESP_ERR_INVALID_STATE 0x103
#endif
#else
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int status_code;
    char content_type[64];
    char *body;
    size_t body_len;
} yami_web_response_t;

typedef esp_err_t (*yami_web_apply_mode_cb_t)(void);

/** Start embedded HTTP server (port 80, max_open_sockets=4, lru_purge_enable=true) and mDNS (yami-device.local). */
esp_err_t yami_web_start(void);

/** Stop embedded HTTP server and mDNS cleanly. */
void yami_web_stop(void);

/** Register runtime mode hot-switch callback invoked after POST /api/config saves changes. */
void yami_web_set_apply_mode_cb(yami_web_apply_mode_cb_t cb);

/** Set compile-time fallback backend URL used when loading/resolving config (optional). */
void yami_web_set_compile_backend_url(const char *url);

/** Check X-Yami-Pin header against cfg->web_pin (returns true if web_pin is empty). */
bool yami_web_check_pin(const yami_config_t *cfg, const char *hdr_pin);

/** Free response buffer allocated by pure handler helpers. */
void yami_web_response_free(yami_web_response_t *resp);

/** Pure REST API dispatcher for /api/... routes (enforces PIN on protected endpoints). */
esp_err_t yami_web_handle_api_request(
    const char *method,
    const char *uri,
    const char *hdr_pin,
    const char *body,
    size_t body_len,
    yami_web_response_t *out_resp
);

/** Pure endpoint handler helpers (exposed for direct unit testing & modular routing). */
esp_err_t yami_web_handle_status(yami_web_response_t *out_resp);
esp_err_t yami_web_handle_get_config(yami_web_response_t *out_resp);
esp_err_t yami_web_handle_post_config(const char *body, size_t body_len, yami_web_response_t *out_resp);
esp_err_t yami_web_handle_students(const char *method, const char *body, size_t body_len, yami_web_response_t *out_resp);
esp_err_t yami_web_handle_assignments(const char *method, const char *subpath, int slot,
                                      const char *body, size_t body_len, yami_web_response_t *out_resp);
esp_err_t yami_web_handle_dictations(const char *method, int slot,
                                     const char *body, size_t body_len, yami_web_response_t *out_resp);
esp_err_t yami_web_handle_routines(const char *method, const char *subpath,
                                   const char *body, size_t body_len, yami_web_response_t *out_resp);
esp_err_t yami_web_handle_pet(const char *method, int slot,
                              const char *body, size_t body_len, yami_web_response_t *out_resp);
esp_err_t yami_web_handle_backup(const char *method, const char *body, size_t body_len, yami_web_response_t *out_resp);
esp_err_t yami_web_handle_test(const char *body, size_t body_len, yami_web_response_t *out_resp);

#ifdef YAMI_HOST_TEST
typedef struct {
    esp_err_t (*test_llm)(const yami_config_t *cfg, char *out_msg, size_t cap, void *ctx);
    esp_err_t (*test_tencent)(const yami_config_t *cfg, char *out_msg, size_t cap, void *ctx);
    esp_err_t (*test_dingtalk)(const char *client_id, const char *client_secret,
                               char *out_msg, size_t cap, void *ctx);
    bool time_synced;
    bool dt_connected;
    const char *wifi_ssid;
    const char *ip_addr;
    void *ctx;
} yami_web_host_test_hooks_t;

void yami_web_host_set_hooks(const yami_web_host_test_hooks_t *hooks);
#endif

#ifdef __cplusplus
}
#endif
