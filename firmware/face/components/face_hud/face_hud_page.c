/*
 * face_hud_page: dedicated full-screen opaque RGB565 Kagamian OS Controls
 * page (1024x600). Replaces the floating face-overlay card when Controls is
 * open so nothing overlays the companion face.
 *
 * Pure C99, zero heap allocation, opaque span fills only.
 */
#include "face_hud.h"

#include <stdio.h>
#include <string.h>

#include "face_text.h"

/* ---- Palette (aligned with face_launcher dark-glass OS theme) ---- */
#define CP_BG           0x070B14u
#define CP_CHROME       0x0B1220u
#define CP_CARD         0x0F172Au
#define CP_BORDER       0x1E293Bu
#define CP_BORDER_HI    0x334155u
#define CP_BTN          0x172235u
#define CP_TRACK        0x223047u
#define CP_FG           0xF8FAFCu
#define CP_MUTED        0x94A3B8u
#define CP_DIM          0x64748Bu
#define CP_CYAN         0x38BDF8u
#define CP_CYAN_BG      0x0C2D42u
#define CP_EMERALD      0x22C55Eu
#define CP_EMERALD_BG   0x0D2B22u
#define CP_TEAL         0x14B8A6u
#define CP_TEAL_BG      0x0C2B2Bu
#define CP_AMBER        0xF59E0Bu
#define CP_AMBER_BG     0x2B210Cu
#define CP_RED          0xEF4444u
#define CP_INDIGO       0x818CF8u
#define CP_INDIGO_BG    0x1A1F3Du

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint16_t rgb565(uint32_t rgb)
{
    const int r = (int)((rgb >> 16) & 0xFFu);
    const int g = (int)((rgb >> 8) & 0xFFu);
    const int b = (int)(rgb & 0xFFu);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static int isqrt_i(int n)
{
    if (n <= 0) return 0;
    int x = n;
    int y = (x + 1) / 2;
    while (y < x) {
        x = y;
        y = (x + n / x) / 2;
    }
    return x;
}

static void fill_span_solid(uint16_t *dst, int count, uint16_t col)
{
    int i = 0;
    if (count >= 2 && (((uintptr_t)dst & 2u) != 0u)) {
        dst[i++] = col;
    }
    const uint32_t c2 = ((uint32_t)col << 16) | (uint32_t)col;
    while (i + 2 <= count) {
        memcpy(dst + i, &c2, 4);
        i += 2;
    }
    if (i < count) {
        dst[i] = col;
    }
}

static void fill_rect(uint16_t *fb, int w, int h, int x0, int y0, int x1, int y1, uint16_t col)
{
    if (y0 < 0) y0 = 0;
    if (y1 > h) y1 = h;
    if (x0 < 0) x0 = 0;
    if (x1 > w) x1 = w;
    if (x1 <= x0 || y1 <= y0) return;
    const int span = x1 - x0;
    for (int y = y0; y < y1; y++) {
        fill_span_solid(fb + (size_t)y * (size_t)w + x0, span, col);
    }
}

static int rrect_inset(int y, int y0, int y1, int rad)
{
    if (rad <= 0) return 0;
    int dy = -1;
    if (y < y0 + rad) {
        dy = (y0 + rad) - y;
    } else if (y >= y1 - rad) {
        dy = y - (y1 - rad - 1);
    }
    if (dy <= 0) return 0;
    const int span = rad * rad - dy * dy;
    if (span <= 0) return rad;
    const int dx = isqrt_i(span);
    return clampi(rad - dx, 0, rad);
}

static void fill_rrect(uint16_t *fb, int w, int h,
                       int x0, int y0, int x1, int y1, int rad, uint16_t col)
{
    if (x1 <= x0 || y1 <= y0) return;
    const int max_r = ((x1 - x0) < (y1 - y0) ? (x1 - x0) : (y1 - y0)) / 2;
    if (rad > max_r) rad = max_r;
    if (rad < 0) rad = 0;
    const int cy0 = clampi(y0, 0, h);
    const int cy1 = clampi(y1, 0, h);
    for (int y = cy0; y < cy1; y++) {
        const int inset = rrect_inset(y, y0, y1, rad);
        const int sx0 = clampi(x0 + inset, 0, w);
        const int sx1 = clampi(x1 - inset, sx0, w);
        if (sx1 > sx0) {
            fill_span_solid(fb + (size_t)y * (size_t)w + sx0, sx1 - sx0, col);
        }
    }
}

static void fill_rrect_border(uint16_t *fb, int w, int h,
                              int x0, int y0, int x1, int y1, int rad,
                              uint16_t fill, uint16_t border, int bw)
{
    fill_rrect(fb, w, h, x0, y0, x1, y1, rad, border);
    if (bw > 0) {
        const int irad = (rad > bw) ? (rad - bw) : 0;
        fill_rrect(fb, w, h, x0 + bw, y0 + bw, x1 - bw, y1 - bw, irad, fill);
    }
}

static void fill_circle(uint16_t *fb, int w, int h, int cx, int cy, int r, uint16_t col)
{
    if (r <= 0) return;
    const int y0 = clampi(cy - r, 0, h - 1);
    const int y1 = clampi(cy + r, 0, h - 1);
    for (int y = y0; y <= y1; y++) {
        const int dy = y - cy;
        const int rem = r * r - dy * dy;
        if (rem < 0) continue;
        const int dx = isqrt_i(rem);
        const int sx0 = clampi(cx - dx, 0, w);
        const int sx1 = clampi(cx + dx + 1, sx0, w);
        if (sx1 > sx0) {
            fill_span_solid(fb + (size_t)y * (size_t)w + sx0, sx1 - sx0, col);
        }
    }
}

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

static void draw_centered_text(uint16_t *fb, int w, int h, const int box[4],
                               const char *txt, int scale, uint32_t fg_rgb)
{
    if (txt == NULL || txt[0] == '\0') return;
    const int tw = face_text_measure_str(txt, scale);
    const int th = 16 * scale;
    const int tx = box[0] + ((box[2] - box[0]) - tw) / 2;
    const int ty = box[1] + ((box[3] - box[1]) - th) / 2;
    face_text_draw_str(fb, w, h, tx, ty, txt, scale, fg_rgb, 255);
}

static void clip_chars(char *buf, size_t cap, int max_px, int scale)
{
    if (buf == NULL || cap == 0 || max_px <= 0 || scale <= 0) return;
    const int cw = 8 * scale;
    int max_chars = max_px / cw;
    if (max_chars < 0) max_chars = 0;
    const size_t len = strlen(buf);
    if ((int)len > max_chars && (size_t)max_chars < cap) {
        buf[max_chars] = '\0';
    }
}

/* ---- Layout geometry (exact 1024x600 design, cleanly scaled otherwise) ---- */
typedef struct {
    int hdr_h;
    int dock_y0;
    int close_btn[4];
    int card_da[4];
    int card_to[4];
    int card_qt[4];
    int card_dn[4];
    int bl_minus[4], bl_plus[4], bl_track[4];
    int vol_minus[4], vol_plus[4], vol_track[4];
    int idle_btn[4];
    int to_btns[5][4];
    int q_tiles[4][4];
    int dock_btns[5][4];
} page_layout_t;

static inline int sx(int v, int w) { return (v * w) / 1024; }
static inline int sy(int v, int h) { return (v * h) / 600; }

static void compute_page_layout(int w, int h, page_layout_t *l)
{
    memset(l, 0, sizeof(*l));
    l->hdr_h = sy(64, h);
    l->dock_y0 = sy(528, h);

    set_box(l->close_btn, sx(876, w), sy(12, h), sx(1000, w), sy(52, h));

    set_box(l->card_da, sx(24, w), sy(78, h), sx(574, w), sy(336, h));
    set_box(l->card_to, sx(24, w), sy(352, h), sx(574, w), sy(514, h));
    set_box(l->card_qt, sx(594, w), sy(78, h), sx(1000, w), sy(336, h));
    set_box(l->card_dn, sx(594, w), sy(352, h), sx(1000, w), sy(514, h));

    set_box(l->bl_minus, sx(46, w), sy(154, h), sx(104, w), sy(204, h));
    set_box(l->bl_track, sx(124, w), sy(171, h), sx(474, w), sy(187, h));
    set_box(l->bl_plus,  sx(494, w), sy(154, h), sx(552, w), sy(204, h));

    set_box(l->vol_minus, sx(46, w), sy(264, h), sx(104, w), sy(314, h));
    set_box(l->vol_track, sx(124, w), sy(281, h), sx(474, w), sy(297, h));
    set_box(l->vol_plus,  sx(494, w), sy(264, h), sx(552, w), sy(314, h));

    set_box(l->idle_btn, sx(378, w), sy(360, h), sx(552, w), sy(392, h));

    for (int i = 0; i < 5; i++) {
        const int bx0 = 46 + i * 103;
        set_box(l->to_btns[i], sx(bx0, w), sy(408, h), sx(bx0 + 93, w), sy(466, h));
    }

    set_box(l->q_tiles[0], sx(616, w), sy(122, h), sx(791, w), sy(216, h));
    set_box(l->q_tiles[1], sx(803, w), sy(122, h), sx(978, w), sy(216, h));
    set_box(l->q_tiles[2], sx(616, w), sy(228, h), sx(791, w), sy(322, h));
    set_box(l->q_tiles[3], sx(803, w), sy(228, h), sx(978, w), sy(322, h));

    set_box(l->dock_btns[0], sx(24, w),  sy(540, h), sx(224, w),  sy(586, h));
    set_box(l->dock_btns[1], sx(238, w), sy(540, h), sx(418, w),  sy(586, h));
    set_box(l->dock_btns[2], sx(432, w), sy(540, h), sx(628, w),  sy(586, h));
    set_box(l->dock_btns[3], sx(642, w), sy(540, h), sx(818, w),  sy(586, h));
    set_box(l->dock_btns[4], sx(832, w), sy(540, h), sx(1000, w), sy(586, h));
}

static const uint32_t k_timeout_vals[5] = { 60u, 300u, 900u, 1800u, 0u };
static const char *const k_timeout_labels[5] = { "1m", "5m", "15m", "30m", "OFF" };

static void draw_page_slider(uint16_t *fb, int w, int h, const int track[4],
                             int val, int vmin, int vmax, uint32_t accent_rgb)
{
    const int tw = track[2] - track[0];
    const int th = track[3] - track[1];
    if (tw <= 4 || th <= 2) return;
    const int clamped = clampi(val, vmin, vmax);
    const int fill_w = (vmax > vmin) ? ((clamped - vmin) * tw) / (vmax - vmin) : 0;
    const int rad = th / 2;
    fill_rrect(fb, w, h, track[0], track[1], track[2], track[3], rad, rgb565(CP_TRACK));
    if (fill_w > 4) {
        fill_rrect(fb, w, h, track[0], track[1], track[0] + fill_w, track[3], rad, rgb565(accent_rgb));
    }
    const int cy = (track[1] + track[3]) / 2;
    const int kr_outer = clampi(sy(17, h), 8, 22);
    const int kr_inner = clampi(sy(8, h), 4, 12);
    const int kx = clampi(track[0] + fill_w, track[0] + 6, track[2] - 6);
    fill_circle(fb, w, h, kx, cy, kr_outer, rgb565(CP_FG));
    fill_circle(fb, w, h, kx, cy, kr_inner, rgb565(accent_rgb));
}

static void draw_toggle_tile(uint16_t *fb, int w, int h, const int box[4],
                             bool on, uint32_t on_col, uint32_t on_bg,
                             const char *title, const char *sub)
{
    const int rad = clampi(sy(12, h), 6, 14);
    fill_rrect_border(fb, w, h, box[0], box[1], box[2], box[3], rad,
                      rgb565(on ? on_bg : CP_BTN),
                      rgb565(on ? on_col : CP_BORDER_HI),
                      on ? 2 : 1);

    /* Top-left status dot */
    fill_circle(fb, w, h, box[0] + sx(18, w), box[1] + sy(20, h), clampi(sy(5, h), 3, 6),
                rgb565(on ? on_col : CP_DIM));

    /* Top-right ON / OFF pill */
    const int px1 = box[2] - sx(10, w);
    const int px0 = px1 - sx(46, w);
    const int py0 = box[1] + sy(10, h);
    const int py1 = py0 + sy(22, h);
    const int pbox[4] = { px0, py0, px1, py1 };
    fill_rrect(fb, w, h, px0, py0, px1, py1, clampi((py1 - py0) / 2, 4, 11),
               rgb565(on ? on_col : CP_BORDER_HI));
    draw_centered_text(fb, w, h, pbox, on ? "ON" : "OFF", 1, on ? CP_BG : CP_MUTED);

    /* Title & subtitle */
    char tbuf[32];
    char sbuf[32];
    snprintf(tbuf, sizeof(tbuf), "%s", title ? title : "");
    snprintf(sbuf, sizeof(sbuf), "%s", sub ? sub : "");
    const int max_px = (box[2] - box[0]) - sx(24, w);
    clip_chars(tbuf, sizeof(tbuf), max_px, 1);
    clip_chars(sbuf, sizeof(sbuf), max_px, 1);
    face_text_draw_str(fb, w, h, box[0] + sx(14, w), box[1] + sy(40, h),
                       tbuf, 1, on ? CP_FG : 0xCBD5E1u, 255);
    face_text_draw_str(fb, w, h, box[0] + sx(14, w), box[1] + sy(64, h),
                       sbuf, 1, on ? 0xCBD5E1u : CP_DIM, 255);
}

void face_hud_page_draw(uint16_t *fb, int screen_w, int screen_h, const face_hud_state_t *st)
{
    if (fb == NULL || st == NULL || screen_w < 240 || screen_h < 160) {
        return;
    }
    const int w = screen_w;
    const int h = screen_h;
    const uint32_t acc = (st->accent_rgb != 0u) ? st->accent_rgb : CP_CYAN;
    page_layout_t l;
    compute_page_layout(w, h, &l);

    /* 1. Uniform opaque deep-space backdrop (no fox face underneath, no banding). */
    const uint16_t bg565 = rgb565(CP_BG);
    fill_span_solid(fb, w * h, bg565);

    /* 2. Top Header Bar */
    fill_rect(fb, w, h, 0, 0, w, l.hdr_h, rgb565(CP_CHROME));
    fill_rect(fb, w, h, 0, l.hdr_h - 1, w, l.hdr_h, rgb565(CP_BORDER));

    /* Rounded sliders icon badge */
    const int ix0 = sx(20, w), iy0 = sy(14, h), ix1 = sx(56, w), iy1 = sy(50, h);
    fill_rrect_border(fb, w, h, ix0, iy0, ix1, iy1, 9, rgb565(CP_CYAN_BG), rgb565(CP_CYAN), 1);
    static const int k_ico_knob[3] = { 30, 70, 45 };
    for (int i = 0; i < 3; i++) {
        const int ly = iy0 + sy(10, h) + i * sy(8, h);
        const int lx0 = ix0 + sx(7, w);
        const int lx1 = ix1 - sx(7, w);
        fill_rect(fb, w, h, lx0, ly, lx1, ly + 2, rgb565(CP_FG));
        const int kx = lx0 + ((lx1 - lx0) * k_ico_knob[i]) / 100;
        fill_circle(fb, w, h, kx, ly + 1, 3, rgb565(CP_CYAN));
    }

    face_text_draw_str(fb, w, h, sx(68, w), sy(16, h), "CONTROLS", (w >= 640) ? 2 : 1, CP_FG, 255);

    if (st->status_str[0] != '\0' && w >= 520) {
        char pbuf[48];
        snprintf(pbuf, sizeof(pbuf), "%s", st->status_str);
        clip_chars(pbuf, sizeof(pbuf), sx(184, w), 1);
        const int pw = face_text_measure_str(pbuf, 1) + sx(20, w);
        const int px0 = sx(212, w);
        const int px1 = clampi(px0 + pw, px0 + 40, sx(420, w));
        fill_rrect_border(fb, w, h, px0, sy(18, h), px1, sy(46, h), 10,
                          rgb565(CP_CARD), rgb565(CP_BORDER_HI), 1);
        face_text_draw_str(fb, w, h, px0 + sx(10, w), sy(24, h), pbuf, 1, acc, 255);
    }

    if (st->battery_present && w >= 720) {
        const int pct = clampi(st->battery_pct, 0, 100);
        const uint32_t bcol = st->battery_charging ? CP_CYAN
                              : (pct >= 50 ? CP_EMERALD : (pct >= 20 ? CP_AMBER : CP_RED));
        char bbuf[24];
        snprintf(bbuf, sizeof(bbuf), "%s%d%% %.2fV",
                 st->battery_charging ? "+" : "",
                 pct, (double)st->battery_mv / 1000.0);
        const int bx0 = sx(586, w);
        const int bx1 = sx(742, w);
        const int by0 = sy(16, h);
        const int by1 = sy(48, h);
        fill_rrect_border(fb, w, h, bx0, by0, bx1, by1, 10,
                          rgb565(CP_CARD), rgb565(st->battery_charging ? CP_CYAN : CP_BORDER_HI), 1);
        /* Mini battery icon */
        const int icx0 = bx0 + sx(10, w);
        const int icy0 = by0 + sy(9, h);
        fill_rrect_border(fb, w, h, icx0, icy0, icx0 + 20, icy0 + 14, 2,
                          rgb565(CP_CARD), rgb565(CP_FG), 1);
        fill_rect(fb, w, h, icx0 + 20, icy0 + 4, icx0 + 22, icy0 + 10, rgb565(CP_FG));
        const int fw = (pct * 16 + 50) / 100;
        if (fw > 0) {
            fill_rect(fb, w, h, icx0 + 2, icy0 + 2, icx0 + 2 + fw, icy0 + 12, rgb565(bcol));
        }
        face_text_draw_str(fb, w, h, icx0 + 28, by0 + sy(8, h), bbuf, 1, bcol, 255);
    }

    if (st->time_str[0] != '\0' && w >= 520) {
        const int tscale = (w >= 640) ? 2 : 1;
        const int tw = face_text_measure_str(st->time_str, tscale);
        face_text_draw_str(fb, w, h, l.close_btn[0] - sx(20, w) - tw, sy(16, h),
                           st->time_str, tscale, CP_MUTED, 255);
    }

    fill_rrect_border(fb, w, h,
                      l.close_btn[0], l.close_btn[1], l.close_btn[2], l.close_btn[3],
                      12, rgb565(CP_CYAN_BG), rgb565(CP_CYAN), 2);
    draw_centered_text(fb, w, h, l.close_btn,
                       st->from_launcher ? "< APPS" : "DONE",
                       (w >= 640) ? 2 : 1, CP_FG);

    /* 3. Card 1: DISPLAY & AUDIO */
    fill_rrect_border(fb, w, h,
                      l.card_da[0], l.card_da[1], l.card_da[2], l.card_da[3],
                      16, rgb565(CP_CARD), rgb565(CP_BORDER), 1);
    face_text_draw_str(fb, w, h, sx(46, w), sy(92, h), "DISPLAY & AUDIO", 1, CP_MUTED, 255);

    char valbuf[24];
    face_text_draw_str(fb, w, h, sx(46, w), sy(120, h), "BRIGHTNESS", 1, 0xCBD5E1u, 255);
    snprintf(valbuf, sizeof(valbuf), "%d%%", clampi(st->brightness, 5, 100));
    const int bscale = (w >= 640) ? 2 : 1;
    face_text_draw_str(fb, w, h, sx(552, w) - face_text_measure_str(valbuf, bscale),
                       sy(112, h), valbuf, bscale, CP_CYAN, 255);
    fill_rrect_border(fb, w, h, l.bl_minus[0], l.bl_minus[1], l.bl_minus[2], l.bl_minus[3],
                      12, rgb565(CP_BTN), rgb565(CP_BORDER_HI), 1);
    draw_centered_text(fb, w, h, l.bl_minus, "-", bscale, CP_FG);
    draw_page_slider(fb, w, h, l.bl_track, st->brightness, 5, 100, CP_CYAN);
    fill_rrect_border(fb, w, h, l.bl_plus[0], l.bl_plus[1], l.bl_plus[2], l.bl_plus[3],
                      12, rgb565(CP_BTN), rgb565(CP_BORDER_HI), 1);
    draw_centered_text(fb, w, h, l.bl_plus, "+", bscale, CP_FG);

    fill_rect(fb, w, h, sx(46, w), sy(216, h), sx(552, w), sy(217, h), rgb565(CP_BORDER));

    face_text_draw_str(fb, w, h, sx(46, w), sy(230, h), "VOLUME", 1, 0xCBD5E1u, 255);
    const bool muted = (st->volume <= 0);
    if (muted) {
        snprintf(valbuf, sizeof(valbuf), "MUTE");
    } else {
        snprintf(valbuf, sizeof(valbuf), "%d%%", clampi(st->volume, 0, 100));
    }
    face_text_draw_str(fb, w, h, sx(552, w) - face_text_measure_str(valbuf, bscale),
                       sy(222, h), valbuf, bscale, muted ? CP_AMBER : CP_CYAN, 255);
    fill_rrect_border(fb, w, h, l.vol_minus[0], l.vol_minus[1], l.vol_minus[2], l.vol_minus[3],
                      12, rgb565(CP_BTN), rgb565(CP_BORDER_HI), 1);
    draw_centered_text(fb, w, h, l.vol_minus, "-", bscale, CP_FG);
    draw_page_slider(fb, w, h, l.vol_track, st->volume, 0, 100, muted ? CP_AMBER : CP_CYAN);
    fill_rrect_border(fb, w, h, l.vol_plus[0], l.vol_plus[1], l.vol_plus[2], l.vol_plus[3],
                      12, rgb565(CP_BTN), rgb565(CP_BORDER_HI), 1);
    draw_centered_text(fb, w, h, l.vol_plus, "+", bscale, CP_FG);

    /* 4. Card 2: SCREEN TIMEOUT & IDLE MODE */
    fill_rrect_border(fb, w, h,
                      l.card_to[0], l.card_to[1], l.card_to[2], l.card_to[3],
                      16, rgb565(CP_CARD), rgb565(CP_BORDER), 1);
    face_text_draw_str(fb, w, h, sx(46, w), sy(368, h), "SCREEN TIMEOUT", 1, CP_MUTED, 255);

    fill_rrect_border(fb, w, h,
                      l.idle_btn[0], l.idle_btn[1], l.idle_btn[2], l.idle_btn[3],
                      10,
                      rgb565(st->idle_world ? CP_EMERALD_BG : CP_BTN),
                      rgb565(st->idle_world ? CP_EMERALD : CP_BORDER_HI),
                      st->idle_world ? 2 : 1);
    draw_centered_text(fb, w, h, l.idle_btn,
                       st->idle_world ? "IDLE: WORLD" : "IDLE: SLEEP",
                       1, st->idle_world ? CP_EMERALD : CP_FG);

    for (int i = 0; i < 5; i++) {
        const bool active = (st->timeout_s == k_timeout_vals[i]);
        fill_rrect_border(fb, w, h,
                          l.to_btns[i][0], l.to_btns[i][1], l.to_btns[i][2], l.to_btns[i][3],
                          12,
                          rgb565(active ? CP_CYAN : CP_BTN),
                          rgb565(active ? CP_FG : CP_BORDER_HI),
                          active ? 2 : 1);
        draw_centered_text(fb, w, h, l.to_btns[i], k_timeout_labels[i],
                           (w >= 640) ? 2 : 1, active ? CP_BG : CP_FG);
    }
    face_text_draw_str(fb, w, h, sx(46, w), sy(482, h), "Auto-saved to NVS flash", 1, CP_DIM, 255);

    /* 5. Card 3: QUICK TOGGLES (2x2 grid) */
    fill_rrect_border(fb, w, h,
                      l.card_qt[0], l.card_qt[1], l.card_qt[2], l.card_qt[3],
                      16, rgb565(CP_CARD), rgb565(CP_BORDER), 1);
    face_text_draw_str(fb, w, h, sx(616, w), sy(92, h), "QUICK TOGGLES", 1, CP_MUTED, 255);

    draw_toggle_tile(fb, w, h, l.q_tiles[0], st->sound_auto, CP_CYAN, CP_CYAN_BG,
                     "AUTO SOUND", "Expression chimes");
    draw_toggle_tile(fb, w, h, l.q_tiles[1], st->clock_overlay, CP_TEAL, CP_TEAL_BG,
                     "CLOCK BAR", "Face top clock");
    draw_toggle_tile(fb, w, h, l.q_tiles[2], st->night_enabled, CP_INDIGO, CP_INDIGO_BG,
                     "NIGHT DIM", "23:00 - 07:00");
    draw_toggle_tile(fb, w, h, l.q_tiles[3], st->vision_enabled, CP_EMERALD, CP_EMERALD_BG,
                     "VISION AI", "Presence & gaze");

    /* 6. Card 4: DEVICE & NETWORK */
    fill_rrect_border(fb, w, h,
                      l.card_dn[0], l.card_dn[1], l.card_dn[2], l.card_dn[3],
                      16, rgb565(CP_CARD), rgb565(CP_BORDER), 1);
    face_text_draw_str(fb, w, h, sx(616, w), sy(368, h), "DEVICE & NETWORK", 1, CP_MUTED, 255);

    char row_buf[64];
    const int row_max_px = sx(978 - 634, w);
    const int dot_x = sx(620, w);
    const int txt_x = sx(634, w);

    /* Row 1: Network */
    uint32_t net_col = CP_RED;
    if (st->net_eth_connected) {
        net_col = CP_EMERALD;
        if (st->net_ip[0] != '\0') {
            snprintf(row_buf, sizeof(row_buf), "ETH %s", st->net_ip);
        } else {
            snprintf(row_buf, sizeof(row_buf), "ETH Connected");
        }
    } else if (st->net_wifi_connected) {
        net_col = (st->net_wifi_bars >= 3) ? CP_EMERALD : (st->net_wifi_bars == 2 ? CP_CYAN : CP_AMBER);
        if (st->net_ssid[0] != '\0' && st->net_rssi != 0) {
            snprintf(row_buf, sizeof(row_buf), "Wi-Fi %s (%ddBm)", st->net_ssid, st->net_rssi);
        } else if (st->net_rssi != 0) {
            snprintf(row_buf, sizeof(row_buf), "Wi-Fi Online (%ddBm)", st->net_rssi);
        } else {
            snprintf(row_buf, sizeof(row_buf), "Wi-Fi Connected");
        }
    } else {
        snprintf(row_buf, sizeof(row_buf), "Wi-Fi Offline");
    }
    clip_chars(row_buf, sizeof(row_buf), row_max_px, 1);
    fill_circle(fb, w, h, dot_x, sy(404, h), 4, rgb565(net_col));
    face_text_draw_str(fb, w, h, txt_x, sy(396, h), row_buf, 1,
                       (st->net_wifi_connected || st->net_eth_connected) ? CP_FG : CP_RED, 255);

    /* Row 2: Host */
    snprintf(row_buf, sizeof(row_buf), "kagamian.local \xC2\xB7 %s",
             st->host_connected ? "HOST LIVE" : "Standalone");
    clip_chars(row_buf, sizeof(row_buf), row_max_px, 1);
    fill_circle(fb, w, h, dot_x, sy(430, h), 4, rgb565(st->host_connected ? CP_EMERALD : CP_DIM));
    face_text_draw_str(fb, w, h, txt_x, sy(422, h), row_buf, 1,
                       st->host_connected ? CP_FG : CP_MUTED, 255);

    /* Row 3: Memory */
    snprintf(row_buf, sizeof(row_buf), "%.1fMB PSRAM \xC2\xB7 %uKB SRAM",
             (double)st->free_psram_kb / 1024.0, (unsigned)st->free_internal_kb);
    clip_chars(row_buf, sizeof(row_buf), row_max_px, 1);
    fill_circle(fb, w, h, dot_x, sy(456, h), 4, rgb565(CP_CYAN));
    face_text_draw_str(fb, w, h, txt_x, sy(448, h), row_buf, 1, 0xCBD5E1u, 255);

    /* Row 4: Firmware */
    if (st->fw_version[0] != '\0') {
        snprintf(row_buf, sizeof(row_buf), "v%s \xC2\xB7 %s",
                 st->fw_version, st->c6_csi_ready ? "ESP32-P4 + C6 CSI" : "ESP32-P4");
    } else {
        snprintf(row_buf, sizeof(row_buf), "%s",
                 st->c6_csi_ready ? "ESP32-P4 + C6 CSI" : "ESP32-P4");
    }
    clip_chars(row_buf, sizeof(row_buf), row_max_px, 1);
    fill_circle(fb, w, h, dot_x, sy(482, h), 4, rgb565(st->c6_csi_ready ? CP_EMERALD : CP_AMBER));
    face_text_draw_str(fb, w, h, txt_x, sy(474, h), row_buf, 1, CP_MUTED, 255);

    /* 7. Bottom Action Dock */
    fill_rect(fb, w, h, 0, l.dock_y0, w, h, rgb565(CP_CHROME));
    fill_rect(fb, w, h, 0, l.dock_y0, w, l.dock_y0 + 1, rgb565(CP_BORDER));

    fill_rrect_border(fb, w, h,
                      l.dock_btns[0][0], l.dock_btns[0][1], l.dock_btns[0][2], l.dock_btns[0][3],
                      12, rgb565(CP_BTN), rgb565(CP_BORDER_HI), 1);
    draw_centered_text(fb, w, h, l.dock_btns[0], "APP LAUNCHER", 1, CP_FG);

    fill_rrect_border(fb, w, h,
                      l.dock_btns[1][0], l.dock_btns[1][1], l.dock_btns[1][2], l.dock_btns[1][3],
                      12, rgb565(CP_BTN), rgb565(CP_BORDER_HI), 1);
    draw_centered_text(fb, w, h, l.dock_btns[1], "MIRROR", 1, CP_FG);

    fill_rrect_border(fb, w, h,
                      l.dock_btns[2][0], l.dock_btns[2][1], l.dock_btns[2][2], l.dock_btns[2][3],
                      12,
                      rgb565(st->synth_active ? CP_TEAL_BG : CP_BTN),
                      rgb565(st->synth_active ? CP_TEAL : CP_BORDER_HI),
                      st->synth_active ? 2 : 1);
    draw_centered_text(fb, w, h, l.dock_btns[2],
                       st->synth_active ? "AMBIENT: ON" : "AMBIENT: OFF",
                       1, st->synth_active ? CP_TEAL : CP_FG);

    fill_rrect_border(fb, w, h,
                      l.dock_btns[3][0], l.dock_btns[3][1], l.dock_btns[3][2], l.dock_btns[3][3],
                      12, rgb565(CP_BTN), rgb565(CP_BORDER_HI), 1);
    draw_centered_text(fb, w, h, l.dock_btns[3], "SLEEP NOW", 1, CP_FG);

    fill_rrect_border(fb, w, h,
                      l.dock_btns[4][0], l.dock_btns[4][1], l.dock_btns[4][2], l.dock_btns[4][3],
                      12, rgb565(CP_CYAN), rgb565(CP_FG), 1);
    draw_centered_text(fb, w, h, l.dock_btns[4], "DONE", (w >= 640) ? 2 : 1, CP_BG);
}

static int slider_val_from_x(const int track[4], int x, int vmin, int vmax)
{
    const int tw = track[2] - track[0];
    if (tw <= 0) return vmin;
    const int dx = clampi(x - track[0], 0, tw);
    return vmin + (dx * (vmax - vmin) + tw / 2) / tw;
}

face_hud_result_t face_hud_page_touch(int screen_w, int screen_h, const face_hud_state_t *st,
                                      int x, int y, bool is_new, int start_x, int start_y)
{
    face_hud_result_t res = { FACE_HUD_ACT_NONE, 0, false };
    if (st == NULL || !st->open || screen_w < 240 || screen_h < 160) {
        return res;
    }
    /* Full-screen page owns every touch while open; empty taps never dismiss. */
    res.consumed = true;

    page_layout_t l;
    compute_page_layout(screen_w, screen_h, &l);

    /* Drag locks to the slider track where the finger started. */
    const int bl_drag[4] = {
        l.bl_track[0] - 12, l.bl_minus[1] - 8,
        l.bl_track[2] + 12, l.bl_minus[3] + 8
    };
    const int vol_drag[4] = {
        l.vol_track[0] - 12, l.vol_minus[1] - 8,
        l.vol_track[2] + 12, l.vol_minus[3] + 8
    };
    if (in_box(bl_drag, start_x, start_y)) {
        res.kind = FACE_HUD_ACT_BRIGHTNESS;
        res.value = slider_val_from_x(l.bl_track, x, 5, 100);
        return res;
    }
    if (in_box(vol_drag, start_x, start_y)) {
        res.kind = FACE_HUD_ACT_VOLUME;
        res.value = slider_val_from_x(l.vol_track, x, 0, 100);
        return res;
    }

    if (!is_new) {
        return res;
    }

    if (in_box(l.close_btn, x, y) || in_box(l.dock_btns[4], x, y)) {
        res.kind = FACE_HUD_ACT_CLOSE;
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
    if (in_box(l.idle_btn, x, y)) {
        res.kind = FACE_HUD_ACT_IDLE_MODE_TOGGLE;
        return res;
    }
    for (int i = 0; i < 5; i++) {
        if (in_box(l.to_btns[i], x, y)) {
            res.kind = FACE_HUD_ACT_TIMEOUT;
            res.value = (int)k_timeout_vals[i];
            return res;
        }
    }
    if (in_box(l.q_tiles[0], x, y)) {
        res.kind = FACE_HUD_ACT_SOUND_TOGGLE;
        return res;
    }
    if (in_box(l.q_tiles[1], x, y)) {
        res.kind = FACE_HUD_ACT_CLOCK_TOGGLE;
        return res;
    }
    if (in_box(l.q_tiles[2], x, y)) {
        res.kind = FACE_HUD_ACT_NIGHT_TOGGLE;
        return res;
    }
    if (in_box(l.q_tiles[3], x, y)) {
        res.kind = FACE_HUD_ACT_VISION_TOGGLE;
        return res;
    }
    if (in_box(l.dock_btns[0], x, y)) {
        res.kind = FACE_HUD_ACT_LAUNCHER;
        return res;
    }
    if (in_box(l.dock_btns[1], x, y)) {
        res.kind = FACE_HUD_ACT_MIRROR;
        return res;
    }
    if (in_box(l.dock_btns[2], x, y)) {
        res.kind = FACE_HUD_ACT_SYNTH_TOGGLE;
        return res;
    }
    if (in_box(l.dock_btns[3], x, y)) {
        res.kind = FACE_HUD_ACT_SLEEP_NOW;
        return res;
    }
    return res;
}
