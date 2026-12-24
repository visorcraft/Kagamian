/*
 * scrapbook: Physical Scrapbook / Memory Wall (Milestone 27).
 *
 * Storage backend:
 *   - Uses /sdcard/scrapbook/ (up to 32 cards) automatically when MicroSD is
 *     mounted via sd_is_mounted().
 *   - Falls back gracefully to internal SPIFFS /storage/scrapbook/ (capped
 *     4-card ring buffer, max 40 KB per JPEG with automatic HW downscale/
 *     recompression when needed, auto-evicting oldest card so SPIFFS never
 *     fills).
 *   - Maintains an atomic mutex-protected index.json (temp + backup + rename).
 *
 * On-screen Polaroid Carousel:
 *   - Decodes card JPEGs via ESP32-P4 HW JPEG decoder and scales via PPA SRM
 *     into a warm Polaroid-style card with caption/date/note via face_text
 *     plus tactile <, >, and EXIT touch hitboxes.
 *   - scrapbook_viewer_release() releases all HW handles and PSRAM buffers
 *     with 0 KB PSRAM leak.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCRAPBOOK_SD_MAX_CARDS          32
#define SCRAPBOOK_SPIFFS_MAX_CARDS      4
#define SCRAPBOOK_SPIFFS_MAX_JPEG_BYTES (40u * 1024u)
#define SCRAPBOOK_SD_MAX_JPEG_BYTES     (512u * 1024u)

typedef enum {
    SCRAPBOOK_TOUCH_NONE = 0,
    SCRAPBOOK_TOUCH_PREV,
    SCRAPBOOK_TOUCH_NEXT,
    SCRAPBOOK_TOUCH_EXIT,
} scrapbook_touch_action_t;

typedef struct {
    char id[28];       /* "sb_<epoch>_<seq>" */
    uint64_t ts;       /* Unix epoch seconds (or uptime seconds if clock unsynced) */
    char title[48];
    char note[96];
    char mood[24];
    char source[16];   /* "screen" or "camera" */
    uint32_t bytes;    /* stored JPEG file size in bytes */
    char file[32];     /* "<id>.jpg" */
} scrapbook_card_t;

/* Initialize mutexes, mount SPIFFS if needed, and load the active backend index. */
esp_err_t scrapbook_init(void);

/* Strict ID validation against path traversal (alphanumeric, '_', '-' only). */
bool scrapbook_id_is_valid(const char *id);

/* Pin a JPEG card ("screen" or "camera") into the active backend (newest at index 0).
 * On SPIFFS fallback, JPEGs > 40 KB are automatically downscaled/recompressed to
 * fit <= 40 KB via ESP32-P4 HW JPEG codec; oldest cards beyond the 4-card cap
 * are evicted automatically. Writes the new card ID to id_out if non-NULL. */
esp_err_t scrapbook_pin(const char *title, const char *note,
                        const char *mood, const char *source,
                        const uint8_t *jpeg, size_t jpeg_len,
                        char *id_out, size_t id_cap);

/* Delete a single card by ID (removing both <id>.jpg and its index entry). */
esp_err_t scrapbook_delete(const char *id);

/* Remove all cards and rewrite an empty index on the active backend. */
esp_err_t scrapbook_clear_all(void);

/* Read a card's raw JPEG bytes into a heap/PSRAM buffer (caller frees *buf_out).
 * Strictly validates `id` against path traversal. */
esp_err_t scrapbook_read_jpeg(const char *id, uint8_t **buf_out, size_t *len_out);

/* Serialize scrapbook status and card metadata list into JSON.
 * Returns bytes written (excluding NUL), or 0 on error. */
int scrapbook_list_json(char *buf, size_t cap, bool showing, int current_idx);

/* Lightweight thread-safe queries for navigation and REST handlers. */
int scrapbook_count(void);
int scrapbook_find_index(const char *id);
bool scrapbook_get_card(int index, scrapbook_card_t *out);

/* Render the Polaroid carousel card at `index` into RGB565 framebuffer (w x h).
 * Caches decoded card pixels across frames; call scrapbook_viewer_release() when
 * exiting the viewer to guarantee 0 KB PSRAM leak. */
esp_err_t scrapbook_render_card(int index, uint16_t *fb, int w, int h);

/* Hit-test touch coordinates against the left (<), right (>), and EXIT controls. */
scrapbook_touch_action_t scrapbook_touch(int x, int y);

/* Free all viewer PSRAM buffers, HW JPEG decoder, and PPA clients (0 KB leak). */
void scrapbook_viewer_release(void);

#ifdef __cplusplus
}
#endif
