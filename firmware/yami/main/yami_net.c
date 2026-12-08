// SPDX-License-Identifier: Apache-2.0
#include "yami_net.h"
#include "yami_audio.h"
#include "yami_nvs.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "yami_net";
static EventGroupHandle_t s_wifi_ev;
static app_hello_handle_t s_ctrl;
static char s_backend_url[128];
static char s_hw_uid[48];
static char s_dev_token[96];
static char s_pairing_code[8];
static volatile bool s_sync_now;
static int s_last_hjump = -1;
static int s_last_dchk = -1;
static char s_last_camera_request[YAMI_CAMERA_REQUEST_ID_SIZE];
static int s_task_page;

#define WIFI_GOT_IP_BIT BIT0

static bool load_saved_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    const struct {
        const char *ns;
        const char *k_ssid;
        const char *k_pass;
    } sources[] = {
        {"shared", "wifi_ssid", "wifi_password"},
        {"wifi", "ssid", "password"},
    };
    if (nvs_flash_init_partition("sysmeta") != ESP_OK) {
        return false;
    }
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i) {
        nvs_handle_t h;
        if (nvs_open_from_partition("sysmeta", sources[i].ns, NVS_READONLY, &h) != ESP_OK) {
            continue;
        }
        size_t sl = ssid_len;
        size_t pl = pass_len;
        esp_err_t e1 = nvs_get_str(h, sources[i].k_ssid, ssid, &sl);
        esp_err_t e2 = nvs_get_str(h, sources[i].k_pass, pass, &pl);
        nvs_close(h);
        if (e1 == ESP_OK && e2 == ESP_OK && ssid[0] != '\0') {
            ESP_LOGI(TAG, "Loaded saved Wi-Fi SSID from sysmeta/%s: %s", sources[i].ns, ssid);
            return true;
        }
    }
    return false;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_ev, WIFI_GOT_IP_BIT);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_ev, WIFI_GOT_IP_BIT);
    }
}

typedef struct {
    char buf[2048];
    size_t len;
} http_buf_t;

static esp_err_t http_ev_handler(esp_http_client_event_t *evt)
{
    http_buf_t *b = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && b && evt->data_len > 0) {
        size_t avail = sizeof(b->buf) - 1 - b->len;
        size_t copy = (size_t)evt->data_len < avail ? (size_t)evt->data_len : avail;
        memcpy(b->buf + b->len, evt->data, copy);
        b->len += copy;
        b->buf[b->len] = '\0';
    }
    return ESP_OK;
}

static void request_live_pairing_code(void)
{
    char body[160];
    snprintf(body, sizeof(body),
             "{\"hardware_uid\":\"%s\",\"has_camera\":true,\"firmware_version\":\"0.4.0\"}",
             s_hw_uid);

    char url[192];
    snprintf(url, sizeof(url), "%s/v1/pairing/issue", s_backend_url);

    http_buf_t resp = {0};
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 5000,
        .event_handler = http_ev_handler,
        .user_data = &resp,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, (int)strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "Pairing issue failed: err=0x%x status=%d url=%s", err, status, url);
        return;
    }

    const char *p = strstr(resp.buf, "\"pairing_code\"");
    if (!p) {
        return;
    }
    p = strchr(p + 14, '"');
    if (!p) {
        return;
    }
    p++;
    char digits[7] = {0};
    int n = 0;
    while (*p && *p != '"' && n < 6) {
        if (isdigit((unsigned char)*p)) {
            digits[n++] = *p;
        }
        p++;
    }
    if (n == 6) {
        snprintf(s_pairing_code, sizeof(s_pairing_code), "%s", digits);
        char formatted[16];
        snprintf(formatted, sizeof(formatted), "%.3s %.3s", digits, digits + 3);
        ESP_LOGI(TAG, "Live pairing code from backend: %s (uid=%s)", formatted, s_hw_uid);
        app_hello_set_pairing_code(s_ctrl, formatted);
    }
}

static bool extract_json_str(const char *json, const char *key, char *out, size_t out_sz);

static bool poll_pairing_claim(void)
{
    if (s_dev_token[0] != '\0' || s_pairing_code[0] == '\0') {
        return s_dev_token[0] != '\0';
    }
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/pairing/poll?hardware_uid=%s&code=%s",
             s_backend_url, s_hw_uid, s_pairing_code);

    http_buf_t resp = {0};
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 3000,
        .event_handler = http_ev_handler,
        .user_data = &resp,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return false;
    }
    esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK || status != 200) {
        return false;
    }

    char st[24] = {0};
    if (extract_json_str(resp.buf, "status", st, sizeof(st))) {
        if (strcmp(st, "claimed") == 0) {
            char tok[96] = {0};
            if (extract_json_str(resp.buf, "device_token", tok, sizeof(tok))) {
                snprintf(s_dev_token, sizeof(s_dev_token), "%s", tok);
                (void)yami_nvs_save_device_token(s_dev_token);
                app_hello_set_pairing_code(s_ctrl, "");
                s_pairing_code[0] = '\0';
                ESP_LOGI(TAG, "Device paired! Persisted device_token to NVS");
                return true;
            }
        } else if (strcmp(st, "expired") == 0 || strcmp(st, "invalid") == 0) {
            s_pairing_code[0] = '\0';
        }
    }
    return false;
}

static bool extract_json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) {
        return false;
    }
    p = strchr(p + strlen(needle), '"');
    if (!p) {
        return false;
    }
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

static void acknowledge_dictation(const char *session_id)
{
    static char acknowledged[40];
    if (!s_dev_token[0] || strcmp(session_id, acknowledged) == 0) {
        return;
    }
    /* Session IDs are generated by the backend, but only accept URL-safe characters. */
    if (strspn(session_id, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(session_id)) {
        return;
    }

    char url[288];
    snprintf(url, sizeof(url), "%s/v1/devices/dictations/%s/receipt", s_backend_url, session_id);
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 3000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return;
    }
    esp_http_client_set_header(client, "X-Device-Token", s_dev_token);
    esp_err_t result = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (result == ESP_OK && status == 200) {
        snprintf(acknowledged, sizeof(acknowledged), "%s", session_id);
    }
}

static bool sync_student_profiles(void)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/profile-sync?hardware_uid=%s&task_page=%d",
             s_backend_url, s_hw_uid, s_task_page);

    http_buf_t resp = {0};
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 3000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = http_ev_handler,
        .user_data = &resp,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return false;
    }
    if (s_dev_token[0] != '\0') {
        esp_http_client_set_header(client, "X-Device-Token", s_dev_token);
    }
    esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err == ESP_OK && status == 401 && s_dev_token[0] != '\0') {
        ESP_LOGW(TAG, "Device token revoked (401); clearing NVS & re-entering pairing");
        yami_nvs_clear_device_token();
        s_dev_token[0] = '\0';
        s_pairing_code[0] = '\0';
        return true;
    }
    if (err != ESP_OK || status != 200) {
        return false;
    }
    char s0[24] = {0};
    char s1[24] = {0};
    if (extract_json_str(resp.buf, "s0", s0, sizeof(s0))) {
        (void)extract_json_str(resp.buf, "s1", s1, sizeof(s1));
        app_hello_set_student_names(s_ctrl, s0, s1);
    }
    char active_str[8] = {0};
    if (extract_json_str(resp.buf, "active", active_str, sizeof(active_str))) {
        app_hello_set_student_slot(s_ctrl, atoi(active_str));
    }
    char cnt_str[8] = {0};
    if (extract_json_str(resp.buf, "cnt", cnt_str, sizeof(cnt_str))) {
        char page_str[12] = "0", pages_str[12] = "1";
        (void)extract_json_str(resp.buf, "task_page", page_str, sizeof(page_str));
        (void)extract_json_str(resp.buf, "task_pages", pages_str, sizeof(pages_str));
        s_task_page = atoi(page_str);
        char labels[YAMI_TASK_PAGE_SIZE][40] = {0};
        char ids[YAMI_TASK_PAGE_SIZE][65] = {0};
        const char *titles[YAMI_TASK_PAGE_SIZE];
        const char *assignments[YAMI_TASK_PAGE_SIZE];
        for (unsigned i = 0; i < YAMI_TASK_PAGE_SIZE; ++i) {
            char key[16];
            snprintf(key, sizeof(key), "t%u", i);
            (void)extract_json_str(resp.buf, key, labels[i], sizeof(labels[i]));
            snprintf(key, sizeof(key), "aid%u", i);
            (void)extract_json_str(resp.buf, key, ids[i], sizeof(ids[i]));
            titles[i] = labels[i];
            assignments[i] = ids[i];
        }
        app_hello_set_tasks(s_ctrl, atoi(cnt_str), s_task_page, atoi(pages_str), titles, assignments);
        char dictation_id[40] = {0};
        if (s_task_page == 0 && extract_json_str(resp.buf, "dictation_id", dictation_id, sizeof(dictation_id))) {
            acknowledge_dictation(dictation_id);
        }
    }
    char pbid[8] = {0};
    char pname[24] = {0};
    char pcoin[12] = {0};
    char phung[12] = {0};
    char phap[12] = {0};
    char phab[8] = {0};
    char phabn[28] = {0};
    char prun[8] = {0};
    char pact[8] = {0};
    if (extract_json_str(resp.buf, "pbid", pbid, sizeof(pbid))) {
        (void)extract_json_str(resp.buf, "pname", pname, sizeof(pname));
        (void)extract_json_str(resp.buf, "pcoin", pcoin, sizeof(pcoin));
        (void)extract_json_str(resp.buf, "phung", phung, sizeof(phung));
        (void)extract_json_str(resp.buf, "phap", phap, sizeof(phap));
        (void)extract_json_str(resp.buf, "phab", phab, sizeof(phab));
        (void)extract_json_str(resp.buf, "phabn", phabn, sizeof(phabn));
        (void)extract_json_str(resp.buf, "prun", prun, sizeof(prun));
        (void)extract_json_str(resp.buf, "pact", pact, sizeof(pact));
        app_hello_set_pet(s_ctrl, atoi(pbid), pname, pcoin, phung, phap,
                          atoi(phab), phabn, atoi(prun) != 0, atoi(pact));
    }
    char hj[12] = {0};
    if (extract_json_str(resp.buf, "hjump", hj, sizeof(hj))) {
        const int seq = atoi(hj);
        if (s_last_hjump >= 0 && seq > s_last_hjump) {
            ESP_LOGI(TAG, "Voice triggered Wuxia Hero page (hjump=%d)", seq);
            app_hello_enter_hero_page(s_ctrl);
        }
        s_last_hjump = seq;
    }
    char dc[12] = {0};
    if (extract_json_str(resp.buf, "dchk", dc, sizeof(dc))) {
        const int dseq = atoi(dc);
        if (s_last_dchk >= 0 && dseq > s_last_dchk) {
            ESP_LOGI(TAG, "Remote desk-study camera check requested (dchk=%d)", dseq);
            yami_audio_trigger_desk_check();
        }
        s_last_dchk = dseq;
    }
    char camera_request[YAMI_CAMERA_REQUEST_ID_SIZE] = {0};
    if (active_str[0] && extract_json_str(resp.buf, "camera_request_id", camera_request, sizeof(camera_request)) &&
        camera_request[0] && strcmp(camera_request, s_last_camera_request) != 0 &&
        yami_audio_queue_camera_capture(camera_request, atoi(active_str))) {
        snprintf(s_last_camera_request, sizeof(s_last_camera_request), "%s", camera_request);
    }
    return false;
}

static void push_active_student_slot(int slot)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/active-student?hardware_uid=%s&slot=%d",
             s_backend_url, s_hw_uid, slot);
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 3000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return;
    }
    esp_http_client_set_header(client, "X-Device-Token", s_dev_token);
    esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "Pushed active student slot=%d (err=0x%x status=%d)", slot, err, status);
}

static void push_local_pet_feed(int food_slot)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/pet-feed?hardware_uid=%s&slot=%d",
             s_backend_url, s_hw_uid, food_slot);
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 3000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return;
    }
    esp_http_client_set_header(client, "X-Device-Token", s_dev_token);
    esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "Pushed local pet feed slot=%d (err=0x%x status=%d)", food_slot, err, status);
}

static void push_local_task_complete(const char *assignment_id)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/assignments/complete", s_backend_url);
    char body[128];
    snprintf(body, sizeof(body), "{\"assignment_id\":\"%s\"}", assignment_id ? assignment_id : "");
    http_buf_t resp = {0};
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 3000,
        .event_handler = http_ev_handler,
        .user_data = &resp,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        app_hello_report_task_completion(s_ctrl, assignment_id, false, 0);
        return;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "X-Hardware-Uid", s_hw_uid);
    esp_http_client_set_header(client, "X-Device-Token", s_dev_token);
    esp_http_client_set_post_field(client, body, (int)strlen(body));
    esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    cJSON *receipt = err == ESP_OK && status == 200 ? cJSON_Parse(resp.buf) : NULL;
    bool completed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(receipt, "ok"));
    cJSON *coins = cJSON_GetObjectItemCaseSensitive(receipt, "pet_coins_gained");
    app_hello_report_task_completion(s_ctrl, assignment_id, completed,
                                     cJSON_IsNumber(coins) ? coins->valueint : 0);
    cJSON_Delete(receipt);
    ESP_LOGI(TAG, "Pushed local task complete id=%s (err=0x%x status=%d)",
             assignment_id ? assignment_id : "", err, status);
}

static void net_sync_task(void *arg)
{
    (void)arg;
    int ticks = 0;
    for (;;) {
        EventBits_t bits = xEventGroupWaitBits(s_wifi_ev, WIFI_GOT_IP_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(5000));
        if (bits & WIFI_GOT_IP_BIT) {
            if (s_dev_token[0] == '\0') {
                if (s_pairing_code[0] == '\0' || ticks == 0) {
                    request_live_pairing_code();
                }
                (void)poll_pairing_claim();
            }
            if (sync_student_profiles()) {
                request_live_pairing_code();
            }
            ticks = (ticks + 1) % 96; /* Refresh pairing code every ~8 minutes, profiles every 5s */

            /* Responsive 200ms poll for instant hardware pet-feed, student-switch, or task-complete push */
            for (int i = 0; i < 25; ++i) {
                const int feed_slot = app_hello_consume_local_pet_feed(s_ctrl);
                const int local_slot = app_hello_consume_local_student_switch(s_ctrl);
                const int task_page = app_hello_consume_task_page_request(s_ctrl);
                if (task_page >= 0) {
                    s_task_page = task_page;
                    s_sync_now = true;
                }
                char completed_asg[65] = {0};
                const bool task_done = app_hello_consume_local_task_complete(
                    s_ctrl, completed_asg, sizeof(completed_asg));
                if (task_done) {
                    push_local_task_complete(completed_asg);
                    if (sync_student_profiles()) {
                        request_live_pairing_code();
                    }
                } else if (feed_slot >= 0) {
                    push_local_pet_feed(feed_slot);
                    if (sync_student_profiles()) {
                        request_live_pairing_code();
                    }
                } else if (local_slot >= 0) {
                    s_task_page = 0;
                    push_active_student_slot(local_slot);
                    if (sync_student_profiles()) {
                        request_live_pairing_code();
                    }
                } else if (s_sync_now) {
                    s_sync_now = false;
                    if (sync_student_profiles()) {
                        request_live_pairing_code();
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        } else {
            char completed_asg[65] = {0};
            if (app_hello_consume_local_task_complete(s_ctrl, completed_asg, sizeof(completed_asg))) {
                app_hello_report_task_completion(s_ctrl, completed_asg, false, 0);
            }
        }
    }
}

esp_err_t yami_net_start(app_hello_handle_t controller, const char *backend_base_url)
{
    s_ctrl = controller;
    yami_nvs_get_hardware_uid(s_hw_uid, sizeof(s_hw_uid));
    if (!s_hw_uid[0]) {
        ESP_LOGE(TAG, "Unable to read factory hardware UID");
        return ESP_FAIL;
    }
    if (!yami_nvs_load_backend_url(s_backend_url, sizeof(s_backend_url))) {
        snprintf(s_backend_url, sizeof(s_backend_url), "%s", backend_base_url);
    }
    if (yami_nvs_load_device_token(s_dev_token, sizeof(s_dev_token))) {
        ESP_LOGI(TAG, "Loaded paired device_token from NVS (uid=%s)", s_hw_uid);
    } else {
        ESP_LOGI(TAG, "Device unpaired (uid=%s); will issue 6-digit pairing code", s_hw_uid);
    }

    char ssid[33] = {0};
    char pass[65] = {0};
    if (!load_saved_wifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGW(TAG, "No saved Wi-Fi credentials in sysmeta; staying in offline mode");
        return ESP_ERR_NOT_FOUND;
    }

    s_wifi_ev = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        return loop_err;
    }
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t wcfg = {0};
    snprintf((char *)wcfg.sta.ssid, sizeof(wcfg.sta.ssid), "%s", ssid);
    snprintf((char *)wcfg.sta.password, sizeof(wcfg.sta.password), "%s", pass);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    (void)esp_wifi_set_ps(WIFI_PS_NONE);

    xTaskCreate(net_sync_task, "yami_net_sync", 10240, NULL, 4, NULL);
    return ESP_OK;
}

void yami_net_request_sync(void)
{
    s_sync_now = true;
}
