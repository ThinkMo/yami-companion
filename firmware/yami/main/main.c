// SPDX-License-Identifier: Apache-2.0
#include "app_display.h"
#include "app_hello.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "mosaico_module_interact.h"
#include "mosaico_module_mgr.h"
#include "nvs_flash.h"
#include "ui_bundle.h"
#include "yami_audio.h"
#include "yami_runtime.h"

#ifndef YAMI_BACKEND_URL
#define YAMI_BACKEND_URL "http://yami.local:8000"
#endif

static const char *TAG = "yami";

static struct {
    esp_gsp_handle_t ui;
    app_hello_handle_t controller;
    mosaico_interact_handle_t interact;
} application;

static mosaico_interact_rgb_t led_color_for_page(uint8_t page)
{
    switch (page) {
    case 0: return (mosaico_interact_rgb_t){12, 36, 26};  /* Home: calm pine */
    case 1: return (mosaico_interact_rgb_t){20, 68, 48};  /* Tasks: ready pine */
    case 2: return (mosaico_interact_rgb_t){14, 22, 16};  /* Focus: dim quiet */
    case 3: return (mosaico_interact_rgb_t){52, 118, 38}; /* Cheer: bright leaf */
    case 5: return (mosaico_interact_rgb_t){92, 76, 22};  /* Hero Academy: warm lantern gold */
    default: return (mosaico_interact_rgb_t){20, 48, 80}; /* Pairing: soft blue */
    }
}

static void interact_poll_task(void *arg)
{
    (void)arg;
    bool prev_left = false;
    bool prev_right = false;
    int active_side = 0; /* 0=none, 1=left owns gesture, 2=right owns gesture (prevents capacitive pad crosstalk) */
    TickType_t left_press_tick = 0;
    TickType_t right_press_tick = 0;
    bool left_hold_fired = false;
    bool right_voice_fired = false;
    uint8_t last_page = 0xFF;
    bool last_busy = false;

    for (;;) {
        if (!application.interact) {
            mosaico_interact_config_t cfg = MOSAICO_INTERACT_DEFAULT_CONFIG();
            cfg.button_mode = MOSAICO_INTERACT_BUTTON_MODE_GPIO;
            cfg.led_brightness = 36;
            if (mosaico_interact_open(&cfg, &application.interact) == ESP_OK) {
                ESP_LOGI(TAG, "Interaction module connected (GPIO mechanical keys)");
                yami_audio_notify_interact_ready();
                last_page = 0xFF;
            } else {
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
        }

        mosaico_interact_inputs_t in = {0};
        if (mosaico_interact_read_inputs(application.interact, &in) == ESP_OK) {
            /* Direct GPIO mechanical switches have no capacitive crosstalk. */
            const bool eff_left  = in.left_pressed;
            const bool eff_right = in.right_pressed;
            (void)active_side;

            yami_audio_set_ptt_held(eff_right);

            /* LEFT KEY:
             * - Short tap: page action (on Home -> enters Pet House; on Pet House -> cycles food; on Focus/Cheer -> camera)
             * - Long hold (>= 450ms): toggle between Pet House and Home (or step back from Focus to Tasks) */
            if (eff_left && !prev_left) {
                left_press_tick = xTaskGetTickCount();
                left_hold_fired = false;
            } else if (eff_left && prev_left && !left_hold_fired) {
                if ((xTaskGetTickCount() - left_press_tick) >= pdMS_TO_TICKS(450)) {
                    ESP_LOGI(TAG, "Interaction key: LEFT HOLD -> toggle Pet House / Back");
                    left_hold_fired = true;
                    app_hello_post_key_event(application.controller, YAMI_KEY_LEFT_HOLD);
                }
            } else if (!eff_left && prev_left) {
                if (!left_hold_fired) {
                    const uint8_t pg = app_hello_get_page(application.controller);
                    if (pg == 2 && !app_hello_focus_is_dictation(application.controller)) {
                        ESP_LOGI(TAG, "Interaction key: LEFT TAP on Focus -> camera photo question");
                        yami_audio_trigger_vision_turn(false);
                    } else {
                        ESP_LOGI(TAG, "Interaction key: LEFT TAP");
                        app_hello_post_key_event(application.controller, YAMI_KEY_LEFT_TAP);
                    }
                }
            }

            /* RIGHT KEY:
             * - Short tap: primary action (on Home -> Today's Homework; on Pet House -> Feed Now)
             * - Long hold (>= 350ms): hold-to-talk voice turn */
            if (eff_right && !prev_right) {
                right_press_tick = xTaskGetTickCount();
                right_voice_fired = false;
            } else if (eff_right && prev_right && !right_voice_fired) {
                if ((xTaskGetTickCount() - right_press_tick) >= pdMS_TO_TICKS(350)) {
                    ESP_LOGI(TAG, "Interaction key: RIGHT HOLD -> voice turn");
                    right_voice_fired = true;
                    yami_audio_trigger_voice_turn();
                }
            } else if (!eff_right && prev_right) {
                if (!right_voice_fired) {
                    ESP_LOGI(TAG, "Interaction key: RIGHT TAP");
                    app_hello_post_key_event(application.controller, YAMI_KEY_RIGHT_TAP);
                }
            }

            prev_left = eff_left;
            prev_right = eff_right;
        }

        static uint32_t led_tick = 0;
        led_tick++;
        const bool busy = yami_audio_is_busy();
        const uint8_t cur_page = app_hello_get_page(application.controller);
        if (!busy && cur_page == 5 && (led_tick % 6 == 0)) {
            /* Gentle lantern-gold breathing wave on Pet House page (low I2C bus load) */
            const uint32_t ph = (led_tick / 6) % 32;
            const uint32_t tri = ph < 16 ? ph : (32 - ph);
            const uint8_t r = (uint8_t)(48 + tri * 4);
            const uint8_t g = (uint8_t)(40 + tri * 3);
            const uint8_t b = (uint8_t)(12 + tri);
            mosaico_interact_led_fill(application.interact, (mosaico_interact_rgb_t){r, g, b});
            last_busy = busy;
            last_page = cur_page;
        } else if (busy != last_busy || cur_page != last_page) {
            last_busy = busy;
            last_page = cur_page;
            if (busy) {
                mosaico_interact_led_fill(application.interact, (mosaico_interact_rgb_t){24, 130, 72});
            } else {
                mosaico_interact_led_fill(application.interact, led_color_for_page(cur_page));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    ESP_ERROR_CHECK(nvs_flash_init());
    iris_ota_support_start();

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &application.ui));
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));
    ESP_ERROR_CHECK(app_hello_create(application.ui, &application.controller));

    /* Reduce subboard I2C (I2C1) EEPROM scan rate before modules initialize to avoid
     * contending with SC101IOT SCCB format writes during on-demand camera captures. */
    const mosaico_module_mgr_config_t mgr_cfg = {
        .scan_period_ms = 1500,
        .descriptor_retry_ms = 2000,
        .debounce_count = 2,
    };
    const esp_err_t mgr_err = mosaico_module_mgr_init(&mgr_cfg);
    if (mgr_err != ESP_OK) {
        ESP_LOGW(TAG, "Module manager pre-init returned 0x%x; falling back to defaults", mgr_err);
    }

    xTaskCreate(interact_poll_task, "yami_interact", 4096, NULL, 5, NULL);
    ESP_ERROR_CHECK_WITHOUT_ABORT(yami_audio_start(application.controller, YAMI_BACKEND_URL));
    ESP_ERROR_CHECK_WITHOUT_ABORT(yami_runtime_start(application.controller, YAMI_BACKEND_URL));
    ESP_LOGI(TAG, "Yami Learning Companion ready (2-key Interaction Module + Dual-Mode Runtime + ES8311 voice loop enabled)");
}
