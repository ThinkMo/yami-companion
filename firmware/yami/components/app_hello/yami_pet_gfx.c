// SPDX-License-Identifier: Apache-2.0
#include "yami_pet_gfx.h"
#include "yami_pet_sprites.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SCREEN_W 480
#define SCREEN_H 480

#define STAGE_X 16
#define STAGE_Y 110
#define STAGE_W 448
#define STAGE_H 296

#define BOWL_X  366.0f
#define BOWL_Y  348.0f

static const char *const k_breed_cn[PET_BREED_COUNT] = {
    "星云小龙", "棉花糖云", "麻薯灵狐",
    "泡芙水豚", "宇航企鹅", "呆萌恐龙",
    "雷电机甲", "极光星龙", "樱花灵狐",
};

static const char *const k_food_menus[3][3] = {
    {
        "[能量星果 10币] · 星云大餐 20币 · 曲奇 15币",
        "能量星果 10币 · [星云大餐 20币] · 曲奇 15币",
        "能量星果 10币 · 星云大餐 20币 · [曲奇 15币]",
    },
    {
        "[鲜脆小食 10币] · 豪华大餐 20币 · 曲奇 15币",
        "鲜脆小食 10币 · [豪华大餐 20币] · 曲奇 15币",
        "鲜脆小食 10币 · 豪华大餐 20币 · [曲奇 15币]",
    },
    {
        "[充能果冻 10币] · 超能大餐 20币 · 曲奇 15币",
        "充能果冻 10币 · [超能大餐 20币] · 曲奇 15币",
        "充能果冻 10币 · 超能大餐 20币 · [曲奇 15币]",
    },
};

static inline uint32_t rgb(uint8_t r, uint8_t g, uint8_t b)
{
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint32_t lerp_rgb(uint32_t c0, uint32_t c1, int t256)
{
    if (t256 <= 0) return c0;
    if (t256 >= 256) return c1;
    int r0 = (c0 >> 16) & 0xFF, g0 = (c0 >> 8) & 0xFF, b0 = c0 & 0xFF;
    int r1 = (c1 >> 16) & 0xFF, g1 = (c1 >> 8) & 0xFF, b1 = c1 & 0xFF;
    return rgb((uint8_t)(r0 + (((r1 - r0) * t256) >> 8)),
               (uint8_t)(g0 + (((g1 - g0) * t256) >> 8)),
               (uint8_t)(b0 + (((b1 - b0) * t256) >> 8)));
}

static inline uint16_t to_rgb565(uint32_t c)
{
    return (uint16_t)((((c >> 16) & 0xF8) << 8) | (((c >> 8) & 0xFC) << 3) | ((c & 0xFF) >> 3));
}

typedef struct {
    const esp_gsp_canvas_surface_t *s;
    bool is565;
    int sx, sy, sw, sh;
} hd_ctx_t;

static inline void put_hd_px(const hd_ctx_t *d, int x, int y, uint32_t color)
{
    if (x < d->sx || x >= d->sx + d->sw || y < d->sy || y >= d->sy + d->sh) return;
    uint8_t *row = (uint8_t *)d->s->pixels + (size_t)(y - d->sy) * d->s->stride_bytes;
    int rx = x - d->sx;
    if (d->is565) {
        ((uint16_t *)row)[rx] = to_rgb565(color);
    } else {
        uint8_t *p = row + rx * 3;
        p[0] = (uint8_t)(color & 0xFF);
        p[1] = (uint8_t)((color >> 8) & 0xFF);
        p[2] = (uint8_t)((color >> 16) & 0xFF);
    }
}

static inline void blend_hd_px(const hd_ctx_t *d, int x, int y, uint32_t color, int alpha256)
{
    if (alpha256 <= 6) return;
    if (alpha256 >= 248) {
        put_hd_px(d, x, y, color);
        return;
    }
    if (x < d->sx || x >= d->sx + d->sw || y < d->sy || y >= d->sy + d->sh) return;
    uint8_t *row = (uint8_t *)d->s->pixels + (size_t)(y - d->sy) * d->s->stride_bytes;
    int rx = x - d->sx;
    uint32_t bg;
    if (d->is565) {
        uint16_t v = ((uint16_t *)row)[rx];
        bg = rgb((uint8_t)((v >> 8) & 0xF8), (uint8_t)((v >> 3) & 0xFC), (uint8_t)((v << 3) & 0xF8));
    } else {
        uint8_t *p = row + rx * 3;
        bg = rgb(p[2], p[1], p[0]);
    }
    put_hd_px(d, x, y, lerp_rgb(bg, color, alpha256));
}

static void fill_rect(const hd_ctx_t *d, int x, int y, int w, int h, uint32_t col)
{
    int x0 = x < d->sx ? d->sx : x;
    int x1 = (x + w - 1) >= d->sx + d->sw ? d->sx + d->sw - 1 : (x + w - 1);
    int y0 = y < d->sy ? d->sy : y;
    int y1 = (y + h - 1) >= d->sy + d->sh ? d->sy + d->sh - 1 : (y + h - 1);
    for (int py = y0; py <= y1; ++py) {
        for (int px = x0; px <= x1; ++px) {
            put_hd_px(d, px, py, col);
        }
    }
}

static void draw_round_box(const hd_ctx_t *d, int x, int y, int w, int h, int rad,
                           uint32_t col_left, uint32_t col_right, uint32_t border_col, int border_px, int alpha256)
{
    int x0 = x < d->sx ? d->sx : x;
    int x1 = (x + w - 1) >= d->sx + d->sw ? d->sx + d->sw - 1 : (x + w - 1);
    int y0 = y < d->sy ? d->sy : y;
    int y1 = (y + h - 1) >= d->sy + d->sh ? d->sy + d->sh - 1 : (y + h - 1);
    int r_out2 = (rad + 1) * (rad + 1);
    int r_aa2  = (rad - 1) * (rad - 1);
    int r_in   = rad - border_px;
    int r_in2  = (r_in > 0) ? (r_in * r_in) : 0;

    for (int py = y0; py <= y1; ++py) {
        for (int px = x0; px <= x1; ++px) {
            int cx = px, cy = py;
            if (px < x + rad) cx = x + rad;
            else if (px > x + w - 1 - rad) cx = x + w - 1 - rad;
            if (py < y + rad) cy = y + rad;
            else if (py > y + h - 1 - rad) cy = y + h - 1 - rad;
            int dx = px - cx, dy = py - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 > r_out2) continue;

            int a = alpha256;
            if (d2 > r_aa2) {
                a = (a * (r_out2 - d2)) / (4 * rad + 1);
            }
            uint32_t c;
            bool is_border = false;
            if (border_px > 0) {
                if (px < x + border_px || px >= x + w - border_px ||
                    py < y + border_px || py >= y + h - border_px || d2 >= r_in2) {
                    is_border = true;
                }
            }
            if (is_border) {
                c = border_col;
            } else if (col_left == col_right) {
                c = col_left;
            } else {
                int t = ((px - x) * 256) / (w > 1 ? (w - 1) : 1);
                c = lerp_rgb(col_left, col_right, t);
            }
            blend_hd_px(d, px, py, c, a);
        }
    }
}

static void draw_soft_shadow(const hd_ctx_t *d, int cx, int cy, int rx, int ry, int max_alpha)
{
    int x0 = cx - rx, x1 = cx + rx;
    int y0 = cy - ry, y1 = cy + ry;
    if (x0 < d->sx) x0 = d->sx;
    if (x1 >= d->sx + d->sw) x1 = d->sx + d->sw - 1;
    if (y0 < d->sy) y0 = d->sy;
    if (y1 >= d->sy + d->sh) y1 = d->sy + d->sh - 1;
    float inv_rx2 = 1.0f / (float)(rx * rx);
    float inv_ry2 = 1.0f / (float)(ry * ry);
    for (int y = y0; y <= y1; ++y) {
        float dy = (float)(y - cy);
        for (int x = x0; x <= x1; ++x) {
            float dx = (float)(x - cx);
            float dist2 = dx * dx * inv_rx2 + dy * dy * inv_ry2;
            if (dist2 >= 1.0f) continue;
            int a = (int)((1.0f - dist2) * (float)max_alpha);
            blend_hd_px(d, x, y, rgb(42, 34, 24), a);
        }
    }
}

/* Precomputed 21x21 anti-aliased 5-pointed star alpha mask (computed once, zero trig per frame!) */
#define STAR_MASK_S 21
#define STAR_MASK_C 10
static uint8_t s_star_mask[STAR_MASK_S][STAR_MASK_S];
static bool s_star_mask_ready = false;

static void init_star_mask_once(void)
{
    if (s_star_mask_ready) return;
    const float r_outer = 9.2f;
    const float r_inner = r_outer * 0.48f;
    const float pi = 3.14159265f;
    const float sector = (2.0f * pi) / 5.0f;
    const float half_sec = sector * 0.5f;
    const float x_out = r_outer;
    const float x_in  = r_inner * cosf(half_sec);
    const float y_in  = r_inner * sinf(half_sec);
    const float ex = x_in - x_out, ey = y_in;

    for (int iy = 0; iy < STAR_MASK_S; ++iy) {
        float dy = (float)(iy - STAR_MASK_C);
        for (int ix = 0; ix < STAR_MASK_S; ++ix) {
            float dx = (float)(ix - STAR_MASK_C);
            float dist = sqrtf(dx * dx + dy * dy);
            if (dist > r_outer + 1.2f) { s_star_mask[iy][ix] = 0; continue; }
            float ang = atan2f(dy, dx) + pi * 0.5f;
            if (ang < 0.0f) ang += 2.0f * pi;
            float a_mod = fmodf(ang, sector);
            if (a_mod > half_sec) a_mod = sector - a_mod;
            float denom = cosf(a_mod) * ey - sinf(a_mod) * ex;
            float r_edge = (fabsf(denom) > 1e-4f) ? ((x_out * ey) / denom) : r_inner;
            float sd = dist - r_edge;
            int a = (sd >= 1.0f) ? 0 : ((sd <= -0.6f) ? 255 : (int)((1.0f - sd) * 159.0f));
            if (a > 255) a = 255;
            if (a < 0) a = 0;
            s_star_mask[iy][ix] = (uint8_t)a;
        }
    }
    s_star_mask_ready = true;
}

static void draw_star_5pt(const hd_ctx_t *d, int cx, int cy,
                          uint32_t col_fill, uint32_t col_empty, int fill_mode)
{
    init_star_mask_once();
    uint32_t col_fill_hi = lerp_rgb(col_fill, rgb(255, 255, 255), 36);
    for (int iy = 0; iy < STAR_MASK_S; ++iy) {
        int y = cy + iy - STAR_MASK_C;
        if (y < d->sy || y >= d->sy + d->sh) continue;
        bool top_half = (iy < STAR_MASK_C);
        for (int ix = 0; ix < STAR_MASK_S; ++ix) {
            uint8_t a = s_star_mask[iy][ix];
            if (a == 0) continue;
            int x = cx + ix - STAR_MASK_C;
            if (x < d->sx || x >= d->sx + d->sw) continue;
            bool is_filled = (fill_mode == 2) || (fill_mode == 1 && ix <= STAR_MASK_C);
            uint32_t col = is_filled ? (top_half ? col_fill_hi : col_fill) : col_empty;
            blend_hd_px(d, x, y, col, (int)a + 1);
        }
    }
}

static void draw_5star_rating(const hd_ctx_t *d, int x_start, int cy, int pct,
                              uint32_t col_fill, uint32_t col_empty)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    /* Map 0..100% -> 0..10 half-star units */
    int half_units = (pct + 5) / 10;
    for (int i = 0; i < 5; ++i) {
        int rem = half_units - i * 2;
        int mode = (rem >= 2) ? 2 : ((rem == 1) ? 1 : 0);
        draw_star_5pt(d, x_start + i * 24, cy, col_fill, col_empty, mode);
    }
}

static void blit_glyph(const hd_ctx_t *d, const yami_glyph_t *gl, int x0, int y0, uint32_t col)
{
    if (!gl || !gl->alpha) return;
    int sw = (int)gl->w;
    int sh = (int)gl->h;
    int iy0 = y0 < d->sy ? d->sy : y0;
    int iy1 = (y0 + sh - 1) >= d->sy + d->sh ? (d->sy + d->sh - 1) : (y0 + sh - 1);
    int ix0 = x0 < d->sx ? d->sx : x0;
    int ix1 = (x0 + sw - 1) >= d->sx + d->sw ? (d->sx + d->sw - 1) : (x0 + sw - 1);

    for (int y = iy0; y <= iy1; ++y) {
        size_t row_off = (size_t)(y - y0) * (size_t)sw;
        for (int x = ix0; x <= ix1; ++x) {
            uint8_t a = gl->alpha[row_off + (size_t)(x - x0)];
            if (a > 6) {
                blend_hd_px(d, x, y, col, (int)a);
            }
        }
    }
}

static int draw_number_ltr(const hd_ctx_t *d, int x, int y, int val, uint32_t col)
{
    if (val < 0) val = 0;
    if (val > 9999) val = 9999;
    int digs[5];
    int n = 0;
    if (val == 0) {
        digs[n++] = 0;
    } else {
        while (val > 0 && n < 5) {
            digs[n++] = val % 10;
            val /= 10;
        }
    }
    int cur_x = x;
    for (int i = n - 1; i >= 0; --i) {
        const yami_glyph_t *g = gl_digits[digs[i]];
        blit_glyph(d, g, cur_x, y, col);
        cur_x += (int)g->w - 3;
    }
    return cur_x;
}

static void blit_sprite3d(const hd_ctx_t *d, const yami_sprite3d_t *sp,
                          int cx, int cy, bool flip_x)
{
    const int sw = (int)sp->w;
    const int sh = (int)sp->h;
    const int x0 = cx - sw / 2;
    const int y0 = cy - sh / 2;

    int iy0 = y0 < d->sy ? d->sy : y0;
    int iy1 = (y0 + sh - 1) >= d->sy + d->sh ? (d->sy + d->sh - 1) : (y0 + sh - 1);
    int ix0 = x0 < d->sx ? d->sx : x0;
    int ix1 = (x0 + sw - 1) >= d->sx + d->sw ? (d->sx + d->sw - 1) : (x0 + sw - 1);

    for (int y = iy0; y <= iy1; ++y) {
        const int sy = y - y0;
        const size_t row_off = (size_t)sy * (size_t)sw;
        for (int x = ix0; x <= ix1; ++x) {
            const int sx = flip_x ? (sw - 1 - (x - x0)) : (x - x0);
            const size_t idx = row_off + (size_t)sx;
            const uint8_t a = sp->alpha[idx];
            if (a <= 8) continue;
            const uint16_t v = sp->rgb565[idx];
            uint32_t col = rgb((uint8_t)((v >> 8) & 0xF8),
                               (uint8_t)((v >> 3) & 0xFC),
                               (uint8_t)((v << 3) & 0xF8));
            blend_hd_px(d, x, y, col, (int)a);
        }
    }
}

/* Draw a 68x68 Hatch-Pet animated sprite frame scaled cleanly 2.4x (~163x163) with bilinear alpha & horizontal mirror */
static void blit_hatch_pet_frame(const hd_ctx_t *d, int breed_id, int frame_idx,
                                 int foot_cx, int foot_y, int draw_size, bool flip_x)
{
    const uint16_t *rgb_data = pet_all_rgb[breed_id][frame_idx];
    const uint8_t  *a4_data  = pet_all_a4[breed_id][frame_idx];

    const int x0 = foot_cx - draw_size / 2;
    const int y0 = foot_y - draw_size;
    int iy0 = y0 < (STAGE_Y + 4) ? (STAGE_Y + 4) : y0;
    int iy1 = (y0 + draw_size - 1) >= (STAGE_Y + STAGE_H - 4) ? (STAGE_Y + STAGE_H - 5) : (y0 + draw_size - 1);
    int ix0 = x0 < (STAGE_X + 4) ? (STAGE_X + 4) : x0;
    int ix1 = (x0 + draw_size - 1) >= (STAGE_X + STAGE_W - 4) ? (STAGE_X + STAGE_W - 5) : (x0 + draw_size - 1);

    const float scale = (float)YAMI_PET_FRAME_S / (float)draw_size;

    for (int y = iy0; y <= iy1; ++y) {
        float sy_f = (float)(y - y0) * scale;
        int sy = (int)sy_f;
        if (sy < 0) sy = 0;
        if (sy >= YAMI_PET_FRAME_S) sy = YAMI_PET_FRAME_S - 1;
        const int row_base = sy * YAMI_PET_FRAME_S;

        for (int x = ix0; x <= ix1; ++x) {
            float sx_f = (float)(x - x0) * scale;
            int sx = (int)sx_f;
            if (sx < 0) sx = 0;
            if (sx >= YAMI_PET_FRAME_S) sx = YAMI_PET_FRAME_S - 1;
            if (flip_x) sx = YAMI_PET_FRAME_S - 1 - sx;

            int idx = row_base + sx;
            uint8_t packed = a4_data[idx >> 1];
            int a4 = (idx & 1) ? (packed & 0x0F) : (packed >> 4);
            if (a4 == 0) continue;
            int alpha256 = (a4 * 256) / 15;
            uint16_t v = rgb_data[idx];
            uint32_t col = rgb((uint8_t)((v >> 8) & 0xF8),
                               (uint8_t)((v >> 3) & 0xFC),
                               (uint8_t)((v << 3) & 0xF8));
            blend_hd_px(d, x, y, col, alpha256);
        }
    }
}

static void draw_3d_ellipsoid(const hd_ctx_t *d, float cx, float cy, float rx, float ry,
                              uint32_t col_hi, uint32_t col_mid, uint32_t col_shadow)
{
    int x0 = (int)(cx - rx - 2.0f), x1 = (int)(cx + rx + 2.0f);
    int y0 = (int)(cy - ry - 2.0f), y1 = (int)(cy + ry + 2.0f);
    if (x0 < d->sx) x0 = d->sx;
    if (x1 >= d->sx + d->sw) x1 = d->sx + d->sw - 1;
    if (y0 < d->sy) y0 = d->sy;
    if (y1 >= d->sy + d->sh) y1 = d->sy + d->sh - 1;
    float inv_rx = 1.0f / (rx > 0.5f ? rx : 0.5f);
    float inv_ry = 1.0f / (ry > 0.5f ? ry : 0.5f);
    for (int y = y0; y <= y1; ++y) {
        float ny = ((float)y - cy) * inv_ry;
        for (int x = x0; x <= x1; ++x) {
            float nx = ((float)x - cx) * inv_rx;
            float dist2 = nx * nx + ny * ny;
            if (dist2 > 1.15f) continue;
            int alpha = dist2 > 0.90f ? (int)((1.15f - dist2) * (256.0f / 0.25f)) : 256;
            float lx = nx + 0.35f, ly = ny + 0.45f;
            float light_d = lx * lx + ly * ly;
            uint32_t c = light_d < 0.35f
                ? lerp_rgb(col_hi, col_mid, (int)(light_d * (256.0f / 0.35f)))
                : lerp_rgb(col_mid, col_shadow, (int)((light_d - 0.35f) * 165.0f));
            blend_hd_px(d, x, y, c, alpha);
        }
    }
}

void yami_pet_init(yami_pet_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->breed_id = PET_BREED_NEBULA_DRAGON;
    st->habitat_lv = 2;
    st->coins = 65;
    st->hunger_pct = 92;
    st->happy_pct = 96;
    st->food_slot = 0;
    st->is_runaway = false;
    st->action_state = PET_ACTION_HAPPY_IDLE;
    st->px = 216.0f;
    st->py = 368.0f;
    st->target_x = 296.0f;
    st->dir = 1;
    st->patrol_pause = 18;
    st->is_moving = false;
}

void yami_pet_set_breed(yami_pet_state_t *st, int breed_id)
{
    if (!st) return;
    if (breed_id < 0 || breed_id >= PET_BREED_COUNT) breed_id = PET_BREED_NEBULA_DRAGON;
    if (st->breed_id != breed_id) {
        st->breed_id = breed_id;
        st->action_ticks = 28;
    }
}

void yami_pet_set_habitat(yami_pet_state_t *st, int habitat_lv)
{
    if (!st) return;
    if (habitat_lv < 1) habitat_lv = 1;
    if (habitat_lv > 4) habitat_lv = 4;
    st->habitat_lv = habitat_lv;
}

void yami_pet_set_stats(yami_pet_state_t *st, int hunger_pct, int happy_pct, int pet_lv)
{
    (void)pet_lv;
    if (!st) return;
    st->hunger_pct = hunger_pct < 0 ? 0 : (hunger_pct > 100 ? 100 : hunger_pct);
    st->happy_pct  = happy_pct < 0 ? 0 : (happy_pct > 100 ? 100 : happy_pct);
}

void yami_pet_set_coins_and_state(yami_pet_state_t *st, int coins, bool is_runaway, int action_state)
{
    if (!st) return;
    st->coins = coins < 0 ? 0 : coins;
    st->is_runaway = is_runaway;
    if (is_runaway) {
        st->action_state = PET_ACTION_RUNAWAY;
        st->is_moving = false;
    } else if (action_state >= 0 && action_state <= 3) {
        st->action_state = action_state;
    }
}

void yami_pet_show_notice(yami_pet_state_t *st, int notice_kind, int ticks)
{
    if (!st) return;
    st->notice_kind = notice_kind;
    st->notice_ticks = ticks;
}

void yami_pet_cycle_food_slot(yami_pet_state_t *st)
{
    if (!st) return;
    st->food_slot = (st->food_slot + 1) % 3;
    st->action_ticks = 14;
}

void yami_pet_trigger_feed_anim(yami_pet_state_t *st)
{
    if (!st) return;
    st->feed_ticks = 48;
    st->action_ticks = 40;
    if (!st->is_runaway) {
        st->action_state = PET_ACTION_EATING_JOY;
        /* Pet excitedly runs toward the food bowl! */
        st->target_x = 304.0f;
        st->patrol_pause = 0;
    }
}

void yami_pet_tick(yami_pet_state_t *st)
{
    if (!st) return;
    st->frame++;
    if (st->feed_ticks > 0) st->feed_ticks--;
    if (st->action_ticks > 0) st->action_ticks--;
    if (st->notice_ticks > 0) {
        st->notice_ticks--;
        if (st->notice_ticks == 0) st->notice_kind = 0;
    }

    const bool is_runaway = st->is_runaway || (st->action_state == PET_ACTION_RUNAWAY);
    const bool is_hungry  = (!is_runaway) && (st->feed_ticks == 0) &&
                            (st->action_state == PET_ACTION_HUNGRY_SAD || st->hunger_pct < 40 || st->happy_pct < 40);

    if (is_runaway || is_hungry) {
        /* When hungry/sad, pet sits slumped near center of rug */
        st->is_moving = false;
        return;
    }

    /* Autonomous living pet locomotion inside the room (10 Hz tick) */
    if (st->feed_ticks > 0) {
        /* Sprint toward the food bowl at x=304, then cheer/eat! */
        float dx = 304.0f - st->px;
        if (fabsf(dx) > 6.0f) {
            st->dir = (dx > 0.0f) ? 1 : -1;
            st->px += (float)st->dir * 6.5f;
            st->is_moving = true;
        } else {
            st->px = 304.0f;
            st->dir = 1;
            st->is_moving = false;
        }
        return;
    }

    /* Normal HAPPY_IDLE autonomous room patrol: walk -> pause & blink -> pick new spot */
    if (st->patrol_pause > 0) {
        st->patrol_pause--;
        st->is_moving = false;
        if (st->patrol_pause == 0) {
            /* Deterministically pick a new cozy spot on the rug (128..316) */
            static const float spots[5] = {132.0f, 298.0f, 180.0f, 260.0f, 218.0f};
            st->target_x = spots[(st->frame / 7) % 5];
        }
    } else {
        float dx = st->target_x - st->px;
        if (fabsf(dx) > 4.0f) {
            st->dir = (dx > 0.0f) ? 1 : -1;
            st->px += (float)st->dir * 3.6f;
            st->is_moving = true;
        } else {
            st->px = st->target_x;
            st->is_moving = false;
            st->patrol_pause = 26 + (int)(st->frame % 18);
        }
    }
}

const char *yami_pet_breed_cn(int breed_id)
{
    if (breed_id < 0 || breed_id >= PET_BREED_COUNT) return k_breed_cn[0];
    return k_breed_cn[breed_id];
}

const char *yami_pet_food_menu_line(int breed_id, int food_slot)
{
    int sp = (breed_id >= 0 && breed_id < PET_BREED_COUNT) ? (breed_id / 3) : 0;
    int sl = (food_slot >= 0 && food_slot < 3) ? food_slot : 0;
    return k_food_menus[sp][sl];
}

void yami_pet_draw_cb(const esp_gsp_canvas_surface_t *surface, void *user_ctx)
{
    const yami_pet_state_t *st = (const yami_pet_state_t *)user_ctx;
    if (!surface || !surface->pixels || !st) return;
    const hd_ctx_t d = {
        .s = surface,
        .is565 = (surface->pixel_format == ESP_GSP_CANVAS_PIXEL_RGB565),
        .sx = (int)surface->x,
        .sy = (int)surface->y,
        .sw = (int)surface->width,
        .sh = (int)surface->height,
    };

    const int breed = (st->breed_id >= 0 && st->breed_id < 9) ? st->breed_id : 0;
    const int species = breed / 3;
    const int hab_idx = (st->habitat_lv >= 1 && st->habitat_lv <= 4) ? (st->habitat_lv - 1) : 1;
    const bool is_runaway = st->is_runaway || (st->action_state == PET_ACTION_RUNAWAY);
    const bool active_feed = (!is_runaway) && (st->feed_ticks > 0 || st->action_state == PET_ACTION_EATING_JOY);
    const bool is_hungry   = (!is_runaway) && (!active_feed) &&
                             (st->action_state == PET_ACTION_HUNGRY_SAD || st->hunger_pct < 40 || st->happy_pct < 40);
    const float t = (float)st->frame * 0.22f;

    /* 0. Full-Screen 480x480 Forest Cream Polaroid Background (#F6F3E9) */
    fill_rect(&d, 0, 0, SCREEN_W, SCREEN_H, rgb(246, 243, 233));

    /* 1. Top White Rounded Status Card (x:16, y:14, w:448, h:86, radius 22) */
    draw_round_box(&d, 16, 14, 448, 86, 22, rgb(255, 255, 255), rgb(255, 255, 255), rgb(229, 223, 206), 2, 256);

    const yami_glyph_t *title_gl = gl_breed_titles[breed];
    blit_glyph(&d, title_gl, 30, 26, rgb(27, 45, 36));

    const yami_glyph_t *hab_gl = gl_hab_labels[species][hab_idx];
    int hab_x = 30 + (int)title_gl->w + 8;
    int hab_w = (int)hab_gl->w + 16;
    draw_round_box(&d, hab_x, 26, hab_w, 24, 12, rgb(227, 243, 235), rgb(227, 243, 235), rgb(227, 243, 235), 0, 256);
    blit_glyph(&d, hab_gl, hab_x + 8, 29, rgb(38, 117, 82));

    draw_round_box(&d, 382, 24, 68, 26, 13, rgb(255, 244, 210), rgb(253, 230, 162), rgb(235, 201, 110), 1, 256);
    int cx_after = draw_number_ltr(&d, 395, 28, st->coins, rgb(143, 91, 10));
    blit_glyph(&d, &gl_coin_unit, cx_after + 3, 28, rgb(143, 91, 10));

    /* Row 2: Kid-Friendly 5-Star Diet & Mood Ratings (Zero Overlap!) */
    (void)gl_pct;
    blit_glyph(&d, &gl_diet_lbl, 30, 62, rgb(73, 94, 83));
    uint32_t diet_star_col = is_hungry ? rgb(236, 148, 42) : rgb(42, 166, 108);
    draw_5star_rating(&d, 80, 72, st->hunger_pct, diet_star_col, rgb(230, 224, 206));

    blit_glyph(&d, &gl_mood_lbl, 246, 62, rgb(73, 94, 83));
    draw_5star_rating(&d, 296, 72, st->happy_pct, rgb(244, 106, 138), rgb(230, 224, 206));

    /* 2. Center 448x296 White-Framed Living Room Polaroid Stage (switches with Habitat Lv.1..4!) */
    const uint16_t *bg = is_runaway ? bg_runaway_room_rgb : bg_habitat_rooms_rgb[hab_idx];
    int sy0 = STAGE_Y < d.sy ? d.sy : STAGE_Y;
    int sy1 = (STAGE_Y + STAGE_H - 1) >= d.sy + d.sh ? (d.sy + d.sh - 1) : (STAGE_Y + STAGE_H - 1);
    int sx0 = STAGE_X < d.sx ? d.sx : STAGE_X;
    int sx1 = (STAGE_X + STAGE_W - 1) >= d.sx + d.sw ? (d.sx + d.sw - 1) : (STAGE_X + STAGE_W - 1);
    const int rad = 24;
    const int r_out2 = (rad + 1) * (rad + 1);
    const int r_in2  = (rad - 4) * (rad - 4);

    for (int y = sy0; y <= sy1; ++y) {
        for (int x = sx0; x <= sx1; ++x) {
            int cx = x, cy = y;
            if (x < STAGE_X + rad) cx = STAGE_X + rad;
            else if (x > STAGE_X + STAGE_W - 1 - rad) cx = STAGE_X + STAGE_W - 1 - rad;
            if (y < STAGE_Y + rad) cy = STAGE_Y + rad;
            else if (y > STAGE_Y + STAGE_H - 1 - rad) cy = STAGE_Y + STAGE_H - 1 - rad;
            int cdx = x - cx, cdy = y - cy;
            int d2 = cdx * cdx + cdy * cdy;
            if (d2 > r_out2) continue;

            if (x < STAGE_X + 4 || x >= STAGE_X + STAGE_W - 4 ||
                y < STAGE_Y + 4 || y >= STAGE_Y + STAGE_H - 4 || d2 >= r_in2) {
                put_hd_px(&d, x, y, rgb(255, 255, 255));
                continue;
            }

            int bg_x = (x - (STAGE_X + 4)) >> 1;
            int bg_y = ((y - (STAGE_Y + 4)) * YAMI_BG_H) / 288;
            if (bg_x < 0) bg_x = 0;
            if (bg_x >= YAMI_BG_W) bg_x = YAMI_BG_W - 1;
            if (bg_y < 0) bg_y = 0;
            if (bg_y >= YAMI_BG_H) bg_y = YAMI_BG_H - 1;
            uint16_t p = bg[bg_y * YAMI_BG_W + bg_x];
            uint32_t col = rgb((uint8_t)((p >> 8) & 0xF8),
                               (uint8_t)((p >> 3) & 0xFC),
                               (uint8_t)((p << 3) & 0xF8));

            if (is_hungry) {
                col = lerp_rgb(col, rgb(44, 58, 82), 68);
            }
            put_hd_px(&d, x, y, col);
        }
    }

    /* 3. Render the LIVING, MULTI-FRAME HATCH-PET SPRITE inside the Room! */
    if (!is_runaway) {
        /* Choose animation row (0=idle, 1=walk/run, 2=joy/eating, 3=hungry/sad) & frame 0..3 */
        int anim_row = 0;
        int anim_col = 0;
        if (is_hungry) {
            anim_row = 3;
            anim_col = (int)((st->frame / 4) % 4);
        } else if (st->is_moving) {
            anim_row = 1;
            anim_col = (int)((st->frame / 2) % 4);
        } else if (active_feed || st->action_ticks > 0) {
            anim_row = 2;
            anim_col = (int)((st->frame / 2) % 4);
        } else {
            anim_row = 0;
            /* Natural idle breathing + occasional blink on frame 2 */
            static const int idle_seq[8] = {0, 0, 1, 1, 2, 3, 1, 0};
            anim_col = idle_seq[(st->frame / 3) % 8];
        }

        const int fidx = anim_row * 4 + anim_col;
        const int pet_x = (int)st->px;
        const int pet_y = (int)st->py;
        const bool flip_left = (st->dir < 0) && (anim_row == 1);

        /* Soft grounded contact shadow beneath the pet's feet */
        draw_soft_shadow(&d, pet_x, pet_y - 6, 48, 12, 84);

        /* Blit the crisp 164x164 chroma-keyed animated Hatch-Pet frame! */
        blit_hatch_pet_frame(&d, breed, fidx, pet_x, pet_y, 164, flip_left);

        /* Ambient golden sun-motes when happy */
        if (!is_hungry) {
            for (int i = 0; i < 8; ++i) {
                float bx = 48.0f + (float)((i * 51 + 19) % 376);
                float py = 370.0f - fmodf((float)st->frame * 1.3f + (float)(i * 29), 210.0f);
                float px = bx + sinf(t * 0.9f + (float)i) * 8.0f;
                draw_3d_ellipsoid(&d, px, py, 2.5f, 2.5f, rgb(255,255,255), rgb(255,248,200), rgb(255,216,120));
            }
        }

        /* Parabolic 3D food drop into the food bowl when feeding! */
        if (st->feed_ticks > 0) {
            const yami_sprite3d_t *food_sp = &sp_bone;
            if (st->food_slot == 2) food_sp = &sp_cookie;
            else if (st->food_slot == 1) food_sp = &sp_honey;
            else food_sp = (species == 0) ? &sp_fish : ((species == 2) ? &sp_honey : &sp_bone);

            int elapsed = 48 - st->feed_ticks;
            int fx, fy;
            if (elapsed < 16) {
                float p = (float)elapsed / 16.0f;
                float start_x = 92.0f + (float)(st->food_slot * 150);
                fx = (int)(start_x + (BOWL_X - start_x) * p);
                fy = (int)(408.0f + (BOWL_Y - 408.0f) * p - sinf(p * 3.14159f) * 64.0f);
            } else {
                fx = (int)BOWL_X;
                fy = (int)BOWL_Y - (int)(fabsf(sinf(t * 3.2f)) * 8.0f);
            }
            blit_sprite3d(&d, food_sp, fx, fy, false);
        }

        /* Floating 3D Hearts rising right above the live moving pet! */
        if (!is_hungry && (active_feed || st->action_ticks > 0)) {
            for (int h = 0; h < 3; ++h) {
                int h_phase = ((int)st->frame * 3 + h * 15) % 44;
                int hx = pet_x + (h == 0 ? 44 : (h == 1 ? -46 : 8)) + (int)(sinf(t + (float)h) * 5.0f);
                int hy = (pet_y - 148) - h_phase;
                if (hy < 146) hy = 146;
                blit_sprite3d(&d, &sp_heart, hx, hy, false);
            }
        }
    }

    /* Top-Left Frosted Status Pill inside Polaroid Stage */
    const yami_glyph_t *pill_gl = gl_pills_idle[breed];
    uint32_t pill_bg  = rgb(255, 255, 255);
    uint32_t pill_fg  = rgb(27, 78, 55);
    if (st->notice_ticks > 0 && st->notice_kind == 2) {
        pill_gl = &gl_pill_lowrecall;
        pill_bg = rgb(255, 236, 232);
        pill_fg = rgb(178, 36, 36);
    } else if (st->notice_ticks > 0 && st->notice_kind == 1) {
        pill_gl = &gl_pill_lowcoin;
        pill_bg = rgb(255, 244, 218);
        pill_fg = rgb(148, 86, 12);
    } else if (is_runaway) {
        pill_gl = &gl_pill_runaway;
        pill_bg = rgb(255, 235, 232);
        pill_fg = rgb(180, 34, 34);
    } else if (is_hungry) {
        pill_gl = &gl_pill_hungry;
        pill_bg = rgb(255, 243, 216);
        pill_fg = rgb(156, 82, 20);
    } else if (active_feed) {
        pill_gl = &gl_pill_eating;
        pill_bg = rgb(232, 248, 238);
        pill_fg = rgb(24, 108, 68);
    }
    int pw = (int)pill_gl->w + 26;
    draw_round_box(&d, 32, 126, pw, 29, 14, pill_bg, pill_bg, pill_bg, 0, 232);
    blit_glyph(&d, pill_gl, 45, 132, pill_fg);

    /* 4. Bottom 3 Food Capsule Buttons (or Full-Width 100-Coin Recall Button) */
    if (is_runaway) {
        draw_round_box(&d, 16, 418, 448, 46, 18,
                       rgb(209, 73, 73), rgb(184, 48, 48), rgb(164, 38, 38), 1, 256);
        int rx = 16 + (448 - (int)gl_btn_recall.w) / 2;
        blit_glyph(&d, &gl_btn_recall, rx, 431, rgb(255, 255, 255));
    } else {
        const yami_sprite3d_t *slot_icons[3] = {
            (species == 0) ? &ico_fish : ((species == 2) ? &ico_honey : &ico_bone),
            &ico_honey,
            &ico_cookie,
        };
        for (int sl = 0; sl < 3; ++sl) {
            int bx = 16 + sl * 153;
            int bw = 142;
            int bh = 46;
            bool sel = (sl == st->food_slot);
            uint32_t bg0 = sel ? rgb(31, 107, 75)  : rgb(234, 229, 215);
            uint32_t bg1 = sel ? rgb(31, 107, 75)  : rgb(234, 229, 215);
            uint32_t brd = sel ? rgb(31, 107, 75)  : rgb(221, 214, 196);
            uint32_t fg  = sel ? rgb(255, 255, 255) : rgb(77, 96, 85);

            draw_round_box(&d, bx, 418, bw, bh, 18, bg0, bg1, brd, 1, 256);
            const yami_glyph_t *fgl = gl_food_btns[species][sl];
            int content_w = 22 + 6 + (int)fgl->w;
            int start_x = bx + (bw - content_w) / 2;
            blit_sprite3d(&d, slot_icons[sl], start_x + 10, 441, false);
            blit_glyph(&d, fgl, start_x + 26, 431, fg);
        }
    }
}
