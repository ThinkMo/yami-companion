// SPDX-License-Identifier: Apache-2.0
#include "yami_storage.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef YAMI_HOST_TEST
#include <pthread.h>
#else
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#endif

#define YAMI_STORAGE_DEFAULT_BASE "/storage"
#define YAMI_STORAGE_PATH_MAX     256

static char s_base_path[128] = YAMI_STORAGE_DEFAULT_BASE;
static bool s_initialized = false;

#ifdef YAMI_HOST_TEST
static pthread_mutex_t yami_store_mutex = PTHREAD_MUTEX_INITIALIZER;

static void store_lock(void)
{
    pthread_mutex_lock(&yami_store_mutex);
}

static void store_unlock(void)
{
    pthread_mutex_unlock(&yami_store_mutex);
}
#else
static const char *TAG = "yami_storage";
static SemaphoreHandle_t yami_store_mutex = NULL;

static void store_lock(void)
{
    if (yami_store_mutex) {
        xSemaphoreTake(yami_store_mutex, portMAX_DELAY);
    }
}

static void store_unlock(void)
{
    if (yami_store_mutex) {
        xSemaphoreGive(yami_store_mutex);
    }
}
#endif

static esp_err_t ensure_dir_exists(const char *dir)
{
    struct stat st;
    if (stat(dir, &st) == 0) {
        return S_ISDIR(st.st_mode) ? ESP_OK : ESP_FAIL;
    }
    if (mkdir(dir, 0755) == 0 || errno == EEXIST) {
        return ESP_OK;
    }
    return ESP_FAIL;
}

static void ensure_parent_dirs(const char *full_path)
{
    char tmp[YAMI_STORAGE_PATH_MAX];
    size_t base_len = strlen(s_base_path);
    snprintf(tmp, sizeof(tmp), "%s", full_path);

    char *p = tmp;
    if (strncmp(tmp, s_base_path, base_len) == 0 && tmp[base_len] == '/') {
        p = tmp + base_len + 1;
    } else if (tmp[0] == '/') {
        p = tmp + 1;
    }

    for (; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)ensure_dir_exists(tmp);
            *p = '/';
        }
    }
}

static esp_err_t resolve_path(const char *path, char *out, size_t cap)
{
    if (!path || path[0] == '\0' || !out || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t base_len = strlen(s_base_path);
    int n = 0;
    if (strncmp(path, s_base_path, base_len) == 0 &&
        (path[base_len] == '/' || path[base_len] == '\0')) {
        n = snprintf(out, cap, "%s", path);
    } else if (path[0] == '/') {
        n = snprintf(out, cap, "%s%s", s_base_path, path);
    } else {
        n = snprintf(out, cap, "%s/%s", s_base_path, path);
    }

    if (n < 0 || (size_t)n >= cap) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t yami_storage_init(const char *base_path)
{
    const char *bp = (base_path && base_path[0] != '\0') ? base_path : YAMI_STORAGE_DEFAULT_BASE;
    size_t len = strlen(bp);
    if (len >= sizeof(s_base_path)) {
        return ESP_ERR_INVALID_ARG;
    }

    snprintf(s_base_path, sizeof(s_base_path), "%s", bp);
    while (len > 1 && s_base_path[len - 1] == '/') {
        s_base_path[--len] = '\0';
    }

#ifdef YAMI_HOST_TEST
    if (ensure_dir_exists(s_base_path) != ESP_OK) {
        return ESP_FAIL;
    }
    s_initialized = true;
    return ESP_OK;
#else
    if (yami_store_mutex == NULL) {
        yami_store_mutex = xSemaphoreCreateMutex();
        if (yami_store_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (esp_littlefs_mounted("storage")) {
        s_initialized = true;
        return ESP_OK;
    }

    esp_vfs_littlefs_conf_t conf = {
        .base_path = s_base_path,
        .partition_label = "storage",
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount LittleFS at %s: %s", s_base_path, esp_err_to_name(err));
        return err;
    }

    size_t total = 0, used = 0;
    if (esp_littlefs_info("storage", &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "LittleFS mounted at %s (%zu / %zu bytes used)", s_base_path, used, total);
    }
    s_initialized = true;
    return ESP_OK;
#endif
}

esp_err_t yami_storage_read_text(const char *path, char **out_buf, size_t *out_len)
{
    if (!out_buf) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    if (out_len) {
        *out_len = 0;
    }
    if (!s_initialized) {
        return ESP_FAIL;
    }

    char full_path[YAMI_STORAGE_PATH_MAX];
    esp_err_t err = resolve_path(path, full_path, sizeof(full_path));
    if (err != ESP_OK) {
        return err;
    }

    store_lock();

    FILE *f = fopen(full_path, "rb");
    if (!f) {
        int saved_errno = errno;
        store_unlock();
        return (saved_errno == ENOENT) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        store_unlock();
        return ESP_FAIL;
    }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        store_unlock();
        return ESP_FAIL;
    }

#ifdef YAMI_HOST_TEST
    char *buf = (char *)malloc((size_t)sz + 1);
#else
    char *buf = (char *)heap_caps_malloc((size_t)sz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        buf = (char *)malloc((size_t)sz + 1);
    }
#endif
    if (!buf) {
        fclose(f);
        store_unlock();
        return ESP_ERR_NO_MEM;
    }

    size_t n = 0;
    if (sz > 0) {
        n = fread(buf, 1, (size_t)sz, f);
        if (n != (size_t)sz && ferror(f)) {
            free(buf);
            fclose(f);
            store_unlock();
            return ESP_FAIL;
        }
    }
    buf[n] = '\0';

    fclose(f);
    store_unlock();

    *out_buf = buf;
    if (out_len) {
        *out_len = n;
    }
    return ESP_OK;
}

esp_err_t yami_storage_write_atomic(const char *path, const char *data, size_t len)
{
    if (!path || path[0] == '\0' || (!data && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_FAIL;
    }

    char full_path[YAMI_STORAGE_PATH_MAX];
    esp_err_t err = resolve_path(path, full_path, sizeof(full_path));
    if (err != ESP_OK) {
        return err;
    }

    char tmp_path[YAMI_STORAGE_PATH_MAX + 8];
    int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", full_path);
    if (tn < 0 || (size_t)tn >= sizeof(tmp_path)) {
        return ESP_ERR_INVALID_ARG;
    }

    store_lock();
    ensure_parent_dirs(full_path);

    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        store_unlock();
        return ESP_FAIL;
    }

    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fclose(f);
        unlink(tmp_path);
        store_unlock();
        return ESP_FAIL;
    }

    if (fflush(f) != 0) {
        fclose(f);
        unlink(tmp_path);
        store_unlock();
        return ESP_FAIL;
    }

    int fd = fileno(f);
    if (fd >= 0 && fsync(fd) != 0 && errno != ENOTSUP && errno != EINVAL) {
        fclose(f);
        unlink(tmp_path);
        store_unlock();
        return ESP_FAIL;
    }

    if (fclose(f) != 0) {
        unlink(tmp_path);
        store_unlock();
        return ESP_FAIL;
    }

    if (rename(tmp_path, full_path) != 0) {
        unlink(tmp_path);
        store_unlock();
        return ESP_FAIL;
    }

    store_unlock();
    return ESP_OK;
}
