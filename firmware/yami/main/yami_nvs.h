// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Derive a deterministic hardware UID from ESP32-S31 factory eFuse MAC:
 * e.g. "mosaico-aabbccddeeff".
 */
void yami_nvs_get_hardware_uid(char *out, size_t out_cap);

bool yami_nvs_load_device_token(char *out, size_t out_cap);
bool yami_nvs_save_device_token(const char *token);
void yami_nvs_clear_device_token(void);
bool yami_nvs_load_last_played_reminder(char *out, size_t out_cap);
bool yami_nvs_save_last_played_reminder(const char *id);

bool yami_nvs_load_backend_url(char *out, size_t out_cap);
bool yami_nvs_save_backend_url(const char *url);

bool yami_nvs_load_str(const char *key, char *out, size_t cap);
bool yami_nvs_save_str(const char *key, const char *val);
bool yami_nvs_erase_key(const char *key);

#ifdef __cplusplus
}
#endif
