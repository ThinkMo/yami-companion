// SPDX-License-Identifier: Apache-2.0
#include "yami_dingtalk_cmd.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cJSON.h"
#include "yami_local_engine.h"

#ifndef YAMI_HOST_TEST
#include "esp_heap_caps.h"
#endif

#define YAMI_DT_CMD_MIN_SYNCED_EPOCH 1700000000LL
#define YAMI_DT_SAY_MAX_CHARS        60U

static void *dt_cmd_alloc(size_t sz)
{
    if (sz == 0U) {
        sz = 1U;
    }
#ifdef YAMI_HOST_TEST
    return malloc(sz);
#else
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
#endif
}

static void dt_utf8_copy_safe(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0U) {
        return;
    }
    dst[0] = '\0';
    if (!src || !src[0]) {
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) {
        len = cap - 1U;
        while (len > 0U && (((unsigned char)src[len] & 0xC0U) == 0x80U)) {
            len--;
        }
    }
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static size_t dt_utf8_seq_len(unsigned char c)
{
    if (c < 0x80U) return 1U;
    if ((c & 0xE0U) == 0xC0U) return 2U;
    if ((c & 0xF0U) == 0xE0U) return 3U;
    if ((c & 0xF8U) == 0xF0U) return 4U;
    return 1U;
}

static bool dt_is_ws_at(const char *s, size_t *out_adv)
{
    if (!s || !s[0]) {
        return false;
    }
    unsigned char b0 = (unsigned char)s[0];
    if (b0 == ' ' || b0 == '\t' || b0 == '\r' || b0 == '\n' || b0 == '\v' || b0 == '\f') {
        if (out_adv) *out_adv = 1U;
        return true;
    }
    /* UTF-8 U+3000 IDEOGRAPHIC SPACE (\xE3\x80\x80) */
    if (b0 == 0xE3U && (unsigned char)s[1] == 0x80U && (unsigned char)s[2] == 0x80U) {
        if (out_adv) *out_adv = 3U;
        return true;
    }
    /* UTF-8 U+00A0 NO-BREAK SPACE (\xC2\xA0) */
    if (b0 == 0xC2U && (unsigned char)s[1] == 0xA0U) {
        if (out_adv) *out_adv = 2U;
        return true;
    }
    return false;
}

static void dt_trim_bounds(const char *s, size_t *out_start, size_t *out_end)
{
    size_t start = 0U;
    size_t adv = 0U;
    while (s[start] && dt_is_ws_at(s + start, &adv)) {
        start += adv;
    }

    size_t pos = start;
    size_t last_non_ws_end = start;
    while (s[pos]) {
        if (dt_is_ws_at(s + pos, &adv)) {
            pos += adv;
            continue;
        }
        size_t slen = dt_utf8_seq_len((unsigned char)s[pos]);
        size_t step = 0U;
        while (step < slen && s[pos + step] != '\0') {
            step++;
        }
        pos += step;
        last_non_ws_end = pos;
    }

    *out_start = start;
    *out_end = last_non_ws_end;
}

static const char *dt_skip_ws(const char *s)
{
    size_t adv = 0U;
    while (s && *s && dt_is_ws_at(s, &adv)) {
        s += adv;
    }
    return s;
}

static void dt_split_first_token(const char *s, char *tok, size_t tok_cap, const char **out_rest)
{
    if (tok && tok_cap > 0U) {
        tok[0] = '\0';
    }
    const char *p = dt_skip_ws(s);
    if (!p || !*p) {
        if (out_rest) *out_rest = "";
        return;
    }

    const char *tok_start = p;
    size_t adv = 0U;
    while (*p && !dt_is_ws_at(p, &adv)) {
        size_t slen = dt_utf8_seq_len((unsigned char)*p);
        for (size_t k = 0U; k < slen && *p; k++) {
            p++;
        }
    }

    size_t tlen = (size_t)(p - tok_start);
    if (tok && tok_cap > 0U) {
        if (tlen >= tok_cap) {
            tlen = tok_cap - 1U;
            while (tlen > 0U && (((unsigned char)tok_start[tlen] & 0xC0U) == 0x80U)) {
                tlen--;
            }
        }
        if (tlen > 0U) {
            memcpy(tok, tok_start, tlen);
        }
        tok[tlen] = '\0';
    }

    if (out_rest) {
        *out_rest = dt_skip_ws(p);
    }
}

static size_t dt_utf8_char_count(const char *s)
{
    if (!s) {
        return 0U;
    }
    size_t cnt = 0U;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p & 0xC0U) != 0x80U) {
            cnt++;
        }
    }
    return cnt;
}

static bool dt_parse_positive_int(const char *s, int *out_val)
{
    if (!s || !s[0]) {
        return false;
    }
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
    }
    char *endp = NULL;
    long v = strtol(s, &endp, 10);
    if (!endp || *endp != '\0' || v <= 0L || v > 1000000L) {
        return false;
    }
    if (out_val) {
        *out_val = (int)v;
    }
    return true;
}

static bool dt_parse_hhmm(const char *s, char *out_hhmm, size_t cap)
{
    if (!s || !s[0] || !out_hhmm || cap < 6U) {
        return false;
    }
    const char *sep = strchr(s, ':');
    size_t sep_len = 1U;
    if (!sep) {
        sep = strstr(s, "\xEF\xBC\x9A"); /* UTF-8 full-width colon '：' */
        sep_len = 3U;
    }
    if (!sep || sep == s) {
        return false;
    }
    size_t hlen = (size_t)(sep - s);
    const char *mstr = sep + sep_len;
    size_t mlen = strlen(mstr);
    if (hlen < 1U || hlen > 2U || mlen != 2U) {
        return false;
    }
    for (size_t i = 0U; i < hlen; i++) {
        if (!isdigit((unsigned char)s[i])) return false;
    }
    for (size_t i = 0U; i < mlen; i++) {
        if (!isdigit((unsigned char)mstr[i])) return false;
    }
    int hh = (int)strtol(s, NULL, 10);
    int mm = (int)strtol(mstr, NULL, 10);
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) {
        return false;
    }
    snprintf(out_hhmm, cap, "%02d:%02d", hh, mm);
    return true;
}

static bool dt_exec_local_action(const cJSON *action_obj, bool *out_ok, char *out_msg, size_t msg_cap)
{
    if (out_ok) *out_ok = false;
    if (out_msg && msg_cap > 0U) out_msg[0] = '\0';
    if (!action_obj) {
        return false;
    }

    char *act_json = cJSON_PrintUnformatted(action_obj);
    if (!act_json) {
        dt_utf8_copy_safe(out_msg, msg_cap, "内存不足，指令执行失败。");
        return false;
    }

    char *reply_buf = (char *)dt_cmd_alloc(1024U);
    if (!reply_buf) {
        cJSON_free(act_json);
        dt_utf8_copy_safe(out_msg, msg_cap, "内存不足，指令执行失败。");
        return false;
    }
    reply_buf[0] = '\0';
    bool ok = yami_local_execute_action(act_json, "dingtalk_cmd", true, reply_buf, 1024U);
    cJSON_free(act_json);

    if (out_ok) {
        *out_ok = ok;
    }

    cJSON *rep = cJSON_Parse(reply_buf);
    free(reply_buf);
    if (rep) {
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(rep, "message");
        if (cJSON_IsString(msg) && msg->valuestring && msg->valuestring[0]) {
            dt_utf8_copy_safe(out_msg, msg_cap, msg->valuestring);
        } else {
            dt_utf8_copy_safe(out_msg, msg_cap, ok ? "操作已执行。" : "操作执行失败。");
        }
        cJSON_Delete(rep);
    } else {
        dt_utf8_copy_safe(out_msg, msg_cap, ok ? "操作已执行。" : "操作执行失败。");
    }
    return ok;
}

static void dt_handle_help(const char *lan_ip, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    dt_utf8_copy_safe(out_title, title_cap, "芽米快捷指令");
    char url_line[192];
    if (lan_ip && lan_ip[0]) {
        snprintf(url_line, sizeof(url_line), "- 局域网管理页：`http://%.48s` 或 `http://yami-device.local`", lan_ip);
    } else {
        snprintf(url_line, sizeof(url_line), "- 局域网管理页：`http://yami-device.local`");
    }

    snprintf(
        out_md, md_cap,
        "**芽米伴学快捷指令**（零大模型即时响应）\n\n"
        "- `/help` — 查看指令列表与设备管理地址\n"
        "- `/status` — 查看运行模式、IP、对时、学生与内存状态\n"
        "- `/tasks`（或 `/list`）— 查看当前学生今日全部作业\n"
        "- `/add <学科> <内容>` — 新增作业（如 `/add 数学 练习册P44 1-5题`）\n"
        "- `/done <编号|学科>` — 标记作业完成（如 `/done 1` 或 `/done 数学`）\n"
        "- `/clear` — 清空当前学生今日作业\n"
        "- `/student [姓名|next]` — 查看学生列表或切换当前学生\n"
        "- `/dict <词1 词2 ...>`（或 `/dictation`）— 创建并启动本地听写\n"
        "- `/remind <分钟数|HH:MM> <内容>` — 设定提醒（如 `/remind 30 喝水`、`/remind 17:10 练琴`）\n"
        "- `/pomo [分钟] [作业编号]` — 在设备屏幕启动番茄钟（默认 25 分钟）\n"
        "- `/say <短语>` — 扬声器即时播报（≤60 字）\n"
        "- `/desk` — 远程抓拍书桌画面（需在设置开启授权）\n"
        "- `/id` — 查看您的发送者 ID（用于配置白名单）\n\n"
        "%s\n"
        "> 也可直接发送作业文字、黑板照片或“看看书桌”由 AI 智能解析。",
        url_line
    );
}

static void dt_handle_status(
    const yami_config_t *cfg,
    const char *lan_ip,
    char *out_title,
    size_t title_cap,
    char *out_md,
    size_t md_cap
)
{
    dt_utf8_copy_safe(out_title, title_cap, "设备运行状态");

    const char *mode_cn = "独立模式";
    if (cfg) {
        if (cfg->mode == YAMI_MODE_SERVER) mode_cn = "服务端模式";
        else if (cfg->mode == YAMI_MODE_AUTO) mode_cn = "独立模式（自动）";
    }
    const char *ip_str = (lan_ip && lan_ip[0]) ? lan_ip : "未知";
    const char *dt_str = (cfg && cfg->dt_enabled) ? "已连接" : "未启用";

    time_t now = time(NULL);
    char time_str[80];
    if ((int64_t)now >= YAMI_DT_CMD_MIN_SYNCED_EPOCH) {
        time_t cst = now + (time_t)(8 * 3600);
        struct tm tmv;
        if (gmtime_r(&cst, &tmv) != NULL &&
            tmv.tm_year >= -1900 && tmv.tm_year <= 8099 &&
            tmv.tm_mon >= 0 && tmv.tm_mon <= 11 &&
            tmv.tm_mday >= 1 && tmv.tm_mday <= 31 &&
            tmv.tm_hour >= 0 && tmv.tm_hour <= 23 &&
            tmv.tm_min >= 0 && tmv.tm_min <= 59 &&
            tmv.tm_sec >= 0 && tmv.tm_sec <= 60) {
            unsigned yr = (unsigned)(tmv.tm_year + 1900);
            unsigned mo = (unsigned)(tmv.tm_mon + 1);
            unsigned dy = (unsigned)tmv.tm_mday;
            unsigned hr = (unsigned)tmv.tm_hour;
            unsigned mn = (unsigned)tmv.tm_min;
            unsigned sc = (unsigned)tmv.tm_sec;
            snprintf(time_str, sizeof(time_str), "%04u-%02u-%02u %02u:%02u:%02u",
                     yr, mo, dy, hr, mn, sc);
        } else {
            snprintf(time_str, sizeof(time_str), "已对时");
        }
    } else {
        snprintf(time_str, sizeof(time_str), "未对时");
    }

    char psram_str[48];
#ifdef YAMI_HOST_TEST
    snprintf(psram_str, sizeof(psram_str), "Host测试模式");
#else
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    snprintf(psram_str, sizeof(psram_str), "%u KB", (unsigned)(free_psram / 1024U));
#endif

    char stu_name[48] = "未设置";
    int pending = 0;
    int total = 0;
    int routines = 0;
    char *status_json = yami_local_export_status_json();
    if (status_json) {
        cJSON *root = cJSON_Parse(status_json);
        if (root) {
            const cJSON *an = cJSON_GetObjectItemCaseSensitive(root, "active_student_name");
            const cJSON *pa = cJSON_GetObjectItemCaseSensitive(root, "pending_assignments");
            const cJSON *ta = cJSON_GetObjectItemCaseSensitive(root, "total_assignments");
            const cJSON *rc = cJSON_GetObjectItemCaseSensitive(root, "routines_count");
            if (cJSON_IsString(an) && an->valuestring && an->valuestring[0]) {
                dt_utf8_copy_safe(stu_name, sizeof(stu_name), an->valuestring);
            }
            if (cJSON_IsNumber(pa)) pending = pa->valueint;
            if (cJSON_IsNumber(ta)) total = ta->valueint;
            if (cJSON_IsNumber(rc)) routines = rc->valueint;
            cJSON_Delete(root);
        }
        free(status_json);
    }
    int completed = (total >= pending) ? (total - pending) : 0;

    snprintf(
        out_md, md_cap,
        "**设备运行状态**\n\n"
        "- **运行模式**：%s\n"
        "- **Wi-Fi IP**：`%s`\n"
        "- **SNTP 时间**：%s\n"
        "- **活跃学生**：%s\n"
        "- **今日作业**：已完成 %d / %d 项（待完成 %d 项）\n"
        "- **定时提醒**：%d 条\n"
        "- **钉钉连接**：%s\n"
        "- **PSRAM 余量**：%s",
        mode_cn, ip_str, time_str, stu_name, completed, total, pending, routines, dt_str, psram_str
    );
}

static void dt_handle_tasks(char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    dt_utf8_copy_safe(out_title, title_cap, "今日作业清单");
    char *tasks_md = yami_local_export_tasks_markdown();
    if (tasks_md) {
        dt_utf8_copy_safe(out_md, md_cap, tasks_md);
        free(tasks_md);
    } else {
        dt_utf8_copy_safe(out_md, md_cap, "暂无活跃学生或作业数据。");
    }
}

static void dt_handle_add(const char *rest, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    char subject[64] = {0};
    const char *content = "";
    dt_split_first_token(rest, subject, sizeof(subject), &content);
    if (!subject[0] || !content || !content[0]) {
        dt_utf8_copy_safe(out_title, title_cap, "格式提示");
        dt_utf8_copy_safe(out_md, md_cap, "请提供学科与作业内容，例如：`/add 数学 练习册P44 1-5题`");
        return;
    }

    cJSON *act = cJSON_CreateObject();
    cJSON_AddStringToObject(act, "type", "add_assignment");
    cJSON_AddStringToObject(act, "subject", subject);
    cJSON_AddStringToObject(act, "content", content);
    char msg[512] = {0};
    bool ok = false;
    (void)dt_exec_local_action(act, &ok, msg, sizeof(msg));
    cJSON_Delete(act);

    dt_utf8_copy_safe(out_title, title_cap, ok ? "新增作业" : "操作失败");
    snprintf(out_md, md_cap, "**%s**\n\n%s", ok ? "作业已更新" : "未能新增作业", msg);
}

static void dt_handle_done(const char *rest, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    char target[96] = {0};
    const char *unused = "";
    dt_split_first_token(rest, target, sizeof(target), &unused);
    if (!target[0]) {
        dt_utf8_copy_safe(out_title, title_cap, "格式提示");
        dt_utf8_copy_safe(out_md, md_cap, "请指定完成的作业编号或学科，例如：`/done 1` 或 `/done 数学`");
        return;
    }

    cJSON *act = cJSON_CreateObject();
    cJSON_AddStringToObject(act, "type", "mark_assignment_completed");
    int idx = 0;
    if (dt_parse_positive_int(target, &idx)) {
        cJSON_AddNumberToObject(act, "index", idx);
    } else {
        cJSON_AddStringToObject(act, "subject", target);
    }

    char msg[512] = {0};
    bool ok = false;
    (void)dt_exec_local_action(act, &ok, msg, sizeof(msg));
    cJSON_Delete(act);

    dt_utf8_copy_safe(out_title, title_cap, ok ? "作业完成打卡" : "未找到作业");
    snprintf(out_md, md_cap, "**%s**\n\n%s", ok ? "作业完成打卡" : "打卡未完成", msg);
}

static void dt_handle_clear(char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    cJSON *act = cJSON_CreateObject();
    cJSON_AddStringToObject(act, "type", "clear_assignments");
    char msg[512] = {0};
    bool ok = false;
    (void)dt_exec_local_action(act, &ok, msg, sizeof(msg));
    cJSON_Delete(act);

    dt_utf8_copy_safe(out_title, title_cap, "清空作业");
    snprintf(out_md, md_cap, "**清空作业**\n\n%s", msg);
}

static void dt_handle_student(const char *rest, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    if (!rest || !rest[0]) {
        dt_utf8_copy_safe(out_title, title_cap, "学生列表");
        char *sjson = yami_local_export_students_json();
        if (!sjson) {
            dt_utf8_copy_safe(out_md, md_cap, "暂无学生档案数据。");
            return;
        }
        cJSON *root = cJSON_Parse(sjson);
        free(sjson);
        if (!root) {
            dt_utf8_copy_safe(out_md, md_cap, "学生档案解析失败。");
            return;
        }
        size_t pos = 0U;
        out_md[0] = '\0';
        int n = snprintf(out_md, md_cap, "**家庭学生列表**\n");
        if (n > 0) pos = ((size_t)n < md_cap) ? (size_t)n : (md_cap - 1U);

        const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "students");
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, arr) {
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(item, "name");
            const cJSON *gr = cJSON_GetObjectItemCaseSensitive(item, "grade");
            const cJSON *act = cJSON_GetObjectItemCaseSensitive(item, "is_active");
            const char *name_s = (cJSON_IsString(nm) && nm->valuestring) ? nm->valuestring : "学生";
            int grade_v = cJSON_IsNumber(gr) ? gr->valueint : 0;
            bool is_act = cJSON_IsBool(act) && cJSON_IsTrue(act);
            if (pos + 64U < md_cap) {
                int w = snprintf(out_md + pos, md_cap - pos, "\n- %s（%d年级）%s",
                                 name_s, grade_v, is_act ? " **[当前]**" : "");
                if (w > 0) {
                    size_t avail = md_cap - 1U - pos;
                    pos += ((size_t)w > avail) ? avail : (size_t)w;
                }
            }
        }
        cJSON_Delete(root);
        if (pos + 80U < md_cap) {
            snprintf(out_md + pos, md_cap - pos, "\n\n> 发送 `/student <姓名>` 或 `/student next` 可切换当前学生。");
        }
        return;
    }

    cJSON *act = cJSON_CreateObject();
    cJSON_AddStringToObject(act, "type", "switch_student");
    cJSON_AddStringToObject(act, "student_name", rest);
    char msg[512] = {0};
    bool ok = false;
    (void)dt_exec_local_action(act, &ok, msg, sizeof(msg));
    cJSON_Delete(act);

    dt_utf8_copy_safe(out_title, title_cap, ok ? "切换学生" : "未找到学生");
    snprintf(out_md, md_cap, "**%s**\n\n%s", ok ? "学生切换成功" : "学生切换失败", msg);
}

static void dt_handle_dict(const char *rest, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    if (!rest || !rest[0]) {
        dt_utf8_copy_safe(out_title, title_cap, "格式提示");
        dt_utf8_copy_safe(out_md, md_cap, "请提供听写词表，例如：`/dict 苹果 香蕉` 或 `/dict 四年级英语3单元`");
        return;
    }

    size_t rlen = strlen(rest);
    char *norm = (char *)dt_cmd_alloc(rlen + 1U);
    if (!norm) {
        dt_utf8_copy_safe(out_title, title_cap, "内存不足");
        dt_utf8_copy_safe(out_md, md_cap, "内存不足，无法创建听写任务。");
        return;
    }

    size_t wi = 0U;
    for (size_t i = 0U; i < rlen; ) {
        size_t adv = 0U;
        if (dt_is_ws_at(rest + i, &adv)) {
            norm[wi++] = ' ';
            i += adv;
        } else {
            size_t slen = dt_utf8_seq_len((unsigned char)rest[i]);
            for (size_t k = 0U; k < slen && i < rlen; k++) {
                norm[wi++] = rest[i++];
            }
        }
    }
    norm[wi] = '\0';

    cJSON *act = cJSON_CreateObject();
    cJSON_AddStringToObject(act, "type", "start_dictation");
    cJSON_AddStringToObject(act, "utterance", norm);
    free(norm);

    char msg[512] = {0};
    bool ok = false;
    (void)dt_exec_local_action(act, &ok, msg, sizeof(msg));
    cJSON_Delete(act);

    dt_utf8_copy_safe(out_title, title_cap, ok ? "听写任务" : "听写创建失败");
    snprintf(out_md, md_cap, "**%s**\n\n%s", ok ? "已启动本地听写" : "未能启动听写", msg);
}

static void dt_handle_remind(const char *rest, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    char spec[32] = {0};
    const char *label = "";
    dt_split_first_token(rest, spec, sizeof(spec), &label);
    if (!spec[0] || !label || !label[0]) {
        dt_utf8_copy_safe(out_title, title_cap, "格式提示");
        dt_utf8_copy_safe(out_md, md_cap,
                          "请提供时间与提醒内容，例如：\n- `/remind 30 喝水`\n- `/remind 17:10 练琴`");
        return;
    }

    cJSON *act = cJSON_CreateObject();
    int mins = 0;
    char hhmm[8] = {0};
    if (dt_parse_positive_int(spec, &mins)) {
        if (mins > 720) {
            cJSON_Delete(act);
            dt_utf8_copy_safe(out_title, title_cap, "参数提示");
            dt_utf8_copy_safe(out_md, md_cap, "倒计时分钟数需在 `1 ~ 720` 之间。");
            return;
        }
        cJSON_AddStringToObject(act, "type", "schedule_reminder");
        cJSON_AddNumberToObject(act, "minutes_from_now", mins);
        cJSON_AddStringToObject(act, "label", label);
    } else if (dt_parse_hhmm(spec, hhmm, sizeof(hhmm))) {
        cJSON_AddStringToObject(act, "type", "create_routine");
        cJSON_AddStringToObject(act, "title", label);
        cJSON_AddStringToObject(act, "time_hhmm", hhmm);
        cJSON_AddNumberToObject(act, "days_mask", 0x7F);
    } else {
        cJSON_Delete(act);
        dt_utf8_copy_safe(out_title, title_cap, "格式提示");
        dt_utf8_copy_safe(out_md, md_cap, "时间格式无效，请使用分钟数（如 `30`）或 `HH:MM`（如 `17:10`）。");
        return;
    }

    char msg[512] = {0};
    bool ok = false;
    (void)dt_exec_local_action(act, &ok, msg, sizeof(msg));
    cJSON_Delete(act);

    dt_utf8_copy_safe(out_title, title_cap, ok ? "设置提醒" : "提醒设置失败");
    snprintf(out_md, md_cap, "**%s**\n\n%s", ok ? "已设置提醒" : "未能设置提醒", msg);
}

static void dt_handle_pomo(const char *rest, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    int minutes = 25;
    int task_idx = 0;
    char subj[48] = {0};

    if (rest && rest[0]) {
        char arg1[48] = {0};
        const char *rem = "";
        dt_split_first_token(rest, arg1, sizeof(arg1), &rem);
        if (!dt_parse_positive_int(arg1, &minutes)) {
            dt_utf8_copy_safe(out_title, title_cap, "格式提示");
            dt_utf8_copy_safe(out_md, md_cap, "格式：`/pomo [分钟(1-60)] [作业编号]`，例如：`/pomo 20 1`");
            return;
        }
        if (minutes > 60) {
            minutes = 60;
        }
        if (rem && rem[0]) {
            char arg2[48] = {0};
            const char *unused = "";
            dt_split_first_token(rem, arg2, sizeof(arg2), &unused);
            if (!dt_parse_positive_int(arg2, &task_idx)) {
                dt_utf8_copy_safe(subj, sizeof(subj), arg2);
            }
        }
    }

    cJSON *act = cJSON_CreateObject();
    cJSON_AddStringToObject(act, "type", "start_assignment_pomodoro");
    cJSON_AddNumberToObject(act, "minutes", minutes);
    if (task_idx >= 1) {
        cJSON_AddNumberToObject(act, "index", task_idx);
    } else if (subj[0]) {
        cJSON_AddStringToObject(act, "subject", subj);
    }

    char msg[512] = {0};
    bool ok = false;
    (void)dt_exec_local_action(act, &ok, msg, sizeof(msg));
    cJSON_Delete(act);

    dt_utf8_copy_safe(out_title, title_cap, "专注番茄钟");
    snprintf(out_md, md_cap, "**专注番茄钟**\n\n%s", msg);
}

static void dt_handle_say(
    const char *rest,
    char *out_title,
    size_t title_cap,
    char *out_md,
    size_t md_cap,
    char *out_say_text,
    size_t say_cap
)
{
    if (!rest || !rest[0]) {
        dt_utf8_copy_safe(out_title, title_cap, "格式提示");
        dt_utf8_copy_safe(out_md, md_cap, "请提供要让芽米播报的文字，例如：`/say 记得写作业`");
        return;
    }

    size_t chars = dt_utf8_char_count(rest);
    if (chars > YAMI_DT_SAY_MAX_CHARS) {
        dt_utf8_copy_safe(out_title, title_cap, "字数超限");
        snprintf(out_md, md_cap, "播报内容不能超过 %u 字（当前 %zu 字），请精简后再试。",
                 (unsigned)YAMI_DT_SAY_MAX_CHARS, chars);
        return;
    }

    dt_utf8_copy_safe(out_say_text, say_cap, rest);
    dt_utf8_copy_safe(out_title, title_cap, "语音传话");
    snprintf(out_md, md_cap, "**语音传话**\n\n正在通过设备扬声器播报：\n\n> %s", rest);
}

static void dt_handle_desk(
    const yami_config_t *cfg,
    const char *lan_ip,
    char *out_title,
    size_t title_cap,
    char *out_md,
    size_t md_cap,
    bool *out_wants_desk
)
{
    if (!cfg || !cfg->desk_chk_ok) {
        if (out_wants_desk) *out_wants_desk = false;
        dt_utf8_copy_safe(out_title, title_cap, "未开启书桌抓拍授权");
        char url_hint[160];
        if (lan_ip && lan_ip[0]) {
            snprintf(url_hint, sizeof(url_hint), "`http://%.48s` 或 `http://yami-device.local`", lan_ip);
        } else {
            snprintf(url_hint, sizeof(url_hint), "`http://yami-device.local`");
        }
        snprintf(
            out_md, md_cap,
            "**未开启书桌抓拍授权**\n\n"
            "当前未开启远程书桌抓拍（`desk_chk_ok`）。如需使用 `/desk`，请访问设备管理页 %s 开启后再试。",
            url_hint
        );
        return;
    }

    if (out_wants_desk) *out_wants_desk = true;
    dt_utf8_copy_safe(out_title, title_cap, "书桌现场抓拍");
    dt_utf8_copy_safe(out_md, md_cap, "已完成书桌现场抓拍。");
}

static void dt_handle_id(const char *sender_id, char *out_title, size_t title_cap, char *out_md, size_t md_cap)
{
    dt_utf8_copy_safe(out_title, title_cap, "发送者 ID");
    if (sender_id && sender_id[0]) {
        snprintf(
            out_md, md_cap,
            "**您的钉钉发送者 ID**\n\n"
            "- ID：`%s`\n\n"
            "> 可将该 ID 填入设备管理页的「守护家长白名单（`dt_guardian_ids`）」，多个 ID 用英文逗号分隔。",
            sender_id
        );
    } else {
        dt_utf8_copy_safe(out_md, md_cap, "暂未获取到当前发送者的钉钉 ID。");
    }
}

bool yami_dingtalk_try_slash_cmd(
    const yami_config_t *cfg,
    const char *raw_text,
    const char *sender_id,
    const char *lan_ip,
    char *out_title,
    size_t title_cap,
    char *out_md,
    size_t md_cap,
    bool *out_wants_desk,
    char *out_say_text,
    size_t say_cap
)
{
    if (out_title && title_cap > 0U) out_title[0] = '\0';
    if (out_md && md_cap > 0U) out_md[0] = '\0';
    if (out_wants_desk) *out_wants_desk = false;
    if (out_say_text && say_cap > 0U) out_say_text[0] = '\0';

    if (!raw_text || !raw_text[0]) {
        return false;
    }

    size_t start = 0U;
    size_t end = 0U;
    dt_trim_bounds(raw_text, &start, &end);
    if (end <= start || raw_text[start] != '/') {
        return false;
    }

    size_t tlen = end - start;
    char *trimmed = (char *)dt_cmd_alloc(tlen + 1U);
    if (!trimmed) {
        dt_utf8_copy_safe(out_title, title_cap, "系统提示");
        dt_utf8_copy_safe(out_md, md_cap, "内存不足，请稍后重试。");
        return true;
    }
    memcpy(trimmed, raw_text + start, tlen);
    trimmed[tlen] = '\0';

    char cmd[32] = {0};
    const char *rest = "";
    dt_split_first_token(trimmed, cmd, sizeof(cmd), &rest);

    if (strcasecmp(cmd, "/help") == 0) {
        dt_handle_help(lan_ip, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/status") == 0) {
        dt_handle_status(cfg, lan_ip, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/tasks") == 0 || strcasecmp(cmd, "/list") == 0) {
        dt_handle_tasks(out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/add") == 0) {
        dt_handle_add(rest, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/done") == 0) {
        dt_handle_done(rest, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/clear") == 0) {
        dt_handle_clear(out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/student") == 0) {
        dt_handle_student(rest, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/dict") == 0 || strcasecmp(cmd, "/dictation") == 0) {
        dt_handle_dict(rest, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/remind") == 0) {
        dt_handle_remind(rest, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/pomo") == 0) {
        dt_handle_pomo(rest, out_title, title_cap, out_md, md_cap);
    } else if (strcasecmp(cmd, "/say") == 0) {
        dt_handle_say(rest, out_title, title_cap, out_md, md_cap, out_say_text, say_cap);
    } else if (strcasecmp(cmd, "/desk") == 0) {
        dt_handle_desk(cfg, lan_ip, out_title, title_cap, out_md, md_cap, out_wants_desk);
    } else if (strcasecmp(cmd, "/id") == 0) {
        dt_handle_id(sender_id, out_title, title_cap, out_md, md_cap);
    } else {
        /* Strictly intercept unknown / commands (including any /pet attempt) so LLM is never called */
        dt_utf8_copy_safe(out_title, title_cap, "未识别指令");
        dt_utf8_copy_safe(out_md, md_cap, "未识别的命令，请发送 /help 查看支持的指令");
    }

    free(trimmed);
    return true;
}
