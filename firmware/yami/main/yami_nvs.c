// SPDX-License-Identifier: Apache-2.0
#include "yami_nvs.h"

#include <stdio.h>
#include <string.h>

#ifndef YAMI_HOST_TEST
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#endif

#define YAMI_NVS_NS "yami_cfg"

#ifndef YAMI_HOST_TEST
static const char *TAG = "yami_nvs";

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

bool yami_nvs_load_str(const char *key, char *out, size_t cap)
{
    if (!key || key[0] == '\0' || !out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(YAMI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return (err == ESP_OK && out[0] != '\0');
}

bool yami_nvs_save_str(const char *key, const char *val)
{
    if (!key || key[0] == '\0' || !val || val[0] == '\0') {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(YAMI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(h, key, val);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

bool yami_nvs_erase_key(const char *key)
{
    if (!key || key[0] == '\0') {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(YAMI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    } else if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}
#else
#define HOST_NVS_MAX_ENTRIES 64
typedef struct {
    bool used;
    char key[16];
    char val[256];
} host_nvs_entry_t;

static host_nvs_entry_t s_host_nvs[HOST_NVS_MAX_ENTRIES];

void yami_nvs_get_hardware_uid(char *out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    snprintf(out, out_cap, "%s", "mosaico-001122334455");
}

bool yami_nvs_load_str(const char *key, char *out, size_t cap)
{
    if (!key || key[0] == '\0' || !out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    for (size_t i = 0; i < HOST_NVS_MAX_ENTRIES; i++) {
        if (s_host_nvs[i].used && strcmp(s_host_nvs[i].key, key) == 0) {
            snprintf(out, cap, "%s", s_host_nvs[i].val);
            return out[0] != '\0';
        }
    }
    return false;
}

bool yami_nvs_save_str(const char *key, const char *val)
{
    if (!key || key[0] == '\0' || !val || val[0] == '\0') {
        return false;
    }
    int free_idx = -1;
    for (int i = 0; i < HOST_NVS_MAX_ENTRIES; i++) {
        if (s_host_nvs[i].used && strcmp(s_host_nvs[i].key, key) == 0) {
            snprintf(s_host_nvs[i].val, sizeof(s_host_nvs[i].val), "%s", val);
            return true;
        }
        if (!s_host_nvs[i].used && free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0) {
        return false;
    }
    s_host_nvs[free_idx].used = true;
    snprintf(s_host_nvs[free_idx].key, sizeof(s_host_nvs[free_idx].key), "%s", key);
    snprintf(s_host_nvs[free_idx].val, sizeof(s_host_nvs[free_idx].val), "%s", val);
    return true;
}

bool yami_nvs_erase_key(const char *key)
{
    if (!key || key[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < HOST_NVS_MAX_ENTRIES; i++) {
        if (s_host_nvs[i].used && strcmp(s_host_nvs[i].key, key) == 0) {
            s_host_nvs[i].used = false;
            s_host_nvs[i].key[0] = '\0';
            s_host_nvs[i].val[0] = '\0';
        }
    }
    return true;
}
#endif

bool yami_nvs_load_device_token(char *out, size_t out_cap)
{
    return yami_nvs_load_str("dev_token", out, out_cap);
}

bool yami_nvs_save_device_token(const char *token)
{
    const bool saved = yami_nvs_save_str("dev_token", token);
#ifndef YAMI_HOST_TEST
    if (saved) {
        ESP_LOGI(TAG, "Saved paired device_token to NVS");
    }
#endif
    return saved;
}

void yami_nvs_clear_device_token(void)
{
    (void)yami_nvs_erase_key("dev_token");
#ifndef YAMI_HOST_TEST
    ESP_LOGW(TAG, "Cleared device_token from NVS (device unbound/revoked)");
#endif
}

bool yami_nvs_load_backend_url(char *out, size_t out_cap)
{
    return yami_nvs_load_str("backend_url", out, out_cap);
}

bool yami_nvs_save_backend_url(const char *url)
{
    return yami_nvs_save_str("backend_url", url);
}

bool yami_nvs_load_last_played_reminder(char *out, size_t out_cap)
{
    return yami_nvs_load_str("last_reminder", out, out_cap);
}

bool yami_nvs_save_last_played_reminder(const char *id)
{
    return yami_nvs_save_str("last_reminder", id);
}
