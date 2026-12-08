// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "yami_config.h"
#include "yami_storage.h"

typedef struct {
    char name[32];
    char type[16];
    char subtype[16];
    unsigned long offset;
    unsigned long size;
    int found;
} part_entry_t;

static void trim_ws(char *s)
{
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    char *start = s;
    while (*start == ' ' || *start == '\t') {
        start++;
    }
    if (start != s) {
        memmove(s, start, strlen(start) + 1);
    }
}

static void test_partitions_csv(void)
{
    FILE *f = fopen("firmware/yami/partitions.csv", "r");
    assert(f != NULL);

    part_entry_t main_app = {.name = "main_app"};
    part_entry_t storage = {.name = "storage"};
    part_entry_t model = {.name = "model"};
    part_entry_t ui_apps = {.name = "ui_apps"};

    char line[256];
    while (fgets(line, sizeof(line), f) != NULL) {
        trim_ws(line);
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        char *cols[6] = {0};
        int ncols = 0;
        char *p = line;
        while (ncols < 6) {
            cols[ncols++] = p;
            char *comma = strchr(p, ',');
            if (!comma) {
                break;
            }
            *comma = '\0';
            p = comma + 1;
        }
        if (ncols < 5) {
            continue;
        }
        for (int i = 0; i < 5; i++) {
            trim_ws(cols[i]);
        }
        unsigned long off = strtoul(cols[3], NULL, 0);
        unsigned long sz = strtoul(cols[4], NULL, 0);

        part_entry_t *targets[] = {&main_app, &storage, &model, &ui_apps};
        for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
            if (strcmp(cols[0], targets[i]->name) == 0) {
                snprintf(targets[i]->type, sizeof(targets[i]->type), "%s", cols[1]);
                snprintf(targets[i]->subtype, sizeof(targets[i]->subtype), "%s", cols[2]);
                targets[i]->offset = off;
                targets[i]->size = sz;
                targets[i]->found = 1;
            }
        }
    }
    fclose(f);

    assert(main_app.found == 1);
    assert(main_app.offset == 0x210000UL);
    assert(main_app.size == 0x8f0000UL);

    assert(storage.found == 1);
    assert(strcmp(storage.type, "data") == 0);
    assert(strcmp(storage.subtype, "littlefs") == 0);
    assert(storage.offset == 0xb00000UL);
    assert(storage.size == 0x300000UL);

    assert(model.found == 1);
    assert(model.offset == 0xe00000UL);
    assert(model.size == 0x100000UL);

    assert(ui_apps.found == 1);
    assert(ui_apps.offset == 0xf00000UL);
    assert(ui_apps.size == 0x100000UL);
}

static void test_resolve_mode_and_defaults(void)
{
    yami_config_host_nvs_reset();

    yami_config_t cfg;
    yami_config_load(&cfg, "http://yami.local:8000");
    assert(cfg.mode == YAMI_MODE_AUTO);
    assert(strcmp(cfg.llm_base_url, "https://api.hunyuan.cloud.tencent.com/v1") == 0);
    assert(strcmp(cfg.llm_model, "hunyuan-turbos-latest") == 0);
    assert(strcmp(cfg.llm_vision_model, "hunyuan-turbos-vision") == 0);
    assert(cfg.tc_voice_type == 101001);

    char eff[128] = {0};
    yami_active_mode_t active = yami_config_resolve_mode(&cfg, "http://yami.local:8000", eff, sizeof(eff));
    assert(active == YAMI_ACTIVE_STANDALONE);

    yami_config_init_defaults(&cfg);
    active = yami_config_resolve_mode(&cfg, "http://192.168.1.20:8000", eff, sizeof(eff));
    assert(active == YAMI_ACTIVE_SERVER);
    assert(strcmp(eff, "http://192.168.1.20:8000") == 0);

    cfg.backend_cleared = true;
    active = yami_config_resolve_mode(&cfg, "http://192.168.1.20:8000", eff, sizeof(eff));
    assert(active == YAMI_ACTIVE_STANDALONE);

    cfg.backend_cleared = false;
    cfg.mode = YAMI_MODE_SERVER;
    active = yami_config_resolve_mode(&cfg, "http://yami.local:8000", eff, sizeof(eff));
    assert(active == YAMI_ACTIVE_SERVER);

    cfg.mode = YAMI_MODE_STANDALONE;
    snprintf(cfg.backend_url, sizeof(cfg.backend_url), "%s", "http://192.168.1.20:8000");
    active = yami_config_resolve_mode(&cfg, "http://192.168.1.20:8000", eff, sizeof(eff));
    assert(active == YAMI_ACTIVE_STANDALONE);
}

static void test_mask_secret_and_nvs_persistence(void)
{
    char out[64];

    yami_config_mask_secret("sk-abcdef1234", out, sizeof(out));
    assert(strcmp(out, "****1234") == 0);

    yami_config_mask_secret("abc", out, sizeof(out));
    assert(strcmp(out, "****") == 0);

    yami_config_mask_secret("", out, sizeof(out));
    assert(strcmp(out, "") == 0);

    yami_config_host_nvs_reset();
    yami_config_t cfg;
    yami_config_init_defaults(&cfg);
    snprintf(cfg.backend_url, sizeof(cfg.backend_url), "%s", "http://192.168.1.20:8000");
    snprintf(cfg.llm_api_key, sizeof(cfg.llm_api_key), "%s", "sk-abcdef1234");
    snprintf(cfg.tc_secret_id, sizeof(cfg.tc_secret_id), "%s", "AKID987654");
    snprintf(cfg.tc_secret_key, sizeof(cfg.tc_secret_key), "%s", "tc-secret-9999");
    snprintf(cfg.dt_client_secret, sizeof(cfg.dt_client_secret), "%s", "dt-sec-4321");
    snprintf(cfg.rt_api_key, sizeof(cfg.rt_api_key), "%s", "rt-key-8888");
    cfg.tc_voice_type = 101002;
    cfg.dt_enabled = true;
    cfg.fallback_cloud = true;
    cfg.desk_chk_ok = true;
    assert(yami_config_save(&cfg) == ESP_OK);

    /* Masked secrets in incoming save must preserve existing secrets in NVS */
    yami_config_t update = cfg;
    snprintf(update.llm_api_key, sizeof(update.llm_api_key), "%s", "****1234");
    snprintf(update.tc_secret_id, sizeof(update.tc_secret_id), "%s", "****5678");
    snprintf(update.tc_secret_key, sizeof(update.tc_secret_key), "%s", "****9999");
    snprintf(update.dt_client_secret, sizeof(update.dt_client_secret), "%s", "****4321");
    snprintf(update.rt_api_key, sizeof(update.rt_api_key), "%s", "****8888");
    update.backend_url[0] = '\0'; /* clearing backend_url must set backend_cleared=true */
    assert(yami_config_save(&update) == ESP_OK);

    yami_config_t loaded;
    yami_config_load(&loaded, "http://192.168.1.20:8000");
    assert(strcmp(loaded.llm_api_key, "sk-abcdef1234") == 0);
    assert(strcmp(loaded.tc_secret_id, "AKID987654") == 0);
    assert(strcmp(loaded.tc_secret_key, "tc-secret-9999") == 0);
    assert(strcmp(loaded.dt_client_secret, "dt-sec-4321") == 0);
    assert(strcmp(loaded.rt_api_key, "rt-key-8888") == 0);
    assert(loaded.tc_voice_type == 101002);
    assert(loaded.dt_enabled == true);
    assert(loaded.fallback_cloud == true);
    assert(loaded.desk_chk_ok == true);
    assert(loaded.backend_cleared == true);
    assert(loaded.backend_url[0] == '\0');

    char eff[128] = {0};
    assert(yami_config_resolve_mode(&loaded, "http://192.168.1.20:8000", eff, sizeof(eff)) == YAMI_ACTIVE_STANDALONE);
}

static void test_storage_atomic_and_read_text(void)
{
    char tmpl[] = "/tmp/yami_storage_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);

    assert(yami_storage_init(dir) == ESP_OK);

    const char *json1 = "{\"tasks\":[{\"id\":\"t1\",\"title\":\"Math\"}]}";
    assert(yami_storage_write_atomic("tasks.json", json1, strlen(json1)) == ESP_OK);

    /* Simulate a leftover corrupt .tmp file from an interrupted write */
    char tmp_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s/tasks.json.tmp", dir);
    FILE *tf = fopen(tmp_path, "wb");
    assert(tf != NULL);
    const char *corrupt = "{\"partial\":";
    assert(fwrite(corrupt, 1, strlen(corrupt), tf) == strlen(corrupt));
    fclose(tf);

    /* Canonical file must remain untouched and readable */
    char *buf = NULL;
    size_t len = 0;
    assert(yami_storage_read_text("tasks.json", &buf, &len) == ESP_OK);
    assert(buf != NULL);
    assert(len == strlen(json1));
    assert(strcmp(buf, json1) == 0);
    free(buf);

    /* Subsequent atomic write overwrites cleanly and removes .tmp */
    const char *json2 = "{\"tasks\":[{\"id\":\"t2\",\"title\":\"English\"}]}";
    assert(yami_storage_write_atomic("tasks.json", json2, strlen(json2)) == ESP_OK);
    struct stat st;
    assert(stat(tmp_path, &st) != 0 && errno == ENOENT);

    buf = NULL;
    len = 0;
    assert(yami_storage_read_text("tasks.json", &buf, &len) == ESP_OK);
    assert(buf != NULL);
    assert(len == strlen(json2));
    assert(strcmp(buf, json2) == 0);
    free(buf);

    /* Reading missing file fails cleanly */
    buf = (char *)0x1;
    len = 999;
    assert(yami_storage_read_text("missing.json", &buf, &len) != ESP_OK);
    assert(buf == NULL);
    assert(len == 0);

    /* Cleanup temp directory */
    char canon_path[256];
    snprintf(canon_path, sizeof(canon_path), "%s/tasks.json", dir);
    unlink(canon_path);
    rmdir(dir);
}

int main(void)
{
    test_partitions_csv();
    test_resolve_mode_and_defaults();
    test_mask_secret_and_nvs_persistence();
    test_storage_atomic_and_read_text();
    printf("ALL_TESTS_PASSED\n");
    return 0;
}
