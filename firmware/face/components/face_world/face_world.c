/*
 * face_world: pure-C99 procedural RGB565 Living "Desk World" idle diorama.
 * Zero internal malloc; scales cleanly to any framebuffer size (e.g. 1024x600).
 */
#include "face_world.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "face_text.h"

#define WORLD_PI     3.14159265358979323846f
#define WORLD_TWO_PI 6.28318530717958647692f

typedef struct {
    float r;
    float g;
    float b;
} frgb_t;

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float clampf(float v, float lo, float hi)
{
    if (!(v == v)) return lo;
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
    return *a == '\0' && *b == '\0';
}

static frgb_t rgb_u32(uint32_t c)
{
    frgb_t out;
    out.r = (float)((c >> 16) & 0xFFu);
    out.g = (float)((c >> 8) & 0xFFu);
    out.b = (float)(c & 0xFFu);
    return out;
}

static frgb_t frgb_lerp(frgb_t a, frgb_t b, float t)
{
    const float u = clampf(t, 0.0f, 1.0f);
    frgb_t out;
    out.r = a.r + (b.r - a.r) * u;
    out.g = a.g + (b.g - a.g) * u;
    out.b = a.b + (b.b - a.b) * u;
    return out;
}

static frgb_t frgb_scale(frgb_t c, float s)
{
    frgb_t out;
    out.r = clampf(c.r * s, 0.0f, 255.0f);
    out.g = clampf(c.g * s, 0.0f, 255.0f);
    out.b = clampf(c.b * s, 0.0f, 255.0f);
    return out;
}

static uint16_t frgb_to_565(frgb_t c)
{
    const int r = clampi((int)lrintf(c.r), 0, 255);
    const int g = clampi((int)lrintf(c.g), 0, 255);
    const int b = clampi((int)lrintf(c.b), 0, 255);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static uint16_t rgb_to_565(uint32_t rgb)
{
    const int r = (int)((rgb >> 16) & 0xFFu);
    const int g = (int)((rgb >> 8) & 0xFFu);
    const int b = (int)(rgb & 0xFFu);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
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

static uint16_t add_glow565(uint16_t dst, uint32_t glow_rgb, int alpha)
{
    if (alpha <= 0) return dst;
    const int dr = ((dst >> 11) & 0x1F) * 255 / 31;
    const int dg = ((dst >> 5) & 0x3F) * 255 / 63;
    const int db = (dst & 0x1F) * 255 / 31;
    const int sr = (int)((glow_rgb >> 16) & 0xFFu);
    const int sg = (int)((glow_rgb >> 8) & 0xFFu);
    const int sb = (int)(glow_rgb & 0xFFu);
    const int r = clampi(dr + ((sr * alpha) >> 8), 0, 255);
    const int g = clampi(dg + ((sg * alpha) >> 8), 0, 255);
    const int b = clampi(db + ((sb * alpha) >> 8), 0, 255);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static uint32_t hash_u32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static const char *world_room_mood(float luma)
{
    const float l = clampf(luma, 0.0f, 1.0f);
    if (l < 0.12f) return "dark";
    if (l < 0.30f) return "dim";
    if (l < 0.65f) return "indoor";
    return "bright";
}

/* ---- Drawing primitives (all strictly clipped to [0..sw) x [0..sh)) ---- */

static void fill_rect(uint16_t *fb, int sw, int sh,
                      int px0, int py0, int px1, int py1,
                      uint32_t rgb, int alpha)
{
    if (alpha <= 0) return;
    const int x0 = clampi(px0, 0, sw);
    const int y0 = clampi(py0, 0, sh);
    const int x1 = clampi(px1, x0, sw);
    const int y1 = clampi(py1, y0, sh);
    if (x1 <= x0 || y1 <= y0) return;
    const uint16_t col = rgb_to_565(rgb);
    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        if (alpha >= 255) {
            for (int x = x0; x < x1; x++) row[x] = col;
        } else {
            for (int x = x0; x < x1; x++) row[x] = blend565(row[x], col, alpha);
        }
    }
}

static void fill_circle(uint16_t *fb, int sw, int sh,
                        int cx, int cy, float rad,
                        uint32_t rgb, int alpha, bool additive)
{
    if (rad <= 0.4f || alpha <= 0) return;
    const int ri = (int)ceilf(rad) + 1;
    const int x0 = clampi(cx - ri, 0, sw);
    const int x1 = clampi(cx + ri + 1, x0, sw);
    const int y0 = clampi(cy - ri, 0, sh);
    const int y1 = clampi(cy + ri + 1, y0, sh);
    const uint16_t col = rgb_to_565(rgb);
    const float r_lim = rad + 0.5f;

    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        const float dy = (float)(y - cy);
        const float dy2 = dy * dy;
        for (int x = x0; x < x1; x++) {
            const float dx = (float)(x - cx);
            const float d2 = dx * dx + dy2;
            if (d2 > r_lim * r_lim) continue;
            const float dist = sqrtf(d2);
            float cov = r_lim - dist;
            if (cov > 1.0f) cov = 1.0f;
            const int a = (int)((float)alpha * cov);
            if (a <= 0) continue;
            row[x] = additive ? add_glow565(row[x], rgb, a) : blend565(row[x], col, a);
        }
    }
}

static void fill_soft_glow(uint16_t *fb, int sw, int sh,
                           int cx, int cy, float rad,
                           uint32_t rgb, int peak_alpha)
{
    if (rad <= 1.0f || peak_alpha <= 0) return;
    const int ri = (int)ceilf(rad);
    const int x0 = clampi(cx - ri, 0, sw);
    const int x1 = clampi(cx + ri + 1, x0, sw);
    const int y0 = clampi(cy - ri, 0, sh);
    const int y1 = clampi(cy + ri + 1, y0, sh);
    const float inv_r2 = 1.0f / (rad * rad);

    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        const float dy = (float)(y - cy);
        const float dy2 = dy * dy;
        for (int x = x0; x < x1; x++) {
            const float dx = (float)(x - cx);
            const float norm2 = (dx * dx + dy2) * inv_r2;
            if (norm2 >= 1.0f) continue;
            const float f = 1.0f - norm2;
            const int a = (int)((float)peak_alpha * f * f);
            if (a > 0) row[x] = add_glow565(row[x], rgb, a);
        }
    }
}

static void fill_rrect(uint16_t *fb, int sw, int sh,
                       int px0, int py0, int px1, int py1, int rad,
                       uint32_t fill_rgb, int fill_a,
                       uint32_t border_rgb, int border_a, int border_w)
{
    const int rx0 = clampi(px0, 0, sw);
    const int ry0 = clampi(py0, 0, sh);
    const int rx1 = clampi(px1, rx0, sw);
    const int ry1 = clampi(py1, ry0, sh);
    if (rx1 <= rx0 || ry1 <= ry0) return;

    const int bw = px1 - px0;
    const int bh = py1 - py0;
    if (rad * 2 > bw) rad = bw / 2;
    if (rad * 2 > bh) rad = bh / 2;
    if (rad < 0) rad = 0;

    const uint16_t fcol = rgb_to_565(fill_rgb);
    const uint16_t bcol = rgb_to_565(border_rgb);
    const float r_out = (float)rad;
    const float r_in = (float)(rad - border_w);

    for (int y = ry0; y < ry1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        const int dy_top = (py0 + rad) - y;
        const int dy_bot = y - (py1 - 1 - rad);
        const int cy_off = (dy_top > 0) ? dy_top : ((dy_bot > 0) ? dy_bot : 0);

        for (int x = rx0; x < rx1; x++) {
            const int dx_l = (px0 + rad) - x;
            const int dx_r = x - (px1 - 1 - rad);
            const int cx_off = (dx_l > 0) ? dx_l : ((dx_r > 0) ? dx_r : 0);

            if (cx_off == 0 || cy_off == 0) {
                const bool edge = (x < px0 + border_w || x >= px1 - border_w ||
                                   y < py0 + border_w || y >= py1 - border_w);
                if (edge && border_w > 0 && border_a > 0) {
                    row[x] = blend565(row[x], bcol, border_a);
                } else if (fill_a > 0) {
                    row[x] = blend565(row[x], fcol, fill_a);
                }
                continue;
            }
            const float dist = sqrtf((float)(cx_off * cx_off + cy_off * cy_off));
            if (dist > r_out + 0.5f) continue;
            float cov = r_out + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            if (border_w > 0 && border_a > 0 && dist >= r_in) {
                const int a = (int)((float)border_a * cov);
                if (a > 0) row[x] = blend565(row[x], bcol, a);
            } else if (fill_a > 0) {
                const int a = (int)((float)fill_a * cov);
                if (a > 0) row[x] = blend565(row[x], fcol, a);
            }
        }
    }
}

static void draw_thick_line(uint16_t *fb, int sw, int sh,
                            float ax, float ay, float bx, float by,
                            float rad, uint32_t rgb, int alpha)
{
    const float dx = bx - ax;
    const float dy = by - ay;
    const float len = sqrtf(dx * dx + dy * dy);
    const int steps = clampi((int)ceilf(len / (rad > 1.0f ? rad * 0.6f : 1.0f)), 1, 96);
    for (int i = 0; i <= steps; i++) {
        const float t = (float)i / (float)steps;
        fill_circle(fb, sw, sh, (int)lrintf(ax + dx * t), (int)lrintf(ay + dy * t),
                    rad, rgb, alpha, false);
    }
}

/* ---- Sky & Time-of-Day Interpolation ---- */

typedef struct {
    frgb_t top;
    frgb_t mid;
    frgb_t bot;
    float night_factor;   /* 0 = bright day, 1 = full starry night */
    float sunset_factor;  /* 0..1 warm golden horizon glow */
    float daylight;       /* 0..1 overall solar daylight */
} sky_palette_t;

static void compute_sky_palette(int hour, int minute, float room_luma,
                                face_world_scene_t scene, sky_palette_t *out)
{
    const float h = (float)clampi(hour, 0, 23) + (float)clampi(minute, 0, 59) / 60.0f;

    /* Keyframe sky colors across 24 hours:
     * 00:00 Night, 05:00 Pre-dawn, 06:30 Dawn, 09:00 Morning,
     * 13:00 Midday, 17:30 Golden Sunset, 19:30 Dusk, 21:30 Night */
    static const float k_hr[8] = { 0.0f, 5.0f, 6.5f, 9.0f, 13.0f, 17.5f, 19.5f, 21.5f };
    static const uint32_t k_top[8] = {
        0x060A1Eu, 0x101536u, 0x262C5Eu, 0x256BC4u,
        0x1D6AC4u, 0x2A2960u, 0x13163Au, 0x060A1Eu
    };
    static const uint32_t k_mid[8] = {
        0x0E1533u, 0x2A2B5Au, 0x7A5484u, 0x5BA4E5u,
        0x59A9ECu, 0xBD5B64u, 0x352552u, 0x0E1533u
    };
    static const uint32_t k_bot[8] = {
        0x182147u, 0x6B4866u, 0xF5A472u, 0xB3E0FCu,
        0xA9DDFCu, 0xFFA252u, 0x7A425Cu, 0x182147u
    };
    static const float k_night[8]  = { 1.0f, 0.72f, 0.25f, 0.0f, 0.0f, 0.22f, 0.78f, 1.0f };
    static const float k_sunset[8] = { 0.0f, 0.35f, 0.85f, 0.10f, 0.0f, 1.0f, 0.45f, 0.0f };

    int seg = 7;
    for (int i = 0; i < 7; i++) {
        if (h >= k_hr[i] && h < k_hr[i + 1]) {
            seg = i;
            break;
        }
    }
    const int nxt = (seg + 1) % 8;
    const float h0 = k_hr[seg];
    const float h1 = (nxt == 0) ? 24.0f : k_hr[nxt];
    const float t = clampf((h - h0) / (h1 - h0), 0.0f, 1.0f);

    frgb_t top = frgb_lerp(rgb_u32(k_top[seg]), rgb_u32(k_top[nxt]), t);
    frgb_t mid = frgb_lerp(rgb_u32(k_mid[seg]), rgb_u32(k_mid[nxt]), t);
    frgb_t bot = frgb_lerp(rgb_u32(k_bot[seg]), rgb_u32(k_bot[nxt]), t);
    float night_f = k_night[seg] + (k_night[nxt] - k_night[seg]) * t;
    float sunset_f = k_sunset[seg] + (k_sunset[nxt] - k_sunset[seg]) * t;

    if (scene == FACE_WORLD_COSMOS) {
        /* Cosmos stays deep-space starry while subtly tinted by hour of day */
        const frgb_t c_top = frgb_lerp(rgb_u32(0x030512u), rgb_u32(0x0A122Eu), 1.0f - night_f);
        const frgb_t c_mid = frgb_lerp(rgb_u32(0x0A0C24u), rgb_u32(0x181948u), 1.0f - night_f);
        const frgb_t c_bot = frgb_lerp(rgb_u32(0x121536u), rgb_u32(0x2B1D4Eu), sunset_f * 0.7f + 0.3f * (1.0f - night_f));
        top = c_top;
        mid = c_mid;
        bot = c_bot;
        night_f = 0.92f;
    }

    /* Modulate sky luminosity gently with room_luma so dark bedrooms stay cozy */
    const float l = clampf(room_luma, 0.0f, 1.0f);
    const float luma_mod = 0.72f + 0.28f * l;
    out->top = frgb_scale(top, luma_mod);
    out->mid = frgb_scale(mid, luma_mod);
    out->bot = frgb_scale(bot, luma_mod);
    out->night_factor = clampf(night_f, 0.0f, 1.0f);
    out->sunset_factor = clampf(sunset_f, 0.0f, 1.0f);
    out->daylight = clampf(1.0f - night_f, 0.0f, 1.0f);
}

static void draw_sky(uint16_t *fb, int sw, int sh, const sky_palette_t *sky)
{
    const float inv_h = (sh > 1) ? (1.0f / (float)(sh - 1)) : 1.0f;
    for (int y = 0; y < sh; y++) {
        const float u = (float)y * inv_h;
        frgb_t c;
        if (u < 0.55f) {
            c = frgb_lerp(sky->top, sky->mid, u / 0.55f);
        } else {
            c = frgb_lerp(sky->mid, sky->bot, (u - 0.55f) / 0.45f);
        }
        const uint16_t px = frgb_to_565(c);
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        for (int x = 0; x < sw; x++) row[x] = px;
    }
}

static void draw_stars(uint16_t *fb, int sw, int sh, float elapsed_s,
                       float strength, int max_y, int count)
{
    if (strength <= 0.05f || max_y <= 4) return;
    for (int i = 0; i < count; i++) {
        const uint32_t h1 = hash_u32((uint32_t)i * 2654435761u + 17u);
        const uint32_t h2 = hash_u32(h1 ^ 0xA5A55A5Au);
        const int sx = (int)(h1 % (uint32_t)sw);
        const int sy = (int)(h2 % (uint32_t)max_y);
        const float phase = (float)(h1 & 0xFFu) * 0.025f;
        const float speed = 1.4f + (float)((h2 >> 8) & 0x0Fu) * 0.18f;
        const float twinkle = 0.45f + 0.55f * (0.5f + 0.5f * sinf(elapsed_s * speed + phase));
        const int alpha = clampi((int)(strength * twinkle * 235.0f), 0, 255);
        if (alpha < 18) continue;

        /* Subtle warm/cool star tints */
        static const uint32_t k_star_cols[4] = { 0xFFFFFFu, 0xDCEEFFu, 0xFFF3D6u, 0xBFE3FFu };
        const uint32_t col = k_star_cols[i & 3];
        const bool big = ((h2 & 7u) == 0u);

        fb[(size_t)sy * (size_t)sw + (size_t)sx] = add_glow565(fb[(size_t)sy * (size_t)sw + (size_t)sx], col, alpha);
        if (big && sx > 1 && sx < sw - 2 && sy > 1 && sy < sh - 2) {
            const int a2 = alpha / 2;
            fb[(size_t)sy * (size_t)sw + (size_t)(sx - 1)] = add_glow565(fb[(size_t)sy * (size_t)sw + (size_t)(sx - 1)], col, a2);
            fb[(size_t)sy * (size_t)sw + (size_t)(sx + 1)] = add_glow565(fb[(size_t)sy * (size_t)sw + (size_t)(sx + 1)], col, a2);
            fb[(size_t)(sy - 1) * (size_t)sw + (size_t)sx] = add_glow565(fb[(size_t)(sy - 1) * (size_t)sw + (size_t)sx], col, a2);
            fb[(size_t)(sy + 1) * (size_t)sw + (size_t)sx] = add_glow565(fb[(size_t)(sy + 1) * (size_t)sw + (size_t)sx], col, a2);
        }
    }
}

static void fill_crescent_moon(uint16_t *fb, int sw, int sh,
                               int cx, int cy, float rad,
                               uint32_t rgb, int alpha)
{
    if (rad <= 1.0f || alpha <= 0) return;
    const int ri = (int)ceilf(rad) + 1;
    const int x0 = clampi(cx - ri, 0, sw);
    const int x1 = clampi(cx + ri + 1, x0, sw);
    const int y0 = clampi(cy - ri, 0, sh);
    const int y1 = clampi(cy + ri + 1, y0, sh);
    const uint16_t col = rgb_to_565(rgb);
    const float scx = (float)cx + rad * 0.42f;
    const float scy = (float)cy - rad * 0.16f;
    const float srad = rad * 0.86f;

    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        const float dy = (float)(y - cy);
        const float sdy = (float)y - scy;
        for (int x = x0; x < x1; x++) {
            const float dx = (float)(x - cx);
            const float d = sqrtf(dx * dx + dy * dy);
            if (d > rad + 0.6f) continue;
            const float cov_outer = clampf(rad + 0.6f - d, 0.0f, 1.0f);
            const float sdx = (float)x - scx;
            const float sd = sqrtf(sdx * sdx + sdy * sdy);
            const float cov_cut = clampf(sd - (srad - 0.6f), 0.0f, 1.0f);
            const int a = (int)((float)alpha * cov_outer * cov_cut);
            if (a > 0) row[x] = blend565(row[x], col, a);
        }
    }
}

static void draw_celestial(uint16_t *fb, int sw, int sh, int hour, int minute,
                           const sky_palette_t *sky)
{
    const float h = (float)clampi(hour, 0, 23) + (float)clampi(minute, 0, 59) / 60.0f;
    const float unit = (float)(sw < sh ? sw : sh) / 600.0f;

    /* Moon at night/dusk/dawn (clean analytical crescent, zero cutout artifact) */
    if (sky->night_factor > 0.28f) {
        const float arc = (h >= 18.0f) ? ((h - 18.0f) / 12.0f) : ((h + 6.0f) / 12.0f);
        const int mx = (int)((0.18f + 0.62f * clampf(arc, 0.0f, 1.0f)) * (float)sw);
        const int my = (int)((0.28f - 0.14f * sinf(clampf(arc, 0.0f, 1.0f) * WORLD_PI)) * (float)sh);
        const float mr = clampf(26.0f * unit, 10.0f, 38.0f);
        const int ma = clampi((int)(sky->night_factor * 245.0f), 0, 245);

        fill_soft_glow(fb, sw, sh, mx, my, mr * 3.1f, 0x99C4FFu, (ma * 58) / 255);
        fill_crescent_moon(fb, sw, sh, mx, my, mr, 0xFFF7DCu, ma);
    }

    /* Sun by day / dawn / sunset */
    if (sky->daylight > 0.15f) {
        const float arc = clampf((h - 6.0f) / 12.0f, 0.0f, 1.0f);
        const int sx = (int)((0.14f + 0.72f * arc) * (float)sw);
        const int sy = (int)((0.50f - 0.32f * sinf(arc * WORLD_PI)) * (float)sh);
        const float sr = clampf(28.0f * unit, 10.0f, 40.0f);
        const uint32_t sun_col = (sky->sunset_factor > 0.45f) ? 0xFFB85Cu : 0xFFF4B8u;
        const uint32_t halo_col = (sky->sunset_factor > 0.45f) ? 0xFF7A38u : 0xFFE680u;
        const int sa = clampi((int)(sky->daylight * 245.0f), 0, 245);

        fill_soft_glow(fb, sw, sh, sx, sy, sr * 4.0f, halo_col, (sa * 105) / 255);
        fill_circle(fb, sw, sh, sx, sy, sr, sun_col, sa, false);
    }
}

static void draw_cloud_shape(uint16_t *fb, int sw, int sh, int cx, int cy, float r,
                             uint32_t rgb, int alpha)
{
    if (r < 2.0f || alpha <= 0) return;
    const float px[4] = { (float)cx - r * 1.10f, (float)cx, (float)cx + r * 1.05f, (float)cx + r * 1.85f };
    const float py[4] = { (float)cy + r * 0.18f, (float)cy - r * 0.15f, (float)cy + r * 0.12f, (float)cy + r * 0.28f };
    const float pr[4] = { r * 0.78f, r * 1.05f, r * 0.85f, r * 0.62f };

    const int x0 = clampi((int)floorf((float)cx - r * 2.0f), 0, sw);
    const int x1 = clampi((int)ceilf((float)cx + r * 2.6f), x0, sw);
    const int y0 = clampi((int)floorf((float)cy - r * 1.3f), 0, sh);
    const int y1 = clampi((int)ceilf((float)cy + r * 1.1f), y0, sh);
    const uint16_t col = rgb_to_565(rgb);

    /* Single-pass union coverage so translucent puffs never create overlap rings */
    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        const float fy = (float)y;
        for (int x = x0; x < x1; x++) {
            const float fx = (float)x;
            float cov = 0.0f;
            for (int k = 0; k < 4; k++) {
                const float dx = fx - px[k];
                const float dy = fy - py[k];
                const float lim = pr[k] + 0.6f;
                const float d2 = dx * dx + dy * dy;
                if (d2 >= lim * lim) continue;
                const float c = clampf(lim - sqrtf(d2), 0.0f, 1.0f);
                if (c > cov) cov = c;
            }
            if (cov > 0.0f) {
                const int a = (int)((float)alpha * cov);
                if (a > 0) row[x] = blend565(row[x], col, a);
            }
        }
    }
}

static void draw_clouds(uint16_t *fb, int sw, int sh, float elapsed_s,
                        const sky_palette_t *sky)
{
    if (sky->daylight <= 0.12f) return;
    const float unit = (float)(sw < sh ? sw : sh) / 600.0f;
    const frgb_t c_day = rgb_u32(0xF6FAFFu);
    const frgb_t c_sun = rgb_u32(0xFFBE94u);
    const frgb_t c_mix = frgb_lerp(c_day, c_sun, sky->sunset_factor * 0.85f);
    const uint32_t cloud_rgb = ((uint32_t)clampi((int)c_mix.r, 0, 255) << 16) |
                               ((uint32_t)clampi((int)c_mix.g, 0, 255) << 8) |
                               (uint32_t)clampi((int)c_mix.b, 0, 255);
    const int alpha = clampi((int)(sky->daylight * 165.0f), 0, 175);

    static const float k_cy[4]    = { 0.17f, 0.27f, 0.21f, 0.34f };
    static const float k_spd[4]   = { 7.5f, 5.0f, 9.5f, 4.2f };
    static const float k_scale[4] = { 1.05f, 0.85f, 0.95f, 0.72f };
    static const float k_off[4]   = { 0.12f, 0.44f, 0.72f, 0.90f };

    for (int i = 0; i < 4; i++) {
        const float span = (float)sw + 220.0f * unit;
        const float px = fmodf(k_off[i] * span + elapsed_s * k_spd[i] * unit, span) - 110.0f * unit;
        const int cx = (int)px;
        const int cy = (int)(k_cy[i] * (float)sh);
        const float r = 24.0f * k_scale[i] * unit;
        draw_cloud_shape(fb, sw, sh, cx, cy, r, cloud_rgb, alpha);
    }
}

/* ---- Scene 1: Bangkok Skyline & River Reflection ---- */

static void draw_scene_bangkok(uint16_t *fb, int sw, int sh, int hour, int minute,
                               float elapsed_s, const sky_palette_t *sky)
{
    const int horizon = (int)((float)sh * 0.74f);
    const int ledge_y = (int)((float)sh * 0.85f);
    const float unit = (float)(sw < sh ? sw : sh) / 600.0f;

    draw_stars(fb, sw, sh, elapsed_s, sky->night_factor, horizon - 20, 56);
    draw_celestial(fb, sw, sh, hour, minute, sky);
    draw_clouds(fb, sw, sh, elapsed_s, sky);

    /* Far hazy skyline silhouettes */
    const frgb_t far_c = frgb_lerp(rgb_u32(0x162244u), rgb_u32(0x45608Eu), sky->daylight * 0.65f);
    const uint32_t far_rgb = ((uint32_t)clampi((int)far_c.r, 0, 255) << 16) |
                             ((uint32_t)clampi((int)far_c.g, 0, 255) << 8) |
                             (uint32_t)clampi((int)far_c.b, 0, 255);
    static const float k_far[12][3] = {
        { 0.00f, 0.07f, 0.22f }, { 0.06f, 0.06f, 0.30f }, { 0.14f, 0.08f, 0.24f },
        { 0.24f, 0.07f, 0.34f }, { 0.33f, 0.09f, 0.26f }, { 0.44f, 0.07f, 0.38f },
        { 0.53f, 0.08f, 0.28f }, { 0.63f, 0.09f, 0.35f }, { 0.74f, 0.07f, 0.29f },
        { 0.82f, 0.08f, 0.33f }, { 0.90f, 0.06f, 0.25f }, { 0.95f, 0.06f, 0.20f }
    };
    for (int i = 0; i < 12; i++) {
        const int bx0 = (int)(k_far[i][0] * (float)sw);
        const int bx1 = bx0 + (int)(k_far[i][1] * (float)sw);
        const int by0 = horizon - (int)(k_far[i][2] * (float)sh);
        fill_rect(fb, sw, sh, bx0, by0, bx1, horizon, far_rgb, 235);
    }

    /* Midground iconic Bangkok towers (Mahanakhon-inspired pixel tower + Wat Arun spire + high-rises) */
    const frgb_t mid_c = frgb_lerp(rgb_u32(0x0B1024u), rgb_u32(0x223354u), sky->daylight * 0.55f);
    const uint32_t mid_rgb = ((uint32_t)clampi((int)mid_c.r, 0, 255) << 16) |
                             ((uint32_t)clampi((int)mid_c.g, 0, 255) << 8) |
                             (uint32_t)clampi((int)mid_c.b, 0, 255);

    typedef struct { float x; float w; float h; int style; } bldg_t;
    static const bldg_t k_bldg[11] = {
        { 0.02f, 0.07f, 0.26f, 0 },
        { 0.10f, 0.08f, 0.34f, 0 },
        { 0.20f, 0.06f, 0.23f, 1 }, /* tapered Wat Arun prang */
        { 0.29f, 0.07f, 0.31f, 0 },
        { 0.39f, 0.08f, 0.44f, 2 }, /* iconic stepped pixel tower */
        { 0.49f, 0.07f, 0.29f, 0 },
        { 0.58f, 0.09f, 0.37f, 0 },
        { 0.69f, 0.07f, 0.41f, 3 }, /* spire tower with beacon */
        { 0.78f, 0.08f, 0.30f, 0 },
        { 0.87f, 0.07f, 0.35f, 0 },
        { 0.94f, 0.06f, 0.22f, 0 }
    };

    const float win_glow = clampf(0.18f + 0.82f * sky->night_factor + 0.35f * sky->sunset_factor, 0.0f, 1.0f);
    const int win_a = clampi((int)(win_glow * 235.0f), 0, 240);

    for (int i = 0; i < 11; i++) {
        const int bx0 = (int)(k_bldg[i].x * (float)sw);
        const int bw = clampi((int)(k_bldg[i].w * (float)sw), 12, sw);
        const int bh = clampi((int)(k_bldg[i].h * (float)sh), 20, horizon);
        const int bx1 = bx0 + bw;
        const int by0 = horizon - bh;

        if (k_bldg[i].style == 1) {
            /* Stepped Wat Arun prang silhouette */
            for (int tier = 0; tier < 5; tier++) {
                const int inset = (bw * tier) / 11;
                const int ty0 = by0 + (bh * (4 - tier)) / 6;
                const int ty1 = horizon;
                fill_rect(fb, sw, sh, bx0 + inset, ty0, bx1 - inset, ty1, mid_rgb, 255);
            }
            fill_rect(fb, sw, sh, bx0 + bw / 2 - 2, by0 - (int)(16.0f * unit),
                      bx0 + bw / 2 + 2, by0 + bh / 4, mid_rgb, 255);
            if (win_a > 50) {
                fill_soft_glow(fb, sw, sh, bx0 + bw / 2, by0 + bh / 3, 26.0f * unit,
                               0xFFBA42u, win_a / 3);
            }
            continue;
        }

        fill_rect(fb, sw, sh, bx0, by0, bx1, horizon, mid_rgb, 255);

        if (k_bldg[i].style == 2) {
            /* Pixelated ribbon cutout glow inspired by Mahanakhon */
            const int notch_h = bh / 7;
            for (int s = 0; s < 4; s++) {
                const int ny = by0 + notch_h + s * (notch_h + 4);
                const int nx = (s % 2 == 0) ? (bx0 + bw / 3) : (bx0 + bw / 5);
                fill_rect(fb, sw, sh, nx, ny, nx + bw / 2, ny + notch_h / 2, 0xFFE082u,
                          clampi(win_a / 2, 0, 140));
            }
        } else if (k_bldg[i].style == 3) {
            /* Antenna spire + pulsing red aviation beacon */
            const int midx = bx0 + bw / 2;
            const int tipy = by0 - (int)(26.0f * unit);
            fill_rect(fb, sw, sh, midx - 1, tipy, midx + 2, by0, mid_rgb, 255);
            const float pulse = 0.35f + 0.65f * (0.5f + 0.5f * sinf(elapsed_s * 3.1f));
            fill_soft_glow(fb, sw, sh, midx, tipy, 14.0f * unit, 0xFF453Au,
                           (int)(pulse * 180.0f));
            fill_circle(fb, sw, sh, midx, tipy, clampf(3.0f * unit, 1.5f, 4.0f),
                        0xFF6B5Bu, (int)(pulse * 255.0f), false);
        }

        /* Warm lit window grid */
        if (win_a > 30) {
            const int step_x = clampi((int)(10.0f * unit), 5, 14);
            const int step_y = clampi((int)(12.0f * unit), 6, 16);
            const int ww = clampi(step_x / 2, 2, 6);
            const int wh = clampi(step_y / 2, 2, 7);
            for (int wy = by0 + step_y; wy < horizon - step_y; wy += step_y) {
                for (int wx = bx0 + 4; wx < bx1 - ww - 3; wx += step_x) {
                    const uint32_t h = hash_u32((uint32_t)(i * 997 + wx * 31 + wy * 131));
                    if ((h & 3u) == 0u) continue;
                    const uint32_t wcol = ((h & 15u) == 1u) ? 0x7CE3FFu
                                        : ((h & 7u) == 2u)  ? 0xFFF3C4u
                                                            : 0xFFD166u;
                    const int wa = clampi((win_a * (150 + (int)((h >> 8) & 105u))) / 255, 0, 255);
                    fill_rect(fb, sw, sh, wx, wy, wx + ww, wy + wh, wcol, wa);
                }
            }
        }
    }

    /* Chao Phraya river reflection band between horizon and desk ledge */
    const frgb_t riv_top = frgb_lerp(rgb_u32(0x0B152Eu), rgb_u32(0x2F5E8Eu), sky->daylight * 0.7f);
    const frgb_t riv_bot = frgb_lerp(rgb_u32(0x060B1Au), rgb_u32(0x1E3D63u), sky->daylight * 0.7f);
    for (int y = horizon; y < ledge_y; y++) {
        const float u = (ledge_y > horizon) ? ((float)(y - horizon) / (float)(ledge_y - horizon)) : 0.0f;
        const uint16_t px = frgb_to_565(frgb_lerp(riv_top, riv_bot, u));
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        for (int x = 0; x < sw; x++) row[x] = px;
    }

    /* Shimmering golden water reflections */
    for (int i = 0; i < 24; i++) {
        const uint32_t h = hash_u32((uint32_t)i * 4099u + 73u);
        const int ry = horizon + 4 + (int)(h % (uint32_t)clampi(ledge_y - horizon - 8, 4, sh));
        const float sway = sinf(elapsed_s * 1.9f + (float)i * 0.7f) * 10.0f * unit;
        const int rx = (int)((float)(h % (uint32_t)sw) + sway);
        const int rw = clampi((int)((18.0f + (float)((h >> 8) & 31u)) * unit), 8, 60);
        const uint32_t rcol = (sky->sunset_factor > 0.35f) ? 0xFFA252u : 0xFFD97Du;
        fill_rect(fb, sw, sh, rx - rw / 2, ry, rx + rw / 2, ry + 2, rcol,
                  clampi((int)((0.30f + 0.50f * win_glow) * 165.0f), 25, 165));
    }

    /* Cozy warm wooden windowsill / desk foreground ledge */
    fill_rect(fb, sw, sh, 0, ledge_y, sw, sh, 0x1E1824u, 255);
    fill_rect(fb, sw, sh, 0, ledge_y, sw, ledge_y + clampi((int)(5.0f * unit), 2, 6), 0x473954u, 255);
}

/* ---- Scene 2: Zen Firefly Garden ---- */

static void draw_scene_garden(uint16_t *fb, int sw, int sh, int hour, int minute,
                              float elapsed_s, const sky_palette_t *sky)
{
    const float unit = (float)(sw < sh ? sw : sh) / 600.0f;
    const int hill_base = (int)((float)sh * 0.68f);

    draw_stars(fb, sw, sh, elapsed_s, sky->night_factor, (int)((float)sh * 0.56f), 52);
    draw_celestial(fb, sw, sh, hour, minute, sky);
    draw_clouds(fb, sw, sh, elapsed_s, sky);

    /* Distant misty hill */
    const frgb_t far_h = frgb_lerp(rgb_u32(0x0D2230u), rgb_u32(0x3B7D7Cu), sky->daylight * 0.75f);
    const uint16_t far_px = frgb_to_565(far_h);
    for (int x = 0; x < sw; x++) {
        const float nx = (float)x / (float)sw;
        const int top = (int)((0.60f - 0.06f * sinf(nx * WORLD_PI * 1.4f + 0.4f) -
                               0.025f * sinf(nx * WORLD_PI * 3.2f)) * (float)sh);
        for (int y = clampi(top, 0, sh); y < sh; y++) {
            fb[(size_t)y * (size_t)sw + (size_t)x] = far_px;
        }
    }

    /* Mid emerald rolling hill */
    const frgb_t mid_h = frgb_lerp(rgb_u32(0x0B2B26u), rgb_u32(0x2D7A58u), sky->daylight * 0.78f);
    const uint16_t mid_px = frgb_to_565(mid_h);
    for (int x = 0; x < sw; x++) {
        const float nx = (float)x / (float)sw;
        const int top = (int)((0.70f + 0.05f * sinf(nx * WORLD_PI * 1.8f + 1.9f)) * (float)sh);
        for (int y = clampi(top, 0, sh); y < sh; y++) {
            fb[(size_t)y * (size_t)sw + (size_t)x] = mid_px;
        }
    }

    /* Stylized swaying garden trees */
    const frgb_t tr_c = frgb_lerp(rgb_u32(0x1C1418u), rgb_u32(0x4B342Bu), sky->daylight * 0.75f);
    const uint32_t trunk_rgb = ((uint32_t)clampi((int)tr_c.r, 0, 255) << 16) |
                               ((uint32_t)clampi((int)tr_c.g, 0, 255) << 8) |
                               (uint32_t)clampi((int)tr_c.b, 0, 255);
    const frgb_t lf_c = frgb_lerp(rgb_u32(0x103B34u), rgb_u32(0x3AA368u), sky->daylight * 0.80f);
    const uint32_t leaf_rgb = ((uint32_t)clampi((int)lf_c.r, 0, 255) << 16) |
                              ((uint32_t)clampi((int)lf_c.g, 0, 255) << 8) |
                              (uint32_t)clampi((int)lf_c.b, 0, 255);
    const frgb_t bl_c = frgb_lerp(rgb_u32(0x52314Du), rgb_u32(0xF9A8C6u), sky->daylight * 0.85f);
    const uint32_t blossom_rgb = ((uint32_t)clampi((int)bl_c.r, 0, 255) << 16) |
                                 ((uint32_t)clampi((int)bl_c.g, 0, 255) << 8) |
                                 (uint32_t)clampi((int)bl_c.b, 0, 255);

    static const float k_tx[4] = { 0.11f, 0.58f, 0.78f, 0.90f };
    static const float k_ts[4] = { 0.85f, 1.05f, 1.20f, 0.90f };
    for (int i = 0; i < 4; i++) {
        const int tx = (int)(k_tx[i] * (float)sw);
        const int base_y = (int)((0.75f + (i % 2) * 0.03f) * (float)sh);
        const float sc = k_ts[i] * unit;
        const float sway = sinf(elapsed_s * 1.2f + (float)i * 1.4f) * 4.5f * sc;
        const int top_y = base_y - (int)(110.0f * sc);

        draw_thick_line(fb, sw, sh, (float)tx, (float)base_y, (float)tx + sway * 0.4f,
                        (float)top_y + 25.0f * sc, 6.0f * sc, trunk_rgb, 255);
        const uint32_t can_col = (i == 2) ? blossom_rgb : leaf_rgb;
        const int cx = tx + (int)sway;
        fill_circle(fb, sw, sh, cx - (int)(28.0f * sc), top_y + (int)(20.0f * sc), 32.0f * sc, can_col, 245, false);
        fill_circle(fb, sw, sh, cx + (int)(26.0f * sc), top_y + (int)(18.0f * sc), 30.0f * sc, can_col, 245, false);
        fill_circle(fb, sw, sh, cx, top_y - (int)(6.0f * sc), 38.0f * sc, can_col, 250, false);
    }

    /* Stone garden lantern (toro) on right with warm glow at dusk/night */
    const int lx = (int)(0.68f * (float)sw);
    const int ly = (int)(0.78f * (float)sh);
    fill_rect(fb, sw, sh, lx - (int)(10.0f * unit), ly - (int)(28.0f * unit),
              lx + (int)(10.0f * unit), ly + (int)(22.0f * unit), 0x475569u, 255);
    fill_rrect(fb, sw, sh, lx - (int)(18.0f * unit), ly - (int)(48.0f * unit),
               lx + (int)(18.0f * unit), ly - (int)(24.0f * unit), (int)(4.0f * unit),
               0x334155u, 255, 0x64748Bu, 200, 1);
    const float lamp_f = clampf(0.25f + 0.75f * sky->night_factor + 0.4f * sky->sunset_factor, 0.0f, 1.0f);
    const float lamp_flicker = 0.88f + 0.12f * sinf(elapsed_s * 5.2f);
    fill_soft_glow(fb, sw, sh, lx, ly - (int)(35.0f * unit), 56.0f * unit,
                   0xFFB74Du, (int)(lamp_f * lamp_flicker * 115.0f));
    fill_rect(fb, sw, sh, lx - (int)(7.0f * unit), ly - (int)(41.0f * unit),
              lx + (int)(7.0f * unit), ly - (int)(29.0f * unit), 0xFFE082u,
              clampi((int)(lamp_f * 255.0f), 80, 255));

    /* Foreground mossy garden deck */
    const frgb_t fg_h = frgb_lerp(rgb_u32(0x0B241Fu), rgb_u32(0x21593Fu), sky->daylight * 0.75f);
    const uint32_t fg_rgb = ((uint32_t)clampi((int)fg_h.r, 0, 255) << 16) |
                            ((uint32_t)clampi((int)fg_h.g, 0, 255) << 8) |
                            (uint32_t)clampi((int)fg_h.b, 0, 255);
    fill_rect(fb, sw, sh, 0, (int)(0.84f * (float)sh), sw, sh, fg_rgb, 255);

    /* Drifting glowing fireflies (dusk/night) or floating sakura petals (day) */
    const float ff_vis = clampf(sky->night_factor + sky->sunset_factor * 0.65f, 0.0f, 1.0f);
    if (ff_vis > 0.15f) {
        for (int i = 0; i < 18; i++) {
            const float fi = (float)i;
            const float fx = (0.08f + 0.84f * fmodf(fi * 0.37f + 0.02f * sinf(elapsed_s * 0.45f + fi), 1.0f)) * (float)sw +
                             sinf(elapsed_s * (0.8f + 0.1f * (float)(i & 3)) + fi * 1.7f) * 26.0f * unit;
            const float fy = (float)hill_base - 40.0f * unit +
                             sinf(elapsed_s * (1.1f + 0.15f * (float)(i % 3)) + fi * 2.3f) * 68.0f * unit;
            const float pulse = 0.25f + 0.75f * (0.5f + 0.5f * sinf(elapsed_s * (2.2f + 0.3f * (float)(i % 4)) + fi));
            const int fa = clampi((int)(ff_vis * pulse * 230.0f), 0, 240);
            fill_soft_glow(fb, sw, sh, (int)fx, (int)fy, 14.0f * unit, 0xD9F99Du, fa / 2);
            fill_circle(fb, sw, sh, (int)fx, (int)fy, clampf(2.4f * unit, 1.4f, 3.5f),
                        0xFEF08Au, fa, true);
        }
    } else {
        for (int i = 0; i < 12; i++) {
            const float fi = (float)i;
            const float px = fmodf(fi * 97.0f + elapsed_s * (22.0f + 5.0f * (float)(i & 3)), (float)sw);
            const float py = fmodf(fi * 61.0f + elapsed_s * (14.0f + 3.0f * (float)(i % 3)) +
                                   sinf(elapsed_s * 2.0f + fi) * 14.0f, (float)sh * 0.82f);
            fill_circle(fb, sw, sh, (int)px, (int)py, clampf(3.0f * unit, 1.5f, 4.0f),
                        0xFBCFE8u, 195, false);
        }
    }
}

/* ---- Scene 3: Deep Space Cosmos Observatory ---- */

static void draw_scene_cosmos(uint16_t *fb, int sw, int sh, float elapsed_s,
                              const sky_palette_t *sky)
{
    const float unit = (float)(sw < sh ? sw : sh) / 600.0f;

    /* Translucent layered nebula clouds */
    const float drift = sinf(elapsed_s * 0.18f) * 18.0f * unit;
    fill_soft_glow(fb, sw, sh, (int)(0.30f * (float)sw + drift), (int)(0.34f * (float)sh),
                   210.0f * unit, 0x6366F1u, 64);
    fill_soft_glow(fb, sw, sh, (int)(0.62f * (float)sw - drift), (int)(0.42f * (float)sh),
                   185.0f * unit, 0xEC4899u, 48);
    fill_soft_glow(fb, sw, sh, (int)(0.48f * (float)sw), (int)(0.26f * (float)sh),
                   165.0f * unit, 0x38BDF8u, 46);

    /* Dense crisp starfield */
    draw_stars(fb, sw, sh, elapsed_s, 1.0f, (int)((float)sh * 0.84f), 96);

    /* Periodic shooting star */
    const float cycle = fmodf(elapsed_s, 7.5f);
    if (cycle < 0.85f) {
        const float u = cycle / 0.85f;
        const float sx0 = (0.78f - 0.34f * u) * (float)sw;
        const float sy0 = (0.14f + 0.18f * u) * (float)sh;
        const float fade = sinf(u * WORLD_PI);
        for (int k = 0; k < 10; k++) {
            const float kt = (float)k / 10.0f;
            const int tx = (int)(sx0 + kt * 55.0f * unit);
            const int ty = (int)(sy0 - kt * 28.0f * unit);
            fill_circle(fb, sw, sh, tx, ty, clampf((2.6f - kt * 2.0f) * unit, 1.0f, 3.0f),
                        0xE0F2FEu, (int)(fade * (1.0f - kt) * 230.0f), true);
        }
    }

    /* Majestic ringed gas giant planet on upper right */
    const int px = (int)(0.70f * (float)sw);
    const int py = (int)(0.34f * (float)sh + sinf(elapsed_s * 0.5f) * 4.0f * unit);
    const float pr = clampf(54.0f * unit, 22.0f, 72.0f);

    /* Back half of Saturn ring (smooth 1-degree stepping) */
    for (int a = 180; a <= 360; a += 1) {
        const float rad = (float)a * (WORLD_PI / 180.0f);
        const float rx = cosf(rad) * pr * 2.15f;
        const float ry = sinf(rad) * pr * 0.50f;
        const float rot_x = rx * 0.94f - ry * 0.34f;
        const float rot_y = rx * 0.34f + ry * 0.94f;
        fill_circle(fb, sw, sh, px + (int)lrintf(rot_x), py + (int)lrintf(rot_y),
                    clampf(3.8f * unit, 1.5f, 5.5f), 0x93C5FDu, 110, false);
    }

    /* Planet body: clean clipped 3D sphere lighting + subtle equatorial band */
    fill_soft_glow(fb, sw, sh, px, py, pr * 1.95f, 0x38BDF8u, 52);
    {
        const int pri = (int)ceilf(pr) + 1;
        const int bx0 = clampi(px - pri, 0, sw);
        const int bx1 = clampi(px + pri + 1, bx0, sw);
        const int by0 = clampi(py - pri, 0, sh);
        const int by1 = clampi(py + pri + 1, by0, sh);
        const frgb_t col_lit = rgb_u32(0x7DD3FCu);
        const frgb_t col_mid = rgb_u32(0x3B82F6u);
        const frgb_t col_shd = rgb_u32(0x0F172Au);
        for (int y = by0; y < by1; y++) {
            uint16_t *row = fb + (size_t)y * (size_t)sw;
            const float dy = (float)(y - py);
            for (int x = bx0; x < bx1; x++) {
                const float dx = (float)(x - px);
                const float d = sqrtf(dx * dx + dy * dy);
                if (d > pr + 0.6f) continue;
                const float cov = clampf(pr + 0.6f - d, 0.0f, 1.0f);
                const float nx = dx / pr;
                const float ny = dy / pr;
                const float nz = sqrtf(clampf(1.0f - nx * nx - ny * ny, 0.0f, 1.0f));
                /* Light coming from upper-left (-0.55, -0.50, 0.67) */
                const float lam = clampf(-0.55f * nx - 0.50f * ny + 0.67f * nz, 0.0f, 1.0f);
                const float band = 0.08f * sinf((ny * 0.94f - nx * 0.34f) * 14.0f);
                const float shade = clampf(lam + band, 0.0f, 1.0f);
                frgb_t pc = (shade > 0.55f)
                                ? frgb_lerp(col_mid, col_lit, (shade - 0.55f) / 0.45f)
                                : frgb_lerp(col_shd, col_mid, shade / 0.55f);
                const uint16_t p565 = frgb_to_565(pc);
                row[x] = (cov >= 0.99f) ? p565 : blend565(row[x], p565, (int)(cov * 255.0f));
            }
        }
    }

    /* Front half of Saturn ring (smooth 1-degree stepping) */
    for (int a = 0; a <= 180; a += 1) {
        const float rad = (float)a * (WORLD_PI / 180.0f);
        const float rx = cosf(rad) * pr * 2.15f;
        const float ry = sinf(rad) * pr * 0.50f;
        const float rot_x = rx * 0.94f - ry * 0.34f;
        const float rot_y = rx * 0.34f + ry * 0.94f;
        fill_circle(fb, sw, sh, px + (int)lrintf(rot_x), py + (int)lrintf(rot_y),
                    clampf(4.2f * unit, 1.6f, 6.0f), 0xBAE6FDu, 175, false);
    }

    /* Small distant warm moon on upper left */
    const int mx = (int)(0.16f * (float)sw);
    const int my = (int)(0.24f * (float)sh);
    fill_soft_glow(fb, sw, sh, mx, my, 34.0f * unit, 0xFDE68Au, 48);
    fill_circle(fb, sw, sh, mx, my, clampf(15.0f * unit, 6.0f, 22.0f), 0xFEF3C7u, 240, false);

    /* Foreground lunar ridge with soft cyan rim highlight */
    const uint16_t ridge_px = rgb_to_565(0x11182Eu);
    const uint16_t rim_px = rgb_to_565(0x38BDF8u);
    for (int x = 0; x < sw; x++) {
        const float nx = (float)x / (float)sw;
        const int top = (int)((0.83f - 0.045f * sinf(nx * WORLD_PI * 1.2f) +
                               0.018f * cosf(nx * WORLD_PI * 3.5f)) * (float)sh);
        const int ct = clampi(top, 0, sh);
        if (ct < sh) {
            fb[(size_t)ct * (size_t)sw + (size_t)x] = blend565(fb[(size_t)ct * (size_t)sw + (size_t)x], rim_px, 165);
        }
        for (int y = ct + 1; y < sh; y++) {
            fb[(size_t)y * (size_t)sw + (size_t)x] = ridge_px;
        }
    }
    (void)sky;
}

/* ---- Miniature Animated Companion (Kosmo Bot) ---- */

static void draw_companion(uint16_t *fb, int sw, int sh, const face_world_t *w)
{
    const float unit = (float)(sw < sh ? sw : sh) / 600.0f;
    const float t = w->elapsed_s;
    const face_world_companion_state_t st = w->companion;

    /* Base anchor on foreground ledge / meadow / lunar deck */
    const float bob = sinf(t * 2.4f) * 3.2f * unit;
    const float stretch_y = (st == FACE_WORLD_COMP_STRETCHING)
                                ? (-7.0f * unit * (0.5f + 0.5f * sinf(t * 2.8f)))
                                : 0.0f;
    const int cx = (int)(0.24f * (float)sw);
    const int cy = (int)(0.77f * (float)sh + bob + stretch_y);

    /* Subtle grounding shadow on surface */
    fill_circle(fb, sw, sh, cx, (int)(0.865f * (float)sh), 36.0f * unit, 0x050814u, 115, false);

    /* Body torso */
    const int body_w = (int)(30.0f * unit);
    const int body_h = (int)(26.0f * unit);
    const int body_y = cy + (int)(26.0f * unit);
    fill_rrect(fb, sw, sh, cx - body_w, body_y, cx + body_w, body_y + body_h + (int)(12.0f * unit),
               (int)(14.0f * unit), 0xE2E8F0u, 255, 0x64748Bu, 255, clampi((int)(2.0f * unit), 1, 3));
    /* Glowing cyan chest core */
    fill_soft_glow(fb, sw, sh, cx, body_y + body_h / 2 + (int)(4.0f * unit), 15.0f * unit, 0x38BDF8u, 95);
    fill_circle(fb, sw, sh, cx, body_y + body_h / 2 + (int)(4.0f * unit),
                clampf(5.0f * unit, 2.5f, 7.0f), 0x38BDF8u, 255, false);

    /* Articulated little arms depending on companion state */
    const float arm_r = clampf(5.5f * unit, 2.5f, 7.5f);
    const float lsh_x = (float)(cx - body_w + 2);
    const float rsh_x = (float)(cx + body_w - 2);
    const float sh_y = (float)(body_y + (int)(9.0f * unit));

    if (st == FACE_WORLD_COMP_WAVING) {
        /* Left arm relaxed, right arm raised clearly outside helmet silhouette waving happily */
        draw_thick_line(fb, sw, sh, lsh_x, sh_y, lsh_x - 14.0f * unit, sh_y + 18.0f * unit,
                        arm_r, 0xE2E8F0u, 255);
        const float wave_ang = sinf(t * 9.5f) * 10.0f * unit;
        const float hand_x = rsh_x + 30.0f * unit + wave_ang;
        const float hand_y = sh_y - 24.0f * unit;
        draw_thick_line(fb, sw, sh, rsh_x, sh_y, hand_x, hand_y, arm_r, 0xF1F5F9u, 255);
        fill_circle(fb, sw, sh, (int)lrintf(hand_x), (int)lrintf(hand_y),
                    arm_r * 1.15f, 0x38BDF8u, 210, false);
    } else if (st == FACE_WORLD_COMP_STRETCHING) {
        /* Both arms stretched wide and up clearly beside helmet */
        const float lift = 22.0f * unit + 8.0f * unit * sinf(t * 2.8f);
        draw_thick_line(fb, sw, sh, lsh_x, sh_y, lsh_x - 32.0f * unit, sh_y - lift, arm_r, 0xF1F5F9u, 255);
        draw_thick_line(fb, sw, sh, rsh_x, sh_y, rsh_x + 32.0f * unit, sh_y - lift, arm_r, 0xF1F5F9u, 255);
    } else if (st == FACE_WORLD_COMP_READING) {
        /* Both arms holding an open glowing book in front */
        draw_thick_line(fb, sw, sh, lsh_x, sh_y, (float)cx - 16.0f * unit, sh_y + 14.0f * unit, arm_r, 0xE2E8F0u, 255);
        draw_thick_line(fb, sw, sh, rsh_x, sh_y, (float)cx + 16.0f * unit, sh_y + 14.0f * unit, arm_r, 0xE2E8F0u, 255);
    } else {
        /* Relaxed chilling / stargazing arms */
        draw_thick_line(fb, sw, sh, lsh_x, sh_y, lsh_x - 12.0f * unit, sh_y + 18.0f * unit, arm_r, 0xE2E8F0u, 255);
        draw_thick_line(fb, sw, sh, rsh_x, sh_y, rsh_x + 12.0f * unit, sh_y + 18.0f * unit, arm_r, 0xE2E8F0u, 255);
    }

    /* Antenna stalk & glowing orange Kosmo Bot beacon */
    const float ant_sway = sinf(t * 3.0f) * 5.0f * unit;
    const int head_w = (int)(44.0f * unit);
    const int head_h = (int)(35.0f * unit);
    const int head_top = cy - head_h;
    draw_thick_line(fb, sw, sh, (float)cx, (float)head_top + 2.0f,
                    (float)cx + ant_sway, (float)head_top - 22.0f * unit,
                    clampf(2.4f * unit, 1.2f, 3.5f), 0x94A3B8u, 255);
    const int bx = cx + (int)ant_sway;
    const int by = head_top - (int)(24.0f * unit);
    fill_soft_glow(fb, sw, sh, bx, by, 18.0f * unit, 0xF97316u, 115);
    fill_circle(fb, sw, sh, bx, by, clampf(5.5f * unit, 2.8f, 7.5f), 0xF97316u, 255, false);

    /* Rounded pearly helmet head */
    fill_rrect(fb, sw, sh, cx - head_w, head_top, cx + head_w, cy + head_h,
               (int)(22.0f * unit), 0xF1F5F9u, 255, 0x64748Bu, 255, clampi((int)(2.5f * unit), 1, 3));

    /* Dark glossy visor */
    const int vw = (int)(33.0f * unit);
    const int vh = (int)(23.0f * unit);
    fill_rrect(fb, sw, sh, cx - vw, cy - vh + (int)(2.0f * unit),
               cx + vw, cy + vh + (int)(2.0f * unit),
               (int)(14.0f * unit), 0x0F172Au, 255, 0x334155u, 220, 1);

    /* Eye gaze offset & expression per state */
    float gaze_x = sinf(t * 0.7f) * 3.5f * unit;
    float gaze_y = 0.0f;
    if (st == FACE_WORLD_COMP_READING) {
        gaze_x = sinf(t * 2.2f) * 5.0f * unit;
        gaze_y = 4.5f * unit;
    } else if (st == FACE_WORLD_COMP_STARGAZING) {
        gaze_x = 3.0f * unit * sinf(t * 0.5f);
        gaze_y = -6.0f * unit;
    } else if (st == FACE_WORLD_COMP_WAVING) {
        gaze_x = 0.0f;
        gaze_y = -1.5f * unit;
    }

    const int eye_dx = (int)(15.5f * unit);
    const int eye_y = cy + (int)gaze_y;
    const int lex = cx - eye_dx + (int)gaze_x;
    const int rex = cx + eye_dx + (int)gaze_x;
    const float er = clampf(7.5f * unit, 3.2f, 10.0f);

    if (w->blink_phase > 0.55f || st == FACE_WORLD_COMP_STRETCHING) {
        /* Happy squinted / blinking cyan eye lines */
        const float bar_r = clampf(2.2f * unit, 1.2f, 3.0f);
        if (st == FACE_WORLD_COMP_STRETCHING) {
            /* Joyful ^ ^ arcs */
            draw_thick_line(fb, sw, sh, (float)lex - er, (float)eye_y + 2.0f * unit,
                            (float)lex, (float)eye_y - 4.0f * unit, bar_r, 0x38BDF8u, 255);
            draw_thick_line(fb, sw, sh, (float)lex, (float)eye_y - 4.0f * unit,
                            (float)lex + er, (float)eye_y + 2.0f * unit, bar_r, 0x38BDF8u, 255);
            draw_thick_line(fb, sw, sh, (float)rex - er, (float)eye_y + 2.0f * unit,
                            (float)rex, (float)eye_y - 4.0f * unit, bar_r, 0x38BDF8u, 255);
            draw_thick_line(fb, sw, sh, (float)rex, (float)eye_y - 4.0f * unit,
                            (float)rex + er, (float)eye_y + 2.0f * unit, bar_r, 0x38BDF8u, 255);
        } else {
            draw_thick_line(fb, sw, sh, (float)lex - er, (float)eye_y,
                            (float)lex + er, (float)eye_y, bar_r, 0x38BDF8u, 255);
            draw_thick_line(fb, sw, sh, (float)rex - er, (float)eye_y,
                            (float)rex + er, (float)eye_y, bar_r, 0x38BDF8u, 255);
        }
    } else {
        /* Glowing cyan anime eyes + white sparkle highlight */
        fill_soft_glow(fb, sw, sh, lex, eye_y, er * 2.0f, 0x38BDF8u, 85);
        fill_soft_glow(fb, sw, sh, rex, eye_y, er * 2.0f, 0x38BDF8u, 85);
        fill_circle(fb, sw, sh, lex, eye_y, er, 0x38BDF8u, 255, false);
        fill_circle(fb, sw, sh, rex, eye_y, er, 0x38BDF8u, 255, false);
        const float hi_r = clampf(er * 0.34f, 1.2f, 3.8f);
        fill_circle(fb, sw, sh, lex - (int)(er * 0.28f), eye_y - (int)(er * 0.28f), hi_r, 0xFFFFFFu, 255, false);
        fill_circle(fb, sw, sh, rex - (int)(er * 0.28f), eye_y - (int)(er * 0.28f), hi_r, 0xFFFFFFu, 255, false);
        if (st == FACE_WORLD_COMP_STARGAZING) {
            /* Extra starry golden glint in eyes */
            fill_circle(fb, sw, sh, lex + (int)(er * 0.25f), eye_y + (int)(er * 0.22f),
                        hi_r * 0.7f, 0xFACC15u, 235, false);
            fill_circle(fb, sw, sh, rex + (int)(er * 0.25f), eye_y + (int)(er * 0.22f),
                        hi_r * 0.7f, 0xFACC15u, 235, false);
        }
    }

    /* Rosy cheeks when waving or chilling happily */
    if (st == FACE_WORLD_COMP_WAVING || st == FACE_WORLD_COMP_STRETCHING) {
        fill_circle(fb, sw, sh, cx - (int)(22.0f * unit), cy + (int)(11.0f * unit),
                    clampf(4.5f * unit, 2.0f, 6.0f), 0xFB7185u, 155, false);
        fill_circle(fb, sw, sh, cx + (int)(22.0f * unit), cy + (int)(11.0f * unit),
                    clampf(4.5f * unit, 2.0f, 6.0f), 0xFB7185u, 155, false);
    }

    /* Tiny glowing open book when reading */
    if (st == FACE_WORLD_COMP_READING) {
        const int bky = body_y + (int)(12.0f * unit);
        fill_soft_glow(fb, sw, sh, cx, bky + (int)(6.0f * unit), 34.0f * unit, 0xFDE68Au, 90);
        /* Left & right illuminated pages */
        fill_rrect(fb, sw, sh, cx - (int)(22.0f * unit), bky,
                   cx - 1, bky + (int)(18.0f * unit), (int)(3.0f * unit),
                   0xFEF3C7u, 255, 0x92400Eu, 255, 1);
        fill_rrect(fb, sw, sh, cx + 1, bky,
                   cx + (int)(22.0f * unit), bky + (int)(18.0f * unit), (int)(3.0f * unit),
                   0xFFFBEBu, 255, 0x92400Eu, 255, 1);
    }
}

/* ---- Minimal Time + Room-Mood Corner Overlay ---- */

static void draw_corner_overlay(uint16_t *fb, int sw, int sh, const face_world_t *w)
{
    const int scale_time = (sw >= 640 && sh >= 360) ? 2 : 1;
    const int scale_sub = 1;

    char time_str[16];
    snprintf(time_str, sizeof(time_str), "%02d:%02d",
             clampi(w->hour, 0, 23), clampi(w->minute, 0, 59));

    const char *scene_lbl = (w->scene == FACE_WORLD_GARDEN) ? "Garden"
                          : (w->scene == FACE_WORLD_COSMOS) ? "Cosmos"
                                                            : "Bangkok";
    char sub_str[48];
    snprintf(sub_str, sizeof(sub_str), "%s \xC2\xB7 %s", scene_lbl, world_room_mood(w->room_luma));

    const int tw = face_text_measure_str(time_str, scale_time);
    const int sw_txt = face_text_measure_str(sub_str, scale_sub);
    const int pad_x = (scale_time >= 2) ? 18 : 10;
    const int pad_y = (scale_time >= 2) ? 12 : 7;
    const int gap = (scale_time >= 2) ? 6 : 3;
    const int box_w = ((tw > sw_txt) ? tw : sw_txt) + pad_x * 2;
    const int box_h = 16 * scale_time + gap + 16 * scale_sub + pad_y * 2;

    const int margin = (scale_time >= 2) ? 20 : 8;
    const int bx1 = sw - margin;
    const int bx0 = bx1 - box_w;
    const int by0 = margin;
    const int by1 = by0 + box_h;

    if (bx0 < 0 || by1 > sh) return;

    fill_rrect(fb, sw, sh, bx0, by0, bx1, by1, (scale_time >= 2) ? 16 : 10,
               0x0B1224u, 178, 0x38BDF8u, 130, 1);
    face_text_draw_str(fb, sw, sh, bx1 - pad_x - tw, by0 + pad_y,
                       time_str, scale_time, 0xF8FAFCu, 245);
    face_text_draw_str(fb, sw, sh, bx1 - pad_x - sw_txt,
                       by0 + pad_y + 16 * scale_time + gap,
                       sub_str, scale_sub, 0x94A3B8u, 235);
}

/* ---- Public API ---- */

void face_world_init(face_world_t *w)
{
    if (w == NULL) return;
    memset(w, 0, sizeof(*w));
    w->scene = FACE_WORLD_BANGKOK;
    w->companion = FACE_WORLD_COMP_CHILLING;
    w->active = false;
    snprintf(w->idle_mode, sizeof(w->idle_mode), "sleep");
    w->hour = 20;
    w->minute = 0;
    w->room_luma = 0.40f;
    w->state_duration_s = 14.0f;
}

void face_world_set_scene(face_world_t *w, face_world_scene_t scene)
{
    if (w == NULL) return;
    if ((int)scene < 0 || (int)scene >= FACE_WORLD_SCENE_COUNT) {
        scene = FACE_WORLD_BANGKOK;
    }
    w->scene = scene;
}

void face_world_set_active(face_world_t *w, bool active)
{
    if (w == NULL) return;
    w->active = active;
}

void face_world_set_idle_mode(face_world_t *w, const char *idle_mode)
{
    if (w == NULL) return;
    if (idle_mode != NULL && str_eq_ci(idle_mode, "world")) {
        snprintf(w->idle_mode, sizeof(w->idle_mode), "world");
    } else {
        snprintf(w->idle_mode, sizeof(w->idle_mode), "sleep");
    }
}

void face_world_set_companion_state(face_world_t *w, face_world_companion_state_t st)
{
    if (w == NULL) return;
    if ((int)st < 0 || (int)st >= FACE_WORLD_COMP_COUNT) st = FACE_WORLD_COMP_CHILLING;
    w->companion = st;
    w->state_timer_s = 0.0f;
}

face_world_scene_t face_world_scene_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') return FACE_WORLD_BANGKOK;
    if (str_eq_ci(name, "garden")) return FACE_WORLD_GARDEN;
    if (str_eq_ci(name, "cosmos")) return FACE_WORLD_COSMOS;
    return FACE_WORLD_BANGKOK;
}

const char *face_world_scene_name(face_world_scene_t scene)
{
    switch (scene) {
    case FACE_WORLD_GARDEN: return "garden";
    case FACE_WORLD_COSMOS: return "cosmos";
    default:                return "bangkok";
    }
}

const char *face_world_companion_state_name(face_world_companion_state_t st)
{
    switch (st) {
    case FACE_WORLD_COMP_READING:    return "reading";
    case FACE_WORLD_COMP_STARGAZING: return "stargazing";
    case FACE_WORLD_COMP_STRETCHING: return "stretching";
    case FACE_WORLD_COMP_WAVING:     return "waving";
    default:                         return "chilling";
    }
}

void face_world_tick(face_world_t *w, uint32_t dt_ms, int hour, int minute,
                     float room_luma, bool present)
{
    if (w == NULL) return;
    const float dt = clampf((float)((dt_ms > 2000u) ? 2000u : dt_ms) * 0.001f, 0.0f, 2.0f);

    w->hour = clampi(hour, 0, 23);
    w->minute = clampi(minute, 0, 59);
    w->room_luma = clampf(room_luma, 0.0f, 1.0f);
    w->present = present;

    w->elapsed_s += dt;
    if (w->elapsed_s > 86400.0f) w->elapsed_s -= 86400.0f;

    /* Natural periodic blink (~every 3.8 s for 160 ms) */
    w->blink_timer_s += dt;
    if (w->blink_timer_s >= 3.8f) {
        w->blink_timer_s = 0.0f;
    }
    if (w->blink_timer_s < 0.16f) {
        w->blink_phase = sinf((w->blink_timer_s / 0.16f) * WORLD_PI);
    } else {
        w->blink_phase = 0.0f;
    }

    /* Automatic companion state machine */
    if (present) {
        w->companion = FACE_WORLD_COMP_WAVING;
        w->wave_linger_s = 1.4f;
        w->state_timer_s = 0.0f;
        return;
    }

    if (w->companion == FACE_WORLD_COMP_WAVING) {
        if (w->wave_linger_s > dt) {
            w->wave_linger_s -= dt;
            return;
        }
        w->wave_linger_s = 0.0f;
        w->companion = FACE_WORLD_COMP_CHILLING;
        w->state_timer_s = 0.0f;
        w->state_duration_s = 12.0f;
        return;
    }

    w->state_timer_s += dt;
    const float dur = (w->state_duration_s > 1.0f) ? w->state_duration_s : 12.0f;
    if (w->state_timer_s >= dur) {
        w->state_timer_s = 0.0f;
        w->state_cycle_idx++;
        const bool is_night = (w->hour >= 19 || w->hour <= 5) || (w->scene == FACE_WORLD_COSMOS);
        static const face_world_companion_state_t k_day_cycle[4] = {
            FACE_WORLD_COMP_READING,
            FACE_WORLD_COMP_CHILLING,
            FACE_WORLD_COMP_STRETCHING,
            FACE_WORLD_COMP_STARGAZING,
        };
        static const face_world_companion_state_t k_night_cycle[4] = {
            FACE_WORLD_COMP_STARGAZING,
            FACE_WORLD_COMP_READING,
            FACE_WORLD_COMP_CHILLING,
            FACE_WORLD_COMP_STRETCHING,
        };
        w->companion = is_night ? k_night_cycle[w->state_cycle_idx & 3u]
                                : k_day_cycle[w->state_cycle_idx & 3u];
        w->state_duration_s = (w->companion == FACE_WORLD_COMP_STRETCHING) ? 6.0f : 14.0f;
    }
}

void face_world_draw(const face_world_t *w, uint16_t *fb, int width, int height)
{
    if (w == NULL || fb == NULL || width <= 0 || height <= 0) return;

    sky_palette_t sky;
    compute_sky_palette(w->hour, w->minute, w->room_luma, w->scene, &sky);
    draw_sky(fb, width, height, &sky);

    switch (w->scene) {
    case FACE_WORLD_GARDEN:
        draw_scene_garden(fb, width, height, w->hour, w->minute, w->elapsed_s, &sky);
        break;
    case FACE_WORLD_COSMOS:
        draw_scene_cosmos(fb, width, height, w->elapsed_s, &sky);
        break;
    case FACE_WORLD_BANGKOK:
    default:
        draw_scene_bangkok(fb, width, height, w->hour, w->minute, w->elapsed_s, &sky);
        break;
    }

    draw_companion(fb, width, height, w);
    draw_corner_overlay(fb, width, height, w);
}

int face_world_status_json(const face_world_t *w, char *buf, size_t cap)
{
    if (w == NULL || buf == NULL || cap < 96u) return -1;
    sky_palette_t sky;
    compute_sky_palette(w->hour, w->minute, w->room_luma, w->scene, &sky);
    const int n = snprintf(buf, cap,
                           "{\"active\":%s,\"idle_mode\":\"%s\",\"scene\":\"%s\","
                           "\"companion\":\"%s\",\"hour\":%d,\"minute\":%d,"
                           "\"room_mood\":\"%s\",\"daylight\":%.2f}",
                           w->active ? "true" : "false",
                           w->idle_mode[0] ? w->idle_mode : "sleep",
                           face_world_scene_name(w->scene),
                           face_world_companion_state_name(w->companion),
                           clampi(w->hour, 0, 23),
                           clampi(w->minute, 0, 59),
                           world_room_mood(w->room_luma),
                           (double)sky.daylight);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}
