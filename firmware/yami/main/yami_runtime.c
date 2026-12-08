// SPDX-License-Identifier: Apache-2.0
#include "yami_runtime.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "yami_audio.h"
#include "yami_cloud_ai.h"
#include "yami_cloud_tc3.h"
#include "yami_dingtalk.h"
#include "yami_local_engine.h"
#include "yami_net.h"
#include "yami_storage.h"
#include "yami_voice_engine.h"
#include "yami_web.h"

#ifdef YAMI_HOST_TEST
#include <pthread.h>
extern void app_hello_set_home_banner(app_hello_handle_t handle, const char *sub_override);
extern void app_hello_set_pairing_code(app_hello_handle_t handle, const char *formatted_code);
extern int app_hello_get_student_slot(app_hello_handle_t handle);
extern int app_hello_consume_local_pet_feed(app_hello_handle_t handle);
extern int app_hello_consume_local_student_switch(app_hello_handle_t handle);
extern int app_hello_consume_task_page_request(app_hello_handle_t handle);
extern bool app_hello_consume_local_task_complete(app_hello_handle_t handle,
                                                  char *out_assignment_id, size_t out_size);
extern void app_hello_report_task_completion(app_hello_handle_t handle, const char *assignment_id,
                                             bool completed, int coins);
#else
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
static const char *TAG = "yami_runtime";
static SemaphoreHandle_t s_runtime_mutex = NULL;
static portMUX_TYPE s_rt_init_spin = portMUX_INITIALIZER_UNLOCKED;
static bool s_task_started = false;
#endif

#ifdef YAMI_HOST_TEST
static pthread_mutex_t s_runtime_mutex = PTHREAD_MUTEX_INITIALIZER;
static char s_host_storage_dir[160] = {0};
#endif

static app_hello_handle_t s_ctrl = NULL;
static char s_compile_backend_url[128] = {0};
static char s_active_backend_url[128] = {0};
static atomic_int s_active_mode_atom = YAMI_ACTIVE_SERVER;
static bool s_mode_initialized = false;
static volatile bool s_fallback_active = false;
static bool s_banner_needs_ip = false;

#define YAMI_RT_POLL_MS         200
#define YAMI_RT_TICK_DIVISOR    75 /* 75 * 200ms = 15s */
#define YAMI_RT_MAX_DUE_BATCH   4
#define YAMI_RT_MIN_SYNCED      1700000000LL

typedef struct {
    yami_config_t cfg;
    char due_titles[YAMI_RT_MAX_DUE_BATCH][128];
} rt_tick_scratch_t;

static void *rt_alloc(size_t sz)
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

static void rt_lock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_lock(&s_runtime_mutex);
#else
    if (!s_runtime_mutex) {
        SemaphoreHandle_t m = xSemaphoreCreateMutex();
        taskENTER_CRITICAL(&s_rt_init_spin);
        if (!s_runtime_mutex) {
            s_runtime_mutex = m;
            m = NULL;
        }
        taskEXIT_CRITICAL(&s_rt_init_spin);
        if (m) {
            vSemaphoreDelete(m);
        }
    }
    if (s_runtime_mutex) {
        xSemaphoreTake(s_runtime_mutex, portMAX_DELAY);
    }
#endif
}

static void rt_unlock(void)
{
#ifdef YAMI_HOST_TEST
    pthread_mutex_unlock(&s_runtime_mutex);
#else
    if (s_runtime_mutex) {
        xSemaphoreGive(s_runtime_mutex);
    }
#endif
}

static void runtime_update_home_banner_locked(const yami_config_t *cfg)
{
    if (!s_ctrl) {
        return;
    }
    if ((yami_active_mode_t)atomic_load(&s_active_mode_atom) == YAMI_ACTIVE_STANDALONE &&
        cfg && cfg->llm_api_key[0] == '\0') {
        char ip[40] = {0};
        char banner[64] = {0};
        if (yami_net_get_lan_ip(ip, sizeof(ip)) && ip[0] != '\0') {
            snprintf(banner, sizeof(banner), "配置: http://%s", ip);
            s_banner_needs_ip = false;
        } else {
            snprintf(banner, sizeof(banner), "配置: http://yami-device.local");
            s_banner_needs_ip = true;
        }
        app_hello_set_home_banner(s_ctrl, banner);
    } else {
        s_banner_needs_ip = false;
        app_hello_set_home_banner(s_ctrl, "");
    }
}

static void runtime_poll_hardware(void)
{
    if (!s_ctrl) {
        return;
    }
    rt_lock();
    if ((yami_active_mode_t)atomic_load(&s_active_mode_atom) != YAMI_ACTIVE_STANDALONE) {
        rt_unlock();
        return;
    }

    if (s_banner_needs_ip) {
        char ip[40] = {0};
        if (yami_net_get_lan_ip(ip, sizeof(ip)) && ip[0] != '\0') {
            char banner[64] = {0};
            snprintf(banner, sizeof(banner), "配置: http://%s", ip);
            app_hello_set_home_banner(s_ctrl, banner);
            s_banner_needs_ip = false;
        }
    }

    const int task_page = app_hello_consume_task_page_request(s_ctrl);
    if (task_page >= 0) {
        yami_local_set_task_page(task_page);
    }

    char completed_asg[65] = {0};
    if (app_hello_consume_local_task_complete(s_ctrl, completed_asg, sizeof(completed_asg))) {
        int coins = 0;
        bool ok = yami_local_on_hardware_task_complete(completed_asg, &coins);
#ifdef YAMI_HOST_TEST
        /* Target yami_local_on_hardware_task_complete already reports completion via ui_report_completion. */
        app_hello_report_task_completion(s_ctrl, completed_asg, ok, coins);
#else
        (void)ok;
#endif
    }

    const int feed_slot = app_hello_consume_local_pet_feed(s_ctrl);
    if (feed_slot >= 0) {
        yami_local_on_hardware_pet_feed(feed_slot);
    }

    const int new_slot = app_hello_consume_local_student_switch(s_ctrl);
    if (new_slot >= 0) {
        yami_local_on_hardware_student_switch(new_slot);
        yami_voice_engine_pipeline_set_student_slot(new_slot);
    }
    rt_unlock();
}

static void runtime_sync_server_fallback_locked(const yami_config_t *cfg)
{
    const bool online = yami_net_is_server_online();
    if (!online && cfg && cfg->fallback_cloud) {
        int slot = s_ctrl ? app_hello_get_student_slot(s_ctrl) : 0;
        if (slot < 0 || slot > 1) {
            slot = 0;
        }
        yami_voice_engine_pipeline_set_config(cfg, slot);
        yami_audio_set_engine(yami_voice_engine_pipeline(), false);
        s_fallback_active = true;
    } else {
        yami_audio_set_engine(yami_voice_engine_server(), true);
        s_fallback_active = false;
    }
}

static void runtime_tick_15s(int64_t now_epoch)
{
    rt_tick_scratch_t *sc = (rt_tick_scratch_t *)rt_alloc(sizeof(*sc));
    if (!sc) {
        return;
    }

    int due_count = 0;
    bool push_dt = false;

    rt_lock();
    yami_config_load(&sc->cfg, s_compile_backend_url);
    const yami_active_mode_t mode = (yami_active_mode_t)atomic_load(&s_active_mode_atom);

    if (mode == YAMI_ACTIVE_SERVER) {
        runtime_sync_server_fallback_locked(&sc->cfg);
    } else {
        s_fallback_active = false;
        runtime_update_home_banner_locked(&sc->cfg);
        if (yami_time_is_synced() && now_epoch >= YAMI_RT_MIN_SYNCED) {
            yami_local_tick_pet_decay(now_epoch);
            for (int i = 0; i < YAMI_RT_MAX_DUE_BATCH; i++) {
                char r_id[64] = {0};
                if (yami_local_check_due_routines(
                        now_epoch, sc->due_titles[i], sizeof(sc->due_titles[i]),
                        r_id, sizeof(r_id)) != 1) {
                    break;
                }
                due_count++;
            }
            push_dt = (sc->cfg.dt_enabled &&
                       sc->cfg.dt_client_id[0] != '\0' &&
                       sc->cfg.dt_client_secret[0] != '\0');
        }
    }
    rt_unlock();

    for (int i = 0; i < due_count; i++) {
        if (sc->due_titles[i][0] != '\0') {
            (void)yami_audio_speak_text(sc->due_titles[i]);
            if (push_dt) {
                (void)yami_dingtalk_push_alert("芽米作息提醒", sc->due_titles[i]);
            }
        }
    }

    free(sc);
}

#ifndef YAMI_HOST_TEST
static void runtime_task(void *arg)
{
    (void)arg;
    int sub_ticks = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(YAMI_RT_POLL_MS));
        const yami_active_mode_t mode = (yami_active_mode_t)atomic_load(&s_active_mode_atom);
        if (mode == YAMI_ACTIVE_STANDALONE) {
            runtime_poll_hardware();
        } else if (s_fallback_active && yami_net_is_server_online()) {
            runtime_tick_15s((int64_t)time(NULL));
            sub_ticks = 0;
            continue;
        }
        sub_ticks++;
        if (sub_ticks >= YAMI_RT_TICK_DIVISOR) {
            sub_ticks = 0;
            runtime_tick_15s((int64_t)time(NULL));
        }
    }
}
#endif

esp_err_t yami_runtime_apply_mode(void)
{
    yami_config_t *cfg = (yami_config_t *)rt_alloc(sizeof(*cfg));
    if (!cfg) {
        return ESP_ERR_NO_MEM;
    }

    rt_lock();
    yami_config_load(cfg, s_compile_backend_url);

    char eff_backend[128] = {0};
    const yami_active_mode_t next_mode = yami_config_resolve_mode(
        cfg, s_compile_backend_url, eff_backend, sizeof(eff_backend)
    );

    /* Drain any in-flight voice/AI turns before tearing down or switching modes. */
    (void)yami_audio_wait_idle(5000);
    if (yami_cloud_ai_lock(2000)) {
        yami_cloud_ai_unlock();
    }

    if (next_mode == YAMI_ACTIVE_STANDALONE) {
        yami_net_stop();
        yami_dingtalk_stop();

        atomic_store(&s_active_mode_atom, (int)YAMI_ACTIVE_STANDALONE);
        s_fallback_active = false;
        s_active_backend_url[0] = '\0';

        if (s_ctrl) {
            app_hello_set_pairing_code(s_ctrl, "");
        }

        int slot = 0;
        (void)yami_local_get_active_student(&slot, NULL, 0, NULL);
        if (slot < 0 || slot > 1) {
            slot = 0;
        }
        yami_voice_engine_pipeline_set_config(cfg, slot);
        yami_audio_set_engine(yami_voice_engine_pipeline(), true);

        yami_local_bind_ui(s_ctrl);
        yami_local_sync_to_ui(s_ctrl);
        runtime_update_home_banner_locked(cfg);

        if (cfg->dt_enabled && cfg->dt_client_id[0] != '\0' && cfg->dt_client_secret[0] != '\0') {
            (void)yami_dingtalk_start(cfg);
        }
#ifndef YAMI_HOST_TEST
        ESP_LOGI(TAG, "Active mode: STANDALONE (dt=%d, llm_configured=%d)",
                 (int)cfg->dt_enabled, (int)(cfg->llm_api_key[0] != '\0'));
#endif
    } else {
        yami_dingtalk_stop();

        atomic_store(&s_active_mode_atom, (int)YAMI_ACTIVE_SERVER);
        s_fallback_active = false;
        snprintf(s_active_backend_url, sizeof(s_active_backend_url), "%s", eff_backend);
        s_banner_needs_ip = false;
        if (s_ctrl) {
            app_hello_set_home_banner(s_ctrl, "");
        }

        yami_voice_engine_server_set_backend_url(eff_backend);
        int slot = s_ctrl ? app_hello_get_student_slot(s_ctrl) : 0;
        if (slot < 0 || slot > 1) {
            slot = 0;
        }
        yami_voice_engine_pipeline_set_config(cfg, slot);
        yami_audio_set_engine(yami_voice_engine_server(), true);

        (void)yami_net_start_sync(s_ctrl, eff_backend);
#ifndef YAMI_HOST_TEST
        ESP_LOGI(TAG, "Active mode: SERVER (backend=%s, fallback_cloud=%d)",
                 eff_backend, (int)cfg->fallback_cloud);
#endif
    }

    s_mode_initialized = true;
    rt_unlock();
    free(cfg);
    return ESP_OK;
}

esp_err_t yami_runtime_start(app_hello_handle_t ctrl, const char *compile_backend_url)
{
    rt_lock();
    s_ctrl = ctrl;
    snprintf(s_compile_backend_url, sizeof(s_compile_backend_url), "%s",
             compile_backend_url ? compile_backend_url : "");
    rt_unlock();

#ifdef YAMI_HOST_TEST
    const char *storage_dir = s_host_storage_dir[0] ? s_host_storage_dir : "/tmp/yami_rt_host";
    (void)yami_storage_init(storage_dir);
#else
    esp_err_t st_err = yami_storage_init("/storage");
    if (st_err != ESP_OK) {
        ESP_LOGW(TAG, "LittleFS /storage init failed: 0x%x", st_err);
    }
#endif
    (void)yami_local_init("/storage/state.json");
    yami_local_bind_ui(ctrl);
    yami_cloud_ai_init();

    esp_err_t wifi_err = yami_net_wifi_init();
#ifndef YAMI_HOST_TEST
    if (wifi_err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi STA init returned 0x%x; continuing in offline-capable mode", wifi_err);
    }
#else
    (void)wifi_err;
#endif

    yami_time_sntp_start();
    yami_web_set_compile_backend_url(s_compile_backend_url);
    yami_web_set_apply_mode_cb(yami_runtime_apply_mode);
    esp_err_t web_err = yami_web_start();
#ifndef YAMI_HOST_TEST
    if (web_err != ESP_OK) {
        ESP_LOGW(TAG, "yami_web_start failed: 0x%x", web_err);
    }
#else
    (void)web_err;
#endif

    esp_err_t mode_err = yami_runtime_apply_mode();

#ifndef YAMI_HOST_TEST
    if (!s_task_started) {
        if (xTaskCreatePinnedToCore(runtime_task, "yami_runtime", 10240, NULL, 3, NULL, tskNO_AFFINITY) == pdPASS) {
            s_task_started = true;
        } else {
            ESP_LOGE(TAG, "Failed to create yami_runtime task");
        }
    }
#endif

    return mode_err;
}

yami_active_mode_t yami_runtime_get_active_mode(void)
{
    return (yami_active_mode_t)atomic_load(&s_active_mode_atom);
}

bool yami_runtime_get_lan_ip(char *out, size_t cap)
{
    return yami_net_get_lan_ip(out, cap);
}

#ifdef YAMI_HOST_TEST
void yami_runtime_host_tick_15s(int64_t now_epoch)
{
    runtime_tick_15s(now_epoch);
}

void yami_runtime_host_poll_hardware(void)
{
    runtime_poll_hardware();
}

void yami_runtime_host_set_storage_dir(const char *dir)
{
    snprintf(s_host_storage_dir, sizeof(s_host_storage_dir), "%s", dir ? dir : "");
}

void yami_runtime_host_reset(void)
{
    rt_lock();
    s_ctrl = NULL;
    s_compile_backend_url[0] = '\0';
    s_active_backend_url[0] = '\0';
    atomic_store(&s_active_mode_atom, (int)YAMI_ACTIVE_SERVER);
    s_mode_initialized = false;
    s_fallback_active = false;
    s_banner_needs_ip = false;
    s_host_storage_dir[0] = '\0';
    rt_unlock();
}
#endif
