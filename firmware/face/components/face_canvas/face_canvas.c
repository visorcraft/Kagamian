/*
 * face_canvas: portable RGB565 Shared Tactile Canvas & Desk Vision Annotation.
 *
 * Pure C99, zero internal malloc, tiny stack usage.
 */
#include "face_canvas.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define CANVAS_DEFAULT_W      1024
#define CANVAS_DEFAULT_H      600
#define CANVAS_DEFAULT_BRUSH  4
#define CANVAS_MIN_PT_STEP2   9    /* >= 3 px between recorded finger points */
#define CANVAS_AI_PTS_PER_SEC 26.0f

static const uint32_t s_palette_rgb[FACE_CANVAS_PALETTE_COUNT] = {
    0x38BDF8u, /* 0: cyan */
    0xFBBF24u, /* 1: amber */
    0xFB7185u, /* 2: rose */
    0x34D399u, /* 3: emerald */
    0xF8FAFCu, /* 4: white */
};

static const char *const s_palette_names[FACE_CANVAS_PALETTE_COUNT] = {
    "cyan", "amber", "rose", "emerald", "white"
};

/* ---- Utility helpers ---- */

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    while (*a != '\0' && *b != '\0') {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0');
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

uint16_t face_canvas_rgb_to_565(uint32_t rgb)
{
    const int r = (int)((rgb >> 16) & 0xFFu);
    const int g = (int)((rgb >> 8) & 0xFFu);
    const int b = (int)(rgb & 0xFFu);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static uint32_t rgb565_to_24(uint16_t c)
{
    const uint32_t r5 = (uint32_t)((c >> 11) & 0x1Fu);
    const uint32_t g6 = (uint32_t)((c >> 5) & 0x3Fu);
    const uint32_t b5 = (uint32_t)(c & 0x1Fu);
    const uint32_t r8 = (r5 << 3) | (r5 >> 2);
    const uint32_t g8 = (g6 << 2) | (g6 >> 4);
    const uint32_t b8 = (b5 << 3) | (b5 >> 2);
    return (r8 << 16) | (g8 << 8) | b8;
}

static uint16_t blend565(uint16_t dst, uint16_t src, int alpha)
{
    if (alpha <= 0) return dst;
    if (alpha >= 255) return src;
    const int dr = (dst >> 11) & 0x1F;
    const int dg = (dst >> 5) & 0x3F;
    const int db = dst & 0x1F;
    const int sr = (src >> 11) & 0x1F;
    const int sg = (src >> 5) & 0x3F;
    const int sb = src & 0x1F;
    const int r = dr + (((sr - dr) * alpha) >> 8);
    const int g = dg + (((sg - dg) * alpha) >> 8);
    const int b = db + (((sb - db) * alpha) >> 8);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static void plot_pixel(uint16_t *fb, int sw, int sh, int px, int py, uint16_t col, int alpha)
{
    if (px < 0 || py < 0 || px >= sw || py >= sh || alpha <= 0) return;
    uint16_t *p = &fb[(size_t)py * (size_t)sw + (size_t)px];
    *p = blend565(*p, col, alpha);
}

uint16_t face_canvas_palette_color(int p_idx)
{
    const int safe = ((p_idx % FACE_CANVAS_PALETTE_COUNT) + FACE_CANVAS_PALETTE_COUNT) %
                     FACE_CANVAS_PALETTE_COUNT;
    return face_canvas_rgb_to_565(s_palette_rgb[safe]);
}

uint32_t face_canvas_palette_rgb24(int p_idx)
{
    const int safe = ((p_idx % FACE_CANVAS_PALETTE_COUNT) + FACE_CANVAS_PALETTE_COUNT) %
                     FACE_CANVAS_PALETTE_COUNT;
    return s_palette_rgb[safe];
}

const char *face_canvas_palette_name(int p_idx)
{
    const int safe = ((p_idx % FACE_CANVAS_PALETTE_COUNT) + FACE_CANVAS_PALETTE_COUNT) %
                     FACE_CANVAS_PALETTE_COUNT;
    return s_palette_names[safe];
}

face_canvas_mode_t face_canvas_mode_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') return FACE_CANVAS_OFF;
    if (str_eq_ci(name, "draw") || str_eq_ci(name, "sketch")) return FACE_CANVAS_DRAW;
    if (str_eq_ci(name, "annotate") || str_eq_ci(name, "photo")) return FACE_CANVAS_ANNOTATE;
    return FACE_CANVAS_OFF;
}

const char *face_canvas_mode_name(face_canvas_mode_t mode)
{
    switch (mode) {
    case FACE_CANVAS_DRAW:     return "draw";
    case FACE_CANVAS_ANNOTATE: return "annotate";
    default:                   return "none";
    }
}

face_canvas_callout_kind_t face_canvas_callout_kind_from_name(const char *name)
{
    if (str_eq_ci(name, "arrow"))  return FACE_CANVAS_CALLOUT_ARROW;
    if (str_eq_ci(name, "box"))    return FACE_CANVAS_CALLOUT_BOX;
    if (str_eq_ci(name, "circle")) return FACE_CANVAS_CALLOUT_CIRCLE;
    if (str_eq_ci(name, "pin"))    return FACE_CANVAS_CALLOUT_PIN;
    return FACE_CANVAS_CALLOUT_PIN;
}

const char *face_canvas_callout_kind_name(face_canvas_callout_kind_t kind)
{
    switch (kind) {
    case FACE_CANVAS_CALLOUT_ARROW:  return "arrow";
    case FACE_CANVAS_CALLOUT_BOX:    return "box";
    case FACE_CANVAS_CALLOUT_CIRCLE: return "circle";
    case FACE_CANVAS_CALLOUT_PIN:    return "pin";
    default:                         return "pin";
    }
}

/* ---- Lifecycle & controls ---- */

void face_canvas_init(face_canvas_t *c)
{
    if (c == NULL) return;
    memset(c, 0, sizeof(*c));
    c->mode = FACE_CANVAS_OFF;
    c->view_w = CANVAS_DEFAULT_W;
    c->view_h = CANVAS_DEFAULT_H;
    c->ink_index = 0;
    c->brush_width = CANVAS_DEFAULT_BRUSH;
    c->active_stroke_idx = -1;
}

void face_canvas_set_viewport(face_canvas_t *c, int w, int h)
{
    if (c == NULL || w <= 0 || h <= 0) return;
    c->view_w = w;
    c->view_h = h;
}

void face_canvas_set_mode(face_canvas_t *c, face_canvas_mode_t mode, const char *title)
{
    if (c == NULL) return;
    c->mode = mode;
    if (title != NULL) {
        copy_str(c->title, sizeof(c->title), title);
    }
    if (mode == FACE_CANVAS_OFF) {
        c->drawing = false;
        c->active_stroke_idx = -1;
    }
}

void face_canvas_set_backdrop(face_canvas_t *c, const uint16_t *bg_rgb565, int bg_w, int bg_h)
{
    if (c == NULL) return;
    if (bg_rgb565 != NULL && bg_w > 0 && bg_h > 0) {
        c->bg_rgb565 = bg_rgb565;
        c->bg_w = bg_w;
        c->bg_h = bg_h;
        c->has_photo = true;
    } else {
        c->bg_rgb565 = NULL;
        c->bg_w = 0;
        c->bg_h = 0;
        c->has_photo = false;
    }
}

void face_canvas_set_ink(face_canvas_t *c, int palette_idx)
{
    if (c == NULL) return;
    c->ink_index = ((palette_idx % FACE_CANVAS_PALETTE_COUNT) + FACE_CANVAS_PALETTE_COUNT) %
                   FACE_CANVAS_PALETTE_COUNT;
}

void face_canvas_cycle_ink(face_canvas_t *c)
{
    if (c == NULL) return;
    c->ink_index = (c->ink_index + 1) % FACE_CANVAS_PALETTE_COUNT;
}

bool face_canvas_undo(face_canvas_t *c)
{
    if (c == NULL || c->user_stroke_count <= 0) return false;
    c->drawing = false;
    c->active_stroke_idx = -1;
    c->user_stroke_count--;
    const face_canvas_stroke_t *last = &c->user_strokes[c->user_stroke_count];
    if ((int)last->start_idx <= c->user_pt_count) {
        c->user_pt_count = (int)last->start_idx;
    } else {
        c->user_pt_count = 0;
    }
    return true;
}

void face_canvas_clear_user(face_canvas_t *c)
{
    if (c == NULL) return;
    c->drawing = false;
    c->active_stroke_idx = -1;
    c->user_stroke_count = 0;
    c->user_pt_count = 0;
}

void face_canvas_clear_ai(face_canvas_t *c)
{
    if (c == NULL) return;
    c->ai_stroke_count = 0;
    c->ai_pt_count = 0;
    c->pen_active = false;
}

void face_canvas_clear_callouts(face_canvas_t *c)
{
    if (c == NULL) return;
    memset(c->callouts, 0, sizeof(c->callouts));
    c->callout_count = 0;
}

void face_canvas_clear_all(face_canvas_t *c)
{
    if (c == NULL) return;
    face_canvas_clear_user(c);
    face_canvas_clear_ai(c);
    face_canvas_clear_callouts(c);
}

int face_canvas_add_ai_stroke(face_canvas_t *c, const face_canvas_pt_t *pts, int count,
                              uint16_t color, uint8_t width, bool animate)
{
    if (c == NULL || pts == NULL || count <= 0) return -1;
    if (c->ai_stroke_count >= FACE_CANVAS_MAX_AI_STROKES) return -1;
    const int avail = FACE_CANVAS_MAX_AI_POINTS - c->ai_pt_count;
    if (avail <= 0) return -1;

    int take = count;
    if (take > avail) take = avail;

    const int sidx = c->ai_stroke_count;
    face_canvas_ai_stroke_t *st = &c->ai_strokes[sidx];
    st->start_idx = (uint16_t)c->ai_pt_count;
    st->count = (uint16_t)take;
    st->color = (color != 0u) ? color : face_canvas_rgb_to_565(0x38BDF8u);
    st->width = (width > 0u) ? width : (uint8_t)CANVAS_DEFAULT_BRUSH;
    st->animate = animate;
    if (animate) {
        st->drawn_pts = 0u;
        st->drawn_f = 0.0f;
    } else {
        st->drawn_pts = (uint16_t)take;
        st->drawn_f = (float)take;
    }

    memcpy(&c->ai_pts[c->ai_pt_count], pts, (size_t)take * sizeof(face_canvas_pt_t));
    c->ai_pt_count += take;
    c->ai_stroke_count++;
    return sidx;
}

int face_canvas_add_callout(face_canvas_t *c, const face_canvas_callout_spec_t *spec)
{
    if (c == NULL || spec == NULL) return -1;
    if (c->callout_count >= FACE_CANVAS_MAX_CALLOUTS) return -1;

    const int idx = c->callout_count;
    face_canvas_callout_t *co = &c->callouts[idx];
    memset(co, 0, sizeof(*co));
    co->used = true;
    co->kind = spec->kind;
    co->x = spec->x;
    co->y = spec->y;
    co->tx = spec->tx;
    co->ty = spec->ty;
    co->w = spec->w;
    co->h = spec->h;
    co->color = (spec->color != 0u) ? spec->color : face_canvas_rgb_to_565(0xFBBF24u);
    if (spec->label != NULL) {
        copy_str(co->label, sizeof(co->label), spec->label);
    }
    c->callout_count++;
    return idx;
}

bool face_canvas_is_animating(const face_canvas_t *c)
{
    if (c == NULL || c->mode == FACE_CANVAS_OFF) return false;
    for (int i = 0; i < c->ai_stroke_count; i++) {
        const face_canvas_ai_stroke_t *st = &c->ai_strokes[i];
        if (st->animate && st->drawn_pts < st->count) {
            return true;
        }
    }
    return false;
}

/* ---- AI stroke animation tick ---- */

void face_canvas_tick(face_canvas_t *c, uint32_t dt_ms)
{
    if (c == NULL || dt_ms == 0u || c->mode == FACE_CANVAS_OFF) return;

    const float dt = clampf((float)dt_ms * 0.001f, 0.0f, 5.0f);
    c->anim_s += dt;

    float pts_budget = dt * CANVAS_AI_PTS_PER_SEC;
    c->pen_active = false;

    for (int i = 0; i < c->ai_stroke_count; i++) {
        face_canvas_ai_stroke_t *st = &c->ai_strokes[i];
        if (!st->animate || st->count == 0u || st->drawn_pts >= st->count) {
            continue;
        }
        /* Ensure at least the first point appears immediately as pen lands */
        if (st->drawn_f < 1.0f) {
            st->drawn_f = 1.0f;
        }
        const float rem = (float)st->count - st->drawn_f;
        if (pts_budget >= rem) {
            pts_budget -= rem;
            st->drawn_f = (float)st->count;
            st->drawn_pts = st->count;
            /* Keep cursor briefly at end if this was the last stroke */
            const int last_pt = (int)st->start_idx + (int)st->count - 1;
            if (last_pt >= 0 && last_pt < c->ai_pt_count) {
                c->pen_x = (float)c->ai_pts[last_pt].x;
                c->pen_y = (float)c->ai_pts[last_pt].y;
                c->pen_color = st->color;
            }
            continue;
        }

        st->drawn_f += pts_budget;
        pts_budget = 0.0f;
        int whole = (int)floorf(st->drawn_f);
        if (whole < 1) whole = 1;
        if (whole > (int)st->count) whole = (int)st->count;
        st->drawn_pts = (uint16_t)whole;

        /* Compute smoothly interpolated glowing pen cursor position */
        const int idx0 = (int)st->start_idx + whole - 1;
        const int idx1 = (whole < (int)st->count) ? (idx0 + 1) : idx0;
        const float frac = clampf(st->drawn_f - (float)whole, 0.0f, 1.0f);
        if (idx0 >= 0 && idx1 < c->ai_pt_count) {
            c->pen_x = (float)c->ai_pts[idx0].x +
                       ((float)c->ai_pts[idx1].x - (float)c->ai_pts[idx0].x) * frac;
            c->pen_y = (float)c->ai_pts[idx0].y +
                       ((float)c->ai_pts[idx1].y - (float)c->ai_pts[idx0].y) * frac;
            c->pen_color = st->color;
            c->pen_active = true;
        }
        break;
    }
}

/* ---- Toolbar layout & touch handling ---- */

face_rect_t face_canvas_toolbar_rect(int sw, int sh)
{
    face_rect_t r = { 0, 0, 0, 0, false };
    if (sw <= 0 || sh <= 0) return r;
    const int bar_h = clampi(sh / 10, 44, 62);
    const int margin_x = clampi(sw / 16, 10, 64);
    r.x0 = margin_x;
    r.x1 = sw - margin_x;
    r.y1 = sh - 8;
    r.y0 = clampi(r.y1 - bar_h, 0, r.y1);
    r.valid = (r.x1 > r.x0 && r.y1 > r.y0);
    return r;
}

face_rect_t face_canvas_button_rect(int sw, int sh, face_canvas_btn_t btn)
{
    face_rect_t r = { 0, 0, 0, 0, false };
    if (btn < 0 || btn >= FACE_CANVAS_BTN_COUNT) return r;
    const face_rect_t bar = face_canvas_toolbar_rect(sw, sh);
    if (!bar.valid) return r;

    const int pad_x = 10;
    const int gap = 10;
    const int avail_w = (bar.x1 - bar.x0) - pad_x * 2 - gap * (FACE_CANVAS_BTN_COUNT - 1);
    if (avail_w <= FACE_CANVAS_BTN_COUNT) return r;
    const int btn_w = avail_w / FACE_CANVAS_BTN_COUNT;

    r.x0 = bar.x0 + pad_x + (int)btn * (btn_w + gap);
    r.x1 = r.x0 + btn_w;
    r.y0 = bar.y0 + 7;
    r.y1 = bar.y1 - 7;
    r.valid = (r.x1 > r.x0 && r.y1 > r.y0);
    return r;
}

static bool rect_contains(face_rect_t r, int x, int y, int pad)
{
    if (!r.valid) return false;
    return (x >= r.x0 - pad && x < r.x1 + pad && y >= r.y0 - pad && y < r.y1 + pad);
}

face_canvas_action_t face_canvas_touch_down(face_canvas_t *c, int x, int y)
{
    if (c == NULL || c->mode == FACE_CANVAS_OFF) return FACE_CANVAS_ACT_NONE;
    const int vw = (c->view_w > 0) ? c->view_w : CANVAS_DEFAULT_W;
    const int vh = (c->view_h > 0) ? c->view_h : CANVAS_DEFAULT_H;

    /* Check bottom tactile toolbar buttons first */
    const face_rect_t bar = face_canvas_toolbar_rect(vw, vh);
    if (rect_contains(bar, x, y, 4)) {
        c->drawing = false;
        c->active_stroke_idx = -1;
        for (int b = 0; b < FACE_CANVAS_BTN_COUNT; b++) {
            const face_rect_t br = face_canvas_button_rect(vw, vh, (face_canvas_btn_t)b);
            if (!rect_contains(br, x, y, 4)) continue;
            switch ((face_canvas_btn_t)b) {
            case FACE_CANVAS_BTN_COLOR:
                face_canvas_cycle_ink(c);
                return FACE_CANVAS_ACT_REDRAW;
            case FACE_CANVAS_BTN_UNDO:
                return face_canvas_undo(c) ? FACE_CANVAS_ACT_REDRAW : FACE_CANVAS_ACT_NONE;
            case FACE_CANVAS_BTN_CLEAR:
                if (c->user_stroke_count > 0) {
                    face_canvas_clear_user(c);
                    return FACE_CANVAS_ACT_REDRAW;
                }
                if (c->ai_stroke_count > 0 || c->callout_count > 0) {
                    face_canvas_clear_ai(c);
                    face_canvas_clear_callouts(c);
                    return FACE_CANVAS_ACT_REDRAW;
                }
                return FACE_CANVAS_ACT_NONE;
            case FACE_CANVAS_BTN_SEND:
                return FACE_CANVAS_ACT_SEND;
            case FACE_CANVAS_BTN_EXIT:
                return FACE_CANVAS_ACT_EXIT;
            default:
                break;
            }
        }
        return FACE_CANVAS_ACT_NONE;
    }

    /* Begin a new finger stroke inside the drawable canvas */
    if (c->user_stroke_count >= FACE_CANVAS_MAX_USER_STROKES ||
        c->user_pt_count >= FACE_CANVAS_MAX_USER_POINTS) {
        c->drawing = false;
        c->active_stroke_idx = -1;
        return FACE_CANVAS_ACT_NONE;
    }

    const int max_draw_y = (bar.valid && bar.y0 > 8) ? (bar.y0 - 4) : (vh - 1);
    const int cx = clampi(x, 0, vw - 1);
    const int cy = clampi(y, 0, max_draw_y);

    const int sidx = c->user_stroke_count;
    face_canvas_stroke_t *st = &c->user_strokes[sidx];
    st->start_idx = (uint16_t)c->user_pt_count;
    st->count = 1u;
    st->color = face_canvas_palette_color(c->ink_index);
    st->width = (c->brush_width > 0u) ? c->brush_width : (uint8_t)CANVAS_DEFAULT_BRUSH;

    c->user_pts[c->user_pt_count].x = (int16_t)cx;
    c->user_pts[c->user_pt_count].y = (int16_t)cy;
    c->user_pt_count++;
    c->user_stroke_count++;

    c->drawing = true;
    c->active_stroke_idx = sidx;
    return FACE_CANVAS_ACT_REDRAW;
}

face_canvas_action_t face_canvas_touch_move(face_canvas_t *c, int x, int y)
{
    if (c == NULL || c->mode == FACE_CANVAS_OFF || !c->drawing) return FACE_CANVAS_ACT_NONE;
    if (c->active_stroke_idx < 0 || c->active_stroke_idx >= c->user_stroke_count) {
        c->drawing = false;
        return FACE_CANVAS_ACT_NONE;
    }
    if (c->user_pt_count >= FACE_CANVAS_MAX_USER_POINTS) {
        return FACE_CANVAS_ACT_NONE;
    }

    const int vw = (c->view_w > 0) ? c->view_w : CANVAS_DEFAULT_W;
    const int vh = (c->view_h > 0) ? c->view_h : CANVAS_DEFAULT_H;
    const face_rect_t bar = face_canvas_toolbar_rect(vw, vh);
    const int max_draw_y = (bar.valid && bar.y0 > 8) ? (bar.y0 - 4) : (vh - 1);
    const int cx = clampi(x, 0, vw - 1);
    const int cy = clampi(y, 0, max_draw_y);

    face_canvas_stroke_t *st = &c->user_strokes[c->active_stroke_idx];
    const int last_idx = (int)st->start_idx + (int)st->count - 1;
    if (last_idx >= 0 && last_idx < c->user_pt_count) {
        const int dx = cx - (int)c->user_pts[last_idx].x;
        const int dy = cy - (int)c->user_pts[last_idx].y;
        if (dx * dx + dy * dy < CANVAS_MIN_PT_STEP2) {
            return FACE_CANVAS_ACT_NONE;
        }
    }

    c->user_pts[c->user_pt_count].x = (int16_t)cx;
    c->user_pts[c->user_pt_count].y = (int16_t)cy;
    c->user_pt_count++;
    st->count++;
    return FACE_CANVAS_ACT_REDRAW;
}

face_canvas_action_t face_canvas_touch_up(face_canvas_t *c, int x, int y)
{
    if (c == NULL || c->mode == FACE_CANVAS_OFF) return FACE_CANVAS_ACT_NONE;
    if (!c->drawing) return FACE_CANVAS_ACT_NONE;
    (void)face_canvas_touch_move(c, x, y);
    c->drawing = false;
    c->active_stroke_idx = -1;
    return FACE_CANVAS_ACT_REDRAW;
}

/* ---- RGB565 vector drawing primitives ---- */

static void fill_rrect(uint16_t *fb, int sw, int sh,
                       int bx0, int by0, int bx1, int by1, int rad,
                       uint32_t fill_rgb, int fill_a,
                       uint32_t border_rgb, int border_a, int border_w)
{
    const int rx0 = clampi(bx0, 0, sw);
    const int ry0 = clampi(by0, 0, sh);
    const int rx1 = clampi(bx1, rx0, sw);
    const int ry1 = clampi(by1, ry0, sh);
    if (rx1 <= rx0 || ry1 <= ry0) return;

    const int rw = bx1 - bx0;
    const int rh = by1 - by0;
    if (rad * 2 > rw) rad = rw / 2;
    if (rad * 2 > rh) rad = rh / 2;
    if (rad < 0) rad = 0;

    const uint16_t fcol = face_canvas_rgb_to_565(fill_rgb);
    const uint16_t bcol = face_canvas_rgb_to_565(border_rgb);
    const float r_out = (float)rad;
    const float r_in = (float)(rad - border_w);

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const int dy_top = (by0 + rad) - py;
        const int dy_bot = py - (by1 - 1 - rad);
        const int cy_off = (dy_top > 0) ? dy_top : ((dy_bot > 0) ? dy_bot : 0);

        if (cy_off == 0) {
            const int ix0 = clampi(bx0 + border_w, rx0, rx1);
            const int ix1 = clampi(bx1 - border_w, ix0, rx1);
            const bool tb = (py < by0 + border_w || py >= by1 - border_w);
            if (tb && border_w > 0 && border_a > 0) {
                for (int px = rx0; px < rx1; px++) row[px] = blend565(row[px], bcol, border_a);
            } else {
                if (border_w > 0 && border_a > 0) {
                    for (int px = rx0; px < ix0; px++) row[px] = blend565(row[px], bcol, border_a);
                    for (int px = ix1; px < rx1; px++) row[px] = blend565(row[px], bcol, border_a);
                }
                if (fill_a > 0) {
                    for (int px = ix0; px < ix1; px++) row[px] = blend565(row[px], fcol, fill_a);
                }
            }
            continue;
        }

        for (int px = rx0; px < rx1; px++) {
            const int dx_l = (bx0 + rad) - px;
            const int dx_r = px - (bx1 - 1 - rad);
            const int cx_off = (dx_l > 0) ? dx_l : ((dx_r > 0) ? dx_r : 0);
            if (cx_off == 0) {
                const bool edge = (py < by0 + border_w || py >= by1 - border_w);
                if (edge && border_w > 0 && border_a > 0) {
                    row[px] = blend565(row[px], bcol, border_a);
                } else if (fill_a > 0) {
                    row[px] = blend565(row[px], fcol, fill_a);
                }
                continue;
            }
            const float dist = sqrtf((float)(cx_off * cx_off + cy_off * cy_off));
            if (dist > r_out + 0.5f) continue;
            float cov = r_out + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            if (border_w > 0 && border_a > 0 && dist >= r_in) {
                const int a = (int)((float)border_a * cov);
                if (a > 0) row[px] = blend565(row[px], bcol, a);
            } else if (fill_a > 0) {
                const int a = (int)((float)fill_a * cov);
                if (a > 0) row[px] = blend565(row[px], fcol, a);
            }
        }
    }
}

static void fill_circle_aa(uint16_t *fb, int sw, int sh,
                           float cx, float cy, float rad, uint16_t col, int alpha)
{
    if (alpha <= 0 || rad <= 0.1f) return;
    const int ri = (int)ceilf(rad) + 1;
    const int rx0 = clampi((int)floorf(cx) - ri, 0, sw);
    const int rx1 = clampi((int)ceilf(cx) + ri + 1, rx0, sw);
    const int ry0 = clampi((int)floorf(cy) - ri, 0, sh);
    const int ry1 = clampi((int)ceilf(cy) + ri + 1, ry0, sh);
    const float r_hi = rad + 0.65f;
    const float r_hi2 = r_hi * r_hi;
    const float r_lo = (rad > 0.65f) ? (rad - 0.65f) : 0.0f;
    const float r_lo2 = r_lo * r_lo;

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float dy = (float)py - cy;
        const float dy2 = dy * dy;
        for (int px = rx0; px < rx1; px++) {
            const float dx = (float)px - cx;
            const float d2 = dx * dx + dy2;
            if (d2 >= r_hi2) continue;
            if (d2 <= r_lo2) {
                row[px] = blend565(row[px], col, alpha);
            } else {
                const float cov = clampf((r_hi - sqrtf(d2)) / 1.3f, 0.0f, 1.0f);
                const int a = (int)((float)alpha * cov);
                if (a > 0) row[px] = blend565(row[px], col, a);
            }
        }
    }
}

static void draw_ring_aa(uint16_t *fb, int sw, int sh,
                         float cx, float cy, float rad, float half_w,
                         uint16_t col, int alpha)
{
    if (alpha <= 0 || rad <= 0.5f) return;
    const float r_out = rad + half_w + 0.7f;
    const float r_in = (rad - half_w - 0.7f > 0.0f) ? (rad - half_w - 0.7f) : 0.0f;
    const float ro2 = r_out * r_out;
    const float ri2 = r_in * r_in;
    const int ri = (int)ceilf(r_out) + 1;
    const int rx0 = clampi((int)floorf(cx) - ri, 0, sw);
    const int rx1 = clampi((int)ceilf(cx) + ri + 1, rx0, sw);
    const int ry0 = clampi((int)floorf(cy) - ri, 0, sh);
    const int ry1 = clampi((int)ceilf(cy) + ri + 1, ry0, sh);

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float dy = (float)py - cy;
        const float dy2 = dy * dy;
        for (int px = rx0; px < rx1; px++) {
            const float dx = (float)px - cx;
            const float d2 = dx * dx + dy2;
            if (d2 > ro2 || d2 < ri2) continue;
            const float dist_edge = fabsf(sqrtf(d2) - rad);
            if (dist_edge > half_w + 0.7f) continue;
            const float cov = clampf((half_w + 0.7f - dist_edge) / 1.2f, 0.0f, 1.0f);
            const int a = (int)((float)alpha * cov);
            if (a > 0) row[px] = blend565(row[px], col, a);
        }
    }
}

static void draw_capsule_aa(uint16_t *fb, int sw, int sh,
                            float ax, float ay, float bx, float by,
                            float rad, uint16_t col, int alpha)
{
    if (alpha <= 0) return;
    const float vx = bx - ax;
    const float vy = by - ay;
    const float len2 = vx * vx + vy * vy;
    if (len2 < 0.01f) {
        fill_circle_aa(fb, sw, sh, ax, ay, rad, col, alpha);
        return;
    }

    const int pad = (int)ceilf(rad) + 2;
    const int rx0 = clampi((int)floorf((ax < bx ? ax : bx)) - pad, 0, sw);
    const int rx1 = clampi((int)ceilf((ax > bx ? ax : bx)) + pad + 1, rx0, sw);
    const int ry0 = clampi((int)floorf((ay < by ? ay : by)) - pad, 0, sh);
    const int ry1 = clampi((int)ceilf((ay > by ? ay : by)) + pad + 1, ry0, sh);
    const float inv_len2 = 1.0f / len2;
    const float r_hi = rad + 0.65f;
    const float r_hi2 = r_hi * r_hi;
    const float r_lo = (rad > 0.65f) ? (rad - 0.65f) : 0.0f;
    const float r_lo2 = r_lo * r_lo;

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float pyf = (float)py;
        for (int px = rx0; px < rx1; px++) {
            const float t = clampf((((float)px - ax) * vx + (pyf - ay) * vy) * inv_len2, 0.0f, 1.0f);
            const float dx = (float)px - (ax + t * vx);
            const float dy = pyf - (ay + t * vy);
            const float d2 = dx * dx + dy * dy;
            if (d2 >= r_hi2) continue;
            if (d2 <= r_lo2) {
                row[px] = blend565(row[px], col, alpha);
            } else {
                const float cov = clampf((r_hi - sqrtf(d2)) / 1.3f, 0.0f, 1.0f);
                const int a = (int)((float)alpha * cov);
                if (a > 0) row[px] = blend565(row[px], col, a);
            }
        }
    }
}

static void draw_filled_triangle(uint16_t *fb, int sw, int sh,
                                 float ax, float ay, float bx, float by,
                                 float cx, float cy, uint16_t col, int alpha)
{
    const float minx = (ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx));
    const float maxx = (ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx));
    const float miny = (ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy));
    const float maxy = (ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy));
    const int rx0 = clampi((int)floorf(minx) - 1, 0, sw);
    const int rx1 = clampi((int)ceilf(maxx) + 1, rx0, sw);
    const int ry0 = clampi((int)floorf(miny) - 1, 0, sh);
    const int ry1 = clampi((int)ceilf(maxy) + 1, ry0, sh);
    const float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (fabsf(area) < 0.01f) return;
    const float sign = (area >= 0.0f) ? 1.0f : -1.0f;

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float fy = (float)py + 0.5f;
        for (int px = rx0; px < rx1; px++) {
            const float fx = (float)px + 0.5f;
            const float e0 = ((bx - ax) * (fy - ay) - (fx - ax) * (by - ay)) * sign;
            const float e1 = ((cx - bx) * (fy - by) - (fx - bx) * (cy - by)) * sign;
            const float e2 = ((ax - cx) * (fy - cy) - (fx - cx) * (ay - cy)) * sign;
            if (e0 >= -0.5f && e1 >= -0.5f && e2 >= -0.5f) {
                row[px] = blend565(row[px], col, alpha);
            }
        }
    }
}

static void truncate_utf8_fit(const char *src, int max_px, int scale, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) return;
    dst[0] = '\0';
    if (src == NULL || src[0] == '\0' || max_px <= 0) return;
    if (face_text_measure_str(src, scale) <= max_px) {
        copy_str(dst, cap, src);
        return;
    }
    const int ell_w = face_text_measure_str("\xE2\x80\xA6", scale);
    const int budget = max_px - ell_w;
    if (budget <= 0) return;
    const char *p = src;
    size_t out_len = 0;
    while (*p != '\0') {
        const char *prev = p;
        (void)face_text_next_cp(&p);
        const size_t step = (size_t)(p - prev);
        if (out_len + step + 4 >= cap) break;
        memcpy(dst + out_len, prev, step);
        dst[out_len + step] = '\0';
        if (face_text_measure_str(dst, scale) > budget) {
            dst[out_len] = '\0';
            break;
        }
        out_len += step;
    }
    if (out_len + 4 <= cap) {
        dst[out_len++] = (char)0xE2;
        dst[out_len++] = (char)0x80;
        dst[out_len++] = (char)0xA6;
        dst[out_len] = '\0';
    }
}

static void draw_label_pill(uint16_t *fb, int sw, int sh,
                            int anchor_x, int anchor_y,
                            uint32_t border_rgb, const char *label)
{
    if (label == NULL || label[0] == '\0' || sw < 40) return;
    char fit[FACE_CANVAS_LABEL_LEN];
    truncate_utf8_fit(label, sw - 32, 1, fit, sizeof(fit));
    const int lw = face_text_measure_str(fit, 1);
    if (lw <= 0) return;
    const int pad_x = 8;
    const int box_w = lw + pad_x * 2;
    const int box_h = 24;
    const int bx0 = clampi(anchor_x - box_w / 2, 6, sw - box_w - 6);
    const int by0 = clampi(anchor_y, 6, sh - box_h - 6);
    fill_rrect(fb, sw, sh, bx0, by0, bx0 + box_w, by0 + box_h, 8,
               0x0B1220u, 225, border_rgb, 230, 2);
    face_text_draw_str(fb, sw, sh, bx0 + pad_x, by0 + 4, fit, 1, 0xF8FAFCu, 255);
}

/* ---- Rendering layers ---- */

static void draw_background(const face_canvas_t *c, uint16_t *fb, int sw, int sh,
                            const uint16_t *bg_override)
{
    const uint16_t *src = NULL;
    int src_w = sw;
    int src_h = sh;

    if (c->mode == FACE_CANVAS_ANNOTATE) {
        if (bg_override != NULL) {
            src = bg_override;
            src_w = sw;
            src_h = sh;
        } else if (c->bg_rgb565 != NULL && c->bg_w > 0 && c->bg_h > 0) {
            src = c->bg_rgb565;
            src_w = c->bg_w;
            src_h = c->bg_h;
        }
    }

    if (src != NULL) {
        if (src_w == sw && src_h == sh) {
            memcpy(fb, src, (size_t)sw * (size_t)sh * sizeof(uint16_t));
        } else {
            for (int py = 0; py < sh; py++) {
                const int sy = (py * src_h) / sh;
                const uint16_t *srow = src + (size_t)sy * (size_t)src_w;
                uint16_t *drow = fb + (size_t)py * (size_t)sw;
                for (int px = 0; px < sw; px++) {
                    const int sx = (px * src_w) / sw;
                    drow[px] = srow[sx];
                }
            }
        }
        return;
    }

    /* Dark-slate sketchpad backdrop with subtle drafting dot grid */
    const uint16_t bg_col = face_canvas_rgb_to_565(0x0D1424u);
    const size_t total = (size_t)sw * (size_t)sh;
    for (size_t i = 0; i < total; i++) {
        fb[i] = bg_col;
    }
    const uint16_t dot_col = face_canvas_rgb_to_565(0x1E293Bu);
    for (int py = 32; py < sh - 68; py += 32) {
        for (int px = 32; px < sw - 16; px += 32) {
            plot_pixel(fb, sw, sh, px, py, dot_col, 165);
        }
    }
}

static void draw_polyline(uint16_t *fb, int sw, int sh,
                          const face_canvas_pt_t *pts, int start, int count, int pool_cap,
                          uint16_t color, float rad, bool contrast_shadow)
{
    if (count <= 0 || start < 0 || start >= pool_cap) return;
    if (start + count > pool_cap) count = pool_cap - start;

    const uint16_t shadow = face_canvas_rgb_to_565(0x05080Fu);
    if (count == 1) {
        const float px = (float)pts[start].x;
        const float py = (float)pts[start].y;
        if (contrast_shadow) {
            fill_circle_aa(fb, sw, sh, px, py, rad + 1.8f, shadow, 140);
        }
        fill_circle_aa(fb, sw, sh, px, py, rad, color, 255);
        return;
    }

    if (contrast_shadow) {
        for (int k = 0; k < count - 1; k++) {
            const float ax = (float)pts[start + k].x;
            const float ay = (float)pts[start + k].y;
            const float bx = (float)pts[start + k + 1].x;
            const float by = (float)pts[start + k + 1].y;
            draw_capsule_aa(fb, sw, sh, ax, ay, bx, by, rad + 1.8f, shadow, 130);
        }
    }
    for (int k = 0; k < count - 1; k++) {
        const float ax = (float)pts[start + k].x;
        const float ay = (float)pts[start + k].y;
        const float bx = (float)pts[start + k + 1].x;
        const float by = (float)pts[start + k + 1].y;
        draw_capsule_aa(fb, sw, sh, ax, ay, bx, by, rad, color, 255);
    }
}

static void draw_callout(uint16_t *fb, int sw, int sh, const face_canvas_callout_t *co)
{
    if (!co->used) return;
    const uint16_t col = co->color;
    const uint32_t col24 = rgb565_to_24(col);
    const uint16_t shadow = face_canvas_rgb_to_565(0x05080Fu);

    switch (co->kind) {
    case FACE_CANVAS_CALLOUT_ARROW: {
        const float ax = (float)co->x;
        const float ay = (float)co->y;
        const float tx = (float)co->tx;
        const float ty = (float)co->ty;
        const float dx = tx - ax;
        const float dy = ty - ay;
        const float len = sqrtf(dx * dx + dy * dy + 0.001f);
        const float ux = dx / len;
        const float uy = dy / len;
        const float head_len = 16.0f;
        const float head_w = 8.5f;
        const float shaft_ex = tx - ux * (head_len * 0.65f);
        const float shaft_ey = ty - uy * (head_len * 0.65f);

        /* Contrast outline + glowing shaft */
        draw_capsule_aa(fb, sw, sh, ax, ay, shaft_ex, shaft_ey, 4.2f, shadow, 185);
        draw_capsule_aa(fb, sw, sh, ax, ay, shaft_ex, shaft_ey, 2.4f, col, 250);

        const float bx = tx - ux * head_len;
        const float by = ty - uy * head_len;
        draw_filled_triangle(fb, sw, sh,
                             tx + ux * 2.0f, ty + uy * 2.0f,
                             bx - uy * (head_w + 2.0f), by + ux * (head_w + 2.0f),
                             bx + uy * (head_w + 2.0f), by - ux * (head_w + 2.0f),
                             shadow, 180);
        draw_filled_triangle(fb, sw, sh,
                             tx, ty,
                             bx - uy * head_w, by + ux * head_w,
                             bx + uy * head_w, by - ux * head_w,
                             col, 255);
        fill_circle_aa(fb, sw, sh, ax, ay, 4.0f, col, 240);
        draw_label_pill(fb, sw, sh, (int)ax, (int)ay - 30, col24, co->label);
        break;
    }

    case FACE_CANVAS_CALLOUT_BOX: {
        const int rw = (co->w > 8) ? (int)co->w : 80;
        const int rh = (co->h > 8) ? (int)co->h : 60;
        const int bx0 = (int)co->x;
        const int by0 = (int)co->y;
        const int bx1 = bx0 + rw;
        const int by1 = by0 + rh;

        /* Outer dark shadow + rounded colored highlight frame + soft fill */
        fill_rrect(fb, sw, sh, bx0 - 2, by0 - 2, bx1 + 2, by1 + 2, 10,
                   0u, 0, 0x05080Fu, 175, 4);
        fill_rrect(fb, sw, sh, bx0, by0, bx1, by1, 8,
                   col24, 34, col24, 245, 3);
        const int ly = (by0 >= 32) ? (by0 - 28) : (by1 + 6);
        draw_label_pill(fb, sw, sh, bx0 + rw / 2, ly, col24, co->label);
        break;
    }

    case FACE_CANVAS_CALLOUT_CIRCLE: {
        const float cx = (float)co->x;
        const float cy = (float)co->y;
        const float rad = clampf((co->w > 0) ? (float)co->w : 36.0f, 8.0f, 300.0f);
        fill_circle_aa(fb, sw, sh, cx, cy, rad, col, 30);
        draw_ring_aa(fb, sw, sh, cx, cy, rad, 3.4f, shadow, 175);
        draw_ring_aa(fb, sw, sh, cx, cy, rad, 2.0f, col, 250);
        const int ly = ((int)(cy - rad) >= 34) ? ((int)(cy - rad) - 30) : ((int)(cy + rad) + 8);
        draw_label_pill(fb, sw, sh, (int)cx, ly, col24, co->label);
        break;
    }

    case FACE_CANVAS_CALLOUT_PIN:
    default: {
        const float cx = (float)co->x;
        const float cy = (float)co->y;
        fill_circle_aa(fb, sw, sh, cx, cy, 13.0f, col, 65);
        draw_ring_aa(fb, sw, sh, cx, cy, 9.0f, 2.8f, shadow, 185);
        draw_ring_aa(fb, sw, sh, cx, cy, 9.0f, 1.8f, col, 250);
        fill_circle_aa(fb, sw, sh, cx, cy, 4.2f, face_canvas_rgb_to_565(0xFFFFFFu), 255);
        draw_label_pill(fb, sw, sh, (int)cx, (int)cy - 38, col24, co->label);
        break;
    }
    }
}

static void draw_header_and_toolbar(const face_canvas_t *c, uint16_t *fb, int sw, int sh)
{
    const bool annotate = (c->mode == FACE_CANVAS_ANNOTATE);
    const char *raw_title = (c->title[0] != '\0')
                                ? c->title
                                : (annotate ? "Desk Annotate" : "Tactile Canvas");

    /* Top-right status badge (measured first so title pill never overlaps it) */
    char badge[40];
    if (c->pen_active) {
        snprintf(badge, sizeof(badge), "AI drawing...");
    } else {
        snprintf(badge, sizeof(badge), "%d strokes", c->user_stroke_count);
    }
    const int bw = face_text_measure_str(badge, 1);
    const int badge_x0 = (sw > bw + 48) ? (sw - bw - 30) : sw;

    /* Top-left compact translucent mode + title pill */
    char title_fit[FACE_CANVAS_TITLE_LEN];
    const int max_title_px = (badge_x0 > 120) ? (badge_x0 - 116) : 64;
    truncate_utf8_fit(raw_title, max_title_px, 1, title_fit, sizeof(title_fit));
    const int tw = face_text_measure_str(title_fit, 1);
    const int pill_w = clampi(tw + 96, 120, badge_x0 > 24 ? badge_x0 - 20 : sw - 24);
    fill_rrect(fb, sw, sh, 12, 10, 12 + pill_w, 38, 10,
               0x0B1220u, 205, annotate ? 0xFBBF24u : 0x38BDF8u, 175, 1);
    fill_rrect(fb, sw, sh, 18, 15, 86, 33, 6,
               annotate ? 0xF59E0Bu : 0x0284C7u, 220, 0u, 0, 0);
    face_text_draw_str(fb, sw, sh, 24, 16, annotate ? "DESK" : "DRAW", 1, 0x0B1220u, 255);
    face_text_draw_str(fb, sw, sh, 94, 16, title_fit, 1, 0xF8FAFCu, 255);

    if (badge_x0 < sw) {
        fill_rrect(fb, sw, sh, badge_x0, 10, sw - 12, 38, 10,
                   0x0B1220u, 200, c->pen_active ? 0x38BDF8u : 0x334155u, 170, 1);
        face_text_draw_str(fb, sw, sh, sw - bw - 21, 16, badge, 1,
                           c->pen_active ? 0x7DD3FCu : 0xCBD5E1u, 245);
    }

    /* Bottom tactile toolbar */
    const face_rect_t bar = face_canvas_toolbar_rect(sw, sh);
    if (!bar.valid) return;
    fill_rrect(fb, sw, sh, bar.x0, bar.y0, bar.x1, bar.y1, 16,
               0x0B1220u, 228, 0x334155u, 190, 2);

    static const char *const k_labels[FACE_CANVAS_BTN_COUNT] = {
        "COLOR", "UNDO", "CLEAR", "SEND", "EXIT"
    };

    for (int b = 0; b < FACE_CANVAS_BTN_COUNT; b++) {
        const face_rect_t br = face_canvas_button_rect(sw, sh, (face_canvas_btn_t)b);
        if (!br.valid) continue;

        uint32_t bg = 0x1E293Bu;
        uint32_t border = 0x475569u;
        uint32_t fg = 0xF8FAFCu;
        if (b == FACE_CANVAS_BTN_COLOR) {
            border = face_canvas_palette_rgb24(c->ink_index);
        } else if (b == FACE_CANVAS_BTN_SEND) {
            bg = 0x0369A1u;
            border = 0x38BDF8u;
        } else if (b == FACE_CANVAS_BTN_EXIT) {
            bg = 0x3B1320u;
            border = 0xFB7185u;
            fg = 0xFFE4E6u;
        } else if (b == FACE_CANVAS_BTN_UNDO && c->user_stroke_count == 0) {
            fg = 0x64748Bu;
        }

        fill_rrect(fb, sw, sh, br.x0, br.y0, br.x1, br.y1, 12,
                   bg, 235, border, 215, 2);

        const int lw = face_text_measure_str(k_labels[b], 1);
        const int cy = br.y0 + (br.y1 - br.y0) / 2;
        if (b == FACE_CANVAS_BTN_COLOR) {
            const int total_w = 18 + lw;
            const int sx = br.x0 + (br.x1 - br.x0 - total_w) / 2;
            fill_circle_aa(fb, sw, sh, (float)(sx + 6), (float)cy, 7.0f,
                           face_canvas_palette_color(c->ink_index), 255);
            draw_ring_aa(fb, sw, sh, (float)(sx + 6), (float)cy, 7.0f, 1.0f,
                         face_canvas_rgb_to_565(0xFFFFFFu), 200);
            face_text_draw_str(fb, sw, sh, sx + 18, cy - 8, k_labels[b], 1, fg, 255);
        } else {
            face_text_draw_str(fb, sw, sh,
                               br.x0 + (br.x1 - br.x0 - lw) / 2,
                               cy - 8, k_labels[b], 1, fg, 255);
        }
    }
}

void face_canvas_draw(face_canvas_t *c, uint16_t *fb, int w, int h,
                      const uint16_t *bg_rgb565)
{
    if (c == NULL || fb == NULL || w <= 0 || h <= 0 || c->mode == FACE_CANVAS_OFF) {
        return;
    }
    c->view_w = w;
    c->view_h = h;
    if (c->mode == FACE_CANVAS_ANNOTATE && bg_rgb565 != NULL) {
        c->has_photo = true;
    }

    const bool shadow = (c->mode == FACE_CANVAS_ANNOTATE);
    draw_background(c, fb, w, h, bg_rgb565);

    /* 1. User finger strokes */
    for (int i = 0; i < c->user_stroke_count; i++) {
        const face_canvas_stroke_t *st = &c->user_strokes[i];
        draw_polyline(fb, w, h, c->user_pts, (int)st->start_idx, (int)st->count,
                      c->user_pt_count, st->color, (float)st->width, shadow);
    }

    /* 2. AI animated strokes */
    bool active_pen_trail_drawn = false;
    for (int i = 0; i < c->ai_stroke_count; i++) {
        const face_canvas_ai_stroke_t *st = &c->ai_strokes[i];
        const int cnt = st->animate ? (int)st->drawn_pts : (int)st->count;
        if (cnt <= 0) continue;
        draw_polyline(fb, w, h, c->ai_pts, (int)st->start_idx, cnt,
                      c->ai_pt_count, st->color, (float)st->width, true);
        /* Draw live fractional ink right up to the moving AI pen tip */
        if (c->pen_active && !active_pen_trail_drawn && st->animate &&
            st->drawn_pts < st->count) {
            const int tip_idx = (int)st->start_idx + cnt - 1;
            if (tip_idx >= 0 && tip_idx < c->ai_pt_count) {
                const float ax = (float)c->ai_pts[tip_idx].x;
                const float ay = (float)c->ai_pts[tip_idx].y;
                draw_capsule_aa(fb, w, h, ax, ay, c->pen_x, c->pen_y,
                                (float)st->width, st->color, 255);
            }
            active_pen_trail_drawn = true;
        }
    }

    /* 3. Spatial callouts (arrow, box, circle, pin) */
    for (int i = 0; i < c->callout_count; i++) {
        draw_callout(fb, w, h, &c->callouts[i]);
    }

    /* 4. Glowing animated AI pen cursor */
    if (c->pen_active) {
        const float pulse = 0.5f + 0.5f * sinf(c->anim_s * 12.0f);
        fill_circle_aa(fb, w, h, c->pen_x, c->pen_y, 14.0f + pulse * 4.0f, c->pen_color, 75);
        draw_ring_aa(fb, w, h, c->pen_x, c->pen_y, 10.0f + pulse * 2.5f, 1.8f, c->pen_color, 230);
        fill_circle_aa(fb, w, h, c->pen_x, c->pen_y, 4.5f,
                       face_canvas_rgb_to_565(0xFFFFFFu), 255);
    }

    /* 5. Header & bottom tactile toolbar */
    draw_header_and_toolbar(c, fb, w, h);
}

/* ---- Bounds-checked JSON serialization ---- */

static bool json_append(char *buf, size_t cap, size_t *off, const char *str)
{
    const size_t len = strlen(str);
    if (*off + len >= cap) {
        buf[0] = '\0';
        return false;
    }
    memcpy(buf + *off, str, len);
    *off += len;
    buf[*off] = '\0';
    return true;
}

static bool json_append_quoted(char *buf, size_t cap, size_t *off, const char *raw)
{
    if (!json_append(buf, cap, off, "\"")) return false;
    if (raw != NULL) {
        static const char hex[] = "0123456789abcdef";
        for (const unsigned char *p = (const unsigned char *)raw; *p != '\0'; p++) {
            const unsigned char ch = *p;
            if (ch == '"' || ch == '\\') {
                if (*off + 2 >= cap) { buf[0] = '\0'; return false; }
                buf[(*off)++] = '\\';
                buf[(*off)++] = (char)ch;
            } else if (ch == '\b') {
                if (!json_append(buf, cap, off, "\\b")) return false;
            } else if (ch == '\f') {
                if (!json_append(buf, cap, off, "\\f")) return false;
            } else if (ch == '\n') {
                if (!json_append(buf, cap, off, "\\n")) return false;
            } else if (ch == '\r') {
                if (!json_append(buf, cap, off, "\\r")) return false;
            } else if (ch == '\t') {
                if (!json_append(buf, cap, off, "\\t")) return false;
            } else if (ch < 0x20u) {
                if (*off + 6 >= cap) { buf[0] = '\0'; return false; }
                buf[(*off)++] = '\\';
                buf[(*off)++] = 'u';
                buf[(*off)++] = '0';
                buf[(*off)++] = '0';
                buf[(*off)++] = hex[(ch >> 4) & 0x0Fu];
                buf[(*off)++] = hex[ch & 0x0Fu];
            } else {
                if (*off + 1 >= cap) { buf[0] = '\0'; return false; }
                buf[(*off)++] = (char)ch;
            }
            buf[*off] = '\0';
        }
    }
    return json_append(buf, cap, off, "\"");
}

static bool json_append_hex_color(char *buf, size_t cap, size_t *off, uint16_t col565)
{
    char hex_str[12];
    const uint32_t rgb = rgb565_to_24(col565);
    snprintf(hex_str, sizeof(hex_str), "\"#%06X\"", (unsigned)(rgb & 0xFFFFFFu));
    return json_append(buf, cap, off, hex_str);
}

int face_canvas_status_json(const face_canvas_t *c, char *buf, size_t cap)
{
    if (buf != NULL && cap > 0) buf[0] = '\0';
    if (c == NULL || buf == NULL || cap < 2) return -1;

    size_t off = 0;
    char tmp[160];

    if (!json_append(buf, cap, &off, "{\"active\":")) return -1;
    if (!json_append(buf, cap, &off, (c->mode != FACE_CANVAS_OFF) ? "true" : "false")) return -1;
    if (!json_append(buf, cap, &off, ",\"mode\":")) return -1;
    if (!json_append_quoted(buf, cap, &off, face_canvas_mode_name(c->mode))) return -1;
    if (!json_append(buf, cap, &off, ",\"title\":")) return -1;
    if (!json_append_quoted(buf, cap, &off, c->title)) return -1;

    snprintf(tmp, sizeof(tmp), ",\"has_photo\":%s,\"ink_index\":%d,\"ink_name\":\"%s\",\"ink_color\":\"#%06X\"",
             c->has_photo ? "true" : "false",
             c->ink_index,
             face_canvas_palette_name(c->ink_index),
             (unsigned)(face_canvas_palette_rgb24(c->ink_index) & 0xFFFFFFu));
    if (!json_append(buf, cap, &off, tmp)) return -1;

    snprintf(tmp, sizeof(tmp),
             ",\"user_strokes\":%d,\"user_points\":%d,\"ai_strokes\":%d,\"ai_animating\":%s,\"callout_count\":%d}",
             c->user_stroke_count,
             c->user_pt_count,
             c->ai_stroke_count,
             face_canvas_is_animating(c) ? "true" : "false",
             c->callout_count);
    if (!json_append(buf, cap, &off, tmp)) return -1;
    return (int)off;
}

int face_canvas_export_json(const face_canvas_t *c, char *buf, size_t cap)
{
    if (buf != NULL && cap > 0) buf[0] = '\0';
    if (c == NULL || buf == NULL || cap < 2) return -1;

    size_t off = 0;
    char tmp[128];

    if (!json_append(buf, cap, &off, "{\"active\":")) return -1;
    if (!json_append(buf, cap, &off, (c->mode != FACE_CANVAS_OFF) ? "true" : "false")) return -1;
    if (!json_append(buf, cap, &off, ",\"mode\":")) return -1;
    if (!json_append_quoted(buf, cap, &off, face_canvas_mode_name(c->mode))) return -1;
    if (!json_append(buf, cap, &off, ",\"title\":")) return -1;
    if (!json_append_quoted(buf, cap, &off, c->title)) return -1;

    snprintf(tmp, sizeof(tmp), ",\"width\":%d,\"height\":%d,\"has_photo\":%s,\"user_strokes\":[",
             c->view_w, c->view_h, c->has_photo ? "true" : "false");
    if (!json_append(buf, cap, &off, tmp)) return -1;

    for (int i = 0; i < c->user_stroke_count; i++) {
        const face_canvas_stroke_t *st = &c->user_strokes[i];
        if (i > 0 && !json_append(buf, cap, &off, ",")) return -1;
        if (!json_append(buf, cap, &off, "{\"color\":")) return -1;
        if (!json_append_hex_color(buf, cap, &off, st->color)) return -1;
        snprintf(tmp, sizeof(tmp), ",\"width\":%u,\"points\":[", (unsigned)st->width);
        if (!json_append(buf, cap, &off, tmp)) return -1;

        for (int k = 0; k < (int)st->count; k++) {
            const int pidx = (int)st->start_idx + k;
            if (pidx >= c->user_pt_count) break;
            if (k > 0 && !json_append(buf, cap, &off, ",")) return -1;
            snprintf(tmp, sizeof(tmp), "[%d,%d]",
                     (int)c->user_pts[pidx].x, (int)c->user_pts[pidx].y);
            if (!json_append(buf, cap, &off, tmp)) return -1;
        }
        if (!json_append(buf, cap, &off, "]}")) return -1;
    }

    if (!json_append(buf, cap, &off, "],\"callouts\":[")) return -1;

    bool first_co = true;
    for (int i = 0; i < c->callout_count; i++) {
        const face_canvas_callout_t *co = &c->callouts[i];
        if (!co->used) continue;
        if (!first_co && !json_append(buf, cap, &off, ",")) return -1;
        first_co = false;

        if (!json_append(buf, cap, &off, "{\"kind\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, face_canvas_callout_kind_name(co->kind))) return -1;
        snprintf(tmp, sizeof(tmp), ",\"x\":%d,\"y\":%d,\"tx\":%d,\"ty\":%d,\"w\":%d,\"h\":%d,\"color\":",
                 (int)co->x, (int)co->y, (int)co->tx, (int)co->ty, (int)co->w, (int)co->h);
        if (!json_append(buf, cap, &off, tmp)) return -1;
        if (!json_append_hex_color(buf, cap, &off, co->color)) return -1;
        if (!json_append(buf, cap, &off, ",\"label\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, co->label)) return -1;
        if (!json_append(buf, cap, &off, "}")) return -1;
    }

    snprintf(tmp, sizeof(tmp), "],\"ai_strokes\":%d}", c->ai_stroke_count);
    if (!json_append(buf, cap, &off, tmp)) return -1;
    return (int)off;
}
