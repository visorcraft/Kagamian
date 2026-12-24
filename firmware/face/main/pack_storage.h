/*
 * pack_storage: single-slot SPIFFS persistence for the active custom face pack.
 *
 * Mounts the "storage" SPIFFS partition at /storage and stores the active pack
 * JSON at /storage/active_pack.json (replacing the default smiley to save space).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool mounted;
    bool has_saved;
    uint32_t total_bytes;
    uint32_t used_bytes;
    uint32_t saved_bytes;
} pack_storage_info_t;

esp_err_t pack_storage_init(void);
esp_err_t pack_storage_save(const char *json, size_t len);
esp_err_t pack_storage_load(char **out_json, size_t *out_len);
esp_err_t pack_storage_clear(void);
bool pack_storage_has_saved(void);
void pack_storage_stats(pack_storage_info_t *out);

#ifdef __cplusplus
}
#endif
