// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Capture a single hardware-encoded JPEG frame from the left-slot CameraBoard.
 * Opens the camera on demand, discards 2 AE warm-up frames, encodes one JPEG,
 * and closes the camera immediately so idle DMA/power is zero.
 *
 * Caller must free(*out_jpeg) when done.
 */
esp_err_t yami_camera_capture_jpeg(uint8_t **out_jpeg, size_t *out_size);

#ifdef __cplusplus
}
#endif
