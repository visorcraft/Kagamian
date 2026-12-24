/*
 * media_player: ephemeral "Snapchat-style" still image & animation player.
 *
 * Accepts raw JPEG (FF D8), raw GIF87a/GIF89a, or VCAF (multi-frame JPEG
 * stream decoded on the ESP32-P4 hardware JPEG decoder). Lives entirely in
 * PSRAM while active and immediately frees all buffers when its timer expires,
 * when the user taps to dismiss it, or when cleared by an agent.
 *
 * VCAF container (little-endian):
 *   0..3   "VCAF" magic
 *   4..5   uint16 width  (1..1024)
 *   6..7   uint16 height (1..600)
 *   8..9   uint16 frame_count (1..400)
 *   10..11 uint16 flags (0)
 *   Then `frame_count` entries:
 *     uint32 offset (relative to start of file)
 *     uint32 length (JPEG bytes)
 *     uint16 delay_ms
 *     uint16 reserved
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define MEDIA_MAX_BYTES (8 * 1024 * 1024)

typedef void (*media_done_cb_t)(const char *reason);

typedef struct {
    bool active;
    bool pip;
    char kind[12];
    int width;
    int height;
    int frame_count;
    int frame_index;
    uint32_t remaining_ms;
    size_t psram_bytes;
} media_state_t;

esp_err_t media_player_init(void);
void media_player_set_done_callback(media_done_cb_t cb);

/* Takes ownership of `psram_data` on ESP_OK (caller frees on error). */
esp_err_t media_player_show(uint8_t *psram_data, size_t len, uint32_t duration_ms,
                            const char *caption, const char *after_face,
                            uint32_t after_ms, const char *after_say,
                            bool dismiss_on_touch);

esp_err_t media_player_show_ex(uint8_t *psram_data, size_t len, uint32_t duration_ms,
                               const char *caption, const char *after_face,
                               uint32_t after_ms, const char *after_say,
                               bool dismiss_on_touch, bool pip);

bool media_player_is_pip(void);

/* Free active media immediately and emit done callback. */
void media_player_clear(const char *reason);

/* Returns true (consuming the tap) if media was active and dismissed. */
bool media_player_handle_touch(void);

void media_player_get_state(media_state_t *out);

/* Called from render_task() on Core 1. Returns true if a frame was rendered
 * into dst_fb; sets *just_ended_out = true on the exact tick media expired. */
bool media_player_render(uint16_t *dst_fb, int screen_w, int screen_h,
                         int64_t now_us, bool *just_ended_out);
