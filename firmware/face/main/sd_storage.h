/*
 * sd_storage: shared LDO_VO4 (3300 mV) power helper for GPIO39-48 (mic + MicroSD)
 * and MicroSD card storage mounted at /sdcard (never auto-formats).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define SD_MOUNT_POINT "/sdcard"

typedef struct {
    bool mounted;
    char name[16];
    uint32_t total_mb;
    uint32_t free_mb;
} sd_info_t;

/* Acquire internal LDO_VO4 (channel 4, 3300 mV) once for the whole firmware.
 * Both the ES8311 microphone (GPIO48) and the MicroSD card (GPIO39-44) sit on
 * VDD_IO_5 powered by LDO_VO4. Safe to call repeatedly. */
esp_err_t board_ensure_ldo4_3v3(void);

/* Mount the MicroSD card at /sdcard (format_if_mount_failed = false).
 * Returns an error gracefully when no card is slotted. */
esp_err_t sd_mount(void);
void sd_unmount(void);
bool sd_is_mounted(void);
void sd_get_info(sd_info_t *out);

/* Exclusive SD mount/VFS lease for multi-step filesystem callers (e.g. scrapbook).
 * Acquires the SD mutex so sd_unmount() cannot race active VFS operations.
 * Returns true if mounted and writes the monotonic mount generation to *gen_out.
 * Caller MUST always release with sd_op_unlock() (even if false is returned). */
bool sd_op_lock(uint32_t *gen_out);
void sd_op_unlock(void);
uint32_t sd_mount_generation(void);

/* Validate and build an absolute path inside /sdcard (rejects ".."). */
bool sd_safe_path(const char *rel, char *full, size_t cap);

/* Write a JSON array of directory entries into buf. */
esp_err_t sd_list_json(const char *rel_dir, char *buf, size_t cap);

esp_err_t sd_write_file(const char *rel, const uint8_t *data, size_t len);
esp_err_t sd_read_file(const char *rel, uint8_t **data_out, size_t *len_out);
esp_err_t sd_delete_file(const char *rel);
