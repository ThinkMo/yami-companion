// SPDX-License-Identifier: Apache-2.0
#include "yami_camera.h"

#include <stdlib.h>
#include <string.h>

#include "bsp/subboard.h"
#include "driver/i2c_master.h"
#include "driver/jpeg_encode.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "mosaico_module_camera.h"

static const char *TAG = "yami_camera";

#define YAMI_JPEG_QUALITY            78
#define YAMI_JPEG_TIMEOUT_MS         1200
#define YAMI_CAMERA_INIT_ATTEMPTS    3
#define YAMI_CAMERA_RETRY_DELAY_MS   180
#define YAMI_CAMERA_DISCOVERY_MS     3500

esp_err_t yami_camera_capture_jpeg(uint8_t **out_jpeg, size_t *out_size)
{
    if (!out_jpeg || !out_size) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_jpeg = NULL;
    *out_size = 0;

    mosaico_camera_handle_t cam = NULL;
    jpeg_encoder_handle_t enc = NULL;
    uint8_t *enc_buf = NULL;
    size_t enc_cap = 0;
    esp_err_t ret = ESP_FAIL;

    mosaico_camera_config_t cfg = MOSAICO_CAMERA_DEFAULT_CONFIG();
    cfg.pixel_format = V4L2_PIX_FMT_UYVY;
    cfg.discovery_timeout_ms = YAMI_CAMERA_DISCOVERY_MS;

    for (int attempt = 1; attempt <= YAMI_CAMERA_INIT_ATTEMPTS; ++attempt) {
        cam = NULL;
        ret = mosaico_camera_new(&cfg, &cam);
        if (ret == ESP_OK) {
            ret = mosaico_camera_open(cam);
        }
        if (ret == ESP_OK) {
            ret = mosaico_camera_start_stream(cam);
        }
        if (ret == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "Camera init/open attempt %d/%d failed (0x%x)",
                 attempt, YAMI_CAMERA_INIT_ATTEMPTS, ret);
        if (cam) {
            (void)mosaico_camera_stop_stream(cam);
            (void)mosaico_camera_close(cam);
            (void)mosaico_camera_del(cam);
            cam = NULL;
        }
        if (attempt < YAMI_CAMERA_INIT_ATTEMPTS) {
            i2c_master_bus_handle_t sub_bus = bsp_subboard_get_i2c_bus();
            if (sub_bus != NULL) {
                esp_err_t rst = i2c_master_bus_reset(sub_bus);
                ESP_LOGW(TAG, "Subboard I2C bus reset before retry: %s", esp_err_to_name(rst));
            }
            vTaskDelay(pdMS_TO_TICKS(YAMI_CAMERA_RETRY_DELAY_MS));
        }
    }
    if (ret != ESP_OK || !cam) {
        ESP_LOGW(TAG, "CameraBoard unavailable after %d attempts (0x%x)", YAMI_CAMERA_INIT_ATTEMPTS, ret);
        goto cleanup;
    }

    mosaico_camera_info_t info = {0};
    ret = mosaico_camera_get_info(cam, &info);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Camera info failed (0x%x)", ret);
        goto cleanup;
    }

    const jpeg_encode_memory_alloc_cfg_t mem_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    enc_buf = jpeg_alloc_encoder_mem(info.frame_buffer_size, &mem_cfg, &enc_cap);
    if (!enc_buf) {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    const jpeg_encode_engine_cfg_t eng_cfg = {
        .timeout_ms = YAMI_JPEG_TIMEOUT_MS,
    };
    ret = jpeg_new_encoder_engine(&eng_cfg, &enc);
    if (ret != ESP_OK) {
        goto cleanup;
    }

    /* Discard 2 warm-up frames so auto-exposure settles */
    for (int i = 0; i < 2; ++i) {
        mosaico_camera_frame_t warm = {0};
        if (mosaico_camera_get_frame(cam, &warm) == ESP_OK) {
            (void)mosaico_camera_return_frame(cam, &warm);
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }

    mosaico_camera_frame_t frame = {0};
    ret = mosaico_camera_get_frame(cam, &frame);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Camera get_frame failed (0x%x)", ret);
        goto cleanup;
    }

    uint32_t encoded_size = 0;
    if (frame.pixel_format == V4L2_PIX_FMT_UYVY && frame.size > 0) {
        const jpeg_encode_cfg_t jcfg = {
            .height = frame.height,
            .width = frame.width,
            .src_type = JPEG_ENCODE_IN_FORMAT_YUV422,
            .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
            .image_quality = YAMI_JPEG_QUALITY,
        };
        ret = jpeg_encoder_process(enc, &jcfg, frame.data, frame.size, enc_buf, enc_cap, &encoded_size);
    } else {
        ret = ESP_ERR_NOT_SUPPORTED;
    }
    (void)mosaico_camera_return_frame(cam, &frame);

    if (ret == ESP_OK && encoded_size > 64) {
        uint8_t *copy = heap_caps_malloc(encoded_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!copy) {
            ret = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        memcpy(copy, enc_buf, encoded_size);
        *out_jpeg = copy;
        *out_size = encoded_size;
        ESP_LOGI(TAG, "Captured JPEG (%ux%u, %u bytes)",
                 (unsigned)frame.width, (unsigned)frame.height, (unsigned)encoded_size);
    }

cleanup:
    if (enc) {
        (void)jpeg_del_encoder_engine(enc);
    }
    if (enc_buf) {
        free(enc_buf);
    }
    if (cam) {
        (void)mosaico_camera_stop_stream(cam);
        (void)mosaico_camera_close(cam);
        (void)mosaico_camera_del(cam);
    }
    return ret;
}
