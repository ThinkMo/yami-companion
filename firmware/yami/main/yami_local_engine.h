// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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
#ifndef YAMI_APP_HELLO_HANDLE_DEFINED
#define YAMI_APP_HELLO_HANDLE_DEFINED
typedef struct app_hello *app_hello_handle_t;
#endif
#ifndef YAMI_TASK_PAGE_SIZE
#define YAMI_TASK_PAGE_SIZE 7
#endif
#else
#include "esp_err.h"
#include "app_hello.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define YAMI_MAX_STUDENTS                 2
#define YAMI_MAX_ASSIGNMENTS_PER_STUDENT  30
#define YAMI_MAX_MEMORIES_PER_STUDENT     20
#define YAMI_MEMORY_MAX_BYTES             80
#define YAMI_MAX_DICTATION_WORDS          40
#define YAMI_MAX_ROUTINES                 20

#define YAMI_PET_BREED_COUNT              9
#define YAMI_PET_RECALL_COST              100
#define YAMI_PET_HUNGRY_SEC               259200LL  /* 72h */
#define YAMI_PET_RUNAWAY_SEC              604800LL  /* 168h */
#define YAMI_PET_JOY_SEC                  900LL     /* 15m */

#define YAMI_REWARD_HOMEWORK_COINS        20
#define YAMI_REWARD_CUSTOM_TASK_COINS     15
#define YAMI_REWARD_DICTATION_COINS       20

/** Initialize local business engine from LittleFS/host state file (falls back to default dual-student state on missing/corrupt JSON). */
esp_err_t yami_local_init(const char *state_path);

/** Execute a unified action JSON (from voice tool_calls, DingTalk actions, or Web API). Returns true on success. */
bool yami_local_execute_action(const char *action_json, const char *source, bool allow_writes,
                               char *out_reply, size_t reply_cap);

/** Bind an app_hello controller handle for automatic UI refresh after mutations. */
void yami_local_bind_ui(app_hello_handle_t ctrl);

/** Push current students, active slot, pending tasks page, and pet state to app_hello UI. */
void yami_local_sync_to_ui(app_hello_handle_t ctrl);

/** Set the displayed task page (0-based) for subsequent UI syncs. */
void yami_local_set_task_page(int page);

/** Hardware interaction handlers (Standalone mode). */
void yami_local_on_hardware_student_switch(int slot);
void yami_local_on_hardware_pet_feed(int food_slot);
bool yami_local_on_hardware_task_complete(const char *asg_id, int *out_coins);

/** Apply lazy time decay to all pets based on now_epoch (UTC seconds) and persist if changed. */
void yami_local_tick_pet_decay(int64_t now_epoch);

/**
 * Check for a due routine matching local HH:MM and days_mask (bit 0=Mon .. bit 6=Sun) or once_date.
 * Prevents double-firing on the same local YYYY-MM-DD via last_triggered_ymd.
 * Returns 1 if a routine fired (populating out_title & out_id), 0 if none due.
 */
int yami_local_check_due_routines(int64_t now_epoch, char *out_title, size_t cap,
                                  char *out_id, size_t id_cap);

/** Build compact JSON context (active student, assignments, pet, dictation, memories, routines) for LLM prompts. Caller frees; PSRAM-allocated on target. */
char *yami_local_build_llm_context_json(void);

/** Export portable family bundle matching backend/services/migration.py schema_version: 1 (zero secrets). Caller frees; PSRAM-allocated on target. */
char *yami_local_export_migration_v1(void);

/** Import schema_version: 1 family migration bundle and persist atomically. */
esp_err_t yami_local_import_migration_v1(const char *json_str);

/** Export human-readable Markdown summaries for DingTalk /tasks & pet status. Caller frees. */
char *yami_local_export_tasks_markdown(void);
char *yami_local_export_pet_summary(void);

/** Query active student summary (slot, name, pending homework count). */
bool yami_local_get_active_student(int *out_slot, char *out_name, size_t cap, int *out_pending_count);

/** Downstream JSON exporters for DingTalk commands & Web REST API (/api/...). Caller frees; PSRAM-allocated on target. */
char *yami_local_export_status_json(void);
char *yami_local_export_students_json(void);
char *yami_local_export_assignments_json(int slot);
char *yami_local_export_dictations_json(int slot);
char *yami_local_export_routines_json(void);
char *yami_local_export_pet_json(int slot);

#ifdef YAMI_HOST_TEST
typedef struct {
    int student_names_calls;
    char name0[32];
    char name1[32];

    int student_slot_calls;
    int active_slot;

    int tasks_calls;
    int pending_count;
    int task_page;
    int task_pages;
    char task_titles[YAMI_TASK_PAGE_SIZE][40];
    char task_ids[YAMI_TASK_PAGE_SIZE][65];

    int pet_calls;
    int breed_id;
    char pet_name[32];
    char pet_coins[16];
    char pet_hunger[16];
    char pet_happiness[16];
    int habitat_lv;
    char habitat_name[32];
    bool is_runaway;
    int action_state;

    int enter_hero_calls;

    int pomodoro_calls;
    char pomo_asg_id[65];
    char pomo_title[48];
    int pomo_minutes;

    int report_completion_calls;
    char completed_asg_id[65];
    bool completed_ok;
    int completed_coins;
} yami_local_ui_spy_t;

const yami_local_ui_spy_t *yami_local_host_get_ui_spy(void);
void yami_local_host_reset_ui_spy(void);
void yami_local_host_set_time(int64_t now_epoch);
#endif

#ifdef __cplusplus
}
#endif
