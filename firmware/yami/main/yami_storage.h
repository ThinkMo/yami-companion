// SPDX-License-Identifier: Apache-2.0
#pragma once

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

/** Mount LittleFS storage partition (or initialize host directory) at base_path (default "/storage"). */
esp_err_t yami_storage_init(const char *base_path);

/** Read entire text file into a heap-allocated NUL-terminated buffer (PSRAM on target). Caller frees *out_buf. */
esp_err_t yami_storage_read_text(const char *path, char **out_buf, size_t *out_len);

/** Atomically write data to path via <path>.tmp + fflush + fsync + fclose + rename. */
esp_err_t yami_storage_write_atomic(const char *path, const char *data, size_t len);

#ifdef __cplusplus
}
#endif
