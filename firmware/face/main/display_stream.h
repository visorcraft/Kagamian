/*
 * display_stream: live inbound display streaming subsystem (:83/ws/display).
 *
 * Decodes incoming JPEG frames on Core 0 via the ESP32-P4 hardware JPEG
 * decoder, scales and letterboxes them via the hardware PPA engine into
 * 128-byte-aligned PSRAM double-buffers (fullscreen 1024x600 or PiP left
 * viewport 656x540 @ x=20,y=30), and hands completed frames to Core 1 under
 * a fast swap mutex so rendering never blocks.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifndef NET_DISPLAY_PORT
#define NET_DISPLAY_PORT 83
#endif

#define DISPLAY_STREAM_WIDTH          1024
#define DISPLAY_STREAM_HEIGHT         600
#define DISPLAY_STREAM_PIP_X          20
#define DISPLAY_STREAM_PIP_Y          30
#define DISPLAY_STREAM_PIP_W          656
#define DISPLAY_STREAM_PIP_H          540
#define DISPLAY_STREAM_PIP_FACE_X     688
#define DISPLAY_STREAM_PIP_FACE_Y     140
#define DISPLAY_STREAM_PIP_FACE_W     320
#define DISPLAY_STREAM_PIP_FACE_H     320
#define DISPLAY_STREAM_MAX_JPEG_BYTES 262144u

typedef struct {
    bool active;
    bool pip;
    bool dismiss_on_touch;
    uint32_t frames;
    uint32_t dropped;
    int width;
    int height;
    int fps;
    char caption[128];
} display_stream_stats_t;

/* Allocate PSRAM double-buffers, HW JPEG decoder, and PPA clients.
 * Returns ESP_ERR_INVALID_STATE if a display stream is already active. */
esp_err_t display_stream_open(bool pip, bool dismiss_on_touch);

/* Stop streaming and release all PSRAM buffers, HW JPEG decoder, and PPA
 * clients (guaranteed 0 KB PSRAM leak). Idempotent. */
void display_stream_close(void);

/* Update runtime mode/caption. If caption != NULL, replaces the active caption
 * (pass "" to clear); if caption == NULL, leaves the existing caption intact. */
void display_stream_configure(bool pip, bool dismiss_on_touch, const char *caption);

/* Validate and decode one JPEG frame (SOI 0xFF 0xD8, len <= 262144), scale it
 * via PPA into fullscreen (1024x600) or PiP left viewport (656x540 @ 20,30),
 * draw optional caption & dismiss hint, and swap double-buffers atomically. */
esp_err_t display_stream_push_jpeg(const uint8_t *jpeg, size_t len,
                                   bool has_mode, bool pip, bool dismiss_on_touch);

bool display_stream_is_active(void);
bool display_stream_has_frame(void);
bool display_stream_is_pip(void);

/* If active && dismiss_on_touch, closes the stream and returns true. */
bool display_stream_handle_touch(void);

/* Non-blocking copy for Core 1. When *is_pip_out is true, copies only the left
 * viewport (656x540 @ x=20,y=30), dark #0B1020 background, and subtle border
 * frames while leaving the right PiP face panel (x=688..1008, y=140..460)
 * untouched for Core 1's 320x320 face renderer. */
bool display_stream_copy_frame(uint16_t *dst_fb, int w, int h, bool *is_pip_out);

void display_stream_get_stats(display_stream_stats_t *out);

/* Start the dedicated :83/ws/display WebSocket server (net_display.c). */
esp_err_t net_display_start(void);
