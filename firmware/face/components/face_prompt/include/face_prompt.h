/*
 * face_prompt: portable RGB565 interactive dark-glass touch prompt card
 * with title, wrapped UTF-8 body, 1..4 styled pill buttons, and optional
 * countdown timeout bar. Pure C99, tested on the host.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "face_text.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_PROMPT_MAX_BUTTONS 4

typedef struct {
    char id[24];
    char label[32];
    char style[16]; /* "primary", "danger", "neutral" (default) */
} face_prompt_button_t;

typedef struct {
    bool active;
    char id[32];
    char title[64];
    char body[220];
    int button_count; /* 1..4 */
    face_prompt_button_t buttons[FACE_PROMPT_MAX_BUTTONS];
    uint32_t timeout_ms;
    uint32_t remaining_ms;
    uint32_t bg_rgb;
    uint32_t border_rgb;
    uint32_t fg_rgb;
    uint32_t accent_rgb;
} face_prompt_t;

/* Draw the centered interactive dark-glass prompt card onto an RGB565 frame buffer.
 * Returns the exact dirty rectangle modified (invalid if !p || !p->active). */
face_rect_t face_prompt_draw(uint16_t *fb, int sw, int sh, const face_prompt_t *p);

/* Hit-test a touch event at (x, y).
 * Consumes all touches inside the card (returns true); returns false outside.
 * When is_new is true and a button is tapped, populates btn_id_out and btn_lbl_out
 * (if non-NULL and cap > 0). Otherwise clears them to "". */
bool face_prompt_touch(int sw, int sh, const face_prompt_t *p,
                       int x, int y, bool is_new,
                       char *btn_id_out, size_t id_cap,
                       char *btn_lbl_out, size_t lbl_cap);

/* Return the pixel rectangle of button `index` (0..button_count-1) for layout inspection. */
face_rect_t face_prompt_button_rect(int sw, int sh, const face_prompt_t *p, int index);

/* Cached static prompt card sprite (card + shadow + title + body + buttons).
 * Excludes dynamic `remaining_ms` from the cache key so only the thin 6px
 * countdown bar is drawn per frame on top. Pure C99 with injected allocator. */
typedef struct {
    int x0;
    int y0;
    int w;
    int h;
    uint16_t *rgb;
    uint8_t *alpha;
    bool has_bar;
    int bar[4];
    uint32_t track_bg_rgb;
    uint32_t accent_rgb_resolved;
    face_prompt_t key;
    int screen_w;
    int screen_h;
    uint32_t gen; /* increments on every static sprite rebuild */
    bool valid;
    void (*free_fn)(void *);
} face_prompt_sprite_t;

void face_prompt_sprite_init(face_prompt_sprite_t *sp);
void face_prompt_sprite_free(face_prompt_sprite_t *sp);

/* Prepare (or reuse cached) static sprite for prompt `p` (ignoring `remaining_ms`).
 * Returns true if valid and ready to blit. */
bool face_prompt_sprite_prepare(face_prompt_sprite_t *sp, int sw, int sh,
                                const face_prompt_t *p,
                                void *(*alloc_fn)(size_t), void (*free_fn)(void *));

/* Draw ONLY the dynamic 6px countdown progress bar onto `fb` using cached geometry. */
void face_prompt_sprite_draw_bar(uint16_t *fb, int sw, int sh,
                                 const face_prompt_sprite_t *sp,
                                 uint32_t timeout_ms, uint32_t remaining_ms);

/* Blit prepared static prompt sprite via SWAR and overlay the dynamic countdown bar.
 * Returns the exact dirty rectangle modified. */
face_rect_t face_prompt_sprite_blit(uint16_t *fb, int sw, int sh,
                                    const face_prompt_sprite_t *sp,
                                    const face_prompt_t *p);

#ifdef __cplusplus
}
#endif
