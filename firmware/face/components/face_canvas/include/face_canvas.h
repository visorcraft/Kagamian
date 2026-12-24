/*
 * face_canvas: portable RGB565 Shared Tactile Canvas & Desk Vision Annotation
 * component supporting finger drawing, animated AI pen strokes, spatial
 * callouts (arrow, box, circle, pin), tactile toolbar, and JSON export.
 *
 * Pure C99, zero internal dynamic allocation, tiny stack usage.
 * Depends only on face_text and standard C math.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "face_text.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_CANVAS_MAX_USER_STROKES 48
#define FACE_CANVAS_MAX_USER_POINTS  1024
#define FACE_CANVAS_MAX_AI_STROKES   32
#define FACE_CANVAS_MAX_AI_POINTS    1024
#define FACE_CANVAS_MAX_CALLOUTS     16
#define FACE_CANVAS_PALETTE_COUNT    5

#define FACE_CANVAS_TITLE_LEN        64
#define FACE_CANVAS_LABEL_LEN        48

typedef enum {
    FACE_CANVAS_OFF      = 0, /* "none" */
    FACE_CANVAS_DRAW     = 1, /* "draw"     - dark-slate sketchpad */
    FACE_CANVAS_ANNOTATE = 2, /* "annotate" - frozen camera photo backdrop */
} face_canvas_mode_t;

typedef enum {
    FACE_CANVAS_CALLOUT_ARROW  = 0, /* "arrow":  from (x,y) to (tx,ty) */
    FACE_CANVAS_CALLOUT_BOX    = 1, /* "box":    rect (x,y,w,h) */
    FACE_CANVAS_CALLOUT_CIRCLE = 2, /* "circle": center (x,y), radius w */
    FACE_CANVAS_CALLOUT_PIN    = 3, /* "pin":    marker at (x,y) */
} face_canvas_callout_kind_t;

typedef enum {
    FACE_CANVAS_ACT_NONE   = 0,
    FACE_CANVAS_ACT_REDRAW = 1,
    FACE_CANVAS_ACT_SEND   = 2,
    FACE_CANVAS_ACT_EXIT   = 3,
} face_canvas_action_t;

typedef enum {
    FACE_CANVAS_BTN_COLOR = 0,
    FACE_CANVAS_BTN_UNDO  = 1,
    FACE_CANVAS_BTN_CLEAR = 2,
    FACE_CANVAS_BTN_SEND  = 3,
    FACE_CANVAS_BTN_EXIT  = 4,
    FACE_CANVAS_BTN_COUNT = 5,
} face_canvas_btn_t;

typedef struct {
    int16_t x;
    int16_t y;
} face_canvas_pt_t;

typedef struct {
    uint16_t start_idx;
    uint16_t count;
    uint16_t color; /* RGB565 */
    uint8_t width;  /* stroke radius in px (default 4) */
} face_canvas_stroke_t;

typedef struct {
    uint16_t start_idx;
    uint16_t count;
    uint16_t drawn_pts; /* animation progress: 0..count */
    float drawn_f;      /* fractional point progress */
    uint16_t color;     /* RGB565 */
    uint8_t width;      /* stroke radius in px */
    bool animate;
} face_canvas_ai_stroke_t;

typedef struct {
    face_canvas_callout_kind_t kind;
    int16_t x;
    int16_t y;
    int16_t tx;
    int16_t ty;
    int16_t w;
    int16_t h;
    uint16_t color; /* RGB565; 0 = default accent */
    const char *label;
} face_canvas_callout_spec_t;

typedef struct {
    bool used;
    face_canvas_callout_kind_t kind;
    int16_t x;
    int16_t y;
    int16_t tx;
    int16_t ty;
    int16_t w;
    int16_t h;
    uint16_t color;
    char label[FACE_CANVAS_LABEL_LEN];
} face_canvas_callout_t;

typedef struct {
    face_canvas_mode_t mode;
    char title[FACE_CANVAS_TITLE_LEN];
    int view_w;
    int view_h;

    /* Optional caller-owned RGB565 backdrop for FACE_CANVAS_ANNOTATE */
    const uint16_t *bg_rgb565;
    int bg_w;
    int bg_h;
    bool has_photo;

    /* Ink & drawing state */
    int ink_index; /* 0..FACE_CANVAS_PALETTE_COUNT-1 */
    uint8_t brush_width;
    bool drawing;
    int active_stroke_idx;

    /* User finger strokes (zero-malloc pooled storage) */
    face_canvas_stroke_t user_strokes[FACE_CANVAS_MAX_USER_STROKES];
    int user_stroke_count;
    face_canvas_pt_t user_pts[FACE_CANVAS_MAX_USER_POINTS];
    int user_pt_count;

    /* AI animated strokes (zero-malloc pooled storage) */
    face_canvas_ai_stroke_t ai_strokes[FACE_CANVAS_MAX_AI_STROKES];
    int ai_stroke_count;
    face_canvas_pt_t ai_pts[FACE_CANVAS_MAX_AI_POINTS];
    int ai_pt_count;

    /* Animated AI pen cursor */
    bool pen_active;
    float pen_x;
    float pen_y;
    uint16_t pen_color;
    float anim_s;

    /* Spatial callouts */
    face_canvas_callout_t callouts[FACE_CANVAS_MAX_CALLOUTS];
    int callout_count;
} face_canvas_t;

/* Color & enum helpers */
uint16_t face_canvas_rgb_to_565(uint32_t rgb);
uint16_t face_canvas_palette_color(int index);
uint32_t face_canvas_palette_rgb24(int index);
const char *face_canvas_palette_name(int index);

face_canvas_mode_t face_canvas_mode_from_name(const char *name);
const char *face_canvas_mode_name(face_canvas_mode_t mode);

face_canvas_callout_kind_t face_canvas_callout_kind_from_name(const char *name);
const char *face_canvas_callout_kind_name(face_canvas_callout_kind_t kind);

/* Lifecycle & configuration */
void face_canvas_init(face_canvas_t *c);
void face_canvas_set_viewport(face_canvas_t *c, int w, int h);
void face_canvas_set_mode(face_canvas_t *c, face_canvas_mode_t mode, const char *title);
void face_canvas_set_backdrop(face_canvas_t *c, const uint16_t *bg_rgb565, int bg_w, int bg_h);

/* Ink & clear controls */
void face_canvas_set_ink(face_canvas_t *c, int palette_idx);
void face_canvas_cycle_ink(face_canvas_t *c);
bool face_canvas_undo(face_canvas_t *c);
void face_canvas_clear_user(face_canvas_t *c);
void face_canvas_clear_ai(face_canvas_t *c);
void face_canvas_clear_callouts(face_canvas_t *c);
void face_canvas_clear_all(face_canvas_t *c);

/* AI strokes & spatial callouts */
int face_canvas_add_ai_stroke(face_canvas_t *c, const face_canvas_pt_t *pts, int count,
                              uint16_t color, uint8_t width, bool animate);
int face_canvas_add_callout(face_canvas_t *c, const face_canvas_callout_spec_t *spec);
bool face_canvas_is_animating(const face_canvas_t *c);

/* Animation tick & RGB565 rendering.
 * `bg_rgb565` optionally overrides the stored backdrop for this draw (w*h RGB565),
 * or pass NULL to use stored backdrop (ANNOTATE) or dark-slate sketchpad (DRAW). */
void face_canvas_tick(face_canvas_t *c, uint32_t dt_ms);
void face_canvas_draw(face_canvas_t *c, uint16_t *fb, int w, int h,
                      const uint16_t *bg_rgb565);

/* Toolbar geometry inspection */
face_rect_t face_canvas_toolbar_rect(int sw, int sh);
face_rect_t face_canvas_button_rect(int sw, int sh, face_canvas_btn_t btn);

/* Touch interaction */
face_canvas_action_t face_canvas_touch_down(face_canvas_t *c, int x, int y);
face_canvas_action_t face_canvas_touch_move(face_canvas_t *c, int x, int y);
face_canvas_action_t face_canvas_touch_up(face_canvas_t *c, int x, int y);

/* Bounds-checked JSON serializers.
 * Return byte length written (excluding NUL), or -1 on error / truncation. */
int face_canvas_status_json(const face_canvas_t *c, char *buf, size_t cap);
int face_canvas_export_json(const face_canvas_t *c, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
