/*
 * face_render: draws a face described by face_params_t into a 16-bit colour buffer.
 *
 * Portable C99. No dependency on the board, so the same code runs in tests on
 * a computer and in the firmware.
 *
 * Everything on the face is an anti-aliased polygon: filled shapes are
 * polygons, lines are polygons around a path. Polygons are filled scanline by
 * scanline with four vertical sub-samples per pixel, which gives smooth edges
 * at a small, predictable cost per pixel.
 *
 * The picture is drawn in two layers:
 *   - the "plate": the background, rebuilt only when its colour accent changes
 *   - the face: the disc and everything on it, redrawn whenever the face moves
 * fr_draw_update() therefore only restores the face's area from the plate and
 * draws the face again; the rest of the screen is never touched.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "face_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct face_renderer face_renderer_t;

typedef struct {
    long pixels;    /* pixels blended by the last draw */
    int changed;    /* 1 if the last update drew anything */
    bool full_frame_copied; /* true if the last draw copied the entire plate */
    int64_t plate_us;   /* time spent on background and plate in the last update */
    int64_t background_us; /* of that, rebuilding the background */
    int64_t disc_us;    /* of that, composing the disc into the plate */
    int64_t restore_us; /* time spent putting back earlier drawings */
    int64_t draw_us;    /* time spent drawing the features */
    /* Time spent on each group of features in the last draw: blush, eyes,
     * eyebrows, mouth, mark. Filled when a time source was given. */
    int64_t part_us[5];
} fr_stats_t;

/* Let the renderer measure its phases. Without a time source the times stay 0. */
void fr_set_microseconds(int64_t (*microseconds)(void));

typedef enum {
    FACE_HEAD_CIRCLE = 0,
    FACE_HEAD_SQUIRCLE,
    FACE_HEAD_CAT,
    FACE_HEAD_ROBOT,
    FACE_HEAD_BLOB,
    FACE_HEAD_NONE,
} face_head_shape_t;

typedef enum {
    FACE_EYE_ROUND = 0,
    FACE_EYE_LED,
    FACE_EYE_ANIME,
    FACE_EYE_PIXEL,
    FACE_EYE_CAT,
} face_eye_style_t;

typedef enum {
    FACE_MOUTH_CLASSIC = 0,
    FACE_MOUTH_CAT,
    FACE_MOUTH_WAVE,
    FACE_MOUTH_PIXEL,
    FACE_MOUTH_MINIMAL,
} face_mouth_style_t;

typedef enum {
    FACE_BROW_CLASSIC = 0,
    FACE_BROW_THICK,
    FACE_BROW_NONE,
} face_brow_style_t;

typedef enum {
    FACE_BG_GRADIENT = 0,
    FACE_BG_SCANLINES,
    FACE_BG_GRID,
    FACE_BG_STARS,
} face_bg_fx_t;

typedef struct {
    uint32_t bg_top;
    uint32_t bg_bottom;
    uint32_t glow_color;
    face_bg_fx_t bg_fx;

    face_head_shape_t head_shape;
    uint32_t face_color;
    uint32_t rim_color;
    uint32_t feature_color;
    uint32_t highlight_color;
    uint32_t blush_color;
    uint32_t mouth_fill_color;
    uint32_t tongue_color;
    uint32_t accent_color;
    uint32_t mark_blue_color;
    uint32_t mark_red_color;
    uint32_t heart_color;
    uint32_t heart_edge_color;
    uint32_t star_color;
    uint32_t star_edge_color;

    uint32_t bubble_bg;
    uint32_t bubble_border;
    uint32_t bubble_fg;

    face_eye_style_t eye_style;
    face_mouth_style_t mouth_style;
    face_brow_style_t brow_style;

    float head_scale;
    float eye_spacing;
    float eye_y;
    float eye_radius;
    float brow_y;
    float mouth_y;
    float mouth_width;
    float blush_x;
    float blush_y;

    uint8_t show_antenna;
    uint8_t show_whiskers;
    uint8_t show_ear_inner;
    uint8_t show_nose;
    uint8_t feature_glow;
} face_theme_t;

/* Populate a theme with the built-in classic yellow smiley defaults. */
void face_theme_init_default(face_theme_t *theme);

/* Apply a visual theme to the renderer and rebuild its cached sprites/plates. */
void fr_set_theme(face_renderer_t *renderer, const face_theme_t *theme);

/* Create a renderer for a screen of the given size. Returns NULL without memory.
 * By default one frame buffer is assumed; see fr_set_buffer_count(). */
face_renderer_t *fr_create(int width, int height);
void fr_destroy(face_renderer_t *renderer);

/* Tell the renderer that "count" frame buffers take turns being shown and
 * drawn into (as on the board, which uses two). A change of the background or
 * of the features' layout must then be applied to every buffer in turn. */
void fr_set_buffer_count(face_renderer_t *renderer, int count);

/* Provide the allocator for the renderer's per-pixel scratch buffers. On a
 * board, memory that is fast to reach makes drawing faster. By default the
 * standard allocator is used. Call before fr_create(). */
void fr_set_allocator(void *(*allocate)(size_t bytes), void (*release)(void *memory));

/* Draw the whole picture: background and face. */
void fr_draw_full(face_renderer_t *renderer, const face_params_t *face, uint16_t *pixels);

/* Draw only what is needed to show `face` after the face drawn before. Draws
 * nothing at all if `face` is identical to the previous one. */
void fr_draw_update(face_renderer_t *renderer, const face_params_t *face, uint16_t *pixels);

/* Copy a rectangle from the cached plate back into `pixels` (for clearing
 * temporary overlays such as speech bubbles without redrawing the whole screen). */
void fr_restore_rect(face_renderer_t *renderer, uint16_t *pixels, int x0, int y0, int x1, int y1);

/* Mark the cached previous pose dirty so the next fr_draw_update() redraws
 * features even when the pose did not change. */
void fr_force_redraw(face_renderer_t *renderer);

fr_stats_t fr_get_stats(const face_renderer_t *renderer);

/* A colour as 24-bit RGB, for tests. */
uint32_t fr_unpack_rgb565(uint16_t pixel);

#ifdef __cplusplus
}
#endif
