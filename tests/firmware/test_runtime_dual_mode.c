// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "yami_config.h"
#include "yami_runtime.h"
#include "yami_net.h"

#ifdef TEST_RUNTIME_FULL
#include "yami_audio.h"
#include "yami_cloud_ai.h"
#include "yami_cloud_tc3.h"
#include "yami_dingtalk.h"
#include "yami_local_engine.h"
#include "yami_storage.h"
#include "yami_voice_engine.h"
#include "yami_web.h"
#endif

static int s_tests_run = 0;

#define RUN_TEST(fn)                                                           \
    do {                                                                       \
        fn();                                                                  \
        s_tests_run++;                                                         \
    } while (0)

struct app_hello {
    int slot;
    char banner[64];
    char pairing_code[16];
    char s0[24];
    char s1[24];
    int pending_count;
    int task_page;
    int task_pages;
    char task_titles[7][40];
    char task_ids[7][65];
    int pet_breed_id;
    char pet_name[24];
    char pet_coins[12];
    int pending_feed_slot;
    int pending_student_switch;
    int pending_task_page;
    bool pending_task_complete;
    char pending_complete_id[65];
    int report_completion_calls;
    bool last_completion_ok;
    int last_completion_coins;
};

static struct app_hello g_ctrl;

/* ---------------- app_hello Host Spies (shared by base & full modes) ---------------- */

static int g_banner_calls = 0;
static int g_pairing_calls = 0;

void app_hello_set_home_banner(app_hello_handle_t handle, const char *sub_override)
{
    g_banner_calls++;
    if (!handle) {
        return;
    }
    snprintf(handle->banner, sizeof(handle->banner), "%s", sub_override ? sub_override : "");
}

void app_hello_set_pairing_code(app_hello_handle_t handle, const char *formatted_code)
{
    g_pairing_calls++;
    if (!handle) {
        return;
    }
    snprintf(handle->pairing_code, sizeof(handle->pairing_code), "%s",
             formatted_code ? formatted_code : "");
}

void app_hello_set_student_names(app_hello_handle_t handle, const char *name0, const char *name1)
{
    if (!handle) {
        return;
    }
    if (name0) {
        snprintf(handle->s0, sizeof(handle->s0), "%s", name0);
    }
    if (name1) {
        snprintf(handle->s1, sizeof(handle->s1), "%s", name1);
    }
}

void app_hello_set_tasks(app_hello_handle_t handle, int pending_count, int page, int page_count,
                         const char *titles[7], const char *assignment_ids[7])
{
    if (!handle) {
        return;
    }
    handle->pending_count = pending_count;
    handle->task_page = page;
    handle->task_pages = page_count;
    for (int i = 0; i < 7; i++) {
        snprintf(handle->task_titles[i], sizeof(handle->task_titles[i]), "%s",
                 (titles && titles[i]) ? titles[i] : "");
        snprintf(handle->task_ids[i], sizeof(handle->task_ids[i]), "%s",
                 (assignment_ids && assignment_ids[i]) ? assignment_ids[i] : "");
    }
}

void app_hello_set_pet(app_hello_handle_t handle, int breed_id, const char *pet_name,
                       const char *coins, const char *hunger, const char *happiness,
                       int habitat_lv, const char *habitat_name,
                       bool is_runaway, int action_state)
{
    (void)hunger;
    (void)happiness;
    (void)habitat_lv;
    (void)habitat_name;
    (void)is_runaway;
    (void)action_state;
    if (!handle) {
        return;
    }
    handle->pet_breed_id = breed_id;
    snprintf(handle->pet_name, sizeof(handle->pet_name), "%s", pet_name ? pet_name : "");
    snprintf(handle->pet_coins, sizeof(handle->pet_coins), "%s", coins ? coins : "");
}

void app_hello_set_student_slot(app_hello_handle_t handle, int slot)
{
    if (handle && (slot == 0 || slot == 1)) {
        handle->slot = slot;
    }
}

int app_hello_get_student_slot(app_hello_handle_t handle)
{
    return handle ? handle->slot : 0;
}

void app_hello_enter_hero_page(app_hello_handle_t handle)
{
    (void)handle;
}

int app_hello_consume_local_pet_feed(app_hello_handle_t handle)
{
    if (!handle) {
        return -1;
    }
    int v = handle->pending_feed_slot;
    handle->pending_feed_slot = -1;
    return v;
}

int app_hello_consume_local_student_switch(app_hello_handle_t handle)
{
    if (!handle) {
        return -1;
    }
    int v = handle->pending_student_switch;
    handle->pending_student_switch = -1;
    return v;
}

int app_hello_consume_task_page_request(app_hello_handle_t handle)
{
    if (!handle) {
        return -1;
    }
    int v = handle->pending_task_page;
    handle->pending_task_page = -1;
    return v;
}

bool app_hello_consume_local_task_complete(app_hello_handle_t handle,
                                           char *out_assignment_id, size_t out_size)
{
    if (!handle || !handle->pending_task_complete || !out_assignment_id || out_size == 0U) {
        return false;
    }
    handle->pending_task_complete = false;
    snprintf(out_assignment_id, out_size, "%s", handle->pending_complete_id);
    return true;
}

void app_hello_report_task_completion(app_hello_handle_t handle, const char *assignment_id,
                                      bool completed, int coins)
{
    (void)assignment_id;
    if (!handle) {
        return;
    }
    handle->report_completion_calls++;
    handle->last_completion_ok = completed;
    handle->last_completion_coins = coins;
}

static void reset_ctrl(void)
{
    memset(&g_ctrl, 0, sizeof(g_ctrl));
    g_ctrl.pending_feed_slot = -1;
    g_ctrl.pending_student_switch = -1;
    g_ctrl.pending_task_page = -1;
    g_banner_calls = 0;
    g_pairing_calls = 0;
}

#ifndef TEST_RUNTIME_FULL

#include "yami_audio.h"
#include "yami_cloud_ai.h"
#include "yami_cloud_tc3.h"
#include "yami_dingtalk.h"
#include "yami_local_engine.h"
#include "yami_storage.h"
#include "yami_voice_engine.h"
#include "yami_web.h"

/* ---------------- Isolated Unit Mocks for Base Step 4 Test ---------------- */

static const yami_voice_engine_t k_mock_server_eng = {.name = "server"};
static const yami_voice_engine_t k_mock_pipe_eng = {.name = "pipeline"};
static const yami_voice_engine_t k_mock_rt_eng = {.name = "realtime"};

static struct {
    int seq;
    int wait_idle_seq;
    int wait_idle_calls;
    int wait_idle_timeout_ms;
    int dt_start_seq;
    int dt_stop_seq;
    int net_start_seq;
    int net_stop_seq;

    bool dingtalk_running;
    bool server_sync_running;
    bool overlap_detected;

    bool wifi_inited;
    bool sntp_started;
    bool cloud_ai_inited;
    bool storage_inited;
    bool local_inited;
    bool web_started;
    yami_web_apply_mode_cb_t web_apply_cb;
    char compile_backend_url[128];

    const yami_voice_engine_t *active_engine;
    bool allow_writes;
    yami_config_t pipe_cfg;
    bool pipe_cfg_set;
    int pipe_slot;
    char server_backend_url[128];

    bool server_online;
    char lan_ip[48];
    bool time_synced;

    int local_sync_calls;
    int local_decay_calls;
    int64_t last_decay_epoch;
    int hw_feed_calls;
    int last_hw_feed_slot;
    int hw_switch_calls;
    int last_hw_switch_slot;
    int hw_complete_calls;
    char last_hw_complete_id[65];
    int hw_page_calls;
    int last_hw_page;

    int due_routine_remaining;
    char due_routine_title[128];
    char due_routine_id[64];

    int speak_calls;
    char last_speak_text[160];
    int push_alert_calls;
    char last_alert_title[64];
    char last_alert_text[160];
    int dt_start_calls;
    int dt_stop_calls;
    int net_start_calls;
    int net_stop_calls;
    int cache_load_calls;
    char cache_json[512];
} g_spy;

static void reset_base_mocks(void)
{
    memset(&g_spy, 0, sizeof(g_spy));
    g_spy.time_synced = true;
    snprintf(g_spy.lan_ip, sizeof(g_spy.lan_ip), "192.168.1.42");
    yami_config_host_nvs_reset();
    yami_runtime_host_reset();
    reset_ctrl();
}

static void assert_no_overlap(void)
{
    if (g_spy.dingtalk_running && g_spy.server_sync_running) {
        g_spy.overlap_detected = true;
    }
    assert(!(g_spy.dingtalk_running && g_spy.server_sync_running));
}

esp_err_t yami_storage_init(const char *base_path)
{
    (void)base_path;
    g_spy.storage_inited = true;
    return ESP_OK;
}

esp_err_t yami_local_init(const char *state_path)
{
    (void)state_path;
    g_spy.local_inited = true;
    return ESP_OK;
}

void yami_local_bind_ui(app_hello_handle_t ctrl)
{
    (void)ctrl;
}

void yami_local_sync_to_ui(app_hello_handle_t ctrl)
{
    (void)ctrl;
    g_spy.local_sync_calls++;
}

void yami_local_set_task_page(int page)
{
    g_spy.hw_page_calls++;
    g_spy.last_hw_page = page;
}

void yami_local_on_hardware_student_switch(int slot)
{
    g_spy.hw_switch_calls++;
    g_spy.last_hw_switch_slot = slot;
}

void yami_local_on_hardware_pet_feed(int food_slot)
{
    g_spy.hw_feed_calls++;
    g_spy.last_hw_feed_slot = food_slot;
}

bool yami_local_on_hardware_task_complete(const char *asg_id, int *out_coins)
{
    g_spy.hw_complete_calls++;
    snprintf(g_spy.last_hw_complete_id, sizeof(g_spy.last_hw_complete_id), "%s",
             asg_id ? asg_id : "");
    if (out_coins) {
        *out_coins = 20;
    }
    return true;
}

void yami_local_tick_pet_decay(int64_t now_epoch)
{
    g_spy.local_decay_calls++;
    g_spy.last_decay_epoch = now_epoch;
}

int yami_local_check_due_routines(int64_t now_epoch, char *out_title, size_t cap,
                                  char *out_id, size_t id_cap)
{
    (void)now_epoch;
    if (g_spy.due_routine_remaining > 0) {
        g_spy.due_routine_remaining--;
        snprintf(out_title, cap, "%s", g_spy.due_routine_title);
        snprintf(out_id, id_cap, "%s", g_spy.due_routine_id);
        return 1;
    }
    return 0;
}

bool yami_local_get_active_student(int *out_slot, char *out_name, size_t cap, int *out_pending_count)
{
    if (out_slot) *out_slot = 0;
    if (out_name && cap > 0) snprintf(out_name, cap, "小禾");
    if (out_pending_count) *out_pending_count = 1;
    return true;
}

const yami_voice_engine_t *yami_voice_engine_server(void)
{
    return &k_mock_server_eng;
}

const yami_voice_engine_t *yami_voice_engine_pipeline(void)
{
    return &k_mock_pipe_eng;
}

const yami_voice_engine_t *yami_voice_engine_realtime(void)
{
    return &k_mock_rt_eng;
}

void yami_voice_engine_pipeline_set_config(const yami_config_t *cfg, int student_slot)
{
    if (cfg) {
        g_spy.pipe_cfg = *cfg;
        g_spy.pipe_cfg_set = true;
    } else {
        memset(&g_spy.pipe_cfg, 0, sizeof(g_spy.pipe_cfg));
        g_spy.pipe_cfg_set = false;
    }
    g_spy.pipe_slot = student_slot;
}

void yami_voice_engine_pipeline_set_student_slot(int student_slot)
{
    g_spy.pipe_slot = student_slot;
}

void yami_voice_engine_server_set_backend_url(const char *backend_url)
{
    snprintf(g_spy.server_backend_url, sizeof(g_spy.server_backend_url), "%s",
             backend_url ? backend_url : "");
}

void yami_audio_set_engine(const yami_voice_engine_t *engine, bool allow_writes)
{
    g_spy.active_engine = engine;
    g_spy.allow_writes = allow_writes;
}

esp_err_t yami_audio_speak_text(const char *text)
{
    g_spy.speak_calls++;
    snprintf(g_spy.last_speak_text, sizeof(g_spy.last_speak_text), "%s", text ? text : "");
    return ESP_OK;
}

bool yami_audio_wait_idle(int timeout_ms)
{
    g_spy.wait_idle_calls++;
    g_spy.wait_idle_timeout_ms = timeout_ms;
    g_spy.wait_idle_seq = ++g_spy.seq;
    return true;
}

esp_err_t yami_net_wifi_init(void)
{
    g_spy.wifi_inited = true;
    return ESP_OK;
}

esp_err_t yami_net_start_sync(app_hello_handle_t controller, const char *backend_base_url)
{
    (void)controller;
    (void)backend_base_url;
    assert(!g_spy.dingtalk_running);
    g_spy.net_start_calls++;
    g_spy.net_start_seq = ++g_spy.seq;
    g_spy.server_sync_running = true;
    assert_no_overlap();
    if (g_spy.cache_json[0] != '\0') {
        g_spy.cache_load_calls++;
    }
    return ESP_OK;
}

void yami_net_stop(void)
{
    g_spy.net_stop_calls++;
    g_spy.net_stop_seq = ++g_spy.seq;
    g_spy.server_sync_running = false;
    assert_no_overlap();
}

bool yami_net_is_server_online(void)
{
    return g_spy.server_online;
}

bool yami_net_get_lan_ip(char *out, size_t cap)
{
    if (!out || cap == 0U) {
        return false;
    }
    if (g_spy.lan_ip[0] == '\0') {
        out[0] = '\0';
        return false;
    }
    snprintf(out, cap, "%s", g_spy.lan_ip);
    return true;
}

void yami_time_sntp_start(void)
{
    g_spy.sntp_started = true;
}

bool yami_time_is_synced(void)
{
    return g_spy.time_synced;
}

void yami_cloud_ai_init(void)
{
    g_spy.cloud_ai_inited = true;
}

bool yami_cloud_ai_lock(int timeout_ms)
{
    (void)timeout_ms;
    return true;
}

void yami_cloud_ai_unlock(void)
{
}

esp_err_t yami_dingtalk_start(const yami_config_t *cfg)
{
    (void)cfg;
    assert(!g_spy.server_sync_running);
    g_spy.dt_start_calls++;
    g_spy.dt_start_seq = ++g_spy.seq;
    g_spy.dingtalk_running = true;
    assert_no_overlap();
    return ESP_OK;
}

void yami_dingtalk_stop(void)
{
    g_spy.dt_stop_calls++;
    g_spy.dt_stop_seq = ++g_spy.seq;
    g_spy.dingtalk_running = false;
    assert_no_overlap();
}

esp_err_t yami_dingtalk_push_alert(const char *title, const char *text)
{
    g_spy.push_alert_calls++;
    snprintf(g_spy.last_alert_title, sizeof(g_spy.last_alert_title), "%s", title ? title : "");
    snprintf(g_spy.last_alert_text, sizeof(g_spy.last_alert_text), "%s", text ? text : "");
    return ESP_OK;
}

esp_err_t yami_web_start(void)
{
    g_spy.web_started = true;
    return ESP_OK;
}

void yami_web_set_apply_mode_cb(yami_web_apply_mode_cb_t cb)
{
    g_spy.web_apply_cb = cb;
}

void yami_web_set_compile_backend_url(const char *url)
{
    snprintf(g_spy.compile_backend_url, sizeof(g_spy.compile_backend_url), "%s", url ? url : "");
}

/* ---------------- Base Unit Tests ---------------- */

static void test_boot_standalone_unconfigured_banner_and_skip_pairing(void)
{
    reset_base_mocks();

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    cfg.mode = YAMI_MODE_AUTO;
    cfg.dt_enabled = true;
    snprintf(cfg.dt_client_id, sizeof(cfg.dt_client_id), "ding_id");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "ding_secret");
    /* llm_api_key intentionally empty */
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_start(&g_ctrl, "http://yami.local:8000") == ESP_OK);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_STANDALONE);
    assert(g_spy.storage_inited && g_spy.local_inited && g_spy.wifi_inited);
    assert(g_spy.sntp_started && g_spy.cloud_ai_inited && g_spy.web_started);
    assert(g_spy.web_apply_cb == yami_runtime_apply_mode);
    assert(g_spy.local_sync_calls >= 1);
    assert(g_spy.server_sync_running == false);
    assert(g_spy.net_start_calls == 0);
    assert(g_spy.dingtalk_running == true);
    assert(g_spy.active_engine == yami_voice_engine_pipeline());
    assert(g_spy.allow_writes == true);
    assert(strcmp(g_ctrl.banner, "设定: http://192.168.1.42") == 0);

    /* Fallback to yami-device.local when LAN IP unavailable */
    g_spy.lan_ip[0] = '\0';
    yami_runtime_host_tick_15s(1765190400LL);
    assert(strcmp(g_ctrl.banner, "设定: http://yami-device.local") == 0);

    /* Once llm_api_key is configured, banner clears */
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-live-key");
    assert(yami_config_save(&cfg) == ESP_OK);
    assert(g_spy.web_apply_cb() == ESP_OK);
    assert(g_ctrl.banner[0] == '\0');
}

static void test_boot_server_mode_skips_dingtalk_and_fallback_readonly(void)
{
    reset_base_mocks();

    /* Fresh NVS + valid compile-time backend URL -> AUTO resolves to SERVER */
    g_spy.server_online = false;
    assert(yami_runtime_start(&g_ctrl, "http://192.168.1.20:8000") == ESP_OK);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_SERVER);
    assert(g_spy.server_sync_running == true);
    assert(g_spy.dingtalk_running == false);
    assert(strcmp(g_spy.server_backend_url, "http://192.168.1.20:8000") == 0);

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    cfg.mode = YAMI_MODE_AUTO;
    cfg.dt_enabled = true;
    snprintf(cfg.backend_url, sizeof(cfg.backend_url), "http://192.168.1.20:8000");
    snprintf(cfg.dt_client_id, sizeof(cfg.dt_client_id), "ding_id");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "ding_secret");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-fallback-key");
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "AKID_TEST");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "TCKEY_TEST");
    cfg.fallback_cloud = false;
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_apply_mode() == ESP_OK);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_SERVER);
    assert(g_spy.server_sync_running == true);
    assert(g_spy.dingtalk_running == false);
    assert(g_spy.dt_start_calls == 0);
    assert(strcmp(g_spy.server_backend_url, "http://192.168.1.20:8000") == 0);
    assert(g_spy.active_engine == yami_voice_engine_server());
    assert(g_spy.allow_writes == true);
    assert(g_ctrl.banner[0] == '\0');

    /* Offline with fallback_cloud=false keeps server engine */
    yami_runtime_host_tick_15s(1765190400LL);
    assert(g_spy.active_engine == yami_voice_engine_server());

    /* Enable fallback_cloud=true while Server offline -> pipeline read-only (allow_writes=false) */
    cfg.fallback_cloud = true;
    assert(yami_config_save(&cfg) == ESP_OK);
    yami_runtime_host_tick_15s(1765190415LL);
    assert(g_spy.active_engine == yami_voice_engine_pipeline());
    assert(g_spy.allow_writes == false);
    assert(g_spy.pipe_cfg_set == true);

    /* Server comes back online -> restores server engine */
    g_spy.server_online = true;
    yami_runtime_host_tick_15s(1765190430LL);
    assert(g_spy.active_engine == yami_voice_engine_server());
    assert(g_spy.allow_writes == true);
}

static void test_hot_switch_drains_and_enforces_mutual_exclusion(void)
{
    reset_base_mocks();

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    cfg.mode = YAMI_MODE_STANDALONE;
    cfg.dt_enabled = true;
    snprintf(cfg.dt_client_id, sizeof(cfg.dt_client_id), "ding_id");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "ding_secret");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-live-key");
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_start(&g_ctrl, "http://192.168.1.20:8000") == ESP_OK);
    assert(g_spy.dingtalk_running == true);
    assert(g_spy.server_sync_running == false);

    /* Switch standalone -> server */
    g_spy.seq = 0;
    g_spy.wait_idle_seq = 0;
    g_spy.dt_stop_seq = 0;
    g_spy.net_start_seq = 0;
    cfg.mode = YAMI_MODE_SERVER;
    snprintf(cfg.backend_url, sizeof(cfg.backend_url), "http://192.168.1.20:8000");
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_apply_mode() == ESP_OK);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_SERVER);
    assert(g_spy.wait_idle_seq > 0);
    assert(g_spy.dt_stop_seq > g_spy.wait_idle_seq);
    assert(g_spy.net_start_seq > g_spy.dt_stop_seq);
    assert(g_spy.dingtalk_running == false);
    assert(g_spy.server_sync_running == true);
    assert(!g_spy.overlap_detected);

    /* Switch server -> standalone */
    g_spy.seq = 0;
    g_spy.wait_idle_seq = 0;
    g_spy.net_stop_seq = 0;
    g_spy.dt_start_seq = 0;
    snprintf(g_ctrl.pairing_code, sizeof(g_ctrl.pairing_code), "123 456");
    cfg.mode = YAMI_MODE_STANDALONE;
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_apply_mode() == ESP_OK);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_STANDALONE);
    assert(g_spy.wait_idle_seq > 0);
    assert(g_spy.net_stop_seq > g_spy.wait_idle_seq);
    assert(g_spy.dt_start_seq > g_spy.net_stop_seq);
    assert(g_spy.dingtalk_running == true);
    assert(g_spy.server_sync_running == false);
    assert(g_ctrl.pairing_code[0] == '\0');
    assert(!g_spy.overlap_detected);
}

static void test_standalone_hardware_poll_and_15s_routine_ticker(void)
{
    reset_base_mocks();

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    cfg.mode = YAMI_MODE_STANDALONE;
    cfg.dt_enabled = true;
    snprintf(cfg.dt_client_id, sizeof(cfg.dt_client_id), "ding_id");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "ding_secret");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-live-key");
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_start(&g_ctrl, "") == ESP_OK);

    g_ctrl.pending_feed_slot = 2;
    g_ctrl.pending_student_switch = 1;
    g_ctrl.pending_task_page = 3;
    g_ctrl.pending_task_complete = true;
    snprintf(g_ctrl.pending_complete_id, sizeof(g_ctrl.pending_complete_id), "asg_local_1");

    yami_runtime_host_poll_hardware();
    assert(g_spy.hw_feed_calls == 1 && g_spy.last_hw_feed_slot == 2);
    assert(g_spy.hw_switch_calls == 1 && g_spy.last_hw_switch_slot == 1);
    assert(g_spy.pipe_slot == 1);
    assert(g_spy.hw_page_calls == 1 && g_spy.last_hw_page == 3);
    assert(g_spy.hw_complete_calls == 1);
    assert(strcmp(g_spy.last_hw_complete_id, "asg_local_1") == 0);
    assert(g_ctrl.report_completion_calls == 1 && g_ctrl.last_completion_ok == true);
    assert(g_ctrl.last_completion_coins == 20);

    /* 15s tick runs pet decay and speaks + pushes due routine */
    g_spy.due_routine_remaining = 1;
    snprintf(g_spy.due_routine_title, sizeof(g_spy.due_routine_title), "该写语文作业啦");
    snprintf(g_spy.due_routine_id, sizeof(g_spy.due_routine_id), "rtn_1");
    yami_runtime_host_tick_15s(1765190460LL);
    assert(g_spy.local_decay_calls == 1);
    assert(g_spy.last_decay_epoch == 1765190460LL);
    assert(g_spy.speak_calls == 1);
    assert(strcmp(g_spy.last_speak_text, "该写语文作业啦") == 0);
    assert(g_spy.push_alert_calls == 1);
    assert(strcmp(g_spy.last_alert_text, "该写语文作业啦") == 0);
}

#else /* TEST_RUNTIME_FULL: Integrated tests against real yami_net, yami_local_engine, yami_storage, yami_audio, yami_dingtalk, yami_web */

static char s_full_dir[128] = {0};
static int g_net_http_status = 200;
static int g_net_http_err = ESP_OK;
static int g_net_http_calls = 0;
static char g_net_profile_payload[1024] = {0};

static int mock_net_http(const char *method, const char *url, const char *body,
                         char *out_resp, size_t resp_cap, int *out_status, void *ctx)
{
    (void)method;
    (void)body;
    (void)ctx;
    g_net_http_calls++;
    if (out_status) {
        *out_status = g_net_http_status;
    }
    if (g_net_http_err != ESP_OK) {
        return g_net_http_err;
    }
    if (strstr(url, "/v1/devices/profile-sync") != NULL) {
        snprintf(out_resp, resp_cap, "%s", g_net_profile_payload);
        return ESP_OK;
    }
    if (strstr(url, "/v1/pairing/issue") != NULL) {
        snprintf(out_resp, resp_cap, "{\"pairing_code\":\"888999\"}");
        return ESP_OK;
    }
    snprintf(out_resp, resp_cap, "{}");
    return ESP_OK;
}

static void reset_full_env(void)
{
    if (s_full_dir[0] == '\0') {
        snprintf(s_full_dir, sizeof(s_full_dir), "/tmp/yami_rt_full_XXXXXX");
        char *d = mkdtemp(s_full_dir);
        assert(d != NULL);
    }
    char path[256];
    snprintf(path, sizeof(path), "%s/storage/state.json", s_full_dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/storage/cache.json", s_full_dir);
    unlink(path);

    yami_config_host_nvs_reset();
    yami_net_host_reset();
    yami_dingtalk_host_reset_state();
    yami_runtime_host_reset();
    yami_runtime_host_set_storage_dir(s_full_dir);
    yami_local_host_set_time(1765190400LL);
    yami_tc_host_set_time(1765190400LL);
    yami_net_host_set_wifi_connected(true, "192.168.50.77");
    yami_net_host_set_http_mock(mock_net_http, NULL);
    g_net_http_status = 200;
    g_net_http_err = ESP_OK;
    g_net_http_calls = 0;
    snprintf(g_net_profile_payload, sizeof(g_net_profile_payload),
             "{\"s0\":\"大宝\",\"s1\":\"二宝\",\"active\":\"1\",\"cnt\":\"2\","
             "\"task_page\":\"0\",\"task_pages\":\"1\","
             "\"t0\":\"数学口算\",\"aid0\":\"asg_srv_1\","
             "\"t1\":\"英语背诵\",\"aid1\":\"asg_srv_2\","
             "\"pbid\":\"3\",\"pname\":\"卡皮巴拉\",\"pcoin\":\"88\","
             "\"phung\":\"90\",\"phap\":\"85\",\"phab\":\"2\",\"phabn\":\"暖暖窝\","
             "\"prun\":\"0\",\"pact\":\"1\"}");
    reset_ctrl();
}

static void test_full_server_cache_mirror_and_offline_restore(void)
{
    reset_full_env();

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    cfg.mode = YAMI_MODE_SERVER;
    snprintf(cfg.backend_url, sizeof(cfg.backend_url), "http://192.168.50.10:8000");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-full-test");
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "AKID_FULL");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "TCKEY_FULL");
    cfg.fallback_cloud = true;
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_start(&g_ctrl, "http://192.168.50.10:8000") == ESP_OK);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_SERVER);
    assert(yami_net_is_sync_running() == true);
    assert(yami_dingtalk_is_connected() == false);

    /* Sync once -> server online, UI updated, /storage/cache.json persisted */
    assert(yami_net_host_sync_once() == true);
    assert(yami_net_is_server_online() == true);
    assert(strcmp(g_ctrl.s0, "大宝") == 0);
    assert(strcmp(g_ctrl.s1, "二宝") == 0);
    assert(g_ctrl.slot == 1);
    assert(g_ctrl.pending_count == 2);
    assert(strcmp(g_ctrl.task_titles[0], "数学口算") == 0);
    assert(strcmp(g_ctrl.pet_name, "卡皮巴拉") == 0);

    char *cached = NULL;
    size_t cached_len = 0;
    assert(yami_storage_read_text("/storage/cache.json", &cached, &cached_len) == ESP_OK);
    assert(cached != NULL && strstr(cached, "卡皮巴拉") != NULL);
    free(cached);

    /* Two consecutive HTTP failures -> server offline -> 15s tick switches to pipeline read-only */
    g_net_http_status = 503;
    g_net_http_err = ESP_FAIL;
    assert(yami_net_host_sync_once() == true);  /* 1st failure tolerates transient glitch */
    assert(yami_net_host_sync_once() == false); /* 2nd consecutive failure marks offline */
    assert(yami_net_is_server_online() == false);

    yami_runtime_host_tick_15s(1765190415LL);
    const yami_voice_engine_t *eng = NULL;
    bool allow_writes = true;
    yami_audio_host_get_engine(&eng, &allow_writes);
    assert(eng == yami_voice_engine_pipeline());
    assert(allow_writes == false);

    /* Simulate reboot while Server stays offline -> cache.json populates UI immediately */
    yami_net_stop();
    yami_runtime_host_reset();
    yami_runtime_host_set_storage_dir(s_full_dir);
    reset_ctrl();
    assert(yami_runtime_start(&g_ctrl, "http://192.168.50.10:8000") == ESP_OK);
    assert(strcmp(g_ctrl.s0, "大宝") == 0);
    assert(strcmp(g_ctrl.task_titles[0], "数学口算") == 0);
    assert(strcmp(g_ctrl.pet_name, "卡皮巴拉") == 0);

    /* Server recovers -> back to server engine */
    g_net_http_status = 200;
    g_net_http_err = ESP_OK;
    assert(yami_net_host_sync_once() == true);
    assert(yami_net_is_server_online() == true);
    yami_runtime_host_tick_15s(1765190430LL);
    yami_audio_host_get_engine(&eng, &allow_writes);
    assert(eng == yami_voice_engine_server());
    assert(allow_writes == true);
}

static void test_full_standalone_banner_and_local_hardware_roundtrip(void)
{
    reset_full_env();

    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    cfg.mode = YAMI_MODE_STANDALONE;
    /* Leave llm_api_key empty to verify LAN IP banner */
    assert(yami_config_save(&cfg) == ESP_OK);

    assert(yami_runtime_start(&g_ctrl, "") == ESP_OK);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_STANDALONE);
    assert(yami_net_is_sync_running() == false);
    assert(strcmp(g_ctrl.banner, "设定: http://192.168.50.77") == 0);

    const yami_voice_engine_t *eng = NULL;
    bool allow_writes = false;
    yami_audio_host_get_engine(&eng, &allow_writes);
    assert(eng == yami_voice_engine_pipeline());
    assert(allow_writes == true);

    /* Add an assignment through local engine and complete it via hardware poll */
    char reply[256] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"口算一页\"}",
        "web", true, reply, sizeof(reply)));

    const yami_local_ui_spy_t *spy = yami_local_host_get_ui_spy();
    assert(spy->pending_count >= 1);
    g_ctrl.pending_task_complete = true;
    snprintf(g_ctrl.pending_complete_id, sizeof(g_ctrl.pending_complete_id), "%s", spy->task_ids[0]);
    yami_runtime_host_poll_hardware();
    assert(g_ctrl.report_completion_calls == 1 && g_ctrl.last_completion_ok == true);
    assert(g_ctrl.last_completion_coins == YAMI_REWARD_HOMEWORK_COINS);

    /* Switch back to Server mode via real yami_web POST /api/config hot-switch callback */
    const char *post_srv = "{\"mode\":\"server\",\"backend_url\":\"http://192.168.50.10:8000\"}";
    yami_web_response_t wresp = {0};
    assert(yami_web_handle_api_request("POST", "/api/config", NULL, post_srv, strlen(post_srv), &wresp) == ESP_OK);
    assert(wresp.status_code == 200);
    assert(strstr(wresp.body, "\"active_mode\":\"server\"") != NULL);
    yami_web_response_free(&wresp);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_SERVER);
    assert(g_ctrl.banner[0] == '\0');
    assert(yami_net_is_sync_running() == true);

    /* Switch back to Standalone via POST /api/config */
    const char *post_sa = "{\"mode\":\"standalone\"}";
    assert(yami_web_handle_api_request("POST", "/api/config", NULL, post_sa, strlen(post_sa), &wresp) == ESP_OK);
    assert(wresp.status_code == 200);
    assert(strstr(wresp.body, "\"active_mode\":\"standalone\"") != NULL);
    yami_web_response_free(&wresp);
    assert(yami_runtime_get_active_mode() == YAMI_ACTIVE_STANDALONE);
    assert(yami_net_is_sync_running() == false);

    yami_net_stop();
    yami_dingtalk_host_reset_state();
}
#endif /* TEST_RUNTIME_FULL */

int main(void)
{
#ifndef TEST_RUNTIME_FULL
    RUN_TEST(test_boot_standalone_unconfigured_banner_and_skip_pairing);
    RUN_TEST(test_boot_server_mode_skips_dingtalk_and_fallback_readonly);
    RUN_TEST(test_hot_switch_drains_and_enforces_mutual_exclusion);
    RUN_TEST(test_standalone_hardware_poll_and_15s_routine_ticker);
    printf("ALL_RUNTIME_BASE_TESTS_PASSED (%d tests)\n", s_tests_run);
#else
    RUN_TEST(test_full_server_cache_mirror_and_offline_restore);
    RUN_TEST(test_full_standalone_banner_and_local_hardware_roundtrip);
    printf("ALL_RUNTIME_FULL_TESTS_PASSED (%d tests)\n", s_tests_run);
#endif
    return 0;
}
