/*
 * pack_storage: power-safe dual-slot SPIFFS storage for active face packs.
 * Reads legacy /storage/active_pack.json seamlessly for upgrades.
 */
#include "pack_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "face_pack.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "pack_store"
#define PACK_SLOT_A      "/storage/pack_a.json"
#define PACK_SLOT_B      "/storage/pack_b.json"
#define PACK_ACTIVE_PTR  "/storage/pack_active"
#define PACK_ACTIVE_BAK  "/storage/pack_active.bak"
#define PACK_ACTIVE_TMP  "/storage/pack_active.tmp"
#define PACK_LEGACY_PATH "/storage/active_pack.json"
#define PACK_LEGACY_TMP  "/storage/active_pack.tmp"

static bool s_mounted;
static portMUX_TYPE s_lock_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_pack_lock;

static bool ensure_pack_lock(void)
{
    if (s_pack_lock != NULL) return true;
    SemaphoreHandle_t h = xSemaphoreCreateMutex();
    if (h == NULL) return false;
    portENTER_CRITICAL(&s_lock_mux);
    if (s_pack_lock == NULL) {
        s_pack_lock = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_lock_mux);
    if (h != NULL) vSemaphoreDelete(h);
    return s_pack_lock != NULL;
}

static char read_slot_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) return 0;
    const int ch = fgetc(f);
    fclose(f);
    return (ch == 'a' || ch == 'b') ? (char)ch : 0;
}

static char read_active_slot_locked(void)
{
    const char primary = read_slot_file(PACK_ACTIVE_PTR);
    if (primary != 0) return primary;
    return read_slot_file(PACK_ACTIVE_BAK);
}

static bool file_size_valid(const char *path, size_t *sz_out)
{
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 0 && st.st_size <= FACE_PACK_MAX_JSON) {
        if (sz_out) *sz_out = (size_t)st.st_size;
        return true;
    }
    return false;
}

static const char *best_existing_path_locked(size_t *sz_out)
{
    const char active = read_active_slot_locked();
    const char *order[3] = {
        (active == 'b') ? PACK_SLOT_B : PACK_SLOT_A,
        (active == 'b') ? PACK_SLOT_A : PACK_SLOT_B,
        PACK_LEGACY_PATH,
    };
    for (int i = 0; i < 3; i++) {
        if (file_size_valid(order[i], sz_out)) {
            return order[i];
        }
    }
    return NULL;
}

static bool validate_pack_json(const char *json, size_t len)
{
    if (json == NULL || len == 0 || len > FACE_PACK_MAX_JSON) {
        return false;
    }
    face_pack_t *tmp = heap_caps_malloc(sizeof(*tmp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tmp == NULL) {
        tmp = malloc(sizeof(*tmp));
    }
    if (tmp == NULL) {
        return false;
    }
    char err[64] = { 0 };
    const bool ok = (face_pack_parse_json(json, len, tmp, err, sizeof(err)) == 0);
    free(tmp);
    return ok;
}

static esp_err_t load_file(const char *path, size_t sz, char **out_json, size_t *out_len)
{
    char *buf = heap_caps_malloc(sz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(sz + 1);
    }
    if (buf == NULL) {
        return ESP_ERR_NO_MEM;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        free(buf);
        return ESP_FAIL;
    }
    const size_t got = fread(buf, 1, sz, f);
    fclose(f);
    if (got != sz) {
        free(buf);
        return ESP_FAIL;
    }
    buf[got] = '\0';
    *out_json = buf;
    *out_len = got;
    return ESP_OK;
}

static bool slot_file_valid_json_locked(const char *path)
{
    size_t sz = 0;
    if (!file_size_valid(path, &sz)) {
        return false;
    }
    char *candidate = NULL;
    size_t clen = 0;
    if (load_file(path, sz, &candidate, &clen) != ESP_OK) {
        return false;
    }
    const bool ok = validate_pack_json(candidate, clen);
    free(candidate);
    return ok;
}

/* Determine which A/B slot currently holds the validated live pack (preferring
 * the pointer slot if valid, else falling back to the alternate slot) so a
 * subsequent save NEVER overwrites the only valid fallback slot (R2-H3). */
static char resolve_live_valid_slot_locked(void)
{
    const char ptr = read_active_slot_locked();
    const char first = (ptr == 'b') ? 'b' : 'a';
    const char second = (first == 'a') ? 'b' : 'a';
    if (slot_file_valid_json_locked((first == 'a') ? PACK_SLOT_A : PACK_SLOT_B)) {
        return first;
    }
    if (slot_file_valid_json_locked((second == 'a') ? PACK_SLOT_A : PACK_SLOT_B)) {
        return second;
    }
    return 0;
}

static esp_err_t init_locked(void)
{
    if (s_mounted) {
        return ESP_OK;
    }
    const esp_vfs_spiffs_conf_t conf = {
        .base_path = "/storage",
        .partition_label = "storage",
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    const esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SPIFFS mount failed: %s", esp_err_to_name(err));
        return err;
    }
    s_mounted = true;
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "SPIFFS /storage ready: %u/%u bytes used, saved=%d",
                 (unsigned)used, (unsigned)total,
                 (best_existing_path_locked(NULL) != NULL) ? 1 : 0);
    }
    return ESP_OK;
}

esp_err_t pack_storage_init(void)
{
    if (!ensure_pack_lock()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_pack_lock, portMAX_DELAY);
    const esp_err_t err = init_locked();
    xSemaphoreGive(s_pack_lock);
    return err;
}

bool pack_storage_has_saved(void)
{
    if (!ensure_pack_lock()) return false;
    xSemaphoreTake(s_pack_lock, portMAX_DELAY);
    const bool has = s_mounted && (best_existing_path_locked(NULL) != NULL);
    xSemaphoreGive(s_pack_lock);
    return has;
}

esp_err_t pack_storage_save(const char *json, size_t len)
{
    if (!ensure_pack_lock()) return ESP_ERR_NO_MEM;
    if (json == NULL || len == 0 || len > FACE_PACK_MAX_JSON) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!validate_pack_json(json, len)) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_pack_lock, portMAX_DELAY);
    if (!s_mounted) {
        const esp_err_t ierr = init_locked();
        if (ierr != ESP_OK) {
            xSemaphoreGive(s_pack_lock);
            return ierr;
        }
    }

    /* Always write into the slot that is NOT the currently validated live slot
     * so power loss or write failure can never destroy a fallback slot (R2-H3). */
    const char live = resolve_live_valid_slot_locked();
    const char next = (live == 'a') ? 'b' : 'a';
    const char *slot_path = (next == 'a') ? PACK_SLOT_A : PACK_SLOT_B;

    FILE *f = fopen(slot_path, "wb");
    if (f == NULL) {
        xSemaphoreGive(s_pack_lock);
        return ESP_FAIL;
    }
    const size_t wrote = fwrite(json, 1, len, f);
    const int closed = fclose(f);
    if (wrote != len || closed != 0) {
        unlink(slot_path);
        xSemaphoreGive(s_pack_lock);
        return ESP_FAIL;
    }

    FILE *pf = fopen(PACK_ACTIVE_TMP, "wb");
    if (pf == NULL) {
        unlink(slot_path);
        xSemaphoreGive(s_pack_lock);
        return ESP_FAIL;
    }
    const size_t pw = fwrite(&next, 1, 1, pf);
    const int pc = fclose(pf);
    if (pw != 1 || pc != 0) {
        unlink(PACK_ACTIVE_TMP);
        unlink(slot_path);
        xSemaphoreGive(s_pack_lock);
        return ESP_FAIL;
    }

    /* Redundant pointer flip: preserve existing pointer in .bak across rename. */
    struct stat st;
    const bool had_ptr = (stat(PACK_ACTIVE_PTR, &st) == 0);
    if (had_ptr) {
        unlink(PACK_ACTIVE_BAK);
        if (rename(PACK_ACTIVE_PTR, PACK_ACTIVE_BAK) != 0) {
            unlink(PACK_ACTIVE_TMP);
            xSemaphoreGive(s_pack_lock);
            return ESP_FAIL;
        }
    }
    if (rename(PACK_ACTIVE_TMP, PACK_ACTIVE_PTR) != 0) {
        if (had_ptr) {
            (void)rename(PACK_ACTIVE_BAK, PACK_ACTIVE_PTR);
        }
        unlink(PACK_ACTIVE_TMP);
        xSemaphoreGive(s_pack_lock);
        return ESP_FAIL;
    }
    if (had_ptr) {
        unlink(PACK_ACTIVE_BAK);
    }
    unlink(PACK_LEGACY_PATH);
    unlink(PACK_LEGACY_TMP);
    ESP_LOGI(TAG, "saved active pack (%u bytes) to slot %c (%s)", (unsigned)len, next, slot_path);
    xSemaphoreGive(s_pack_lock);
    return ESP_OK;
}

esp_err_t pack_storage_load(char **out_json, size_t *out_len)
{
    if (out_json == NULL || out_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;
    *out_len = 0;
    if (!ensure_pack_lock()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_pack_lock, portMAX_DELAY);
    if (!s_mounted) {
        xSemaphoreGive(s_pack_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const char active = read_active_slot_locked();
    const char *order[3] = {
        (active == 'b') ? PACK_SLOT_B : PACK_SLOT_A,
        (active == 'b') ? PACK_SLOT_A : PACK_SLOT_B,
        PACK_LEGACY_PATH,
    };
    for (int i = 0; i < 3; i++) {
        size_t sz = 0;
        if (!file_size_valid(order[i], &sz)) {
            continue;
        }
        char *candidate = NULL;
        size_t clen = 0;
        if (load_file(order[i], sz, &candidate, &clen) != ESP_OK) {
            continue;
        }
        if (validate_pack_json(candidate, clen)) {
            *out_json = candidate;
            *out_len = clen;
            xSemaphoreGive(s_pack_lock);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "pack slot %s failed JSON validation; trying fallback slot", order[i]);
        free(candidate);
    }
    xSemaphoreGive(s_pack_lock);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t pack_storage_clear(void)
{
    if (!ensure_pack_lock()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_pack_lock, portMAX_DELAY);
    if (!s_mounted) {
        xSemaphoreGive(s_pack_lock);
        return ESP_OK;
    }
    const char *paths[] = { PACK_ACTIVE_TMP, PACK_ACTIVE_BAK, PACK_ACTIVE_PTR,
                            PACK_SLOT_A, PACK_SLOT_B,
                            PACK_LEGACY_TMP, PACK_LEGACY_PATH };
    bool failed = false;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        unlink(paths[i]);
        struct stat st;
        if (stat(paths[i], &st) == 0) {
            failed = true;
        }
    }
    xSemaphoreGive(s_pack_lock);
    if (failed) {
        ESP_LOGW(TAG, "failed to remove one or more pack files");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "cleared saved pack; reverted to default");
    return ESP_OK;
}

void pack_storage_stats(pack_storage_info_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (!ensure_pack_lock()) return;
    xSemaphoreTake(s_pack_lock, portMAX_DELAY);
    out->mounted = s_mounted;
    if (s_mounted) {
        size_t total = 0, used = 0;
        if (esp_spiffs_info("storage", &total, &used) == ESP_OK) {
            out->total_bytes = (uint32_t)total;
            out->used_bytes = (uint32_t)used;
        }
        size_t sz = 0;
        if (best_existing_path_locked(&sz) != NULL) {
            out->has_saved = true;
            out->saved_bytes = (uint32_t)sz;
        }
    }
    xSemaphoreGive(s_pack_lock);
}
