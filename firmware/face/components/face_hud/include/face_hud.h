/*
 * face_hud: portable RGB565 on-screen Quick Controls overlay (Brightness,
 * Volume, Screen Timeout, Auto-Sound toggle, Sleep Now) + subtle top-right
 * pill trigger. Pure C99, tested on the host.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "face_text.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool open;
    int brightness;       /* 5..100 */
    int volume;           /* 0..100 */
    bool sound_auto;
    uint32_t timeout_s;   /* 0 = off, else seconds (60, 300, 900, 1800, ...) */
    char time_str[16];
    char status_str[48];
    bool net_wifi_connected;
    bool net_eth_connected;
    int net_wifi_bars;    /* 0=offline, 1=weak(<-75), 2=fair(-75..-63), 3=strong(>-63) */
    int net_rssi;         /* dBm, e.g. -58 */
    char net_ssid[33];
    char net_ip[16];
    bool host_connected;
    uint32_t bg_rgb;
    uint32_t border_rgb;
    uint32_t fg_rgb;
    uint32_t accent_rgb;
    /* Extended fields for full-screen OS Controls page (safe zero defaults). */
    bool clock_overlay;
    bool night_enabled;
    bool vision_enabled;
    bool synth_active;
    bool idle_world;
    bool c6_csi_ready;
    bool from_launcher;
    uint32_t free_psram_kb;
    uint32_t free_internal_kb;
    char fw_version[32];
    bool battery_present;
    bool battery_charging;
    int battery_pct;      /* 0..100 */
    int battery_mv;       /* e.g. 4020 */
} face_hud_state_t;

/* Map Wi-Fi RSSI (dBm) to 1..3 signal bars (0 when disconnected). */
int face_hud_rssi_to_bars(bool connected, int rssi);

typedef enum {
    FACE_HUD_ACT_NONE = 0,
    FACE_HUD_ACT_OPEN,
    FACE_HUD_ACT_CLOSE,
    FACE_HUD_ACT_BRIGHTNESS,
    FACE_HUD_ACT_VOLUME,
    FACE_HUD_ACT_TIMEOUT,
    FACE_HUD_ACT_SOUND_TOGGLE,
    FACE_HUD_ACT_MIRROR,
    FACE_HUD_ACT_SLEEP_NOW,
    FACE_HUD_ACT_LAUNCHER,
    FACE_HUD_ACT_CLOCK_TOGGLE,
    FACE_HUD_ACT_NIGHT_TOGGLE,
    FACE_HUD_ACT_VISION_TOGGLE,
    FACE_HUD_ACT_SYNTH_TOGGLE,
    FACE_HUD_ACT_IDLE_MODE_TOGGLE,
} face_hud_action_kind_t;

typedef struct {
    face_hud_action_kind_t kind;
    int value;
    bool consumed;
} face_hud_result_t;

/* Draw either the subtle top-right pill (closed) or the centered Quick
 * Controls card (open). Returns the exact dirty rectangle to restore next frame. */
face_rect_t face_hud_draw(uint16_t *fb, int screen_w, int screen_h, const face_hud_state_t *st);

/* Hit-test a touch event at (x, y) with drag origin (start_x, start_y). */
face_hud_result_t face_hud_touch(int screen_w, int screen_h, const face_hud_state_t *st,
                                 int x, int y, bool is_new, int start_x, int start_y);

/* Cached rasterized HUD card/pill sprite so steady frames avoid re-rasterizing
 * rounded rects, circles, and glyphs. Pure C99 with injected allocator. */
typedef struct {
    int x0;
    int y0;
    int w;
    int h;
    uint16_t *rgb;
    uint8_t *alpha;
    face_hud_state_t key;
    int screen_w;
    int screen_h;
    uint32_t gen; /* increments on every pixel rebuild */
    bool valid;
    void (*free_fn)(void *);
} face_hud_sprite_t;

void face_hud_sprite_init(face_hud_sprite_t *sp);
void face_hud_sprite_free(face_hud_sprite_t *sp);

/* Prepare (or reuse cached) sprite for the given HUD state.
 * Returns true if valid and ready to blit. */
bool face_hud_sprite_prepare(face_hud_sprite_t *sp, int screen_w, int screen_h,
                             const face_hud_state_t *st,
                             void *(*alloc_fn)(size_t), void (*free_fn)(void *));

/* Blit a prepared HUD sprite onto an RGB565 frame buffer using fast SWAR compositing.
 * Returns the exact dirty rectangle modified. */
face_rect_t face_hud_sprite_blit(uint16_t *fb, int screen_w, int screen_h,
                                 const face_hud_sprite_t *sp);

/* Full-screen opaque Kagamian OS Controls page (zero fox face overlay).
 * Pure C99, zero heap allocation; matches face_launcher dark-glass aesthetic. */
void face_hud_page_draw(uint16_t *fb, int screen_w, int screen_h,
                        const face_hud_state_t *st);
face_hud_result_t face_hud_page_touch(int screen_w, int screen_h,
                                      const face_hud_state_t *st,
                                      int x, int y, bool is_new,
                                      int start_x, int start_y);

#ifdef __cplusplus
}
#endif
