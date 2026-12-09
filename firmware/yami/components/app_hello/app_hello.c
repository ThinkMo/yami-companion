// SPDX-License-Identifier: Apache-2.0

#include "app_hello.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"

#define GSP_BUNDLE_ENABLE_RAW_IDS
#include "bundle_gsp.h"
#include "yami_pet_gfx.h"

typedef enum {
    YAMI_PAGE_HOME = 0,
    YAMI_PAGE_TASKS = 1,
    YAMI_PAGE_FOCUS = 2,
    YAMI_PAGE_CHEER = 3,
    YAMI_PAGE_PAIR = 4,
    YAMI_PAGE_HERO = 5,
    YAMI_PAGE_POMO_PICK = 6,
} yami_page_t;

static const int POMO_PRESETS[5] = {15, 20, 25, 30, 0};

struct app_hello {
    esp_gsp_handle_t ui;
    void *poll_timer;
    atomic_int pending_left_tap;
    atomic_int pending_left_hold;
    atomic_int pending_right_tap;
    atomic_int pending_pair_update;
    char pending_pair_code[16];
    atomic_int home_banner_dirty;
    char pending_home_banner[64];
    char home_banner[64];
    atomic_int pending_voice_state;
    atomic_int voice_dirty;
    atomic_int pending_volume;
    atomic_int volume_dirty;
    atomic_int names_dirty;
    atomic_int tasks_dirty;
    atomic_int hero_dirty;
    atomic_int pending_hero_jump;
    atomic_int pending_remote_slot;
    atomic_int remote_slot_dirty;
    atomic_int local_slot_pushed;
    atomic_int local_feed_slot_pushed;
    uint32_t anim_tick;
    int breakthrough_ticks;
    int last_ring_val;
    char student_names[2][24];
    char task_titles[YAMI_TASK_PAGE_SIZE][40];
    char task_assignments[YAMI_TASK_PAGE_SIZE][65];
    char visible_assignment[65];
    char visible_title[40];
    char focus_assignment[65];
    char focus_title[40];
    bool visible_dictation;
    atomic_bool focus_dictation;
    int pomo_preset_idx;
    int pomo_total_sec;
    int pomo_rem_sec;
    TickType_t pomo_end_tick;
    bool pomo_active;
    atomic_int pending_pomo_start;
    int pending_pomo_minutes;
    char pending_pomo_id[65];
    char pending_pomo_title[40];
    atomic_int local_complete_pushed;
    atomic_int completion_result;
    bool completion_pending;
    bool completion_failed;
    int completion_coins;
    char local_complete_id[65];
    char completion_result_id[65];
    int task_count;
    atomic_int pending_count;
    int task_page;
    int task_pages;
    atomic_int requested_task_page;
    char pet_name[24];
    char pet_coins[12];
    char pet_hunger[12];
    char pet_happy[12];
    char pet_habitat_name[28];
    bool pet_show_tip;
    yami_pet_state_t pet;
    char pair_code_buf[16];
    atomic_uint_fast8_t current_page;
    atomic_int student;
    int task_idx;
    yami_voice_state_t voice_state;
    TickType_t voice_error_until;
    uint32_t count;
    esp_gsp_err_t last_error;
};

static portMUX_TYPE s_task_lock = portMUX_INITIALIZER_UNLOCKED;

static void remember_error(struct app_hello *s, esp_gsp_err_t err)
{
    if (err != ESP_GSP_OK) {
        s->last_error = err;
    }
}

static void set_pose(struct app_hello *s, int pose)
{
    /* 0=ready, 1=listen, 2=hint, 3=cheer */
    remember_error(s, gsp_hello_pose_ready_set_visible(s->ui, pose == 0));
    remember_error(s, gsp_hello_pose_listen_set_visible(s->ui, pose == 1));
    remember_error(s, gsp_hello_pose_hint_set_visible(s->ui, pose == 2));
    remember_error(s, gsp_hello_pose_cheer_set_visible(s->ui, pose == 3));
}

static void set_bottom_hints(struct app_hello *s, const char *left_text, const char *right_text)
{
    const bool has_left = left_text && left_text[0] != '\0';
    const bool has_right = right_text && right_text[0] != '\0';
    remember_error(s, gsp_hello_left_btn_bg_set_visible(s->ui, has_left));
    remember_error(s, gsp_hello_left_hint_set_text(s->ui, has_left ? left_text : ""));
    remember_error(s, gsp_hello_right_btn_bg_set_visible(s->ui, has_right));
    remember_error(s, gsp_hello_right_hint_set_text(s->ui, has_right ? right_text : ""));
}

static void render_ui(struct app_hello *s)
{
    const char *stu_name = s->student_names[s->student == 0 ? 0 : 1];

    /* Voice overlay takes top priority on ANY page */
    if (s->voice_state == YAMI_VOICE_LISTENING) {
        remember_error(s, gsp_hello_town_layer_set_visible(s->ui, false));
        set_pose(s, 1);
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "芽米 · 倾听中"));
        remember_error(s, gsp_hello_mode_tag_set_text(s->ui, "语音"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, "我在听，请说"));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, ""));
        set_bottom_hints(s, "返回", "倾听中");
        return;
    }
    if (s->voice_state == YAMI_VOICE_THINKING) {
        remember_error(s, gsp_hello_town_layer_set_visible(s->ui, false));
        set_pose(s, 2);
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "芽米 · 思考中"));
        remember_error(s, gsp_hello_mode_tag_set_text(s->ui, "语音"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, "芽米思考中"));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, ""));
        set_bottom_hints(s, "返回", "思考中");
        return;
    }
    if (s->voice_state == YAMI_VOICE_SPEAKING) {
        remember_error(s, gsp_hello_town_layer_set_visible(s->ui, false));
        set_pose(s, 3);
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "芽米 · 回答中"));
        remember_error(s, gsp_hello_mode_tag_set_text(s->ui, "语音"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, "芽米回答中"));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, ""));
        set_bottom_hints(s, "返回", "回答中");
        return;
    }
    if (s->voice_state == YAMI_VOICE_ERROR) {
        remember_error(s, gsp_hello_town_layer_set_visible(s->ui, false));
        set_pose(s, 2);
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "芽米"));
        remember_error(s, gsp_hello_mode_tag_set_text(s->ui, "语音"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, "请重试"));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, ""));
        set_bottom_hints(s, "返回", "倾听");
        return;
    }

    const yami_page_t page = (yami_page_t)atomic_load(&s->current_page);
    remember_error(s, gsp_hello_town_layer_set_visible(s->ui, page == YAMI_PAGE_HERO));
    remember_error(s, gsp_hello_mode_tag_set_text(s->ui, stu_name));

    switch (page) {
    case YAMI_PAGE_HOME: {
        set_pose(s, 0);
        char title[32];
        char sub[64];
        snprintf(title, sizeof(title), "你好，%s", stu_name);
        if (s->home_banner[0] != '\0') {
            snprintf(sub, sizeof(sub), "%s", s->home_banner);
        } else if (s->pending_count > 0) {
            snprintf(sub, sizeof(sub), "今日 %d 项待完成作业", s->pending_count);
        } else {
            snprintf(sub, sizeof(sub), "今日作业全完成");
        }
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "芽米学习伙伴"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, title));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, sub));
        set_bottom_hints(s, "宠物小屋", "今日作业");
        break;
    }
    case YAMI_PAGE_TASKS: {
        set_pose(s, 0);
        portENTER_CRITICAL(&s_task_lock);
        if (s->task_count <= 0) {
            portEXIT_CRITICAL(&s_task_lock);
            remember_error(s, gsp_hello_status_label_set_text(s->ui, "今日作业"));
            remember_error(s, gsp_hello_main_title_set_text(s->ui, "今日作业全完成！"));
            remember_error(s, gsp_hello_sub_line_set_text(s->ui, "太棒了，去宠物小屋玩吧"));
            set_bottom_hints(s, "返回主页", "宠物小屋");
            break;
        }
        if (s->task_idx >= s->task_count) {
            s->task_idx = 0;
        }
        char tsub[48];
        const int item_number = s->task_page * YAMI_TASK_PAGE_SIZE + s->task_idx + 1;
        const bool last = s->task_idx == s->task_count - 1;
        const char *next_label = last && s->task_pages > 1 ? "下一页" :
                                 s->task_count > 1 ? "下一项" : "返回主页";
        snprintf(tsub, sizeof(tsub), "第 %d / %d 项", item_number, s->pending_count);
        char title[40];
        memcpy(title, s->task_titles[s->task_idx], sizeof(title));
        memcpy(s->visible_title, title, sizeof(s->visible_title));
        memcpy(s->visible_assignment, s->task_assignments[s->task_idx], sizeof(s->visible_assignment));
        s->visible_dictation = !s->visible_assignment[0] && strstr(title, "语音听写") != NULL;
        portEXIT_CRITICAL(&s_task_lock);
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "今日作业"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, title));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, tsub));
        set_bottom_hints(s, next_label, s->visible_dictation ? "开始听写" : "定番茄钟");
        break;
    }
    case YAMI_PAGE_POMO_PICK: {
        set_pose(s, 0);
        const int mins = POMO_PRESETS[s->pomo_preset_idx % 5];
        char ptitle[32];
        if (mins > 0) {
            snprintf(ptitle, sizeof(ptitle), "%d 分钟", mins);
        } else {
            snprintf(ptitle, sizeof(ptitle), "自由计时");
        }
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "番茄专注计时"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, ptitle));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, "设定专注番茄钟时长"));
        set_bottom_hints(s, "换时长", "开始专注");
        break;
    }
    case YAMI_PAGE_FOCUS:
        if (atomic_load(&s->focus_dictation)) {
            set_pose(s, 1);
            remember_error(s, gsp_hello_status_label_set_text(s->ui, "语音听写"));
            remember_error(s, gsp_hello_main_title_set_text(s->ui, "开始听写"));
            remember_error(s, gsp_hello_sub_line_set_text(s->ui, "长按右键说出听写口令"));
            set_bottom_hints(s, "", "返回 · 长按说话");
        } else {
            set_pose(s, 2);
            if (s->completion_pending || s->completion_failed) {
                remember_error(s, gsp_hello_status_label_set_text(s->ui, "作业完成确认"));
                remember_error(s, gsp_hello_main_title_set_text(s->ui,
                               s->completion_pending ? "正在同步" : "同步失败"));
                remember_error(s, gsp_hello_sub_line_set_text(s->ui,
                               s->completion_pending ? "请稍候" : "请重试或重新选作业"));
            } else if (s->pomo_active && s->pomo_total_sec > 0) {
                char clock_buf[24];
                const int rem = s->pomo_rem_sec > 0 ? s->pomo_rem_sec : 0;
                snprintf(clock_buf, sizeof(clock_buf), "%02d:%02d", rem / 60, rem % 60);
                remember_error(s, gsp_hello_status_label_set_text(s->ui, "番茄倒计时"));
                remember_error(s, gsp_hello_main_title_set_text(s->ui, clock_buf));
                remember_error(s, gsp_hello_sub_line_set_text(s->ui, "专注写作业 · 加油"));
            } else if (s->pomo_total_sec > 0) {
                remember_error(s, gsp_hello_status_label_set_text(s->ui, "番茄钟到点"));
                remember_error(s, gsp_hello_main_title_set_text(s->ui, "计时结束"));
                remember_error(s, gsp_hello_sub_line_set_text(s->ui, "写完后请确认"));
            } else {
                remember_error(s, gsp_hello_status_label_set_text(s->ui, "专注中"));
                remember_error(s, gsp_hello_main_title_set_text(s->ui, "专注写作业"));
                remember_error(s, gsp_hello_sub_line_set_text(s->ui, "自由计时进行中"));
            }
            set_bottom_hints(s, "拍题提示", s->completion_pending ? "" :
                             s->focus_assignment[0] ? "完成作业" : "结束专注");
        }
        break;
    case YAMI_PAGE_CHEER: {
        set_pose(s, 3);
        char reward[40];
        if (s->completion_coins > 0) {
            snprintf(reward, sizeof(reward), "太棒了 · 宠粮币+%d", s->completion_coins);
        } else {
            snprintf(reward, sizeof(reward), "作业完成");
        }
        remember_error(s, gsp_hello_status_label_set_text(s->ui, reward));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, "完成了！"));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, "今日任务已完成"));
        set_bottom_hints(s, "继续作业", "宠物小屋");
        break;
    }
    case YAMI_PAGE_HERO: {
        /* Full-screen 480x480 Polaroid Pet House UI: hide legacy labels and bottom hint buttons */
        remember_error(s, gsp_hello_status_label_set_text(s->ui, ""));
        remember_error(s, gsp_hello_mode_tag_set_text(s->ui, ""));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, ""));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, ""));
        set_bottom_hints(s, "", "");
        (void)esp_gsp_canvas_invalidate(s->ui, GSP_HELLO_BIND_TOWN_CANVAS);
        break;
    }
    case YAMI_PAGE_PAIR:
        set_pose(s, 0);
        remember_error(s, gsp_hello_status_label_set_text(s->ui, "绑定设备"));
        remember_error(s, gsp_hello_mode_tag_set_text(s->ui, "配对"));
        remember_error(s, gsp_hello_main_title_set_text(s->ui, s->pair_code_buf));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, "家长端输入此配对码"));
        set_bottom_hints(s, "左:返回主页", "右:返回 · 长按说话");
        break;
    }
}

static void show_page(struct app_hello *s, yami_page_t page)
{
    atomic_store(&s->current_page, (uint8_t)page);
    render_ui(s);
}

static void handle_left_tap(struct app_hello *s)
{
    s->count++;
    /* If voice overlay is active, Left Tap cleanly returns to idle screen */
    if (s->voice_state != YAMI_VOICE_IDLE) {
        s->voice_state = YAMI_VOICE_IDLE;
        render_ui(s);
        return;
    }
    const yami_page_t page = (yami_page_t)atomic_load(&s->current_page);
    switch (page) {
    case YAMI_PAGE_HOME:
        /* Left Tap on Home enters Yami Pet House directly! */
        show_page(s, YAMI_PAGE_HERO);
        break;
    case YAMI_PAGE_TASKS: {
        portENTER_CRITICAL(&s_task_lock);
        const bool next_page = s->task_pages > 1 && s->task_idx >= s->task_count - 1;
        const bool go_home = s->task_count <= 1 && !next_page;
        if (next_page) {
            atomic_store(&s->requested_task_page, (s->task_page + 1) % s->task_pages);
        } else if (!go_home) {
            s->task_idx = (s->task_idx + 1) % s->task_count;
        }
        portEXIT_CRITICAL(&s_task_lock);
        if (go_home) {
            show_page(s, YAMI_PAGE_HOME);
        } else if (!next_page) {
            render_ui(s);
        }
        break;
    }
    case YAMI_PAGE_HERO:
        /* Left Tap on Pet Page cycles the 3 food items */
        yami_pet_cycle_food_slot(&s->pet);
        render_ui(s);
        break;
    case YAMI_PAGE_POMO_PICK:
        s->pomo_preset_idx = (s->pomo_preset_idx + 1) % 5;
        render_ui(s);
        break;
    case YAMI_PAGE_FOCUS:
        set_pose(s, 2);
        break;
    case YAMI_PAGE_CHEER:
        show_page(s, YAMI_PAGE_TASKS);
        break;
    case YAMI_PAGE_PAIR:
        show_page(s, YAMI_PAGE_HOME);
        break;
    }
}

static void handle_left_hold(struct app_hello *s)
{
    /* Clean 2-Key Rule:
     * - On Home / Tasks / Cheer: Left Hold enters《芽米宠物小屋》(YAMI_PAGE_HERO)
     * - On《芽米宠物小屋》(YAMI_PAGE_HERO): Left Hold returns to Home (YAMI_PAGE_HOME)
     * - On Focus (YAMI_PAGE_FOCUS): Left Hold steps back to Homework Tasks (YAMI_PAGE_TASKS)
     * Never jumps to YAMI_PAGE_PAIR ("等待联网")! */
    s->count++;
    if (s->voice_state != YAMI_VOICE_IDLE) {
        s->voice_state = YAMI_VOICE_IDLE;
        render_ui(s);
        return;
    }
    const yami_page_t page = (yami_page_t)atomic_load(&s->current_page);
    switch (page) {
    case YAMI_PAGE_HOME:
    case YAMI_PAGE_TASKS:
    case YAMI_PAGE_CHEER:
        show_page(s, YAMI_PAGE_HERO);
        break;
    case YAMI_PAGE_POMO_PICK:
    case YAMI_PAGE_FOCUS:
        s->pomo_active = false;
        s->completion_pending = false;
        s->completion_failed = false;
        show_page(s, YAMI_PAGE_TASKS);
        break;
    case YAMI_PAGE_HERO:
    case YAMI_PAGE_PAIR:
    default:
        show_page(s, YAMI_PAGE_HOME);
        break;
    }
}

static void handle_right_tap(struct app_hello *s)
{
    s->count++;
    const yami_page_t page = (yami_page_t)atomic_load(&s->current_page);
    switch (page) {
    case YAMI_PAGE_HOME:
        show_page(s, YAMI_PAGE_TASKS);
        break;
    case YAMI_PAGE_TASKS:
        if (s->task_count <= 0) {
            show_page(s, YAMI_PAGE_HERO);
            break;
        }
        portENTER_CRITICAL(&s_task_lock);
        memcpy(s->focus_assignment, s->visible_assignment, sizeof(s->focus_assignment));
        memcpy(s->focus_title, s->visible_title, sizeof(s->focus_title));
        atomic_store(&s->focus_dictation, s->visible_dictation);
        portEXIT_CRITICAL(&s_task_lock);
        if (s->visible_dictation) {
            s->pomo_active = false;
            show_page(s, YAMI_PAGE_FOCUS);
        } else {
            s->pomo_preset_idx = 2; /* Default 25 min Pomodoro */
            show_page(s, YAMI_PAGE_POMO_PICK);
        }
        break;
    case YAMI_PAGE_POMO_PICK: {
        const int mins = POMO_PRESETS[s->pomo_preset_idx % 5];
        s->completion_pending = false;
        s->completion_failed = false;
        if (mins > 0) {
            s->pomo_total_sec = mins * 60;
            s->pomo_rem_sec = s->pomo_total_sec;
            s->pomo_end_tick = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)s->pomo_total_sec * 1000U);
            s->pomo_active = true;
        } else {
            s->pomo_total_sec = 0;
            s->pomo_rem_sec = 0;
            s->pomo_active = false;
        }
        show_page(s, YAMI_PAGE_FOCUS);
        break;
    }
    case YAMI_PAGE_FOCUS:
        if (s->completion_pending) {
            break;
        }
        s->pomo_active = false;
        if (atomic_load(&s->focus_dictation) || !s->focus_assignment[0]) {
            show_page(s, YAMI_PAGE_TASKS);
        } else {
            portENTER_CRITICAL(&s_task_lock);
            strlcpy(s->local_complete_id, s->focus_assignment, sizeof(s->local_complete_id));
            portEXIT_CRITICAL(&s_task_lock);
            s->completion_pending = true;
            s->completion_failed = false;
            atomic_store(&s->local_complete_pushed, 1);
            render_ui(s);
        }
        break;
    case YAMI_PAGE_CHEER:
        show_page(s, YAMI_PAGE_HERO);
        break;
    case YAMI_PAGE_HERO: {
        int cur_coins = atoi(s->pet_coins);
        if (s->pet.is_runaway) {
            if (cur_coins >= 100) {
                cur_coins -= 100;
                snprintf(s->pet_coins, sizeof(s->pet_coins), "%d", cur_coins);
                snprintf(s->pet_hunger, sizeof(s->pet_hunger), "65");
                snprintf(s->pet_happy, sizeof(s->pet_happy), "75");
                yami_pet_set_stats(&s->pet, 65, 75, 1);
                yami_pet_set_coins_and_state(&s->pet, cur_coins, false, PET_ACTION_EATING_JOY);
                yami_pet_trigger_feed_anim(&s->pet);
                atomic_store(&s->local_feed_slot_pushed, 99);
            } else {
                yami_pet_show_notice(&s->pet, 2, 40);
            }
            render_ui(s);
            break;
        }
        const int slot = s->pet.food_slot;
        const int cost = (slot == 1) ? 20 : ((slot == 2) ? 15 : 10);
        if (cur_coins >= cost) {
            cur_coins -= cost;
            int hg = atoi(s->pet_hunger) + ((slot == 1) ? 45 : ((slot == 2) ? 15 : 25));
            int hp = atoi(s->pet_happy)  + ((slot == 1) ? 35 : ((slot == 2) ? 30 : 15));
            if (hg > 100) hg = 100;
            if (hp > 100) hp = 100;
            snprintf(s->pet_coins, sizeof(s->pet_coins), "%d", cur_coins);
            snprintf(s->pet_hunger, sizeof(s->pet_hunger), "%d", hg);
            snprintf(s->pet_happy, sizeof(s->pet_happy), "%d", hp);
            yami_pet_set_stats(&s->pet, hg, hp, 1);
            yami_pet_set_coins_and_state(&s->pet, cur_coins, false, PET_ACTION_EATING_JOY);
            yami_pet_trigger_feed_anim(&s->pet);
            atomic_store(&s->local_feed_slot_pushed, slot);
        } else {
            yami_pet_show_notice(&s->pet, 1, 40);
        }
        render_ui(s);
        break;
    }
    case YAMI_PAGE_PAIR:
        show_page(s, YAMI_PAGE_HOME);
        break;
    }
}

static void poll_keys_cb(esp_gsp_handle_t gsp, void *user_data)
{
    (void)gsp;
    struct app_hello *s = (struct app_hello *)user_data;
    if (!s) {
        return;
    }
    if (atomic_exchange(&s->pending_pair_update, 0)) {
        portENTER_CRITICAL(&s_task_lock);
        memcpy(s->pair_code_buf, s->pending_pair_code, sizeof(s->pair_code_buf));
        portEXIT_CRITICAL(&s_task_lock);
        if (s->pair_code_buf[0]) {
            show_page(s, YAMI_PAGE_PAIR);
        } else if (atomic_load(&s->current_page) == YAMI_PAGE_PAIR) {
            show_page(s, YAMI_PAGE_HOME);
        }
    }
    if (atomic_exchange(&s->voice_dirty, 0)) {
        s->voice_state = (yami_voice_state_t)atomic_load(&s->pending_voice_state);
        if (s->voice_state == YAMI_VOICE_ERROR) {
            s->voice_error_until = xTaskGetTickCount() + pdMS_TO_TICKS(3000);
        }
        render_ui(s);
    } else if (s->voice_state == YAMI_VOICE_ERROR &&
               (int32_t)(xTaskGetTickCount() - s->voice_error_until) >= 0) {
        s->voice_state = YAMI_VOICE_IDLE;
        render_ui(s);
    }
    if (atomic_exchange(&s->remote_slot_dirty, 0)) {
        const int rslot = atomic_load(&s->pending_remote_slot);
        if (rslot != s->student && (rslot == 0 || rslot == 1)) {
            s->student = rslot;
            s->pomo_active = false;
            s->completion_pending = false;
            s->completion_failed = false;
            show_page(s, YAMI_PAGE_HOME);
        }
    }
    if (atomic_exchange(&s->pending_pomo_start, 0)) {
        s->completion_pending = false;
        s->completion_failed = false;
        portENTER_CRITICAL(&s_task_lock);
        strlcpy(s->focus_assignment, s->pending_pomo_id, sizeof(s->focus_assignment));
        strlcpy(s->focus_title, s->pending_pomo_title, sizeof(s->focus_title));
        const int pmins = s->pending_pomo_minutes;
        portEXIT_CRITICAL(&s_task_lock);
        atomic_store(&s->focus_dictation, false);
        if (pmins > 0) {
            s->pomo_total_sec = pmins * 60;
            s->pomo_rem_sec = s->pomo_total_sec;
            s->pomo_end_tick = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)s->pomo_total_sec * 1000U);
            s->pomo_active = true;
        } else {
            s->pomo_total_sec = 0;
            s->pomo_rem_sec = 0;
            s->pomo_active = false;
        }
        show_page(s, YAMI_PAGE_FOCUS);
    }
    portENTER_CRITICAL(&s_task_lock);
    const int completion = atomic_exchange(&s->completion_result, 0);
    const bool matching_receipt = strcmp(s->completion_result_id, s->focus_assignment) == 0;
    portEXIT_CRITICAL(&s_task_lock);
    if (completion && s->completion_pending && matching_receipt) {
        s->completion_pending = false;
        s->completion_failed = completion < 0;
        if (s->completion_failed) {
            render_ui(s);
        } else {
            s->completion_coins = completion - 1;
            show_page(s, YAMI_PAGE_CHEER);
        }
    }
    if (atomic_exchange(&s->pending_hero_jump, 0)) {
        s->breakthrough_ticks = 45;
        yami_pet_trigger_feed_anim(&s->pet);
        s->pet_show_tip = false;
        show_page(s, YAMI_PAGE_HERO);
    }
    bool banner_changed = false;
    if (atomic_exchange(&s->home_banner_dirty, 0)) {
        portENTER_CRITICAL(&s_task_lock);
        if (strcmp(s->home_banner, s->pending_home_banner) != 0) {
            memcpy(s->home_banner, s->pending_home_banner, sizeof(s->home_banner));
            banner_changed = true;
        }
        portEXIT_CRITICAL(&s_task_lock);
    }
    if (banner_changed || atomic_exchange(&s->names_dirty, 0) ||
        atomic_exchange(&s->tasks_dirty, 0) || atomic_exchange(&s->hero_dirty, 0)) {
        render_ui(s);
    }

    /* 20 FPS live 2D pixel-art Pet House animation engine + voice pulse ring */
    s->anim_tick++;
    int target_ring = 0;
    const yami_page_t cur_pg = (yami_page_t)atomic_load(&s->current_page);
    if (cur_pg == YAMI_PAGE_HERO && s->voice_state == YAMI_VOICE_IDLE) {
        if ((s->anim_tick % 4) == 0) {
            yami_pet_tick(&s->pet);
            (void)esp_gsp_canvas_invalidate(s->ui, GSP_HELLO_BIND_TOWN_CANVAS);
        }
    } else if (cur_pg == YAMI_PAGE_POMO_PICK && s->voice_state == YAMI_VOICE_IDLE) {
        const int mins = POMO_PRESETS[s->pomo_preset_idx % 5];
        target_ring = mins > 0 ? (mins * 100) / 30 : 0;
    } else if (cur_pg == YAMI_PAGE_FOCUS && s->voice_state == YAMI_VOICE_IDLE &&
               !atomic_load(&s->focus_dictation) && s->pomo_active && s->pomo_total_sec > 0) {
        const TickType_t now_tick = xTaskGetTickCount();
        int rem_sec = 0;
        if ((int32_t)(s->pomo_end_tick - now_tick) > 0) {
            rem_sec = (int)((s->pomo_end_tick - now_tick) / configTICK_RATE_HZ) + 1;
            if (rem_sec > s->pomo_total_sec) {
                rem_sec = s->pomo_total_sec;
            }
        }
        if (rem_sec != s->pomo_rem_sec) {
            s->pomo_rem_sec = rem_sec;
            if (rem_sec <= 0) {
                s->pomo_active = false;
                render_ui(s);
            } else {
                char clock_buf[24];
                snprintf(clock_buf, sizeof(clock_buf), "%02d:%02d", rem_sec / 60, rem_sec % 60);
                remember_error(s, gsp_hello_main_title_set_text(s->ui, clock_buf));
            }
        }
        /* Countdown ring starts at 100% (full circle) and shrinks smoothly to 0% */
        target_ring = rem_sec > 0 ? ((rem_sec * 100 + s->pomo_total_sec - 1) / s->pomo_total_sec) : 0;
    } else if (s->voice_state != YAMI_VOICE_IDLE && s->voice_state != YAMI_VOICE_ERROR) {
        const int phase = (int)(s->anim_tick % 32);
        const int tri = phase < 16 ? phase : (32 - phase);
        target_ring = 20 + (tri * 75) / 16;
    }
    if (target_ring != s->last_ring_val) {
        s->last_ring_val = target_ring;
        remember_error(s, gsp_hello_hero_ring_set_value(s->ui, target_ring));
    }
    if (atomic_exchange(&s->volume_dirty, 0)) {
        char vol_text[64];
        snprintf(vol_text, sizeof(vol_text), "当前音量 %d%%", atomic_load(&s->pending_volume));
        remember_error(s, gsp_hello_sub_line_set_text(s->ui, vol_text));
    }
    if (atomic_exchange(&s->pending_left_hold, 0)) {
        handle_left_hold(s);
    }
    if (atomic_exchange(&s->pending_left_tap, 0)) {
        handle_left_tap(s);
    }
    if (atomic_exchange(&s->pending_right_tap, 0)) {
        handle_right_tap(s);
    }
}

esp_gsp_err_t app_hello_create(esp_gsp_handle_t ui, app_hello_handle_t *out_handle)
{
    if (!ui || !out_handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_hello *s = calloc(1, sizeof(*s));
    if (!s) {
        return ESP_GSP_ERR_NO_MEM;
    }
    s->ui = ui;
    atomic_store(&s->local_slot_pushed, -1);
    atomic_store(&s->local_feed_slot_pushed, -1);
    atomic_store(&s->requested_task_page, -1);
    snprintf(s->student_names[0], sizeof(s->student_names[0]), "小禾");
    snprintf(s->student_names[1], sizeof(s->student_names[1]), "乐乐");
    s->task_pages = 1;
    snprintf(s->pet_name, sizeof(s->pet_name), "暖暖");
    snprintf(s->pet_coins, sizeof(s->pet_coins), "45");
    snprintf(s->pet_hunger, sizeof(s->pet_hunger), "75");
    snprintf(s->pet_happy, sizeof(s->pet_happy), "80");
    snprintf(s->pet_habitat_name, sizeof(s->pet_habitat_name), "温暖小狗窝");
    s->pet_show_tip = false;
    yami_pet_init(&s->pet);
    (void)esp_gsp_canvas_set_draw_cb(ui, GSP_HELLO_BIND_TOWN_CANVAS, yami_pet_draw_cb, &s->pet);
    snprintf(s->pair_code_buf, sizeof(s->pair_code_buf), "等待联网");

    s->poll_timer = esp_gsp_timer_create(ui, 30, poll_keys_cb, s);
    if (!s->poll_timer) {
        free(s);
        return ESP_GSP_ERR_NO_MEM;
    }

    show_page(s, YAMI_PAGE_HOME);
    *out_handle = s;
    return ESP_GSP_OK;
}

esp_gsp_err_t app_hello_read(app_hello_handle_t handle, app_hello_snapshot_t *out_snapshot)
{
    if (!handle || !out_snapshot) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    out_snapshot->count = handle->count;
    out_snapshot->celebrating = ((yami_page_t)atomic_load(&handle->current_page) == YAMI_PAGE_CHEER);
    out_snapshot->last_error = handle->last_error;
    return ESP_GSP_OK;
}

esp_gsp_err_t app_hello_destroy(app_hello_handle_t *handle)
{
    if (!handle || !*handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_hello *s = *handle;
    if (s->poll_timer) {
        (void)esp_gsp_timer_delete(s->ui, s->poll_timer);
        s->poll_timer = NULL;
    }
    free(s);
    *handle = NULL;
    return ESP_GSP_OK;
}

void app_hello_post_key_event(app_hello_handle_t handle, yami_key_event_t ev)
{
    if (!handle) {
        return;
    }
    switch (ev) {
    case YAMI_KEY_LEFT_TAP:
        atomic_store(&handle->pending_left_tap, 1);
        break;
    case YAMI_KEY_LEFT_HOLD:
        atomic_store(&handle->pending_left_hold, 1);
        break;
    case YAMI_KEY_RIGHT_TAP:
        atomic_store(&handle->pending_right_tap, 1);
        break;
    case YAMI_KEY_RIGHT_HOLD:
        break;
    }
}

void app_hello_post_key(app_hello_handle_t handle, bool is_right)
{
    app_hello_post_key_event(handle, is_right ? YAMI_KEY_RIGHT_TAP : YAMI_KEY_LEFT_TAP);
}

void app_hello_set_voice_state(app_hello_handle_t handle, yami_voice_state_t state)
{
    if (!handle) {
        return;
    }
    atomic_store(&handle->pending_voice_state, (int)state);
    atomic_store(&handle->voice_dirty, 1);
}

uint8_t app_hello_get_page(app_hello_handle_t handle)
{
    if (!handle) {
        return 0;
    }
    return atomic_load(&handle->current_page);
}

void app_hello_set_pairing_code(app_hello_handle_t handle, const char *formatted_code)
{
    if (!handle || !formatted_code) {
        return;
    }
    portENTER_CRITICAL(&s_task_lock);
    strlcpy(handle->pending_pair_code, formatted_code, sizeof(handle->pending_pair_code));
    portEXIT_CRITICAL(&s_task_lock);
    atomic_store(&handle->pending_pair_update, 1);
}

void app_hello_set_home_banner(app_hello_handle_t handle, const char *sub_override)
{
    if (!handle) {
        return;
    }
    portENTER_CRITICAL(&s_task_lock);
    strlcpy(handle->pending_home_banner, sub_override ? sub_override : "",
            sizeof(handle->pending_home_banner));
    portEXIT_CRITICAL(&s_task_lock);
    atomic_store(&handle->home_banner_dirty, 1);
}

void app_hello_show_volume(app_hello_handle_t handle, int volume_percent)
{
    if (!handle) {
        return;
    }
    atomic_store(&handle->pending_volume, volume_percent);
    atomic_store(&handle->volume_dirty, 1);
}

static const char k_mode_tag_charset[] =
    " -.0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz一下专业乐亮作候元写到同后在天失子宇完宝对小怡或新时明朵束林果梓欣正步注浩涵点然番确禾稍笑糖结航茄计认试语请诺败轩选配重钟音页";

static const char k_main_title_charset[] =
    " !%()+,-./0123456789:?ABCDEFGHIJKLMNOPQRSTUVWXYZ[]abcdefghijklmnopqrstuvwxyz·…。一七三下专业中主乐九习了二云五亮今仙令任伙伴住体作你信倒候倾偶元光兜入全八六养册写出分到前加务十单去口右同后吧听和哈唤四回园固在坪基士备复大天太失奇好始子学宇守完定宝宠室家察对小尾屋巡左巩已巴币布带幻庄开当待态思怡息成我或戟扑拍按换探提摇数文新旁日时明星暖朗木本术朵朽束林果架柯梓梦棒橘欣正此步毛油法注浩涵温游点热然爬物狗独猫玩生由甲番盆盒着码确示禾科秒稍空窝端笑第等答算箱米粮糖紫纸练绑结继续编网美翅考联育背膀自航色花芽英茄草虫行观角计认设试话语说诵请诺读课象败轩输返进选道配醒里重量金钟键长闪阅阳险雨零音页项预题食饲馨默龙！（），：？";

static size_t utf8_char_len(const uint8_t c)
{
    if (c < 0x80U) return 1U;
    if ((c & 0xE0U) == 0xC0U) return 2U;
    if ((c & 0xF0U) == 0xE0U) return 3U;
    if ((c & 0xF8U) == 0xF0U) return 4U;
    return 1U;
}

static bool ui_text_all_in_charset(const char *text, const char *charset)
{
    if (!text || !charset) {
        return false;
    }
    const char *p = text;
    while (*p) {
        const size_t n = utf8_char_len((uint8_t)*p);
        for (size_t i = 0; i < n; ++i) {
            if (p[i] == '\0') {
                return false;
            }
        }
        bool found = false;
        const char *q = charset;
        while (*q) {
            const size_t qn = utf8_char_len((uint8_t)*q);
            bool ok_len = true;
            for (size_t i = 0; i < qn; ++i) {
                if (q[i] == '\0') {
                    ok_len = false;
                    break;
                }
            }
            if (!ok_len) {
                break;
            }
            if (qn == n && memcmp(p, q, n) == 0) {
                found = true;
                break;
            }
            q += qn;
        }
        if (!found) {
            return false;
        }
        p += n;
    }
    return true;
}

void app_hello_set_student_names(app_hello_handle_t handle, const char *name0, const char *name1)
{
    if (!handle) {
        return;
    }
    bool changed = false;
    if (name0 && name0[0]) {
        const char *safe0 = ui_text_all_in_charset(name0, k_mode_tag_charset) ? name0 : "小宝";
        if (strcmp(handle->student_names[0], safe0) != 0) {
            snprintf(handle->student_names[0], sizeof(handle->student_names[0]), "%s", safe0);
            changed = true;
        }
    }
    if (name1 && name1[0]) {
        const char *safe1 = ui_text_all_in_charset(name1, k_mode_tag_charset) ? name1 : "小乐";
        if (strcmp(handle->student_names[1], safe1) != 0) {
            snprintf(handle->student_names[1], sizeof(handle->student_names[1]), "%s", safe1);
            changed = true;
        }
    }
    if (changed) {
        atomic_store(&handle->names_dirty, 1);
    }
}

void app_hello_set_tasks(app_hello_handle_t handle, int pending_count, int page, int page_count,
                         const char *titles[YAMI_TASK_PAGE_SIZE],
                         const char *assignment_ids[YAMI_TASK_PAGE_SIZE])
{
    if (!handle) {
        return;
    }
    bool changed = atomic_exchange(&handle->pending_count, pending_count) != pending_count;
    portENTER_CRITICAL(&s_task_lock);
    if (handle->task_page != page || handle->task_pages != page_count) {
        handle->task_page = page;
        handle->task_pages = page_count;
        handle->task_idx = 0;
        changed = true;
    }
    int actual = 0;
    for (int i = 0; i < YAMI_TASK_PAGE_SIZE; ++i) {
        const char *raw_nt = (titles[i] && titles[i][0]) ? titles[i] : "";
        const char *nt = raw_nt;
        if (raw_nt[0] != '\0' && !ui_text_all_in_charset(raw_nt, k_main_title_charset)) {
            nt = strstr(raw_nt, "听写") ? "语文 · 语音听写" : "今日 · 今日作业";
        }
        const char *na = (assignment_ids[i] && assignment_ids[i][0]) ? assignment_ids[i] : "";
        if (nt[0] != '\0') {
            actual++;
        }
        if (strcmp(handle->task_titles[i], nt) != 0 || strcmp(handle->task_assignments[i], na) != 0) {
            snprintf(handle->task_titles[i], sizeof(handle->task_titles[i]), "%s", nt);
            snprintf(handle->task_assignments[i], sizeof(handle->task_assignments[i]), "%s", na);
            changed = true;
        }
    }
    if (handle->task_count != actual) {
        handle->task_count = actual;
        if (handle->task_idx >= actual) {
            handle->task_idx = 0;
        }
        changed = true;
    }
    portEXIT_CRITICAL(&s_task_lock);
    if (changed) {
        atomic_store(&handle->tasks_dirty, 1);
    }
}

int app_hello_consume_task_page_request(app_hello_handle_t handle)
{
    return handle ? atomic_exchange(&handle->requested_task_page, -1) : -1;
}

void app_hello_get_submission_assignment(app_hello_handle_t handle, char *out, size_t out_size)
{
    portENTER_CRITICAL(&s_task_lock);
    snprintf(out, out_size, "%s", handle ? handle->focus_assignment : "");
    portEXIT_CRITICAL(&s_task_lock);
}

bool app_hello_focus_is_dictation(app_hello_handle_t handle)
{
    return handle && atomic_load(&handle->focus_dictation);
}

void app_hello_set_student_slot(app_hello_handle_t handle, int slot)
{
    if (!handle || (slot != 0 && slot != 1)) {
        return;
    }
    atomic_store(&handle->pending_remote_slot, slot);
    atomic_store(&handle->remote_slot_dirty, 1);
}

int app_hello_get_student_slot(app_hello_handle_t handle)
{
    return handle ? atomic_load(&handle->student) : -1;
}

bool app_hello_is_home(app_hello_handle_t handle)
{
    return handle && atomic_load(&handle->current_page) == YAMI_PAGE_HOME;
}

int app_hello_consume_local_student_switch(app_hello_handle_t handle)
{
    if (!handle) {
        return -1;
    }
    return atomic_exchange(&handle->local_slot_pushed, -1);
}

int app_hello_consume_local_pet_feed(app_hello_handle_t handle)
{
    if (!handle) {
        return -1;
    }
    return atomic_exchange(&handle->local_feed_slot_pushed, -1);
}

void app_hello_set_pet(app_hello_handle_t handle, int breed_id, const char *pet_name,
                       const char *coins, const char *hunger, const char *happiness,
                       int habitat_lv, const char *habitat_name,
                       bool is_runaway, int action_state)
{
    if (!handle) {
        return;
    }
    /* Guard against a mid-flight profile-sync overwriting an optimistic local feed before it is pushed */
    if (atomic_load(&handle->local_feed_slot_pushed) >= 0) {
        return;
    }
    bool changed = false;
    if (breed_id >= 0 && breed_id < PET_BREED_COUNT && handle->pet.breed_id != breed_id) {
        yami_pet_set_breed(&handle->pet, breed_id);
        changed = true;
    }
    if (habitat_lv >= 1 && habitat_lv <= 4 && handle->pet.habitat_lv != habitat_lv) {
        yami_pet_set_habitat(&handle->pet, habitat_lv);
        changed = true;
    }
    if (pet_name && pet_name[0] && strcmp(handle->pet_name, pet_name) != 0) {
        snprintf(handle->pet_name, sizeof(handle->pet_name), "%s", pet_name);
        changed = true;
    }
    if (coins && coins[0] && strcmp(handle->pet_coins, coins) != 0) {
        snprintf(handle->pet_coins, sizeof(handle->pet_coins), "%s", coins);
        changed = true;
    }
    if (hunger && hunger[0] && strcmp(handle->pet_hunger, hunger) != 0) {
        int old_hg = atoi(handle->pet_hunger);
        int new_hg = atoi(hunger);
        snprintf(handle->pet_hunger, sizeof(handle->pet_hunger), "%s", hunger);
        if (new_hg > old_hg && !is_runaway) {
            yami_pet_trigger_feed_anim(&handle->pet);
        }
        changed = true;
    }
    if (happiness && happiness[0] && strcmp(handle->pet_happy, happiness) != 0) {
        snprintf(handle->pet_happy, sizeof(handle->pet_happy), "%s", happiness);
        changed = true;
    }
    yami_pet_set_stats(&handle->pet, atoi(handle->pet_hunger), atoi(handle->pet_happy), 1);
    if (handle->pet.is_runaway != is_runaway || handle->pet.action_state != action_state ||
        handle->pet.coins != atoi(handle->pet_coins)) {
        yami_pet_set_coins_and_state(&handle->pet, atoi(handle->pet_coins), is_runaway, action_state);
        changed = true;
    }
    if (habitat_name && habitat_name[0] && strcmp(handle->pet_habitat_name, habitat_name) != 0) {
        snprintf(handle->pet_habitat_name, sizeof(handle->pet_habitat_name), "%s", habitat_name);
        changed = true;
    }
    if (changed) {
        atomic_store(&handle->hero_dirty, 1);
    }
}

void app_hello_enter_hero_page(app_hello_handle_t handle)
{
    if (!handle) {
        return;
    }
    atomic_store(&handle->pending_hero_jump, 1);
}

void app_hello_start_pomodoro(app_hello_handle_t handle, const char *assignment_id,
                              const char *title, int minutes)
{
    if (!handle) {
        return;
    }
    if (minutes < 0) {
        minutes = 0;
    } else if (minutes > 60) {
        minutes = 60;
    }
    portENTER_CRITICAL(&s_task_lock);
    strlcpy(handle->pending_pomo_id, assignment_id ? assignment_id : "", sizeof(handle->pending_pomo_id));
    strlcpy(handle->pending_pomo_title, (title && title[0]) ? title : "专注番茄钟", sizeof(handle->pending_pomo_title));
    handle->pending_pomo_minutes = minutes;
    portEXIT_CRITICAL(&s_task_lock);
    atomic_store(&handle->pending_pomo_start, 1);
}

bool app_hello_consume_local_task_complete(app_hello_handle_t handle,
                                           char *out_assignment_id, size_t out_size)
{
    if (!handle || !out_assignment_id || out_size == 0) {
        return false;
    }
    if (!atomic_exchange(&handle->local_complete_pushed, 0)) {
        return false;
    }
    portENTER_CRITICAL(&s_task_lock);
    strlcpy(out_assignment_id, handle->local_complete_id, out_size);
    portEXIT_CRITICAL(&s_task_lock);
    return true;
}

void app_hello_report_task_completion(app_hello_handle_t handle, const char *assignment_id,
                                      bool completed, int coins)
{
    if (!handle) return;
    portENTER_CRITICAL(&s_task_lock);
    strlcpy(handle->completion_result_id, assignment_id, sizeof(handle->completion_result_id));
    atomic_store(&handle->completion_result, completed ? coins + 1 : -1);
    portEXIT_CRITICAL(&s_task_lock);
}
