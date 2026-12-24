/*
 * face_widget: portable RGB565 native progress, checklist, and metrics
 * overlay widgets docked cleanly without obscuring the face's eyes.
 *
 * Pure C99, tested on the host.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "face_text.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_WIDGET_MAX_ITEMS 6

typedef enum {
    FACE_WIDGET_NONE = 0,
    FACE_WIDGET_PROGRESS = 1,
    FACE_WIDGET_CHECKLIST = 2,
    FACE_WIDGET_METRICS = 3,
} face_widget_kind_t;

typedef enum {
    FACE_WIDGET_STATUS_PENDING = 0,
    FACE_WIDGET_STATUS_ACTIVE  = 1,
    FACE_WIDGET_STATUS_DONE    = 2,
    FACE_WIDGET_STATUS_FAILED  = 3,
} face_widget_status_t;

typedef struct {
    char label[40];
    char value[24];
    int status; /* 0=pending, 1=active, 2=done, 3=failed */
} face_widget_item_t;

typedef struct {
    face_widget_kind_t kind;
    char title[48];
    char subtitle[96];
    int value;      /* 0..100 (for FACE_WIDGET_PROGRESS) */
    int item_count; /* 0..6 (for CHECKLIST / METRICS) */
    face_widget_item_t items[FACE_WIDGET_MAX_ITEMS];
    uint32_t ttl_ms;
    uint32_t remaining_ms;
    uint32_t bg_rgb;
    uint32_t border_rgb;
    uint32_t fg_rgb;
    uint32_t accent_rgb;
} face_widget_t;

/* Parse widget kind name ("progress", "checklist", "metrics", "none"). */
face_widget_kind_t face_widget_kind_from_name(const char *name);
const char *face_widget_kind_name(face_widget_kind_t kind);

/* Draw the active widget onto an RGB565 frame buffer without obscuring the eyes.
 * Returns the exact dirty rectangle modified (invalid if !w || w->kind == FACE_WIDGET_NONE). */
face_rect_t face_widget_draw(uint16_t *fb, int sw, int sh, const face_widget_t *w);

/* Cached static widget sprite (progress, checklist, or metrics card).
 * Excludes dynamic `ttl_ms`/`remaining_ms` from the cache key so only the thin
 * 4px TTL countdown bar is drawn per frame on top. Pure C99 with injected allocator. */
typedef struct {
    int x0;
    int y0;
    int w;
    int h;
    uint16_t *rgb;
    uint8_t *alpha;
    int ttl_x0;
    int ttl_x1;
    int ttl_y;
    uint32_t track_bg_rgb;
    uint32_t accent_rgb_resolved;
    face_widget_t key;
    int screen_w;
    int screen_h;
    uint32_t gen; /* increments on every static sprite rebuild */
    bool valid;
    void (*free_fn)(void *);
} face_widget_sprite_t;

void face_widget_sprite_init(face_widget_sprite_t *sp);
void face_widget_sprite_free(face_widget_sprite_t *sp);

/* Prepare (or reuse cached) static sprite for widget `w` (ignoring `ttl_ms`/`remaining_ms`).
 * Returns true if valid and ready to blit. */
bool face_widget_sprite_prepare(face_widget_sprite_t *sp, int sw, int sh,
                                const face_widget_t *w,
                                void *(*alloc_fn)(size_t), void (*free_fn)(void *));

/* Draw ONLY the dynamic 4px TTL countdown bar onto `fb` using cached geometry. */
void face_widget_sprite_draw_bar(uint16_t *fb, int sw, int sh,
                                 const face_widget_sprite_t *sp,
                                 uint32_t ttl_ms, uint32_t remaining_ms);

/* Blit prepared static widget sprite via SWAR and overlay the dynamic TTL bar.
 * Returns the exact dirty rectangle modified. */
face_rect_t face_widget_sprite_blit(uint16_t *fb, int sw, int sh,
                                    const face_widget_sprite_t *sp,
                                    const face_widget_t *w);

#ifdef __cplusplus
}
#endif
