// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "yami_config.h"
#include "yami_dingtalk_cmd.h"
#include "yami_local_engine.h"
#include "yami_storage.h"

#ifdef TEST_DINGTALK_FRAMES
#include <pthread.h>
#include "yami_dingtalk.h"
#include "yami_ws_codec.h"
#endif

static int s_tests_run = 0;

#define RUN_TEST(fn)                                                           \
    do {                                                                       \
        fn();                                                                  \
        s_tests_run++;                                                         \
    } while (0)

/* ---------------- Local Engine Setup Helpers ---------------- */

static void make_temp_dir(char *buf, size_t cap)
{
    snprintf(buf, cap, "/tmp/yami_dt_test_XXXXXX");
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

static void init_local_test_env(char *dir_buf, size_t dir_cap)
{
    make_temp_dir(dir_buf, dir_cap);
    assert(yami_storage_init(dir_buf) == ESP_OK);
    yami_local_host_set_time(1765161600LL);
    assert(yami_local_init("/storage/state.json") == ESP_OK);
    yami_local_host_reset_ui_spy();
}

static yami_config_t make_dt_cfg(bool desk_chk_ok)
{
    yami_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = YAMI_MODE_STANDALONE;
    snprintf(cfg.llm_base_url, sizeof(cfg.llm_base_url), "https://api.hunyuan.cloud.tencent.com/v1");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "sk-test");
    snprintf(cfg.dt_client_id, sizeof(cfg.dt_client_id), "ding_cid_test");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "ding_csec_test");
    cfg.dt_enabled = true;
    cfg.desk_chk_ok = desk_chk_ok;
    return cfg;
}

/* ---------------- Slash Command Router Tests ---------------- */

static void test_slash_whitespace_trim_and_non_slash_bypass(void)
{
    char dir[128];
    init_local_test_env(dir, sizeof(dir));
    yami_config_t cfg = make_dt_cfg(false);

    char title[128] = {0};
    char md[4096] = {0};
    bool wants_desk = true;
    char say_text[512] = {0};

    /* Leading ASCII spaces + UTF-8 full-width space U+3000 (\xE3\x80\x80) before /tasks */
    bool handled = yami_dingtalk_try_slash_cmd(
        &cfg, "  \xE3\x80\x80\t\n/tasks\xE3\x80\x80  ", "staff_001", "192.168.1.55",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    );
    assert(handled == true);
    assert(wants_desk == false);
    assert(say_text[0] == '\0');
    assert(strstr(md, "今日作业") != NULL);

    /* Normal natural language does NOT match slash router (flows to LLM) */
    handled = yami_dingtalk_try_slash_cmd(
        &cfg, "  \xE3\x80\x80数学作业有第44页吗", "staff_001", "192.168.1.55",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    );
    assert(handled == false);

    /* Whitespace-only input does NOT match slash router */
    handled = yami_dingtalk_try_slash_cmd(
        &cfg, " \xE3\x80\x80 \t ", "staff_001", "192.168.1.55",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    );
    assert(handled == false);

    cleanup_dir(dir);
}

static void test_all_13_slash_commands_and_no_pet(void)
{
    char dir[128];
    init_local_test_env(dir, sizeof(dir));
    yami_config_t cfg = make_dt_cfg(false);

    char title[128] = {0};
    char md[4096] = {0};
    bool wants_desk = false;
    char say_text[512] = {0};

    /* 1. /help: includes LAN IP, yami-device.local, and NO /pet */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/help", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "192.168.1.88") != NULL);
    assert(strstr(md, "yami-device.local") != NULL);
    assert(strstr(md, "/status") != NULL);
    assert(strstr(md, "/tasks") != NULL);
    assert(strstr(md, "/add") != NULL);
    assert(strstr(md, "/done") != NULL);
    assert(strstr(md, "/clear") != NULL);
    assert(strstr(md, "/student") != NULL);
    assert(strstr(md, "/dict") != NULL);
    assert(strstr(md, "/remind") != NULL);
    assert(strstr(md, "/pomo") != NULL);
    assert(strstr(md, "/say") != NULL);
    assert(strstr(md, "/desk") != NULL);
    assert(strstr(md, "/id") != NULL);
    assert(strstr(md, "/pet") == NULL);

    /* 2. /status */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/status", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "192.168.1.88") != NULL);
    assert(strstr(md, "小禾") != NULL || strstr(md, "活跃学生") != NULL);

    /* 3. /clear (start clean) */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/clear", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    int slot = -1, pending = -1;
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 0);

    /* 4. /add 数学 练习册P44 and missing content guard */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/add 数学", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 0);

    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/add 数学 练习册P44", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "数学") != NULL);
    assert(strstr(md, "练习册P44") != NULL);
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 1);

    /* 5. /tasks and alias /list */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/tasks", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "练习册P44") != NULL);

    memset(md, 0, sizeof(md));
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/list", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "练习册P44") != NULL);

    /* 6. /pomo 20 1 and default /pomo (25 min) */
    yami_local_host_reset_ui_spy();
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/pomo 20 1", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "20") != NULL);
    assert(strstr(md, "番茄钟") != NULL);
    const yami_local_ui_spy_t *spy = yami_local_host_get_ui_spy();
    assert(spy->pomodoro_calls == 1);
    assert(spy->pomo_minutes == 20);

    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/pomo", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(spy->pomodoro_calls == 2);
    assert(spy->pomo_minutes == 25);

    /* 7. /done 1 and /done by subject */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/done 1", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "已完成") != NULL || strstr(md, "宠粮币") != NULL);
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 0);

    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/add 语文 背诵古诗", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/done 语文", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "已完成") != NULL);
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(pending == 0);

    /* 8. /student next and /student <name> */
    int prev_slot = slot;
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/student next", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(slot != prev_slot);
    assert(strstr(md, "已切换") != NULL);

    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/student 小禾", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(yami_local_get_active_student(&slot, NULL, 0, &pending));
    assert(slot == prev_slot);

    /* /student without args lists students */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/student", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "小禾") != NULL);

    /* 9. /dict 苹果 香蕉 (and /dictation alias) */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/dict 苹果 香蕉", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "苹果") != NULL);
    char *dict_json = yami_local_export_dictations_json(-1);
    assert(dict_json != NULL);
    assert(strstr(dict_json, "苹果") != NULL && strstr(dict_json, "香蕉") != NULL);
    free(dict_json);

    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/dictation 太阳 月亮", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "太阳") != NULL);

    /* 10. /remind 30 喝水, /remind 17:10 练琴, and /remind 7:05 起床 */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/remind 30 喝水", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "喝水") != NULL);
    assert(strstr(md, "30") != NULL);

    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/remind 17:10 练琴", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "17:10") != NULL);
    assert(strstr(md, "练琴") != NULL);

    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/remind 7:05 起床", "staff_001", "",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "07:05") != NULL);
    assert(strstr(md, "起床") != NULL);

    char *rtns_json = yami_local_export_routines_json();
    assert(rtns_json != NULL);
    assert(strstr(rtns_json, "喝水") != NULL);
    assert(strstr(rtns_json, "练琴") != NULL);
    assert(strstr(rtns_json, "07:05") != NULL);
    free(rtns_json);

    /* 11. /say 记得写作业 (and >60 char UTF-8 limit guard, including mixed ASCII+CJK) */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/say 记得写作业", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strcmp(say_text, "记得写作业") == 0);
    assert(strstr(md, "记得写作业") != NULL);

    /* Mixed 50 ASCII + 10 CJK = 60 UTF-8 chars succeeds */
    char sixty_mixed[256] = "/say ";
    for (int i = 0; i < 50; i++) strcat(sixty_mixed, "a");
    for (int i = 0; i < 10; i++) strcat(sixty_mixed, "好");
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, sixty_mixed, "staff_001", NULL,
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strlen(say_text) == 50U + 30U);

    /* 61 CJK chars rejected cleanly without setting out_say_text */
    char sixty_one_cjk[256] = "/say ";
    for (int i = 0; i < 61; i++) {
        strcat(sixty_one_cjk, "好");
    }
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, sixty_one_cjk, "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(say_text[0] == '\0');
    assert(strstr(md, "60") != NULL);

    /* /help with empty LAN IP still works cleanly */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/help", "staff_001", "",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "yami-device.local") != NULL);
    assert(strstr(md, "http://`") == NULL);

    /* 12. /desk gated by cfg->desk_chk_ok */
    cfg.desk_chk_ok = false;
    wants_desk = true;
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/desk", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(wants_desk == false);
    assert(strstr(md, "授权") != NULL || strstr(md, "desk_chk_ok") != NULL);

    cfg.desk_chk_ok = true;
    wants_desk = false;
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/desk", "staff_001", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(wants_desk == true);

    /* 13. /id */
    assert(yami_dingtalk_try_slash_cmd(
        &cfg, "/id", "staff_xyz_789", "192.168.1.88",
        title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
    ));
    assert(strstr(md, "staff_xyz_789") != NULL);

    /* Strictly NO /pet or /unknown leak to LLM */
    const char *const blocked_cmds[] = {"/pet", "/pet feed", "/unknown", "/adopt", "/"};
    for (size_t i = 0; i < sizeof(blocked_cmds) / sizeof(blocked_cmds[0]); i++) {
        wants_desk = true;
        assert(yami_dingtalk_try_slash_cmd(
            &cfg, blocked_cmds[i], "staff_001", "192.168.1.88",
            title, sizeof(title), md, sizeof(md), &wants_desk, say_text, sizeof(say_text)
        ) == true);
        assert(wants_desk == false);
        assert(say_text[0] == '\0');
        assert(strcmp(md, "未识别的命令，请发送 /help 查看支持的指令") == 0);
    }

    cleanup_dir(dir);
}

#ifdef TEST_DINGTALK_FRAMES

/* ---------------- Stream Frame, Dedup, Extract & Auth Tests ---------------- */

static void test_stream_frame_parse_pong_ack_and_dedup(void)
{
    /* 1. SYSTEM/ping parse + Pong build */
    const char *ping_frame =
        "{\"specVersion\":\"1.0\",\"type\":\"SYSTEM\","
        "\"headers\":{\"appId\":\"app1\",\"connectionId\":\"conn1\",\"contentType\":\"application/json\","
        "\"messageId\":\"sys-ping-001\",\"time\":\"1700000000\",\"topic\":\"ping\"},"
        "\"data\":\"{\\\"opaque\\\":\\\"ping-xyz\\\"}\"}";

    yami_dt_frame_type_t ftype = YAMI_DT_FRAME_UNKNOWN;
    char topic[96] = {0};
    char mid[128] = {0};
    char data_json[2048] = {0};
    assert(yami_dingtalk_parse_frame(
        ping_frame, &ftype, topic, sizeof(topic), mid, sizeof(mid), data_json, sizeof(data_json)
    ));
    assert(ftype == YAMI_DT_FRAME_SYSTEM_PING);
    assert(strcmp(topic, "ping") == 0);
    assert(strcmp(mid, "sys-ping-001") == 0);
    assert(strstr(data_json, "ping-xyz") != NULL);

    char pong_buf[1024] = {0};
    assert(yami_dingtalk_build_pong(mid, data_json, pong_buf, sizeof(pong_buf)));
    cJSON *proot = cJSON_Parse(pong_buf);
    assert(proot != NULL);
    assert(cJSON_GetObjectItemCaseSensitive(proot, "code")->valueint == 200);
    cJSON *phdr = cJSON_GetObjectItemCaseSensitive(proot, "headers");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(phdr, "messageId")->valuestring, "sys-ping-001") == 0);
    assert(strstr(cJSON_GetObjectItemCaseSensitive(proot, "data")->valuestring, "ping-xyz") != NULL);
    cJSON_Delete(proot);

    /* 2. SYSTEM/disconnect */
    const char *disc_frame =
        "{\"type\":\"SYSTEM\",\"headers\":{\"messageId\":\"sys-disc-1\",\"topic\":\"disconnect\"},\"data\":\"{}\"}";
    assert(yami_dingtalk_parse_frame(
        disc_frame, &ftype, topic, sizeof(topic), mid, sizeof(mid), data_json, sizeof(data_json)
    ));
    assert(ftype == YAMI_DT_FRAME_SYSTEM_DISCONNECT);

    /* 3. CALLBACK parse + immediate ACK JSON */
    const char *cb_frame =
        "{\"specVersion\":\"1.0\",\"type\":\"CALLBACK\","
        "\"headers\":{\"messageId\":\"cb-msg-42\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
        "\"data\":\"{\\\"msgId\\\":\\\"m1\\\",\\\"msgtype\\\":\\\"text\\\",\\\"text\\\":{\\\"content\\\":\\\"/tasks\\\"}}\"}";
    assert(yami_dingtalk_parse_frame(
        cb_frame, &ftype, topic, sizeof(topic), mid, sizeof(mid), data_json, sizeof(data_json)
    ));
    assert(ftype == YAMI_DT_FRAME_CALLBACK);
    assert(strcmp(mid, "cb-msg-42") == 0);

    char ack_buf[512] = {0};
    assert(yami_dingtalk_build_ack(mid, ack_buf, sizeof(ack_buf)));
    cJSON *aroot = cJSON_Parse(ack_buf);
    assert(aroot != NULL);
    assert(cJSON_GetObjectItemCaseSensitive(aroot, "code")->valueint == 200);
    cJSON *ahdr = cJSON_GetObjectItemCaseSensitive(aroot, "headers");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ahdr, "messageId")->valuestring, "cb-msg-42") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ahdr, "contentType")->valuestring, "application/json") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(aroot, "data")->valuestring, "{\"response\":null}") == 0);
    cJSON_Delete(aroot);

    /* 4. 16-entry msgId ring dedup */
    yami_dt_dedup_t ring;
    memset(&ring, 0, sizeof(ring));
    char id_buf[32];
    for (int i = 0; i < 16; i++) {
        snprintf(id_buf, sizeof(id_buf), "msg_%02d", i);
        assert(yami_dingtalk_dedup_seen_or_add(&ring, id_buf) == false);
    }
    /* Duplicate check for all 16 */
    assert(yami_dingtalk_dedup_seen_or_add(&ring, "msg_00") == true);
    assert(yami_dingtalk_dedup_seen_or_add(&ring, "msg_15") == true);
    /* Adding 17th evicts msg_00 */
    assert(yami_dingtalk_dedup_seen_or_add(&ring, "msg_16") == false);
    assert(yami_dingtalk_dedup_seen_or_add(&ring, "msg_01") == true);
    assert(yami_dingtalk_dedup_seen_or_add(&ring, "msg_00") == false);
}

static void test_message_extraction_picture_and_richtext(void)
{
    yami_dt_incoming_msg_t *msg = (yami_dt_incoming_msg_t *)calloc(1U, sizeof(*msg));
    assert(msg != NULL);

    /* picture payload */
    const char *pic_data =
        "{\"msgId\":\"m_pic\",\"msgtype\":\"picture\",\"senderId\":\"sid1\",\"senderStaffId\":\"staff1\","
        "\"conversationType\":\"1\",\"sessionWebhook\":\"https://oapi.dingtalk.com/robot/sendBySession?session=1\","
        "\"content\":{\"downloadCode\":\"dl_code_pic_123\"}}";
    assert(yami_dingtalk_extract_message(pic_data, "cid_default", msg));
    assert(msg->has_image == true);
    assert(strcmp(msg->download_code, "dl_code_pic_123") == 0);
    assert(strcmp(msg->robot_code, "cid_default") == 0);

    /* richText payload with both text and downloadCode */
    const char *rt_data =
        "{\"msgId\":\"m_rt\",\"msgtype\":\"richText\",\"senderId\":\"sid2\",\"senderStaffId\":\"staff2\","
        "\"robotCode\":\"rob_custom\",\"conversationType\":\"2\","
        "\"sessionWebhook\":\"https://oapi.dingtalk.com/robot/sendBySession?session=2\","
        "\"content\":{\"richText\":[{\"text\":\"今天黑板作业\"},{\"downloadCode\":\"dl_rt_456\"},{\"text\":\"请同步\"}]}}";
    assert(yami_dingtalk_extract_message(rt_data, "cid_default", msg));
    assert(msg->has_image == true);
    assert(strcmp(msg->download_code, "dl_rt_456") == 0);
    assert(strcmp(msg->robot_code, "rob_custom") == 0);
    assert(strstr(msg->text, "今天黑板作业") != NULL);
    assert(strstr(msg->text, "请同步") != NULL);

    /* richText text-only slash command */
    const char *rt_slash =
        "{\"msgId\":\"m_rt2\",\"msgtype\":\"richText\",\"senderId\":\"sid3\",\"conversationType\":\"1\","
        "\"sessionWebhook\":\"https://oapi.dingtalk.com/robot/sendBySession?session=3\","
        "\"content\":{\"richText\":[{\"text\":\"  \xE3\x80\x80/tasks\"}]}}";
    assert(yami_dingtalk_extract_message(rt_slash, "cid_default", msg));
    assert(msg->has_image == false);
    assert(strcmp(msg->text, "  \xE3\x80\x80/tasks") == 0);

    free(msg);
}

static void test_auth_whitelist_vs_solo_chat(void)
{
    char eff[128] = {0};
    bool hint = false;

    /* Empty whitelist: solo chat ("1") allowed with ID hint */
    assert(yami_dingtalk_check_auth("", "sid_a", "staff_a", "1", eff, sizeof(eff), &hint) == true);
    assert(hint == true);
    assert(strcmp(eff, "staff_a") == 0);

    /* Empty whitelist: group chat ("2") rejected */
    assert(yami_dingtalk_check_auth("", "sid_a", "staff_a", "2", eff, sizeof(eff), &hint) == false);

    /* Non-empty whitelist: matches senderId or senderStaffId in group or solo */
    assert(yami_dingtalk_check_auth("user1, staff_ok", "sid_other", "staff_ok", "2", eff, sizeof(eff), &hint) == true);
    assert(hint == false);
    assert(strcmp(eff, "staff_ok") == 0);

    assert(yami_dingtalk_check_auth("sid_match, other", "sid_match", "", "1", eff, sizeof(eff), &hint) == true);
    assert(hint == false);
    assert(strcmp(eff, "sid_match") == 0);

    /* Non-empty whitelist: rejects unlisted sender even in solo chat */
    assert(yami_dingtalk_check_auth("user1, user2", "intruder", "intruder_staff", "1", eff, sizeof(eff), &hint) == false);
}

/* ---------------- Mocked End-to-End Stream, Push & Token Tests ---------------- */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int http_calls;
    char urls[32][256];
    char auth_tokens[32][128];
    char bodies[32][4096];
    int next_http_status;
    char next_http_resp[1024];

    int ws_connects;
    int ws_sends;
    char ws_sent[32][2048];
    int ws_closes;
    int ws_rx_idx;
    int ws_rx_total;
    char ws_rx_frames[32][2048];

    int ai_calls;
    char last_ai_text[512];
    char last_ai_img_url[256];
    bool block_first_ai;
    bool ai_entered;
    bool ai_release;

    int speak_calls;
    char last_spoken[256];

    int cam_calls;
} dt_mock_ctx_t;

static dt_mock_ctx_t g_mock;

static void mock_reset(void)
{
    pthread_cond_destroy(&g_mock.cv);
    pthread_mutex_destroy(&g_mock.mu);
    memset(&g_mock, 0, sizeof(g_mock));
    pthread_mutex_init(&g_mock.mu, NULL);
    pthread_cond_init(&g_mock.cv, NULL);
    g_mock.next_http_status = 200;
}

static int mock_http(
    const char *method,
    const char *url,
    const char *content_type,
    const char *auth_token,
    const uint8_t *body,
    size_t body_len,
    char **out_resp,
    int *out_status,
    void *ctx
)
{
    (void)method;
    (void)content_type;
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    int idx = g_mock.http_calls < 32 ? g_mock.http_calls : 31;
    g_mock.http_calls++;
    snprintf(g_mock.urls[idx], sizeof(g_mock.urls[idx]), "%s", url ? url : "");
    snprintf(g_mock.auth_tokens[idx], sizeof(g_mock.auth_tokens[idx]), "%s", auth_token ? auth_token : "");
    if (body && body_len > 0) {
        size_t cp = body_len < sizeof(g_mock.bodies[idx]) - 1 ? body_len : sizeof(g_mock.bodies[idx]) - 1;
        memcpy(g_mock.bodies[idx], body, cp);
        g_mock.bodies[idx][cp] = '\0';
    } else {
        g_mock.bodies[idx][0] = '\0';
    }

    if (url && strstr(url, "/gateway/connections/open")) {
        *out_status = 200;
        *out_resp = strdup("{\"endpoint\":\"wss://wss-open-connection.dingtalk.com:443/connect\",\"ticket\":\"abc+123/==\"}");
    } else if (url && strstr(url, "/oauth2/accessToken")) {
        *out_status = g_mock.next_http_status;
        if (g_mock.next_http_resp[0]) {
            *out_resp = strdup(g_mock.next_http_resp);
        } else if (g_mock.next_http_status == 200) {
            *out_resp = strdup("{\"accessToken\":\"tok_ding_live_1\",\"expireIn\":7200}");
        } else {
            *out_resp = strdup("{\"code\":\"InvalidAppKey\",\"message\":\"bad secret\"}");
        }
    } else if (url && strstr(url, "/robot/messageFiles/download")) {
        *out_status = 200;
        *out_resp = strdup("{\"downloadUrl\":\"https://dl.dingtalk.com/tmp/img.jpg\"}");
    } else if (url && strstr(url, "/media/upload")) {
        *out_status = 200;
        *out_resp = strdup("{\"errcode\":0,\"media_id\":\"@lADPDeskPhoto123\"}");
    } else if (url && strstr(url, "/robot/oToMessages/batchSend")) {
        *out_status = 200;
        *out_resp = strdup("{\"processQueryKey\":\"pq_1\"}");
    } else {
        *out_status = 200;
        *out_resp = strdup("{\"errcode\":0,\"errmsg\":\"ok\"}");
    }
    pthread_mutex_unlock(&g_mock.mu);
    return 0;
}

static int mock_ws_connect(const char *full_url, int timeout_ms, void *ctx)
{
    (void)timeout_ms;
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    g_mock.ws_connects++;
    assert(strstr(full_url, "ticket=abc%2B123%2F%3D%3D") != NULL);
    pthread_mutex_unlock(&g_mock.mu);
    return 0;
}

static int mock_ws_send(const char *text, void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    if (g_mock.ws_sends < 32) {
        snprintf(g_mock.ws_sent[g_mock.ws_sends], sizeof(g_mock.ws_sent[0]), "%s", text ? text : "");
    }
    g_mock.ws_sends++;
    pthread_mutex_unlock(&g_mock.mu);
    return 0;
}

static int mock_ws_recv(uint8_t *out_opcode, uint8_t *buf, size_t cap, size_t *out_len, int timeout_ms, void *ctx)
{
    (void)timeout_ms;
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    if (g_mock.ws_rx_idx < g_mock.ws_rx_total) {
        const char *src = g_mock.ws_rx_frames[g_mock.ws_rx_idx++];
        size_t len = strlen(src);
        assert(len < cap);
        memcpy(buf, src, len);
        *out_len = len;
        *out_opcode = YAMI_WS_OP_TEXT;
        pthread_mutex_unlock(&g_mock.mu);
        return 1;
    }
    pthread_mutex_unlock(&g_mock.mu);
    usleep(20000);
    return 0;
}

static void mock_ws_close(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    g_mock.ws_closes++;
    pthread_mutex_unlock(&g_mock.mu);
}

static esp_err_t mock_ai_turn(
    const yami_config_t *cfg,
    const char *user_text,
    const char *image_download_url,
    char *out_reply_md,
    size_t md_cap,
    bool *out_wants_desk_check,
    void *ctx
)
{
    (void)cfg;
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    bool should_block = (g_mock.block_first_ai && g_mock.ai_calls == 0);
    g_mock.ai_calls++;
    snprintf(g_mock.last_ai_text, sizeof(g_mock.last_ai_text), "%s", user_text ? user_text : "");
    snprintf(g_mock.last_ai_img_url, sizeof(g_mock.last_ai_img_url), "%s", image_download_url ? image_download_url : "");
    if (should_block) {
        g_mock.ai_entered = true;
        pthread_cond_broadcast(&g_mock.cv);
        while (!g_mock.ai_release) {
            pthread_cond_wait(&g_mock.cv, &g_mock.mu);
        }
    }
    pthread_mutex_unlock(&g_mock.mu);
    if (out_wants_desk_check) *out_wants_desk_check = false;
    snprintf(out_reply_md, md_cap, "已收到图片与文字并完成解析。");
    return ESP_OK;
}

static esp_err_t mock_speak(const char *text, void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    g_mock.speak_calls++;
    snprintf(g_mock.last_spoken, sizeof(g_mock.last_spoken), "%s", text ? text : "");
    pthread_mutex_unlock(&g_mock.mu);
    return ESP_OK;
}

static esp_err_t mock_camera(uint8_t **out_jpeg, size_t *out_size, void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_mock.mu);
    g_mock.cam_calls++;
    pthread_mutex_unlock(&g_mock.mu);
    static const uint8_t fake_jpg[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x11, 0x22, 0xFF, 0xD9};
    uint8_t *buf = (uint8_t *)malloc(sizeof(fake_jpg));
    assert(buf != NULL);
    memcpy(buf, fake_jpg, sizeof(fake_jpg));
    *out_jpeg = buf;
    *out_size = sizeof(fake_jpg);
    return ESP_OK;
}

static void test_token_and_push_alert(void)
{
    char dir[128];
    init_local_test_env(dir, sizeof(dir));
    yami_dingtalk_host_reset_state();
    mock_reset();
    yami_dingtalk_host_set_http_mock(mock_http, NULL);
    yami_dingtalk_host_set_now_ms(1000000LL);

    char msg[256] = {0};
    assert(yami_dingtalk_test_token("", "sec", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    assert(yami_dingtalk_test_token("cid", "sec", msg, sizeof(msg)) == ESP_OK);
    assert(strstr(msg, "成功") != NULL);

    g_mock.next_http_status = 400;
    assert(yami_dingtalk_test_token("cid", "bad", msg, sizeof(msg)) == ESP_FAIL);

    /* Push alert with dt_guardian_ids -> oToMessages/batchSend + 110min token cache */
    mock_reset();
    yami_dingtalk_host_reset_state();
    yami_dingtalk_host_set_http_mock(mock_http, NULL);
    yami_dingtalk_host_set_ws_mock(mock_ws_connect, mock_ws_send, mock_ws_recv, mock_ws_close, NULL);
    yami_dingtalk_host_set_now_ms(5000000LL);

    yami_config_t cfg = make_dt_cfg(false);
    snprintf(cfg.dt_guardian_ids, sizeof(cfg.dt_guardian_ids), "parent_1, parent_2");
    assert(yami_dingtalk_start(&cfg) == ESP_OK);
    usleep(50000);

    int before_http = g_mock.http_calls;
    assert(yami_dingtalk_push_alert("定时提醒", "17:10 练琴啦") == ESP_OK);
    /* Token fetched once, batchSend once */
    bool saw_batch = false;
    for (int i = before_http; i < g_mock.http_calls; i++) {
        if (strstr(g_mock.urls[i], "/robot/oToMessages/batchSend")) {
            saw_batch = true;
            assert(strcmp(g_mock.auth_tokens[i], "tok_ding_live_1") == 0);
            assert(strstr(g_mock.bodies[i], "parent_1") != NULL);
            assert(strstr(g_mock.bodies[i], "parent_2") != NULL);
            assert(strstr(g_mock.bodies[i], "sampleMarkdown") != NULL);
        }
    }
    assert(saw_batch);

    /* Second push 60s later reuses cached accessToken (only 1 HTTP call, no oauth2 call) */
    yami_dingtalk_host_set_now_ms(5060000LL);
    int c1 = g_mock.http_calls;
    assert(yami_dingtalk_push_alert("定时提醒", "第二次") == ESP_OK);
    assert(g_mock.http_calls == c1 + 1);
    assert(strstr(g_mock.urls[c1], "/robot/oToMessages/batchSend") != NULL);

    yami_dingtalk_stop();

    /* Empty dt_guardian_ids -> fallback to unexpired <= 3600s cached sessionWebhook */
    yami_dingtalk_host_reset_state();
    mock_reset();
    yami_dingtalk_host_set_http_mock(mock_http, NULL);
    yami_dingtalk_host_set_ws_mock(mock_ws_connect, mock_ws_send, mock_ws_recv, mock_ws_close, NULL);
    yami_dingtalk_host_set_now_ms(10000000LL);

    cfg.dt_guardian_ids[0] = '\0';
    assert(yami_dingtalk_start(&cfg) == ESP_OK);
    usleep(50000);

    yami_dingtalk_host_set_cached_webhook("https://oapi.dingtalk.com/robot/sendBySession?session=cached", 10000000LL);
    yami_dingtalk_host_set_now_ms(10000000LL + 3500000LL); /* 3500s <= 3600s */
    int c2 = g_mock.http_calls;
    assert(yami_dingtalk_push_alert("提醒", "该喝水啦") == ESP_OK);
    assert(g_mock.http_calls == c2 + 1);
    assert(strstr(g_mock.urls[c2], "sendBySession?session=cached") != NULL);

    /* > 3600s webhook expired */
    yami_dingtalk_host_set_now_ms(10000000LL + 3601000LL);
    assert(yami_dingtalk_push_alert("提醒", "过期了") != ESP_OK);

    yami_dingtalk_stop();
    cleanup_dir(dir);
}

static void test_stream_rx_worker_end_to_end(void)
{
    char dir[128];
    init_local_test_env(dir, sizeof(dir));
    yami_dingtalk_host_reset_state();
    mock_reset();

    yami_dingtalk_host_set_http_mock(mock_http, NULL);
    yami_dingtalk_host_set_ws_mock(mock_ws_connect, mock_ws_send, mock_ws_recv, mock_ws_close, NULL);
    yami_dingtalk_host_set_ai_mock(mock_ai_turn, NULL);
    yami_dingtalk_host_set_speak_mock(mock_speak, NULL);
    yami_dingtalk_host_set_camera_mock(mock_camera, NULL);
    yami_dingtalk_host_set_now_ms(20000000LL);

    /* Queue incoming WS frames:
     * 0: SYSTEM/ping
     * 1: /tasks with U+3000
     * 2: duplicate msgId m1 (ACKed, NOT processed twice)
     * 3: /pet (bypass AI, returns help hint)
     * 4: unauthorized sender (ACKed, ignored by worker)
     * 5: /say 记得写作业
     * 6: /desk
     * 7: richText with /tasks + downloadCode (must flow to AI Vision, NOT slash router!)
     */
    snprintf(g_mock.ws_rx_frames[0], sizeof(g_mock.ws_rx_frames[0]),
             "{\"type\":\"SYSTEM\",\"headers\":{\"messageId\":\"p1\",\"topic\":\"ping\"},\"data\":\"{\\\"k\\\":1}\"}");
    snprintf(g_mock.ws_rx_frames[1], sizeof(g_mock.ws_rx_frames[1]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"c1\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m1\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=1\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"  \xE3\x80\x80/tasks\\\"}}\"}");
    snprintf(g_mock.ws_rx_frames[2], sizeof(g_mock.ws_rx_frames[2]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"c1_dup\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m1\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=dup\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/say 不应重复执行\\\"}}\"}");
    snprintf(g_mock.ws_rx_frames[3], sizeof(g_mock.ws_rx_frames[3]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"c_pet\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m_pet\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=pet\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/pet\\\"}}\"}");
    snprintf(g_mock.ws_rx_frames[4], sizeof(g_mock.ws_rx_frames[4]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"c_unauth\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m_unauth\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"bad\\\",\\\"senderStaffId\\\":\\\"bad_st\\\","
             "\\\"conversationType\\\":\\\"2\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=bad\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/clear\\\"}}\"}");
    snprintf(g_mock.ws_rx_frames[5], sizeof(g_mock.ws_rx_frames[5]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"c2\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m2\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=2\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/say 记得写作业\\\"}}\"}");
    snprintf(g_mock.ws_rx_frames[6], sizeof(g_mock.ws_rx_frames[6]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"c3\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m3\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=3\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/desk\\\"}}\"}");
    snprintf(g_mock.ws_rx_frames[7], sizeof(g_mock.ws_rx_frames[7]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"c4\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m4\\\",\\\"msgtype\\\":\\\"richText\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=4\\\","
             "\\\"content\\\":{\\\"richText\\\":[{\\\"text\\\":\\\"/tasks\\\"},{\\\"downloadCode\\\":\\\"pic_code_99\\\"}]}}\"}");
    g_mock.ws_rx_total = 8;

    yami_config_t cfg = make_dt_cfg(true);
    snprintf(cfg.dt_guardian_ids, sizeof(cfg.dt_guardian_ids), "st1");
    assert(yami_dingtalk_start(&cfg) == ESP_OK);

    /* Wait briefly for worker to process all callbacks */
    for (int i = 0; i < 60; i++) {
        pthread_mutex_lock(&g_mock.mu);
        bool done = (g_mock.ws_sends >= 8 && g_mock.ai_calls >= 1 && g_mock.cam_calls >= 1 && g_mock.speak_calls >= 1);
        int http_cnt = g_mock.http_calls;
        pthread_mutex_unlock(&g_mock.mu);
        if (done && http_cnt >= 9) {
            break;
        }
        usleep(30000);
    }

    assert(yami_dingtalk_is_connected() == true);

    pthread_mutex_lock(&g_mock.mu);
    assert(g_mock.ws_connects >= 1);
    assert(g_mock.ws_sends == 8);
    assert(strstr(g_mock.ws_sent[0], "\"messageId\":\"p1\"") != NULL);
    assert(strstr(g_mock.ws_sent[1], "\"messageId\":\"c1\"") != NULL);
    assert(strstr(g_mock.ws_sent[1], "{\\\"response\\\":null}") != NULL);
    assert(g_mock.speak_calls == 1);
    assert(strcmp(g_mock.last_spoken, "记得写作业") == 0);
    assert(g_mock.cam_calls == 1);
    assert(g_mock.ai_calls == 1);
    assert(strcmp(g_mock.last_ai_img_url, "https://dl.dingtalk.com/tmp/img.jpg") == 0);

    bool saw_desk_img_reply = false;
    bool saw_pet_hint_reply = false;
    bool saw_dup_reply = false;
    bool saw_unauth_reply = false;
    for (int i = 0; i < g_mock.http_calls && i < 24; i++) {
        if (strstr(g_mock.urls[i], "sendBySession?s=3") &&
            strstr(g_mock.bodies[i], "@lADPDeskPhoto123") != NULL) {
            saw_desk_img_reply = true;
        }
        if (strstr(g_mock.urls[i], "sendBySession?s=pet") &&
            strstr(g_mock.bodies[i], "未识别的命令") != NULL) {
            saw_pet_hint_reply = true;
        }
        if (strstr(g_mock.urls[i], "sendBySession?s=dup")) {
            saw_dup_reply = true;
        }
        if (strstr(g_mock.urls[i], "sendBySession?s=bad")) {
            saw_unauth_reply = true;
        }
    }
    assert(saw_desk_img_reply);
    assert(saw_pet_hint_reply);
    assert(!saw_dup_reply);
    assert(!saw_unauth_reply);
    pthread_mutex_unlock(&g_mock.mu);

    yami_dingtalk_stop();
    assert(yami_dingtalk_is_connected() == false);

    /* Verify SYSTEM/disconnect triggers clean WS close and reconnect, plus solo-chat ID hint when whitelist empty */
    yami_dingtalk_host_reset_state();
    mock_reset();
    yami_dingtalk_host_set_http_mock(mock_http, NULL);
    yami_dingtalk_host_set_ws_mock(mock_ws_connect, mock_ws_send, mock_ws_recv, mock_ws_close, NULL);
    yami_dingtalk_host_set_now_ms(30000000LL);

    snprintf(g_mock.ws_rx_frames[0], sizeof(g_mock.ws_rx_frames[0]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"s_solo1\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"solo_1\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"solo_id\\\",\\\"senderStaffId\\\":\\\"solo_staff_99\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=solo1\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/status\\\"}}\"}");
    snprintf(g_mock.ws_rx_frames[1], sizeof(g_mock.ws_rx_frames[1]),
             "{\"type\":\"SYSTEM\",\"headers\":{\"messageId\":\"d1\",\"topic\":\"disconnect\"},\"data\":\"{}\"}");
    g_mock.ws_rx_total = 2;

    cfg.dt_guardian_ids[0] = '\0';
    assert(yami_dingtalk_start(&cfg) == ESP_OK);
    for (int i = 0; i < 60; i++) {
        pthread_mutex_lock(&g_mock.mu);
        bool done = (g_mock.ws_closes >= 1 && g_mock.http_calls >= 2);
        pthread_mutex_unlock(&g_mock.mu);
        if (done) break;
        usleep(50000);
    }
    pthread_mutex_lock(&g_mock.mu);
    assert(g_mock.ws_closes >= 1);
    bool saw_id_hint = false;
    for (int i = 0; i < g_mock.http_calls && i < 24; i++) {
        if (strstr(g_mock.urls[i], "sendBySession?s=solo1") &&
            strstr(g_mock.bodies[i], "solo_staff_99") != NULL) {
            saw_id_hint = true;
        }
    }
    assert(saw_id_hint);
    pthread_mutex_unlock(&g_mock.mu);

    yami_dingtalk_stop();
    assert(yami_dingtalk_host_wait_all_exited(3000));
    cleanup_dir(dir);
}

static void test_auth_before_dedup_and_unsupported_msgtype(void)
{
    char dir[128];
    init_local_test_env(dir, sizeof(dir));
    yami_dingtalk_host_reset_state();
    mock_reset();

    yami_dingtalk_host_set_http_mock(mock_http, NULL);
    yami_dingtalk_host_set_ws_mock(mock_ws_connect, mock_ws_send, mock_ws_recv, mock_ws_close, NULL);
    yami_dingtalk_host_set_ai_mock(mock_ai_turn, NULL);
    yami_dingtalk_host_set_now_ms(40000000LL);

    /* Frame 0: valid authorized message m_auth_keep */
    snprintf(g_mock.ws_rx_frames[0], sizeof(g_mock.ws_rx_frames[0]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"k0\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m_auth_keep\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=keep1\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/tasks\\\"}}\"}");

    /* Frames 1..18: 18 unauthorized group messages with distinct msgIds (must NOT evict m_auth_keep from 16-entry ring) */
    for (int i = 0; i < 18; i++) {
        snprintf(g_mock.ws_rx_frames[1 + i], sizeof(g_mock.ws_rx_frames[0]),
                 "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"u_%d\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
                 "\"data\":\"{\\\"msgId\\\":\\\"unauth_id_%d\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"bad\\\",\\\"senderStaffId\\\":\\\"bad_st\\\","
                 "\\\"conversationType\\\":\\\"2\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=unauth_%d\\\","
                 "\\\"text\\\":{\\\"content\\\":\\\"/clear\\\"}}\"}",
                 i, i, i);
    }

    /* Frame 19: duplicate of m_auth_keep (must STILL be deduplicated!) */
    snprintf(g_mock.ws_rx_frames[19], sizeof(g_mock.ws_rx_frames[0]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"k1\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m_auth_keep\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=keep_dup\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/tasks\\\"}}\"}");

    /* Frame 20: unsupported msgtype ("audio") -> must short-circuit without calling AI */
    snprintf(g_mock.ws_rx_frames[20], sizeof(g_mock.ws_rx_frames[0]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"aud1\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"m_audio\\\",\\\"msgtype\\\":\\\"audio\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=audio1\\\","
             "\\\"content\\\":{\\\"duration\\\":3000}}\"}");
    g_mock.ws_rx_total = 21;

    yami_config_t cfg = make_dt_cfg(false);
    snprintf(cfg.dt_guardian_ids, sizeof(cfg.dt_guardian_ids), "st1");
    assert(yami_dingtalk_start(&cfg) == ESP_OK);

    for (int i = 0; i < 60; i++) {
        pthread_mutex_lock(&g_mock.mu);
        bool done = (g_mock.ws_sends >= 21 && g_mock.http_calls >= 3);
        pthread_mutex_unlock(&g_mock.mu);
        if (done) break;
        usleep(30000);
    }

    pthread_mutex_lock(&g_mock.mu);
    assert(g_mock.ws_sends == 21);
    assert(g_mock.ai_calls == 0);
    int keep1_hits = 0;
    int keep_dup_hits = 0;
    bool saw_unsupported = false;
    for (int i = 0; i < g_mock.http_calls && i < 32; i++) {
        if (strstr(g_mock.urls[i], "sendBySession?s=keep1")) keep1_hits++;
        if (strstr(g_mock.urls[i], "sendBySession?s=keep_dup")) keep_dup_hits++;
        if (strstr(g_mock.urls[i], "sendBySession?s=audio1") &&
            strstr(g_mock.bodies[i], "暂不支持") != NULL) {
            saw_unsupported = true;
        }
    }
    assert(keep1_hits == 1);
    assert(keep_dup_hits == 0);
    assert(saw_unsupported);
    pthread_mutex_unlock(&g_mock.mu);

    yami_dingtalk_stop();
    assert(yami_dingtalk_host_wait_all_exited(3000));
    cleanup_dir(dir);
}

static void test_lifecycle_generation_isolation_and_slow_worker(void)
{
    char dir[128];
    init_local_test_env(dir, sizeof(dir));
    yami_dingtalk_host_reset_state();
    mock_reset();

    yami_dingtalk_host_set_http_mock(mock_http, NULL);
    yami_dingtalk_host_set_ws_mock(mock_ws_connect, mock_ws_send, mock_ws_recv, mock_ws_close, NULL);
    yami_dingtalk_host_set_ai_mock(mock_ai_turn, NULL);
    yami_dingtalk_host_set_now_ms(50000000LL);
    g_mock.block_first_ai = true;

    /* Gen 1: send natural-language message that blocks inside mock_ai_turn */
    snprintf(g_mock.ws_rx_frames[0], sizeof(g_mock.ws_rx_frames[0]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"g1_m1\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"gen1_msg_1\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=g1\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"帮我看看今天的作业\\\"}}\"}");
    g_mock.ws_rx_total = 1;

    yami_config_t cfg = make_dt_cfg(false);
    snprintf(cfg.dt_guardian_ids, sizeof(cfg.dt_guardian_ids), "st1");
    assert(yami_dingtalk_start(&cfg) == ESP_OK);

    /* Wait until Gen 1 worker is actively blocked inside mock_ai_turn */
    pthread_mutex_lock(&g_mock.mu);
    while (!g_mock.ai_entered) {
        pthread_cond_wait(&g_mock.cv, &g_mock.mu);
    }
    pthread_mutex_unlock(&g_mock.mu);

    /* Stop Gen 1 and immediately start Gen 2 WHILE Gen 1 worker is still blocked */
    yami_dingtalk_stop();
    assert(yami_dingtalk_is_connected() == false);

    pthread_mutex_lock(&g_mock.mu);
    snprintf(g_mock.ws_rx_frames[1], sizeof(g_mock.ws_rx_frames[1]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"g2_m1\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"gen2_msg_1\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=g2_tasks\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/tasks\\\"}}\"}");
    g_mock.ws_rx_total = 2;
    pthread_mutex_unlock(&g_mock.mu);

    assert(yami_dingtalk_start(&cfg) == ESP_OK);

    /* Gen 2 connects and processes /tasks even while Gen 1 worker is still blocked */
    for (int i = 0; i < 60; i++) {
        pthread_mutex_lock(&g_mock.mu);
        bool g2_replied = false;
        for (int k = 0; k < g_mock.http_calls && k < 32; k++) {
            if (strstr(g_mock.urls[k], "sendBySession?s=g2_tasks")) {
                g2_replied = true;
                break;
            }
        }
        pthread_mutex_unlock(&g_mock.mu);
        if (g2_replied && yami_dingtalk_is_connected()) break;
        usleep(30000);
    }
    assert(yami_dingtalk_is_connected() == true);

    /* Now unblock Gen 1 worker: Gen 1 sees its own stop_requested==true permanently and exits without harming Gen 2 */
    pthread_mutex_lock(&g_mock.mu);
    g_mock.ai_release = true;
    pthread_cond_broadcast(&g_mock.cv);
    pthread_mutex_unlock(&g_mock.mu);

    usleep(80000);
    assert(yami_dingtalk_is_connected() == true);

    /* Gen 2 continues operating cleanly after Gen 1 exits */
    pthread_mutex_lock(&g_mock.mu);
    snprintf(g_mock.ws_rx_frames[2], sizeof(g_mock.ws_rx_frames[2]),
             "{\"type\":\"CALLBACK\",\"headers\":{\"messageId\":\"g2_m2\",\"topic\":\"/v1.0/im/bot/messages/get\"},"
             "\"data\":\"{\\\"msgId\\\":\\\"gen2_msg_2\\\",\\\"msgtype\\\":\\\"text\\\",\\\"senderId\\\":\\\"s1\\\",\\\"senderStaffId\\\":\\\"st1\\\","
             "\\\"conversationType\\\":\\\"1\\\",\\\"sessionWebhook\\\":\\\"https://oapi.dingtalk.com/robot/sendBySession?s=g2_status\\\","
             "\\\"text\\\":{\\\"content\\\":\\\"/status\\\"}}\"}");
    g_mock.ws_rx_total = 3;
    pthread_mutex_unlock(&g_mock.mu);

    bool saw_g2_status = false;
    for (int i = 0; i < 60; i++) {
        pthread_mutex_lock(&g_mock.mu);
        for (int k = 0; k < g_mock.http_calls && k < 32; k++) {
            if (strstr(g_mock.urls[k], "sendBySession?s=g2_status")) {
                saw_g2_status = true;
                break;
            }
        }
        pthread_mutex_unlock(&g_mock.mu);
        if (saw_g2_status) break;
        usleep(30000);
    }
    assert(saw_g2_status);

    yami_dingtalk_stop();
    assert(yami_dingtalk_is_connected() == false);
    assert(yami_dingtalk_host_wait_all_exited(3000) == true);
    cleanup_dir(dir);
}

#endif /* TEST_DINGTALK_FRAMES */

int main(void)
{
    RUN_TEST(test_slash_whitespace_trim_and_non_slash_bypass);
    RUN_TEST(test_all_13_slash_commands_and_no_pet);
#ifdef TEST_DINGTALK_FRAMES
    RUN_TEST(test_stream_frame_parse_pong_ack_and_dedup);
    RUN_TEST(test_message_extraction_picture_and_richtext);
    RUN_TEST(test_auth_whitelist_vs_solo_chat);
    RUN_TEST(test_token_and_push_alert);
    RUN_TEST(test_stream_rx_worker_end_to_end);
    RUN_TEST(test_auth_before_dedup_and_unsupported_msgtype);
    RUN_TEST(test_lifecycle_generation_isolation_and_slow_worker);
#endif
    printf("ALL_DINGTALK_TESTS_PASSED (%d tests)\n", s_tests_run);
    return 0;
}
