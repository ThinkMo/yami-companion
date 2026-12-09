// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "yami_local_engine.h"
#include "yami_storage.h"

static void make_temp_dir(char *buf, size_t cap)
{
    snprintf(buf, cap, "/tmp/yami_local_test_XXXXXX");
    char *dir = mkdtemp(buf);
    assert(dir != NULL);
}

static void cleanup_dir(const char *dir)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/state.json", dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/state.json.tmp", dir);
    unlink(p);
    rmdir(dir);
}

static bool has_valid_utf8(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p < 0x80) {
            p++;
        } else if ((*p & 0xE0) == 0xC0) {
            if ((p[1] & 0xC0) != 0x80) return false;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
            p += 3;
        } else if ((*p & 0xF8) == 0xF0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return false;
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static void test_corrupt_json_fallback(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);

    const char *corrupt = "{\"schema_version\":1,\"students\":[{\"name\":\"broken";
    assert(yami_storage_write_atomic("state.json", corrupt, strlen(corrupt)) == ESP_OK);

    yami_local_host_set_time(1765161600LL); /* 2025-12-08 02:40:00 UTC */
    assert(yami_local_init("state.json") == ESP_OK);

    int slot = -1;
    char name[32] = {0};
    int pending = -1;
    assert(yami_local_get_active_student(&slot, name, sizeof(name), &pending));
    assert(slot == 0);
    assert(strcmp(name, "小禾") == 0);
    assert(pending == 0);

    char *students_json = yami_local_export_students_json();
    assert(students_json != NULL);
    cJSON *st_root = cJSON_Parse(students_json);
    assert(st_root != NULL);
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(st_root, "students");
    assert(cJSON_IsArray(arr) && cJSON_GetArraySize(arr) == 2);
    cJSON *s1 = cJSON_GetArrayItem(arr, 1);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(s1, "name")->valuestring, "乐乐") == 0);
    cJSON_Delete(st_root);
    free(students_json);

    char *pet_json = yami_local_export_pet_json(0);
    assert(pet_json != NULL);
    cJSON *p_root = cJSON_Parse(pet_json);
    assert(p_root != NULL);
    assert(cJSON_GetObjectItemCaseSensitive(p_root, "coins")->valueint == 45);
    assert(cJSON_GetObjectItemCaseSensitive(p_root, "hunger")->valueint == 88);
    assert(cJSON_GetObjectItemCaseSensitive(p_root, "happiness")->valueint == 92);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(p_root, "breed")->valuestring, "nebula_dragon") == 0);
    cJSON_Delete(p_root);
    free(pet_json);

    cleanup_dir(dir);
}

static void test_assignments_dedup_revise_cap30_and_allow_writes(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    char reply[512] = {0};

    /* Add assignment & test normalized dedup: "P44 1-5题" vs "p44 1–5 题" */
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"P44 1-5题\",\"page_ref\":\"P44\"}",
        "dingtalk", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"p44 1–5 题\"}",
        "dingtalk", true, reply, sizeof(reply)));

    char *asg_json = yami_local_export_assignments_json(0);
    assert(asg_json != NULL);
    cJSON *root = cJSON_Parse(asg_json);
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "assignments");
    assert(cJSON_GetArraySize(arr) == 1);
    cJSON_Delete(root);
    free(asg_json);

    /* Non-duplicate math assignment with different range must be added */
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"P44 1-6题\",\"page_ref\":\"P44\"}",
        "dingtalk", true, reply, sizeof(reply)));

    /* revise_assignment updates latest same-day subject instead of duplicating */
    assert(yami_local_execute_action(
        "{\"type\":\"revise_assignment\",\"subject\":\"数学\",\"content\":\"P44 1-4题（第5题不做）\",\"page_ref\":\"P44\"}",
        "dingtalk", true, reply, sizeof(reply)));

    asg_json = yami_local_export_assignments_json(0);
    root = cJSON_Parse(asg_json);
    arr = cJSON_GetObjectItemCaseSensitive(root, "assignments");
    assert(cJSON_GetArraySize(arr) == 2);
    cJSON *revised = cJSON_GetArrayItem(arr, 1);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(revised, "content")->valuestring, "P44 1-4题（第5题不做）") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(revised, "version")->valueint == 2);
    const char *first_id = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(arr, 0), "id")->valuestring;
    char first_id_copy[64];
    snprintf(first_id_copy, sizeof(first_id_copy), "%s", first_id);
    cJSON_Delete(root);
    free(asg_json);

    /* allow_writes=false rejects write actions cleanly while allowing reads */
    assert(!yami_local_execute_action(
        "{\"type\":\"mark_assignment_completed\",\"subject\":\"数学\"}",
        "voice", false, reply, sizeof(reply)));
    assert(!yami_local_execute_action(
        "{\"type\":\"feed_pet\",\"food\":\"能量星果\"}",
        "voice", false, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"get_today_assignments\"}",
        "voice", false, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"get_pet_status\"}",
        "voice", false, reply, sizeof(reply)));

    /* Verify coins & assignment unchanged after rejected writes */
    char *pet_json = yami_local_export_pet_json(0);
    cJSON *pj = cJSON_Parse(pet_json);
    assert(cJSON_GetObjectItemCaseSensitive(pj, "coins")->valueint == 45);
    cJSON_Delete(pj);
    free(pet_json);

    /* Mark first assignment completed -> +20 coins */
    char done_cmd[128];
    snprintf(done_cmd, sizeof(done_cmd), "{\"type\":\"mark_assignment_completed\",\"assignment_id\":\"%s\"}", first_id_copy);
    assert(yami_local_execute_action(done_cmd, "voice", true, reply, sizeof(reply)));

    pet_json = yami_local_export_pet_json(0);
    pj = cJSON_Parse(pet_json);
    assert(cJSON_GetObjectItemCaseSensitive(pj, "coins")->valueint == 65);
    cJSON_Delete(pj);
    free(pet_json);

    /* Add assignments up to 30, mark item #2 completed too, then add 31st -> evicts oldest completed (first_id_copy) */
    for (int i = 3; i <= 30; i++) {
        char add_cmd[160];
        snprintf(add_cmd, sizeof(add_cmd),
                 "{\"type\":\"add_assignment\",\"subject\":\"语文\",\"content\":\"抄写第%d课生字\"}", i);
        assert(yami_local_execute_action(add_cmd, "web", true, reply, sizeof(reply)));
    }
    asg_json = yami_local_export_assignments_json(0);
    root = cJSON_Parse(asg_json);
    arr = cJSON_GetObjectItemCaseSensitive(root, "assignments");
    assert(cJSON_GetArraySize(arr) == 30);
    const char *second_id = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(arr, 1), "id")->valuestring;
    char second_id_copy[64];
    snprintf(second_id_copy, sizeof(second_id_copy), "%s", second_id);
    cJSON_Delete(root);
    free(asg_json);

    snprintf(done_cmd, sizeof(done_cmd), "{\"type\":\"mark_assignment_completed\",\"assignment_id\":\"%s\"}", second_id_copy);
    assert(yami_local_execute_action(done_cmd, "web", true, reply, sizeof(reply)));

    /* Adding 31st must evict oldest completed (first_id_copy), keeping second_id_copy and pending items */
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"英语\",\"content\":\"朗读第31页\"}",
        "web", true, reply, sizeof(reply)));

    asg_json = yami_local_export_assignments_json(0);
    root = cJSON_Parse(asg_json);
    arr = cJSON_GetObjectItemCaseSensitive(root, "assignments");
    assert(cJSON_GetArraySize(arr) == 30);
    bool found_first = false;
    bool found_second = false;
    for (int i = 0; i < cJSON_GetArraySize(arr); i++) {
        const char *id = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(arr, i), "id")->valuestring;
        if (strcmp(id, first_id_copy) == 0) found_first = true;
        if (strcmp(id, second_id_copy) == 0) found_second = true;
    }
    assert(!found_first);
    assert(found_second);
    cJSON_Delete(root);
    free(asg_json);

    /* Persistence reload */
    assert(yami_local_init("state.json") == ESP_OK);
    asg_json = yami_local_export_assignments_json(0);
    root = cJSON_Parse(asg_json);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(root, "assignments")) == 30);
    cJSON_Delete(root);
    free(asg_json);

    cleanup_dir(dir);
}

static void test_dictation_fsm(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    char reply[512] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"start_dictation\",\"title\":\"第3课组词\",\"subject\":\"语文\",\"words\":[\"均匀\",\"重叠\",\"空隙\"]}",
        "voice", true, reply, sizeof(reply)));

    char *dj = yami_local_export_dictations_json(0);
    cJSON *root = cJSON_Parse(dj);
    cJSON *act = cJSON_GetObjectItemCaseSensitive(root, "active");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(act, "status")->valuestring, "in_progress") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(act, "current_index")->valueint == 0);
    assert(cJSON_GetObjectItemCaseSensitive(act, "word_count")->valueint == 3);
    cJSON_Delete(root);
    free(dj);

    /* next -> idx 1 */
    assert(yami_local_execute_action(
        "{\"type\":\"control_dictation\",\"command\":\"next\"}",
        "voice", true, reply, sizeof(reply)));
    /* repeat -> stays at idx 1, repeat_count=1 */
    assert(yami_local_execute_action(
        "{\"type\":\"control_dictation\",\"command\":\"repeat\"}",
        "voice", true, reply, sizeof(reply)));

    dj = yami_local_export_dictations_json(0);
    root = cJSON_Parse(dj);
    act = cJSON_GetObjectItemCaseSensitive(root, "active");
    assert(cJSON_GetObjectItemCaseSensitive(act, "current_index")->valueint == 1);
    cJSON *words = cJSON_GetObjectItemCaseSensitive(act, "words");
    assert(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(words, 1), "repeat_count")->valueint == 1);
    cJSON_Delete(root);
    free(dj);

    /* skip -> marks word 1 skipped, moves to idx 2 */
    assert(yami_local_execute_action(
        "{\"type\":\"control_dictation\",\"command\":\"skip\"}",
        "voice", true, reply, sizeof(reply)));
    /* next -> idx 2 was last, transitions to self_check */
    assert(yami_local_execute_action(
        "{\"type\":\"control_dictation\",\"command\":\"next\"}",
        "voice", true, reply, sizeof(reply)));

    dj = yami_local_export_dictations_json(0);
    root = cJSON_Parse(dj);
    act = cJSON_GetObjectItemCaseSensitive(root, "active");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(act, "status")->valuestring, "self_check") == 0);
    words = cJSON_GetObjectItemCaseSensitive(act, "words");
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(words, 1), "skipped")));
    cJSON_Delete(root);
    free(dj);

    /* complete -> grants +20 coins (45 -> 65) */
    assert(yami_local_execute_action(
        "{\"type\":\"control_dictation\",\"command\":\"complete\"}",
        "voice", true, reply, sizeof(reply)));

    char *pj_str = yami_local_export_pet_json(0);
    cJSON *pj = cJSON_Parse(pj_str);
    assert(cJSON_GetObjectItemCaseSensitive(pj, "coins")->valueint == 65);
    cJSON_Delete(pj);
    free(pj_str);

    /* Repeating complete must NOT grant duplicate coins */
    assert(yami_local_execute_action(
        "{\"type\":\"control_dictation\",\"command\":\"complete\"}",
        "voice", true, reply, sizeof(reply)));
    pj_str = yami_local_export_pet_json(0);
    pj = cJSON_Parse(pj_str);
    assert(cJSON_GetObjectItemCaseSensitive(pj, "coins")->valueint == 65);
    cJSON_Delete(pj);
    free(pj_str);

    cleanup_dir(dir);
}

static void test_routines_scheduling(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);

    /* 2025-12-09 09:09:00 UTC = 2025-12-09 17:09:00 UTC+8 (Tuesday, iso_weekday=2) */
    const int64_t tue_1709 = 1765271340LL;
    const int64_t tue_1710_05 = tue_1709 + 65;
    const int64_t tue_1710_35 = tue_1709 + 95;
    const int64_t sat_1710_05 = tue_1710_05 + 4 * 86400LL; /* Saturday */
    const int64_t mon_1710_05 = tue_1710_05 + 6 * 86400LL; /* Monday */

    yami_local_host_set_time(tue_1709);
    assert(yami_local_init("state.json") == ESP_OK);

    char reply[512] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"create_routine\",\"title\":\"练琴时间\",\"time_hhmm\":\"17:10\",\"days_of_week\":[1,2,3,4,5]}",
        "dingtalk", true, reply, sizeof(reply)));

    char title[128] = {0};
    char rid[64] = {0};

    assert(yami_local_check_due_routines(tue_1709, title, sizeof(title), rid, sizeof(rid)) == 0);
    assert(yami_local_check_due_routines(tue_1710_05, title, sizeof(title), rid, sizeof(rid)) == 1);
    assert(strstr(title, "练琴时间") != NULL);
    assert(rid[0] != '\0');

    /* Same minute must NOT double-ring */
    assert(yami_local_check_due_routines(tue_1710_35, title, sizeof(title), rid, sizeof(rid)) == 0);
    /* Saturday not in days_mask [1..5] */
    assert(yami_local_check_due_routines(sat_1710_05, title, sizeof(title), rid, sizeof(rid)) == 0);
    /* Monday IS in days_mask [1..5] and new day */
    assert(yami_local_check_due_routines(mon_1710_05, title, sizeof(title), rid, sizeof(rid)) == 1);

    /* One-shot schedule_reminder */
    yami_local_host_set_time(tue_1709);
    assert(yami_local_execute_action(
        "{\"type\":\"schedule_reminder\",\"minutes_from_now\":30,\"label\":\"喝水休息\"}",
        "dingtalk", true, reply, sizeof(reply)));
    assert(yami_local_check_due_routines(tue_1709 + 30 * 60, title, sizeof(title), rid, sizeof(rid)) == 1);
    assert(strstr(title, "喝水休息") != NULL);
    /* One-shot does not fire next week */
    assert(yami_local_check_due_routines(tue_1709 + 30 * 60 + 7 * 86400LL, title, sizeof(title), rid, sizeof(rid)) == 0);

    cleanup_dir(dir);
}

static void test_memory_fifo_and_utf8_cap(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    char reply[512] = {0};
    for (int i = 1; i <= 25; i++) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
                 "{\"type\":\"add_memory\",\"summary\":\"第%02d条学习记忆摘要：喜欢先写数学计算题再背诵英语课文，保持专注习惯非常棒继续加油保持专注！\"}",
                 i);
        assert(yami_local_execute_action(cmd, "voice", true, reply, sizeof(reply)));
    }

    char *ctx = yami_local_build_llm_context_json();
    assert(ctx != NULL);
    cJSON *root = cJSON_Parse(ctx);
    assert(root != NULL);
    cJSON *mems = cJSON_GetObjectItemCaseSensitive(root, "memories");
    assert(cJSON_IsArray(mems));
    assert(cJSON_GetArraySize(mems) == 20);
    for (int i = 0; i < 20; i++) {
        const char *m = cJSON_GetArrayItem(mems, i)->valuestring;
        assert(strlen(m) <= 80);
        assert(has_valid_utf8(m));
        char expected_prefix[16];
        snprintf(expected_prefix, sizeof(expected_prefix), "第%02d条", i + 6);
        assert(strncmp(m, expected_prefix, strlen(expected_prefix)) == 0);
    }
    cJSON_Delete(root);
    free(ctx);

    cleanup_dir(dir);
}

static void test_migration_roundtrip_and_ui_spy(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);
    yami_local_host_reset_ui_spy();

    char reply[512] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"adopt_pet\",\"breed\":\"sakura_fox\",\"nickname\":\"桃桃\"}",
        "web", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"英语\",\"content\":\"背诵Unit 4对话\"}",
        "dingtalk", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"add_memory\",\"summary\":\"喜欢先做数学再背英语\"}",
        "voice", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"create_routine\",\"title\":\"睡前阅读\",\"time_hhmm\":\"20:30\",\"days_of_week\":[1,2,3,4,5,6,7]}",
        "web", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"start_dictation\",\"title\":\"Unit 4 单词\",\"subject\":\"英语\",\"words\":[\"library\",\"playground\"]}",
        "voice", true, reply, sizeof(reply)));

    /* Sync UI & verify spy */
    yami_local_sync_to_ui(NULL);
    const yami_local_ui_spy_t *spy = yami_local_host_get_ui_spy();
    assert(spy->student_names_calls > 0);
    assert(strcmp(spy->name0, "小禾") == 0);
    assert(strcmp(spy->name1, "乐乐") == 0);
    assert(spy->pet_calls > 0);
    assert(spy->breed_id == 8);
    assert(strcmp(spy->pet_name, "桃桃") == 0);
    assert(spy->tasks_calls > 0);
    assert(spy->pending_count == 2); /* 1 assignment + 1 active dictation */

    /* Non-whitelisted dictation subject ("拼音") falls back to font-safe "语文 · 语音听写" */
    assert(yami_local_execute_action(
        "{\"type\":\"start_dictation\",\"title\":\"拼音练习\",\"subject\":\"拼音\",\"words\":[\"b\",\"p\"]}",
        "voice", true, reply, sizeof(reply)));
    yami_local_sync_to_ui(NULL);
    assert(strcmp(spy->task_titles[0], "语文 · 语音听写") == 0);
    assert(yami_local_execute_action(
        "{\"type\":\"start_dictation\",\"title\":\"Unit 4 单词\",\"subject\":\"英语\",\"words\":[\"library\",\"playground\"]}",
        "voice", true, reply, sizeof(reply)));
    yami_local_sync_to_ui(NULL);

    /* Pomodoro spy check */
    assert(yami_local_execute_action(
        "{\"type\":\"start_assignment_pomodoro\",\"subject\":\"英语\",\"minutes\":20}",
        "voice", true, reply, sizeof(reply)));
    assert(spy->pomodoro_calls == 1);
    assert(spy->pomo_minutes == 20);

    /* Export migration v1 */
    char *bundle = yami_local_export_migration_v1();
    assert(bundle != NULL);
    assert(strstr(bundle, "api_key") == NULL);
    assert(strstr(bundle, "secret") == NULL);
    assert(strstr(bundle, "client_secret") == NULL);
    assert(strstr(bundle, "web_pin") == NULL);

    cJSON *broot = cJSON_Parse(bundle);
    assert(broot != NULL);
    assert(cJSON_GetObjectItemCaseSensitive(broot, "schema_version")->valueint == 1);
    assert(cJSON_GetObjectItemCaseSensitive(broot, "bundle_id")->valuestring[0] != '\0');
    cJSON *pets = cJSON_GetObjectItemCaseSensitive(broot, "pets");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(pets, 0), "breed")->valuestring, "sakura_fox") == 0);
    cJSON_Delete(broot);

    /* Reset clean state & import bundle */
    char dir2[128];
    make_temp_dir(dir2, sizeof(dir2));
    assert(yami_storage_init(dir2) == ESP_OK);
    assert(yami_local_init("state.json") == ESP_OK);
    assert(yami_local_import_migration_v1(bundle) == ESP_OK);
    free(bundle);

    char *p2 = yami_local_export_pet_json(0);
    cJSON *pj2 = cJSON_Parse(p2);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(pj2, "breed")->valuestring, "sakura_fox") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(pj2, "pet_name")->valuestring, "桃桃") == 0);
    cJSON_Delete(pj2);
    free(p2);

    char *r2 = yami_local_export_routines_json();
    cJSON *rj2 = cJSON_Parse(r2);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(rj2, "routines")) == 1);
    cJSON_Delete(rj2);
    free(r2);

    char *d2 = yami_local_export_dictations_json(0);
    cJSON *dj2 = cJSON_Parse(d2);
    cJSON *dact = cJSON_GetObjectItemCaseSensitive(dj2, "active");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(dact, "title")->valuestring, "Unit 4 单词") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(dact, "word_count")->valueint == 2);
    cJSON_Delete(dj2);
    free(d2);

    /* Hardware callbacks & exports */
    yami_local_on_hardware_student_switch(1);
    int cur_slot = -1;
    assert(yami_local_get_active_student(&cur_slot, NULL, 0, NULL));
    assert(cur_slot == 1);
    yami_local_on_hardware_student_switch(0);

    /* Hardware task complete grants +20 coins & calls app_hello_report_task_completion spy */
    char *asg_exp = yami_local_export_assignments_json(0);
    cJSON *asg_root = cJSON_Parse(asg_exp);
    const char *hw_aid = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(asg_root, "assignments"), 0), "id")->valuestring;
    char hw_aid_buf[64];
    snprintf(hw_aid_buf, sizeof(hw_aid_buf), "%s", hw_aid);
    cJSON_Delete(asg_root);
    free(asg_exp);

    int gained = 0;
    assert(yami_local_on_hardware_task_complete(hw_aid_buf, &gained));
    assert(gained == 20);
    assert(spy->report_completion_calls == 1);
    assert(spy->completed_ok);
    assert(spy->completed_coins == 20);

    yami_local_on_hardware_pet_feed(0);
    char *md = yami_local_export_tasks_markdown();
    assert(md != NULL && strstr(md, "英语") != NULL);
    free(md);
    char *psum = yami_local_export_pet_summary();
    assert(psum != NULL && strstr(psum, "桃桃") != NULL);
    free(psum);
    char *stat = yami_local_export_status_json();
    assert(stat != NULL);
    free(stat);

    cleanup_dir(dir);
    cleanup_dir(dir2);
}

static void test_pre_sntp_clock_and_sync_jump(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);

    /* Simulate ESP32 boot before SNTP sync (uptime = 120s -> 1970-01-01 08:02 UTC+8) */
    yami_local_host_set_time(120LL);
    assert(yami_local_init("state.json") == ESP_OK);

    char *pj0 = yami_local_export_pet_json(0);
    cJSON *p0 = cJSON_Parse(pj0);
    assert(!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p0, "is_runaway")));
    assert(cJSON_GetObjectItemCaseSensitive(p0, "hunger")->valueint == 88);
    assert(cJSON_GetObjectItemCaseSensitive(p0, "happiness")->valueint == 92);
    cJSON_Delete(p0);
    free(pj0);

    /* Tick decay before SNTP must be ignored */
    yami_local_tick_pet_decay(120LL);

    /* Routine matching before SNTP must be skipped even if local hh:mm happens to be 08:02 */
    char reply[512] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"create_routine\",\"title\":\"早读\",\"time_hhmm\":\"08:02\",\"days_of_week\":[1,2,3,4,5,6,7]}",
        "web", true, reply, sizeof(reply)));
    char rtitle[64] = {0}, rid[64] = {0};
    assert(yami_local_check_due_routines(120LL, rtitle, sizeof(rtitle), rid, sizeof(rid)) == 0);

    /* Feed & complete task pre-SNTP must not store 1970 dates or trigger runaway on sync */
    assert(yami_local_execute_action(
        "{\"type\":\"feed_pet\",\"food\":\"能量星果\"}",
        "voice", true, reply, sizeof(reply)));
    yami_local_on_hardware_pet_feed(0);
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"口算练习\"}",
        "web", true, reply, sizeof(reply)));
    char *asg_s = yami_local_export_assignments_json(0);
    cJSON *asg_r = cJSON_Parse(asg_s);
    cJSON *asg0 = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(asg_r, "assignments"), 0);
    const char *dymd = cJSON_GetObjectItemCaseSensitive(asg0, "date_ymd")->valuestring;
    assert(strncmp(dymd, "1970-", 5) != 0);
    char aid_copy[64];
    snprintf(aid_copy, sizeof(aid_copy), "%s", cJSON_GetObjectItemCaseSensitive(asg0, "id")->valuestring);
    cJSON_Delete(asg_r);
    free(asg_s);

    int hw_coins = 0;
    assert(yami_local_on_hardware_task_complete(aid_copy, &hw_coins));
    assert(hw_coins == 20);

    /* SNTP jumps from 120s to 1765000000LL -> must re-anchor cleanly with NO false runaway */
    yami_local_host_set_time(1765000000LL);
    yami_local_tick_pet_decay(1765000000LL);

    char *pj1 = yami_local_export_pet_json(0);
    cJSON *p1 = cJSON_Parse(pj1);
    assert(!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p1, "is_runaway")));
    assert(cJSON_GetObjectItemCaseSensitive(p1, "hunger")->valueint == 100);
    assert(cJSON_GetObjectItemCaseSensitive(p1, "happiness")->valueint == 100);
    assert(cJSON_GetObjectItemCaseSensitive(p1, "action_state")->valueint != 3);
    cJSON_Delete(p1);
    free(pj1);

    /* 1h later still healthy */
    yami_local_tick_pet_decay(1765003600LL);
    char *pj2 = yami_local_export_pet_json(0);
    cJSON *p2 = cJSON_Parse(pj2);
    assert(!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p2, "is_runaway")));
    cJSON_Delete(p2);
    free(pj2);

    cleanup_dir(dir);
}

static void test_migration_uuid_36_utf8_pomo_and_large_json(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);
    yami_local_host_reset_ui_spy();

    const char *uuid_bundle =
        "{"
        "\"schema_version\":1,"
        "\"bundle_id\":\"bnd_uuid_test\","
        "\"students\":[{\"id\":\"550e8400-e29b-41d4-a716-446655440000\",\"name\":\"小禾\",\"grade\":4,\"textbook_version\":\"人教版\"}],"
        "\"pets\":[{\"student_id\":\"550e8400-e29b-41d4-a716-446655440000\",\"species\":\"tech\",\"breed\":\"sakura_fox\",\"pet_name\":\"桃桃\",\"coins\":180,\"hunger\":90,\"happiness\":95,\"habitat_lv\":2,\"level\":2,\"exp\":10}],"
        "\"assignments\":[{\"id\":\"asg_uuid_1\",\"student_id\":\"550e8400-e29b-41d4-a716-446655440000\",\"subject\":\"数学\",\"content\":\"第3单元小数乘法计算专项练习巩固提升与订正\",\"published_at\":\"2025-12-08T02:40:00+00:00\"}],"
        "\"learner_memories\":[{\"id\":\"mem_uuid_1\",\"student_id\":\"550e8400-e29b-41d4-a716-446655440000\",\"kind\":\"preference\",\"summary\":\"喜欢先做数学计算题\"}]"
        "}";
    assert(yami_local_import_migration_v1(uuid_bundle) == ESP_OK);

    char *pjson = yami_local_export_pet_json(0);
    cJSON *pr = cJSON_Parse(pjson);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(pr, "breed")->valuestring, "sakura_fox") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(pr, "coins")->valueint == 180);
    cJSON_Delete(pr);
    free(pjson);

    char *ajson = yami_local_export_assignments_json(0);
    cJSON *ar = cJSON_Parse(ajson);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(ar, "assignments")) == 1);
    cJSON_Delete(ar);
    free(ajson);

    char *ctx = yami_local_build_llm_context_json();
    cJSON *cr = cJSON_Parse(ctx);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(cr, "memories")) == 1);
    cJSON_Delete(cr);
    free(ctx);

    /* Pomodoro title truncation must preserve valid UTF-8 */
    char reply[512] = {0};
    assert(yami_local_execute_action(
        "{\"type\":\"start_assignment_pomodoro\",\"subject\":\"数学\",\"minutes\":25}",
        "voice", true, reply, sizeof(reply)));
    const yami_local_ui_spy_t *spy = yami_local_host_get_ui_spy();
    assert(spy->pomodoro_calls == 1);
    assert(has_valid_utf8(spy->pomo_title));

    /* Stress large serialization (> 16KB) to cover cJSON_PrintPreallocated growth */
    for (int i = 0; i < 29; i++) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
                 "{\"type\":\"add_assignment\",\"subject\":\"语文\",\"content\":\"第%02d课课文朗读背诵与生字抄写练习巩固拓展提高内容加长测试序列%04d\"}",
                 i + 1, i * 111);
        assert(yami_local_execute_action(cmd, "web", true, reply, sizeof(reply)));
    }
    for (int i = 0; i < 19; i++) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
                 "{\"type\":\"add_memory\",\"summary\":\"记忆条%02d：每天坚持先复习错题再完成当日数学和英语阅读练习\"}",
                 i + 1);
        assert(yami_local_execute_action(cmd, "web", true, reply, sizeof(reply)));
    }
    for (int i = 0; i < 15; i++) {
        char cmd[256];
        snprintf(cmd, sizeof(cmd),
                 "{\"type\":\"create_routine\",\"title\":\"每日固定学习作息提醒任务第%02d项\",\"time_hhmm\":\"18:%02d\"}",
                 i + 1, i);
        assert(yami_local_execute_action(cmd, "web", true, reply, sizeof(reply)));
    }
    char *big_bundle = yami_local_export_migration_v1();
    assert(big_bundle != NULL && strlen(big_bundle) > 10000);
    cJSON *br = cJSON_Parse(big_bundle);
    assert(br != NULL);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(br, "assignments")) == 30);
    cJSON_Delete(br);
    free(big_bundle);

    cleanup_dir(dir);
}

static int cli_breeds(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("state.json") == ESP_OK);

    cJSON *arr = cJSON_CreateArray();
    const char *keys[9] = {
        "nebula_dragon", "cloud_puff", "mochi_fox",
        "capybara", "astro_penguin", "chibi_rex",
        "volt_robo", "aurora_dragon", "sakura_fox"
    };
    for (int i = 0; i < 9; i++) {
        char cmd[128];
        char reply[512];
        snprintf(cmd, sizeof(cmd), "{\"type\":\"adopt_pet\",\"breed\":\"%s\"}", keys[i]);
        assert(yami_local_execute_action(cmd, "cli", true, reply, sizeof(reply)));
        char *pj = yami_local_export_pet_json(0);
        cJSON *obj = cJSON_Parse(pj);
        free(pj);
        cJSON_AddItemToArray(arr, obj);
    }
    char *out = cJSON_PrintUnformatted(arr);
    printf("%s\n", out);
    cJSON_free(out);
    cJSON_Delete(arr);
    cleanup_dir(dir);
    return 0;
}

static int cli_pet_sim(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    const int64_t t0 = 1765161600LL;
    yami_local_host_set_time(t0);
    assert(yami_local_init("state.json") == ESP_OK);

    char reply[512];
    cJSON *report = cJSON_CreateObject();

    /* Initial state */
    char *init_s = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "initial", cJSON_Parse(init_s));
    free(init_s);

    /* Feed slot 1 (星云大餐, cost 20, hunger +45, happy +35 +8 bonus) */
    assert(yami_local_execute_action("{\"type\":\"feed_pet\",\"food\":\"星云大餐\"}", "cli", true, reply, sizeof(reply)));
    char *fed1 = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_feed_slot1", cJSON_Parse(fed1));
    free(fed1);

    /* Complete 1 homework (+20), 1 custom task (+15), 1 dictation (+20) -> 25 + 55 = 80 coins */
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"口算练习\"}",
        "cli", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"mark_assignment_completed\",\"subject\":\"数学\"}",
        "cli", true, reply, sizeof(reply)));
    char *hw_s = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_hw_reward", cJSON_Parse(hw_s));
    free(hw_s);

    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"习惯\",\"content\":\"整理书桌\",\"submission_mode\":\"custom_task\"}",
        "cli", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"mark_assignment_completed\",\"subject\":\"习惯\"}",
        "cli", true, reply, sizeof(reply)));
    char *ct_s = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_custom_reward", cJSON_Parse(ct_s));
    free(ct_s);

    assert(yami_local_execute_action(
        "{\"type\":\"start_dictation\",\"title\":\"听写\",\"words\":[\"苹果\"]}",
        "cli", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"control_dictation\",\"command\":\"complete\"}",
        "cli", true, reply, sizeof(reply)));
    char *dict_s = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_dict_reward", cJSON_Parse(dict_s));
    free(dict_s);

    /* Grant enough coins via tasks to test habitat upgrades Lv1->2 (40), Lv2->3 (80), Lv3->4 (140) */
    for (int i = 0; i < 10; i++) {
        char acmd[128];
        snprintf(acmd, sizeof(acmd), "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"任务%d\"}", i);
        assert(yami_local_execute_action(acmd, "cli", true, reply, sizeof(reply)));
        assert(yami_local_execute_action("{\"type\":\"mark_assignment_completed\",\"subject\":\"数学\"}", "cli", true, reply, sizeof(reply)));
    }
    assert(yami_local_execute_action("{\"type\":\"upgrade_pet_habitat\"}", "cli", true, reply, sizeof(reply)));
    char *upg2 = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_upgrade_lv2", cJSON_Parse(upg2));
    free(upg2);

    assert(yami_local_execute_action("{\"type\":\"upgrade_pet_habitat\"}", "cli", true, reply, sizeof(reply)));
    char *upg3 = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_upgrade_lv3", cJSON_Parse(upg3));
    free(upg3);

    assert(yami_local_execute_action("{\"type\":\"upgrade_pet_habitat\"}", "cli", true, reply, sizeof(reply)));
    char *upg4 = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_upgrade_lv4", cJSON_Parse(upg4));
    free(upg4);

    /* Ensure at least 100 coins remain for recall later */
    for (int i = 0; i < 5; i++) {
        char acmd[128];
        snprintf(acmd, sizeof(acmd), "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"召回储蓄%d\"}", i);
        assert(yami_local_execute_action(acmd, "cli", true, reply, sizeof(reply)));
        assert(yami_local_execute_action("{\"type\":\"mark_assignment_completed\",\"subject\":\"数学\"}", "cli", true, reply, sizeof(reply)));
    }

    /* Reset care timestamp via play_with_pet, then simulate 72h hungry_sad & 168h runaway */
    assert(yami_local_execute_action("{\"type\":\"play_with_pet\"}", "cli", true, reply, sizeof(reply)));
    yami_local_tick_pet_decay(t0 + 259200LL); /* 72h */
    yami_local_host_set_time(t0 + 259200LL);
    char *s72 = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "at_72h", cJSON_Parse(s72));
    free(s72);

    yami_local_tick_pet_decay(t0 + 604800LL); /* 168h */
    yami_local_host_set_time(t0 + 604800LL);
    char *s168 = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "at_168h", cJSON_Parse(s168));
    free(s168);

    /* Blocked feed while runaway */
    bool blocked_feed = yami_local_execute_action("{\"type\":\"feed_pet\",\"food\":\"能量星果\"}", "cli", true, reply, sizeof(reply));
    cJSON_AddBoolToObject(report, "runaway_feed_allowed", blocked_feed);

    /* Recall for 100 coins */
    assert(yami_local_execute_action("{\"type\":\"recall_pet\"}", "cli", true, reply, sizeof(reply)));
    char *rec = yami_local_export_pet_json(0);
    cJSON_AddItemToObject(report, "after_recall", cJSON_Parse(rec));
    free(rec);

    char *out = cJSON_PrintUnformatted(report);
    printf("%s\n", out);
    cJSON_free(out);
    cJSON_Delete(report);
    cleanup_dir(dir);
    return 0;
}

static int cli_export_bundle(void)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(-1);
    assert(yami_local_init("state.json") == ESP_OK);

    char reply[512];
    assert(yami_local_execute_action(
        "{\"type\":\"adopt_pet\",\"breed\":\"sakura_fox\",\"nickname\":\"桃桃\"}",
        "cli", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"add_assignment\",\"subject\":\"数学\",\"content\":\"练习册P44 1-5题\",\"page_ref\":\"P44\"}",
        "cli", true, reply, sizeof(reply)));
    assert(yami_local_execute_action(
        "{\"type\":\"add_memory\",\"summary\":\"喜欢先写数学再背英语\"}",
        "cli", true, reply, sizeof(reply)));

    char *bundle = yami_local_export_migration_v1();
    printf("%s\n", bundle);
    free(bundle);
    cleanup_dir(dir);
    return 0;
}

static int cli_roundtrip(const char *path)
{
    char dir[128];
    make_temp_dir(dir, sizeof(dir));
    assert(yami_storage_init(dir) == ESP_OK);
    yami_local_host_set_time(-1);
    assert(yami_local_init("state.json") == ESP_OK);

    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);

    assert(yami_local_import_migration_v1(buf) == ESP_OK);
    free(buf);

    char *out = yami_local_export_migration_v1();
    printf("%s\n", out);
    free(out);
    cleanup_dir(dir);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--cli") == 0) {
        if (strcmp(argv[2], "breeds") == 0) return cli_breeds();
        if (strcmp(argv[2], "pet-sim") == 0) return cli_pet_sim();
        if (strcmp(argv[2], "export-bundle") == 0) return cli_export_bundle();
        if (strcmp(argv[2], "roundtrip") == 0 && argc >= 4) return cli_roundtrip(argv[3]);
        return 2;
    }

    test_corrupt_json_fallback();
    test_assignments_dedup_revise_cap30_and_allow_writes();
    test_dictation_fsm();
    test_routines_scheduling();
    test_memory_fifo_and_utf8_cap();
    test_migration_roundtrip_and_ui_spy();
    test_pre_sntp_clock_and_sync_jump();
    test_migration_uuid_36_utf8_pomo_and_large_json();
    printf("ALL_LOCAL_ENGINE_TESTS_PASSED\n");
    return 0;
}
