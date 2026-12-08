// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include "app_hello.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start Wi-Fi STA (using Vibe Mode's saved sysmeta credentials) and sync with Yami backend. */
esp_err_t yami_net_start(app_hello_handle_t controller, const char *backend_base_url);

/** Trigger an immediate profile/hero sync (called right after a voice turn finishes). */
void yami_net_request_sync(void);

#ifdef __cplusplus
}
#endif
