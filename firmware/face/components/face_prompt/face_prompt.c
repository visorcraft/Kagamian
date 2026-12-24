/*
 * face_prompt: pure-C99 RGB565 interactive touch prompt card renderer & hit-tester.
 */
#include "face_prompt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROMPT_MAX_BODY_LINES 5
#define PROMPT_LINE_CAP       224
#define GLYPH_SCRATCH_DIM     32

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

static int rgb_luma(uint32_t rgb)
{
    const int r = (int)((rgb >> 16) & 0xFFu);
    const int g = (int)((rgb >> 8) & 0xFFu);
    const int b = (int)(rgb & 0xFFu);
    return (77 * r + 150 * g + 29 * b) >> 8;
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
} prompt_surf_t;

static inline void surf_put_local(prompt_surf_t *s, int px, int py, uint16_t col, int a)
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

static void surf_span_screen(prompt_surf_t *s, int x0, int x1, int y, uint16_t col, int a)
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

static void fill_rrect_surf(prompt_surf_t *s,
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

static void draw_str_surf(prompt_surf_t *s, int x, int y, const char *str, int scale,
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

/* Measure a single UTF-8 codepoint slice using face_text_measure_str(). */
static int measure_utf8_span(const char *start, const char *end, int scale)
{
    char tmp[PROMPT_LINE_CAP];
    size_t n = (size_t)(end - start);
    if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
    memcpy(tmp, start, n);
    tmp[n] = '\0';
    return face_text_measure_str(tmp, scale);
}

static void truncate_utf8_fit(const char *src, int max_px, int scale, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) return;
    dst[0] = '\0';
    if (src == NULL || src[0] == '\0') return;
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
        const int cw = measure_utf8_span(before, p, scale);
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

static int wrap_utf8_body(const char *text, int max_px, int scale, int max_lines,
                          char lines[PROMPT_MAX_BODY_LINES][PROMPT_LINE_CAP],
                          bool *truncated_out)
{
    if (truncated_out) *truncated_out = false;
    if (text == NULL || text[0] == '\0' || max_lines <= 0) return 0;
    if (max_lines > PROMPT_MAX_BODY_LINES) max_lines = PROMPT_MAX_BODY_LINES;

    const int ellip_w = face_text_measure_str("...", scale);
    int count = 0;
    const char *p = text;
    while (*p == ' ' || *p == '\t') p++;

    while (*p != '\0' && count < max_lines) {
        const char *scan = p;
        const char *line_end = p;
        const char *last_space = NULL;
        int cur_w = 0;
        bool hit_nl = false;
        bool overflow = false;

        while (*scan != '\0') {
            if (*scan == '\n') {
                hit_nl = true;
                line_end = scan;
                break;
            }
            const char *prev = scan;
            const uint32_t cp = face_text_next_cp(&scan);
            const int adv = measure_utf8_span(prev, scan, scale);
            if (cur_w + adv > max_px && prev > p) {
                overflow = true;
                line_end = prev;
                break;
            }
            if (cp == ' ' || cp == '\t') {
                last_space = prev;
            }
            cur_w += adv;
            line_end = scan;
        }

        const char *take_end = line_end;
        bool truncated = false;
        if (overflow) {
            if (count == max_lines - 1) {
                truncated = true;
                if (truncated_out) *truncated_out = true;
                const char *tp = p;
                const char *fit_end = p;
                int tw = 0;
                const int target = (max_px > ellip_w) ? (max_px - ellip_w) : max_px;
                while (tp < line_end) {
                    const char *prev = tp;
                    (void)face_text_next_cp(&tp);
                    const int adv = measure_utf8_span(prev, tp, scale);
                    if (tw + adv > target) break;
                    tw += adv;
                    fit_end = tp;
                }
                take_end = fit_end;
            } else if (last_space != NULL && last_space > p) {
                take_end = last_space;
            }
        }

        const char *trim_end = take_end;
        while (trim_end > p && (trim_end[-1] == ' ' || trim_end[-1] == '\t')) trim_end--;

        size_t w = 0;
        const size_t cap = truncated ? (PROMPT_LINE_CAP - 4) : (PROMPT_LINE_CAP - 1);
        const char *it = p;
        while (it < trim_end) {
            const char *before = it;
            (void)face_text_next_cp(&it);
            const size_t blen = (size_t)(it - before);
            if (w + blen > cap) break;
            memcpy(lines[count] + w, before, blen);
            w += blen;
        }
        if (truncated && w + 3 < PROMPT_LINE_CAP) {
            lines[count][w++] = '.';
            lines[count][w++] = '.';
            lines[count][w++] = '.';
        }
        lines[count][w] = '\0';
        count++;
        if (truncated) break;

        p = take_end;
        if (hit_nl && *p == '\n') p++;
        while (*p == ' ' || *p == '\t') p++;
    }
    return count;
}

typedef struct {
    int cx0, cy0, cx1, cy1;
    int ix0, ix1;
    int title_scale;
    int title_y;
    int div_y;
    int body_scale;
    int body_y;
    int body_line_h;
    int body_count;
    char body_lines[PROMPT_MAX_BODY_LINES][PROMPT_LINE_CAP];
    int btn_count;
    int btns[FACE_PROMPT_MAX_BUTTONS][4];
    bool has_bar;
    int bar[4];
} prompt_layout_t;

static void compute_prompt_layout(int sw, int sh, const face_prompt_t *p, prompt_layout_t *L)
{
    memset(L, 0, sizeof(*L));
    const int cw = (sw >= 768) ? 720 : clampi(sw - 28, 180, sw - 8);
    const int pad = (cw >= 500) ? 28 : 16;
    const int iw = cw - pad * 2;

    L->title_scale = (sw >= 560 && face_text_measure_str(p->title, 2) <= iw) ? 2 : 1;
    const int title_h = 16 * L->title_scale;

    /* Body wrapping: prefer scale=2 for desk readability if it fits in <= 3 lines. */
    if (p->body[0] != '\0') {
        bool trunc2 = false;
        int n2 = 0;
        if (sw >= 560) {
            n2 = wrap_utf8_body(p->body, iw, 2, 3, L->body_lines, &trunc2);
        }
        if (sw >= 560 && !trunc2 && n2 > 0) {
            L->body_scale = 2;
            L->body_count = n2;
            L->body_line_h = 38;
        } else {
            bool trunc1 = false;
            L->body_scale = 1;
            L->body_count = wrap_utf8_body(p->body, iw, 1, PROMPT_MAX_BODY_LINES,
                                           L->body_lines, &trunc1);
            L->body_line_h = 22;
        }
    }

    const int top_pad = (sh >= 360) ? 24 : 14;
    const int div_gap = 12;
    const int body_top_gap = (L->body_count > 0) ? 16 : 0;
    const int body_h = (L->body_count > 0) ? (L->body_count * L->body_line_h - 6) : 0;
    const int btn_top_gap = (sh >= 360) ? 26 : 16;
    const int btn_h = (sh >= 360) ? 58 : 40;
    L->has_bar = (p->timeout_ms > 0u);
    const int bot_pad = L->has_bar ? 28 : 22;

    int ch = top_pad + title_h + div_gap + 2 + body_top_gap + body_h + btn_top_gap + btn_h + bot_pad;
    if (ch > sh - 20) ch = sh - 20;
    if (ch < 120) ch = (sh > 120) ? 120 : sh;

    L->cx0 = (sw - cw) / 2;
    L->cy0 = (sh - ch) / 2;
    L->cx1 = L->cx0 + cw;
    L->cy1 = L->cy0 + ch;
    L->ix0 = L->cx0 + pad;
    L->ix1 = L->cx1 - pad;

    L->title_y = L->cy0 + top_pad;
    L->div_y = L->title_y + title_h + div_gap;
    L->body_y = L->div_y + 2 + body_top_gap;

    const int btn_y1 = L->cy1 - bot_pad;
    const int btn_y0 = btn_y1 - btn_h;
    L->btn_count = clampi(p->button_count, 0, FACE_PROMPT_MAX_BUTTONS);

    if (L->btn_count == 1) {
        const int bw = clampi(280, 120, iw);
        const int bx0 = L->ix0 + (iw - bw) / 2;
        L->btns[0][0] = bx0;
        L->btns[0][1] = btn_y0;
        L->btns[0][2] = bx0 + bw;
        L->btns[0][3] = btn_y1;
    } else if (L->btn_count > 1) {
        const int gap = (iw >= 480) ? 14 : 8;
        const int bw = (iw - gap * (L->btn_count - 1)) / L->btn_count;
        for (int i = 0; i < L->btn_count; i++) {
            const int bx0 = L->ix0 + i * (bw + gap);
            const int bx1 = (i == L->btn_count - 1) ? L->ix1 : (bx0 + bw);
            L->btns[i][0] = bx0;
            L->btns[i][1] = btn_y0;
            L->btns[i][2] = bx1;
            L->btns[i][3] = btn_y1;
        }
    }

    if (L->has_bar) {
        L->bar[0] = L->ix0;
        L->bar[1] = L->cy1 - 15;
        L->bar[2] = L->ix1;
        L->bar[3] = L->cy1 - 9;
    }
}

face_rect_t face_prompt_button_rect(int sw, int sh, const face_prompt_t *p, int index)
{
    face_rect_t r = { 0, 0, 0, 0, false };
    if (p == NULL || !p->active || sw < 120 || sh < 100) return r;
    prompt_layout_t L;
    compute_prompt_layout(sw, sh, p, &L);
    if (index < 0 || index >= L.btn_count) return r;
    r.x0 = L.btns[index][0];
    r.y0 = L.btns[index][1];
    r.x1 = L.btns[index][2];
    r.y1 = L.btns[index][3];
    r.valid = (r.x1 > r.x0 && r.y1 > r.y0);
    return r;
}

static face_rect_t prompt_dirty_rect(int sw, int sh, const prompt_layout_t *L)
{
    face_rect_t dirty;
    dirty.x0 = clampi(L->cx0 - 4, 0, sw);
    dirty.y0 = clampi(L->cy0 - 2, 0, sh);
    dirty.x1 = clampi(L->cx1 + 4, dirty.x0, sw);
    dirty.y1 = clampi(L->cy1 + 6, dirty.y0, sh);
    dirty.valid = (dirty.x1 > dirty.x0 && dirty.y1 > dirty.y0);
    return dirty;
}

static void render_prompt_static_to_surf(prompt_surf_t *s, const face_prompt_t *p,
                                         const prompt_layout_t *L)
{
    const uint32_t bg = p->bg_rgb ? p->bg_rgb : 0x0F172Au;
    const uint32_t bd = p->border_rgb ? p->border_rgb : 0x38BDF8u;
    const uint32_t fg = p->fg_rgb ? p->fg_rgb : 0xF8FAFCu;
    const uint32_t acc = p->accent_rgb ? p->accent_rgb : 0x38BDF8u;
    const uint32_t btn_neutral = lift_rgb(bg, 24);
    const int iw = L->ix1 - L->ix0;

    /* Subtle drop shadow + dark-glass rounded card */
    fill_rrect_surf(s, L->cx0 - 3, L->cy0 - 1, L->cx1 + 3, L->cy1 + 5, 22,
                    0x04070Fu, 110, 0x04070Fu, 0, 0);
    fill_rrect_surf(s, L->cx0, L->cy0, L->cx1, L->cy1, 20,
                    bg, 240, bd, 235, 2);

    /* Centered title */
    if (p->title[0] != '\0') {
        char tbuf[96];
        truncate_utf8_fit(p->title, iw, L->title_scale, tbuf, sizeof(tbuf));
        const int tw = face_text_measure_str(tbuf, L->title_scale);
        const int tx = L->ix0 + (iw - tw) / 2;
        draw_str_surf(s, tx, L->title_y, tbuf, L->title_scale, fg, 255);
    }

    /* Subtle divider */
    fill_rrect_surf(s, L->ix0, L->div_y, L->ix1, L->div_y + 2, 1, bd, 95, bd, 0, 0);

    /* Centered wrapped UTF-8 body lines */
    for (int i = 0; i < L->body_count; i++) {
        const int lw = face_text_measure_str(L->body_lines[i], L->body_scale);
        const int lx = L->ix0 + (iw - lw) / 2;
        const int ly = L->body_y + i * L->body_line_h;
        draw_str_surf(s, lx, ly, L->body_lines[i], L->body_scale, fg, 235);
    }

    /* Pill buttons (1..4) */
    for (int i = 0; i < L->btn_count; i++) {
        const face_prompt_button_t *b = &p->buttons[i];
        const int bx0 = L->btns[i][0];
        const int by0 = L->btns[i][1];
        const int bx1 = L->btns[i][2];
        const int by1 = L->btns[i][3];
        const int bw = bx1 - bx0;
        const int bh = by1 - by0;

        uint32_t bfill = btn_neutral;
        uint32_t bborder = bd;
        uint32_t bfg = fg;
        int bborder_a = 170;

        if (str_eq_ci(b->style, "primary")) {
            bfill = acc;
            bborder = lift_rgb(acc, 48);
            bborder_a = 230;
            bfg = (rgb_luma(acc) > 135) ? 0x0B1020u : 0xFFFFFFu;
        } else if (str_eq_ci(b->style, "danger") || str_eq_ci(b->style, "destructive") ||
                   str_eq_ci(b->style, "red")) {
            bfill = 0xDC2626u;
            bborder = 0xFCA5A5u;
            bborder_a = 225;
            bfg = 0xFFFFFFu;
        } else if (str_eq_ci(b->style, "success") || str_eq_ci(b->style, "green")) {
            bfill = 0x16A34Au;
            bborder = 0x86EFACu;
            bborder_a = 225;
            bfg = 0xFFFFFFu;
        }

        fill_rrect_surf(s, bx0, by0, bx1, by1, 14, bfill, 250, bborder, bborder_a, 2);

        const char *lbl = (b->label[0] != '\0') ? b->label : b->id;
        int lscale = (bh >= 44 && face_text_measure_str(lbl, 2) <= bw - 16) ? 2 : 1;
        char lbuf[64];
        truncate_utf8_fit(lbl, bw - 12, lscale, lbuf, sizeof(lbuf));
        const int lw = face_text_measure_str(lbuf, lscale);
        const int lh = 16 * lscale;
        const int lx = bx0 + (bw - lw) / 2;
        /* Font ink occupies rows 5..13 (3 more blank rows at top than bottom),
         * so nudge up by scale to center glyphs visually inside the pill. */
        const int ly = by0 + (bh - lh) / 2 - lscale;
        draw_str_surf(s, lx, ly, lbuf, lscale, bfg, 255);
    }
}

static void draw_countdown_bar_fb(uint16_t *fb, int sw, int sh, const int bar[4],
                                  uint32_t timeout_ms, uint32_t remaining_ms,
                                  uint32_t track_bg, uint32_t acc)
{
    if (fb == NULL || timeout_ms == 0u || bar[2] <= bar[0] || bar[3] <= bar[1]) return;
    const int tw = bar[2] - bar[0];
    uint32_t rem = remaining_ms;
    if (rem > timeout_ms) rem = timeout_ms;
    const int fw = (int)(((uint64_t)rem * (uint64_t)tw) / (uint64_t)timeout_ms);
    prompt_surf_t s = {
        .rgb = fb,
        .alpha = NULL,
        .w = sw,
        .h = sh,
        .ox = 0,
        .oy = 0,
        .glyph_blk = NULL,
        .glyph_wht = NULL,
    };
    fill_rrect_surf(&s, bar[0], bar[1], bar[2], bar[3], 3, track_bg, 220, track_bg, 0, 0);
    if (fw > 2) {
        fill_rrect_surf(&s, bar[0], bar[1], bar[0] + fw, bar[3], 3, acc, 240, acc, 0, 0);
    }
}

face_rect_t face_prompt_draw(uint16_t *fb, int sw, int sh, const face_prompt_t *p)
{
    face_rect_t dirty = { 0, 0, 0, 0, false };
    if (fb == NULL || p == NULL || !p->active || sw < 120 || sh < 100) {
        return dirty;
    }

    prompt_layout_t L;
    compute_prompt_layout(sw, sh, p, &L);
    dirty = prompt_dirty_rect(sw, sh, &L);
    if (!dirty.valid) return dirty;

    prompt_surf_t s = {
        .rgb = fb,
        .alpha = NULL,
        .w = sw,
        .h = sh,
        .ox = 0,
        .oy = 0,
        .glyph_blk = NULL,
        .glyph_wht = NULL,
    };
    render_prompt_static_to_surf(&s, p, &L);

    if (L.has_bar) {
        const uint32_t bg = p->bg_rgb ? p->bg_rgb : 0x0F172Au;
        const uint32_t acc = p->accent_rgb ? p->accent_rgb : 0x38BDF8u;
        draw_countdown_bar_fb(fb, sw, sh, L.bar, p->timeout_ms, p->remaining_ms,
                              lift_rgb(bg, 34), acc);
    }
    return dirty;
}

/* ---- cached prompt sprite (static card + dynamic countdown bar) ---- */

static bool prompt_static_key_eq(const face_prompt_t *a, const face_prompt_t *b)
{
    if (a->active != b->active ||
        (a->timeout_ms > 0u) != (b->timeout_ms > 0u) ||
        a->button_count != b->button_count ||
        a->bg_rgb != b->bg_rgb ||
        a->border_rgb != b->border_rgb ||
        a->fg_rgb != b->fg_rgb ||
        a->accent_rgb != b->accent_rgb ||
        strcmp(a->id, b->id) != 0 ||
        strcmp(a->title, b->title) != 0 ||
        strcmp(a->body, b->body) != 0) {
        return false;
    }
    const int n = clampi(a->button_count, 0, FACE_PROMPT_MAX_BUTTONS);
    for (int i = 0; i < n; i++) {
        if (strcmp(a->buttons[i].id, b->buttons[i].id) != 0 ||
            strcmp(a->buttons[i].label, b->buttons[i].label) != 0 ||
            strcmp(a->buttons[i].style, b->buttons[i].style) != 0) {
            return false;
        }
    }
    return true;
}

void face_prompt_sprite_init(face_prompt_sprite_t *sp)
{
    if (sp == NULL) return;
    memset(sp, 0, sizeof(*sp));
}

void face_prompt_sprite_free(face_prompt_sprite_t *sp)
{
    if (sp == NULL) return;
    void (*ff)(void *) = sp->free_fn ? sp->free_fn : free;
    if (sp->rgb != NULL) ff(sp->rgb);
    if (sp->alpha != NULL) ff(sp->alpha);
    memset(sp, 0, sizeof(*sp));
}

bool face_prompt_sprite_prepare(face_prompt_sprite_t *sp, int sw, int sh,
                                const face_prompt_t *p,
                                void *(*alloc_fn)(size_t), void (*free_fn)(void *))
{
    if (sp == NULL) return false;
    if (p == NULL || !p->active || sw < 120 || sh < 100) {
        face_prompt_sprite_free(sp);
        return false;
    }
    if (sp->valid && sp->rgb != NULL && sp->alpha != NULL &&
        sp->screen_w == sw && sp->screen_h == sh &&
        prompt_static_key_eq(&sp->key, p)) {
        return true; /* cache hit (even as remaining_ms ticks down!) */
    }

    prompt_layout_t L;
    compute_prompt_layout(sw, sh, p, &L);
    const face_rect_t dirty = prompt_dirty_rect(sw, sh, &L);
    if (!dirty.valid) {
        face_prompt_sprite_free(sp);
        return false;
    }

    void *(*af)(size_t) = alloc_fn ? alloc_fn : malloc;
    void (*ff)(void *) = free_fn ? free_fn : free;
    const int rw = dirty.x1 - dirty.x0;
    const int rh = dirty.y1 - dirty.y0;
    const size_t px_count = (size_t)rw * (size_t)rh;
    const uint32_t next_gen = (sp->gen + 1u == 0u) ? 1u : (sp->gen + 1u);

    uint16_t *rgb = NULL;
    uint8_t *alpha = NULL;
    if (sp->valid && sp->rgb != NULL && sp->alpha != NULL &&
        sp->w == rw && sp->h == rh && sp->free_fn == ff) {
        rgb = sp->rgb;
        alpha = sp->alpha;
    } else {
        face_prompt_sprite_free(sp);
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
            face_prompt_sprite_free(sp);
        } else {
            ff(rgb);
            ff(alpha);
        }
        return false;
    }

    memset(rgb, 0, px_count * sizeof(uint16_t));
    memset(alpha, 0, px_count);

    prompt_surf_t surf = {
        .rgb = rgb,
        .alpha = alpha,
        .w = rw,
        .h = rh,
        .ox = dirty.x0,
        .oy = dirty.y0,
        .glyph_blk = gblk,
        .glyph_wht = gwht,
    };
    render_prompt_static_to_surf(&surf, p, &L);

    ff(gblk);
    ff(gwht);

    const uint32_t bg = p->bg_rgb ? p->bg_rgb : 0x0F172Au;
    const uint32_t acc = p->accent_rgb ? p->accent_rgb : 0x38BDF8u;

    sp->x0 = dirty.x0;
    sp->y0 = dirty.y0;
    sp->w = rw;
    sp->h = rh;
    sp->rgb = rgb;
    sp->alpha = alpha;
    sp->has_bar = L.has_bar;
    memcpy(sp->bar, L.bar, sizeof(sp->bar));
    sp->track_bg_rgb = lift_rgb(bg, 34);
    sp->accent_rgb_resolved = acc;
    memset(&sp->key, 0, sizeof(sp->key));
    sp->key = *p;
    sp->key.remaining_ms = 0u; /* excluded from static cache key */
    sp->screen_w = sw;
    sp->screen_h = sh;
    sp->gen = next_gen;
    sp->free_fn = ff;
    sp->valid = true;
    return true;
}

void face_prompt_sprite_draw_bar(uint16_t *fb, int sw, int sh,
                                 const face_prompt_sprite_t *sp,
                                 uint32_t timeout_ms, uint32_t remaining_ms)
{
    if (fb == NULL || sp == NULL || !sp->valid || !sp->has_bar || timeout_ms == 0u) {
        return;
    }
    draw_countdown_bar_fb(fb, sw, sh, sp->bar, timeout_ms, remaining_ms,
                          sp->track_bg_rgb, sp->accent_rgb_resolved);
}

static void prompt_blit_row_swar(uint16_t *dst, const uint16_t *srgb, const uint8_t *sa, int count)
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

face_rect_t face_prompt_sprite_blit(uint16_t *fb, int sw, int sh,
                                    const face_prompt_sprite_t *sp,
                                    const face_prompt_t *p)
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
        prompt_blit_row_swar(dst, srgb, sa, count);
    }

    if (p != NULL && sp->has_bar && p->timeout_ms > 0u) {
        face_prompt_sprite_draw_bar(fb, sw, sh, sp, p->timeout_ms, p->remaining_ms);
    }
    return (face_rect_t){ x0, y0, x1, y1, true };
}

bool face_prompt_touch(int sw, int sh, const face_prompt_t *p,
                       int x, int y, bool is_new,
                       char *btn_id_out, size_t id_cap,
                       char *btn_lbl_out, size_t lbl_cap)
{
    if (btn_id_out != NULL && id_cap > 0) btn_id_out[0] = '\0';
    if (btn_lbl_out != NULL && lbl_cap > 0) btn_lbl_out[0] = '\0';
    if (p == NULL || !p->active || sw < 120 || sh < 100) {
        return false;
    }

    prompt_layout_t L;
    compute_prompt_layout(sw, sh, p, &L);

    /* Consume all touches inside the card; ignore touches outside. */
    if (x < L.cx0 || x >= L.cx1 || y < L.cy0 || y >= L.cy1) {
        return false;
    }

    if (is_new) {
        for (int i = 0; i < L.btn_count; i++) {
            if (x >= L.btns[i][0] && x < L.btns[i][2] &&
                y >= L.btns[i][1] && y < L.btns[i][3]) {
                const char *id = (p->buttons[i].id[0] != '\0') ? p->buttons[i].id : p->buttons[i].label;
                const char *lbl = (p->buttons[i].label[0] != '\0') ? p->buttons[i].label : p->buttons[i].id;
                if (btn_id_out != NULL && id_cap > 0) {
                    snprintf(btn_id_out, id_cap, "%s", id);
                }
                if (btn_lbl_out != NULL && lbl_cap > 0) {
                    snprintf(btn_lbl_out, lbl_cap, "%s", lbl);
                }
                break;
            }
        }
    }
    return true;
}
