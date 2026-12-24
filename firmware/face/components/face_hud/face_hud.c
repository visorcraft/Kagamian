/*
 * face_hud: pure-C99 RGB565 Quick Controls overlay + subtle corner pill.
 */
#include "face_hud.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLYPH_SCRATCH_DIM 32

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint16_t rgb_to_565(uint32_t rgb)
{
    const int r = (int)((rgb >> 16) & 0xFFu);
    const int g = (int)((rgb >> 8) & 0xFFu);
    const int b = (int)(rgb & 0xFFu);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t blend565_swar(uint16_t dst, uint16_t src, int alpha)
{
    if (alpha <= 0) return dst;
    if (alpha >= 255) return src;
    const uint32_t a = (uint32_t)((alpha + 2) >> 2); /* 0..64 */
    const uint32_t inv = 64u - a;
    const uint32_t rb = (((uint32_t)(dst & 0xF81Fu) * inv +
                          (uint32_t)(src & 0xF81Fu) * a + 0x00010020u) >> 6) & 0xF81Fu;
    const uint32_t g  = (((uint32_t)(dst & 0x07E0u) * inv +
                          (uint32_t)(src & 0x07E0u) * a + 0x00000400u) >> 6) & 0x07E0u;
    return (uint16_t)(rb | g);
}

static inline void fill_span_solid(uint16_t *dst, int count, uint16_t solid)
{
    int i = 0;
    if (count >= 2 && (((uintptr_t)dst & 2u) != 0u)) {
        dst[i++] = solid;
    }
    const uint32_t solid2 = ((uint32_t)solid << 16) | (uint32_t)solid;
    while (i + 2 <= count) {
        memcpy(dst + i, &solid2, 4);
        i += 2;
    }
    if (i < count) {
        dst[i] = solid;
    }
}

typedef struct {
    uint16_t *rgb;
    uint8_t *alpha; /* NULL => direct FB blit; non-NULL => Porter-Duff sprite */
    int w;
    int h;
    int ox;
    int oy;
    uint16_t *glyph_blk;
    uint16_t *glyph_wht;
} hud_surf_t;

static inline void surf_put_local(hud_surf_t *s, int px, int py, uint16_t col, int a)
{
    if (px < 0 || px >= s->w || py < 0 || py >= s->h || a <= 0) return;
    if (a > 255) a = 255;
    const size_t idx = (size_t)py * (size_t)s->w + (size_t)px;
    if (s->alpha == NULL) {
        s->rgb[idx] = (a >= 255) ? col : blend565_swar(s->rgb[idx], col, a);
        return;
    }
    const int da = (int)s->alpha[idx];
    if (da == 0 || a >= 255) {
        s->rgb[idx] = col;
        s->alpha[idx] = (uint8_t)a;
        return;
    }
    const int inv = 255 - a;
    const int out_a = a + (da * inv + 127) / 255;
    if (out_a <= 0) return;
    const int dr = (s->rgb[idx] >> 11) & 0x1F;
    const int dg = (s->rgb[idx] >> 5) & 0x3F;
    const int db = s->rgb[idx] & 0x1F;
    const int sr = (col >> 11) & 0x1F;
    const int sg = (col >> 5) & 0x3F;
    const int sb = col & 0x1F;
    const int den = out_a * 255;
    const int nr = (sr * a * 255 + dr * da * inv + den / 2) / den;
    const int ng = (sg * a * 255 + dg * da * inv + den / 2) / den;
    const int nb = (sb * a * 255 + db * da * inv + den / 2) / den;
    s->rgb[idx] = (uint16_t)((nr << 11) | (ng << 5) | nb);
    s->alpha[idx] = (uint8_t)(out_a > 255 ? 255 : out_a);
}

static void surf_span_screen(hud_surf_t *s, int x0, int x1, int y, uint16_t col, int a)
{
    if (a <= 0) return;
    const int ly = y - s->oy;
    if (ly < 0 || ly >= s->h) return;
    const int lx0 = clampi(x0 - s->ox, 0, s->w);
    const int lx1 = clampi(x1 - s->ox, lx0, s->w);
    const int count = lx1 - lx0;
    if (count <= 0) return;
    const size_t row_off = (size_t)ly * (size_t)s->w + (size_t)lx0;
    if (s->alpha == NULL) {
        if (a >= 255) {
            fill_span_solid(s->rgb + row_off, count, col);
        } else {
            const uint32_t a6 = (uint32_t)((a + 2) >> 2);
            const uint32_t inv6 = 64u - a6;
            const uint32_t srb_a = (uint32_t)(col & 0xF81Fu) * a6 + 0x00010020u;
            const uint32_t sg_a  = (uint32_t)(col & 0x07E0u) * a6 + 0x00000400u;
            uint16_t *dst = s->rgb + row_off;
            for (int i = 0; i < count; i++) {
                const uint16_t d = dst[i];
                const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * inv6 + srb_a) >> 6) & 0xF81Fu;
                const uint32_t g  = (((uint32_t)(d & 0x07E0u) * inv6 + sg_a)  >> 6) & 0x07E0u;
                dst[i] = (uint16_t)(rb | g);
            }
        }
        return;
    }
    if (a >= 255) {
        fill_span_solid(s->rgb + row_off, count, col);
        memset(s->alpha + row_off, 255, (size_t)count);
        return;
    }
    for (int lx = lx0; lx < lx1; lx++) {
        surf_put_local(s, lx, ly, col, a);
    }
}

static void fill_rrect_surf(hud_surf_t *s,
                            int x0, int y0, int x1, int y1, int rad,
                            uint32_t fill_rgb, int fill_a,
                            uint32_t border_rgb, int border_a, int border_w)
{
    const int rx0 = clampi(x0, s->ox, s->ox + s->w);
    const int ry0 = clampi(y0, s->oy, s->oy + s->h);
    const int rx1 = clampi(x1, rx0, s->ox + s->w);
    const int ry1 = clampi(y1, ry0, s->oy + s->h);
    if (rx1 <= rx0 || ry1 <= ry0) return;

    const int w = x1 - x0;
    const int h = y1 - y0;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    if (rad < 0) rad = 0;

    const uint16_t fcol = rgb_to_565(fill_rgb);
    const uint16_t bcol = rgb_to_565(border_rgb);
    const float r_out = (float)rad;
    const float r_in = (float)(rad - border_w);

    for (int y = ry0; y < ry1; y++) {
        const int dy_top = (y0 + rad) - y;
        const int dy_bot = y - (y1 - 1 - rad);
        const int cy_off = (dy_top > 0) ? dy_top : ((dy_bot > 0) ? dy_bot : 0);

        if (cy_off == 0) {
            const int inner_x0 = clampi(x0 + border_w, rx0, rx1);
            const int inner_x1 = clampi(x1 - border_w, inner_x0, rx1);
            const bool is_tb_edge = (y < y0 + border_w || y >= y1 - border_w);
            if (is_tb_edge && border_w > 0 && border_a > 0) {
                surf_span_screen(s, rx0, rx1, y, bcol, border_a);
            } else {
                if (border_w > 0 && border_a > 0) {
                    surf_span_screen(s, rx0, inner_x0, y, bcol, border_a);
                    surf_span_screen(s, inner_x1, rx1, y, bcol, border_a);
                }
                if (fill_a > 0) {
                    surf_span_screen(s, inner_x0, inner_x1, y, fcol, fill_a);
                }
            }
            continue;
        }

        const int ly = y - s->oy;
        for (int x = rx0; x < rx1; x++) {
            const int dx_l = (x0 + rad) - x;
            const int dx_r = x - (x1 - 1 - rad);
            const int cx_off = (dx_l > 0) ? dx_l : ((dx_r > 0) ? dx_r : 0);
            if (cx_off == 0) {
                const bool is_edge = (y < y0 + border_w || y >= y1 - border_w);
                if (is_edge && border_w > 0 && border_a > 0) {
                    surf_put_local(s, x - s->ox, ly, bcol, border_a);
                } else if (fill_a > 0) {
                    surf_put_local(s, x - s->ox, ly, fcol, fill_a);
                }
                continue;
            }
            const float dist = sqrtf((float)(cx_off * cx_off + cy_off * cy_off));
            if (dist > r_out + 0.5f) continue;
            if (border_w > 0 && border_a > 0 && dist >= r_in) {
                float cov = r_out + 0.5f - dist;
                if (cov > 1.0f) cov = 1.0f;
                const int a = (int)((float)border_a * cov);
                if (a > 0) surf_put_local(s, x - s->ox, ly, bcol, a);
            } else if (fill_a > 0) {
                float cov = r_out + 0.5f - dist;
                if (cov > 1.0f) cov = 1.0f;
                const int a = (int)((float)fill_a * cov);
                if (a > 0) surf_put_local(s, x - s->ox, ly, fcol, a);
            }
        }
    }
}

static void fill_circle_surf(hud_surf_t *s, int cx, int cy, int r, uint32_t rgb, int alpha)
{
    const int y0 = clampi(cy - r - 1, s->oy, s->oy + s->h);
    const int y1 = clampi(cy + r + 2, y0, s->oy + s->h);
    const int x0 = clampi(cx - r - 1, s->ox, s->ox + s->w);
    const int x1 = clampi(cx + r + 2, x0, s->ox + s->w);
    const uint16_t col = rgb_to_565(rgb);
    for (int y = y0; y < y1; y++) {
        const float dy = (float)(y - cy);
        const int ly = y - s->oy;
        for (int x = x0; x < x1; x++) {
            const float dx = (float)(x - cx);
            const float dist = sqrtf(dx * dx + dy * dy);
            if (dist > (float)r + 0.5f) continue;
            float cov = (float)r + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            const int a = (int)((float)alpha * cov);
            if (a > 0) surf_put_local(s, x - s->ox, ly, col, a);
        }
    }
}

static void draw_line_surf(hud_surf_t *s, int x0, int y0, int x1, int y1,
                           float half_w, uint32_t rgb, int alpha)
{
    const int min_x = clampi((x0 < x1 ? x0 : x1) - (int)ceilf(half_w) - 1, s->ox, s->ox + s->w);
    const int max_x = clampi((x0 > x1 ? x0 : x1) + (int)ceilf(half_w) + 2, min_x, s->ox + s->w);
    const int min_y = clampi((y0 < y1 ? y0 : y1) - (int)ceilf(half_w) - 1, s->oy, s->oy + s->h);
    const int max_y = clampi((y0 > y1 ? y0 : y1) + (int)ceilf(half_w) + 2, min_y, s->oy + s->h);
    const float dx = (float)(x1 - x0);
    const float dy = (float)(y1 - y0);
    const float len2 = dx * dx + dy * dy;
    const uint16_t col = rgb_to_565(rgb);
    for (int y = min_y; y < max_y; y++) {
        const int ly = y - s->oy;
        for (int x = min_x; x < max_x; x++) {
            float t = 0.0f;
            if (len2 > 1e-4f) {
                t = ((float)(x - x0) * dx + (float)(y - y0) * dy) / len2;
                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
            }
            const float px = (float)x0 + t * dx;
            const float py = (float)y0 + t * dy;
            const float ex = (float)x - px;
            const float ey = (float)y - py;
            const float dist = sqrtf(ex * ex + ey * ey);
            if (dist > half_w + 0.5f) continue;
            float cov = half_w + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            const int a = (int)((float)alpha * cov);
            if (a > 0) surf_put_local(s, x - s->ox, ly, col, a);
        }
    }
}

static void draw_str_surf(hud_surf_t *s, int x, int y, const char *str, int scale,
                          uint32_t fg_rgb, uint8_t alpha)
{
    if (str == NULL || str[0] == '\0' || alpha == 0 || scale <= 0) return;
    if (s->alpha == NULL) {
        face_text_draw_str(s->rgb, s->w, s->h, x, y, str, scale, fg_rgb, alpha);
        return;
    }
    if (s->glyph_blk == NULL || s->glyph_wht == NULL || scale > 2) {
        face_text_draw_str(s->rgb, s->w, s->h, x - s->ox, y - s->oy, str, scale, fg_rgb, alpha);
        return;
    }

    const int ch = 16 * scale;
    int cx = x - s->ox;
    const int ly = y - s->oy;
    const char *p = str;
    while (*p != '\0') {
        const char *before = p;
        const uint32_t cp = face_text_next_cp(&p);
        if (cp == 0u) break;
        const size_t blen = (size_t)(p - before);
        if (blen == 0 || blen > 4) continue;
        char gbuf[8];
        memcpy(gbuf, before, blen);
        gbuf[blen] = '\0';
        const int adv = face_text_measure_str(gbuf, scale);
        if (adv <= 0) continue;
        if (adv <= GLYPH_SCRATCH_DIM && ch <= GLYPH_SCRATCH_DIM) {
            const size_t cell_px = (size_t)adv * (size_t)ch;
            memset(s->glyph_blk, 0x00, cell_px * sizeof(uint16_t));
            memset(s->glyph_wht, 0xFF, cell_px * sizeof(uint16_t));
            face_text_draw_str(s->glyph_blk, adv, ch, 0, 0, gbuf, scale, fg_rgb, alpha);
            face_text_draw_str(s->glyph_wht, adv, ch, 0, 0, gbuf, scale, fg_rgb, alpha);
            for (int gy = 0; gy < ch; gy++) {
                const int py = ly + gy;
                if (py < 0 || py >= s->h) continue;
                const size_t row = (size_t)gy * (size_t)adv;
                for (int gx = 0; gx < adv; gx++) {
                    const uint16_t pb = s->glyph_blk[row + (size_t)gx];
                    const uint16_t pw = s->glyph_wht[row + (size_t)gx];
                    if (pb == 0x0000u && pw == 0xFFFFu) continue;
                    if (pb == pw) {
                        surf_put_local(s, cx + gx, py, pb, 255);
                        continue;
                    }
                    const int gb = (pb >> 5) & 0x3F;
                    const int gw = (pw >> 5) & 0x3F;
                    const int diff = gw - gb;
                    if (diff >= 63) continue;
                    const int pa = (diff <= 0) ? 255 : (((63 - diff) * 255 + 31) / 63);
                    if (pa <= 0) continue;
                    int sr = (((pb >> 11) & 0x1F) * 255 + pa / 2) / pa;
                    int sg = (gb * 255 + pa / 2) / pa;
                    int sb = ((pb & 0x1F) * 255 + pa / 2) / pa;
                    if (sr > 31) sr = 31;
                    if (sg > 63) sg = 63;
                    if (sb > 31) sb = 31;
                    surf_put_local(s, cx + gx, py, (uint16_t)((sr << 11) | (sg << 5) | sb), pa);
                }
            }
        } else {
            face_text_draw_str(s->rgb, s->w, s->h, cx, ly, gbuf, scale, fg_rgb, alpha);
        }
        cx += adv;
    }
}

typedef struct {
    int bx0, by0, bx1, by1;       /* closed battery pill (left of launcher pill when present) */
    int ax0, ay0, ax1, ay1;       /* closed launcher pill (left of Wi-Fi pill) */
    int wx0, wy0, wx1, wy1;       /* closed network pill (left of gear pill) */
    int px0, py0, px1, py1;       /* closed gear pill */
    int cx0, cy0, cx1, cy1;       /* open card */
    int close_x0, close_y0, close_x1, close_y1;
    int bl_minus[4], bl_plus[4], bl_track[4];
    int vol_minus[4], vol_plus[4], vol_track[4];
    int to_btns[5][4];
    int act_sound[4], act_mirror[4], act_sleep[4], act_done[4];
} hud_layout_t;

static void set_box(int dst[4], int x0, int y0, int x1, int y1)
{
    dst[0] = x0;
    dst[1] = y0;
    dst[2] = x1;
    dst[3] = y1;
}

static bool in_box(const int b[4], int x, int y)
{
    return x >= b[0] && x < b[2] && y >= b[1] && y < b[3];
}

static void compute_layout(int sw, int sh, hud_layout_t *l)
{
    memset(l, 0, sizeof(*l));
    /* Closed pills top-right: [Apps 56x42] [gap 8] [Wi-Fi 42x42] [gap 8] [Settings 58x42] */
    l->px1 = sw - 14;
    l->px0 = l->px1 - 58;
    l->py0 = 14;
    l->py1 = 56;
    l->wx1 = l->px0 - 8;
    l->wx0 = l->wx1 - 42;
    l->wy0 = 14;
    l->wy1 = 56;
    l->ax1 = l->wx0 - 8;
    l->ax0 = l->ax1 - 56;
    l->ay0 = 14;
    l->ay1 = 56;
    l->bx1 = l->ax0 - 8;
    l->bx0 = l->bx1 - 72;
    l->by0 = 14;
    l->by1 = 56;

    /* Open centered card (680 x 452 on 1024x600) */
    int cw = (sw >= 720) ? 680 : (sw - 24);
    int ch = (sh >= 480) ? 452 : (sh - 24);
    l->cx0 = (sw - cw) / 2;
    l->cy0 = (sh - ch) / 2;
    l->cx1 = l->cx0 + cw;
    l->cy1 = l->cy0 + ch;

    const int pad = 28;
    const int ix0 = l->cx0 + pad;
    const int ix1 = l->cx1 - pad;
    const int iw = ix1 - ix0;

    /* Close [X] top-right */
    l->close_x1 = ix1;
    l->close_x0 = ix1 - 54;
    l->close_y0 = l->cy0 + 18;
    l->close_y1 = l->close_y0 + 42;

    /* Brightness slider row */
    const int bl_y = l->cy0 + 112;
    const int btn_w = 58;
    const int btn_h = 52;
    set_box(l->bl_minus, ix0, bl_y, ix0 + btn_w, bl_y + btn_h);
    set_box(l->bl_plus, ix1 - btn_w, bl_y, ix1, bl_y + btn_h);
    set_box(l->bl_track, ix0 + btn_w + 18, bl_y + 18, ix1 - btn_w - 18, bl_y + 34);

    /* Volume slider row */
    const int vol_y = l->cy0 + 212;
    set_box(l->vol_minus, ix0, vol_y, ix0 + btn_w, vol_y + btn_h);
    set_box(l->vol_plus, ix1 - btn_w, vol_y, ix1, vol_y + btn_h);
    set_box(l->vol_track, ix0 + btn_w + 18, vol_y + 18, ix1 - btn_w - 18, vol_y + 34);

    /* Timeout pill row (5 buttons) */
    const int to_y = l->cy0 + 308;
    const int to_gap = 12;
    const int to_w = (iw - to_gap * 4) / 5;
    for (int i = 0; i < 5; i++) {
        const int bx0 = ix0 + i * (to_w + to_gap);
        set_box(l->to_btns[i], bx0, to_y, bx0 + to_w, to_y + 44);
    }

    /* Bottom action row (4 buttons) */
    const int act_y = l->cy0 + 378;
    const int act_gap = 12;
    const int act_w = (iw - act_gap * 3) / 4;
    set_box(l->act_sound,  ix0,                        act_y, ix0 + act_w,                     act_y + 48);
    set_box(l->act_mirror, ix0 + (act_w + act_gap),    act_y, ix0 + act_w * 2 + act_gap,       act_y + 48);
    set_box(l->act_sleep,  ix0 + (act_w + act_gap) * 2, act_y, ix0 + act_w * 3 + act_gap * 2,  act_y + 48);
    set_box(l->act_done,   ix0 + (act_w + act_gap) * 3, act_y, ix1,                            act_y + 48);
}

static void draw_centered_label(hud_surf_t *s, const int box[4],
                                const char *txt, int scale, uint32_t fg, uint8_t alpha)
{
    const int tw = (int)strlen(txt) * 8 * scale;
    const int th = 16 * scale;
    const int tx = box[0] + ((box[2] - box[0]) - tw) / 2;
    const int ty = box[1] + ((box[3] - box[1]) - th) / 2;
    draw_str_surf(s, tx, ty, txt, scale, fg, alpha);
}

static uint32_t lift_rgb(uint32_t rgb, int delta)
{
    int r = clampi((int)((rgb >> 16) & 0xFFu) + delta, 0, 255);
    int g = clampi((int)((rgb >> 8) & 0xFFu) + delta, 0, 255);
    int b = clampi((int)(rgb & 0xFFu) + delta, 0, 255);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static const uint32_t k_timeout_vals[5] = { 60u, 300u, 900u, 1800u, 0u };
static const char *const k_timeout_labels[5] = { "1m", "5m", "15m", "30m", "OFF" };

static void draw_slider(hud_surf_t *s, const int track[4],
                        int val, int vmin, int vmax,
                        uint32_t track_bg, uint32_t accent, uint32_t fg)
{
    const int tw = track[2] - track[0];
    int clamped = clampi(val, vmin, vmax);
    const int fill_w = (vmax > vmin) ? ((clamped - vmin) * tw) / (vmax - vmin) : 0;
    const int cy = (track[1] + track[3]) / 2;
    fill_rrect_surf(s, track[0], track[1], track[2], track[3], 8,
                    track_bg, 255, track_bg, 0, 0);
    if (fill_w > 4) {
        fill_rrect_surf(s, track[0], track[1], track[0] + fill_w, track[3], 8,
                        accent, 255, accent, 0, 0);
    }
    const int knob_x = clampi(track[0] + fill_w, track[0] + 6, track[2] - 6);
    fill_circle_surf(s, knob_x, cy, 20, fg, 255);
    fill_circle_surf(s, knob_x, cy, 10, accent, 255);
}

static face_rect_t hud_dirty_rect(int screen_w, int screen_h, const face_hud_state_t *st,
                                  const hud_layout_t *l)
{
    face_rect_t dirty = { 0, 0, 0, 0, false };
    if (!st->open) {
        const int left_edge = st->battery_present ? l->bx0 : l->ax0;
        dirty.x0 = clampi(left_edge - 2, 0, screen_w);
        dirty.y0 = clampi(l->py0 - 2, 0, screen_h);
        dirty.x1 = clampi(l->px1 + 2, dirty.x0, screen_w);
        dirty.y1 = clampi(l->py1 + 2, dirty.y0, screen_h);
    } else {
        dirty.x0 = clampi(l->cx0 - 2, 0, screen_w);
        dirty.y0 = clampi(l->cy0 - 2, 0, screen_h);
        dirty.x1 = clampi(l->cx1 + 2, dirty.x0, screen_w);
        dirty.y1 = clampi(l->cy1 + 2, dirty.y0, screen_h);
    }
    dirty.valid = (dirty.x1 > dirty.x0 && dirty.y1 > dirty.y0);
    return dirty;
}

static uint32_t net_status_color(const face_hud_state_t *st)
{
    if (st->net_eth_connected) return 0x22C55Eu; /* emerald */
    if (!st->net_wifi_connected) return 0xEF4444u; /* coral/red */
    const int bars = clampi(st->net_wifi_bars, 1, 3);
    if (bars >= 3) return 0x22C55Eu; /* strong: emerald */
    if (bars == 2) return 0x38BDF8u; /* fair: sky cyan */
    return 0xF59E0Bu;                /* weak: amber */
}

int face_hud_rssi_to_bars(bool connected, int rssi)
{
    if (!connected) return 0;
    if (rssi > -63) return 3;
    if (rssi >= -75) return 2;
    return 1;
}

static void render_hud_to_surf(hud_surf_t *s, const face_hud_state_t *st, const hud_layout_t *l)
{
    const uint32_t bg = st->bg_rgb ? st->bg_rgb : 0x0F172Au;
    const uint32_t bd = st->border_rgb ? st->border_rgb : 0x38BDF8u;
    const uint32_t fg = st->fg_rgb ? st->fg_rgb : 0xF8FAFCu;
    const uint32_t acc = st->accent_rgb ? st->accent_rgb : 0x38BDF8u;

    if (!st->open) {
        /* Subtle top-right battery pill (only shown when a battery is detected). */
        if (st->battery_present) {
            const int pct = clampi(st->battery_pct, 0, 100);
            const uint32_t bcol = st->battery_charging ? 0x38BDF8u
                                  : (pct >= 50 ? 0x22C55Eu : (pct >= 20 ? 0xF59E0Bu : 0xEF4444u));
            fill_rrect_surf(s, l->bx0, l->by0, l->bx1, l->by1, 14,
                            bg, 165, st->battery_charging ? 0x38BDF8u : bd, 155, 2);
            /* Compact battery body + terminal nub */
            const int icx0 = l->bx0 + 9;
            const int icy0 = l->by0 + 14;
            fill_rrect_surf(s, icx0, icy0, icx0 + 20, icy0 + 14, 2,
                            bg, 220, fg, 220, 1);
            fill_rrect_surf(s, icx0 + 20, icy0 + 4, icx0 + 22, icy0 + 10, 1,
                            fg, 220, fg, 0, 0);
            const int fw = (pct * 16 + 50) / 100;
            if (fw > 0) {
                fill_rrect_surf(s, icx0 + 2, icy0 + 2, icx0 + 2 + fw, icy0 + 12, 1,
                                bcol, 245, bcol, 0, 0);
            }
            char bpbuf[8];
            snprintf(bpbuf, sizeof(bpbuf), "%d%%", pct);
            draw_str_surf(s, l->bx0 + 34, l->by0 + 13, bpbuf, 1, fg, 245);
        }

        /* Subtle top-right launcher pill: 3x3 app grid, left of the Wi-Fi pill. */
        fill_rrect_surf(s, l->ax0, l->ay0, l->ax1, l->ay1, 14,
                        bg, 165, bd, 155, 2);
        for (int gy = 0; gy < 3; gy++) {
            for (int gx = 0; gx < 3; gx++) {
                const int cx0 = l->ax0 + 11 + gx * 12;
                const int cy0 = l->ay0 + 9 + gy * 10;
                fill_rrect_surf(s, cx0, cy0, cx0 + 8, cy0 + 8, 2,
                                fg, 230, fg, 0, 0);
            }
        }
        if (st->host_connected) {
            fill_circle_surf(s, l->ax1 - 7, l->ay0 + 7, 4, 0x22C55Eu, 245);
        }

        /* Subtle top-right network status pill beside the settings pill. */
        fill_rrect_surf(s, l->wx0, l->wy0, l->wx1, l->wy1, 14,
                        bg, 165, bd, 155, 2);
        if (st->net_eth_connected) {
            draw_str_surf(s, l->wx0 + 9, l->wy0 + 13, "ETH", 1, 0x22C55Eu, 245);
        } else {
            const int bars_active = st->net_wifi_connected ? clampi(st->net_wifi_bars, 1, 3) : 0;
            const uint32_t bar_col = net_status_color(st);
            static const int k_bar_h[3] = { 9, 15, 21 };
            const int bar_bottom = l->wy1 - 10;
            for (int i = 0; i < 3; i++) {
                const int bx0 = l->wx0 + 10 + i * 8;
                const int bx1 = bx0 + 5;
                const int by0 = bar_bottom - k_bar_h[i];
                const bool on = (i < bars_active);
                fill_rrect_surf(s, bx0, by0, bx1, bar_bottom, 2,
                                on ? bar_col : fg, on ? 245 : 60,
                                on ? bar_col : fg, 0, 0);
            }
            if (!st->net_wifi_connected) {
                draw_line_surf(s, l->wx0 + 9, l->wy1 - 11, l->wx1 - 9, l->wy0 + 11,
                               1.0f, 0xEF4444u, 245);
            }
        }

        /* Subtle top-right pill with 3 mini horizontal slider glyphs. */
        fill_rrect_surf(s, l->px0, l->py0, l->px1, l->py1, 14,
                        bg, 165, bd, 155, 2);
        const int lx0 = l->px0 + 13;
        const int lx1 = l->px1 - 13;
        static const int k_knob_frac[3] = { 30, 68, 45 };
        for (int i = 0; i < 3; i++) {
            const int ly = l->py0 + 12 + i * 9;
            fill_rrect_surf(s, lx0, ly, lx1, ly + 2, 1, fg, 200, fg, 0, 0);
            const int kx = lx0 + ((lx1 - lx0) * k_knob_frac[i]) / 100;
            fill_circle_surf(s, kx, ly + 1, 3, acc, 235);
        }
        return;
    }

    const uint32_t btn_bg = lift_rgb(bg, 22);
    const uint32_t track_bg = lift_rgb(bg, 38);
    const int ix0 = l->cx0 + 28;
    const int ix1 = l->cx1 - 28;

    /* Main dark-glass card */
    fill_rrect_surf(s, l->cx0, l->cy0, l->cx1, l->cy1, 18,
                    bg, 238, bd, 240, 2);

    /* Header */
    draw_str_surf(s, ix0, l->cy0 + 15, "CONTROLS", 2, fg, 255);
    if (st->time_str[0] != '\0') {
        draw_str_surf(s, ix0 + 150, l->cy0 + 23, st->time_str, 1, acc, 240);
    }
    if (st->status_str[0] != '\0') {
        draw_str_surf(s, ix0 + 210, l->cy0 + 23, st->status_str, 1, fg, 180);
    }

    /* Network status line */
    const uint32_t net_col = net_status_color(st);
    fill_circle_surf(s, ix0 + 5, l->cy0 + 59, 4, net_col, 245);
    char net_line[96];
    if (st->net_eth_connected && st->net_wifi_connected) {
        if (st->net_ip[0] != '\0' && st->net_ssid[0] != '\0' && st->net_rssi != 0) {
            snprintf(net_line, sizeof(net_line), "ETH %s  WIFI %s (%ddBm)",
                     st->net_ip, st->net_ssid, st->net_rssi);
        } else if (st->net_ip[0] != '\0') {
            snprintf(net_line, sizeof(net_line), "ETH %s  WIFI CONNECTED", st->net_ip);
        } else {
            snprintf(net_line, sizeof(net_line), "ETH + WIFI CONNECTED");
        }
    } else if (st->net_eth_connected) {
        if (st->net_ip[0] != '\0') {
            snprintf(net_line, sizeof(net_line), "ETH %s", st->net_ip);
        } else {
            snprintf(net_line, sizeof(net_line), "ETH CONNECTED");
        }
    } else if (st->net_wifi_connected) {
        int pos = snprintf(net_line, sizeof(net_line), "WIFI");
        if (st->net_ssid[0] != '\0' && pos > 0 && (size_t)pos < sizeof(net_line)) {
            pos += snprintf(net_line + pos, sizeof(net_line) - (size_t)pos, " %s", st->net_ssid);
        }
        if (st->net_ip[0] != '\0' && pos > 0 && (size_t)pos < sizeof(net_line)) {
            pos += snprintf(net_line + pos, sizeof(net_line) - (size_t)pos, "  %s", st->net_ip);
        }
        if (st->net_rssi != 0 && pos > 0 && (size_t)pos < sizeof(net_line)) {
            pos += snprintf(net_line + pos, sizeof(net_line) - (size_t)pos, "  %d dBm", st->net_rssi);
        }
        if (st->net_ssid[0] == '\0' && st->net_ip[0] == '\0' && st->net_rssi == 0) {
            snprintf(net_line, sizeof(net_line), "WIFI CONNECTED");
        }
    } else {
        snprintf(net_line, sizeof(net_line), "WIFI OFFLINE");
    }
    const int net_text_x = ix0 + 16;
    const int max_net_px = (l->close_x0 - 8) - net_text_x;
    const int max_net_chars = (max_net_px > 0) ? (max_net_px / 8) : 0;
    if (max_net_chars > 0 && (int)strlen(net_line) > max_net_chars) {
        if ((size_t)max_net_chars < sizeof(net_line)) {
            net_line[max_net_chars] = '\0';
        }
    }
    draw_str_surf(s, net_text_x, l->cy0 + 51, net_line, 1,
                  (!st->net_wifi_connected && !st->net_eth_connected) ? 0xEF4444u : fg,
                  (!st->net_wifi_connected && !st->net_eth_connected) ? 240 : 210);

    const int close_box[4] = { l->close_x0, l->close_y0, l->close_x1, l->close_y1 };
    fill_rrect_surf(s, l->close_x0, l->close_y0, l->close_x1, l->close_y1, 10,
                    btn_bg, 255, bd, 160, 1);
    draw_centered_label(s, close_box, "X", 2, fg, 255);

    /* Divider line */
    fill_rrect_surf(s, ix0, l->cy0 + 71, ix1, l->cy0 + 73, 1, bd, 90, bd, 0, 0);

    /* Brightness row */
    char valbuf[24];
    draw_str_surf(s, ix0, l->cy0 + 82, "BRIGHTNESS", 1, fg, 220);
    snprintf(valbuf, sizeof(valbuf), "%d%%", clampi(st->brightness, 5, 100));
    draw_str_surf(s, ix1 - (int)strlen(valbuf) * 16, l->cy0 + 76, valbuf, 2, acc, 255);
    fill_rrect_surf(s, l->bl_minus[0], l->bl_minus[1], l->bl_minus[2], l->bl_minus[3], 12, btn_bg, 255, bd, 140, 1);
    draw_centered_label(s, l->bl_minus, "-", 2, fg, 255);
    draw_slider(s, l->bl_track, st->brightness, 5, 100, track_bg, acc, fg);
    fill_rrect_surf(s, l->bl_plus[0], l->bl_plus[1], l->bl_plus[2], l->bl_plus[3], 12, btn_bg, 255, bd, 140, 1);
    draw_centered_label(s, l->bl_plus, "+", 2, fg, 255);

    /* Volume row */
    draw_str_surf(s, ix0, l->cy0 + 182, "VOLUME", 1, fg, 220);
    if (st->volume <= 0) {
        snprintf(valbuf, sizeof(valbuf), "MUTE");
    } else {
        snprintf(valbuf, sizeof(valbuf), "%d%%", clampi(st->volume, 0, 100));
    }
    draw_str_surf(s, ix1 - (int)strlen(valbuf) * 16, l->cy0 + 176, valbuf, 2, acc, 255);
    fill_rrect_surf(s, l->vol_minus[0], l->vol_minus[1], l->vol_minus[2], l->vol_minus[3], 12, btn_bg, 255, bd, 140, 1);
    draw_centered_label(s, l->vol_minus, "-", 2, fg, 255);
    draw_slider(s, l->vol_track, st->volume, 0, 100, track_bg, acc, fg);
    fill_rrect_surf(s, l->vol_plus[0], l->vol_plus[1], l->vol_plus[2], l->vol_plus[3], 12, btn_bg, 255, bd, 140, 1);
    draw_centered_label(s, l->vol_plus, "+", 2, fg, 255);

    /* Screen timeout row */
    draw_str_surf(s, ix0, l->cy0 + 282, "SCREEN TIMEOUT", 1, fg, 220);
    for (int i = 0; i < 5; i++) {
        const bool active = (st->timeout_s == k_timeout_vals[i]);
        fill_rrect_surf(s,
                        l->to_btns[i][0], l->to_btns[i][1], l->to_btns[i][2], l->to_btns[i][3], 10,
                        active ? acc : btn_bg, 255, active ? fg : bd, active ? 220 : 120, 1);
        draw_centered_label(s, l->to_btns[i], k_timeout_labels[i], 2,
                            active ? bg : fg, 255);
    }

    /* Bottom action row */
    fill_rrect_surf(s,
                    l->act_sound[0], l->act_sound[1], l->act_sound[2], l->act_sound[3], 12,
                    st->sound_auto ? acc : btn_bg, 255, bd, 160, 1);
    draw_centered_label(s, l->act_sound,
                        st->sound_auto ? "SOUND: ON" : "SOUND: OFF", 1,
                        st->sound_auto ? bg : fg, 255);

    fill_rrect_surf(s,
                    l->act_mirror[0], l->act_mirror[1], l->act_mirror[2], l->act_mirror[3], 12,
                    btn_bg, 255, bd, 160, 1);
    draw_centered_label(s, l->act_mirror, "MIRROR", 1, fg, 255);

    fill_rrect_surf(s,
                    l->act_sleep[0], l->act_sleep[1], l->act_sleep[2], l->act_sleep[3], 12,
                    btn_bg, 255, bd, 160, 1);
    draw_centered_label(s, l->act_sleep, "SLEEP NOW", 1, fg, 255);

    fill_rrect_surf(s,
                    l->act_done[0], l->act_done[1], l->act_done[2], l->act_done[3], 12,
                    acc, 240, fg, 180, 1);
    draw_centered_label(s, l->act_done, "DONE", 2, bg, 255);
}

face_rect_t face_hud_draw(uint16_t *fb, int screen_w, int screen_h, const face_hud_state_t *st)
{
    face_rect_t dirty = { 0, 0, 0, 0, false };
    if (fb == NULL || st == NULL || screen_w < 120 || screen_h < 100) {
        return dirty;
    }
    hud_layout_t l;
    compute_layout(screen_w, screen_h, &l);
    dirty = hud_dirty_rect(screen_w, screen_h, st, &l);
    if (!dirty.valid) return dirty;

    hud_surf_t s = {
        .rgb = fb,
        .alpha = NULL,
        .w = screen_w,
        .h = screen_h,
        .ox = 0,
        .oy = 0,
        .glyph_blk = NULL,
        .glyph_wht = NULL,
    };
    render_hud_to_surf(&s, st, &l);
    return dirty;
}

/* ---- cached HUD sprite ---- */

static bool hud_state_eq(const face_hud_state_t *a, const face_hud_state_t *b)
{
    if (a->open != b->open ||
        a->brightness != b->brightness ||
        a->volume != b->volume ||
        a->sound_auto != b->sound_auto ||
        a->timeout_s != b->timeout_s ||
        a->net_wifi_connected != b->net_wifi_connected ||
        a->net_eth_connected != b->net_eth_connected ||
        a->net_wifi_bars != b->net_wifi_bars ||
        a->bg_rgb != b->bg_rgb ||
        a->border_rgb != b->border_rgb ||
        a->fg_rgb != b->fg_rgb ||
        a->accent_rgb != b->accent_rgb ||
        a->host_connected != b->host_connected ||
        a->battery_present != b->battery_present ||
        a->battery_charging != b->battery_charging ||
        a->battery_pct != b->battery_pct ||
        a->battery_mv != b->battery_mv ||
        strcmp(a->time_str, b->time_str) != 0 ||
        strcmp(a->status_str, b->status_str) != 0) {
        return false;
    }
    if (a->open) {
        return a->net_rssi == b->net_rssi &&
               strcmp(a->net_ssid, b->net_ssid) == 0 &&
               strcmp(a->net_ip, b->net_ip) == 0;
    }
    return true;
}

void face_hud_sprite_init(face_hud_sprite_t *sp)
{
    if (sp == NULL) return;
    memset(sp, 0, sizeof(*sp));
}

void face_hud_sprite_free(face_hud_sprite_t *sp)
{
    if (sp == NULL) return;
    void (*ff)(void *) = sp->free_fn ? sp->free_fn : free;
    if (sp->rgb != NULL) ff(sp->rgb);
    if (sp->alpha != NULL) ff(sp->alpha);
    memset(sp, 0, sizeof(*sp));
}

bool face_hud_sprite_prepare(face_hud_sprite_t *sp, int screen_w, int screen_h,
                             const face_hud_state_t *st,
                             void *(*alloc_fn)(size_t), void (*free_fn)(void *))
{
    if (sp == NULL || st == NULL || screen_w < 120 || screen_h < 100) {
        return false;
    }
    if (sp->valid && sp->rgb != NULL && sp->alpha != NULL &&
        sp->screen_w == screen_w && sp->screen_h == screen_h &&
        hud_state_eq(&sp->key, st)) {
        return true; /* cache hit */
    }

    hud_layout_t l;
    compute_layout(screen_w, screen_h, &l);
    const face_rect_t dirty = hud_dirty_rect(screen_w, screen_h, st, &l);
    if (!dirty.valid) {
        face_hud_sprite_free(sp);
        return false;
    }

    void *(*af)(size_t) = alloc_fn ? alloc_fn : malloc;
    void (*ff)(void *) = free_fn ? free_fn : free;
    const int sw = dirty.x1 - dirty.x0;
    const int sh = dirty.y1 - dirty.y0;
    const size_t px_count = (size_t)sw * (size_t)sh;
    const uint32_t next_gen = (sp->gen + 1u == 0u) ? 1u : (sp->gen + 1u);

    uint16_t *rgb = NULL;
    uint8_t *alpha = NULL;
    if (sp->valid && sp->rgb != NULL && sp->alpha != NULL &&
        sp->w == sw && sp->h == sh && sp->free_fn == ff) {
        rgb = sp->rgb;
        alpha = sp->alpha;
    } else {
        face_hud_sprite_free(sp);
        rgb = af(px_count * sizeof(uint16_t));
        alpha = af(px_count);
        if (rgb == NULL || alpha == NULL) {
            if (rgb != NULL) ff(rgb);
            if (alpha != NULL) ff(alpha);
            return false;
        }
    }

    const size_t gbytes = (size_t)GLYPH_SCRATCH_DIM * (size_t)GLYPH_SCRATCH_DIM * sizeof(uint16_t);
    uint16_t *gblk = af(gbytes);
    uint16_t *gwht = af(gbytes);
    if (gblk == NULL || gwht == NULL) {
        if (gblk != NULL) ff(gblk);
        if (gwht != NULL) ff(gwht);
        if (rgb == sp->rgb) {
            face_hud_sprite_free(sp);
        } else {
            ff(rgb);
            ff(alpha);
        }
        return false;
    }

    memset(rgb, 0, px_count * sizeof(uint16_t));
    memset(alpha, 0, px_count);

    hud_surf_t surf = {
        .rgb = rgb,
        .alpha = alpha,
        .w = sw,
        .h = sh,
        .ox = dirty.x0,
        .oy = dirty.y0,
        .glyph_blk = gblk,
        .glyph_wht = gwht,
    };
    render_hud_to_surf(&surf, st, &l);

    ff(gblk);
    ff(gwht);

    sp->x0 = dirty.x0;
    sp->y0 = dirty.y0;
    sp->w = sw;
    sp->h = sh;
    sp->rgb = rgb;
    sp->alpha = alpha;
    memset(&sp->key, 0, sizeof(sp->key));
    sp->key = *st;
    sp->screen_w = screen_w;
    sp->screen_h = screen_h;
    sp->gen = next_gen;
    sp->free_fn = ff;
    sp->valid = true;
    return true;
}

static void hud_blit_row_swar(uint16_t *dst, const uint16_t *srgb, const uint8_t *sa, int count)
{
    int i = 0;
    while (i < count) {
        const uint8_t a0 = sa[i];
        if (a0 == 0u) {
            i++;
            while (i + 4 <= count && (((uintptr_t)(sa + i) & 3u) != 0u) && sa[i] == 0u) i++;
            while (i + 4 <= count) {
                uint32_t w;
                memcpy(&w, sa + i, 4);
                if (w != 0u) break;
                i += 4;
            }
            while (i < count && sa[i] == 0u) i++;
            continue;
        }
        if (a0 == 255u) {
            const int start = i;
            i++;
            while (i + 4 <= count && (((uintptr_t)(sa + i) & 3u) != 0u) && sa[i] == 255u) i++;
            while (i + 4 <= count) {
                uint32_t w;
                memcpy(&w, sa + i, 4);
                if (w != 0xFFFFFFFFu) break;
                i += 4;
            }
            while (i < count && sa[i] == 255u) i++;
            memcpy(dst + start, srgb + start, (size_t)(i - start) * sizeof(uint16_t));
            continue;
        }
        const uint32_t a6 = (uint32_t)((a0 + 2u) >> 2);
        const uint32_t inv6 = 64u - a6;
        do {
            const uint16_t d = dst[i];
            const uint16_t s = srgb[i];
            const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * inv6 +
                                  (uint32_t)(s & 0xF81Fu) * a6 + 0x00010020u) >> 6) & 0xF81Fu;
            const uint32_t g  = (((uint32_t)(d & 0x07E0u) * inv6 +
                                  (uint32_t)(s & 0x07E0u) * a6 + 0x00000400u) >> 6) & 0x07E0u;
            dst[i] = (uint16_t)(rb | g);
            i++;
        } while (i < count && sa[i] == a0);
    }
}

face_rect_t face_hud_sprite_blit(uint16_t *fb, int screen_w, int screen_h,
                                 const face_hud_sprite_t *sp)
{
    if (fb == NULL || sp == NULL || !sp->valid || sp->rgb == NULL || sp->alpha == NULL) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }
    const int x0 = clampi(sp->x0, 0, screen_w);
    const int y0 = clampi(sp->y0, 0, screen_h);
    const int x1 = clampi(sp->x0 + sp->w, x0, screen_w);
    const int y1 = clampi(sp->y0 + sp->h, y0, screen_h);
    if (x1 <= x0 || y1 <= y0) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }

    const int count = x1 - x0;
    const int sx_off = x0 - sp->x0;
    for (int y = y0; y < y1; y++) {
        const int sy = y - sp->y0;
        const uint16_t *srgb = sp->rgb + (size_t)sy * (size_t)sp->w + (size_t)sx_off;
        const uint8_t *sa = sp->alpha + (size_t)sy * (size_t)sp->w + (size_t)sx_off;
        uint16_t *dst = fb + (size_t)y * (size_t)screen_w + x0;
        hud_blit_row_swar(dst, srgb, sa, count);
    }
    return (face_rect_t){ x0, y0, x1, y1, true };
}

static int slider_value_from_x(const int track[4], int x, int vmin, int vmax)
{
    const int tw = track[2] - track[0];
    if (tw <= 0) return vmin;
    int dx = clampi(x - track[0], 0, tw);
    return vmin + (dx * (vmax - vmin) + tw / 2) / tw;
}

face_hud_result_t face_hud_touch(int screen_w, int screen_h, const face_hud_state_t *st,
                                 int x, int y, bool is_new, int start_x, int start_y)
{
    face_hud_result_t res = { FACE_HUD_ACT_NONE, 0, false };
    if (st == NULL) return res;
    hud_layout_t l;
    compute_layout(screen_w, screen_h, &l);

    if (!st->open) {
        if (st->battery_present && is_new &&
            x >= l.bx0 - 4 && x <= l.bx1 + 4 && y >= l.by0 - 12 && y <= l.by1 + 12) {
            res.kind = FACE_HUD_ACT_OPEN;
            res.consumed = true;
            return res;
        }
        if (is_new && x >= l.ax0 && x <= l.ax1 &&
            y >= l.ay0 && y <= l.ay1) {
            res.kind = FACE_HUD_ACT_LAUNCHER;
            res.consumed = true;
            return res;
        }
        if (is_new && x >= l.wx0 - 10 && x <= l.px1 + 12 &&
            y >= l.py0 - 12 && y <= l.py1 + 12) {
            res.kind = FACE_HUD_ACT_OPEN;
            res.consumed = true;
            return res;
        }
        if (!is_new && start_y <= 64 && (y - start_y) >= 48) {
            res.kind = FACE_HUD_ACT_OPEN;
            res.consumed = true;
            return res;
        }
        (void)start_x;
        return res;
    }

    res.consumed = true;
    const int close_box[4] = { l.close_x0, l.close_y0, l.close_x1, l.close_y1 };

    /* Tap outside card closes */
    if (is_new && (x < l.cx0 || x >= l.cx1 || y < l.cy0 || y >= l.cy1)) {
        res.kind = FACE_HUD_ACT_CLOSE;
        return res;
    }

    if (is_new && (in_box(close_box, x, y) || in_box(l.act_done, x, y))) {
        res.kind = FACE_HUD_ACT_CLOSE;
        return res;
    }

    /* Slider dragging locks to the row where the finger started. */
    const int bl_hit[4] = { l.bl_track[0] - 10, l.bl_minus[1] - 10, l.bl_track[2] + 10, l.bl_minus[3] + 10 };
    const int vol_hit[4] = { l.vol_track[0] - 10, l.vol_minus[1] - 10, l.vol_track[2] + 10, l.vol_minus[3] + 10 };
    if (in_box(bl_hit, start_x, start_y)) {
        res.kind = FACE_HUD_ACT_BRIGHTNESS;
        res.value = slider_value_from_x(l.bl_track, x, 5, 100);
        return res;
    }
    if (in_box(vol_hit, start_x, start_y)) {
        res.kind = FACE_HUD_ACT_VOLUME;
        res.value = slider_value_from_x(l.vol_track, x, 0, 100);
        return res;
    }

    if (!is_new) {
        return res;
    }

    if (in_box(l.bl_minus, x, y)) {
        res.kind = FACE_HUD_ACT_BRIGHTNESS;
        res.value = clampi(st->brightness - 10, 5, 100);
        return res;
    }
    if (in_box(l.bl_plus, x, y)) {
        res.kind = FACE_HUD_ACT_BRIGHTNESS;
        res.value = clampi(st->brightness + 10, 5, 100);
        return res;
    }
    if (in_box(l.vol_minus, x, y)) {
        res.kind = FACE_HUD_ACT_VOLUME;
        res.value = clampi(st->volume - 10, 0, 100);
        return res;
    }
    if (in_box(l.vol_plus, x, y)) {
        res.kind = FACE_HUD_ACT_VOLUME;
        res.value = clampi(st->volume + 10, 0, 100);
        return res;
    }
    for (int i = 0; i < 5; i++) {
        if (in_box(l.to_btns[i], x, y)) {
            res.kind = FACE_HUD_ACT_TIMEOUT;
            res.value = (int)k_timeout_vals[i];
            return res;
        }
    }
    if (in_box(l.act_sound, x, y)) {
        res.kind = FACE_HUD_ACT_SOUND_TOGGLE;
        return res;
    }
    if (in_box(l.act_mirror, x, y)) {
        res.kind = FACE_HUD_ACT_MIRROR;
        return res;
    }
    if (in_box(l.act_sleep, x, y)) {
        res.kind = FACE_HUD_ACT_SLEEP_NOW;
        return res;
    }
    return res;
}
