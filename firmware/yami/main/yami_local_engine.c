// SPDX-License-Identifier: Apache-2.0
#include "yami_local_engine.h"
#include "yami_storage.h"
#include "cJSON.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#ifdef YAMI_HOST_TEST
#include <pthread.h>
#else
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#endif

#define YAMI_DEFAULT_STATE_PATH "/storage/state.json"
#define YAMI_DEFAULT_EPOCH      1765161600LL
#define YAMI_MIN_SYNCED_EPOCH   1700000000LL

typedef struct {
    char id[32];
    char subject[24];
    char content[256];
    char page_ref[32];
    char item_range[48];
    char submission_mode[24];
    char date_ymd[16];
    bool completed;
    bool completion_rewarded;
    bool needs_parent_confirm;
    int coins_awarded;
    int version;
    int64_t published_at;
    int64_t updated_at;
} local_assignment_t;

typedef struct {
    int breed_id;
    char species[16];
    char breed[24];
    char pet_name[32];
    int coins;
    int hunger;
    int happiness;
    int level;
    int exp;
    int habitat_lv;
    bool is_runaway;
    char last_action_kind[16];
    char last_food[32];
    char last_event_text[160];
    int64_t last_care_at;
    int64_t last_decay_at;
} local_pet_t;

typedef struct {
    char word[48];
    char hint[96];
    int repeat_count;
    bool skipped;
    bool self_check_correct;
} local_dict_word_t;

typedef struct {
    char id[32];
    char subject[16];
    char title[64];
    char status[16]; /* idle | in_progress | self_check | completed */
    int current_index;
    int word_count;
    bool rewarded;
    char created_ymd[16];
    int64_t created_at;
    local_dict_word_t words[YAMI_MAX_DICTATION_WORDS];
} local_dictation_t;

typedef struct {
    char id[32];
    char kind[24];
    char summary[YAMI_MEMORY_MAX_BYTES + 4];
} local_memory_t;

typedef struct {
    char id[65];
    char name[32];
    int grade;
    char textbook_version[32];
    bool camera_consent;
    bool voiceprint_consent;
    local_pet_t pet;
    int assignment_count;
    local_assignment_t assignments[YAMI_MAX_ASSIGNMENTS_PER_STUDENT];
    local_dictation_t dictation;
    int memory_count;
    local_memory_t memories[YAMI_MAX_MEMORIES_PER_STUDENT];
} local_student_t;

typedef struct {
    char id[32];
    int student_slot; /* -1 for whole family, or 0/1 */
    char title[96];
    char spoken_text[160];
    char hhmm[8];
    uint8_t days_mask; /* bit 0 = Mon .. bit 6 = Sun */
    char once_date[16];
    bool notify_dingtalk;
    bool notify_mosaico;
    bool enabled;
    char last_triggered_ymd[16];
} local_routine_t;

typedef struct {
    int schema_version;
    char family_name[64];
    char timezone[64];
    int tz_offset_min; /* +480 for Asia/Shanghai UTC+8 */
    int quiet_start_hour;
    int quiet_end_hour;
    int active_slot;
    int student_count;
    uint32_t next_seq;
    local_student_t students[YAMI_MAX_STUDENTS];
    int routine_count;
    local_routine_t routines[YAMI_MAX_ROUTINES];
} yami_local_state_t;

typedef struct {
    bool valid;
    char name0[32];
    char name1[32];
    int active_slot;
    int pending_count;
    int task_page;
    int task_pages;
    char titles[YAMI_TASK_PAGE_SIZE][40];
    char ids[YAMI_TASK_PAGE_SIZE][65];
    int breed_id;
    char pet_name[32];
    char coins_str[16];
    char hunger_str[16];
    char happy_str[16];
    int habitat_lv;
    char habitat_name[32];
    bool is_runaway;
    int action_state;
} ui_snapshot_t;

typedef struct {
    int id;
    const char *key;
    const char *species;
    int species_idx;
    const char *species_cn;
    const char *breed_cn;
    const char *default_name;
    const char *idle_pill;
} breed_meta_t;

typedef struct {
    const char *name;
    int cost;
    int hunger;
    int happy;
    int exp;
    const char *fav_species;
    const char *icon;
    const char *short_name;
} food_meta_t;

static const breed_meta_t k_breeds[YAMI_PET_BREED_COUNT] = {
    {0, "nebula_dragon", "fantasy", 0, "奇幻星灵", "星云小龙", "星宝",   "扑闪着小翅膀在屋里巡游探险"},
    {1, "cloud_puff",    "fantasy", 0, "奇幻星灵", "棉花糖云", "绵绵",   "软乎乎地在阳光地毯上飘来飘去"},
    {2, "mochi_fox",     "fantasy", 0, "奇幻星灵", "麻薯灵狐", "莓莓",   "摇着蓬松大尾巴好奇地四处张望"},
    {3, "capybara",      "plush",   1, "萌趣伙伴", "泡芙水豚", "佛系橘", "顶着小橘子慢悠悠地在屋里散步"},
    {4, "astro_penguin", "plush",   1, "萌趣伙伴", "宇航企鹅", "啵啵",   "戴着宇航头盔一摇一摆走太空步"},
    {5, "chibi_rex",     "plush",   1, "萌趣伙伴", "呆萌恐龙", "咔咔",   "迈着小短腿开心地在房间里溜达"},
    {6, "volt_robo",     "tech",    2, "星际潮玩", "雷电机甲", "闪闪",   "闪着像素笑脸能量满满巡逻中"},
    {7, "aurora_dragon", "tech",    2, "星际潮玩", "极光星龙", "幻幻",   "泛着极光星辉轻盈地在屋内巡航"},
    {8, "sakura_fox",    "tech",    2, "星际潮玩", "樱花灵狐", "桃桃",   "伴着花瓣香气轻快地在房间踱步"},
};

static const food_meta_t k_foods[7] = {
    {"能量星果", 10, 25, 15, 15, "fantasy", "fish",   "能量星果"},
    {"星云大餐", 20, 45, 35, 35, "fantasy", "honey",  "星云大餐"},
    {"鲜脆小食", 10, 25, 15, 15, "plush",   "bone",   "鲜脆小食"},
    {"豪华大餐", 20, 45, 35, 35, "plush",   "honey",  "豪华大餐"},
    {"电池糖",   10, 25, 15, 15, "tech",    "honey",  "电池糖"},
    {"超充能量", 20, 45, 35, 35, "tech",    "honey",  "超充能量"},
    {"彩虹曲奇", 15, 15, 30, 20, "all",     "cookie", "曲奇"},
};

static const int k_species_food_indices[3][3] = {
    {0, 1, 6}, /* fantasy */
    {2, 3, 6}, /* plush */
    {4, 5, 6}, /* tech */
};

static const char *const k_habitat_names[3][4] = {
    {"奇幻树屋", "云端木阁", "阳光庭院", "星空庄园"}, /* fantasy */
    {"温馨小窝", "原木小筑", "阳光庭院", "星空庄园"}, /* plush */
    {"未来舱室", "星舰基站", "光子花园", "星空庄园"}, /* tech */
};

static const int k_habitat_upgrade_costs[3] = {40, 80, 140};

static yami_local_state_t *s_state = NULL;
static char s_state_path[256] = YAMI_DEFAULT_STATE_PATH;
static app_hello_handle_t s_ctrl = NULL;
static int s_task_page = 0;

#ifdef YAMI_HOST_TEST
static pthread_mutex_t s_engine_mutex = PTHREAD_MUTEX_INITIALIZER;
static yami_local_ui_spy_t s_ui_spy;
static int64_t s_host_time_override = -1;

static void ensure_engine_mutex(void)
{
}

static void engine_lock(void)
{
    pthread_mutex_lock(&s_engine_mutex);
}

static void engine_unlock(void)
{
    pthread_mutex_unlock(&s_engine_mutex);
}
#else
static const char *TAG = "yami_local";
static SemaphoreHandle_t s_engine_mutex = NULL;
static portMUX_TYPE s_mutex_init_lock = portMUX_INITIALIZER_UNLOCKED;

static void ensure_engine_mutex(void)
{
    if (s_engine_mutex) {
        return;
    }
    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    portENTER_CRITICAL(&s_mutex_init_lock);
    if (!s_engine_mutex) {
        s_engine_mutex = created;
        created = NULL;
    }
    portEXIT_CRITICAL(&s_mutex_init_lock);
    if (created) {
        vSemaphoreDelete(created);
    }
}

static void engine_lock(void)
{
    ensure_engine_mutex();
    if (s_engine_mutex) {
        xSemaphoreTake(s_engine_mutex, portMAX_DELAY);
    }
}

static void engine_unlock(void)
{
    if (s_engine_mutex) {
        xSemaphoreGive(s_engine_mutex);
    }
}
#endif

static void *engine_alloc(size_t sz)
{
#ifdef YAMI_HOST_TEST
    return malloc(sz);
#else
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
#endif
}

static char *print_cjson_psram_cap(cJSON *root, size_t initial_cap)
{
    if (!root) {
        return NULL;
    }
    size_t cap = initial_cap > 256 ? initial_cap : 256;
    while (cap <= 524288U) {
        char *buf = (char *)engine_alloc(cap);
        if (!buf) {
            return NULL;
        }
        if (cJSON_PrintPreallocated(root, buf, (int)cap, false)) {
            return buf;
        }
        free(buf);
        cap *= 2U;
    }
    return NULL;
}

static char *print_cjson_psram(cJSON *root)
{
    return print_cjson_psram_cap(root, 4096);
}

static int64_t get_now_epoch(void)
{
#ifdef YAMI_HOST_TEST
    if (s_host_time_override >= 0) {
        return s_host_time_override;
    }
#endif
    time_t t = time(NULL);
    return (int64_t)t;
}

static int64_t get_effective_now_epoch(bool *out_synced, int64_t *out_care_epoch)
{
    int64_t raw = get_now_epoch();
    bool synced = (raw >= YAMI_MIN_SYNCED_EPOCH);
    if (out_synced) {
        *out_synced = synced;
    }
    if (out_care_epoch) {
        *out_care_epoch = synced ? raw : 0;
    }
    return synced ? raw : YAMI_DEFAULT_EPOCH;
}

static int round_half_even_nonneg(double val)
{
    if (val <= 0.0) {
        return 0;
    }
    int floor_v = (int)val;
    double frac = val - (double)floor_v;
    if (frac > 0.5 + 1e-9) {
        return floor_v + 1;
    }
    if (frac < 0.5 - 1e-9) {
        return floor_v;
    }
    return (floor_v & 1) ? (floor_v + 1) : floor_v;
}

static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153U * (m > 2 ? (m - 3U) : (m + 9U)) + 2U) / 5U + d - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static void epoch_to_local_tm(int64_t epoch, int tz_offset_min, struct tm *out_tm)
{
    time_t local_sec = (time_t)(epoch + (int64_t)tz_offset_min * 60LL);
    gmtime_r(&local_sec, out_tm);
}

static void format_ymd(int64_t epoch, int tz_offset_min, char *out, size_t cap)
{
    struct tm tmv;
    epoch_to_local_tm(epoch, tz_offset_min, &tmv);
    int yr = tmv.tm_year + 1900;
    int mo = tmv.tm_mon + 1;
    int dy = tmv.tm_mday;
    if (yr < 0) yr = 0; else if (yr > 9999) yr = 9999;
    if (mo < 1 || mo > 12) mo = 1;
    if (dy < 1 || dy > 31) dy = 1;
    snprintf(out, cap, "%04d-%02d-%02d", yr, mo, dy);
}

static void format_hhmm(int64_t epoch, int tz_offset_min, char *out, size_t cap)
{
    struct tm tmv;
    epoch_to_local_tm(epoch, tz_offset_min, &tmv);
    int hh = tmv.tm_hour;
    int mm = tmv.tm_min;
    if (hh < 0 || hh > 23) hh = 0;
    if (mm < 0 || mm > 59) mm = 0;
    snprintf(out, cap, "%02d:%02d", hh, mm);
}

static int local_iso_weekday(const struct tm *tmv)
{
    return (tmv->tm_wday == 0) ? 7 : tmv->tm_wday;
}

static void format_iso8601_utc(int64_t epoch, char *out, size_t cap)
{
    time_t t = (time_t)(epoch > 0 ? epoch : YAMI_DEFAULT_EPOCH);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    int yr = tmv.tm_year + 1900;
    int mo = tmv.tm_mon + 1;
    int dy = tmv.tm_mday;
    int hh = tmv.tm_hour;
    int mm = tmv.tm_min;
    int ss = tmv.tm_sec;
    if (yr < 0) yr = 0; else if (yr > 9999) yr = 9999;
    if (mo < 1 || mo > 12) mo = 1;
    if (dy < 1 || dy > 31) dy = 1;
    if (hh < 0 || hh > 23) hh = 0;
    if (mm < 0 || mm > 59) mm = 0;
    if (ss < 0 || ss > 59) ss = 0;
    snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d+00:00", yr, mo, dy, hh, mm, ss);
}

static int64_t parse_iso8601_utc(const char *iso, int64_t fallback)
{
    if (!iso || iso[0] == '\0') {
        return fallback;
    }
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &hh, &mm, &ss) < 3) {
        return fallback;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > 31) {
        return fallback;
    }
    int64_t days = days_from_civil(y, (unsigned)mo, (unsigned)d);
    int64_t epoch = days * 86400LL + (int64_t)hh * 3600LL + (int64_t)mm * 60LL + (int64_t)ss;

    const char *tz = strchr(iso, 'T');
    if (tz) {
        const char *plus = strchr(tz, '+');
        const char *minus = strchr(tz, '-');
        const char *sign_p = plus ? plus : minus;
        if (sign_p) {
            int oh = 0, om = 0;
            if (sscanf(sign_p + 1, "%d:%d", &oh, &om) >= 1) {
                int64_t off_sec = (int64_t)oh * 3600LL + (int64_t)om * 60LL;
                epoch += (*sign_p == '+') ? -off_sec : off_sec;
            }
        }
    }
    return epoch;
}

static void copy_str_safe(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", src);
}

static void utf8_truncate(char *dst, size_t cap, const char *src, size_t max_bytes)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t limit = max_bytes;
    if (limit >= cap) {
        limit = cap - 1;
    }
    size_t slen = strlen(src);
    if (slen <= limit) {
        memcpy(dst, src, slen + 1);
        return;
    }
    size_t len = limit;
    while (len > 0 && (((unsigned char)src[len] & 0xC0U) == 0x80U)) {
        len--;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static const char *json_str(const cJSON *obj, const char *key)
{
    if (!obj || !key) {
        return NULL;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(item) && item->valuestring) ? item->valuestring : NULL;
}

static const char *json_str_alt(const cJSON *args, const cJSON *root, const char *key)
{
    const char *v = json_str(args, key);
    return v ? v : json_str(root, key);
}

static bool json_has_int_alt(const cJSON *args, const cJSON *root, const char *key, int *out)
{
    const cJSON *it = args ? cJSON_GetObjectItemCaseSensitive(args, key) : NULL;
    if (cJSON_IsNumber(it)) {
        *out = it->valueint;
        return true;
    }
    it = root ? cJSON_GetObjectItemCaseSensitive(root, key) : NULL;
    if (cJSON_IsNumber(it)) {
        *out = it->valueint;
        return true;
    }
    return false;
}

static bool json_bool_alt(const cJSON *args, const cJSON *root, const char *key, bool def_val)
{
    const cJSON *it = args ? cJSON_GetObjectItemCaseSensitive(args, key) : NULL;
    if (cJSON_IsBool(it)) {
        return cJSON_IsTrue(it);
    }
    it = root ? cJSON_GetObjectItemCaseSensitive(root, key) : NULL;
    if (cJSON_IsBool(it)) {
        return cJSON_IsTrue(it);
    }
    return def_val;
}

static const breed_meta_t *breed_meta_by_id(int breed_id)
{
    if (breed_id < 0 || breed_id >= YAMI_PET_BREED_COUNT) {
        return &k_breeds[0];
    }
    return &k_breeds[breed_id];
}

static int species_idx_from_str(const char *species)
{
    if (species && strcmp(species, "plush") == 0) {
        return 1;
    }
    if (species && strcmp(species, "tech") == 0) {
        return 2;
    }
    return 0;
}

static const char *habitat_name_for(const char *species, int habitat_lv)
{
    int sp = species_idx_from_str(species);
    int lv = habitat_lv;
    if (lv < 1) lv = 1;
    if (lv > 4) lv = 4;
    return k_habitat_names[sp][lv - 1];
}

static bool str_contains_icase(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static int match_breed_id(const char *raw)
{
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    /* Exact key match */
    for (int i = 0; i < YAMI_PET_BREED_COUNT; i++) {
        if (strcasecmp(raw, k_breeds[i].key) == 0) {
            return i;
        }
    }
    /* Numeric id */
    if (raw[0] >= '0' && raw[0] <= '8' && raw[1] == '\0') {
        return raw[0] - '0';
    }
    /* Chinese breed name substring */
    for (int i = 0; i < YAMI_PET_BREED_COUNT; i++) {
        if (strstr(raw, k_breeds[i].breed_cn) != NULL) {
            return i;
        }
    }
    static const struct {
        int id;
        const char *kw;
    } k_map[] = {
        {0, "星云小龙"}, {0, "星宝"}, {0, "nebula"}, {0, "小龙"}, {0, "恐龙宝宝"}, {0, "dragon"},
        {1, "棉花糖"}, {1, "云朵"}, {1, "绵绵"}, {1, "cloud"}, {1, "puff"},
        {2, "麻薯"}, {2, "灵狐"}, {2, "莓莓"}, {2, "mochi"}, {2, "fox"}, {2, "狐狸"},
        {3, "水豚"}, {3, "卡皮巴拉"}, {3, "佛系橘"}, {3, "泡芙"}, {3, "capybara"},
        {4, "宇航企鹅"}, {4, "企鹅"}, {4, "啵啵"}, {4, "penguin"}, {4, "astro"},
        {5, "恐龙"}, {5, "霸王龙"}, {5, "咔咔"}, {5, "rex"}, {5, "dino"},
        {6, "雷电"}, {6, "机甲"}, {6, "机器人"}, {6, "闪闪"}, {6, "robo"}, {6, "volt"},
        {7, "极光"}, {7, "星龙"}, {7, "幻幻"}, {7, "aurora"},
        {8, "樱花"}, {8, "桃桃"}, {8, "sakura"},
        /* Legacy fallbacks */
        {3, "orange"}, {1, "ragdoll"}, {2, "calico"}, {0, "golden"},
        {4, "husky"}, {5, "corgi"}, {6, "kabuto"}, {7, "hercules"}, {8, "elephas"},
        {0, "金毛"}, {0, "小狗"}, {0, "狗"},
        {3, "橘猫"}, {3, "小橘"}, {3, "布偶"}, {3, "三花"}, {3, "猫"},
        {6, "独角仙"}, {6, "长戟"}, {6, "毛象"}, {6, "甲壳虫"}, {6, "甲虫"},
    };
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); i++) {
        if (str_contains_icase(raw, k_map[i].kw)) {
            return k_map[i].id;
        }
    }
    return -1;
}

static int match_food_idx(const char *raw, const char *species)
{
    if (raw && raw[0] != '\0') {
        for (int i = 0; i < 7; i++) {
            if (strstr(raw, k_foods[i].name) != NULL) {
                return i;
            }
        }
        if (strstr(raw, "星果") || strstr(raw, "鱼")) return 0;
        if (strstr(raw, "星云") || strstr(raw, "罐头")) return 1;
        if (strstr(raw, "小食") || strstr(raw, "骨头")) return 2;
        if (strstr(raw, "豪华") || strstr(raw, "大餐") || strstr(raw, "鲜肉")) return 3;
        if (strstr(raw, "超充") || strstr(raw, "黑糖")) return 5;
        if (strstr(raw, "电池") || strstr(raw, "果冻")) return 4;
        if (strstr(raw, "曲奇") || strstr(raw, "零食") || strstr(raw, "饼干")) return 6;
    }
    int sp = species_idx_from_str(species);
    return k_species_food_indices[sp][0];
}

static bool pet_apply_time_decay(local_pet_t *pet, int64_t now_epoch)
{
    if (!pet || now_epoch < YAMI_MIN_SYNCED_EPOCH) {
        return false;
    }
    bool changed = false;
    if (pet->last_care_at < YAMI_MIN_SYNCED_EPOCH) {
        pet->last_care_at = now_epoch;
        pet->last_decay_at = now_epoch;
        return true;
    }
    if (pet->last_decay_at < YAMI_MIN_SYNCED_EPOCH) {
        pet->last_decay_at = pet->last_care_at;
        changed = true;
    }

    int64_t unattended_sec = (now_epoch > pet->last_care_at) ? (now_epoch - pet->last_care_at) : 0;
    int64_t delta_sec = (now_epoch > pet->last_decay_at) ? (now_epoch - pet->last_decay_at) : 0;
    double unattended_hours = (double)unattended_sec / 3600.0;
    double delta_hours = (double)delta_sec / 3600.0;

    if (unattended_sec >= YAMI_PET_RUNAWAY_SEC && !pet->is_runaway) {
        pet->is_runaway = true;
        pet->hunger = 0;
        pet->happiness = 0;
        copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "runaway");
        pet->last_decay_at = now_epoch;
        snprintf(pet->last_event_text, sizeof(pet->last_event_text),
                 "整整一周没喂食和陪伴，%s留下一封小信离家出走了，需花%d币召回。",
                 pet->pet_name, YAMI_PET_RECALL_COST);
        return true;
    }

    if (delta_hours >= 0.25 && !pet->is_runaway) {
        double rate_per_hour = 100.0 / 168.0;
        int drop = round_half_even_nonneg(delta_hours * rate_per_hour);
        if (drop >= 1) {
            pet->hunger = (pet->hunger > drop) ? (pet->hunger - drop) : 0;
            pet->happiness = (pet->happiness > drop) ? (pet->happiness - drop) : 0;
            pet->last_decay_at = now_epoch;
            changed = true;
            if (pet->hunger <= 0 || pet->happiness <= 0) {
                pet->is_runaway = true;
                pet->hunger = 0;
                pet->happiness = 0;
                copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "runaway");
                snprintf(pet->last_event_text, sizeof(pet->last_event_text),
                         "%s太饿太孤单，留下一封小信离家出走了，需花%d币召回。",
                         pet->pet_name, YAMI_PET_RECALL_COST);
            } else if (pet->hunger < 40 || pet->happiness < 40 || unattended_hours >= 72.0) {
                copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "hungry");
            }
        }
    }
    return changed;
}

static int pet_compute_action_state(const local_pet_t *pet, int64_t now_epoch,
                                    const char **out_key, const char **out_pill,
                                    char *pill_buf, size_t pill_cap, double *out_unattended_h)
{
    int64_t unattended_sec = 0;
    if (now_epoch >= YAMI_MIN_SYNCED_EPOCH && pet->last_care_at >= YAMI_MIN_SYNCED_EPOCH &&
        now_epoch > pet->last_care_at) {
        unattended_sec = now_epoch - pet->last_care_at;
    }
    double unattended_hours = (double)unattended_sec / 3600.0;
    if (out_unattended_h) {
        *out_unattended_h = (double)round_half_even_nonneg(unattended_hours * 10.0) / 10.0;
    }

    if (pet->is_runaway || pet->hunger <= 0 || pet->happiness <= 0) {
        *out_key = "runaway";
        *out_pill = "7天没被照顾，留下一封小信离家出走了…";
        return 3;
    }
    if (pet->hunger < 40 || pet->happiness < 40 || unattended_sec >= YAMI_PET_HUNGRY_SEC) {
        *out_key = "hungry_sad";
        *out_pill = "肚子咕咕叫，眼巴巴守着空食盆等你…";
        return 2;
    }
    const char *kind = pet->last_action_kind;
    if ((strcmp(kind, "feed") == 0 || strcmp(kind, "play") == 0 ||
         strcmp(kind, "upgrade") == 0 || strcmp(kind, "recall") == 0) &&
        unattended_sec <= YAMI_PET_JOY_SEC) {
        *out_key = "eating_joy";
        if (strcmp(kind, "feed") == 0) {
            const char *food = pet->last_food[0] ? pet->last_food : "美食";
            snprintf(pill_buf, pill_cap, "津津有味品尝%s，幸福得直冒爱心！", food);
        } else if (strcmp(kind, "play") == 0) {
            snprintf(pill_buf, pill_cap, "开心地蹭蹭你的手心，发出满足呼噜声！");
        } else if (strcmp(kind, "upgrade") == 0) {
            snprintf(pill_buf, pill_cap, "搬进宽敞的新小窝，兴奋地转圈圈！");
        } else {
            snprintf(pill_buf, pill_cap, "终于被你接回家啦，扑进怀里摇尾巴！");
        }
        *out_pill = pill_buf;
        return 1;
    }

    const breed_meta_t *meta = breed_meta_by_id(pet->breed_id);
    *out_key = "happy_idle";
    *out_pill = meta->idle_pill;
    return 0;
}

static cJSON *pet_to_cjson(const local_student_t *stu, int64_t now_epoch)
{
    const local_pet_t *pet = &stu->pet;
    const breed_meta_t *meta = breed_meta_by_id(pet->breed_id);
    const char *hab_name = habitat_name_for(meta->species, pet->habitat_lv);
    const char *state_key = "happy_idle";
    const char *pill_text = meta->idle_pill;
    char pill_buf[96];
    double unattended_h = 0.0;
    int action_state = pet_compute_action_state(pet, now_epoch, &state_key, &pill_text,
                                                pill_buf, sizeof(pill_buf), &unattended_h);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "student_id", stu->id);
    cJSON_AddStringToObject(root, "species", meta->species);
    cJSON_AddStringToObject(root, "species_cn", meta->species_cn);
    cJSON_AddStringToObject(root, "breed", meta->key);
    cJSON_AddStringToObject(root, "breed_cn", meta->breed_cn);
    cJSON_AddNumberToObject(root, "breed_id", meta->id);
    cJSON_AddStringToObject(root, "pet_name", pet->pet_name);
    cJSON_AddNumberToObject(root, "coins", pet->coins);
    cJSON_AddNumberToObject(root, "hunger", pet->hunger);
    cJSON_AddNumberToObject(root, "happiness", pet->happiness);
    cJSON_AddNumberToObject(root, "level", pet->level);
    cJSON_AddNumberToObject(root, "exp", pet->exp);
    cJSON_AddNumberToObject(root, "habitat_lv", pet->habitat_lv);
    cJSON_AddStringToObject(root, "habitat_name", hab_name);
    if (pet->habitat_lv >= 1 && pet->habitat_lv <= 3) {
        cJSON_AddNumberToObject(root, "next_habitat_cost", k_habitat_upgrade_costs[pet->habitat_lv - 1]);
    } else {
        cJSON_AddNullToObject(root, "next_habitat_cost");
    }
    cJSON_AddBoolToObject(root, "is_runaway", pet->is_runaway);
    cJSON_AddNumberToObject(root, "recall_cost", YAMI_PET_RECALL_COST);
    cJSON_AddNumberToObject(root, "action_state", action_state);
    cJSON_AddStringToObject(root, "action_state_key", state_key);
    cJSON_AddStringToObject(root, "status_pill_text", pill_text);
    cJSON_AddNumberToObject(root, "unattended_hours", unattended_h);

    cJSON *foods = cJSON_AddArrayToObject(root, "foods");
    int sp = meta->species_idx;
    for (int i = 0; i < 3; i++) {
        const food_meta_t *fm = &k_foods[k_species_food_indices[sp][i]];
        cJSON *fobj = cJSON_CreateObject();
        cJSON_AddNumberToObject(fobj, "slot", i);
        cJSON_AddStringToObject(fobj, "key", fm->name);
        cJSON_AddStringToObject(fobj, "label", fm->short_name);
        cJSON_AddNumberToObject(fobj, "cost", fm->cost);
        cJSON_AddNumberToObject(fobj, "hunger", fm->hunger);
        cJSON_AddNumberToObject(fobj, "happy", fm->happy);
        cJSON_AddStringToObject(fobj, "icon", fm->icon);
        cJSON_AddItemToArray(foods, fobj);
    }

    if (pet->last_food[0]) {
        cJSON_AddStringToObject(root, "last_food", pet->last_food);
    } else {
        cJSON_AddNullToObject(root, "last_food");
    }
    cJSON_AddStringToObject(root, "last_event_text", pet->last_event_text);
    return root;
}

static void init_default_pet(local_pet_t *pet, int64_t now_epoch)
{
    memset(pet, 0, sizeof(*pet));
    pet->breed_id = 0;
    copy_str_safe(pet->species, sizeof(pet->species), k_breeds[0].species);
    copy_str_safe(pet->breed, sizeof(pet->breed), k_breeds[0].key);
    copy_str_safe(pet->pet_name, sizeof(pet->pet_name), k_breeds[0].default_name);
    pet->coins = 45;
    pet->hunger = 88;
    pet->happiness = 92;
    pet->level = 1;
    pet->exp = 0;
    pet->habitat_lv = 1;
    pet->is_runaway = false;
    copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "idle");
    copy_str_safe(pet->last_event_text, sizeof(pet->last_event_text), "星宝正扑闪着小翅膀在屋里巡游探险呢！");
    pet->last_care_at = now_epoch;
    pet->last_decay_at = now_epoch;
}

static void init_default_state_locked(yami_local_state_t *st, int64_t now_epoch)
{
    memset(st, 0, sizeof(*st));
    st->schema_version = 1;
    copy_str_safe(st->family_name, sizeof(st->family_name), "小禾乐乐家");
    copy_str_safe(st->timezone, sizeof(st->timezone), "Asia/Shanghai");
    st->tz_offset_min = 480;
    st->quiet_start_hour = 20;
    st->quiet_end_hour = 7;
    st->active_slot = 0;
    st->student_count = 2;
    st->next_seq = 1;

    copy_str_safe(st->students[0].id, sizeof(st->students[0].id), "stu_he");
    copy_str_safe(st->students[0].name, sizeof(st->students[0].name), "小禾");
    st->students[0].grade = 4;
    copy_str_safe(st->students[0].textbook_version, sizeof(st->students[0].textbook_version), "人教版");
    st->students[0].camera_consent = true;
    copy_str_safe(st->students[0].dictation.status, sizeof(st->students[0].dictation.status), "idle");
    init_default_pet(&st->students[0].pet, now_epoch);

    copy_str_safe(st->students[1].id, sizeof(st->students[1].id), "stu_le");
    copy_str_safe(st->students[1].name, sizeof(st->students[1].name), "乐乐");
    st->students[1].grade = 3;
    copy_str_safe(st->students[1].textbook_version, sizeof(st->students[1].textbook_version), "人教版");
    st->students[1].camera_consent = false;
    copy_str_safe(st->students[1].dictation.status, sizeof(st->students[1].dictation.status), "idle");
    init_default_pet(&st->students[1].pet, now_epoch);
}

static local_student_t *active_student_locked(void)
{
    if (!s_state || s_state->student_count <= 0) {
        return NULL;
    }
    int slot = s_state->active_slot;
    if (slot < 0 || slot >= s_state->student_count) {
        slot = 0;
        s_state->active_slot = 0;
    }
    return &s_state->students[slot];
}

static void next_id_locked(const char *prefix, int64_t now_epoch, char *out, size_t cap)
{
    uint32_t seq = s_state->next_seq++;
    uint32_t ts = (uint32_t)(now_epoch > 0 ? (now_epoch & 0xFFFFFFFFLL) : 0);
    snprintf(out, cap, "%s_%08x_%04x", prefix, (unsigned)ts, (unsigned)seq);
}

/* ==================== Serialization (state.json) ==================== */

static cJSON *dictation_to_cjson(const local_dictation_t *d)
{
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "id", d->id);
    cJSON_AddStringToObject(obj, "subject", d->subject);
    cJSON_AddStringToObject(obj, "title", d->title);
    cJSON_AddStringToObject(obj, "status", d->status[0] ? d->status : "idle");
    cJSON_AddNumberToObject(obj, "current_index", d->current_index);
    cJSON_AddNumberToObject(obj, "word_count", d->word_count);
    cJSON_AddBoolToObject(obj, "rewarded", d->rewarded);
    cJSON_AddStringToObject(obj, "created_ymd", d->created_ymd);
    cJSON_AddNumberToObject(obj, "created_at", (double)d->created_at);
    cJSON *warr = cJSON_AddArrayToObject(obj, "words");
    for (int i = 0; i < d->word_count && i < YAMI_MAX_DICTATION_WORDS; i++) {
        cJSON *w = cJSON_CreateObject();
        cJSON_AddStringToObject(w, "word", d->words[i].word);
        cJSON_AddStringToObject(w, "hint", d->words[i].hint);
        cJSON_AddNumberToObject(w, "repeat_count", d->words[i].repeat_count);
        cJSON_AddBoolToObject(w, "skipped", d->words[i].skipped);
        cJSON_AddBoolToObject(w, "self_check_correct", d->words[i].self_check_correct);
        cJSON_AddItemToArray(warr, w);
    }
    return obj;
}

static cJSON *routine_to_cjson(const local_routine_t *r, const yami_local_state_t *st)
{
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "id", r->id);
    if (r->student_slot >= 0 && r->student_slot < st->student_count) {
        cJSON_AddStringToObject(obj, "student_id", st->students[r->student_slot].id);
        cJSON_AddNumberToObject(obj, "student_slot", r->student_slot);
    } else {
        cJSON_AddNullToObject(obj, "student_id");
        cJSON_AddNumberToObject(obj, "student_slot", -1);
    }
    cJSON_AddStringToObject(obj, "title", r->title);
    cJSON_AddStringToObject(obj, "spoken_text", r->spoken_text);
    cJSON_AddStringToObject(obj, "time_hhmm", r->hhmm);
    cJSON_AddNumberToObject(obj, "days_mask", r->days_mask);
    cJSON *days = cJSON_AddArrayToObject(obj, "days_of_week");
    for (int d = 1; d <= 7; d++) {
        if (r->days_mask & (uint8_t)(1U << (d - 1))) {
            cJSON_AddItemToArray(days, cJSON_CreateNumber(d));
        }
    }
    if (r->once_date[0]) {
        cJSON_AddStringToObject(obj, "once_date", r->once_date);
    } else {
        cJSON_AddNullToObject(obj, "once_date");
    }
    cJSON_AddBoolToObject(obj, "notify_dingtalk", r->notify_dingtalk);
    cJSON_AddBoolToObject(obj, "notify_mosaico", r->notify_mosaico);
    cJSON_AddBoolToObject(obj, "enabled", r->enabled);
    if (r->last_triggered_ymd[0]) {
        cJSON_AddStringToObject(obj, "last_triggered_ymd", r->last_triggered_ymd);
    } else {
        cJSON_AddNullToObject(obj, "last_triggered_ymd");
    }
    return obj;
}

static cJSON *state_to_cjson_locked(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "schema_version", s_state->schema_version);
    cJSON_AddStringToObject(root, "family_name", s_state->family_name);
    cJSON_AddStringToObject(root, "timezone", s_state->timezone);
    cJSON_AddNumberToObject(root, "tz_offset_min", s_state->tz_offset_min);
    cJSON_AddNumberToObject(root, "quiet_start_hour", s_state->quiet_start_hour);
    cJSON_AddNumberToObject(root, "quiet_end_hour", s_state->quiet_end_hour);
    cJSON_AddNumberToObject(root, "active_slot", s_state->active_slot);
    cJSON_AddNumberToObject(root, "student_count", s_state->student_count);
    cJSON_AddNumberToObject(root, "next_seq", s_state->next_seq);

    cJSON *sarr = cJSON_AddArrayToObject(root, "students");
    for (int i = 0; i < s_state->student_count && i < YAMI_MAX_STUDENTS; i++) {
        const local_student_t *stu = &s_state->students[i];
        cJSON *sobj = cJSON_CreateObject();
        cJSON_AddStringToObject(sobj, "id", stu->id);
        cJSON_AddStringToObject(sobj, "name", stu->name);
        cJSON_AddNumberToObject(sobj, "grade", stu->grade);
        cJSON_AddStringToObject(sobj, "textbook_version", stu->textbook_version);
        cJSON_AddBoolToObject(sobj, "camera_consent", stu->camera_consent);
        cJSON_AddBoolToObject(sobj, "voiceprint_consent", stu->voiceprint_consent);

        cJSON *pobj = cJSON_CreateObject();
        const local_pet_t *p = &stu->pet;
        cJSON_AddNumberToObject(pobj, "breed_id", p->breed_id);
        cJSON_AddStringToObject(pobj, "species", p->species);
        cJSON_AddStringToObject(pobj, "breed", p->breed);
        cJSON_AddStringToObject(pobj, "pet_name", p->pet_name);
        cJSON_AddNumberToObject(pobj, "coins", p->coins);
        cJSON_AddNumberToObject(pobj, "hunger", p->hunger);
        cJSON_AddNumberToObject(pobj, "happiness", p->happiness);
        cJSON_AddNumberToObject(pobj, "level", p->level);
        cJSON_AddNumberToObject(pobj, "exp", p->exp);
        cJSON_AddNumberToObject(pobj, "habitat_lv", p->habitat_lv);
        cJSON_AddBoolToObject(pobj, "is_runaway", p->is_runaway);
        cJSON_AddStringToObject(pobj, "last_action_kind", p->last_action_kind);
        cJSON_AddStringToObject(pobj, "last_food", p->last_food);
        cJSON_AddStringToObject(pobj, "last_event_text", p->last_event_text);
        cJSON_AddNumberToObject(pobj, "last_care_at", (double)p->last_care_at);
        cJSON_AddNumberToObject(pobj, "last_decay_at", (double)p->last_decay_at);
        cJSON_AddItemToObject(sobj, "pet", pobj);

        cJSON *aarr = cJSON_AddArrayToObject(sobj, "assignments");
        for (int j = 0; j < stu->assignment_count && j < YAMI_MAX_ASSIGNMENTS_PER_STUDENT; j++) {
            const local_assignment_t *a = &stu->assignments[j];
            cJSON *aobj = cJSON_CreateObject();
            cJSON_AddStringToObject(aobj, "id", a->id);
            cJSON_AddStringToObject(aobj, "subject", a->subject);
            cJSON_AddStringToObject(aobj, "content", a->content);
            cJSON_AddStringToObject(aobj, "page_ref", a->page_ref);
            cJSON_AddStringToObject(aobj, "item_range", a->item_range);
            cJSON_AddStringToObject(aobj, "submission_mode", a->submission_mode);
            cJSON_AddStringToObject(aobj, "date_ymd", a->date_ymd);
            cJSON_AddBoolToObject(aobj, "completed", a->completed);
            cJSON_AddBoolToObject(aobj, "completion_rewarded", a->completion_rewarded);
            cJSON_AddBoolToObject(aobj, "needs_parent_confirm", a->needs_parent_confirm);
            cJSON_AddNumberToObject(aobj, "coins_awarded", a->coins_awarded);
            cJSON_AddNumberToObject(aobj, "version", a->version);
            cJSON_AddNumberToObject(aobj, "published_at", (double)a->published_at);
            cJSON_AddNumberToObject(aobj, "updated_at", (double)a->updated_at);
            cJSON_AddItemToArray(aarr, aobj);
        }

        cJSON_AddItemToObject(sobj, "dictation", dictation_to_cjson(&stu->dictation));

        cJSON *marr = cJSON_AddArrayToObject(sobj, "memories");
        for (int j = 0; j < stu->memory_count && j < YAMI_MAX_MEMORIES_PER_STUDENT; j++) {
            cJSON *mobj = cJSON_CreateObject();
            cJSON_AddStringToObject(mobj, "id", stu->memories[j].id);
            cJSON_AddStringToObject(mobj, "kind", stu->memories[j].kind);
            cJSON_AddStringToObject(mobj, "summary", stu->memories[j].summary);
            cJSON_AddItemToArray(marr, mobj);
        }

        cJSON_AddItemToArray(sarr, sobj);
    }

    cJSON *rarr = cJSON_AddArrayToObject(root, "routines");
    for (int i = 0; i < s_state->routine_count && i < YAMI_MAX_ROUTINES; i++) {
        cJSON_AddItemToArray(rarr, routine_to_cjson(&s_state->routines[i], s_state));
    }

    return root;
}

static esp_err_t save_state_locked(void)
{
    if (!s_state) {
        return ESP_FAIL;
    }
    cJSON *root = state_to_cjson_locked();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    char *raw = print_cjson_psram_cap(root, 16384);
    cJSON_Delete(root);
    if (!raw) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = yami_storage_write_atomic(s_state_path, raw, strlen(raw));
    free(raw);
    return err;
}

static void parse_dictation_from_cjson(const cJSON *dobj, local_dictation_t *d)
{
    memset(d, 0, sizeof(*d));
    copy_str_safe(d->status, sizeof(d->status), "idle");
    if (!cJSON_IsObject(dobj)) {
        return;
    }
    copy_str_safe(d->id, sizeof(d->id), json_str(dobj, "id"));
    copy_str_safe(d->subject, sizeof(d->subject), json_str(dobj, "subject") ? json_str(dobj, "subject") : "语文");
    copy_str_safe(d->title, sizeof(d->title), json_str(dobj, "title"));
    const char *st = json_str(dobj, "status");
    if (st && st[0]) {
        copy_str_safe(d->status, sizeof(d->status), st);
    }
    const cJSON *idx = cJSON_GetObjectItemCaseSensitive(dobj, "current_index");
    if (cJSON_IsNumber(idx)) d->current_index = idx->valueint;
    const cJSON *rew = cJSON_GetObjectItemCaseSensitive(dobj, "rewarded");
    d->rewarded = cJSON_IsTrue(rew);
    copy_str_safe(d->created_ymd, sizeof(d->created_ymd), json_str(dobj, "created_ymd"));
    const cJSON *cat = cJSON_GetObjectItemCaseSensitive(dobj, "created_at");
    if (cJSON_IsNumber(cat)) d->created_at = (int64_t)cat->valuedouble;

    const cJSON *warr = cJSON_GetObjectItemCaseSensitive(dobj, "words");
    if (cJSON_IsArray(warr)) {
        const cJSON *w = NULL;
        cJSON_ArrayForEach(w, warr) {
            if (d->word_count >= YAMI_MAX_DICTATION_WORDS) break;
            if (cJSON_IsString(w) && w->valuestring && w->valuestring[0]) {
                copy_str_safe(d->words[d->word_count].word, sizeof(d->words[0].word), w->valuestring);
                d->words[d->word_count].self_check_correct = true;
                d->word_count++;
            } else if (cJSON_IsObject(w)) {
                const char *ws = json_str(w, "word");
                if (!ws || !ws[0]) continue;
                local_dict_word_t *dw = &d->words[d->word_count++];
                copy_str_safe(dw->word, sizeof(dw->word), ws);
                const char *hs = json_str(w, "hint");
                if (!hs) hs = json_str(w, "hint_or_meaning");
                copy_str_safe(dw->hint, sizeof(dw->hint), hs);
                const cJSON *rc = cJSON_GetObjectItemCaseSensitive(w, "repeat_count");
                if (cJSON_IsNumber(rc)) dw->repeat_count = rc->valueint;
                dw->skipped = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(w, "skipped"));
                const cJSON *scc = cJSON_GetObjectItemCaseSensitive(w, "self_check_correct");
                dw->self_check_correct = cJSON_IsBool(scc) ? cJSON_IsTrue(scc) : !dw->skipped;
            }
        }
    }
    if (d->current_index < 0) d->current_index = 0;
    if (d->word_count > 0 && d->current_index >= d->word_count) {
        d->current_index = d->word_count - 1;
    }
}

static bool parse_routine_from_cjson(const cJSON *robj, const yami_local_state_t *st, local_routine_t *r)
{
    if (!cJSON_IsObject(robj)) return false;
    const char *title = json_str(robj, "title");
    const char *hhmm = json_str(robj, "time_hhmm");
    if (!hhmm) hhmm = json_str(robj, "hhmm");
    if (!title || !title[0] || !hhmm || !hhmm[0]) return false;

    memset(r, 0, sizeof(*r));
    copy_str_safe(r->id, sizeof(r->id), json_str(robj, "id"));
    copy_str_safe(r->title, sizeof(r->title), title);
    const char *spoken = json_str(robj, "spoken_text");
    copy_str_safe(r->spoken_text, sizeof(r->spoken_text), (spoken && spoken[0]) ? spoken : title);
    copy_str_safe(r->hhmm, sizeof(r->hhmm), hhmm);

    r->student_slot = -1;
    const cJSON *sslot = cJSON_GetObjectItemCaseSensitive(robj, "student_slot");
    if (cJSON_IsNumber(sslot)) {
        r->student_slot = sslot->valueint;
    } else {
        const char *sid = json_str(robj, "student_id");
        if (sid) {
            for (int i = 0; i < st->student_count; i++) {
                if (strcmp(st->students[i].id, sid) == 0) {
                    r->student_slot = i;
                    break;
                }
            }
        }
    }

    const cJSON *dmask = cJSON_GetObjectItemCaseSensitive(robj, "days_mask");
    const cJSON *darr = cJSON_GetObjectItemCaseSensitive(robj, "days_of_week");
    if (cJSON_IsArray(darr) && cJSON_GetArraySize(darr) > 0) {
        uint8_t mask = 0;
        const cJSON *d = NULL;
        cJSON_ArrayForEach(d, darr) {
            if (cJSON_IsNumber(d) && d->valueint >= 1 && d->valueint <= 7) {
                mask |= (uint8_t)(1U << (d->valueint - 1));
            }
        }
        r->days_mask = mask;
    } else if (cJSON_IsNumber(dmask)) {
        r->days_mask = (uint8_t)(dmask->valueint & 0x7F);
    } else {
        r->days_mask = 0x1F;
    }

    copy_str_safe(r->once_date, sizeof(r->once_date), json_str(robj, "once_date"));
    if (r->once_date[0]) {
        r->days_mask = 0;
    }

    const cJSON *nd = cJSON_GetObjectItemCaseSensitive(robj, "notify_dingtalk");
    r->notify_dingtalk = cJSON_IsBool(nd) ? cJSON_IsTrue(nd) : true;
    const cJSON *nm = cJSON_GetObjectItemCaseSensitive(robj, "notify_mosaico");
    r->notify_mosaico = cJSON_IsBool(nm) ? cJSON_IsTrue(nm) : true;
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(robj, "enabled");
    r->enabled = cJSON_IsBool(en) ? cJSON_IsTrue(en) : true;

    const char *ltd = json_str(robj, "last_triggered_ymd");
    if (!ltd) ltd = json_str(robj, "last_fired_date");
    copy_str_safe(r->last_triggered_ymd, sizeof(r->last_triggered_ymd), ltd);
    return true;
}

static bool state_from_cjson(const cJSON *root, yami_local_state_t *st, int64_t now_epoch)
{
    if (!cJSON_IsObject(root)) return false;
    const cJSON *sarr = cJSON_GetObjectItemCaseSensitive(root, "students");
    if (!cJSON_IsArray(sarr) || cJSON_GetArraySize(sarr) <= 0) return false;

    init_default_state_locked(st, now_epoch);

    const char *fn = json_str(root, "family_name");
    if (fn && fn[0]) copy_str_safe(st->family_name, sizeof(st->family_name), fn);
    const char *tz = json_str(root, "timezone");
    if (tz && tz[0]) copy_str_safe(st->timezone, sizeof(st->timezone), tz);
    const cJSON *tzo = cJSON_GetObjectItemCaseSensitive(root, "tz_offset_min");
    if (cJSON_IsNumber(tzo)) st->tz_offset_min = tzo->valueint;
    const cJSON *qh1 = cJSON_GetObjectItemCaseSensitive(root, "quiet_start_hour");
    if (cJSON_IsNumber(qh1)) st->quiet_start_hour = qh1->valueint;
    const cJSON *qh2 = cJSON_GetObjectItemCaseSensitive(root, "quiet_end_hour");
    if (cJSON_IsNumber(qh2)) st->quiet_end_hour = qh2->valueint;
    const cJSON *nseq = cJSON_GetObjectItemCaseSensitive(root, "next_seq");
    if (cJSON_IsNumber(nseq) && nseq->valueint > 0) st->next_seq = (uint32_t)nseq->valueint;

    int count = 0;
    const cJSON *sobj = NULL;
    cJSON_ArrayForEach(sobj, sarr) {
        if (count >= YAMI_MAX_STUDENTS) break;
        if (!cJSON_IsObject(sobj)) return false;
        const char *sname = json_str(sobj, "name");
        if (!sname || !sname[0]) return false;

        local_student_t *stu = &st->students[count];
        memset(stu, 0, sizeof(*stu));
        const char *sid = json_str(sobj, "id");
        if (sid && sid[0]) {
            copy_str_safe(stu->id, sizeof(stu->id), sid);
        } else {
            snprintf(stu->id, sizeof(stu->id), "stu_%d", count);
        }
        copy_str_safe(stu->name, sizeof(stu->name), sname);
        const cJSON *gr = cJSON_GetObjectItemCaseSensitive(sobj, "grade");
        stu->grade = cJSON_IsNumber(gr) ? gr->valueint : 4;
        const char *tb = json_str(sobj, "textbook_version");
        copy_str_safe(stu->textbook_version, sizeof(stu->textbook_version), (tb && tb[0]) ? tb : "人教版");
        stu->camera_consent = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sobj, "camera_consent"));
        stu->voiceprint_consent = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sobj, "voiceprint_consent"));

        init_default_pet(&stu->pet, now_epoch);
        const cJSON *pobj = cJSON_GetObjectItemCaseSensitive(sobj, "pet");
        if (cJSON_IsObject(pobj)) {
            int bid = -1;
            const char *bstr = json_str(pobj, "breed");
            if (bstr) bid = match_breed_id(bstr);
            if (bid < 0) {
                const cJSON *bid_it = cJSON_GetObjectItemCaseSensitive(pobj, "breed_id");
                if (cJSON_IsNumber(bid_it) && bid_it->valueint >= 0 && bid_it->valueint < YAMI_PET_BREED_COUNT) {
                    bid = bid_it->valueint;
                }
            }
            if (bid >= 0) {
                const breed_meta_t *bm = breed_meta_by_id(bid);
                stu->pet.breed_id = bm->id;
                copy_str_safe(stu->pet.breed, sizeof(stu->pet.breed), bm->key);
                copy_str_safe(stu->pet.species, sizeof(stu->pet.species), bm->species);
            }
            const char *pname = json_str(pobj, "pet_name");
            if (pname && pname[0]) copy_str_safe(stu->pet.pet_name, sizeof(stu->pet.pet_name), pname);
            const cJSON *coins = cJSON_GetObjectItemCaseSensitive(pobj, "coins");
            if (cJSON_IsNumber(coins)) stu->pet.coins = coins->valueint < 0 ? 0 : coins->valueint;
            const cJSON *hung = cJSON_GetObjectItemCaseSensitive(pobj, "hunger");
            if (cJSON_IsNumber(hung)) stu->pet.hunger = hung->valueint;
            const cJSON *hap = cJSON_GetObjectItemCaseSensitive(pobj, "happiness");
            if (cJSON_IsNumber(hap)) stu->pet.happiness = hap->valueint;
            const cJSON *lv = cJSON_GetObjectItemCaseSensitive(pobj, "level");
            if (cJSON_IsNumber(lv) && lv->valueint >= 1) stu->pet.level = lv->valueint;
            const cJSON *exp = cJSON_GetObjectItemCaseSensitive(pobj, "exp");
            if (cJSON_IsNumber(exp) && exp->valueint >= 0) stu->pet.exp = exp->valueint;
            const cJSON *hlv = cJSON_GetObjectItemCaseSensitive(pobj, "habitat_lv");
            if (cJSON_IsNumber(hlv) && hlv->valueint >= 1 && hlv->valueint <= 4) stu->pet.habitat_lv = hlv->valueint;
            stu->pet.is_runaway = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(pobj, "is_runaway"));
            const char *lak = json_str(pobj, "last_action_kind");
            if (lak && lak[0]) copy_str_safe(stu->pet.last_action_kind, sizeof(stu->pet.last_action_kind), lak);
            const char *lf = json_str(pobj, "last_food");
            if (lf) copy_str_safe(stu->pet.last_food, sizeof(stu->pet.last_food), lf);
            const char *le = json_str(pobj, "last_event_text");
            if (le && le[0]) copy_str_safe(stu->pet.last_event_text, sizeof(stu->pet.last_event_text), le);
            const cJSON *lca = cJSON_GetObjectItemCaseSensitive(pobj, "last_care_at");
            if (cJSON_IsNumber(lca)) stu->pet.last_care_at = (int64_t)lca->valuedouble;
            const cJSON *lda = cJSON_GetObjectItemCaseSensitive(pobj, "last_decay_at");
            if (cJSON_IsNumber(lda)) stu->pet.last_decay_at = (int64_t)lda->valuedouble;
        }

        const cJSON *aarr = cJSON_GetObjectItemCaseSensitive(sobj, "assignments");
        if (cJSON_IsArray(aarr)) {
            const cJSON *aobj = NULL;
            cJSON_ArrayForEach(aobj, aarr) {
                if (stu->assignment_count >= YAMI_MAX_ASSIGNMENTS_PER_STUDENT) break;
                if (!cJSON_IsObject(aobj)) continue;
                const char *content = json_str(aobj, "content");
                if (!content || !content[0]) continue;
                local_assignment_t *a = &stu->assignments[stu->assignment_count++];
                memset(a, 0, sizeof(*a));
                copy_str_safe(a->id, sizeof(a->id), json_str(aobj, "id"));
                copy_str_safe(a->subject, sizeof(a->subject), json_str(aobj, "subject") ? json_str(aobj, "subject") : "数学");
                copy_str_safe(a->content, sizeof(a->content), content);
                copy_str_safe(a->page_ref, sizeof(a->page_ref), json_str(aobj, "page_ref"));
                copy_str_safe(a->item_range, sizeof(a->item_range), json_str(aobj, "item_range"));
                const char *sm = json_str(aobj, "submission_mode");
                copy_str_safe(a->submission_mode, sizeof(a->submission_mode), (sm && sm[0]) ? sm : "paper_next_day");
                copy_str_safe(a->date_ymd, sizeof(a->date_ymd), json_str(aobj, "date_ymd"));
                a->completed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(aobj, "completed"));
                a->completion_rewarded = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(aobj, "completion_rewarded"));
                a->needs_parent_confirm = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(aobj, "needs_parent_confirm"));
                const cJSON *ca = cJSON_GetObjectItemCaseSensitive(aobj, "coins_awarded");
                if (cJSON_IsNumber(ca)) a->coins_awarded = ca->valueint;
                const cJSON *ver = cJSON_GetObjectItemCaseSensitive(aobj, "version");
                a->version = cJSON_IsNumber(ver) && ver->valueint > 0 ? ver->valueint : 1;
                const cJSON *pa = cJSON_GetObjectItemCaseSensitive(aobj, "published_at");
                if (cJSON_IsNumber(pa)) a->published_at = (int64_t)pa->valuedouble;
                const cJSON *ua = cJSON_GetObjectItemCaseSensitive(aobj, "updated_at");
                if (cJSON_IsNumber(ua)) a->updated_at = (int64_t)ua->valuedouble;
            }
        }

        parse_dictation_from_cjson(cJSON_GetObjectItemCaseSensitive(sobj, "dictation"), &stu->dictation);

        const cJSON *marr = cJSON_GetObjectItemCaseSensitive(sobj, "memories");
        if (cJSON_IsArray(marr)) {
            const cJSON *mobj = NULL;
            cJSON_ArrayForEach(mobj, marr) {
                if (stu->memory_count >= YAMI_MAX_MEMORIES_PER_STUDENT) break;
                if (!cJSON_IsObject(mobj)) continue;
                const char *sum = json_str(mobj, "summary");
                if (!sum || !sum[0]) continue;
                local_memory_t *m = &stu->memories[stu->memory_count++];
                copy_str_safe(m->id, sizeof(m->id), json_str(mobj, "id"));
                const char *kd = json_str(mobj, "kind");
                copy_str_safe(m->kind, sizeof(m->kind), (kd && kd[0]) ? kd : "preference");
                utf8_truncate(m->summary, sizeof(m->summary), sum, YAMI_MEMORY_MAX_BYTES);
            }
        }

        count++;
    }

    st->student_count = count;
    const cJSON *aslot = cJSON_GetObjectItemCaseSensitive(root, "active_slot");
    st->active_slot = (cJSON_IsNumber(aslot) && aslot->valueint >= 0 && aslot->valueint < count)
                          ? aslot->valueint
                          : 0;

    st->routine_count = 0;
    const cJSON *rarr = cJSON_GetObjectItemCaseSensitive(root, "routines");
    if (cJSON_IsArray(rarr)) {
        const cJSON *robj = NULL;
        cJSON_ArrayForEach(robj, rarr) {
            if (st->routine_count >= YAMI_MAX_ROUTINES) break;
            if (parse_routine_from_cjson(robj, st, &st->routines[st->routine_count])) {
                st->routine_count++;
            }
        }
    }

    return true;
}

/* ==================== UI Sync & Host Spy ==================== */

static const char *safe_ui_subject(const char *subject, const char *fallback)
{
    if (subject &&
        (strcmp(subject, "语文") == 0 || strcmp(subject, "数学") == 0 ||
         strcmp(subject, "英语") == 0 || strcmp(subject, "科学") == 0)) {
        return subject;
    }
    return fallback;
}

static void format_task_label(const local_assignment_t *a, char *out, size_t cap)
{
    const char *subj = safe_ui_subject(a ? a->subject : NULL, "今日");
    const char *tag = "今日作业";
    if (strstr(a->content, "听写")) {
        tag = "语音听写";
    } else if (strstr(a->content, "朗读") || strstr(a->content, "背诵")) {
        tag = "课文朗读";
    } else if (strstr(a->content, "练习") || strstr(a->content, "计算")) {
        tag = "练习册";
    }
    snprintf(out, cap, "%s · %s", subj, tag);
}

static void snapshot_ui_locked(ui_snapshot_t *snap, int64_t now_epoch)
{
    memset(snap, 0, sizeof(*snap));
    if (!s_state || s_state->student_count <= 0) {
        return;
    }
    snap->valid = true;
    copy_str_safe(snap->name0, sizeof(snap->name0), s_state->students[0].name);
    if (s_state->student_count > 1) {
        copy_str_safe(snap->name1, sizeof(snap->name1), s_state->students[1].name);
    }
    snap->active_slot = s_state->active_slot;
    const local_student_t *stu = active_student_locked();
    if (!stu) {
        return;
    }

    char all_titles[YAMI_MAX_ASSIGNMENTS_PER_STUDENT + 1][40];
    char all_ids[YAMI_MAX_ASSIGNMENTS_PER_STUDENT + 1][65];
    int total = 0;

    if (strcmp(stu->dictation.status, "in_progress") == 0 && stu->dictation.word_count > 0) {
        snprintf(all_titles[total], sizeof(all_titles[0]), "%s · 语音听写",
                 safe_ui_subject(stu->dictation.subject, "语文"));
        all_ids[total][0] = '\0';
        total++;
    }
    for (int i = 0; i < stu->assignment_count && total < YAMI_MAX_ASSIGNMENTS_PER_STUDENT + 1; i++) {
        if (stu->assignments[i].completed) {
            continue;
        }
        format_task_label(&stu->assignments[i], all_titles[total], sizeof(all_titles[0]));
        copy_str_safe(all_ids[total], sizeof(all_ids[0]), stu->assignments[i].id);
        total++;
    }

    int pages = (total + YAMI_TASK_PAGE_SIZE - 1) / YAMI_TASK_PAGE_SIZE;
    if (pages < 1) pages = 1;
    if (s_task_page < 0) s_task_page = 0;
    if (s_task_page >= pages) s_task_page = pages - 1;

    snap->pending_count = total;
    snap->task_page = s_task_page;
    snap->task_pages = pages;
    int start = s_task_page * YAMI_TASK_PAGE_SIZE;
    for (int i = 0; i < YAMI_TASK_PAGE_SIZE; i++) {
        int idx = start + i;
        if (idx < total) {
            copy_str_safe(snap->titles[i], sizeof(snap->titles[0]), all_titles[idx]);
            copy_str_safe(snap->ids[i], sizeof(snap->ids[0]), all_ids[idx]);
        }
    }

    const local_pet_t *pet = &stu->pet;
    const breed_meta_t *meta = breed_meta_by_id(pet->breed_id);
    const char *skey = NULL, *spill = NULL;
    char pbuf[96];
    snap->breed_id = pet->breed_id;
    copy_str_safe(snap->pet_name, sizeof(snap->pet_name), pet->pet_name);
    snprintf(snap->coins_str, sizeof(snap->coins_str), "%d", pet->coins);
    snprintf(snap->hunger_str, sizeof(snap->hunger_str), "%d", pet->hunger);
    snprintf(snap->happy_str, sizeof(snap->happy_str), "%d", pet->happiness);
    snap->habitat_lv = pet->habitat_lv;
    copy_str_safe(snap->habitat_name, sizeof(snap->habitat_name), habitat_name_for(meta->species, pet->habitat_lv));
    snap->is_runaway = pet->is_runaway;
    snap->action_state = pet_compute_action_state(pet, now_epoch, &skey, &spill, pbuf, sizeof(pbuf), NULL);
}

static void push_ui_snapshot(app_hello_handle_t ctrl, const ui_snapshot_t *snap)
{
    if (!snap || !snap->valid) {
        return;
    }
    const char *titles[YAMI_TASK_PAGE_SIZE];
    const char *ids[YAMI_TASK_PAGE_SIZE];
    for (int i = 0; i < YAMI_TASK_PAGE_SIZE; i++) {
        titles[i] = snap->titles[i];
        ids[i] = snap->ids[i];
    }

#ifdef YAMI_HOST_TEST
    (void)ctrl;
    s_ui_spy.student_names_calls++;
    copy_str_safe(s_ui_spy.name0, sizeof(s_ui_spy.name0), snap->name0);
    copy_str_safe(s_ui_spy.name1, sizeof(s_ui_spy.name1), snap->name1);

    s_ui_spy.student_slot_calls++;
    s_ui_spy.active_slot = snap->active_slot;

    s_ui_spy.tasks_calls++;
    s_ui_spy.pending_count = snap->pending_count;
    s_ui_spy.task_page = snap->task_page;
    s_ui_spy.task_pages = snap->task_pages;
    for (int i = 0; i < YAMI_TASK_PAGE_SIZE; i++) {
        copy_str_safe(s_ui_spy.task_titles[i], sizeof(s_ui_spy.task_titles[0]), snap->titles[i]);
        copy_str_safe(s_ui_spy.task_ids[i], sizeof(s_ui_spy.task_ids[0]), snap->ids[i]);
    }

    s_ui_spy.pet_calls++;
    s_ui_spy.breed_id = snap->breed_id;
    copy_str_safe(s_ui_spy.pet_name, sizeof(s_ui_spy.pet_name), snap->pet_name);
    copy_str_safe(s_ui_spy.pet_coins, sizeof(s_ui_spy.pet_coins), snap->coins_str);
    copy_str_safe(s_ui_spy.pet_hunger, sizeof(s_ui_spy.pet_hunger), snap->hunger_str);
    copy_str_safe(s_ui_spy.pet_happiness, sizeof(s_ui_spy.pet_happiness), snap->happy_str);
    s_ui_spy.habitat_lv = snap->habitat_lv;
    copy_str_safe(s_ui_spy.habitat_name, sizeof(s_ui_spy.habitat_name), snap->habitat_name);
    s_ui_spy.is_runaway = snap->is_runaway;
    s_ui_spy.action_state = snap->action_state;
#else
    if (!ctrl) {
        return;
    }
    app_hello_set_student_names(ctrl, snap->name0, snap->name1);
    app_hello_set_student_slot(ctrl, snap->active_slot);
    app_hello_set_tasks(ctrl, snap->pending_count, snap->task_page, snap->task_pages, titles, ids);
    app_hello_set_pet(ctrl, snap->breed_id, snap->pet_name, snap->coins_str, snap->hunger_str,
                      snap->happy_str, snap->habitat_lv, snap->habitat_name,
                      snap->is_runaway, snap->action_state);
#endif
}

static void ui_trigger_pomodoro(app_hello_handle_t ctrl, const char *asg_id, const char *title, int minutes)
{
#ifdef YAMI_HOST_TEST
    (void)ctrl;
    s_ui_spy.pomodoro_calls++;
    copy_str_safe(s_ui_spy.pomo_asg_id, sizeof(s_ui_spy.pomo_asg_id), asg_id);
    copy_str_safe(s_ui_spy.pomo_title, sizeof(s_ui_spy.pomo_title), title);
    s_ui_spy.pomo_minutes = minutes;
#else
    if (ctrl) {
        app_hello_start_pomodoro(ctrl, asg_id, title, minutes);
    }
#endif
}

static void ui_report_completion(app_hello_handle_t ctrl, const char *asg_id, bool completed, int coins)
{
#ifdef YAMI_HOST_TEST
    (void)ctrl;
    s_ui_spy.report_completion_calls++;
    copy_str_safe(s_ui_spy.completed_asg_id, sizeof(s_ui_spy.completed_asg_id), asg_id);
    s_ui_spy.completed_ok = completed;
    s_ui_spy.completed_coins = coins;
#else
    if (ctrl) {
        app_hello_report_task_completion(ctrl, asg_id, completed, coins);
    }
#endif
}

#ifdef YAMI_HOST_TEST
const yami_local_ui_spy_t *yami_local_host_get_ui_spy(void)
{
    return &s_ui_spy;
}

void yami_local_host_reset_ui_spy(void)
{
    memset(&s_ui_spy, 0, sizeof(s_ui_spy));
}

void yami_local_host_set_time(int64_t now_epoch)
{
    s_host_time_override = now_epoch;
}
#endif

/* ==================== Homework Normalization & CRUD ==================== */

static size_t utf8_decode_cp(const unsigned char *p, uint32_t *out_cp)
{
    if (p[0] < 0x80) {
        *out_cp = p[0];
        return 1;
    }
    if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *out_cp = ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
        return 2;
    }
    if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *out_cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (uint32_t)(p[2] & 0x3F);
        return 3;
    }
    if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        *out_cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                  ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
        return 4;
    }
    *out_cp = p[0];
    return 1;
}

static bool is_ignorable_punct(uint32_t cp)
{
    switch (cp) {
    case ' ': case '\t': case '\r': case '\n':
    case ',': case '.': case '!': case '?': case ':': case ';':
    case '(': case ')': case '[': case ']': case '"': case '\'':
    case 0x00A0: case 0x00B7: case 0x3000:
    case 0x3001: case 0x3002: case 0x300A: case 0x300B:
    case 0x3010: case 0x3011: case 0x2018: case 0x2019:
    case 0x201C: case 0x201D: case 0xFF0C: case 0xFF0E:
    case 0xFF01: case 0xFF1F: case 0xFF1A: case 0xFF1B:
    case 0xFF08: case 0xFF09:
        return true;
    default:
        return false;
    }
}

static void normalize_assignment_text(const char *subject, const char *content, const char *page_ref,
                                      char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';

    /* Combine page_ref + content unless page_ref already appears inside content */
    char raw[320];
    if (page_ref && page_ref[0]) {
        if (!content || !str_contains_icase(content, page_ref)) {
            snprintf(raw, sizeof(raw), "%s %s", page_ref, content ? content : "");
        } else {
            snprintf(raw, sizeof(raw), "%s", content);
        }
    } else {
        snprintf(raw, sizeof(raw), "%s", content ? content : "");
    }

    /* Strip leading "<subject>:" / "<subject>：" if present */
    const char *src = raw;
    if (subject && subject[0]) {
        size_t sl = strlen(subject);
        if (strncmp(src, subject, sl) == 0) {
            const char *after = src + sl;
            while (*after == ' ' || *after == '\t') after++;
            if (*after == ':') {
                src = after + 1;
            } else if (strncmp(after, "：", 3) == 0) {
                src = after + 3;
            }
        }
    }

    char tmp[320];
    size_t ti = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p && ti + 5 < sizeof(tmp)) {
        uint32_t cp = 0;
        size_t adv = utf8_decode_cp(p, &cp);
        if (cp >= 0xFF01 && cp <= 0xFF5E) {
            cp -= 0xFEE0U;
        }
        if (cp == 0x2013 || cp == 0x2014 || cp == 0x2212) {
            cp = '-';
        }
        if (!is_ignorable_punct(cp)) {
            if (cp >= 'A' && cp <= 'Z') {
                cp += ('a' - 'A');
            }
            if (cp < 0x80) {
                tmp[ti++] = (char)cp;
            } else {
                for (size_t k = 0; k < adv && ti + 1 < sizeof(tmp); k++) {
                    tmp[ti++] = (char)p[k];
                }
            }
        }
        p += adv;
    }
    tmp[ti] = '\0';

    /* Strip "第" immediately before "<digits>-<digits>题" (matches task_ingestion.py) */
    size_t oi = 0;
    for (size_t i = 0; i < ti && oi + 1 < cap; ) {
        if (i + 3 < ti && memcmp(tmp + i, "第", 3) == 0 && isdigit((unsigned char)tmp[i + 3])) {
            size_t j = i + 3;
            while (j < ti && isdigit((unsigned char)tmp[j])) j++;
            if (j < ti && tmp[j] == '-') {
                j++;
                size_t dstart = j;
                while (j < ti && isdigit((unsigned char)tmp[j])) j++;
                if (j > dstart && j + 3 <= ti && memcmp(tmp + j, "题", 3) == 0) {
                    i += 3;
                    continue;
                }
            }
        }
        out[oi++] = tmp[i++];
    }
    out[oi] = '\0';
}

static bool assignment_is_duplicate(const local_student_t *stu, const char *subject,
                                    const char *content, const char *page_ref, const char *date_ymd)
{
    char norm_new[256];
    normalize_assignment_text(subject, content, page_ref, norm_new, sizeof(norm_new));
    if (norm_new[0] == '\0') {
        return true;
    }
    for (int i = 0; i < stu->assignment_count; i++) {
        const local_assignment_t *ex = &stu->assignments[i];
        if (strcmp(ex->subject, subject) != 0 || strcmp(ex->date_ymd, date_ymd) != 0) {
            continue;
        }
        char norm_ex[256];
        normalize_assignment_text(ex->subject, ex->content, ex->page_ref, norm_ex, sizeof(norm_ex));
        if (strcmp(norm_new, norm_ex) == 0) {
            return true;
        }
    }
    return false;
}

static void evict_assignment_at(local_student_t *stu, int idx)
{
    if (idx < 0 || idx >= stu->assignment_count) return;
    for (int i = idx; i + 1 < stu->assignment_count; i++) {
        stu->assignments[i] = stu->assignments[i + 1];
    }
    stu->assignment_count--;
}

static void ensure_assignment_capacity_locked(local_student_t *stu)
{
    while (stu->assignment_count >= YAMI_MAX_ASSIGNMENTS_PER_STUDENT) {
        int evict_idx = -1;
        int64_t oldest_ts = 0;
        for (int i = 0; i < stu->assignment_count; i++) {
            if (!stu->assignments[i].completed) continue;
            int64_t ts = stu->assignments[i].updated_at > 0 ? stu->assignments[i].updated_at : stu->assignments[i].published_at;
            if (evict_idx < 0 || ts < oldest_ts) {
                evict_idx = i;
                oldest_ts = ts;
            }
        }
        if (evict_idx < 0) {
            evict_idx = 0;
        }
        evict_assignment_at(stu, evict_idx);
    }
}

static local_assignment_t *find_assignment_for_complete(local_student_t *stu, const char *asg_id,
                                                        const char *subject, int index_1based)
{
    if (asg_id && asg_id[0]) {
        for (int i = 0; i < stu->assignment_count; i++) {
            if (strcmp(stu->assignments[i].id, asg_id) == 0) {
                return &stu->assignments[i];
            }
        }
        return NULL;
    }
    if (index_1based >= 1) {
        int seen = 0;
        for (int i = 0; i < stu->assignment_count; i++) {
            if (!stu->assignments[i].completed) {
                seen++;
                if (seen == index_1based) {
                    return &stu->assignments[i];
                }
            }
        }
        if (index_1based <= stu->assignment_count) {
            return &stu->assignments[index_1based - 1];
        }
        return NULL;
    }
    local_assignment_t *fallback = NULL;
    for (int i = 0; i < stu->assignment_count; i++) {
        local_assignment_t *a = &stu->assignments[i];
        if (!subject || !subject[0] || strcmp(a->subject, subject) == 0) {
            if (!a->completed) return a;
            if (!fallback) fallback = a;
        }
    }
    return fallback;
}

static int complete_assignment_locked(local_student_t *stu, local_assignment_t *a, int64_t now_epoch)
{
    a->completed = true;
    a->updated_at = now_epoch;
    if (a->completion_rewarded) {
        return 0;
    }
    a->completion_rewarded = true;
    int reward = (strcmp(a->submission_mode, "custom_task") == 0)
                     ? YAMI_REWARD_CUSTOM_TASK_COINS
                     : YAMI_REWARD_HOMEWORK_COINS;
    a->coins_awarded = reward;
    stu->pet.coins += reward;
    snprintf(stu->pet.last_event_text, sizeof(stu->pet.last_event_text),
             "完成%s作业，赚到 %d 枚宠粮币！", a->subject, reward);
    return reward;
}

/* ==================== Pet Economy Operations ==================== */

static void write_cjson_to_reply(cJSON *obj, char *out_reply, size_t reply_cap, const char *fallback)
{
    if (!obj) {
        if (out_reply && reply_cap > 0) {
            copy_str_safe(out_reply, reply_cap, fallback ? fallback : "");
        }
        return;
    }
    if (out_reply && reply_cap > 0) {
        if (!cJSON_PrintPreallocated(obj, out_reply, (int)reply_cap, false)) {
            char *tmp = print_cjson_psram_cap(obj, 4096);
            if (tmp) {
                copy_str_safe(out_reply, reply_cap, tmp);
                free(tmp);
            } else {
                copy_str_safe(out_reply, reply_cap, fallback ? fallback : "");
            }
        }
    }
    cJSON_Delete(obj);
}

static void set_reply_json(char *out_reply, size_t reply_cap, bool ok, const char *message,
                           const char *extra_key, int extra_val, const local_pet_t *pet)
{
    if (!out_reply || reply_cap == 0) return;
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", ok);
    cJSON_AddStringToObject(obj, "message", message ? message : "");
    if (extra_key && extra_key[0]) {
        cJSON_AddNumberToObject(obj, extra_key, extra_val);
    }
    if (pet) {
        cJSON_AddNumberToObject(obj, "coins", pet->coins);
        cJSON_AddNumberToObject(obj, "hunger", pet->hunger);
        cJSON_AddNumberToObject(obj, "happiness", pet->happiness);
        cJSON_AddNumberToObject(obj, "habitat_lv", pet->habitat_lv);
        cJSON_AddBoolToObject(obj, "is_runaway", pet->is_runaway);
    }
    write_cjson_to_reply(obj, out_reply, reply_cap, message);
}

static bool pet_adopt_locked(local_student_t *stu, const char *breed_raw, const char *nickname,
                             int64_t now_epoch, char *out_reply, size_t reply_cap)
{
    pet_apply_time_decay(&stu->pet, now_epoch);
    int bid = match_breed_id(breed_raw);
    if (bid < 0) {
        set_reply_json(out_reply, reply_cap, false,
                       "支持领养9只伙伴：星云小龙、棉花糖云、麻薯灵狐、泡芙水豚、宇航企鹅、呆萌恐龙、雷电机甲、极光星龙、樱花灵狐。",
                       NULL, 0, &stu->pet);
        return false;
    }
    const breed_meta_t *meta = breed_meta_by_id(bid);
    bool same = (stu->pet.breed_id == bid);
    stu->pet.breed_id = bid;
    copy_str_safe(stu->pet.species, sizeof(stu->pet.species), meta->species);
    copy_str_safe(stu->pet.breed, sizeof(stu->pet.breed), meta->key);
    if (nickname && nickname[0]) {
        utf8_truncate(stu->pet.pet_name, sizeof(stu->pet.pet_name), nickname, 24);
    } else {
        copy_str_safe(stu->pet.pet_name, sizeof(stu->pet.pet_name), meta->default_name);
    }
    if (!same && !stu->pet.is_runaway) {
        copy_str_safe(stu->pet.last_action_kind, sizeof(stu->pet.last_action_kind), "idle");
    }
    snprintf(stu->pet.last_event_text, sizeof(stu->pet.last_event_text),
             "伙伴档案已保存：%s「%s」", meta->breed_cn, stu->pet.pet_name);
    char msg[160];
    snprintf(msg, sizeof(msg), "太棒啦！你领养了一只可爱的%s，取名「%s」！", meta->breed_cn, stu->pet.pet_name);
    set_reply_json(out_reply, reply_cap, true, msg, "breed_id", bid, &stu->pet);
    return true;
}

static bool pet_feed_idx_locked(local_student_t *stu, int food_idx, int64_t now_epoch,
                                char *out_reply, size_t reply_cap)
{
    local_pet_t *pet = &stu->pet;
    pet_apply_time_decay(pet, now_epoch);
    if (pet->is_runaway) {
        char msg[180];
        snprintf(msg, sizeof(msg), "%s已经离家出走啦，请先攒够%d枚宠粮币召回它吧。",
                 pet->pet_name, YAMI_PET_RECALL_COST);
        set_reply_json(out_reply, reply_cap, false, msg, "recall_cost", YAMI_PET_RECALL_COST, pet);
        return false;
    }
    if (food_idx < 0 || food_idx >= 7) {
        food_idx = k_species_food_indices[species_idx_from_str(pet->species)][0];
    }
    const food_meta_t *f = &k_foods[food_idx];
    if (pet->coins < f->cost) {
        char msg[160];
        snprintf(msg, sizeof(msg), "%s需要%d枚宠粮币，现在有%d枚，完成作业就能赚到20币哦！",
                 f->name, f->cost, pet->coins);
        set_reply_json(out_reply, reply_cap, false, msg, "cost", f->cost, pet);
        return false;
    }
    pet->coins -= f->cost;
    int bonus = (strcmp(f->fav_species, pet->species) == 0) ? 8 : 0;
    pet->hunger += f->hunger;
    if (pet->hunger > 100) pet->hunger = 100;
    pet->happiness += f->happy + bonus;
    if (pet->happiness > 100) pet->happiness = 100;
    pet->exp += f->exp + bonus;
    copy_str_safe(pet->last_food, sizeof(pet->last_food), f->name);
    copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "feed");
    int64_t care_ts = (now_epoch >= YAMI_MIN_SYNCED_EPOCH) ? now_epoch : 0;
    pet->last_care_at = care_ts;
    pet->last_decay_at = care_ts;

    bool leveled_up = false;
    while (pet->exp >= pet->level * 50) {
        pet->exp -= pet->level * 50;
        pet->level++;
        leveled_up = true;
    }
    snprintf(pet->last_event_text, sizeof(pet->last_event_text),
             "给%s喂了%s%s%s", pet->pet_name, f->name,
             bonus > 0 ? "，这是它最爱吃的！" : "！",
             leveled_up ? " 还升级啦！" : "");
    set_reply_json(out_reply, reply_cap, true, pet->last_event_text, "cost", f->cost, pet);
    return true;
}

static bool pet_play_locked(local_student_t *stu, int64_t now_epoch, char *out_reply, size_t reply_cap)
{
    local_pet_t *pet = &stu->pet;
    pet_apply_time_decay(pet, now_epoch);
    if (pet->is_runaway) {
        char msg[160];
        snprintf(msg, sizeof(msg), "小窝空空如也，%s离家出走啦！快攒够%d币召回它吧。",
                 pet->pet_name, YAMI_PET_RECALL_COST);
        set_reply_json(out_reply, reply_cap, false, msg, "recall_cost", YAMI_PET_RECALL_COST, pet);
        return false;
    }
    pet->happiness += 12;
    if (pet->happiness > 100) pet->happiness = 100;
    pet->exp += 10;
    copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "play");
    int64_t care_ts = (now_epoch >= YAMI_MIN_SYNCED_EPOCH) ? now_epoch : 0;
    pet->last_care_at = care_ts;
    pet->last_decay_at = care_ts;
    snprintf(pet->last_event_text, sizeof(pet->last_event_text),
             "%s开心地蹭蹭你的手心，开心得直冒小爱心！", pet->pet_name);
    set_reply_json(out_reply, reply_cap, true, pet->last_event_text, NULL, 0, pet);
    return true;
}

static bool pet_upgrade_locked(local_student_t *stu, int64_t now_epoch, char *out_reply, size_t reply_cap)
{
    local_pet_t *pet = &stu->pet;
    pet_apply_time_decay(pet, now_epoch);
    if (pet->is_runaway) {
        char msg[160];
        snprintf(msg, sizeof(msg), "%s已经离家出走啦，请先花%d币召回它再升级小窝吧！",
                 pet->pet_name, YAMI_PET_RECALL_COST);
        set_reply_json(out_reply, reply_cap, false, msg, "recall_cost", YAMI_PET_RECALL_COST, pet);
        return false;
    }
    if (pet->habitat_lv >= 4) {
        char msg[160];
        snprintf(msg, sizeof(msg), "%s已经住进最高级的「%s」啦！",
                 pet->pet_name, habitat_name_for(pet->species, 4));
        set_reply_json(out_reply, reply_cap, false, msg, "habitat_lv", 4, pet);
        return false;
    }
    int cost = k_habitat_upgrade_costs[pet->habitat_lv - 1];
    if (pet->coins < cost) {
        char msg[160];
        snprintf(msg, sizeof(msg), "升级到「%s」需要%d枚宠粮币，目前有%d枚，完成作业就能攒够哦！",
                 habitat_name_for(pet->species, pet->habitat_lv + 1), cost, pet->coins);
        set_reply_json(out_reply, reply_cap, false, msg, "cost", cost, pet);
        return false;
    }
    pet->coins -= cost;
    pet->habitat_lv++;
    pet->happiness = 100;
    copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "upgrade");
    int64_t care_ts = (now_epoch >= YAMI_MIN_SYNCED_EPOCH) ? now_epoch : 0;
    pet->last_care_at = care_ts;
    pet->last_decay_at = care_ts;
    snprintf(pet->last_event_text, sizeof(pet->last_event_text),
             "把小窝升级成了「%s」，%s开心极了！",
             habitat_name_for(pet->species, pet->habitat_lv), pet->pet_name);
    set_reply_json(out_reply, reply_cap, true, pet->last_event_text, "cost", cost, pet);
    return true;
}

static bool pet_recall_locked(local_student_t *stu, int64_t now_epoch, char *out_reply, size_t reply_cap)
{
    local_pet_t *pet = &stu->pet;
    pet_apply_time_decay(pet, now_epoch);
    if (!pet->is_runaway) {
        char msg[128];
        snprintf(msg, sizeof(msg), "%s一直乖乖待在小窝里等你呢！", pet->pet_name);
        set_reply_json(out_reply, reply_cap, true, msg, "cost", 0, pet);
        return true;
    }
    if (pet->coins < YAMI_PET_RECALL_COST) {
        char msg[180];
        snprintf(msg, sizeof(msg), "召回%s需要%d枚宠粮币，目前有%d枚，还差%d枚。",
                 pet->pet_name, YAMI_PET_RECALL_COST, pet->coins, YAMI_PET_RECALL_COST - pet->coins);
        set_reply_json(out_reply, reply_cap, false, msg, "cost", YAMI_PET_RECALL_COST, pet);
        return false;
    }
    pet->coins -= YAMI_PET_RECALL_COST;
    pet->is_runaway = false;
    pet->hunger = 65;
    pet->happiness = 75;
    copy_str_safe(pet->last_action_kind, sizeof(pet->last_action_kind), "recall");
    int64_t care_ts = (now_epoch >= YAMI_MIN_SYNCED_EPOCH) ? now_epoch : 0;
    pet->last_care_at = care_ts;
    pet->last_decay_at = care_ts;
    snprintf(pet->last_event_text, sizeof(pet->last_event_text),
             "花费%d枚宠粮币把%s接回家啦！它扑进你怀里直摇尾巴！",
             YAMI_PET_RECALL_COST, pet->pet_name);
    set_reply_json(out_reply, reply_cap, true, pet->last_event_text, "cost", YAMI_PET_RECALL_COST, pet);
    return true;
}

/* ==================== Dictation State Machine ==================== */

static void format_dictation_prompt(const local_dictation_t *d, char *out, size_t cap)
{
    if (strcmp(d->status, "self_check") == 0) {
        snprintf(out, cap, "全部 %d 个词报完啦！请核对课本后确认完成。", d->word_count);
        return;
    }
    if (strcmp(d->status, "completed") == 0) {
        snprintf(out, cap, "本次%s听写已完成！", d->title);
        return;
    }
    if (d->current_index < 0 || d->current_index >= d->word_count) {
        snprintf(out, cap, "当前听写词表为空。");
        return;
    }
    const local_dict_word_t *w = &d->words[d->current_index];
    if (w->hint[0]) {
        snprintf(out, cap, "第 %d / %d 个词：%s（%s）。", d->current_index + 1, d->word_count, w->word, w->hint);
    } else {
        snprintf(out, cap, "第 %d / %d 个词：%s。", d->current_index + 1, d->word_count, w->word);
    }
}

static bool dictation_extract_words(const char *utterance, local_dictation_t *d)
{
    if (!utterance || !utterance[0]) return false;

    /* Curriculum pack fallback matching backend/learning/dictation.py */
    if (strstr(utterance, "3单元") || strstr(utterance, "三单元") || strstr(utterance, "第3课") || strstr(utterance, "第4课")) {
        if (strstr(utterance, "英语") || str_contains_icase(utterance, "unit")) {
            copy_str_safe(d->subject, sizeof(d->subject), "英语");
            copy_str_safe(d->title, sizeof(d->title), "四年级人教版 · 英语 Unit 3 单词");
            static const char *const en_w[4][2] = {
                {"library", "图书馆"}, {"playground", "操场"}, {"weather", "天气"}, {"breakfast", "早餐"}
            };
            for (int i = 0; i < 4; i++) {
                copy_str_safe(d->words[i].word, sizeof(d->words[0].word), en_w[i][0]);
                copy_str_safe(d->words[i].hint, sizeof(d->words[0].hint), en_w[i][1]);
                d->words[i].self_check_correct = true;
            }
            d->word_count = 4;
            return true;
        }
        if (strstr(utterance, "4课") || strstr(utterance, "四课")) {
            copy_str_safe(d->subject, sizeof(d->subject), "语文");
            copy_str_safe(d->title, sizeof(d->title), "四年级人教版 · 语文第3单元第4课组词");
            static const char *const zh_w[6][2] = {
                {"均匀", "铺得很均匀的均匀"}, {"重叠", "叶子重叠在一起的重叠"},
                {"空隙", "叶柄之间的空隙"}, {"牢固", "攀附得很牢固的牢固"},
                {"休想", "休想拉下它的休想"}, {"住宅", "蟋蟀的住宅"}
            };
            for (int i = 0; i < 6; i++) {
                copy_str_safe(d->words[i].word, sizeof(d->words[0].word), zh_w[i][0]);
                copy_str_safe(d->words[i].hint, sizeof(d->words[0].hint), zh_w[i][1]);
                d->words[i].self_check_correct = true;
            }
            d->word_count = 6;
            return true;
        }
    }
    if (strstr(utterance, "8课") || strstr(utterance, "八课")) {
        copy_str_safe(d->subject, sizeof(d->subject), "语文");
        copy_str_safe(d->title, sizeof(d->title), "四年级人教版 · 语文第8课生字词");
        static const char *const l8_w[4][2] = {
            {"观察", "观察植物的观察"}, {"均匀", "铺得很均匀的均匀"},
            {"重叠", "叶子重叠在一起的重叠"}, {"空隙", "叶柄之间的空隙"}
        };
        for (int i = 0; i < 4; i++) {
            copy_str_safe(d->words[i].word, sizeof(d->words[0].word), l8_w[i][0]);
            copy_str_safe(d->words[i].hint, sizeof(d->words[0].hint), l8_w[i][1]);
            d->words[i].self_check_correct = true;
        }
        d->word_count = 4;
        return true;
    }

    /* Inline token parser */
    const char *body = utterance;
    const char *colon = strstr(body, "：");
    if (!colon) colon = strchr(body, ':');
    if (colon) {
        body = colon + ((*colon == ':') ? 1 : 3);
    }

    char copy[512];
    copy_str_safe(copy, sizeof(copy), body);

    /* Replace Chinese delimiters '、' '，' '；' with ASCII ',' */
    char normalized[512];
    size_t ni = 0;
    for (size_t i = 0; copy[i] && ni + 2 < sizeof(normalized); ) {
        if ((unsigned char)copy[i] == 0xE3 && (unsigned char)copy[i + 1] == 0x80 && (unsigned char)copy[i + 2] == 0x81) {
            normalized[ni++] = ',';
            i += 3;
        } else if ((unsigned char)copy[i] == 0xEF && (unsigned char)copy[i + 1] == 0xBC &&
                   ((unsigned char)copy[i + 2] == 0x8C || (unsigned char)copy[i + 2] == 0x9B)) {
            normalized[ni++] = ',';
            i += 3;
        } else if (copy[i] == ' ' || copy[i] == '\t' || copy[i] == '\n' || copy[i] == '\r' || copy[i] == ';') {
            normalized[ni++] = ',';
            i++;
        } else {
            normalized[ni++] = copy[i++];
        }
    }
    normalized[ni] = '\0';

    int ascii_words = 0;
    char *saveptr = NULL;
    for (char *tok = strtok_r(normalized, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
        if (d->word_count >= YAMI_MAX_DICTATION_WORDS) break;
        if (!tok[0]) continue;
        if (strcmp(tok, "听写") == 0 || strcmp(tok, "语文") == 0 || strcmp(tok, "英语") == 0) continue;
        local_dict_word_t *dw = &d->words[d->word_count++];
        copy_str_safe(dw->word, sizeof(dw->word), tok);
        dw->self_check_correct = true;
        if (isalpha((unsigned char)tok[0])) ascii_words++;
    }
    if (d->word_count > 0 && ascii_words > d->word_count / 2) {
        copy_str_safe(d->subject, sizeof(d->subject), "英语");
    }
    return d->word_count > 0;
}

static bool dictation_start_locked(local_student_t *stu, const cJSON *args, const cJSON *root,
                                   int64_t now_epoch, char *out_reply, size_t reply_cap)
{
    local_dictation_t next;
    memset(&next, 0, sizeof(next));
    next_id_locked("dict", now_epoch, next.id, sizeof(next.id));
    copy_str_safe(next.status, sizeof(next.status), "in_progress");
    next.created_at = now_epoch;
    format_ymd(now_epoch, s_state->tz_offset_min, next.created_ymd, sizeof(next.created_ymd));

    const char *subj = json_str_alt(args, root, "subject");
    copy_str_safe(next.subject, sizeof(next.subject), (subj && subj[0]) ? subj : "语文");
    const char *title = json_str_alt(args, root, "title");
    copy_str_safe(next.title, sizeof(next.title), (title && title[0]) ? title : "语音听写");

    const cJSON *warr = args ? cJSON_GetObjectItemCaseSensitive(args, "words") : NULL;
    if (!cJSON_IsArray(warr)) warr = root ? cJSON_GetObjectItemCaseSensitive(root, "words") : NULL;

    if (cJSON_IsArray(warr) && cJSON_GetArraySize(warr) > 0) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, warr) {
            if (next.word_count >= YAMI_MAX_DICTATION_WORDS) break;
            if (cJSON_IsString(item) && item->valuestring && item->valuestring[0]) {
                copy_str_safe(next.words[next.word_count].word, sizeof(next.words[0].word), item->valuestring);
                next.words[next.word_count].self_check_correct = true;
                next.word_count++;
            } else if (cJSON_IsObject(item)) {
                const char *w = json_str(item, "word");
                if (!w || !w[0]) continue;
                copy_str_safe(next.words[next.word_count].word, sizeof(next.words[0].word), w);
                const char *h = json_str(item, "hint");
                if (!h) h = json_str(item, "hint_or_meaning");
                copy_str_safe(next.words[next.word_count].hint, sizeof(next.words[0].hint), h);
                next.words[next.word_count].self_check_correct = true;
                next.word_count++;
            }
        }
    } else {
        const char *utt = json_str_alt(args, root, "utterance");
        if (!utt) utt = json_str_alt(args, root, "text");
        dictation_extract_words(utt, &next);
    }

    if (next.word_count <= 0) {
        set_reply_json(out_reply, reply_cap, false,
                       "还没找到听写词表，请提供具体词语列表。", "word_count", 0, &stu->pet);
        return false;
    }

    stu->dictation = next;
    char prompt[256];
    format_dictation_prompt(&stu->dictation, prompt, sizeof(prompt));
    char msg[512];
    snprintf(msg, sizeof(msg), "好，开始%s，共 %d 个词。%s", stu->dictation.title, stu->dictation.word_count, prompt);
    set_reply_json(out_reply, reply_cap, true, msg, "word_count", stu->dictation.word_count, &stu->pet);
    return true;
}

static bool dictation_complete_locked(local_student_t *stu, const cJSON *args, const cJSON *root,
                                      char *out_reply, size_t reply_cap)
{
    local_dictation_t *d = &stu->dictation;
    if (d->word_count <= 0 || strcmp(d->status, "idle") == 0) {
        set_reply_json(out_reply, reply_cap, false, "当前没有进行中的听写。", NULL, 0, &stu->pet);
        return false;
    }
    const cJSON *missed = args ? cJSON_GetObjectItemCaseSensitive(args, "missed_words") : NULL;
    if (!cJSON_IsArray(missed)) missed = root ? cJSON_GetObjectItemCaseSensitive(root, "missed_words") : NULL;

    for (int i = 0; i < d->word_count; i++) {
        d->words[i].self_check_correct = !d->words[i].skipped;
        if (cJSON_IsArray(missed)) {
            const cJSON *mw = NULL;
            cJSON_ArrayForEach(mw, missed) {
                if (cJSON_IsString(mw) && mw->valuestring &&
                    strcmp(mw->valuestring, d->words[i].word) == 0) {
                    d->words[i].self_check_correct = false;
                }
            }
        }
    }

    copy_str_safe(d->status, sizeof(d->status), "completed");
    int reward = 0;
    if (!d->rewarded) {
        d->rewarded = true;
        reward = YAMI_REWARD_DICTATION_COINS;
        stu->pet.coins += reward;
        snprintf(stu->pet.last_event_text, sizeof(stu->pet.last_event_text),
                 "完成%s，赚到 %d 枚宠粮币！", d->title, reward);
    }
    char msg[160];
    snprintf(msg, sizeof(msg), "听写完成！宠粮币+%d，当前共有 %d 枚。", reward, stu->pet.coins);
    set_reply_json(out_reply, reply_cap, true, msg, "coins_gained", reward, &stu->pet);
    return true;
}

static bool dictation_control_locked(local_student_t *stu, const cJSON *args, const cJSON *root,
                                     char *out_reply, size_t reply_cap)
{
    local_dictation_t *d = &stu->dictation;
    if (d->word_count <= 0 || strcmp(d->status, "idle") == 0) {
        set_reply_json(out_reply, reply_cap, false, "当前没有进行中的听写任务。", NULL, 0, &stu->pet);
        return false;
    }
    const char *cmd = json_str_alt(args, root, "command");
    if (!cmd) cmd = json_str_alt(args, root, "action");
    if (!cmd) cmd = "current";

    if (strcasecmp(cmd, "complete") == 0 || strcasecmp(cmd, "finish") == 0 ||
        strcasecmp(cmd, "self_check") == 0 || strstr(cmd, "完成") ||
        strstr(cmd, "全部正确") || strstr(cmd, "全对") || strstr(cmd, "核对")) {
        return dictation_complete_locked(stu, args, root, out_reply, reply_cap);
    }

    if (strcmp(d->status, "completed") == 0) {
        set_reply_json(out_reply, reply_cap, false, "本次听写已结束。", NULL, 0, &stu->pet);
        return false;
    }

    if (strcasecmp(cmd, "repeat") == 0 || strstr(cmd, "再读") || strstr(cmd, "重读") ||
        strstr(cmd, "再说") || strstr(cmd, "没听清")) {
        d->words[d->current_index].repeat_count++;
    } else if (strcasecmp(cmd, "prev") == 0 || strstr(cmd, "上一个") || strstr(cmd, "前一个")) {
        if (d->current_index > 0) d->current_index--;
        copy_str_safe(d->status, sizeof(d->status), "in_progress");
    } else if (strcasecmp(cmd, "skip") == 0 || strstr(cmd, "跳过") || strstr(cmd, "不会写")) {
        d->words[d->current_index].skipped = true;
        d->words[d->current_index].self_check_correct = false;
        if (d->current_index + 1 >= d->word_count) {
            copy_str_safe(d->status, sizeof(d->status), "self_check");
        } else {
            d->current_index++;
        }
    } else if (strcasecmp(cmd, "next") == 0 || strstr(cmd, "下一个") || strstr(cmd, "下一词") ||
               strstr(cmd, "写好了") || strstr(cmd, "好了") || strstr(cmd, "继续")) {
        if (d->current_index + 1 >= d->word_count) {
            copy_str_safe(d->status, sizeof(d->status), "self_check");
        } else {
            d->current_index++;
        }
    }

    char prompt[256];
    format_dictation_prompt(d, prompt, sizeof(prompt));
    set_reply_json(out_reply, reply_cap, true, prompt, "current_index", d->current_index, &stu->pet);
    return true;
}

/* ==================== Routine & Memory Helpers ==================== */

static bool parse_hhmm_valid(const char *raw, char *out_hhmm, size_t cap)
{
    if (!raw) return false;
    int hh = -1, mm = -1;
    if (sscanf(raw, "%d:%d", &hh, &mm) != 2) {
        const char *cn_colon = strstr(raw, "：");
        if (!cn_colon || sscanf(raw, "%d", &hh) != 1 || sscanf(cn_colon + 3, "%d", &mm) != 1) {
            return false;
        }
    }
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
    snprintf(out_hhmm, cap, "%02d:%02d", hh, mm);
    return true;
}

static bool routine_create_locked(const cJSON *args, const cJSON *root, int64_t now_epoch,
                                  char *out_reply, size_t reply_cap)
{
    if (s_state->routine_count >= YAMI_MAX_ROUTINES) {
        set_reply_json(out_reply, reply_cap, false, "提醒条数已达上限（20条），请先删除旧提醒。", NULL, 0, NULL);
        return false;
    }
    const char *title = json_str_alt(args, root, "title");
    const char *hhmm_raw = json_str_alt(args, root, "time_hhmm");
    if (!hhmm_raw) hhmm_raw = json_str_alt(args, root, "hhmm");
    char hhmm[8];
    if (!title || !title[0] || !parse_hhmm_valid(hhmm_raw, hhmm, sizeof(hhmm))) {
        set_reply_json(out_reply, reply_cap, false, "请提供有效的提醒标题和 HH:MM 时间。", NULL, 0, NULL);
        return false;
    }

    local_routine_t *r = &s_state->routines[s_state->routine_count++];
    memset(r, 0, sizeof(*r));
    next_id_locked("rtn", now_epoch, r->id, sizeof(r->id));
    r->student_slot = s_state->active_slot;
    int explicit_slot = -1;
    if (json_has_int_alt(args, root, "student_slot", &explicit_slot)) {
        r->student_slot = explicit_slot;
    }
    char safe_title[sizeof(r->title)];
    copy_str_safe(safe_title, sizeof(safe_title), title);
    copy_str_safe(r->title, sizeof(r->title), safe_title);
    const char *spoken = json_str_alt(args, root, "spoken_text");
    if (spoken && spoken[0]) {
        copy_str_safe(r->spoken_text, sizeof(r->spoken_text), spoken);
    } else {
        snprintf(r->spoken_text, sizeof(r->spoken_text), "提醒一下：%s", safe_title);
    }
    copy_str_safe(r->hhmm, sizeof(r->hhmm), hhmm);

    const char *once = json_str_alt(args, root, "once_date");
    if (once && once[0]) {
        copy_str_safe(r->once_date, sizeof(r->once_date), once);
        r->days_mask = 0;
    } else {
        const cJSON *darr = args ? cJSON_GetObjectItemCaseSensitive(args, "days_of_week") : NULL;
        if (!cJSON_IsArray(darr)) darr = root ? cJSON_GetObjectItemCaseSensitive(root, "days_of_week") : NULL;
        int dmask = 0;
        if (cJSON_IsArray(darr) && cJSON_GetArraySize(darr) > 0) {
            uint8_t m = 0;
            const cJSON *d = NULL;
            cJSON_ArrayForEach(d, darr) {
                if (cJSON_IsNumber(d) && d->valueint >= 1 && d->valueint <= 7) {
                    m |= (uint8_t)(1U << (d->valueint - 1));
                }
            }
            r->days_mask = m;
        } else if (json_has_int_alt(args, root, "days_mask", &dmask)) {
            r->days_mask = (uint8_t)(dmask & 0x7F);
        } else {
            r->days_mask = 0x1F; /* Mon-Fri default */
        }
    }

    r->notify_dingtalk = json_bool_alt(args, root, "notify_dingtalk", true);
    r->notify_mosaico = json_bool_alt(args, root, "notify_mosaico", true);
    r->enabled = true;

    char msg[160];
    snprintf(msg, sizeof(msg), "已创建定时提醒：%s · %s", r->hhmm, r->title);
    set_reply_json(out_reply, reply_cap, true, msg, "routine_count", s_state->routine_count, NULL);
    return true;
}

static bool routine_schedule_reminder_locked(const cJSON *args, const cJSON *root, int64_t now_epoch,
                                             char *out_reply, size_t reply_cap)
{
    if (s_state->routine_count >= YAMI_MAX_ROUTINES) {
        set_reply_json(out_reply, reply_cap, false, "提醒条数已达上限（20条）。", NULL, 0, NULL);
        return false;
    }
    int mins = 15;
    (void)json_has_int_alt(args, root, "minutes_from_now", &mins);
    if (mins < 1) mins = 1;
    if (mins > 720) mins = 720;

    const char *label = json_str_alt(args, root, "label");
    if (!label || !label[0]) label = json_str_alt(args, root, "title");
    if (!label || !label[0]) label = "学习提醒";

    int64_t target_epoch = now_epoch + (int64_t)mins * 60LL;
    local_routine_t *r = &s_state->routines[s_state->routine_count++];
    memset(r, 0, sizeof(*r));
    next_id_locked("rem", now_epoch, r->id, sizeof(r->id));
    r->student_slot = s_state->active_slot;
    char safe_label[sizeof(r->title)];
    copy_str_safe(safe_label, sizeof(safe_label), label);
    copy_str_safe(r->title, sizeof(r->title), safe_label);
    snprintf(r->spoken_text, sizeof(r->spoken_text), "提醒一下：%s", safe_label);
    format_hhmm(target_epoch, s_state->tz_offset_min, r->hhmm, sizeof(r->hhmm));
    format_ymd(target_epoch, s_state->tz_offset_min, r->once_date, sizeof(r->once_date));
    r->days_mask = 0;
    r->notify_dingtalk = true;
    r->notify_mosaico = true;
    r->enabled = true;

    char msg[160];
    snprintf(msg, sizeof(msg), "已预约 %d 分钟后（%s）提醒：%s", mins, r->hhmm, r->title);
    set_reply_json(out_reply, reply_cap, true, msg, "minutes", mins, NULL);
    return true;
}

static bool routine_delete_locked(const cJSON *args, const cJSON *root, char *out_reply, size_t reply_cap)
{
    const char *rid = json_str_alt(args, root, "id");
    if (!rid) rid = json_str_alt(args, root, "routine_id");
    if (!rid || !rid[0]) {
        set_reply_json(out_reply, reply_cap, false, "缺少提醒 id。", NULL, 0, NULL);
        return false;
    }
    for (int i = 0; i < s_state->routine_count; i++) {
        if (strcmp(s_state->routines[i].id, rid) == 0) {
            for (int j = i; j + 1 < s_state->routine_count; j++) {
                s_state->routines[j] = s_state->routines[j + 1];
            }
            s_state->routine_count--;
            set_reply_json(out_reply, reply_cap, true, "已删除提醒。", "routine_count", s_state->routine_count, NULL);
            return true;
        }
    }
    set_reply_json(out_reply, reply_cap, false, "未找到该提醒。", NULL, 0, NULL);
    return false;
}

static bool memory_add_locked(local_student_t *stu, const char *kind, const char *summary,
                              int64_t now_epoch, char *out_reply, size_t reply_cap)
{
    if (!summary || !summary[0]) {
        set_reply_json(out_reply, reply_cap, false, "记忆内容不能为空。", NULL, 0, NULL);
        return false;
    }
    char clipped[YAMI_MEMORY_MAX_BYTES + 4];
    utf8_truncate(clipped, sizeof(clipped), summary, YAMI_MEMORY_MAX_BYTES);
    if (clipped[0] == '\0') {
        set_reply_json(out_reply, reply_cap, false, "记忆内容不能为空。", NULL, 0, NULL);
        return false;
    }
    for (int i = 0; i < stu->memory_count; i++) {
        if (strcmp(stu->memories[i].summary, clipped) == 0) {
            set_reply_json(out_reply, reply_cap, true, "已记住这条学习习惯。", "memory_count", stu->memory_count, NULL);
            return true;
        }
    }
    if (stu->memory_count >= YAMI_MAX_MEMORIES_PER_STUDENT) {
        for (int i = 0; i + 1 < stu->memory_count; i++) {
            stu->memories[i] = stu->memories[i + 1];
        }
        stu->memory_count--;
    }
    local_memory_t *m = &stu->memories[stu->memory_count++];
    memset(m, 0, sizeof(*m));
    next_id_locked("mem", now_epoch, m->id, sizeof(m->id));
    copy_str_safe(m->kind, sizeof(m->kind), (kind && kind[0]) ? kind : "preference");
    copy_str_safe(m->summary, sizeof(m->summary), clipped);
    set_reply_json(out_reply, reply_cap, true, "已记入学习记忆。", "memory_count", stu->memory_count, NULL);
    return true;
}

/* ==================== Public API Implementation ==================== */

esp_err_t yami_local_init(const char *state_path)
{
    ensure_engine_mutex();
    engine_lock();
    if (!s_state) {
        s_state = (yami_local_state_t *)engine_alloc(sizeof(yami_local_state_t));
        if (!s_state) {
            engine_unlock();
            return ESP_ERR_NO_MEM;
        }
    }

    if (state_path && state_path[0]) {
        copy_str_safe(s_state_path, sizeof(s_state_path), state_path);
    } else {
        copy_str_safe(s_state_path, sizeof(s_state_path), YAMI_DEFAULT_STATE_PATH);
    }

    int64_t raw_now = get_now_epoch();
    int64_t care_epoch = (raw_now >= YAMI_MIN_SYNCED_EPOCH) ? raw_now : 0;

    char *raw = NULL;
    size_t len = 0;
    esp_err_t rerr = yami_storage_read_text(s_state_path, &raw, &len);
    bool loaded = false;
    if (rerr == ESP_OK && raw != NULL) {
        cJSON *root = cJSON_Parse(raw);
        if (root) {
            loaded = state_from_cjson(root, s_state, care_epoch);
            cJSON_Delete(root);
        }
        free(raw);
    }

    if (!loaded) {
#ifndef YAMI_HOST_TEST
        ESP_LOGW(TAG, "Initializing clean default state at %s (rerr=0x%x)", s_state_path, rerr);
#endif
        init_default_state_locked(s_state, care_epoch);
        (void)save_state_locked();
    }

    s_task_page = 0;
    engine_unlock();
    return ESP_OK;
}

void yami_local_bind_ui(app_hello_handle_t ctrl)
{
    engine_lock();
    s_ctrl = ctrl;
    engine_unlock();
}

void yami_local_set_task_page(int page)
{
    engine_lock();
    s_task_page = page < 0 ? 0 : page;
    ui_snapshot_t snap;
    snapshot_ui_locked(&snap, get_now_epoch());
    app_hello_handle_t ctrl = s_ctrl;
    engine_unlock();
    push_ui_snapshot(ctrl, &snap);
}

void yami_local_sync_to_ui(app_hello_handle_t ctrl)
{
    engine_lock();
    if (ctrl) {
        s_ctrl = ctrl;
    }
    app_hello_handle_t eff_ctrl = ctrl ? ctrl : s_ctrl;
    ui_snapshot_t snap;
    snapshot_ui_locked(&snap, get_now_epoch());
    engine_unlock();
    push_ui_snapshot(eff_ctrl, &snap);
}

bool yami_local_execute_action(const char *action_json, const char *source, bool allow_writes,
                               char *out_reply, size_t reply_cap)
{
    (void)source;
    if (!action_json || !action_json[0]) {
        set_reply_json(out_reply, reply_cap, false, "无效的空指令。", NULL, 0, NULL);
        return false;
    }

    cJSON *root = cJSON_Parse(action_json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        set_reply_json(out_reply, reply_cap, false, "指令 JSON 格式无效。", NULL, 0, NULL);
        return false;
    }

    const char *atype = json_str(root, "type");
    if (!atype) atype = json_str(root, "action");
    if (!atype) atype = json_str(root, "name");
    if (!atype || !atype[0]) {
        cJSON_Delete(root);
        set_reply_json(out_reply, reply_cap, false, "缺少 action type。", NULL, 0, NULL);
        return false;
    }

    cJSON *parsed_args = NULL;
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(root, "arguments");
    if (cJSON_IsString(args) && args->valuestring && args->valuestring[0]) {
        parsed_args = cJSON_Parse(args->valuestring);
        args = parsed_args;
    } else if (!cJSON_IsObject(args)) {
        args = NULL;
    }

    bool is_read_only = (
        strcmp(atype, "get_today_assignments") == 0 ||
        strcmp(atype, "get_pet_status") == 0 ||
        strcmp(atype, "list_family_students") == 0 ||
        strcmp(atype, "get_review_queue") == 0 ||
        strcmp(atype, "start_assignment_pomodoro") == 0
    );

    if (!allow_writes && !is_read_only) {
        cJSON_Delete(parsed_args);
        cJSON_Delete(root);
        set_reply_json(out_reply, reply_cap, false,
                       "当前处于只读模式，暂不修改作业或宠物进度。", NULL, 0, NULL);
        return false;
    }

    engine_lock();
    if (!s_state) {
        engine_unlock();
        cJSON_Delete(parsed_args);
        cJSON_Delete(root);
        set_reply_json(out_reply, reply_cap, false, "本地引擎未初始化。", NULL, 0, NULL);
        return false;
    }

    local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        cJSON_Delete(parsed_args);
        cJSON_Delete(root);
        set_reply_json(out_reply, reply_cap, false, "未找到学生档案。", NULL, 0, NULL);
        return false;
    }

    bool time_synced = false;
    int64_t care_epoch = 0;
    int64_t now_epoch = get_effective_now_epoch(&time_synced, &care_epoch);
    int64_t pet_now = time_synced ? now_epoch : 0;
    char today_ymd[16];
    format_ymd(now_epoch, s_state->tz_offset_min, today_ymd, sizeof(today_ymd));

    bool ok = false;
    bool mutated = false;
    bool need_pomo = false;
    char pomo_id[65] = {0};
    char pomo_title[48] = {0};
    int pomo_minutes = 25;

    if (strcmp(atype, "get_today_assignments") == 0) {
        const char *subj = json_str_alt(args, root, "subject");
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "student_name", stu->name);
        cJSON *arr = cJSON_AddArrayToObject(res, "assignments");
        for (int i = 0; i < stu->assignment_count; i++) {
            const local_assignment_t *a = &stu->assignments[i];
            if (subj && subj[0] && strcmp(a->subject, subj) != 0) continue;
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "id", a->id);
            cJSON_AddStringToObject(item, "subject", a->subject);
            cJSON_AddStringToObject(item, "content", a->content);
            cJSON_AddStringToObject(item, "page_ref", a->page_ref);
            cJSON_AddBoolToObject(item, "completed", a->completed);
            cJSON_AddItemToArray(arr, item);
        }
        write_cjson_to_reply(res, out_reply, reply_cap, "");
        ok = true;
    } else if (strcmp(atype, "get_pet_status") == 0) {
        if (pet_apply_time_decay(&stu->pet, pet_now)) {
            mutated = true;
        }
        cJSON *pobj = pet_to_cjson(stu, pet_now);
        cJSON_AddBoolToObject(pobj, "ok", true);
        write_cjson_to_reply(pobj, out_reply, reply_cap, "");
        ok = true;
    } else if (strcmp(atype, "list_family_students") == 0) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON *arr = cJSON_AddArrayToObject(res, "students");
        for (int i = 0; i < s_state->student_count; i++) {
            cJSON *sobj = cJSON_CreateObject();
            cJSON_AddNumberToObject(sobj, "slot", i);
            cJSON_AddStringToObject(sobj, "id", s_state->students[i].id);
            cJSON_AddStringToObject(sobj, "name", s_state->students[i].name);
            cJSON_AddNumberToObject(sobj, "grade", s_state->students[i].grade);
            cJSON_AddBoolToObject(sobj, "is_current", i == s_state->active_slot);
            cJSON_AddItemToArray(arr, sobj);
        }
        write_cjson_to_reply(res, out_reply, reply_cap, "");
        ok = true;
    } else if (strcmp(atype, "get_review_queue") == 0) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON *arr = cJSON_AddArrayToObject(res, "items");
        for (int i = 0; i < stu->dictation.word_count; i++) {
            if (stu->dictation.words[i].skipped || !stu->dictation.words[i].self_check_correct) {
                cJSON *it = cJSON_CreateObject();
                cJSON_AddStringToObject(it, "topic_id", stu->dictation.subject);
                cJSON_AddStringToObject(it, "word", stu->dictation.words[i].word);
                cJSON_AddItemToArray(arr, it);
            }
        }
        cJSON_AddNumberToObject(res, "count", cJSON_GetArraySize(arr));
        write_cjson_to_reply(res, out_reply, reply_cap, "");
        ok = true;
    } else if (strcmp(atype, "start_assignment_pomodoro") == 0) {
        const char *subj = json_str_alt(args, root, "subject");
        const char *aid = json_str_alt(args, root, "assignment_id");
        int idx_1b = -1;
        (void)json_has_int_alt(args, root, "index", &idx_1b);
        (void)json_has_int_alt(args, root, "minutes", &pomo_minutes);
        if (pomo_minutes < 1) pomo_minutes = 1;
        if (pomo_minutes > 60) pomo_minutes = 60;
        local_assignment_t *target = find_assignment_for_complete(stu, aid, subj, idx_1b);
        if (target) {
            copy_str_safe(pomo_id, sizeof(pomo_id), target->id);
            char subj_clip[17], cont_clip[25];
            utf8_truncate(subj_clip, sizeof(subj_clip), target->subject, 16);
            utf8_truncate(cont_clip, sizeof(cont_clip), target->content, 24);
            snprintf(pomo_title, sizeof(pomo_title), "%s · %s", subj_clip, cont_clip);
        } else {
            pomo_id[0] = '\0';
            char subj_clip[17];
            utf8_truncate(subj_clip, sizeof(subj_clip), (subj && subj[0]) ? subj : "", 16);
            snprintf(pomo_title, sizeof(pomo_title), "%s专注番茄钟", subj_clip);
        }
        need_pomo = true;
        char msg[128];
        snprintf(msg, sizeof(msg), "已启动 %d 分钟番茄钟：%s", pomo_minutes, pomo_title);
        set_reply_json(out_reply, reply_cap, true, msg, "minutes", pomo_minutes, NULL);
        ok = true;
    } else if (strcmp(atype, "revise_assignment") == 0) {
        const char *content = json_str_alt(args, root, "content");
        const char *subj = json_str_alt(args, root, "subject");
        const char *pref = json_str_alt(args, root, "page_ref");
        if (!subj || !subj[0]) subj = "数学";
        if (!content || !content[0]) {
            set_reply_json(out_reply, reply_cap, false, "更正作业内容不能为空。", NULL, 0, NULL);
        } else {
            local_assignment_t *found = NULL;
            for (int i = stu->assignment_count - 1; i >= 0; i--) {
                if (strcmp(stu->assignments[i].subject, subj) == 0 &&
                    strcmp(stu->assignments[i].date_ymd, today_ymd) == 0) {
                    found = &stu->assignments[i];
                    break;
                }
            }
            if (found) {
                copy_str_safe(found->content, sizeof(found->content), content);
                if (pref) copy_str_safe(found->page_ref, sizeof(found->page_ref), pref);
                found->version++;
                found->updated_at = now_epoch;
                mutated = true;
                ok = true;
                char msg[384];
                snprintf(msg, sizeof(msg), "已更正作业（v%d）：%s · %s", found->version, found->subject, found->content);
                set_reply_json(out_reply, reply_cap, true, msg, "version", found->version, NULL);
            } else {
                ensure_assignment_capacity_locked(stu);
                local_assignment_t *a = &stu->assignments[stu->assignment_count++];
                memset(a, 0, sizeof(*a));
                next_id_locked("asg", now_epoch, a->id, sizeof(a->id));
                copy_str_safe(a->subject, sizeof(a->subject), subj);
                copy_str_safe(a->content, sizeof(a->content), content);
                copy_str_safe(a->page_ref, sizeof(a->page_ref), pref);
                copy_str_safe(a->submission_mode, sizeof(a->submission_mode), "paper_next_day");
                copy_str_safe(a->date_ymd, sizeof(a->date_ymd), today_ymd);
                a->version = 1;
                a->published_at = now_epoch;
                a->updated_at = now_epoch;
                mutated = true;
                ok = true;
                char msg[384];
                snprintf(msg, sizeof(msg), "录入作业：%s · %s", a->subject, a->content);
                set_reply_json(out_reply, reply_cap, true, msg, "count", stu->assignment_count, NULL);
            }
        }
    } else if (strcmp(atype, "add_assignment") == 0 || strcmp(atype, "add_todo") == 0) {
        const char *content = json_str_alt(args, root, "content");
        const char *subj = json_str_alt(args, root, "subject");
        const char *pref = json_str_alt(args, root, "page_ref");
        const char *irange = json_str_alt(args, root, "item_range");
        const char *smode = json_str_alt(args, root, "submission_mode");
        const char *dymd = json_str_alt(args, root, "date_ymd");
        bool is_todo = (strcmp(atype, "add_todo") == 0);
        if (!subj || !subj[0]) subj = is_todo ? "家校通知" : "数学";
        if (!dymd || !dymd[0]) dymd = today_ymd;
        if (!content || !content[0]) {
            set_reply_json(out_reply, reply_cap, false, "作业内容不能为空。", NULL, 0, NULL);
        } else if (assignment_is_duplicate(stu, subj, content, pref, dymd)) {
            ok = true;
            set_reply_json(out_reply, reply_cap, true, "已存在相似作业，自动去重跳过。", "count", stu->assignment_count, NULL);
        } else {
            ensure_assignment_capacity_locked(stu);
            local_assignment_t *a = &stu->assignments[stu->assignment_count++];
            memset(a, 0, sizeof(*a));
            next_id_locked(is_todo ? "todo" : "asg", now_epoch, a->id, sizeof(a->id));
            copy_str_safe(a->subject, sizeof(a->subject), subj);
            copy_str_safe(a->content, sizeof(a->content), content);
            copy_str_safe(a->page_ref, sizeof(a->page_ref), pref);
            copy_str_safe(a->item_range, sizeof(a->item_range), irange);
            copy_str_safe(a->submission_mode, sizeof(a->submission_mode),
                          (smode && smode[0]) ? smode : (is_todo ? "unknown" : "paper_next_day"));
            copy_str_safe(a->date_ymd, sizeof(a->date_ymd), dymd);
            a->needs_parent_confirm = json_bool_alt(args, root, "needs_parent_confirm", is_todo);
            a->version = 1;
            a->published_at = now_epoch;
            a->updated_at = now_epoch;
            mutated = true;
            ok = true;
            char msg[384];
            snprintf(msg, sizeof(msg), "%s：%s · %s", is_todo ? "加入待办" : "录入作业", a->subject, a->content);
            set_reply_json(out_reply, reply_cap, true, msg, "count", stu->assignment_count, NULL);
        }
    } else if (strcmp(atype, "mark_assignment_completed") == 0 || strcmp(atype, "complete_assignment") == 0) {
        const char *aid = json_str_alt(args, root, "assignment_id");
        if (!aid) aid = json_str_alt(args, root, "id");
        const char *subj = json_str_alt(args, root, "subject");
        int idx_1b = -1;
        (void)json_has_int_alt(args, root, "index", &idx_1b);
        local_assignment_t *target = find_assignment_for_complete(stu, aid, subj, idx_1b);
        if (!target) {
            set_reply_json(out_reply, reply_cap, false, "未找到对应的作业。", NULL, 0, &stu->pet);
        } else {
            int gained = complete_assignment_locked(stu, target, now_epoch);
            mutated = true;
            ok = true;
            char msg[160];
            snprintf(msg, sizeof(msg), "已完成%s作业，宠粮币+%d！", target->subject, gained);
            set_reply_json(out_reply, reply_cap, true, msg, "coins_gained", gained, &stu->pet);
        }
    } else if (strcmp(atype, "clear_assignments") == 0) {
        int cleared = stu->assignment_count;
        stu->assignment_count = 0;
        mutated = true;
        ok = true;
        char msg[128];
        snprintf(msg, sizeof(msg), "已清空 %s 的 %d 条作业。", stu->name, cleared);
        set_reply_json(out_reply, reply_cap, true, msg, "cleared", cleared, NULL);
    } else if (strcmp(atype, "switch_student") == 0) {
        int target_slot = -1;
        if (!json_has_int_alt(args, root, "slot", &target_slot)) {
            const char *sname = json_str_alt(args, root, "student_name");
            if (!sname) sname = json_str_alt(args, root, "name");
            if (!sname || !sname[0] || strcmp(sname, "next") == 0 || strstr(sname, "下一")) {
                target_slot = (s_state->active_slot + 1) % s_state->student_count;
            } else {
                for (int i = 0; i < s_state->student_count; i++) {
                    if (strstr(s_state->students[i].name, sname) != NULL ||
                        strstr(sname, s_state->students[i].name) != NULL) {
                        target_slot = i;
                        break;
                    }
                }
            }
        }
        if (target_slot < 0 || target_slot >= s_state->student_count) {
            set_reply_json(out_reply, reply_cap, false, "没有找到要切换的学生。", NULL, 0, NULL);
        } else {
            s_state->active_slot = target_slot;
            s_task_page = 0;
            mutated = true;
            ok = true;
            char msg[128];
            snprintf(msg, sizeof(msg), "已切换到%s，作业和对话记忆已隔离切换。",
                     s_state->students[target_slot].name);
            set_reply_json(out_reply, reply_cap, true, msg, "active_slot", target_slot, NULL);
        }
    } else if (strcmp(atype, "update_student") == 0) {
        int tslot = s_state->active_slot;
        (void)json_has_int_alt(args, root, "slot", &tslot);
        if (tslot < 0 || tslot >= YAMI_MAX_STUDENTS) {
            set_reply_json(out_reply, reply_cap, false, "学生槽位无效。", NULL, 0, NULL);
        } else {
            if (tslot >= s_state->student_count) {
                init_default_pet(&s_state->students[tslot].pet, care_epoch);
                snprintf(s_state->students[tslot].id, sizeof(s_state->students[tslot].id), "stu_%d", tslot);
                copy_str_safe(s_state->students[tslot].dictation.status, sizeof(s_state->students[tslot].dictation.status), "idle");
                s_state->student_count = tslot + 1;
            }
            local_student_t *ts = &s_state->students[tslot];
            const char *nm = json_str_alt(args, root, "name");
            if (nm && nm[0]) copy_str_safe(ts->name, sizeof(ts->name), nm);
            int gr = 0;
            if (json_has_int_alt(args, root, "grade", &gr) && gr >= 1 && gr <= 9) ts->grade = gr;
            const char *tb = json_str_alt(args, root, "textbook_version");
            if (tb && tb[0]) copy_str_safe(ts->textbook_version, sizeof(ts->textbook_version), tb);
            ts->camera_consent = json_bool_alt(args, root, "camera_consent", ts->camera_consent);
            mutated = true;
            ok = true;
            set_reply_json(out_reply, reply_cap, true, "已更新学生档案。", "slot", tslot, NULL);
        }
    } else if (strcmp(atype, "adopt_pet") == 0) {
        const char *breed = json_str_alt(args, root, "breed");
        char num_buf[16];
        if (!breed) {
            int bid = -1;
            if (json_has_int_alt(args, root, "breed_id", &bid) &&
                bid >= 0 && bid < YAMI_PET_BREED_COUNT) {
                snprintf(num_buf, sizeof(num_buf), "%d", bid);
                breed = num_buf;
            } else {
                breed = json_str_alt(args, root, "species");
            }
        }
        const char *nick = json_str_alt(args, root, "nickname");
        if (!nick) nick = json_str_alt(args, root, "pet_name");
        ok = pet_adopt_locked(stu, breed, nick, pet_now, out_reply, reply_cap);
        mutated = ok;
    } else if (strcmp(atype, "feed_pet") == 0) {
        int fslot = -1;
        int fidx = -1;
        if (json_has_int_alt(args, root, "slot", &fslot)) {
            int clamped = (fslot >= 0 && fslot <= 2) ? fslot : 0;
            fidx = k_species_food_indices[species_idx_from_str(stu->pet.species)][clamped];
        } else {
            const char *food = json_str_alt(args, root, "food");
            if (!food) food = json_str_alt(args, root, "food_name");
            fidx = match_food_idx(food, stu->pet.species);
        }
        ok = pet_feed_idx_locked(stu, fidx, pet_now, out_reply, reply_cap);
        mutated = true; /* decay may also have changed state */
    } else if (strcmp(atype, "play_with_pet") == 0) {
        ok = pet_play_locked(stu, pet_now, out_reply, reply_cap);
        mutated = true;
    } else if (strcmp(atype, "upgrade_pet_habitat") == 0) {
        ok = pet_upgrade_locked(stu, pet_now, out_reply, reply_cap);
        mutated = true;
    } else if (strcmp(atype, "recall_pet") == 0) {
        ok = pet_recall_locked(stu, pet_now, out_reply, reply_cap);
        mutated = true;
    } else if (strcmp(atype, "start_dictation") == 0 || strcmp(atype, "start_curriculum_dictation") == 0) {
        ok = dictation_start_locked(stu, args, root, now_epoch, out_reply, reply_cap);
        mutated = ok;
    } else if (strcmp(atype, "control_dictation") == 0 || strcmp(atype, "dictation_control") == 0) {
        ok = dictation_control_locked(stu, args, root, out_reply, reply_cap);
        mutated = ok;
    } else if (strcmp(atype, "complete_dictation") == 0) {
        ok = dictation_complete_locked(stu, args, root, out_reply, reply_cap);
        mutated = ok;
    } else if (strcmp(atype, "create_routine") == 0) {
        ok = routine_create_locked(args, root, now_epoch, out_reply, reply_cap);
        mutated = ok;
    } else if (strcmp(atype, "schedule_reminder") == 0) {
        ok = routine_schedule_reminder_locked(args, root, now_epoch, out_reply, reply_cap);
        mutated = ok;
    } else if (strcmp(atype, "delete_routine") == 0) {
        ok = routine_delete_locked(args, root, out_reply, reply_cap);
        mutated = ok;
    } else if (strcmp(atype, "add_memory") == 0 || strcmp(atype, "save_student_preference") == 0) {
        const char *sum = json_str_alt(args, root, "summary");
        if (!sum) sum = json_str_alt(args, root, "content");
        const char *kind = json_str_alt(args, root, "kind");
        ok = memory_add_locked(stu, kind, sum, now_epoch, out_reply, reply_cap);
        mutated = ok;
    } else {
        set_reply_json(out_reply, reply_cap, false, "未知的操作指令。", NULL, 0, NULL);
        ok = false;
    }

    if (mutated) {
        (void)save_state_locked();
    }

    ui_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    if (mutated) {
        snapshot_ui_locked(&snap, pet_now);
    }
    app_hello_handle_t ctrl = s_ctrl;
    engine_unlock();

    if (mutated) {
        push_ui_snapshot(ctrl, &snap);
    }
    if (need_pomo) {
        ui_trigger_pomodoro(ctrl, pomo_id, pomo_title, pomo_minutes);
    }

    cJSON_Delete(parsed_args);
    cJSON_Delete(root);
    return ok;
}

void yami_local_on_hardware_student_switch(int slot)
{
    engine_lock();
    if (!s_state || s_state->student_count <= 0) {
        engine_unlock();
        return;
    }
    if (slot < 0) slot = 0;
    s_state->active_slot = slot % s_state->student_count;
    s_task_page = 0;
    (void)save_state_locked();
    ui_snapshot_t snap;
    snapshot_ui_locked(&snap, get_now_epoch());
    app_hello_handle_t ctrl = s_ctrl;
    engine_unlock();
    push_ui_snapshot(ctrl, &snap);
}

void yami_local_on_hardware_pet_feed(int food_slot)
{
    engine_lock();
    local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        return;
    }
    bool time_synced = false;
    (void)get_effective_now_epoch(&time_synced, NULL);
    int64_t pet_now = time_synced ? get_now_epoch() : 0;
    char reply[256];
    if (stu->pet.is_runaway || food_slot == 99) {
        (void)pet_recall_locked(stu, pet_now, reply, sizeof(reply));
    } else {
        int clamped = (food_slot >= 0 && food_slot <= 2) ? food_slot : 0;
        int fidx = k_species_food_indices[species_idx_from_str(stu->pet.species)][clamped];
        (void)pet_feed_idx_locked(stu, fidx, pet_now, reply, sizeof(reply));
    }
    (void)save_state_locked();
    ui_snapshot_t snap;
    snapshot_ui_locked(&snap, pet_now);
    app_hello_handle_t ctrl = s_ctrl;
    engine_unlock();
    push_ui_snapshot(ctrl, &snap);
}

bool yami_local_on_hardware_task_complete(const char *asg_id, int *out_coins)
{
    if (out_coins) *out_coins = 0;
    engine_lock();
    local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        return false;
    }
    bool time_synced = false;
    int64_t now_epoch = get_effective_now_epoch(&time_synced, NULL);
    int64_t pet_now = time_synced ? now_epoch : 0;

    local_assignment_t *target = find_assignment_for_complete(stu, asg_id, NULL, -1);
    bool completed = false;
    int coins = 0;
    if (target) {
        coins = complete_assignment_locked(stu, target, now_epoch);
        completed = true;
        (void)save_state_locked();
    }
    if (out_coins) *out_coins = coins;
    ui_snapshot_t snap;
    snapshot_ui_locked(&snap, pet_now);
    app_hello_handle_t ctrl = s_ctrl;
    engine_unlock();

    ui_report_completion(ctrl, asg_id ? asg_id : "", completed, coins);
    if (completed) {
        push_ui_snapshot(ctrl, &snap);
    }
    return completed;
}

void yami_local_tick_pet_decay(int64_t now_epoch)
{
    if (now_epoch < YAMI_MIN_SYNCED_EPOCH) {
        return;
    }
    engine_lock();
    if (!s_state) {
        engine_unlock();
        return;
    }
    bool any_changed = false;
    for (int i = 0; i < s_state->student_count; i++) {
        if (pet_apply_time_decay(&s_state->students[i].pet, now_epoch)) {
            any_changed = true;
        }
    }
    if (any_changed) {
        (void)save_state_locked();
        ui_snapshot_t snap;
        snapshot_ui_locked(&snap, now_epoch);
        app_hello_handle_t ctrl = s_ctrl;
        engine_unlock();
        push_ui_snapshot(ctrl, &snap);
        return;
    }
    engine_unlock();
}

int yami_local_check_due_routines(int64_t now_epoch, char *out_title, size_t cap,
                                  char *out_id, size_t id_cap)
{
    if (out_title && cap > 0) out_title[0] = '\0';
    if (out_id && id_cap > 0) out_id[0] = '\0';
    if (now_epoch < YAMI_MIN_SYNCED_EPOCH) {
        return 0;
    }

    engine_lock();
    if (!s_state) {
        engine_unlock();
        return 0;
    }

    struct tm tmv;
    epoch_to_local_tm(now_epoch, s_state->tz_offset_min, &tmv);
    char ymd[16], hhmm[8];
    format_ymd(now_epoch, s_state->tz_offset_min, ymd, sizeof(ymd));
    format_hhmm(now_epoch, s_state->tz_offset_min, hhmm, sizeof(hhmm));
    uint8_t day_bit = (uint8_t)(1U << (local_iso_weekday(&tmv) - 1));

    int fired = 0;
    for (int i = 0; i < s_state->routine_count; i++) {
        local_routine_t *r = &s_state->routines[i];
        if (!r->enabled) continue;
        if (strcmp(r->last_triggered_ymd, ymd) == 0) continue;
        if (strcmp(r->hhmm, hhmm) != 0) continue;

        if (r->once_date[0]) {
            if (strcmp(r->once_date, ymd) != 0) continue;
        } else {
            if ((r->days_mask & day_bit) == 0) continue;
        }

        copy_str_safe(r->last_triggered_ymd, sizeof(r->last_triggered_ymd), ymd);
        if (r->once_date[0]) {
            r->enabled = false;
        }
        copy_str_safe(out_title, cap, r->spoken_text[0] ? r->spoken_text : r->title);
        copy_str_safe(out_id, id_cap, r->id);
        (void)save_state_locked();
        fired = 1;
        break;
    }
    engine_unlock();
    return fired;
}

/* ==================== Context, Exporters & Migration v1 ==================== */

char *yami_local_build_llm_context_json(void)
{
    engine_lock();
    if (!s_state) {
        engine_unlock();
        return NULL;
    }
    const local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        return NULL;
    }
    bool time_synced = false;
    (void)get_effective_now_epoch(&time_synced, NULL);
    int64_t pet_now = time_synced ? get_now_epoch() : 0;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "active_slot", s_state->active_slot);
    cJSON *ast = cJSON_CreateObject();
    cJSON_AddStringToObject(ast, "id", stu->id);
    cJSON_AddStringToObject(ast, "name", stu->name);
    cJSON_AddNumberToObject(ast, "grade", stu->grade);
    cJSON_AddStringToObject(ast, "textbook_version", stu->textbook_version);
    cJSON_AddBoolToObject(ast, "camera_consent", stu->camera_consent);
    cJSON_AddItemToObject(root, "active_student", ast);

    cJSON *students = cJSON_AddArrayToObject(root, "students");
    for (int i = 0; i < s_state->student_count; i++) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "slot", i);
        cJSON_AddStringToObject(s, "name", s_state->students[i].name);
        cJSON_AddNumberToObject(s, "grade", s_state->students[i].grade);
        cJSON_AddItemToArray(students, s);
    }

    cJSON *asgs = cJSON_AddArrayToObject(root, "assignments");
    for (int i = 0; i < stu->assignment_count; i++) {
        const local_assignment_t *a = &stu->assignments[i];
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "id", a->id);
        cJSON_AddStringToObject(it, "subject", a->subject);
        cJSON_AddStringToObject(it, "content", a->content);
        cJSON_AddStringToObject(it, "page_ref", a->page_ref);
        cJSON_AddBoolToObject(it, "completed", a->completed);
        cJSON_AddStringToObject(it, "date_ymd", a->date_ymd);
        cJSON_AddItemToArray(asgs, it);
    }

    cJSON_AddItemToObject(root, "pet", pet_to_cjson(stu, pet_now));

    if (strcmp(stu->dictation.status, "idle") != 0 && stu->dictation.word_count > 0) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "status", stu->dictation.status);
        cJSON_AddStringToObject(d, "title", stu->dictation.title);
        cJSON_AddNumberToObject(d, "current_index", stu->dictation.current_index);
        cJSON_AddNumberToObject(d, "word_count", stu->dictation.word_count);
        cJSON_AddItemToObject(root, "dictation", d);
    }

    cJSON *mems = cJSON_AddArrayToObject(root, "memories");
    for (int i = 0; i < stu->memory_count; i++) {
        cJSON_AddItemToArray(mems, cJSON_CreateString(stu->memories[i].summary));
    }

    cJSON *rtns = cJSON_AddArrayToObject(root, "routines");
    for (int i = 0; i < s_state->routine_count; i++) {
        cJSON *r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "title", s_state->routines[i].title);
        cJSON_AddStringToObject(r, "time_hhmm", s_state->routines[i].hhmm);
        cJSON_AddBoolToObject(r, "enabled", s_state->routines[i].enabled);
        cJSON_AddItemToArray(rtns, r);
    }

    char *out = print_cjson_psram(root);
    cJSON_Delete(root);
    engine_unlock();
    return out;
}

char *yami_local_export_migration_v1(void)
{
    engine_lock();
    if (!s_state) {
        engine_unlock();
        return NULL;
    }
    int64_t now_epoch = get_now_epoch();
    if (now_epoch < 1700000000LL) {
        now_epoch = YAMI_DEFAULT_EPOCH;
    }

    char bundle_id[32];
    next_id_locked("bnd", now_epoch, bundle_id, sizeof(bundle_id));
    char exp_iso[40];
    format_iso8601_utc(now_epoch, exp_iso, sizeof(exp_iso));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "schema_version", 1);
    cJSON_AddStringToObject(root, "bundle_id", bundle_id);
    cJSON_AddStringToObject(root, "exported_at", exp_iso);

    cJSON *fam = cJSON_CreateObject();
    cJSON_AddStringToObject(fam, "name", s_state->family_name);
    cJSON_AddStringToObject(fam, "timezone", s_state->timezone);
    cJSON_AddNumberToObject(fam, "quiet_start_hour", s_state->quiet_start_hour);
    cJSON_AddNumberToObject(fam, "quiet_end_hour", s_state->quiet_end_hour);
    cJSON_AddItemToObject(root, "family", fam);

    cJSON *students = cJSON_AddArrayToObject(root, "students");
    cJSON *pets = cJSON_AddArrayToObject(root, "pets");
    cJSON *assignments = cJSON_AddArrayToObject(root, "assignments");
    cJSON *memories = cJSON_AddArrayToObject(root, "learner_memories");
    cJSON *dictations = cJSON_AddArrayToObject(root, "dictations");

    for (int i = 0; i < s_state->student_count; i++) {
        const local_student_t *stu = &s_state->students[i];
        cJSON *sobj = cJSON_CreateObject();
        cJSON_AddStringToObject(sobj, "id", stu->id);
        cJSON_AddStringToObject(sobj, "name", stu->name);
        cJSON_AddNumberToObject(sobj, "grade", stu->grade);
        cJSON_AddStringToObject(sobj, "textbook_version", stu->textbook_version);
        cJSON_AddBoolToObject(sobj, "camera_consent", stu->camera_consent);
        cJSON_AddBoolToObject(sobj, "voiceprint_consent", stu->voiceprint_consent);
        cJSON_AddItemToArray(students, sobj);

        const local_pet_t *p = &stu->pet;
        const breed_meta_t *bm = breed_meta_by_id(p->breed_id);
        char care_iso[40];
        format_iso8601_utc(p->last_care_at > 0 ? p->last_care_at : now_epoch, care_iso, sizeof(care_iso));
        cJSON *pobj = cJSON_CreateObject();
        cJSON_AddStringToObject(pobj, "student_id", stu->id);
        cJSON_AddStringToObject(pobj, "species", bm->species);
        cJSON_AddStringToObject(pobj, "breed", bm->key);
        cJSON_AddStringToObject(pobj, "pet_name", p->pet_name);
        cJSON_AddNumberToObject(pobj, "habitat_lv", p->habitat_lv);
        cJSON_AddNumberToObject(pobj, "level", p->level);
        cJSON_AddNumberToObject(pobj, "exp", p->exp);
        cJSON_AddNumberToObject(pobj, "coins", p->coins);
        cJSON_AddNumberToObject(pobj, "hunger", p->hunger);
        cJSON_AddNumberToObject(pobj, "happiness", p->happiness);
        cJSON_AddBoolToObject(pobj, "is_runaway", p->is_runaway);
        cJSON_AddStringToObject(pobj, "last_care_at", care_iso);
        cJSON_AddItemToArray(pets, pobj);

        for (int j = 0; j < stu->assignment_count; j++) {
            const local_assignment_t *a = &stu->assignments[j];
            int64_t pub = a->published_at > 0 ? a->published_at : now_epoch;
            int64_t exp_ts = now_epoch + 7 * 86400LL;
            if (pub + 7 * 86400LL > exp_ts) exp_ts = pub + 7 * 86400LL;
            char pub_iso[40], due_iso[40], exp_a_iso[40], msg_id[48];
            format_iso8601_utc(pub, pub_iso, sizeof(pub_iso));
            format_iso8601_utc(pub + 86400LL, due_iso, sizeof(due_iso));
            format_iso8601_utc(exp_ts, exp_a_iso, sizeof(exp_a_iso));
            snprintf(msg_id, sizeof(msg_id), "m_%s", a->id);

            cJSON *aobj = cJSON_CreateObject();
            cJSON_AddStringToObject(aobj, "id", a->id);
            cJSON_AddStringToObject(aobj, "student_id", stu->id);
            cJSON_AddStringToObject(aobj, "source_conversation_id", "mosaico_local");
            cJSON_AddStringToObject(aobj, "source_message_id", msg_id);
            cJSON_AddStringToObject(aobj, "sender_id", "parent");
            cJSON_AddStringToObject(aobj, "sender_name", "家长");
            cJSON_AddStringToObject(aobj, "subject", a->subject);
            cJSON_AddStringToObject(aobj, "content", a->content);
            if (a->page_ref[0]) cJSON_AddStringToObject(aobj, "page_ref", a->page_ref);
            else cJSON_AddNullToObject(aobj, "page_ref");
            if (a->item_range[0]) cJSON_AddStringToObject(aobj, "item_range", a->item_range);
            else cJSON_AddNullToObject(aobj, "item_range");
            cJSON_AddStringToObject(aobj, "submission_mode", a->submission_mode);
            cJSON_AddBoolToObject(aobj, "completed", a->completed);
            cJSON_AddBoolToObject(aobj, "completion_rewarded", a->completion_rewarded);
            cJSON_AddBoolToObject(aobj, "needs_parent_confirm", a->needs_parent_confirm);
            cJSON_AddNullToObject(aobj, "unclear_reason");
            cJSON_AddStringToObject(aobj, "published_at", pub_iso);
            cJSON_AddStringToObject(aobj, "due_at", due_iso);
            cJSON_AddStringToObject(aobj, "expires_at", exp_a_iso);
            cJSON_AddItemToArray(assignments, aobj);
        }

        for (int j = 0; j < stu->memory_count; j++) {
            const local_memory_t *m = &stu->memories[j];
            cJSON *mobj = cJSON_CreateObject();
            cJSON_AddStringToObject(mobj, "id", m->id);
            cJSON_AddStringToObject(mobj, "student_id", stu->id);
            cJSON_AddStringToObject(mobj, "kind", m->kind);
            cJSON_AddNullToObject(mobj, "topic_id");
            cJSON_AddStringToObject(mobj, "summary", m->summary);
            cJSON_AddItemToArray(memories, mobj);
        }

        if (stu->dictation.word_count > 0 && strcmp(stu->dictation.status, "idle") != 0) {
            cJSON *dobj = dictation_to_cjson(&stu->dictation);
            cJSON_AddStringToObject(dobj, "student_id", stu->id);
            cJSON_AddItemToArray(dictations, dobj);
        }
    }

    cJSON_AddArrayToObject(root, "daily_homework_archives");
    cJSON_AddArrayToObject(root, "growth_records");
    cJSON_AddArrayToObject(root, "custom_tasks");
    cJSON_AddArrayToObject(root, "review_items");
    cJSON_AddArrayToObject(root, "skill_configs");
    cJSON_AddArrayToObject(root, "conversations");

    cJSON *routines = cJSON_AddArrayToObject(root, "routines");
    for (int i = 0; i < s_state->routine_count; i++) {
        cJSON_AddItemToArray(routines, routine_to_cjson(&s_state->routines[i], s_state));
    }

    char *out = print_cjson_psram_cap(root, 16384);
    cJSON_Delete(root);
    engine_unlock();
    return out;
}

static int find_slot_by_sid(const yami_local_state_t *st, char src_ids[YAMI_MAX_STUDENTS][65], const char *sid)
{
    if (!sid || !sid[0]) return -1;
    for (int i = 0; i < st->student_count; i++) {
        if (strcmp(src_ids[i], sid) == 0 || strcmp(st->students[i].id, sid) == 0) {
            return i;
        }
    }
    return -1;
}

esp_err_t yami_local_import_migration_v1(const char *bundle_json)
{
    if (!bundle_json || !bundle_json[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *root = cJSON_Parse(bundle_json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    const cJSON *sv = cJSON_GetObjectItemCaseSensitive(root, "schema_version");
    if (!cJSON_IsNumber(sv) || sv->valueint != 1) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    ensure_engine_mutex();
    engine_lock();
    if (!s_state) {
        s_state = (yami_local_state_t *)engine_alloc(sizeof(yami_local_state_t));
        if (!s_state) {
            engine_unlock();
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
    }

    bool time_synced = false;
    int64_t care_epoch = 0;
    int64_t now_epoch = get_effective_now_epoch(&time_synced, &care_epoch);

    yami_local_state_t *next = (yami_local_state_t *)engine_alloc(sizeof(yami_local_state_t));
    if (!next) {
        engine_unlock();
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    init_default_state_locked(next, care_epoch);

    const cJSON *fam = cJSON_GetObjectItemCaseSensitive(root, "family");
    if (cJSON_IsObject(fam)) {
        const char *fn = json_str(fam, "name");
        if (fn && fn[0]) copy_str_safe(next->family_name, sizeof(next->family_name), fn);
        const char *tz = json_str(fam, "timezone");
        if (tz && tz[0]) copy_str_safe(next->timezone, sizeof(next->timezone), tz);
        const cJSON *qs = cJSON_GetObjectItemCaseSensitive(fam, "quiet_start_hour");
        if (cJSON_IsNumber(qs)) next->quiet_start_hour = qs->valueint;
        const cJSON *qe = cJSON_GetObjectItemCaseSensitive(fam, "quiet_end_hour");
        if (cJSON_IsNumber(qe)) next->quiet_end_hour = qe->valueint;
    }

    /* Map source student IDs (up to 64 chars, e.g. 36-char UUIDs) to local slot 0..1 */
    char src_ids[YAMI_MAX_STUDENTS][65];
    memset(src_ids, 0, sizeof(src_ids));
    int imported_stu = 0;

    const cJSON *sarr = cJSON_GetObjectItemCaseSensitive(root, "students");
    if (cJSON_IsArray(sarr) && cJSON_GetArraySize(sarr) > 0) {
        const cJSON *sobj = NULL;
        cJSON_ArrayForEach(sobj, sarr) {
            if (imported_stu >= YAMI_MAX_STUDENTS) break;
            if (!cJSON_IsObject(sobj)) continue;
            const char *sid = json_str(sobj, "id");
            const char *sname = json_str(sobj, "name");
            if (!sname || !sname[0]) continue;
            local_student_t *stu = &next->students[imported_stu];
            memset(stu, 0, sizeof(*stu));
            char fallback_id[16];
            snprintf(fallback_id, sizeof(fallback_id), "stu_%d", imported_stu);
            const char *raw_sid = (sid && sid[0]) ? sid : fallback_id;
            copy_str_safe(stu->id, sizeof(stu->id), raw_sid);
            copy_str_safe(src_ids[imported_stu], sizeof(src_ids[0]), raw_sid);
            copy_str_safe(stu->name, sizeof(stu->name), sname);
            const cJSON *gr = cJSON_GetObjectItemCaseSensitive(sobj, "grade");
            stu->grade = cJSON_IsNumber(gr) ? gr->valueint : 4;
            const char *tb = json_str(sobj, "textbook_version");
            copy_str_safe(stu->textbook_version, sizeof(stu->textbook_version), (tb && tb[0]) ? tb : "人教版");
            stu->camera_consent = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sobj, "camera_consent"));
            stu->voiceprint_consent = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sobj, "voiceprint_consent"));
            copy_str_safe(stu->dictation.status, sizeof(stu->dictation.status), "idle");
            init_default_pet(&stu->pet, care_epoch);
            imported_stu++;
        }
    }
    if (imported_stu > 0) {
        next->student_count = imported_stu;
    }

    const cJSON *parr = cJSON_GetObjectItemCaseSensitive(root, "pets");
    if (cJSON_IsArray(parr)) {
        const cJSON *pobj = NULL;
        cJSON_ArrayForEach(pobj, parr) {
            if (!cJSON_IsObject(pobj)) continue;
            int slot = find_slot_by_sid(next, src_ids, json_str(pobj, "student_id"));
            if (slot < 0) continue;
            local_pet_t *p = &next->students[slot].pet;
            int bid = match_breed_id(json_str(pobj, "breed"));
            if (bid < 0) {
                const cJSON *bid_it = cJSON_GetObjectItemCaseSensitive(pobj, "breed_id");
                if (cJSON_IsNumber(bid_it)) bid = bid_it->valueint;
            }
            if (bid >= 0 && bid < YAMI_PET_BREED_COUNT) {
                const breed_meta_t *bm = breed_meta_by_id(bid);
                p->breed_id = bid;
                copy_str_safe(p->breed, sizeof(p->breed), bm->key);
                copy_str_safe(p->species, sizeof(p->species), bm->species);
            }
            const char *pname = json_str(pobj, "pet_name");
            if (pname && pname[0]) copy_str_safe(p->pet_name, sizeof(p->pet_name), pname);
            const cJSON *hlv = cJSON_GetObjectItemCaseSensitive(pobj, "habitat_lv");
            if (cJSON_IsNumber(hlv) && hlv->valueint >= 1 && hlv->valueint <= 4) p->habitat_lv = hlv->valueint;
            const cJSON *lv = cJSON_GetObjectItemCaseSensitive(pobj, "level");
            if (cJSON_IsNumber(lv) && lv->valueint >= 1) p->level = lv->valueint;
            const cJSON *exp = cJSON_GetObjectItemCaseSensitive(pobj, "exp");
            if (cJSON_IsNumber(exp) && exp->valueint >= 0) p->exp = exp->valueint;
            const cJSON *coins = cJSON_GetObjectItemCaseSensitive(pobj, "coins");
            if (cJSON_IsNumber(coins) && coins->valueint >= 0) p->coins = coins->valueint;
            const cJSON *hung = cJSON_GetObjectItemCaseSensitive(pobj, "hunger");
            if (cJSON_IsNumber(hung)) p->hunger = hung->valueint;
            const cJSON *hap = cJSON_GetObjectItemCaseSensitive(pobj, "happiness");
            if (cJSON_IsNumber(hap)) p->happiness = hap->valueint;
            p->is_runaway = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(pobj, "is_runaway"));
            p->last_care_at = parse_iso8601_utc(json_str(pobj, "last_care_at"), care_epoch);
            p->last_decay_at = p->last_care_at;
        }
    }

    const cJSON *aarr = cJSON_GetObjectItemCaseSensitive(root, "assignments");
    if (cJSON_IsArray(aarr)) {
        const cJSON *aobj = NULL;
        cJSON_ArrayForEach(aobj, aarr) {
            if (!cJSON_IsObject(aobj)) continue;
            int slot = find_slot_by_sid(next, src_ids, json_str(aobj, "student_id"));
            if (slot < 0) continue;
            local_student_t *stu = &next->students[slot];
            const char *content = json_str(aobj, "content");
            if (!content || !content[0]) continue;
            ensure_assignment_capacity_locked(stu);
            local_assignment_t *a = &stu->assignments[stu->assignment_count++];
            memset(a, 0, sizeof(*a));
            const char *aid = json_str(aobj, "id");
            if (aid && aid[0]) copy_str_safe(a->id, sizeof(a->id), aid);
            else snprintf(a->id, sizeof(a->id), "asg_%08x_%04x", (unsigned)now_epoch, (unsigned)(next->next_seq++));
            copy_str_safe(a->subject, sizeof(a->subject), json_str(aobj, "subject") ? json_str(aobj, "subject") : "数学");
            copy_str_safe(a->content, sizeof(a->content), content);
            copy_str_safe(a->page_ref, sizeof(a->page_ref), json_str(aobj, "page_ref"));
            copy_str_safe(a->item_range, sizeof(a->item_range), json_str(aobj, "item_range"));
            const char *sm = json_str(aobj, "submission_mode");
            copy_str_safe(a->submission_mode, sizeof(a->submission_mode), (sm && sm[0]) ? sm : "paper_next_day");
            a->completed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(aobj, "completed"));
            a->completion_rewarded = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(aobj, "completion_rewarded"));
            a->needs_parent_confirm = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(aobj, "needs_parent_confirm"));
            a->version = 1;
            a->published_at = parse_iso8601_utc(json_str(aobj, "published_at"), now_epoch);
            a->updated_at = a->published_at;
            format_ymd(a->published_at, next->tz_offset_min, a->date_ymd, sizeof(a->date_ymd));
        }
    }

    const cJSON *marr = cJSON_GetObjectItemCaseSensitive(root, "learner_memories");
    if (cJSON_IsArray(marr)) {
        const cJSON *mobj = NULL;
        cJSON_ArrayForEach(mobj, marr) {
            if (!cJSON_IsObject(mobj)) continue;
            int slot = find_slot_by_sid(next, src_ids, json_str(mobj, "student_id"));
            if (slot < 0) continue;
            local_student_t *stu = &next->students[slot];
            const char *sum = json_str(mobj, "summary");
            if (!sum || !sum[0]) continue;
            if (stu->memory_count >= YAMI_MAX_MEMORIES_PER_STUDENT) {
                for (int k = 0; k + 1 < stu->memory_count; k++) stu->memories[k] = stu->memories[k + 1];
                stu->memory_count--;
            }
            local_memory_t *m = &stu->memories[stu->memory_count++];
            const char *mid = json_str(mobj, "id");
            if (mid && mid[0]) copy_str_safe(m->id, sizeof(m->id), mid);
            else snprintf(m->id, sizeof(m->id), "mem_%08x_%04x", (unsigned)now_epoch, (unsigned)(next->next_seq++));
            const char *kd = json_str(mobj, "kind");
            copy_str_safe(m->kind, sizeof(m->kind), (kd && kd[0]) ? kd : "preference");
            utf8_truncate(m->summary, sizeof(m->summary), sum, YAMI_MEMORY_MAX_BYTES);
        }
    }

    const cJSON *darr = cJSON_GetObjectItemCaseSensitive(root, "dictations");
    if (cJSON_IsArray(darr)) {
        const cJSON *dobj = NULL;
        cJSON_ArrayForEach(dobj, darr) {
            if (!cJSON_IsObject(dobj)) continue;
            int slot = find_slot_by_sid(next, src_ids, json_str(dobj, "student_id"));
            if (slot < 0) slot = 0;
            parse_dictation_from_cjson(dobj, &next->students[slot].dictation);
        }
    }

    const cJSON *rarr = cJSON_GetObjectItemCaseSensitive(root, "routines");
    if (cJSON_IsArray(rarr)) {
        const cJSON *robj = NULL;
        cJSON_ArrayForEach(robj, rarr) {
            if (next->routine_count >= YAMI_MAX_ROUTINES) break;
            if (parse_routine_from_cjson(robj, next, &next->routines[next->routine_count])) {
                if (!next->routines[next->routine_count].id[0]) {
                    snprintf(next->routines[next->routine_count].id,
                             sizeof(next->routines[0].id), "rtn_%08x_%04x",
                             (unsigned)now_epoch, (unsigned)(next->next_seq++));
                }
                next->routine_count++;
            }
        }
    }

    memcpy(s_state, next, sizeof(yami_local_state_t));
    free(next);
    s_task_page = 0;
    esp_err_t serr = save_state_locked();
    ui_snapshot_t snap;
    snapshot_ui_locked(&snap, time_synced ? now_epoch : 0);
    app_hello_handle_t ctrl = s_ctrl;
    engine_unlock();

    cJSON_Delete(root);
    push_ui_snapshot(ctrl, &snap);
    return serr;
}

static void append_fmt(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
{
    if (!buf || !pos || *pos + 1 >= cap) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t avail = cap - *pos;
        *pos += ((size_t)n >= avail) ? (avail - 1) : (size_t)n;
    }
}

char *yami_local_export_tasks_markdown(void)
{
    engine_lock();
    const local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        return NULL;
    }
    size_t cap = 4096;
    char *buf = (char *)engine_alloc(cap);
    if (!buf) {
        engine_unlock();
        return NULL;
    }
    buf[0] = '\0';
    int done = 0;
    for (int i = 0; i < stu->assignment_count; i++) {
        if (stu->assignments[i].completed) done++;
    }
    size_t pos = 0;
    append_fmt(buf, cap, &pos, "**%s 今日作业（共 %d 项，已完成 %d 项）**",
               stu->name, stu->assignment_count, done);
    if (stu->assignment_count == 0) {
        append_fmt(buf, cap, &pos, "\n暂无作业记录。");
    } else {
        for (int i = 0; i < stu->assignment_count && pos + 64 < cap; i++) {
            const local_assignment_t *a = &stu->assignments[i];
            append_fmt(buf, cap, &pos, "\n%d. [%s] %s · %s",
                       i + 1, a->completed ? "已完成" : "待完成", a->subject, a->content);
        }
    }
    if (strcmp(stu->dictation.status, "in_progress") == 0 && pos + 64 < cap) {
        append_fmt(buf, cap, &pos, "\n- [听写进行中] %s（%d/%d）",
                   stu->dictation.title, stu->dictation.current_index + 1, stu->dictation.word_count);
    }
    engine_unlock();
    return buf;
}

char *yami_local_export_pet_summary(void)
{
    engine_lock();
    const local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        return NULL;
    }
    const local_pet_t *p = &stu->pet;
    const breed_meta_t *bm = breed_meta_by_id(p->breed_id);
    const char *hab = habitat_name_for(bm->species, p->habitat_lv);
    char *buf = (char *)engine_alloc(256);
    if (buf) {
        snprintf(buf, 256, "%s（%s · Lv.%d）| 宠粮币: %d | 饱食: %d%% | 开心: %d%% | 小窝: %s(Lv.%d)%s",
                 p->pet_name, bm->breed_cn, p->level, p->coins, p->hunger, p->happiness,
                 hab, p->habitat_lv, p->is_runaway ? " [离家出走]" : "");
    }
    engine_unlock();
    return buf;
}

bool yami_local_get_active_student(int *out_slot, char *out_name, size_t cap, int *out_pending_count)
{
    engine_lock();
    const local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        return false;
    }
    if (out_slot) *out_slot = s_state->active_slot;
    if (out_name && cap > 0) copy_str_safe(out_name, cap, stu->name);
    if (out_pending_count) {
        int cnt = 0;
        for (int i = 0; i < stu->assignment_count; i++) {
            if (!stu->assignments[i].completed) cnt++;
        }
        *out_pending_count = cnt;
    }
    engine_unlock();
    return true;
}

char *yami_local_export_status_json(void)
{
    engine_lock();
    const local_student_t *stu = active_student_locked();
    if (!stu) {
        engine_unlock();
        return NULL;
    }
    int pending = 0;
    for (int i = 0; i < stu->assignment_count; i++) {
        if (!stu->assignments[i].completed) pending++;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "active_slot", s_state->active_slot);
    cJSON_AddNumberToObject(root, "student_count", s_state->student_count);
    cJSON_AddStringToObject(root, "active_student_name", stu->name);
    cJSON_AddNumberToObject(root, "pending_assignments", pending);
    cJSON_AddNumberToObject(root, "total_assignments", stu->assignment_count);
    cJSON_AddStringToObject(root, "pet_name", stu->pet.pet_name);
    cJSON_AddStringToObject(root, "pet_breed", stu->pet.breed);
    cJSON_AddNumberToObject(root, "pet_coins", stu->pet.coins);
    cJSON_AddNumberToObject(root, "routines_count", s_state->routine_count);
    cJSON_AddStringToObject(root, "dictation_status", stu->dictation.status);
    char *out = print_cjson_psram(root);
    cJSON_Delete(root);
    engine_unlock();
    return out;
}

char *yami_local_export_students_json(void)
{
    engine_lock();
    if (!s_state) {
        engine_unlock();
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "active_slot", s_state->active_slot);
    cJSON *arr = cJSON_AddArrayToObject(root, "students");
    for (int i = 0; i < s_state->student_count; i++) {
        const local_student_t *stu = &s_state->students[i];
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "slot", i);
        cJSON_AddStringToObject(obj, "id", stu->id);
        cJSON_AddStringToObject(obj, "name", stu->name);
        cJSON_AddNumberToObject(obj, "grade", stu->grade);
        cJSON_AddStringToObject(obj, "textbook_version", stu->textbook_version);
        cJSON_AddBoolToObject(obj, "camera_consent", stu->camera_consent);
        cJSON_AddBoolToObject(obj, "is_active", i == s_state->active_slot);
        cJSON_AddItemToArray(arr, obj);
    }
    char *out = print_cjson_psram(root);
    cJSON_Delete(root);
    engine_unlock();
    return out;
}

static const local_student_t *student_at_slot_or_active(int slot)
{
    if (!s_state || s_state->student_count <= 0) return NULL;
    if (slot < 0) return active_student_locked();
    if (slot >= s_state->student_count) return NULL;
    return &s_state->students[slot];
}

char *yami_local_export_assignments_json(int slot)
{
    engine_lock();
    const local_student_t *stu = student_at_slot_or_active(slot);
    if (!stu) {
        engine_unlock();
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "slot", (slot < 0) ? s_state->active_slot : slot);
    cJSON_AddStringToObject(root, "student_id", stu->id);
    cJSON_AddStringToObject(root, "student_name", stu->name);
    cJSON *arr = cJSON_AddArrayToObject(root, "assignments");
    for (int i = 0; i < stu->assignment_count; i++) {
        const local_assignment_t *a = &stu->assignments[i];
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "id", a->id);
        cJSON_AddStringToObject(obj, "subject", a->subject);
        cJSON_AddStringToObject(obj, "content", a->content);
        cJSON_AddStringToObject(obj, "page_ref", a->page_ref);
        cJSON_AddStringToObject(obj, "submission_mode", a->submission_mode);
        cJSON_AddStringToObject(obj, "date_ymd", a->date_ymd);
        cJSON_AddBoolToObject(obj, "completed", a->completed);
        cJSON_AddNumberToObject(obj, "version", a->version);
        cJSON_AddItemToArray(arr, obj);
    }
    char *out = print_cjson_psram(root);
    cJSON_Delete(root);
    engine_unlock();
    return out;
}

char *yami_local_export_dictations_json(int slot)
{
    engine_lock();
    const local_student_t *stu = student_at_slot_or_active(slot);
    if (!stu) {
        engine_unlock();
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "slot", (slot < 0) ? s_state->active_slot : slot);
    cJSON_AddStringToObject(root, "student_name", stu->name);
    cJSON_AddItemToObject(root, "active", dictation_to_cjson(&stu->dictation));
    char *out = print_cjson_psram(root);
    cJSON_Delete(root);
    engine_unlock();
    return out;
}

char *yami_local_export_routines_json(void)
{
    engine_lock();
    if (!s_state) {
        engine_unlock();
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "routines");
    for (int i = 0; i < s_state->routine_count; i++) {
        cJSON_AddItemToArray(arr, routine_to_cjson(&s_state->routines[i], s_state));
    }
    char *out = print_cjson_psram(root);
    cJSON_Delete(root);
    engine_unlock();
    return out;
}

char *yami_local_export_pet_json(int slot)
{
    engine_lock();
    const local_student_t *stu = student_at_slot_or_active(slot);
    if (!stu) {
        engine_unlock();
        return NULL;
    }
    bool time_synced = false;
    (void)get_effective_now_epoch(&time_synced, NULL);
    int64_t pet_now = time_synced ? get_now_epoch() : 0;
    cJSON *pobj = pet_to_cjson(stu, pet_now);
    char *out = print_cjson_psram(pobj);
    cJSON_Delete(pobj);
    engine_unlock();
    return out;
}
