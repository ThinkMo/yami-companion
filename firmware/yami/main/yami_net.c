// SPDX-License-Identifier: Apache-2.0
#include "yami_net.h"
#include "yami_audio.h"
#include "yami_nvs.h"
#include "yami_storage.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#ifndef YAMI_HOST_TEST
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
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
#else
extern void app_hello_set_pairing_code(app_hello_handle_t handle, const char *formatted_code);
extern void app_hello_set_student_names(app_hello_handle_t handle, const char *name0, const char *name1);
extern void app_hello_set_tasks(app_hello_handle_t handle, int pending_count, int page, int page_count,
                                const char *titles[YAMI_TASK_PAGE_SIZE],
                                const char *assignment_ids[YAMI_TASK_PAGE_SIZE]);
extern int app_hello_consume_task_page_request(app_hello_handle_t handle);
extern void app_hello_set_student_slot(app_hello_handle_t handle, int slot);
extern int app_hello_consume_local_student_switch(app_hello_handle_t handle);
extern int app_hello_consume_local_pet_feed(app_hello_handle_t handle);
extern void app_hello_set_pet(app_hello_handle_t handle, int breed_id, const char *pet_name,
                              const char *coins, const char *hunger, const char *happiness,
                              int habitat_lv, const char *habitat_name,
                              bool is_runaway, int action_state);
extern void app_hello_enter_hero_page(app_hello_handle_t handle);
extern bool app_hello_consume_local_task_complete(app_hello_handle_t handle,
                                                  char *out_assignment_id, size_t out_size);
extern void app_hello_report_task_completion(app_hello_handle_t handle, const char *assignment_id,
                                             bool completed, int coins);
#endif

#define YAMI_CACHE_JSON_PATH       "/storage/cache.json"
#define YAMI_NET_HTTP_BUF_CAP      4096U
#define YAMI_NET_OFFLINE_FAIL_MAX  2

#ifndef YAMI_HOST_TEST
static const char *TAG = "yami_net";
static EventGroupHandle_t s_wifi_ev;
#define WIFI_GOT_IP_BIT BIT0
#define WIFI_STOP_BIT   BIT1
#endif

static bool s_wifi_initialized = false;
static atomic_bool s_sync_running = false;
static atomic_bool s_sync_stop_requested = false;
static atomic_bool s_sync_exited = true;
static atomic_bool s_server_online = false;
static int s_consecutive_failures = 0;

static char *s_last_cache_buf = NULL;
static size_t s_last_cache_len = 0;

static app_hello_handle_t s_ctrl = NULL;
static char s_backend_url[128] = {0};
static char s_hw_uid[48] = {0};
static char s_dev_token[96] = {0};
static char s_pairing_code[8] = {0};
static volatile bool s_sync_now = false;
static int s_last_hjump = -1;
static int s_last_dchk = -1;
static char s_last_camera_request[YAMI_CAMERA_REQUEST_ID_SIZE] = {0};
static int s_task_page = 0;
static char s_acknowledged_dictation[40] = {0};

#ifdef YAMI_HOST_TEST
static yami_net_host_http_fn s_host_http_fn = NULL;
static void *s_host_http_ctx = NULL;
static bool s_host_wifi_connected = true;
static char s_host_lan_ip[48] = "127.0.0.1";
#endif

typedef struct {
    char buf[YAMI_NET_HTTP_BUF_CAP];
    size_t len;
} http_buf_t;

static void *net_alloc(size_t sz)
{
    if (sz == 0U) {
        sz = 1U;
    }
#ifdef YAMI_HOST_TEST
    return calloc(1U, sz);
#else
    void *p = heap_caps_calloc(1U, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(1U, sz);
#endif
}

static bool extract_json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    if (!json || !key || !out || out_sz == 0U) {
        return false;
    }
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

#ifndef YAMI_HOST_TEST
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
        atomic_store(&s_server_online, false);
        if (s_wifi_ev) {
            xEventGroupClearBits(s_wifi_ev, WIFI_GOT_IP_BIT);
        }
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (s_wifi_ev) {
            xEventGroupSetBits(s_wifi_ev, WIFI_GOT_IP_BIT);
        }
    }
}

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
#endif /* !YAMI_HOST_TEST */

static esp_err_t net_http_perform(
    const char *method,
    const char *url,
    const char *body,
    bool send_device_token,
    bool send_hw_uid,
    int timeout_ms,
    http_buf_t *resp,
    int *out_status
)
{
    if (out_status) {
        *out_status = 0;
    }
    if (resp) {
        resp->buf[0] = '\0';
        resp->len = 0;
    }
#ifdef YAMI_HOST_TEST
    (void)send_device_token;
    (void)send_hw_uid;
    (void)timeout_ms;
    if (!s_host_http_fn) {
        return ESP_FAIL;
    }
    int status = 0;
    int err = s_host_http_fn(method, url, body,
                             resp ? resp->buf : NULL,
                             resp ? sizeof(resp->buf) : 0U,
                             &status, s_host_http_ctx);
    if (out_status) {
        *out_status = status;
    }
    if (resp) {
        resp->buf[sizeof(resp->buf) - 1U] = '\0';
        resp->len = strlen(resp->buf);
    }
    return err;
#else
    esp_http_client_config_t cfg = {
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .url = url,
        .method = (strcmp(method, "POST") == 0) ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = timeout_ms,
        .event_handler = resp ? http_ev_handler : NULL,
        .user_data = resp,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return ESP_FAIL;
    }
    if (body) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, body, (int)strlen(body));
    }
    if (send_hw_uid && s_hw_uid[0] != '\0') {
        esp_http_client_set_header(client, "X-Hardware-Uid", s_hw_uid);
    }
    if (send_device_token && s_dev_token[0] != '\0') {
        esp_http_client_set_header(client, "X-Device-Token", s_dev_token);
    }
    esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (out_status) {
        *out_status = status;
    }
    return err;
#endif
}

static void request_live_pairing_code(void)
{
    if (s_backend_url[0] == '\0') {
        return;
    }
    char body[160];
    snprintf(body, sizeof(body),
             "{\"hardware_uid\":\"%s\",\"has_camera\":true,\"firmware_version\":\"0.4.0\"}",
             s_hw_uid);

    char url[192];
    snprintf(url, sizeof(url), "%s/v1/pairing/issue", s_backend_url);

    http_buf_t *resp = (http_buf_t *)net_alloc(sizeof(http_buf_t));
    if (!resp) {
        return;
    }
    int status = 0;
    esp_err_t err = net_http_perform("POST", url, body, false, false, 5000, resp, &status);
    if (err != ESP_OK || status != 200) {
#ifndef YAMI_HOST_TEST
        ESP_LOGW(TAG, "Pairing issue failed: err=0x%x status=%d url=%s", err, status, url);
#endif
        free(resp);
        return;
    }

    const char *p = strstr(resp->buf, "\"pairing_code\"");
    if (!p) {
        free(resp);
        return;
    }
    p = strchr(p + 14, '"');
    if (!p) {
        free(resp);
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
    free(resp);
    if (n == 6) {
        snprintf(s_pairing_code, sizeof(s_pairing_code), "%s", digits);
        char formatted[16];
        snprintf(formatted, sizeof(formatted), "%.3s %.3s", digits, digits + 3);
#ifndef YAMI_HOST_TEST
        ESP_LOGI(TAG, "Live pairing code from backend: %s (uid=%s)", formatted, s_hw_uid);
#endif
        app_hello_set_pairing_code(s_ctrl, formatted);
    }
}

static bool poll_pairing_claim(void)
{
    if (s_dev_token[0] != '\0' || s_pairing_code[0] == '\0' || s_backend_url[0] == '\0') {
        return s_dev_token[0] != '\0';
    }
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/pairing/poll?hardware_uid=%s&code=%s",
             s_backend_url, s_hw_uid, s_pairing_code);

    http_buf_t *resp = (http_buf_t *)net_alloc(sizeof(http_buf_t));
    if (!resp) {
        return false;
    }
    int status = 0;
    esp_err_t err = net_http_perform("GET", url, NULL, false, false, 3000, resp, &status);
    if (err != ESP_OK || status != 200) {
        free(resp);
        return false;
    }

    char st[24] = {0};
    bool claimed = false;
    if (extract_json_str(resp->buf, "status", st, sizeof(st))) {
        if (strcmp(st, "claimed") == 0) {
            char tok[96] = {0};
            if (extract_json_str(resp->buf, "device_token", tok, sizeof(tok))) {
                snprintf(s_dev_token, sizeof(s_dev_token), "%s", tok);
                (void)yami_nvs_save_device_token(s_dev_token);
                app_hello_set_pairing_code(s_ctrl, "");
                s_pairing_code[0] = '\0';
#ifndef YAMI_HOST_TEST
                ESP_LOGI(TAG, "Device paired! Persisted device_token to NVS");
#endif
                claimed = true;
            }
        } else if (strcmp(st, "expired") == 0 || strcmp(st, "invalid") == 0) {
            s_pairing_code[0] = '\0';
        }
    }
    free(resp);
    return claimed;
}

static void acknowledge_dictation(const char *session_id)
{
    if (!s_dev_token[0] || !session_id || !session_id[0] ||
        strcmp(session_id, s_acknowledged_dictation) == 0 || s_backend_url[0] == '\0') {
        return;
    }
    /* Session IDs are generated by the backend, but only accept URL-safe characters. */
    if (strspn(session_id, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(session_id)) {
        return;
    }

    char url[288];
    snprintf(url, sizeof(url), "%s/v1/devices/dictations/%s/receipt", s_backend_url, session_id);
    int status = 0;
    esp_err_t result = net_http_perform("POST", url, NULL, true, false, 3000, NULL, &status);
    if (result == ESP_OK && status == 200) {
        snprintf(s_acknowledged_dictation, sizeof(s_acknowledged_dictation), "%s", session_id);
    }
}

static void mirror_profile_cache(const char *json, size_t len)
{
    if (!json || len == 0U) {
        return;
    }
    if (s_last_cache_buf && s_last_cache_len == len && memcmp(s_last_cache_buf, json, len) == 0) {
        return;
    }
    char *copy = (char *)net_alloc(len + 1U);
    if (!copy) {
        return;
    }
    memcpy(copy, json, len);
    copy[len] = '\0';
    if (yami_storage_write_atomic(YAMI_CACHE_JSON_PATH, copy, len) == ESP_OK) {
        free(s_last_cache_buf);
        s_last_cache_buf = copy;
        s_last_cache_len = len;
    } else {
        free(copy);
    }
}

bool yami_net_apply_profile_json(app_hello_handle_t ctrl, const char *json, bool live_sync)
{
    if (!ctrl || !json || json[0] == '\0') {
        return false;
    }
    bool any_field = false;

    char s0[24] = {0};
    char s1[24] = {0};
    if (extract_json_str(json, "s0", s0, sizeof(s0))) {
        (void)extract_json_str(json, "s1", s1, sizeof(s1));
        app_hello_set_student_names(ctrl, s0, s1);
        any_field = true;
    }
    char active_str[8] = {0};
    if (extract_json_str(json, "active", active_str, sizeof(active_str))) {
        app_hello_set_student_slot(ctrl, atoi(active_str));
    }
    char cnt_str[8] = {0};
    if (extract_json_str(json, "cnt", cnt_str, sizeof(cnt_str))) {
        any_field = true;
        char page_str[12] = "0", pages_str[12] = "1";
        (void)extract_json_str(json, "task_page", page_str, sizeof(page_str));
        (void)extract_json_str(json, "task_pages", pages_str, sizeof(pages_str));
        int parsed_page = atoi(page_str);
        if (live_sync) {
            s_task_page = parsed_page;
        }
        char labels[YAMI_TASK_PAGE_SIZE][40];
        char ids[YAMI_TASK_PAGE_SIZE][65];
        memset(labels, 0, sizeof(labels));
        memset(ids, 0, sizeof(ids));
        const char *titles[YAMI_TASK_PAGE_SIZE];
        const char *assignments[YAMI_TASK_PAGE_SIZE];
        for (unsigned i = 0; i < YAMI_TASK_PAGE_SIZE; ++i) {
            char key[16];
            snprintf(key, sizeof(key), "t%u", i);
            (void)extract_json_str(json, key, labels[i], sizeof(labels[i]));
            snprintf(key, sizeof(key), "aid%u", i);
            (void)extract_json_str(json, key, ids[i], sizeof(ids[i]));
            titles[i] = labels[i];
            assignments[i] = ids[i];
        }
        app_hello_set_tasks(ctrl, atoi(cnt_str), parsed_page, atoi(pages_str), titles, assignments);
        char dictation_id[40] = {0};
        if (live_sync && s_task_page == 0 &&
            extract_json_str(json, "dictation_id", dictation_id, sizeof(dictation_id))) {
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
    if (extract_json_str(json, "pbid", pbid, sizeof(pbid))) {
        any_field = true;
        (void)extract_json_str(json, "pname", pname, sizeof(pname));
        (void)extract_json_str(json, "pcoin", pcoin, sizeof(pcoin));
        (void)extract_json_str(json, "phung", phung, sizeof(phung));
        (void)extract_json_str(json, "phap", phap, sizeof(phap));
        (void)extract_json_str(json, "phab", phab, sizeof(phab));
        (void)extract_json_str(json, "phabn", phabn, sizeof(phabn));
        (void)extract_json_str(json, "prun", prun, sizeof(prun));
        (void)extract_json_str(json, "pact", pact, sizeof(pact));
        app_hello_set_pet(ctrl, atoi(pbid), pname, pcoin, phung, phap,
                          atoi(phab), phabn, atoi(prun) != 0, atoi(pact));
    }

    if (live_sync) {
        char hj[12] = {0};
        if (extract_json_str(json, "hjump", hj, sizeof(hj))) {
            const int seq = atoi(hj);
            if (s_last_hjump >= 0 && seq > s_last_hjump) {
#ifndef YAMI_HOST_TEST
                ESP_LOGI(TAG, "Voice triggered Wuxia Hero page (hjump=%d)", seq);
#endif
                app_hello_enter_hero_page(ctrl);
            }
            s_last_hjump = seq;
        }
        char dc[12] = {0};
        if (extract_json_str(json, "dchk", dc, sizeof(dc))) {
            const int dseq = atoi(dc);
            if (s_last_dchk >= 0 && dseq > s_last_dchk) {
#ifndef YAMI_HOST_TEST
                ESP_LOGI(TAG, "Remote desk-study camera check requested (dchk=%d)", dseq);
#endif
                yami_audio_trigger_desk_check();
            }
            s_last_dchk = dseq;
        }
        char camera_request[YAMI_CAMERA_REQUEST_ID_SIZE] = {0};
        if (active_str[0] &&
            extract_json_str(json, "camera_request_id", camera_request, sizeof(camera_request)) &&
            camera_request[0] && strcmp(camera_request, s_last_camera_request) != 0 &&
            yami_audio_queue_camera_capture(camera_request, atoi(active_str))) {
            snprintf(s_last_camera_request, sizeof(s_last_camera_request), "%s", camera_request);
        }
    }
    return any_field;
}

bool yami_net_load_offline_cache(app_hello_handle_t ctrl)
{
    if (!ctrl) {
        return false;
    }
    char *buf = NULL;
    size_t len = 0;
    if (yami_storage_read_text(YAMI_CACHE_JSON_PATH, &buf, &len) != ESP_OK || !buf) {
        return false;
    }
    bool applied = yami_net_apply_profile_json(ctrl, buf, false);
    free(buf);
    return applied;
}

static bool sync_student_profiles(void)
{
    if (s_backend_url[0] == '\0') {
        atomic_store(&s_server_online, false);
        return false;
    }
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/profile-sync?hardware_uid=%s&task_page=%d",
             s_backend_url, s_hw_uid, s_task_page);

    http_buf_t *resp = (http_buf_t *)net_alloc(sizeof(http_buf_t));
    if (!resp) {
        return false;
    }
    int status = 0;
    esp_err_t err = net_http_perform("GET", url, NULL, true, false, 3000, resp, &status);

    if (err == ESP_OK && status == 401 && s_dev_token[0] != '\0') {
#ifndef YAMI_HOST_TEST
        ESP_LOGW(TAG, "Device token revoked (401); clearing NVS & re-entering pairing");
#endif
        yami_nvs_clear_device_token();
        s_dev_token[0] = '\0';
        s_pairing_code[0] = '\0';
        s_consecutive_failures = 0;
        atomic_store(&s_server_online, true);
        free(resp);
        return true;
    }
    if (err != ESP_OK || status != 200) {
        s_consecutive_failures++;
        if (s_consecutive_failures >= YAMI_NET_OFFLINE_FAIL_MAX) {
            atomic_store(&s_server_online, false);
        }
        free(resp);
        return false;
    }

    s_consecutive_failures = 0;
    atomic_store(&s_server_online, true);
    bool applied = yami_net_apply_profile_json(s_ctrl, resp->buf, true);
    if (applied && s_task_page == 0) {
        mirror_profile_cache(resp->buf, resp->len);
    }
    free(resp);
    return false;
}

static void push_active_student_slot(int slot)
{
    if (s_backend_url[0] == '\0') {
        return;
    }
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/active-student?hardware_uid=%s&slot=%d",
             s_backend_url, s_hw_uid, slot);
    int status = 0;
    esp_err_t err = net_http_perform("POST", url, NULL, true, false, 3000, NULL, &status);
#ifndef YAMI_HOST_TEST
    ESP_LOGI(TAG, "Pushed active student slot=%d (err=0x%x status=%d)", slot, err, status);
#else
    (void)err;
    (void)status;
#endif
}

static void push_local_pet_feed(int food_slot)
{
    if (s_backend_url[0] == '\0') {
        return;
    }
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/pet-feed?hardware_uid=%s&slot=%d",
             s_backend_url, s_hw_uid, food_slot);
    int status = 0;
    esp_err_t err = net_http_perform("POST", url, NULL, true, false, 3000, NULL, &status);
#ifndef YAMI_HOST_TEST
    ESP_LOGI(TAG, "Pushed local pet feed slot=%d (err=0x%x status=%d)", food_slot, err, status);
#else
    (void)err;
    (void)status;
#endif
}

static void push_local_task_complete(const char *assignment_id)
{
    if (s_backend_url[0] == '\0') {
        app_hello_report_task_completion(s_ctrl, assignment_id, false, 0);
        return;
    }
    char url[256];
    snprintf(url, sizeof(url), "%s/v1/devices/assignments/complete", s_backend_url);
    char body[128];
    snprintf(body, sizeof(body), "{\"assignment_id\":\"%s\"}", assignment_id ? assignment_id : "");

    http_buf_t *resp = (http_buf_t *)net_alloc(sizeof(http_buf_t));
    if (!resp) {
        app_hello_report_task_completion(s_ctrl, assignment_id, false, 0);
        return;
    }
    int status = 0;
    esp_err_t err = net_http_perform("POST", url, body, true, true, 3000, resp, &status);
    cJSON *receipt = (err == ESP_OK && status == 200) ? cJSON_Parse(resp->buf) : NULL;
    bool completed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(receipt, "ok"));
    cJSON *coins = cJSON_GetObjectItemCaseSensitive(receipt, "pet_coins_gained");
    app_hello_report_task_completion(s_ctrl, assignment_id, completed,
                                     cJSON_IsNumber(coins) ? coins->valueint : 0);
    cJSON_Delete(receipt);
    free(resp);
#ifndef YAMI_HOST_TEST
    ESP_LOGI(TAG, "Pushed local task complete id=%s (err=0x%x status=%d)",
             assignment_id ? assignment_id : "", err, status);
#endif
}

static void net_process_local_actions(void)
{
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
        if (!atomic_load(&s_sync_stop_requested) && sync_student_profiles()) {
            request_live_pairing_code();
        }
    } else if (feed_slot >= 0) {
        push_local_pet_feed(feed_slot);
        if (!atomic_load(&s_sync_stop_requested) && sync_student_profiles()) {
            request_live_pairing_code();
        }
    } else if (local_slot >= 0) {
        s_task_page = 0;
        push_active_student_slot(local_slot);
        if (!atomic_load(&s_sync_stop_requested) && sync_student_profiles()) {
            request_live_pairing_code();
        }
    } else if (s_sync_now) {
        s_sync_now = false;
        if (!atomic_load(&s_sync_stop_requested) && sync_student_profiles()) {
            request_live_pairing_code();
        }
    }
}

#ifndef YAMI_HOST_TEST
static void net_sync_task(void *arg)
{
    (void)arg;
    int ticks = 0;
    while (!atomic_load(&s_sync_stop_requested)) {
        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_ev, WIFI_GOT_IP_BIT | WIFI_STOP_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000)
        );
        if (atomic_load(&s_sync_stop_requested) || (bits & WIFI_STOP_BIT)) {
            break;
        }
        if (bits & WIFI_GOT_IP_BIT) {
            if (s_dev_token[0] == '\0' && s_backend_url[0] != '\0') {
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
            for (int i = 0; i < 25 && !atomic_load(&s_sync_stop_requested); ++i) {
                net_process_local_actions();
                if (atomic_load(&s_sync_stop_requested)) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        } else {
            atomic_store(&s_server_online, false);
            char completed_asg[65] = {0};
            if (app_hello_consume_local_task_complete(s_ctrl, completed_asg, sizeof(completed_asg))) {
                app_hello_report_task_completion(s_ctrl, completed_asg, false, 0);
            }
        }
    }
    atomic_store(&s_sync_running, false);
    atomic_store(&s_sync_exited, true);
    vTaskDelete(NULL);
}
#endif /* !YAMI_HOST_TEST */

esp_err_t yami_net_wifi_init(void)
{
    if (s_wifi_initialized) {
        return ESP_OK;
    }
#ifdef YAMI_HOST_TEST
    s_wifi_initialized = true;
    return ESP_OK;
#else
    if (!s_wifi_ev) {
        s_wifi_ev = xEventGroupCreate();
        if (!s_wifi_ev) {
            return ESP_ERR_NO_MEM;
        }
    }

    char ssid[33] = {0};
    char pass[65] = {0};
    if (!load_saved_wifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGW(TAG, "No saved Wi-Fi credentials in sysmeta; staying in offline mode");
        return ESP_ERR_NOT_FOUND;
    }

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

    s_wifi_initialized = true;
    return ESP_OK;
#endif
}

esp_err_t yami_net_start_sync(app_hello_handle_t controller, const char *backend_base_url)
{
    yami_net_stop();

    s_ctrl = controller;
    s_last_hjump = -1;
    s_last_dchk = -1;
    s_last_camera_request[0] = '\0';
    s_task_page = 0;
    s_sync_now = false;
    s_pairing_code[0] = '\0';
    s_acknowledged_dictation[0] = '\0';
    atomic_store(&s_server_online, false);
    s_consecutive_failures = 0;
    atomic_store(&s_sync_stop_requested, false);

    yami_nvs_get_hardware_uid(s_hw_uid, sizeof(s_hw_uid));
    if (!s_hw_uid[0]) {
#ifndef YAMI_HOST_TEST
        ESP_LOGE(TAG, "Unable to read factory hardware UID");
#endif
        return ESP_FAIL;
    }

    if (backend_base_url && backend_base_url[0] != '\0') {
        snprintf(s_backend_url, sizeof(s_backend_url), "%s", backend_base_url);
    } else if (!yami_nvs_load_backend_url(s_backend_url, sizeof(s_backend_url))) {
        s_backend_url[0] = '\0';
    }

    if (yami_nvs_load_device_token(s_dev_token, sizeof(s_dev_token))) {
#ifndef YAMI_HOST_TEST
        ESP_LOGI(TAG, "Loaded paired device_token from NVS (uid=%s)", s_hw_uid);
#endif
    } else {
        s_dev_token[0] = '\0';
#ifndef YAMI_HOST_TEST
        ESP_LOGI(TAG, "Device unpaired (uid=%s); will issue 6-digit pairing code", s_hw_uid);
#endif
    }

    (void)yami_net_load_offline_cache(s_ctrl);

#ifdef YAMI_HOST_TEST
    atomic_store(&s_sync_running, true);
    atomic_store(&s_sync_exited, true);
    return ESP_OK;
#else
    if (!s_wifi_initialized || !s_wifi_ev) {
        ESP_LOGW(TAG, "Wi-Fi not initialized; Server sync deferred");
        return ESP_ERR_NOT_FOUND;
    }
    xEventGroupClearBits(s_wifi_ev, WIFI_STOP_BIT);
    atomic_store(&s_sync_running, true);
    atomic_store(&s_sync_exited, false);
    if (xTaskCreate(net_sync_task, "yami_net_sync", 10240, NULL, 4, NULL) != pdPASS) {
        atomic_store(&s_sync_running, false);
        atomic_store(&s_sync_exited, true);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#endif
}

esp_err_t yami_net_start(app_hello_handle_t controller, const char *backend_base_url)
{
    char eff_url[128] = {0};
    if (!yami_nvs_load_backend_url(eff_url, sizeof(eff_url)) && backend_base_url) {
        snprintf(eff_url, sizeof(eff_url), "%s", backend_base_url);
    }
    esp_err_t werr = yami_net_wifi_init();
    if (werr != ESP_OK) {
        (void)yami_net_load_offline_cache(controller);
        return werr;
    }
    return yami_net_start_sync(controller, eff_url);
}

void yami_net_stop(void)
{
    atomic_store(&s_sync_stop_requested, true);
#ifndef YAMI_HOST_TEST
    if (s_wifi_ev) {
        xEventGroupSetBits(s_wifi_ev, WIFI_STOP_BIT);
    }
    for (int i = 0; i < 200 && !atomic_load(&s_sync_exited); ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
#endif
    atomic_store(&s_sync_running, false);
    atomic_store(&s_server_online, false);
    s_consecutive_failures = 0;
    s_sync_now = false;
    free(s_last_cache_buf);
    s_last_cache_buf = NULL;
    s_last_cache_len = 0;
    if (s_pairing_code[0] != '\0' && s_ctrl != NULL) {
        app_hello_set_pairing_code(s_ctrl, "");
    }
    s_pairing_code[0] = '\0';
}

bool yami_net_is_server_online(void)
{
    return atomic_load(&s_server_online);
}

bool yami_net_is_sync_running(void)
{
    return atomic_load(&s_sync_running);
}

bool yami_net_get_lan_ip(char *out, size_t cap)
{
    if (!out || cap == 0U) {
        return false;
    }
    out[0] = '\0';
#ifdef YAMI_HOST_TEST
    if (s_host_wifi_connected && s_host_lan_ip[0] != '\0') {
        snprintf(out, cap, "%s", s_host_lan_ip);
        return true;
    }
    return false;
#else
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t ip_info = {0};
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
            snprintf(out, cap, IPSTR, IP2STR(&ip_info.ip));
            return true;
        }
    }
    return false;
#endif
}

void yami_net_request_sync(void)
{
    s_sync_now = true;
}

#ifdef YAMI_HOST_TEST
void yami_net_host_set_http_mock(yami_net_host_http_fn fn, void *ctx)
{
    s_host_http_fn = fn;
    s_host_http_ctx = ctx;
}

void yami_net_host_set_wifi_connected(bool connected, const char *lan_ip)
{
    s_host_wifi_connected = connected;
    if (lan_ip) {
        snprintf(s_host_lan_ip, sizeof(s_host_lan_ip), "%s", lan_ip);
    } else {
        s_host_lan_ip[0] = '\0';
    }
}

void yami_net_host_set_sync_online(bool online)
{
    atomic_store(&s_server_online, online);
    s_consecutive_failures = online ? 0 : YAMI_NET_OFFLINE_FAIL_MAX;
}

bool yami_net_host_sync_once(void)
{
    if (!atomic_load(&s_sync_running)) {
        return false;
    }
    if (!s_host_wifi_connected) {
        atomic_store(&s_server_online, false);
        return false;
    }
    if (s_dev_token[0] == '\0' && s_backend_url[0] != '\0') {
        if (s_pairing_code[0] == '\0') {
            request_live_pairing_code();
        }
        (void)poll_pairing_claim();
    }
    if (sync_student_profiles()) {
        request_live_pairing_code();
    }
    net_process_local_actions();
    return atomic_load(&s_server_online);
}

void yami_net_host_reset(void)
{
    yami_net_stop();
    s_wifi_initialized = false;
    s_ctrl = NULL;
    s_backend_url[0] = '\0';
    s_hw_uid[0] = '\0';
    s_dev_token[0] = '\0';
    s_pairing_code[0] = '\0';
    s_last_hjump = -1;
    s_last_dchk = -1;
    s_last_camera_request[0] = '\0';
    s_task_page = 0;
    s_acknowledged_dictation[0] = '\0';
    s_host_http_fn = NULL;
    s_host_http_ctx = NULL;
    s_host_wifi_connected = true;
    snprintf(s_host_lan_ip, sizeof(s_host_lan_ip), "127.0.0.1");
}
#endif
