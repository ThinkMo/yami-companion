// SPDX-License-Identifier: Apache-2.0
#include "yami_nvs.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"

static const char *TAG = "yami_nvs";
#define YAMI_NVS_NS "yami_cfg"

void yami_nvs_get_hardware_uid(char *out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    uint8_t mac[6] = {0};
    /* S31 default eFuse reads return EUI-64. Use the six-byte factory MAC shared with Iris. */
    if (esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY) == ESP_OK) {
        snprintf(
            out,
            out_cap,
            "mosaico-%02x%02x%02x%02x%02x%02x",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
        );
    } else {
        out[0] = '\0';
    }
}

static bool load_config_string(const char *key, char *out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return false;
    }
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(YAMI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = out_cap;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return (err == ESP_OK && out[0] != '\0');
}

static bool save_config_string(const char *key, const char *value)
{
    if (!value || value[0] == '\0') {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(YAMI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

bool yami_nvs_load_device_token(char *out, size_t out_cap)
{
    return load_config_string("dev_token", out, out_cap);
}

bool yami_nvs_save_device_token(const char *token)
{
    const bool saved = save_config_string("dev_token", token);
    if (saved) {
        ESP_LOGI(TAG, "Saved paired device_token to NVS");
    }
    return saved;
}

void yami_nvs_clear_device_token(void)
{
    nvs_handle_t h;
    if (nvs_open(YAMI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    (void)nvs_erase_key(h, "dev_token");
    (void)nvs_commit(h);
    nvs_close(h);
    ESP_LOGW(TAG, "Cleared device_token from NVS (device unbound/revoked)");
}

bool yami_nvs_load_backend_url(char *out, size_t out_cap)
{
    return load_config_string("backend_url", out, out_cap);
}

bool yami_nvs_save_backend_url(const char *url)
{
    return save_config_string("backend_url", url);
}

bool yami_nvs_load_last_played_reminder(char *out, size_t out_cap)
{
    return load_config_string("last_reminder", out, out_cap);
}

bool yami_nvs_save_last_played_reminder(const char *id)
{
    return save_config_string("last_reminder", id);
}
