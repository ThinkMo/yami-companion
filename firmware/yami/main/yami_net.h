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
#ifndef YAMI_APP_HELLO_HANDLE_DEFINED
#define YAMI_APP_HELLO_HANDLE_DEFINED
typedef struct app_hello *app_hello_handle_t;
#endif
#ifndef YAMI_TASK_PAGE_SIZE
#define YAMI_TASK_PAGE_SIZE 7
#endif
#else
#include "app_hello.h"
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize Wi-Fi STA once (using Vibe Mode's saved sysmeta credentials). Safe to call repeatedly. */
esp_err_t yami_net_wifi_init(void);

/** Start Server backend profile/pairing/action sync task (requires yami_net_wifi_init() first). */
esp_err_t yami_net_start_sync(app_hello_handle_t controller, const char *backend_base_url);

/** Legacy combined Wi-Fi STA init + Server sync startup. */
esp_err_t yami_net_start(app_hello_handle_t controller, const char *backend_base_url);

/** Stop Server sync task cleanly without tearing down Wi-Fi STA. */
void yami_net_stop(void);

/** Return true if Server backend recently responded to profile-sync / pairing. */
bool yami_net_is_server_online(void);

/** Return true while Server sync loop is active. */
bool yami_net_is_sync_running(void);

/** Copy current Wi-Fi STA IPv4 string into `out`; returns true if connected with a valid IPv4 address. */
bool yami_net_get_lan_ip(char *out, size_t cap);

/** Trigger an immediate profile/hero sync (called right after a voice turn finishes). */
void yami_net_request_sync(void);

/** Apply a profile-sync JSON payload to app_hello UI (live_sync=false when loading offline cache.json). */
bool yami_net_apply_profile_json(app_hello_handle_t ctrl, const char *json, bool live_sync);

/** Load /storage/cache.json (if present) into app_hello UI while offline. */
bool yami_net_load_offline_cache(app_hello_handle_t ctrl);

#ifdef YAMI_HOST_TEST
typedef int (*yami_net_host_http_fn)(
    const char *method,
    const char *url,
    const char *body,
    char *out_resp,
    size_t resp_cap,
    int *out_status,
    void *ctx
);

void yami_net_host_set_http_mock(yami_net_host_http_fn fn, void *ctx);
void yami_net_host_set_wifi_connected(bool connected, const char *lan_ip);
void yami_net_host_set_sync_online(bool online);
bool yami_net_host_sync_once(void);
void yami_net_host_reset(void);
#endif

#ifdef __cplusplus
}
#endif
