/*
 * face_launcher: portable C99 Kagamian OS 1024x600 dark-glass app launcher.
 * Zero heap allocation; depends only on face_text.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_LAUNCHER_MAX_APPS  16
#define FACE_LAUNCHER_PER_PAGE  12 /* 4 cols x 3 rows */

typedef enum {
    FL_KIND_LOCAL  = 0,
    FL_KIND_HOST   = 1,
    FL_KIND_HYBRID = 2
} face_launcher_kind_t;

typedef enum {
    FL_ICON_RADAR = 0,
    FL_ICON_WORLD,
    FL_ICON_CANVAS,
    FL_ICON_CAMERA,
    FL_ICON_MIRROR,
    FL_ICON_MIND,
    FL_ICON_PHOTO,
    FL_ICON_SYNTH,
    FL_ICON_SLIDERS,
    FL_ICON_FACE,
    FL_ICON_MIC,
    FL_ICON_STREAM,
    FL_ICON_TERMINAL,
    FL_ICON_SPARKLE,
    FL_ICON_BELL,
    FL_ICON_BOLT
} face_launcher_icon_t;

typedef enum {
    FL_ACT_NONE = 0,
    FL_ACT_CLOSE,
    FL_ACT_SLEEP,
    FL_ACT_PREV_PAGE,
    FL_ACT_NEXT_PAGE,
    FL_ACT_LAUNCH
} face_launcher_act_t;

typedef struct {
    bool used;
    bool builtin;
    char id[24];
    char label[16];
    char badge[16];
    face_launcher_kind_t kind;
    face_launcher_icon_t icon;
    uint32_t color_rgb;
    bool running;
} face_launcher_app_t;

typedef struct {
    bool open;
    uint8_t page;
    uint8_t count;
    bool host_connected;
    uint32_t host_last_ms;
    char host_name[24];
    char status_msg[48];
    uint32_t status_until_ms;
    char time_str[16];
    bool wifi_connected;
    bool eth_connected;
    int wifi_bars;
    uint32_t anim_ms;
    uint32_t bg_rgb;
    uint32_t border_rgb;
    uint32_t fg_rgb;
    uint32_t accent_rgb;
    bool battery_present;
    bool battery_charging;
    int battery_pct;
    int battery_mv;
    face_launcher_app_t apps[FACE_LAUNCHER_MAX_APPS];
} face_launcher_t;

typedef struct {
    face_launcher_act_t act;
    char app_id[24];
    char label[16];
    face_launcher_kind_t kind;
    bool running;
    bool consumed;
} face_launcher_touch_t;

void face_launcher_init(face_launcher_t *fl);
void face_launcher_tick(face_launcher_t *fl, uint32_t dt_ms, uint32_t now_ms);
void face_launcher_set_open(face_launcher_t *fl, bool open);
void face_launcher_set_page(face_launcher_t *fl, uint8_t page);
void face_launcher_set_host_heartbeat(face_launcher_t *fl, const char *host_name, uint32_t now_ms);
void face_launcher_set_status(face_launcher_t *fl, const char *msg, uint32_t now_ms, uint32_t ttl_ms);
bool face_launcher_upsert_app(face_launcher_t *fl, const char *id, const char *label,
                              const char *badge, face_launcher_kind_t kind,
                              face_launcher_icon_t icon, uint32_t color_rgb,
                              bool has_running, bool running, bool builtin_allowed_update);
bool face_launcher_remove_app(face_launcher_t *fl, const char *id);
void face_launcher_set_running(face_launcher_t *fl, const char *id, bool running, const char *badge);
const face_launcher_app_t *face_launcher_find_app(const face_launcher_t *fl, const char *id);
int face_launcher_page_count(const face_launcher_t *fl);
face_launcher_icon_t face_launcher_parse_icon(const char *name);
const char *face_launcher_icon_name(face_launcher_icon_t icon);
face_launcher_kind_t face_launcher_parse_kind(const char *name);
const char *face_launcher_kind_name(face_launcher_kind_t kind);
bool face_launcher_tile_rect(int slot_on_page, int w, int h, int *x0, int *y0, int *x1, int *y1);
void face_launcher_draw(const face_launcher_t *fl, uint16_t *fb, int w, int h);
face_launcher_touch_t face_launcher_touch(face_launcher_t *fl, int w, int h, int x, int y, bool is_new);
int face_launcher_status_json(const face_launcher_t *fl, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
