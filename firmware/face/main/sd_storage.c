/*
 * sd_storage: shared LDO_VO4 power management and non-destructive MicroSD mount.
 */
#include "sd_storage.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "face_proto.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdmmc_cmd.h"

#define TAG "sd"

static esp_ldo_channel_handle_t s_ldo4;
static sdmmc_card_t *s_card;
static bool s_mounted;
static uint32_t s_mount_gen;
static portMUX_TYPE s_sd_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_sd_lock;

static bool ensure_sd_lock(void)
{
    if (s_sd_lock != NULL) return true;
    SemaphoreHandle_t h = xSemaphoreCreateMutex();
    if (h == NULL) return false;
    portENTER_CRITICAL(&s_sd_mux);
    if (s_sd_lock == NULL) {
        s_sd_lock = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_sd_mux);
    if (h != NULL) vSemaphoreDelete(h);
    return s_sd_lock != NULL;
}

esp_err_t board_ensure_ldo4_3v3(void)
{
    if (s_ldo4 != NULL) {
        return ESP_OK;
    }
    const esp_ldo_channel_config_t cfg = {
        .chan_id = 4,
        .voltage_mv = 3300,
    };
    const esp_err_t err = esp_ldo_acquire_channel(&cfg, &s_ldo4);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not enable LDO_VO4 (3300 mV): %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t sd_mount(void)
{
    if (!ensure_sd_lock()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    if (s_mounted && s_card != NULL) {
        xSemaphoreGive(s_sd_lock);
        return ESP_OK;
    }
    esp_err_t err = board_ensure_ldo4_3v3();
    if (err != ESP_OK) {
        xSemaphoreGive(s_sd_lock);
        return err;
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.pwr_ctrl_handle = NULL; /* LDO_VO4 is shared with audio GPIO48 */

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 64 * 1024,
    };

    err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        s_mounted = false;
        xSemaphoreGive(s_sd_lock);
        ESP_LOGW(TAG, "MicroSD not mounted: %s (normal if no card is inserted)", esp_err_to_name(err));
        return err;
    }
    s_mounted = true;
    s_mount_gen++;
    ESP_LOGI(TAG, "MicroSD mounted at %s (%s, gen=%lu)", SD_MOUNT_POINT,
             s_card->cid.name, (unsigned long)s_mount_gen);
    xSemaphoreGive(s_sd_lock);
    return ESP_OK;
}

void sd_unmount(void)
{
    if (!ensure_sd_lock()) return;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    if (!s_mounted) {
        xSemaphoreGive(s_sd_lock);
        return;
    }
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MicroSD unmount returned %s", esp_err_to_name(err));
    }
    s_card = NULL;
    s_mounted = false;
    s_mount_gen++;
    xSemaphoreGive(s_sd_lock);
    ESP_LOGI(TAG, "MicroSD unmounted (gen=%lu)", (unsigned long)s_mount_gen);
}

bool sd_is_mounted(void)
{
    if (!ensure_sd_lock()) return false;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    const bool m = s_mounted && s_card != NULL;
    xSemaphoreGive(s_sd_lock);
    return m;
}

bool sd_op_lock(uint32_t *gen_out)
{
    if (!ensure_sd_lock()) {
        if (gen_out != NULL) *gen_out = 0u;
        return false;
    }
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    const bool m = s_mounted && s_card != NULL;
    if (gen_out != NULL) *gen_out = s_mount_gen;
    return m;
}

void sd_op_unlock(void)
{
    if (s_sd_lock != NULL) {
        xSemaphoreGive(s_sd_lock);
    }
}

uint32_t sd_mount_generation(void)
{
    if (!ensure_sd_lock()) return 0u;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    const uint32_t g = s_mount_gen;
    xSemaphoreGive(s_sd_lock);
    return g;
}

void sd_get_info(sd_info_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (!ensure_sd_lock()) return;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    if (!s_mounted || s_card == NULL) {
        xSemaphoreGive(s_sd_lock);
        return;
    }
    out->mounted = true;
    snprintf(out->name, sizeof(out->name), "%s", s_card->cid.name);

    FATFS *fs = NULL;
    DWORD free_clust = 0;
    if (f_getfree("0:", &free_clust, &fs) == FR_OK && fs != NULL) {
        const uint64_t total_sectors = (uint64_t)(fs->n_fatent - 2) * (uint64_t)fs->csize;
        const uint64_t free_sectors = (uint64_t)free_clust * (uint64_t)fs->csize;
        out->total_mb = (uint32_t)(total_sectors / 2048ULL);
        out->free_mb = (uint32_t)(free_sectors / 2048ULL);
    } else {
        const uint64_t cap_bytes = (uint64_t)s_card->csd.capacity * (uint64_t)s_card->csd.sector_size;
        out->total_mb = (uint32_t)(cap_bytes / (1024ULL * 1024ULL));
    }
    xSemaphoreGive(s_sd_lock);
}

bool sd_safe_path(const char *rel, char *full, size_t cap)
{
    if (full == NULL || cap < 16) return false;
    if (rel == NULL || rel[0] == '\0' || strcmp(rel, "/") == 0) {
        snprintf(full, cap, "%s", SD_MOUNT_POINT);
        return true;
    }
    /* Reject directory traversal or control characters. */
    if (strstr(rel, "..") != NULL) return false;
    for (const char *p = rel; *p != '\0'; p++) {
        if ((unsigned char)*p < 0x20 || *p == '\\') return false;
    }
    while (*rel == '/') rel++;
    if (*rel == '\0') {
        snprintf(full, cap, "%s", SD_MOUNT_POINT);
        return true;
    }
    const int n = snprintf(full, cap, "%s/%s", SD_MOUNT_POINT, rel);
    return (n > 0 && (size_t)n < cap);
}

esp_err_t sd_list_json(const char *rel_dir, char *buf, size_t cap)
{
    if (buf == NULL || cap < 4) return ESP_ERR_INVALID_ARG;
    if (!ensure_sd_lock()) {
        snprintf(buf, cap, "[]");
        return ESP_ERR_NO_MEM;
    }
    char path[160];
    if (!sd_safe_path(rel_dir, path, sizeof(path))) {
        snprintf(buf, cap, "[]");
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    if (!s_mounted || s_card == NULL) {
        xSemaphoreGive(s_sd_lock);
        snprintf(buf, cap, "[]");
        return ESP_ERR_INVALID_STATE;
    }
    DIR *d = opendir(path);
    if (d == NULL) {
        xSemaphoreGive(s_sd_lock);
        snprintf(buf, cap, "[]");
        return ESP_ERR_NOT_FOUND;
    }
    size_t w = 0;
    buf[w++] = '[';
    bool first = true;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char fpath[320];
        struct stat st = { 0 };
        const int fn = snprintf(fpath, sizeof(fpath), "%s/%s", path, ent->d_name);
        if (fn > 0 && (size_t)fn < sizeof(fpath)) {
            (void)stat(fpath, &st);
        }
        char esc[192];
        face_proto_json_escape(esc, sizeof(esc), ent->d_name);
        const bool is_dir = (ent->d_type == DT_DIR) || S_ISDIR(st.st_mode);
        char item[320];
        const int ilen = snprintf(item, sizeof(item),
                                  "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%lu}",
                                  first ? "" : ",", esc, is_dir ? "true" : "false",
                                  is_dir ? 0UL : (unsigned long)st.st_size);
        if (ilen <= 0 || (size_t)ilen >= sizeof(item) || w + (size_t)ilen + 2 > cap) {
            break;
        }
        memcpy(buf + w, item, (size_t)ilen);
        w += (size_t)ilen;
        first = false;
    }
    closedir(d);
    xSemaphoreGive(s_sd_lock);
    buf[w++] = ']';
    buf[w] = '\0';
    return ESP_OK;
}

esp_err_t sd_write_file(const char *rel, const uint8_t *data, size_t len)
{
    if (!ensure_sd_lock()) return ESP_ERR_NO_MEM;
    char path[160];
    if (!sd_safe_path(rel, path, sizeof(path)) || strcmp(path, SD_MOUNT_POINT) == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    char tmp_path[176];
    char bak_path[176];
    const int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    const int bn = snprintf(bak_path, sizeof(bak_path), "%s.bak", path);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_path) ||
        bn <= 0 || (size_t)bn >= sizeof(bak_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    if (!s_mounted || s_card == NULL) {
        xSemaphoreGive(s_sd_lock);
        return ESP_ERR_INVALID_STATE;
    }
    FILE *f = fopen(tmp_path, "wb");
    if (f == NULL) {
        xSemaphoreGive(s_sd_lock);
        return ESP_FAIL;
    }
    const size_t written = (len > 0) ? fwrite(data, 1, len, f) : 0;
    const int closed = fclose(f);
    if (written != len || closed != 0) {
        unlink(tmp_path);
        xSemaphoreGive(s_sd_lock);
        return ESP_FAIL;
    }

    /* Non-destructive overwrite: move existing file to .bak, promote .tmp, then drop .bak. */
    struct stat st;
    const bool existed = (stat(path, &st) == 0);
    if (existed) {
        unlink(bak_path);
        if (rename(path, bak_path) != 0) {
            unlink(tmp_path);
            xSemaphoreGive(s_sd_lock);
            return ESP_FAIL;
        }
    }
    const int rn = rename(tmp_path, path);
    if (rn != 0) {
        if (existed) {
            (void)rename(bak_path, path);
        }
        unlink(tmp_path);
    } else if (existed) {
        unlink(bak_path);
    }
    xSemaphoreGive(s_sd_lock);
    return (rn == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t sd_read_file(const char *rel, uint8_t **data_out, size_t *len_out)
{
    if (data_out == NULL || len_out == NULL) return ESP_ERR_INVALID_ARG;
    *data_out = NULL;
    *len_out = 0;
    if (!ensure_sd_lock()) return ESP_ERR_NO_MEM;
    char path[160];
    if (!sd_safe_path(rel, path, sizeof(path)) || strcmp(path, SD_MOUNT_POINT) == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    if (!s_mounted || s_card == NULL) {
        xSemaphoreGive(s_sd_lock);
        return ESP_ERR_INVALID_STATE;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > (8 * 1024 * 1024)) {
        xSemaphoreGive(s_sd_lock);
        return ESP_ERR_INVALID_SIZE;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        xSemaphoreGive(s_sd_lock);
        return ESP_ERR_NOT_FOUND;
    }
    const size_t sz = (size_t)st.st_size;
    uint8_t *buf = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) buf = malloc(sz);
    if (buf == NULL) {
        fclose(f);
        xSemaphoreGive(s_sd_lock);
        return ESP_ERR_NO_MEM;
    }
    const size_t got = fread(buf, 1, sz, f);
    fclose(f);
    xSemaphoreGive(s_sd_lock);
    if (got != sz) {
        free(buf);
        return ESP_FAIL;
    }
    *data_out = buf;
    *len_out = sz;
    return ESP_OK;
}

esp_err_t sd_delete_file(const char *rel)
{
    if (!ensure_sd_lock()) return ESP_ERR_NO_MEM;
    char path[160];
    if (!sd_safe_path(rel, path, sizeof(path)) || strcmp(path, SD_MOUNT_POINT) == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    if (!s_mounted || s_card == NULL) {
        xSemaphoreGive(s_sd_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const int rc = unlink(path);
    xSemaphoreGive(s_sd_lock);
    return (rc == 0) ? ESP_OK : ESP_ERR_NOT_FOUND;
}
