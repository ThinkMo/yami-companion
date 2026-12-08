// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_hello *app_hello_handle_t;

typedef struct {
    uint32_t count;
    bool celebrating;
    esp_gsp_err_t last_error;
} app_hello_snapshot_t;

typedef enum {
    YAMI_KEY_LEFT_TAP = 0,
    YAMI_KEY_LEFT_HOLD,
    YAMI_KEY_RIGHT_TAP,
    YAMI_KEY_RIGHT_HOLD,
} yami_key_event_t;

typedef enum {
    YAMI_VOICE_IDLE = 0,
    YAMI_VOICE_LISTENING = 1,
    YAMI_VOICE_THINKING = 2,
    YAMI_VOICE_SPEAKING = 3,
    YAMI_VOICE_ERROR = 4,
} yami_voice_state_t;

esp_gsp_err_t app_hello_create(esp_gsp_handle_t ui, app_hello_handle_t *out_handle);
esp_gsp_err_t app_hello_read(app_hello_handle_t handle, app_hello_snapshot_t *out_snapshot);
esp_gsp_err_t app_hello_destroy(app_hello_handle_t *handle);

/** Thread-safe 2-button gesture input from Interaction Module. */
void app_hello_post_key_event(app_hello_handle_t handle, yami_key_event_t ev);

/** Legacy wrapper for short press. */
void app_hello_post_key(app_hello_handle_t handle, bool is_right);

/** Thread-safe voice state overlay (0=idle, 1=listening, 2=speaking). */
void app_hello_set_voice_state(app_hello_handle_t handle, yami_voice_state_t state);

/** Thread-safe read of current page index for syncing LEDs. */
uint8_t app_hello_get_page(app_hello_handle_t handle);

/** Show the pairing page with the issued code. An empty string closes it after binding. */
void app_hello_set_pairing_code(app_hello_handle_t handle, const char *formatted_code);

/** Thread-safe Home sub_line banner override (e.g. LAN setup URL when unconfigured); pass ""/NULL to clear. */
void app_hello_set_home_banner(app_hello_handle_t handle, const char *sub_override);

/** Thread-safe toast of current speaker volume percentage (e.g. 82) on the sub_line. */
void app_hello_show_volume(app_hello_handle_t handle, int volume_percent);

/** Thread-safe update of the two student names synced from Guardian Web. */
void app_hello_set_student_names(app_hello_handle_t handle, const char *name0, const char *name1);

#define YAMI_TASK_PAGE_SIZE 7

/** Thread-safe sync of one task page and the total pending count. */
void app_hello_set_tasks(app_hello_handle_t handle, int pending_count, int page, int page_count,
                         const char *titles[YAMI_TASK_PAGE_SIZE],
                         const char *assignment_ids[YAMI_TASK_PAGE_SIZE]);
int app_hello_consume_task_page_request(app_hello_handle_t handle);

/** Copies the assignment that was selected when the current focus session began. */
void app_hello_get_submission_assignment(app_hello_handle_t handle, char *out, size_t out_size);
bool app_hello_focus_is_dictation(app_hello_handle_t handle);

/** Thread-safe sync of active student slot (0 or 1) from backend (e.g. voice switch_student tool). */
void app_hello_set_student_slot(app_hello_handle_t handle, int slot);
int app_hello_get_student_slot(app_hello_handle_t handle);
bool app_hello_is_home(app_hello_handle_t handle);

/** Returns >= 0 (new slot 0 or 1) once when the user physically switched student via hardware button; else -1. */
int app_hello_consume_local_student_switch(app_hello_handle_t handle);

/** Returns >= 0 (food slot 0..2) once when the user physically fed the pet via Right Tap in Pet House; else -1. */
int app_hello_consume_local_pet_feed(app_hello_handle_t handle);

/** Thread-safe update of the active student's Pet House state (breed 0..8, name, stats, habitat Lv.1..4, runaway & action state). */
void app_hello_set_pet(app_hello_handle_t handle, int breed_id, const char *pet_name,
                       const char *coins, const char *hunger, const char *happiness,
                       int habitat_lv, const char *habitat_name,
                       bool is_runaway, int action_state);

/** Thread-safe jump to Pet House page with feeding/heart celebration animation. */
void app_hello_enter_hero_page(app_hello_handle_t handle);

/** Thread-safe start of a Pomodoro focus timer (from voice command or backend WS). */
void app_hello_start_pomodoro(app_hello_handle_t handle, const char *assignment_id,
                              const char *title, int minutes);

/** Returns true once when the child explicitly marks the selected assignment complete. */
bool app_hello_consume_local_task_complete(app_hello_handle_t handle,
                                           char *out_assignment_id, size_t out_size);
void app_hello_report_task_completion(app_hello_handle_t handle, const char *assignment_id,
                                      bool completed, int coins);

#ifdef __cplusplus
}
#endif
