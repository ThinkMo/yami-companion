// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "yami_config.h"

#ifdef YAMI_HOST_TEST
#ifndef YAMI_APP_HELLO_HANDLE_DEFINED
#define YAMI_APP_HELLO_HANDLE_DEFINED
typedef struct app_hello *app_hello_handle_t;
#endif
#else
#include "app_hello.h"
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize storage, local business engine, Wi-Fi STA, SNTP, Cloud AI,
 * embedded LAN Web server, and apply the initial Server vs Standalone mode.
 */
esp_err_t yami_runtime_start(app_hello_handle_t ctrl, const char *compile_backend_url);

/**
 * Re-read NVS configuration, drain active audio/AI turns, cleanly stop the
 * outgoing mode transport, and start the newly resolved mode.
 * Thread-safe and serialized via mutex.
 */
esp_err_t yami_runtime_apply_mode(void);

/** Return the currently active runtime mode (YAMI_ACTIVE_SERVER or YAMI_ACTIVE_STANDALONE). */
yami_active_mode_t yami_runtime_get_active_mode(void);

/** Copy current Wi-Fi STA LAN IPv4 address into `out` (empty if disconnected). */
bool yami_runtime_get_lan_ip(char *out, size_t cap);

#ifdef YAMI_HOST_TEST
/** Execute one 15-second maintenance tick deterministically (fallback / decay / routines / banner). */
void yami_runtime_host_tick_15s(int64_t now_epoch);

/** Execute one 200ms Standalone hardware-action poll deterministically. */
void yami_runtime_host_poll_hardware(void);

/** Set the host storage directory passed to yami_storage_init() during yami_runtime_start(). */
void yami_runtime_host_set_storage_dir(const char *dir);

/** Reset runtime state for isolated unit tests. */
void yami_runtime_host_reset(void);
#endif

#ifdef __cplusplus
}
#endif
