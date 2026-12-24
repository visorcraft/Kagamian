/*
 * face_widget: pure-C99 RGB565 native progress, checklist, and metrics cards.
 */
#include "face_widget.h"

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

static int str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

face_widget_kind_t face_widget_kind_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') return FACE_WIDGET_NONE;
    if (str_eq_ci(name, "progress")) return FACE_WIDGET_PROGRESS;
    if (str_eq_ci(name, "checklist")) return FACE_WIDGET_CHECKLIST;
    if (str_eq_ci(name, "metrics")) return FACE_WIDGET_METRICS;
    return FACE_WIDGET_NONE;
}

const char *face_widget_kind_name(face_widget_kind_t kind)
{
    switch (kind) {
    case FACE_WIDGET_PROGRESS:  return "progress";
    case FACE_WIDGET_CHECKLIST: return "checklist";
    case FACE_WIDGET_METRICS:   return "metrics";
    default:                    return "none";
    }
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

static uint32_t lift_rgb(uint32_t rgb, int delta)
{
    int r = clampi((int)((rgb >> 16) & 0xFFu) + delta, 0, 255);
    int g = clampi((int)((rgb >> 8) & 0xFFu) + delta, 0, 255);
    int b = clampi((int)(rgb & 0xFFu) + delta, 0, 255);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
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
} widget_surf_t;

static inline void surf_put_local(widget_surf_t *s, int px, int py, uint16_t col, int a)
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

static void surf_span_screen(widget_surf_t *s, int x0, int x1, int y, uint16_t col, int a)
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

static void fill_rrect_surf(widget_surf_t *s,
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
            float cov = r_out + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            if (border_w > 0 && border_a > 0 && dist >= r_in) {
                const int a = (int)((float)border_a * cov);
                if (a > 0) surf_put_local(s, x - s->ox, ly, bcol, a);
            } else if (fill_a > 0) {
                const int a = (int)((float)fill_a * cov);
                if (a > 0) surf_put_local(s, x - s->ox, ly, fcol, a);
            }
        }
    }
}

static void fill_circle_surf(widget_surf_t *s, int cx, int cy, float r,
                             uint32_t rgb, int alpha)
{
    const int ri = (int)ceilf(r) + 1;
    const int y0 = clampi(cy - ri, s->oy, s->oy + s->h);
    const int y1 = clampi(cy + ri + 1, y0, s->oy + s->h);
    const int x0 = clampi(cx - ri, s->ox, s->ox + s->w);
    const int x1 = clampi(cx + ri + 1, x0, s->ox + s->w);
    const uint16_t col = rgb_to_565(rgb);
    for (int y = y0; y < y1; y++) {
        const float dy = (float)(y - cy);
        const int ly = y - s->oy;
        for (int x = x0; x < x1; x++) {
            const float dx = (float)(x - cx);
            const float dist = sqrtf(dx * dx + dy * dy);
            if (dist > r + 0.5f) continue;
            float cov = r + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            const int a = (int)((float)alpha * cov);
            if (a > 0) surf_put_local(s, x - s->ox, ly, col, a);
        }
    }
}

static void draw_ring_surf(widget_surf_t *s, int cx, int cy,
                           float r_out, float thickness, uint32_t rgb, int alpha)
{
    const float r_in = r_out - thickness;
    const int ri = (int)ceilf(r_out) + 1;
    const int y0 = clampi(cy - ri, s->oy, s->oy + s->h);
    const int y1 = clampi(cy + ri + 1, y0, s->oy + s->h);
    const int x0 = clampi(cx - ri, s->ox, s->ox + s->w);
    const int x1 = clampi(cx + ri + 1, x0, s->ox + s->w);
    const uint16_t col = rgb_to_565(rgb);
    for (int y = y0; y < y1; y++) {
        const float dy = (float)(y - cy);
        const int ly = y - s->oy;
        for (int x = x0; x < x1; x++) {
            const float dx = (float)(x - cx);
            const float dist = sqrtf(dx * dx + dy * dy);
            if (dist > r_out + 0.5f || dist < r_in - 0.5f) continue;
            float cov_out = r_out + 0.5f - dist;
            float cov_in = dist - (r_in - 0.5f);
            float cov = (cov_out < cov_in) ? cov_out : cov_in;
            if (cov > 1.0f) cov = 1.0f;
            if (cov <= 0.0f) continue;
            const int a = (int)((float)alpha * cov);
            if (a > 0) surf_put_local(s, x - s->ox, ly, col, a);
        }
    }
}

/* Anti-aliased round-capped vector line segment (for checkmarks and X icons). */
static void draw_segment_aa_surf(widget_surf_t *s,
                                 float ax, float ay, float bx, float by,
                                 float radius, uint32_t rgb, int alpha)
{
    const float pad = radius + 1.5f;
    const float minx = (ax < bx ? ax : bx) - pad;
    const float maxx = (ax > bx ? ax : bx) + pad;
    const float miny = (ay < by ? ay : by) - pad;
    const float maxy = (ay > by ? ay : by) + pad;
    const int x0 = clampi((int)floorf(minx), s->ox, s->ox + s->w);
    const int x1 = clampi((int)ceilf(maxx) + 1, x0, s->ox + s->w);
    const int y0 = clampi((int)floorf(miny), s->oy, s->oy + s->h);
    const int y1 = clampi((int)ceilf(maxy) + 1, y0, s->oy + s->h);
    const float vx = bx - ax;
    const float vy = by - ay;
    const float vv = vx * vx + vy * vy;
    const uint16_t col = rgb_to_565(rgb);

    for (int y = y0; y < y1; y++) {
        const int ly = y - s->oy;
        for (int x = x0; x < x1; x++) {
            const float px = (float)x - ax;
            const float py = (float)y - ay;
            float t = (vv > 1e-6f) ? ((px * vx + py * vy) / vv) : 0.0f;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            const float dx = px - vx * t;
            const float dy = py - vy * t;
            const float dist = sqrtf(dx * dx + dy * dy);
            if (dist > radius + 0.5f) continue;
            float cov = radius + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            const int a = (int)((float)alpha * cov);
            if (a > 0) surf_put_local(s, x - s->ox, ly, col, a);
        }
    }
}

static void draw_str_surf(widget_surf_t *s, int x, int y, const char *str, int scale,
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

static void draw_status_badge_surf(widget_surf_t *s, int cx, int cy,
                                   int status, uint32_t accent)
{
    switch (status) {
    case FACE_WIDGET_STATUS_ACTIVE:
        draw_ring_surf(s, cx, cy, 10.0f, 2.2f, accent, 235);
        fill_circle_surf(s, cx, cy, 4.5f, accent, 255);
        break;
    case FACE_WIDGET_STATUS_DONE:
        fill_circle_surf(s, cx, cy, 10.0f, 0x22C55Eu, 250);
        draw_segment_aa_surf(s, (float)cx - 4.5f, (float)cy + 0.3f,
                             (float)cx - 1.2f, (float)cy + 3.8f, 1.35f, 0xFFFFFFu, 255);
        draw_segment_aa_surf(s, (float)cx - 1.2f, (float)cy + 3.8f,
                             (float)cx + 5.0f, (float)cy - 3.6f, 1.35f, 0xFFFFFFu, 255);
        break;
    case FACE_WIDGET_STATUS_FAILED:
        fill_circle_surf(s, cx, cy, 10.0f, 0xEF4444u, 250);
        draw_segment_aa_surf(s, (float)cx - 3.8f, (float)cy - 3.8f,
                             (float)cx + 3.8f, (float)cy + 3.8f, 1.35f, 0xFFFFFFu, 255);
        draw_segment_aa_surf(s, (float)cx + 3.8f, (float)cy - 3.8f,
                             (float)cx - 3.8f, (float)cy + 3.8f, 1.35f, 0xFFFFFFu, 255);
        break;
    case FACE_WIDGET_STATUS_PENDING:
    default:
        draw_ring_surf(s, cx, cy, 9.0f, 2.0f, 0x64748Bu, 220);
        break;
    }
}

static uint32_t status_color(int status, uint32_t accent, uint32_t fg)
{
    switch (status) {
    case FACE_WIDGET_STATUS_ACTIVE: return accent;
    case FACE_WIDGET_STATUS_DONE:   return 0x22C55Eu;
    case FACE_WIDGET_STATUS_FAILED: return 0xEF4444u;
    default:                        return fg;
    }
}

static int measure_span(const char *start, const char *end, int scale)
{
    char tmp[128];
    size_t n = (size_t)(end - start);
    if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
    memcpy(tmp, start, n);
    tmp[n] = '\0';
    return face_text_measure_str(tmp, scale);
}

static void truncate_fit(const char *src, int max_px, int scale, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) return;
    dst[0] = '\0';
    if (src == NULL || src[0] == '\0' || max_px <= 0) return;
    if (face_text_measure_str(src, scale) <= max_px) {
        snprintf(dst, cap, "%s", src);
        return;
    }
    const int ellip_w = face_text_measure_str("...", scale);
    const int target = (max_px > ellip_w) ? (max_px - ellip_w) : max_px;
    const char *p = src;
    size_t w = 0;
    int cur_w = 0;
    while (*p != '\0') {
        const char *before = p;
        (void)face_text_next_cp(&p);
        const int cw = measure_span(before, p, scale);
        const size_t blen = (size_t)(p - before);
        if (cur_w + cw > target || w + blen + 4 > cap) break;
        memcpy(dst + w, before, blen);
        w += blen;
        cur_w += cw;
    }
    if (max_px > ellip_w && w + 3 < cap) {
        dst[w++] = '.';
        dst[w++] = '.';
        dst[w++] = '.';
    }
    dst[w] = '\0';
}

typedef struct {
    int x0, y0, x1, y1;
    int ix0, ix1;
    int ttl_y;
    face_rect_t dirty;
} widget_box_t;

static widget_box_t compute_widget_box(int sw, int sh, face_widget_kind_t kind)
{
    widget_box_t b;
    memset(&b, 0, sizeof(b));
    if (kind == FACE_WIDGET_PROGRESS) {
        const int cw = (sw >= 784) ? 760 : clampi(sw - 24, 160, sw - 8);
        const int ch = (sh >= 180) ? 148 : clampi(sh - 20, 96, sh - 8);
        b.x0 = (sw - cw) / 2;
        b.y0 = clampi(sh - ch - 18, 4, sh - ch);
        b.x1 = b.x0 + cw;
        b.y1 = b.y0 + ch;
        b.ix0 = b.x0 + 24;
        b.ix1 = b.x1 - 24;
        b.ttl_y = b.y1 - 10;
    } else if (kind == FACE_WIDGET_CHECKLIST) {
        const int cw = (sw >= 400) ? 320 : clampi(sw - 24, 160, sw - 8);
        const int ch = (sh >= 480) ? 360 : clampi(sh - 24, 140, sh - 8);
        b.x0 = clampi(sw - cw - 18, 4, sw - cw);
        b.y0 = (sh >= 500) ? 120 : clampi((sh - ch) / 2, 4, sh - ch);
        b.x1 = b.x0 + cw;
        b.y1 = b.y0 + ch;
        b.ix0 = b.x0 + 18;
        b.ix1 = b.x1 - 18;
        b.ttl_y = b.y1 - 10;
    } else if (kind == FACE_WIDGET_METRICS) {
        const int cw = (sw >= 784) ? 760 : clampi(sw - 24, 160, sw - 8);
        const int ch = (sh >= 180) ? 148 : clampi(sh - 20, 96, sh - 8);
        b.x0 = (sw - cw) / 2;
        b.y0 = clampi(sh - ch - 18, 4, sh - ch);
        b.x1 = b.x0 + cw;
        b.y1 = b.y0 + ch;
        b.ix0 = b.x0 + 20;
        b.ix1 = b.x1 - 20;
        b.ttl_y = b.y1 - 10;
    } else {
        return b;
    }
    b.dirty.x0 = clampi(b.x0 - 2, 0, sw);
    b.dirty.y0 = clampi(b.y0 - 2, 0, sh);
    b.dirty.x1 = clampi(b.x1 + 2, b.dirty.x0, sw);
    b.dirty.y1 = clampi(b.y1 + 2, b.dirty.y0, sh);
    b.dirty.valid = (b.dirty.x1 > b.dirty.x0 && b.dirty.y1 > b.dirty.y0);
    return b;
}

static void draw_ttl_bar_fb(uint16_t *fb, int sw, int sh, int x0, int x1, int y,
                            uint32_t ttl_ms, uint32_t rem_ms, uint32_t track_bg, uint32_t accent)
{
    if (fb == NULL || ttl_ms == 0u || x1 <= x0 + 4) return;
    if (rem_ms > ttl_ms) rem_ms = ttl_ms;
    const int tw = x1 - x0;
    const int fw = (int)(((uint64_t)rem_ms * (uint64_t)tw) / (uint64_t)ttl_ms);
    widget_surf_t s = {
        .rgb = fb,
        .alpha = NULL,
        .w = sw,
        .h = sh,
        .ox = 0,
        .oy = 0,
        .glyph_blk = NULL,
        .glyph_wht = NULL,
    };
    fill_rrect_surf(&s, x0, y, x1, y + 4, 2, track_bg, 200, track_bg, 0, 0);
    if (fw > 2) {
        fill_rrect_surf(&s, x0, y, x0 + fw, y + 4, 2, accent, 220, accent, 0, 0);
    }
}

static void draw_progress_static(widget_surf_t *s, const widget_box_t *b, const face_widget_t *w,
                                 uint32_t bg, uint32_t bd, uint32_t fg, uint32_t acc)
{
    const int cw = b->x1 - b->x0;
    const int iw = b->ix1 - b->ix0;
    const uint32_t track_bg = lift_rgb(bg, 30);

    fill_rrect_surf(s, b->x0, b->y0, b->x1, b->y1, 18, bg, 232, bd, 228, 2);

    const int pct = clampi(w->value, 0, 100);
    char pctbuf[16];
    snprintf(pctbuf, sizeof(pctbuf), "%d%%", pct);
    const int pct_scale = (cw >= 320) ? 2 : 1;
    const int pct_w = face_text_measure_str(pctbuf, pct_scale);
    draw_str_surf(s, b->ix1 - pct_w, b->y0 + 18, pctbuf, pct_scale, acc, 255);

    const int title_avail = iw - pct_w - 16;
    const int tscale = (cw >= 460 && face_text_measure_str(w->title, 2) <= title_avail) ? 2 : 1;
    char tbuf[64];
    truncate_fit(w->title, title_avail, tscale, tbuf, sizeof(tbuf));
    const int ty = b->y0 + ((tscale == 2) ? 18 : 26);
    draw_str_surf(s, b->ix0, ty, tbuf, tscale, fg, 255);

    /* Smooth rounded progress bar */
    const int by0 = b->y0 + 58;
    const int by1 = by0 + 24;
    fill_rrect_surf(s, b->ix0, by0, b->ix1, by1, 12, track_bg, 255, bd, 90, 1);
    const int fill_w = (iw * pct) / 100;
    if (fill_w >= 8) {
        fill_rrect_surf(s, b->ix0, by0, b->ix0 + fill_w, by1, 12, acc, 255, acc, 0, 0);
        if (fill_w >= 20) {
            fill_rrect_surf(s, b->ix0 + 6, by0 + 3, b->ix0 + fill_w - 6, by0 + 7, 2,
                            lift_rgb(acc, 55), 140, acc, 0, 0);
        }
    } else if (fill_w > 0) {
        fill_rrect_surf(s, b->ix0, by0, b->ix0 + 8, by1, 4, acc, 255, acc, 0, 0);
    }

    /* Subtitle */
    if (w->subtitle[0] != '\0') {
        const int sscale = (cw >= 520 && face_text_measure_str(w->subtitle, 2) <= iw) ? 2 : 1;
        char sbuf[128];
        truncate_fit(w->subtitle, iw, sscale, sbuf, sizeof(sbuf));
        const int sy = (sscale == 2) ? (b->y0 + 92) : (b->y0 + 100);
        draw_str_surf(s, b->ix0, sy, sbuf, sscale, fg, 215);
    }
}

static void draw_checklist_static(widget_surf_t *s, const widget_box_t *b, const face_widget_t *w,
                                  uint32_t bg, uint32_t bd, uint32_t fg, uint32_t acc)
{
    const int iw = b->ix1 - b->ix0;

    fill_rrect_surf(s, b->x0, b->y0, b->x1, b->y1, 16, bg, 232, bd, 224, 2);

    /* Title + optional subtitle */
    int cur_y = b->y0 + 16;
    if (w->title[0] != '\0') {
        const int tscale = (face_text_measure_str(w->title, 2) <= iw) ? 2 : 1;
        char tbuf[64];
        truncate_fit(w->title, iw, tscale, tbuf, sizeof(tbuf));
        draw_str_surf(s, b->ix0, cur_y, tbuf, tscale, fg, 255);
        cur_y += (tscale == 2) ? 34 : 20;
    }
    if (w->subtitle[0] != '\0') {
        char sbuf[112];
        truncate_fit(w->subtitle, iw, 1, sbuf, sizeof(sbuf));
        draw_str_surf(s, b->ix0, cur_y, sbuf, 1, acc, 225);
        cur_y += 20;
    }

    /* Divider */
    fill_rrect_surf(s, b->ix0, cur_y + 2, b->ix1, cur_y + 4, 1, bd, 95, bd, 0, 0);
    cur_y += 12;

    const int n = clampi(w->item_count, 0, FACE_WIDGET_MAX_ITEMS);
    const int avail_h = (b->y1 - 18) - cur_y;
    const int row_h = (n > 0) ? clampi(avail_h / n, 26, 44) : 36;

    for (int i = 0; i < n; i++) {
        const face_widget_item_t *it = &w->items[i];
        const int ry = cur_y + i * row_h;
        const int rcy = ry + row_h / 2;

        if (it->status == FACE_WIDGET_STATUS_ACTIVE) {
            fill_rrect_surf(s, b->ix0 - 6, ry + 2, b->ix1 + 6, ry + row_h - 2, 8,
                            acc, 32, acc, 95, 1);
        }

        draw_status_badge_surf(s, b->ix0 + 12, rcy, it->status, acc);

        int val_w = 0;
        char vbuf[32];
        vbuf[0] = '\0';
        if (it->value[0] != '\0') {
            truncate_fit(it->value, iw / 3, 1, vbuf, sizeof(vbuf));
            val_w = face_text_measure_str(vbuf, 1);
            draw_str_surf(s, b->ix1 - val_w, rcy - 8, vbuf, 1,
                          status_color(it->status, acc, fg), 235);
        }

        const int lbl_x = b->ix0 + 30;
        const int lbl_avail = (b->ix1 - lbl_x) - (val_w > 0 ? (val_w + 8) : 0);
        char lbuf[64];
        truncate_fit(it->label, lbl_avail, 1, lbuf, sizeof(lbuf));
        const uint32_t lcol = (it->status == FACE_WIDGET_STATUS_FAILED) ? 0xFCA5A5u : fg;
        const uint8_t la = (it->status == FACE_WIDGET_STATUS_PENDING) ? 175u : 250u;
        draw_str_surf(s, lbl_x, rcy - 8, lbuf, 1, lcol, la);
    }
}

static void draw_metrics_static(widget_surf_t *s, const widget_box_t *b, const face_widget_t *w,
                                uint32_t bg, uint32_t bd, uint32_t fg, uint32_t acc)
{
    const int iw = b->ix1 - b->ix0;
    const uint32_t tile_bg = lift_rgb(bg, 18);

    fill_rrect_surf(s, b->x0, b->y0, b->x1, b->y1, 18, bg, 232, bd, 228, 2);

    /* Compact header row */
    int sub_w = 0;
    if (w->subtitle[0] != '\0') {
        char sbuf[112];
        truncate_fit(w->subtitle, iw / 2, 1, sbuf, sizeof(sbuf));
        sub_w = face_text_measure_str(sbuf, 1);
        draw_str_surf(s, b->ix1 - sub_w, b->y0 + 13, sbuf, 1, fg, 195);
    }
    if (w->title[0] != '\0') {
        char tbuf[64];
        truncate_fit(w->title, iw - sub_w - 12, 1, tbuf, sizeof(tbuf));
        draw_str_surf(s, b->ix0, b->y0 + 13, tbuf, 1, acc, 255);
    }

    const int n = clampi(w->item_count, 0, FACE_WIDGET_MAX_ITEMS);
    const int area_y0 = b->y0 + 36;
    const int area_y1 = b->y1 - 15;
    const int area_h = area_y1 - area_y0;

    if (n >= 1 && n <= 4) {
        const int gap = 12;
        const int tw = (iw - gap * (n - 1)) / n;
        for (int i = 0; i < n; i++) {
            const face_widget_item_t *it = &w->items[i];
            const int tx0 = b->ix0 + i * (tw + gap);
            const int tx1 = (i == n - 1) ? b->ix1 : (tx0 + tw);
            const int bw = tx1 - tx0;
            const uint32_t scol = status_color(it->status, acc, fg);
            const uint32_t tbd = (it->status == FACE_WIDGET_STATUS_PENDING) ? bd : scol;

            fill_rrect_surf(s, tx0, area_y0, tx1, area_y1, 12,
                            tile_bg, 240, tbd, 150, 1);

            /* Status dot + label near top */
            fill_circle_surf(s, tx0 + 14, area_y0 + 18, 4.0f, scol, 240);
            char lbuf[48];
            truncate_fit(it->label, bw - 30, 1, lbuf, sizeof(lbuf));
            draw_str_surf(s, tx0 + 24, area_y0 + 10, lbuf, 1, fg, 210);

            /* Big prominent metric value */
            const char *val = it->value;
            int vscale = (area_h >= 72 && face_text_measure_str(val, 2) <= bw - 20) ? 2 : 1;
            char vbuf[36];
            truncate_fit(val, bw - 18, vscale, vbuf, sizeof(vbuf));
            const int vw = face_text_measure_str(vbuf, vscale);
            const int vh = 16 * vscale;
            const int vx = tx0 + (bw - vw) / 2;
            const int vy = area_y0 + 30 + ((area_h - 34) - vh) / 2;
            draw_str_surf(s, vx, vy, vbuf, vscale, scol, 255);
        }
    } else if (n >= 5) {
        /* 2 rows x 3 columns compact metric tiles */
        const int cols = 3;
        const int rows = 2;
        const int gx = 10;
        const int gy = 8;
        const int tw = (iw - gx * (cols - 1)) / cols;
        const int th = (area_h - gy * (rows - 1)) / rows;
        for (int i = 0; i < n; i++) {
            const face_widget_item_t *it = &w->items[i];
            const int col = i % cols;
            const int row = i / cols;
            const int tx0 = b->ix0 + col * (tw + gx);
            const int tx1 = (col == cols - 1) ? b->ix1 : (tx0 + tw);
            const int ty0 = area_y0 + row * (th + gy);
            const int ty1 = (row == rows - 1) ? area_y1 : (ty0 + th);
            const int bw = tx1 - tx0;
            const int tcy = (ty0 + ty1) / 2;
            const uint32_t scol = status_color(it->status, acc, fg);
            const uint32_t tbd = (it->status == FACE_WIDGET_STATUS_PENDING) ? bd : scol;

            fill_rrect_surf(s, tx0, ty0, tx1, ty1, 10,
                            tile_bg, 240, tbd, 145, 1);

            fill_circle_surf(s, tx0 + 12, tcy, 3.5f, scol, 240);
            char vbuf[32];
            truncate_fit(it->value, bw / 2, 1, vbuf, sizeof(vbuf));
            const int vw = face_text_measure_str(vbuf, 1);
            draw_str_surf(s, tx1 - 10 - vw, tcy - 8, vbuf, 1, scol, 255);

            char lbuf[48];
            truncate_fit(it->label, bw - vw - 34, 1, lbuf, sizeof(lbuf));
            draw_str_surf(s, tx0 + 22, tcy - 8, lbuf, 1, fg, 215);
        }
    }
}

static void render_widget_static_to_surf(widget_surf_t *s, const widget_box_t *b,
                                         const face_widget_t *w,
                                         uint32_t bg, uint32_t bd, uint32_t fg, uint32_t acc)
{
    switch (w->kind) {
    case FACE_WIDGET_PROGRESS:
        draw_progress_static(s, b, w, bg, bd, fg, acc);
        break;
    case FACE_WIDGET_CHECKLIST:
        draw_checklist_static(s, b, w, bg, bd, fg, acc);
        break;
    case FACE_WIDGET_METRICS:
        draw_metrics_static(s, b, w, bg, bd, fg, acc);
        break;
    default:
        break;
    }
}

face_rect_t face_widget_draw(uint16_t *fb, int sw, int sh, const face_widget_t *w)
{
    face_rect_t empty = { 0, 0, 0, 0, false };
    if (fb == NULL || w == NULL || w->kind == FACE_WIDGET_NONE || sw < 120 || sh < 100) {
        return empty;
    }
    const widget_box_t box = compute_widget_box(sw, sh, w->kind);
    if (!box.dirty.valid) return empty;

    const uint32_t bg = w->bg_rgb ? w->bg_rgb : 0x0F172Au;
    const uint32_t bd = w->border_rgb ? w->border_rgb : 0x38BDF8u;
    const uint32_t fg = w->fg_rgb ? w->fg_rgb : 0xF8FAFCu;
    const uint32_t acc = w->accent_rgb ? w->accent_rgb : 0x38BDF8u;

    widget_surf_t s = {
        .rgb = fb,
        .alpha = NULL,
        .w = sw,
        .h = sh,
        .ox = 0,
        .oy = 0,
        .glyph_blk = NULL,
        .glyph_wht = NULL,
    };
    render_widget_static_to_surf(&s, &box, w, bg, bd, fg, acc);
    draw_ttl_bar_fb(fb, sw, sh, box.ix0, box.ix1, box.ttl_y,
                    w->ttl_ms, w->remaining_ms, lift_rgb(bg, 30), acc);
    return box.dirty;
}

/* ---- cached widget sprite (static card + dynamic TTL bar) ---- */

static bool widget_static_key_eq(const face_widget_t *a, const face_widget_t *b)
{
    if (a->kind != b->kind ||
        a->value != b->value ||
        a->item_count != b->item_count ||
        a->bg_rgb != b->bg_rgb ||
        a->border_rgb != b->border_rgb ||
        a->fg_rgb != b->fg_rgb ||
        a->accent_rgb != b->accent_rgb ||
        strcmp(a->title, b->title) != 0 ||
        strcmp(a->subtitle, b->subtitle) != 0) {
        return false;
    }
    const int n = clampi(a->item_count, 0, FACE_WIDGET_MAX_ITEMS);
    for (int i = 0; i < n; i++) {
        if (a->items[i].status != b->items[i].status ||
            strcmp(a->items[i].label, b->items[i].label) != 0 ||
            strcmp(a->items[i].value, b->items[i].value) != 0) {
            return false;
        }
    }
    return true;
}

void face_widget_sprite_init(face_widget_sprite_t *sp)
{
    if (sp == NULL) return;
    memset(sp, 0, sizeof(*sp));
}

void face_widget_sprite_free(face_widget_sprite_t *sp)
{
    if (sp == NULL) return;
    void (*ff)(void *) = sp->free_fn ? sp->free_fn : free;
    if (sp->rgb != NULL) ff(sp->rgb);
    if (sp->alpha != NULL) ff(sp->alpha);
    memset(sp, 0, sizeof(*sp));
}

bool face_widget_sprite_prepare(face_widget_sprite_t *sp, int sw, int sh,
                                const face_widget_t *w,
                                void *(*alloc_fn)(size_t), void (*free_fn)(void *))
{
    if (sp == NULL) return false;
    if (w == NULL || w->kind == FACE_WIDGET_NONE || sw < 120 || sh < 100) {
        face_widget_sprite_free(sp);
        return false;
    }
    if (sp->valid && sp->rgb != NULL && sp->alpha != NULL &&
        sp->screen_w == sw && sp->screen_h == sh &&
        widget_static_key_eq(&sp->key, w)) {
        return true; /* cache hit (even as remaining_ms ticks down!) */
    }

    const widget_box_t box = compute_widget_box(sw, sh, w->kind);
    if (!box.dirty.valid) {
        face_widget_sprite_free(sp);
        return false;
    }

    void *(*af)(size_t) = alloc_fn ? alloc_fn : malloc;
    void (*ff)(void *) = free_fn ? free_fn : free;
    const int rw = box.dirty.x1 - box.dirty.x0;
    const int rh = box.dirty.y1 - box.dirty.y0;
    const size_t px_count = (size_t)rw * (size_t)rh;
    const uint32_t next_gen = (sp->gen + 1u == 0u) ? 1u : (sp->gen + 1u);

    uint16_t *rgb = NULL;
    uint8_t *alpha = NULL;
    if (sp->valid && sp->rgb != NULL && sp->alpha != NULL &&
        sp->w == rw && sp->h == rh && sp->free_fn == ff) {
        rgb = sp->rgb;
        alpha = sp->alpha;
    } else {
        face_widget_sprite_free(sp);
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
            face_widget_sprite_free(sp);
        } else {
            ff(rgb);
            ff(alpha);
        }
        return false;
    }

    memset(rgb, 0, px_count * sizeof(uint16_t));
    memset(alpha, 0, px_count);

    const uint32_t bg = w->bg_rgb ? w->bg_rgb : 0x0F172Au;
    const uint32_t bd = w->border_rgb ? w->border_rgb : 0x38BDF8u;
    const uint32_t fg = w->fg_rgb ? w->fg_rgb : 0xF8FAFCu;
    const uint32_t acc = w->accent_rgb ? w->accent_rgb : 0x38BDF8u;

    widget_surf_t surf = {
        .rgb = rgb,
        .alpha = alpha,
        .w = rw,
        .h = rh,
        .ox = box.dirty.x0,
        .oy = box.dirty.y0,
        .glyph_blk = gblk,
        .glyph_wht = gwht,
    };
    render_widget_static_to_surf(&surf, &box, w, bg, bd, fg, acc);

    ff(gblk);
    ff(gwht);

    sp->x0 = box.dirty.x0;
    sp->y0 = box.dirty.y0;
    sp->w = rw;
    sp->h = rh;
    sp->rgb = rgb;
    sp->alpha = alpha;
    sp->ttl_x0 = box.ix0;
    sp->ttl_x1 = box.ix1;
    sp->ttl_y = box.ttl_y;
    sp->track_bg_rgb = lift_rgb(bg, 30);
    sp->accent_rgb_resolved = acc;
    memset(&sp->key, 0, sizeof(sp->key));
    sp->key = *w;
    sp->key.ttl_ms = 0u;
    sp->key.remaining_ms = 0u;
    sp->screen_w = sw;
    sp->screen_h = sh;
    sp->gen = next_gen;
    sp->free_fn = ff;
    sp->valid = true;
    return true;
}

void face_widget_sprite_draw_bar(uint16_t *fb, int sw, int sh,
                                 const face_widget_sprite_t *sp,
                                 uint32_t ttl_ms, uint32_t remaining_ms)
{
    if (fb == NULL || sp == NULL || !sp->valid || ttl_ms == 0u) return;
    draw_ttl_bar_fb(fb, sw, sh, sp->ttl_x0, sp->ttl_x1, sp->ttl_y,
                    ttl_ms, remaining_ms, sp->track_bg_rgb, sp->accent_rgb_resolved);
}

static void widget_blit_row_swar(uint16_t *dst, const uint16_t *srgb, const uint8_t *sa, int count)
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

face_rect_t face_widget_sprite_blit(uint16_t *fb, int sw, int sh,
                                    const face_widget_sprite_t *sp,
                                    const face_widget_t *w)
{
    if (fb == NULL || sp == NULL || !sp->valid || sp->rgb == NULL || sp->alpha == NULL) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }
    const int x0 = clampi(sp->x0, 0, sw);
    const int y0 = clampi(sp->y0, 0, sh);
    const int x1 = clampi(sp->x0 + sp->w, x0, sw);
    const int y1 = clampi(sp->y0 + sp->h, y0, sh);
    if (x1 <= x0 || y1 <= y0) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }

    const int count = x1 - x0;
    const int sx_off = x0 - sp->x0;
    for (int y = y0; y < y1; y++) {
        const int sy = y - sp->y0;
        const uint16_t *srgb = sp->rgb + (size_t)sy * (size_t)sp->w + (size_t)sx_off;
        const uint8_t *sa = sp->alpha + (size_t)sy * (size_t)sp->w + (size_t)sx_off;
        uint16_t *dst = fb + (size_t)y * (size_t)sw + x0;
        widget_blit_row_swar(dst, srgb, sa, count);
    }

    if (w != NULL && w->ttl_ms > 0u) {
        face_widget_sprite_draw_bar(fb, sw, sh, sp, w->ttl_ms, w->remaining_ms);
    }
    return (face_rect_t){ x0, y0, x1, y1, true };
}
