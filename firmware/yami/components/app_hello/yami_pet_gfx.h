// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PET_BREED_NEBULA_DRAGON = 0, /* 星云小龙 · 星宝 */
    PET_BREED_CLOUD_PUFF    = 1, /* 棉花糖云 · 绵绵 */
    PET_BREED_MOCHI_FOX     = 2, /* 麻薯灵狐 · 莓莓 */
    PET_BREED_CAPYBARA      = 3, /* 泡芙水豚 · 佛系橘 */
    PET_BREED_ASTRO_PENGUIN = 4, /* 宇航企鹅 · 啵啵 */
    PET_BREED_CHIBI_REX     = 5, /* 呆萌恐龙 · 咔咔 */
    PET_BREED_VOLT_ROBO     = 6, /* 雷电机甲 · 闪闪 */
    PET_BREED_AURORA_DRAGON = 7, /* 极光星龙 · 幻幻 */
    PET_BREED_SAKURA_FOX    = 8, /* 樱花灵狐 · 桃桃 */
    PET_BREED_COUNT         = 9,
} yami_pet_breed_t;

typedef enum {
    PET_ACTION_HAPPY_IDLE = 0,
    PET_ACTION_EATING_JOY = 1,
    PET_ACTION_HUNGRY_SAD = 2,
    PET_ACTION_RUNAWAY    = 3,
} yami_pet_action_state_t;

typedef struct {
    int breed_id;      /* 0..8 (synced from Guardian Web) */
    int habitat_lv;    /* 1..4 */
    int coins;         /* Pet coins shown in Top Gold Pill */
    int hunger_pct;    /* 0..100 shown in Top Diet Bar */
    int happy_pct;     /* 0..100 shown in Top Mood Bar */
    int food_slot;     /* 0..2 selected food in bottom tray */
    bool is_runaway;   /* true after 7 days unattended or hunger/happy == 0 */
    int action_state;  /* 0=happy_idle, 1=eating_joy, 2=hungry_sad, 3=runaway */
    int notice_kind;   /* 0=none, 1=low_coin_feed, 2=low_coin_recall */
    int notice_ticks;  /* >0 shows temporary coin notice pill */
    float px;          /* Live horizontal sprite position inside stage (100..340) */
    float py;          /* Ground anchor Y inside stage (336) */
    float target_x;    /* Autonomous patrol or food-bowl target X */
    int dir;           /* +1 = facing right, -1 = facing left (mirrored) */
    int patrol_pause;  /* Ticks to rest/blink before picking next patrol target */
    bool is_moving;    /* true while actively walking/running toward target_x */
    int feed_ticks;    /* >0 runs to food bowl then cheers/eats with floating hearts */
    int action_ticks;  /* >0 plays joyful cheer row */
    uint32_t frame;
} yami_pet_state_t;

void yami_pet_init(yami_pet_state_t *st);
void yami_pet_set_breed(yami_pet_state_t *st, int breed_id);
void yami_pet_set_habitat(yami_pet_state_t *st, int habitat_lv);
void yami_pet_set_stats(yami_pet_state_t *st, int hunger_pct, int happy_pct, int pet_lv);
void yami_pet_set_coins_and_state(yami_pet_state_t *st, int coins, bool is_runaway, int action_state);
void yami_pet_show_notice(yami_pet_state_t *st, int notice_kind, int ticks);
void yami_pet_cycle_food_slot(yami_pet_state_t *st);
void yami_pet_trigger_feed_anim(yami_pet_state_t *st);
void yami_pet_tick(yami_pet_state_t *st);
const char *yami_pet_breed_cn(int breed_id);
const char *yami_pet_food_menu_line(int breed_id, int food_slot);

/** GSP Canvas draw callback: renders full-screen 480x480 Forest Cream Polaroid Pet House UI
 *  with real multi-frame Hatch-Pet animated sprites! */
void yami_pet_draw_cb(const esp_gsp_canvas_surface_t *surface, void *user_ctx);

#ifdef __cplusplus
}
#endif
