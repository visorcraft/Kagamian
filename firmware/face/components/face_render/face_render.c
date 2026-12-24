/*
 * face_render: draws a face described by face_params_t into a 16-bit colour buffer.
 * See face_render.h.
 *
 * Coordinates: shapes are described in "face units", where 1 is the face
 * radius, the origin is the centre of the face, x grows to the right and y
 * grows downwards (as on the screen). They are converted to pixels with px().
 *
 * How a frame is drawn, in order of how rarely things change:
 *   - the background is a vertical gradient with an optional warm glow; it is
 *     rebuilt only when the glow changes by a visible step
 *   - the yellow disc is composed into the "plate" together with the
 *     background; the plate is rebuilt only when the disc moves by a pixel
 *   - each frame, the small boxes around the eyes, eyebrows, mouth, blush and
 *     mark are copied back from the plate and the features are drawn in them
 * So a frame in which only the expression changes never touches the rest of
 * the screen. The whole face's rotation (FACE_TILT) is not drawn yet.
 */
#include "face_render.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define SUBSAMPLE 4
#define MAX_POINTS 64
#define MAX_OUTLINE (2 * MAX_POINTS + 24)
#define CAP_POINTS 6
#define GLOW_STEPS 12

typedef struct {
    float x, y;
} point_t;

typedef struct {
    float ymin;
    float ymax;
    float x0;
    float dx_dy;
    signed char dir;
} poly_edge_t;

/* A rectangle in face units. */
typedef struct {
    float x0, y0, x1, y1;
} fbox_t;

enum {
    F_BLUSH_L,
    F_BLUSH_R,
    F_EYE_L,
    F_EYE_R,
    F_BROW_L,
    F_BROW_R,
    F_MOUTH,
    F_MARK,
    F_COUNT
};

struct face_renderer {
    int width, height;
    float radius; /* the face radius in pixels */

    uint16_t *background; /* gradient and glow, no disc */
    int background_step;  /* the glow step the background was built for, or -1 */
    /* How strongly the glow reaches each pixel, as a fraction of 65535. It
     * depends only on where the pixel is, so it is worked out once instead of
     * on every rebuild of the background. */
    uint16_t *falloff;
    uint16_t *plate;      /* background with the disc at its current place */
    int plate_step;
    int plate_cx, plate_cy;

    /* The disc never changes shape, only where it sits. It is drawn once into
     * a sprite and stamped into the plate wherever the face currently is;
     * working it out per pixel on every move was the largest cost of a frame. */
    uint16_t *disc_rgb;
    uint8_t *disc_alpha;
    int disc_w, disc_h;
    int disc_ox, disc_oy; /* offset of the face origin inside the disc sprite */

    face_theme_t theme;

    uint8_t *cov;  /* coverage of the shape being drawn */
    uint8_t *cov2; /* coverage of a shape that cuts or multiplies the first */
    void (*free_fn)(void *);
    int cov_w, cov_h;
    int bx0, by0;           /* symmetrically-clamped coverage buffer origin */
    int ex0, ey0, ex1, ey1; /* full screen-clamped feature restore box (for fill_ellipse_fast) */

    point_t path[MAX_POINTS];
    point_t outline[MAX_OUTLINE];
    point_t mouth[2 * MAX_POINTS]; /* the shape of the mouth, in pixels */
    point_t pts[2 * MAX_POINTS + 8];
    float cross_x[2 * MAX_POINTS + 8];
    signed char cross_dir[2 * MAX_POINTS + 8];
    poly_edge_t poly_edges[MAX_OUTLINE];
    uint16_t active_edges[MAX_OUTLINE];

    float cx, cy;     /* centre of the features, in pixels (not rounded) */
    float tilt_cos;
    float tilt_sin;
    float last_tilt;
    int cx_int, cy_int; /* centre of the disc, in whole pixels */

    int fresh; /* 1 when the pixels were just copied from the plate: nothing to restore */

    /* When several frame buffers take turns being shown, a change of the plate
     * or of the features' boxes must reach every one of them, not just the
     * buffer being drawn at that moment. These count the buffers still to do. */
    int buffer_count;
    int full_copies_left;
    int dirty_plate_left;
    int dirty_x0, dirty_y0, dirty_x1, dirty_y1;
    int region_restores_left;

    int last_mark, last_symbols, last_blush, has_last;
    int force_features; /* skip memcmp early return WITHOUT full-plate copies */
    face_params_t last;

    fr_stats_t stats;
};

/* The time source, when one was given with fr_set_microseconds(). */
static int64_t now_us(void);

/* ---- colours ---- */

#define COL_FACE 0xFFCC4Du   /* the yellow of the face */
#define COL_RIM 0xD98F17u    /* a darker shade for the edge of the face */
#define COL_DARK 0x3B2A1Fu   /* eyes, eyebrows, the line of the mouth */
#define COL_WHITE 0xFFFFFFu
#define COL_BLUSH 0xF2697Cu
#define COL_MOUTH 0x78202Bu  /* inside an open mouth */
#define COL_TONGUE 0xEF7A93u
#define COL_MARK_RED 0xE23636u
#define COL_MARK_BLUE 0x64C7F2u
#define COL_HEART 0xE8414Cu
#define COL_HEART_EDGE 0xB3242Fu
#define COL_STAR 0xFFF6D5u
#define COL_STAR_EDGE 0xD98F17u

static uint16_t pack(uint32_t rgb)
{
    return (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
}

uint32_t fr_unpack_rgb565(uint16_t pixel)
{
    const uint32_t r = ((pixel >> 11) & 31) << 3;
    const uint32_t g = ((pixel >> 5) & 63) << 2;
    const uint32_t b = (pixel & 31) << 3;
    return (r << 16) | (g << 8) | b;
}

static inline uint16_t blend565_swar(uint16_t dst, uint16_t src, int alpha)
{
    if (alpha <= 0) return dst;
    if (alpha >= 255) return src;
    /* Fast 32-bit SWAR RGB565 blend (6-bit alpha 0..64): zero divisions,
     * zero channel bleed (31*64+32 = 2016 < 2048 = bit 11), <= 1 LSB error. */
    const uint32_t a = (uint32_t)((alpha + 2) >> 2);
    const uint32_t inv = 64u - a;
    const uint32_t rb = (((uint32_t)(dst & 0xF81Fu) * inv +
                          (uint32_t)(src & 0xF81Fu) * a + 0x00010020u) >> 6) & 0xF81Fu;
    const uint32_t g  = (((uint32_t)(dst & 0x07E0u) * inv +
                          (uint32_t)(src & 0x07E0u) * a + 0x00000400u) >> 6) & 0x07E0u;
    return (uint16_t)(rb | g);
}

static inline uint16_t blend_pixel(uint16_t pixel, uint32_t rgb, int alpha)
{
    return blend565_swar(pixel, pack(rgb), alpha);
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

static inline void blend_span_const(uint16_t *dst, int count, uint16_t solid, int alpha)
{
    if (count <= 0 || alpha <= 0) return;
    if (alpha >= 255) {
        fill_span_solid(dst, count, solid);
        return;
    }
    const uint32_t a = (uint32_t)((alpha + 2) >> 2);
    const uint32_t inv = 64u - a;
    const uint32_t srb_a = (uint32_t)(solid & 0xF81Fu) * a + 0x00010020u;
    const uint32_t sg_a  = (uint32_t)(solid & 0x07E0u) * a + 0x00000400u;
    for (int i = 0; i < count; i++) {
        const uint16_t d = dst[i];
        const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * inv + srb_a) >> 6) & 0xF81Fu;
        const uint32_t g  = (((uint32_t)(d & 0x07E0u) * inv + sg_a)  >> 6) & 0x07E0u;
        dst[i] = (uint16_t)(rb | g);
    }
}

static uint32_t lerp_rgb(uint32_t a, uint32_t b, float t)
{
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const float ar = (float)((a >> 16) & 255), ag = (float)((a >> 8) & 255), ab = (float)(a & 255);
    const float br = (float)((b >> 16) & 255), bg = (float)((b >> 8) & 255), bb = (float)(b & 255);
    const uint32_t r = (uint32_t)(ar + (br - ar) * t + 0.5f);
    const uint32_t g = (uint32_t)(ag + (bg - ag) * t + 0.5f);
    const uint32_t bl = (uint32_t)(ab + (bb - ab) * t + 0.5f);
    return (r << 16) | (g << 8) | bl;
}

void face_theme_init_default(face_theme_t *theme)
{
    if (theme == NULL) {
        return;
    }
    memset(theme, 0, sizeof(*theme));
    theme->bg_top = 0x10162Bu;
    theme->bg_bottom = 0x23294Au;
    theme->glow_color = 0xFF9A3Cu;
    theme->bg_fx = FACE_BG_GRADIENT;

    theme->head_shape = FACE_HEAD_CIRCLE;
    theme->face_color = COL_FACE;
    theme->rim_color = COL_RIM;
    theme->feature_color = COL_DARK;
    theme->highlight_color = COL_WHITE;
    theme->blush_color = COL_BLUSH;
    theme->mouth_fill_color = COL_MOUTH;
    theme->tongue_color = COL_TONGUE;
    theme->accent_color = 0xFF9A3Cu;
    theme->mark_blue_color = COL_MARK_BLUE;
    theme->mark_red_color = COL_MARK_RED;
    theme->heart_color = COL_HEART;
    theme->heart_edge_color = COL_HEART_EDGE;
    theme->star_color = COL_STAR;
    theme->star_edge_color = COL_STAR_EDGE;

    theme->bubble_bg = 0x121724u;
    theme->bubble_border = 0x6078A0u;
    theme->bubble_fg = 0xF8FAFCu;

    theme->eye_style = FACE_EYE_ROUND;
    theme->mouth_style = FACE_MOUTH_CLASSIC;
    theme->brow_style = FACE_BROW_CLASSIC;

    theme->head_scale = 1.0f;
    theme->eye_spacing = 0.36f;
    theme->eye_y = -0.20f;
    theme->eye_radius = 0.135f;
    theme->brow_y = -0.445f;
    theme->mouth_y = 0.40f;
    theme->mouth_width = 0.25f;
    theme->blush_x = 0.56f;
    theme->blush_y = 0.16f;
}

/* ---- small helpers ---- */

static float clampf(float value, float low, float high)
{
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

static int clampi(int value, int low, int high)
{
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

/* Convert a point from face units to pixels (with head tilt around origin). */
static point_t px(const face_renderer_t *fr, float x, float y)
{
    const float rx = x * fr->tilt_cos - y * fr->tilt_sin;
    const float ry = x * fr->tilt_sin + y * fr->tilt_cos;
    const point_t p = { fr->cx + rx * fr->radius, fr->cy + ry * fr->radius };
    return p;
}

/* ---- shape generators ---- */

/* Points of an ellipse in pixels. Returns the count. */
static int ellipse_px(const face_renderer_t *fr, point_t *out, int n, float cx, float cy, float rx,
                      float ry)
{
    for (int i = 0; i < n; i++) {
        const float angle = (2.0f * 3.14159265f * i) / n;
        out[i] = px(fr, cx + rx * cosf(angle), cy + ry * sinf(angle));
    }
    return n;
}

/* Sample a quadratic curve from p0, pulled by p1, to p2 (face units). */
static void quad(point_t *out, int n, point_t p0, point_t p1, point_t p2)
{
    for (int i = 0; i < n; i++) {
        const float t = (n == 1) ? 0.0f : (float)i / (n - 1);
        const float u = 1.0f - t;
        out[i].x = u * u * p0.x + 2 * u * t * p1.x + t * t * p2.x;
        out[i].y = u * u * p0.y + 2 * u * t * p1.y + t * t * p2.y;
    }
}

/* Sample a cubic curve (face units). */
static void cubic(point_t *out, int n, point_t p0, point_t p1, point_t p2, point_t p3)
{
    for (int i = 0; i < n; i++) {
        const float t = (float)i / (n - 1);
        const float u = 1.0f - t;
        out[i].x = u * u * u * p0.x + 3 * u * u * t * p1.x + 3 * u * t * t * p2.x + t * t * t * p3.x;
        out[i].y = u * u * u * p0.y + 3 * u * u * t * p1.y + 3 * u * t * t * p2.y + t * t * t * p3.y;
    }
}

/* Convert points in face units to pixels, scaled around (ox, oy). */
static void to_pixels(const face_renderer_t *fr, const point_t *src, int n, point_t *dst, float scale,
                      float ox, float oy)
{
    for (int i = 0; i < n; i++) {
        dst[i] = px(fr, ox + src[i].x * scale, oy + src[i].y * scale);
    }
}

/* ---- the outline of a stroked path, in pixels ---- */

static point_t vertex_normal(const point_t *p, int n, int i, int closed)
{
    int a = i - 1, b = i + 1;
    if (closed) {
        a = (a + n) % n;
        b = b % n;
    } else {
        a = (a < 0) ? 0 : a;
        b = (b >= n) ? n - 1 : b;
    }
    const float ax = p[i].x - p[a].x, ay = p[i].y - p[a].y;
    const float bx = p[b].x - p[i].x, by = p[b].y - p[i].y;
    float nx = 0.0f, ny = 0.0f, nax = 0.0f, nay = 1.0f;
    if (ax != 0.0f || ay != 0.0f) {
        const float len = sqrtf(ax * ax + ay * ay);
        nax = -ay / len;
        nay = ax / len;
        nx += nax;
        ny += nay;
    }
    if (bx != 0.0f || by != 0.0f) {
        const float len = sqrtf(bx * bx + by * by);
        nx += -by / len;
        ny += bx / len;
    }
    const float len = sqrtf(nx * nx + ny * ny);
    if (len < 1e-6f) {
        nx = nax;
        ny = nay;
    } else {
        nx /= len;
        ny /= len;
    }
    /* Mitre: keep the outline at the requested width on both sides of a bend. */
    float scale = 1.0f;
    if (ax != 0.0f || ay != 0.0f) {
        scale = 1.0f / fmaxf(0.4f, nx * nax + ny * nay);
        if (scale > 2.5f) {
            scale = 2.5f;
        }
    }
    const point_t normal = { nx * scale, ny * scale };
    return normal;
}

/* Returns the number of points of the outline. */
static int stroke_outline(point_t *out, const point_t *p, int n, int closed, float half_width)
{
    int count = 0;
    for (int i = 0; i < n; i++) {
        const point_t normal = vertex_normal(p, n, i, closed);
        out[count].x = p[i].x + normal.x * half_width;
        out[count].y = p[i].y + normal.y * half_width;
        count++;
    }
    if (!closed) {
        /* Round end cap, around the last point. */
        const point_t normal = vertex_normal(p, n, n - 1, 0);
        float ux = p[n - 1].x - p[n - 2].x, uy = p[n - 1].y - p[n - 2].y;
        const float len = sqrtf(ux * ux + uy * uy);
        ux = (len > 0.0f) ? ux / len : 1.0f;
        uy = (len > 0.0f) ? uy / len : 0.0f;
        for (int k = 1; k <= CAP_POINTS; k++) {
            const float angle = 3.14159265f * (float)k / (CAP_POINTS + 1);
            const float c = cosf(angle), s = sinf(angle);
            out[count].x = p[n - 1].x + half_width * (normal.x * c + ux * s);
            out[count].y = p[n - 1].y + half_width * (normal.y * c + uy * s);
            count++;
        }
    }
    for (int i = n - 1; i >= 0; i--) {
        const point_t normal = vertex_normal(p, n, i, closed);
        out[count].x = p[i].x - normal.x * half_width;
        out[count].y = p[i].y - normal.y * half_width;
        count++;
    }
    if (!closed) {
        /* Round start cap, around the first point, coming back to the first side. */
        const point_t normal = vertex_normal(p, n, 0, 0);
        float ux = p[1].x - p[0].x, uy = p[1].y - p[0].y;
        const float len = sqrtf(ux * ux + uy * uy);
        ux = (len > 0.0f) ? ux / len : 1.0f;
        uy = (len > 0.0f) ? uy / len : 0.0f;
        for (int k = 1; k <= CAP_POINTS; k++) {
            const float angle = 3.14159265f * (float)k / (CAP_POINTS + 1);
            const float c = cosf(angle), s = sinf(angle);
            out[count].x = p[0].x + half_width * (-normal.x * c - ux * s);
            out[count].y = p[0].y + half_width * (-normal.y * c - uy * s);
            count++;
        }
    }
    return count;
}

/* ---- rasterising, inside the current feature box ---- */

static uint8_t *coverage_at(const face_renderer_t *fr, uint8_t *cov, int x, int y)
{
    return cov + (size_t)(y - fr->by0) * fr->cov_w + (x - fr->bx0);
}

static inline void add_cov_byte(uint8_t *cell, int value)
{
    if (value <= 0) return;
    const int combined = (int)(*cell) + value;
    *cell = (uint8_t)((combined > 255) ? 255 : combined);
}

static void add_span(uint8_t *line, int left_limit, int right_limit, float xa, float xb)
{
    if (xb <= xa) {
        return;
    }
    if (xa < left_limit) {
        xa = (float)left_limit;
    }
    if (xb > right_limit) {
        xb = (float)right_limit;
    }
    if (xb <= xa) {
        return;
    }
    /* Positions are turned into 8.8 fixed point first, so that the work per
     * pixel is whole numbers. Interior pixels add exact full-subsample weight
     * (64 for SUBSAMPLE=4) 4 pixels at a time with branchless SWAR saturation. */
    const int start = (int)(xa * 256.0f);
    const int end = (int)(xb * 256.0f);
    const int first = start >> 8;
    const int last = (end + 255) >> 8;
    if (first >= last) {
        return;
    }
    if (first + 1 == last) {
        const int value = ((end - start) * 255 + 128 * SUBSAMPLE) / (256 * SUBSAMPLE);
        add_cov_byte(&line[first], value);
        return;
    }

    int x = first;
    if ((start & 255) != 0) {
        const int right = (first + 1) << 8;
        const int value = ((right - start) * 255 + 128 * SUBSAMPLE) / (256 * SUBSAMPLE);
        add_cov_byte(&line[x], value);
        x++;
    }

    const int full_end = end >> 8;
    /* Interior full-coverage pixels: exact value = (256*255 + 512) / 1024 = 64. */
    while (x < full_end && (((uintptr_t)(line + x) & 3u) != 0u)) {
        const uint8_t c = line[x];
        line[x] = (c >= 192u) ? 255u : (uint8_t)(c + 64u);
        x++;
    }
    while (x + 4 <= full_end) {
        uint32_t w;
        memcpy(&w, line + x, 4);
        /* Branchless saturating +64 per byte: lanes >= 192 (0xC0) clamp to 0xFF. */
        const uint32_t hi = (w & 0x80808080u) & ((w & 0x40404040u) << 1);
        const uint32_t mask = (hi >> 7) * 0xFFu;
        w = (w | mask) + (0x40404040u & ~mask);
        memcpy(line + x, &w, 4);
        x += 4;
    }
    while (x < full_end) {
        const uint8_t c = line[x];
        line[x] = (c >= 192u) ? 255u : (uint8_t)(c + 64u);
        x++;
    }

    if (full_end < last) {
        const int left = full_end << 8;
        const int value = ((end - left) * 255 + 128 * SUBSAMPLE) / (256 * SUBSAMPLE);
        add_cov_byte(&line[full_end], value);
    }
}

/* Accumulate the coverage of a polygon (in pixels) into cov. Only the rows
 * y0..y1-1 and columns x0..x1-1 are touched; the caller has cleared them. */
static void raster_polygon(face_renderer_t *fr, uint8_t *cov, const point_t *pts, int n, int x0, int y0,
                           int x1, int y1)
{
    poly_edge_t *edges = fr->poly_edges;
    int edge_count = 0;
    float poly_ymin = (float)y1;
    float poly_ymax = (float)y0;
    const float y0_f = (float)y0;
    const float y1_f = (float)y1;

    for (int i = 0, j = n - 1; i < n; j = i++) {
        const float ya = pts[j].y, yb = pts[i].y;
        if (ya == yb) {
            continue;
        }
        float ymin, ymax, x_top;
        signed char dir;
        if (yb > ya) {
            ymin = ya; ymax = yb; x_top = pts[j].x; dir = 1;
        } else {
            ymin = yb; ymax = ya; x_top = pts[i].x; dir = -1;
        }
        if (ymax <= y0_f || ymin >= y1_f) {
            continue;
        }
        if (ymin < poly_ymin) poly_ymin = ymin;
        if (ymax > poly_ymax) poly_ymax = ymax;
        if (edge_count < MAX_OUTLINE) {
            edges[edge_count].ymin = ymin;
            edges[edge_count].ymax = ymax;
            edges[edge_count].x0 = x_top;
            edges[edge_count].dx_dy = (pts[i].x - pts[j].x) / (yb - ya);
            edges[edge_count].dir = dir;
            edge_count++;
        }
    }
    if (edge_count == 0) {
        return;
    }

    const int row_start = clampi((int)floorf(poly_ymin), y0, y1);
    const int row_end = clampi((int)ceilf(poly_ymax), row_start, y1);
    uint16_t *active_idx = fr->active_edges;

    for (int row = row_start; row < row_end; row++) {
        const float y_lo = (float)row + 0.5f / SUBSAMPLE;
        const float y_hi = (float)row + ((float)(SUBSAMPLE - 1) + 0.5f) / SUBSAMPLE;
        int act_n = 0;
        for (int e = 0; e < edge_count; e++) {
            if (edges[e].ymin <= y_hi && edges[e].ymax > y_lo) {
                active_idx[act_n++] = (uint16_t)e;
            }
        }
        if (act_n < 2) {
            continue;
        }
        uint8_t *line = coverage_at(fr, cov, 0, row);
        for (int s = 0; s < SUBSAMPLE; s++) {
            const float y = (float)row + ((float)s + 0.5f) / SUBSAMPLE;
            int count = 0;
            for (int k = 0; k < act_n; k++) {
                const poly_edge_t *e = &edges[active_idx[k]];
                if (e->ymin <= y && y < e->ymax) {
                    fr->cross_x[count] = e->x0 + (y - e->ymin) * e->dx_dy;
                    fr->cross_dir[count] = e->dir;
                    count++;
                }
            }
            if (count == 2) {
                float xa = fr->cross_x[0];
                float xb = fr->cross_x[1];
                if (xa > xb) {
                    const float tmp = xa; xa = xb; xb = tmp;
                }
                if (fr->cross_dir[0] + fr->cross_dir[1] == 0) {
                    add_span(line, x0, x1, xa, xb);
                }
                continue;
            }
            if (count < 2) {
                continue;
            }
            /* Sort the crossings from left to right (few of them: insertion sort). */
            for (int a = 1; a < count; a++) {
                const float x = fr->cross_x[a];
                const signed char direction = fr->cross_dir[a];
                int b = a - 1;
                while (b >= 0 && fr->cross_x[b] > x) {
                    fr->cross_x[b + 1] = fr->cross_x[b];
                    fr->cross_dir[b + 1] = fr->cross_dir[b];
                    b--;
                }
                fr->cross_x[b + 1] = x;
                fr->cross_dir[b + 1] = direction;
            }
            /* Fill where the winding number is not zero. */
            int winding = 0;
            float start = 0.0f;
            for (int k = 0; k < count; k++) {
                const int before = winding;
                winding += fr->cross_dir[k];
                if (before == 0) {
                    start = fr->cross_x[k];
                } else if (winding == 0) {
                    add_span(line, x0, x1, start, fr->cross_x[k]);
                }
            }
        }
    }
}

static void clear_box(face_renderer_t *fr, uint8_t *cov, int x0, int y0, int x1, int y1)
{
    for (int y = y0; y < y1; y++) {
        memset(coverage_at(fr, cov, x0, y), 0, (size_t)(x1 - x0));
    }
}

static void blend_box(face_renderer_t *fr, uint16_t *pixels, const uint8_t *cov, int x0, int y0, int x1,
                      int y1, uint32_t rgb, int alpha)
{
    if (alpha <= 0 || x1 <= x0 || y1 <= y0) {
        return;
    }
    const uint16_t solid = pack(rgb);
    const uint32_t srb = (uint32_t)(solid & 0xF81Fu);
    const uint32_t sg  = (uint32_t)(solid & 0x07E0u);
    const int width = x1 - x0;
    long touched = 0;

    if (alpha >= 255) {
        for (int y = y0; y < y1; y++) {
            const uint8_t *source = cov + (size_t)(y - fr->by0) * fr->cov_w + (x0 - fr->bx0);
            uint16_t *target = pixels + (size_t)y * fr->width + x0;
            int x = 0;
            while (x < width) {
                const uint8_t c0 = source[x];
                if (c0 == 0u) {
                    x++;
                    while (x + 4 <= width && (((uintptr_t)(source + x) & 3u) != 0u) && source[x] == 0u) x++;
                    while (x + 4 <= width) {
                        uint32_t w;
                        memcpy(&w, source + x, 4);
                        if (w != 0u) break;
                        x += 4;
                    }
                    while (x < width && source[x] == 0u) x++;
                    continue;
                }
                if (c0 == 255u) {
                    const int start = x;
                    x++;
                    while (x + 4 <= width && (((uintptr_t)(source + x) & 3u) != 0u) && source[x] == 255u) x++;
                    while (x + 4 <= width) {
                        uint32_t w;
                        memcpy(&w, source + x, 4);
                        if (w != 0xFFFFFFFFu) break;
                        x += 4;
                    }
                    while (x < width && source[x] == 255u) x++;
                    const int run = x - start;
                    fill_span_solid(target + start, run, solid);
                    touched += run;
                    continue;
                }
                const uint32_t a6 = (uint32_t)((c0 + 2u) >> 2);
                const uint32_t inv6 = 64u - a6;
                const uint16_t d = target[x];
                const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * inv6 + srb * a6 + 0x00010020u) >> 6) & 0xF81Fu;
                const uint32_t g  = (((uint32_t)(d & 0x07E0u) * inv6 + sg  * a6 + 0x00000400u) >> 6) & 0x07E0u;
                target[x] = (uint16_t)(rb | g);
                touched++;
                x++;
            }
        }
    } else {
        const uint32_t full_a6 = (uint32_t)((alpha + 2) >> 2);
        const uint32_t full_inv6 = 64u - full_a6;
        const uint32_t full_srb_a = srb * full_a6 + 0x00010020u;
        const uint32_t full_sg_a  = sg  * full_a6 + 0x00000400u;

        for (int y = y0; y < y1; y++) {
            const uint8_t *source = cov + (size_t)(y - fr->by0) * fr->cov_w + (x0 - fr->bx0);
            uint16_t *target = pixels + (size_t)y * fr->width + x0;
            int x = 0;
            while (x < width) {
                const uint8_t c0 = source[x];
                if (c0 == 0u) {
                    x++;
                    while (x + 4 <= width && (((uintptr_t)(source + x) & 3u) != 0u) && source[x] == 0u) x++;
                    while (x + 4 <= width) {
                        uint32_t w;
                        memcpy(&w, source + x, 4);
                        if (w != 0u) break;
                        x += 4;
                    }
                    while (x < width && source[x] == 0u) x++;
                    continue;
                }
                if (c0 == 255u) {
                    const int start = x;
                    x++;
                    while (x + 4 <= width && (((uintptr_t)(source + x) & 3u) != 0u) && source[x] == 255u) x++;
                    while (x + 4 <= width) {
                        uint32_t w;
                        memcpy(&w, source + x, 4);
                        if (w != 0xFFFFFFFFu) break;
                        x += 4;
                    }
                    while (x < width && source[x] == 255u) x++;
                    for (int k = start; k < x; k++) {
                        const uint16_t d = target[k];
                        const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * full_inv6 + full_srb_a) >> 6) & 0xF81Fu;
                        const uint32_t g  = (((uint32_t)(d & 0x07E0u) * full_inv6 + full_sg_a)  >> 6) & 0x07E0u;
                        target[k] = (uint16_t)(rb | g);
                    }
                    touched += (x - start);
                    continue;
                }
                const int v = (int)c0 * alpha;
                const int a = (v + 1 + (v >> 8)) >> 8; /* exact v / 255 */
                if (a > 0) {
                    const uint32_t a6 = (uint32_t)((a + 2) >> 2);
                    const uint32_t inv6 = 64u - a6;
                    const uint16_t d = target[x];
                    const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * inv6 + srb * a6 + 0x00010020u) >> 6) & 0xF81Fu;
                    const uint32_t g  = (((uint32_t)(d & 0x07E0u) * inv6 + sg  * a6 + 0x00000400u) >> 6) & 0x07E0u;
                    target[x] = (uint16_t)(rb | g);
                    touched++;
                }
                x++;
            }
        }
    }
    fr->stats.pixels += touched;
}

/* The rectangle of pixels a polygon touches, limited to the current feature box. */
static void box_of(const face_renderer_t *fr, const point_t *pts, int n, int *x0, int *y0, int *x1,
                   int *y1)
{
    float minx = pts[0].x, maxx = pts[0].x, miny = pts[0].y, maxy = pts[0].y;
    for (int i = 1; i < n; i++) {
        minx = fminf(minx, pts[i].x);
        maxx = fmaxf(maxx, pts[i].x);
        miny = fminf(miny, pts[i].y);
        maxy = fmaxf(maxy, pts[i].y);
    }
    *x0 = clampi((int)floorf(minx), fr->bx0, fr->bx0 + fr->cov_w);
    *y0 = clampi((int)floorf(miny), fr->by0, fr->by0 + fr->cov_h);
    *x1 = clampi((int)ceilf(maxx) + 1, *x0, fr->bx0 + fr->cov_w);
    *y1 = clampi((int)ceilf(maxy) + 1, *y0, fr->by0 + fr->cov_h);
}

/* Fill a polygon in pixels with a colour, inside the current feature box. */
static void fill_shape(face_renderer_t *fr, uint16_t *pixels, const point_t *pts, int n, uint32_t rgb,
                       int alpha)
{
    if (n < 3 || alpha <= 0) {
        return;
    }
    int x0, y0, x1, y1;
    box_of(fr, pts, n, &x0, &y0, &x1, &y1);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    clear_box(fr, fr->cov, x0, y0, x1, y1);
    raster_polygon(fr, fr->cov, pts, n, x0, y0, x1, y1);
    blend_box(fr, pixels, fr->cov, x0, y0, x1, y1, rgb, alpha);
}

/* Fill a symbol given in face units around (ox, oy), scaled by "scale". */
static void fill_symbol(face_renderer_t *fr, uint16_t *pixels, const point_t *symbol, int n, float scale,
                        float ox, float oy, uint32_t rgb, int alpha)
{
    to_pixels(fr, symbol, n, fr->pts, scale, ox, oy);
    fill_shape(fr, pixels, fr->pts, n, rgb, alpha);
}

/* Stroke a path given in pixels. "half_width" is in pixels. */
static void stroke_shape(face_renderer_t *fr, uint16_t *pixels, const point_t *path, int n, int closed,
                         float half_width, uint32_t rgb, int alpha)
{
    const int count = stroke_outline(fr->outline, path, n, closed, half_width);
    fill_shape(fr, pixels, fr->outline, count, rgb, alpha);
}

/* Stroke a path given in the units of a symbol: both the path and the line's
 * half-width are in those units, scaled by "scale" around (ox, oy) in face units. */
static void stroke_path(face_renderer_t *fr, uint16_t *pixels, const point_t *path, int n, int closed,
                        float half_width, float scale, float ox, float oy, uint32_t rgb, int alpha)
{
    to_pixels(fr, path, n, fr->pts, scale, ox, oy);
    stroke_shape(fr, pixels, fr->pts, n, closed, half_width * scale * fr->radius, rgb, alpha);
}

/* Keep the coverage of the first buffer only where the second buffer is not. */
static void subtract_coverage(face_renderer_t *fr, int x0, int y0, int x1, int y1)
{
    const int width = x1 - x0;
    for (int y = y0; y < y1; y++) {
        uint8_t *a = coverage_at(fr, fr->cov, x0, y);
        const uint8_t *b = coverage_at(fr, fr->cov2, x0, y);
        int x = 0;
        while (x < width) {
            if (a[x] == 0u || b[x] == 0u) {
                x++;
                continue;
            }
            if (b[x] == 255u) {
                a[x] = 0u;
                x++;
                continue;
            }
            const int v = (int)a[x] * (255 - (int)b[x]);
            a[x] = (uint8_t)((v + 1 + (v >> 8)) >> 8);
            x++;
        }
    }
}

/* Keep the coverage of the first buffer only where the second buffer is. */
static void multiply_coverage(face_renderer_t *fr, int x0, int y0, int x1, int y1)
{
    const int width = x1 - x0;
    for (int y = y0; y < y1; y++) {
        uint8_t *a = coverage_at(fr, fr->cov, x0, y);
        const uint8_t *b = coverage_at(fr, fr->cov2, x0, y);
        int x = 0;
        while (x < width) {
            if (a[x] == 0u || b[x] == 255u) {
                x++;
                continue;
            }
            if (b[x] == 0u) {
                a[x] = 0u;
                x++;
                continue;
            }
            const int v = (int)a[x] * (int)b[x];
            a[x] = (uint8_t)((v + 1 + (v >> 8)) >> 8);
            x++;
        }
    }
}

/* ---- background and plate ---- */

static int glow_step(float glow)
{
    return (int)clampf(roundf(clampf(glow, 0.0f, 1.0f) * GLOW_STEPS), 0.0f, GLOW_STEPS);
}

/* How strongly the glow reaches each pixel, worked out once. */
static void build_falloff(face_renderer_t *fr)
{
    const float cx = fr->width * 0.5f, cy = fr->height * 0.5f;
    const float reach = 1.7f * fr->radius;
    fr->falloff = malloc((size_t)fr->width * fr->height * sizeof(uint16_t));
    if (fr->falloff == NULL) {
        return;
    }
    for (int y = 0; y < fr->height; y++) {
        const float dy = ((float)y - cy) / reach;
        for (int x = 0; x < fr->width; x++) {
            const float dx = ((float)x - cx) / reach;
            const float fall = fmaxf(0.0f, 1.0f - sqrtf(dx * dx + dy * dy));
            fr->falloff[(size_t)y * fr->width + x] = (uint16_t)(fall * fall * 65535.0f + 0.5f);
        }
    }
}

static float sd_rounded_rect(float px, float py, float rx, float ry, float r)
{
    const float qx = fabsf(px) - (rx - r);
    const float qy = fabsf(py) - (ry - r);
    const float ox = (qx > 0.0f) ? qx : 0.0f;
    const float oy = (qy > 0.0f) ? qy : 0.0f;
    const float inside = (qx > qy) ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + ((inside < 0.0f) ? inside : 0.0f) - r;
}

static float sd_segment(float px, float py, float ax, float ay, float bx, float by)
{
    const float pax = px - ax, pay = py - ay;
    const float bax = bx - ax, bay = by - ay;
    const float denom = bax * bax + bay * bay;
    float h = (denom > 1e-8f) ? (pax * bax + pay * bay) / denom : 0.0f;
    h = clampf(h, 0.0f, 1.0f);
    const float dx = pax - bax * h;
    const float dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

static float sd_triangle(float px, float py, float ax, float ay, float bx, float by, float cx, float cy)
{
    const float e0x = bx - ax, e0y = by - ay;
    const float e1x = cx - bx, e1y = cy - by;
    const float e2x = ax - cx, e2y = ay - cy;
    const float v0x = px - ax, v0y = py - ay;
    const float v1x = px - bx, v1y = py - by;
    const float v2x = px - cx, v2y = py - cy;
    const float d0 = sd_segment(px, py, ax, ay, bx, by);
    const float d1 = sd_segment(px, py, bx, by, cx, cy);
    const float d2 = sd_segment(px, py, cx, cy, ax, ay);
    const float d = fminf(fminf(d0, d1), d2);
    const float c0 = e0x * v0y - e0y * v0x;
    const float c1 = e1x * v1y - e1y * v1x;
    const float c2 = e2x * v2y - e2y * v2x;
    if ((c0 >= 0.0f && c1 >= 0.0f && c2 >= 0.0f) ||
        (c0 <= 0.0f && c1 <= 0.0f && c2 <= 0.0f)) {
        return -d;
    }
    return d;
}

static void build_background(face_renderer_t *fr, int step)
{
    const face_theme_t *th = &fr->theme;
    /* Fixed-point integer gradient, glow, scanline, vignette, and grid math. */
    const int32_t strength_q16 = (step * 52429) / GLOW_STEPS; /* 0.8 * 65536 */
    const int32_t top_r = (int32_t)((th->bg_top >> 16) & 255u);
    const int32_t top_g = (int32_t)((th->bg_top >> 8) & 255u);
    const int32_t top_b = (int32_t)(th->bg_top & 255u);
    const int32_t bot_r = (int32_t)((th->bg_bottom >> 16) & 255u);
    const int32_t bot_g = (int32_t)((th->bg_bottom >> 8) & 255u);
    const int32_t bot_b = (int32_t)(th->bg_bottom & 255u);
    const int32_t glw_r = (int32_t)((th->glow_color >> 16) & 255u);
    const int32_t glw_g = (int32_t)((th->glow_color >> 8) & 255u);
    const int32_t glw_b = (int32_t)(th->glow_color & 255u);
    const int32_t acc_r = (int32_t)((th->accent_color >> 16) & 255u);
    const int32_t acc_g = (int32_t)((th->accent_color >> 8) & 255u);
    const int32_t acc_b = (int32_t)(th->accent_color & 255u);
    const int32_t h_den = (fr->height > 1) ? (fr->height - 1) : 1;
    const int32_t half_w = (fr->width > 1) ? (fr->width / 2) : 1;
    const int32_t half_h = (fr->height > 1) ? (fr->height / 2) : 1;
    const int32_t inv_hw_q8 = (half_w > 0) ? (256 / half_w) : 1;
    const int32_t inv_hh_q8 = (half_h > 0) ? (256 / half_h) : 1;
    const int is_scan = (th->bg_fx == FACE_BG_SCANLINES);
    const int is_grid = (th->bg_fx == FACE_BG_GRID);

    for (int y = 0; y < fr->height; y++) {
        const int32_t t_q8 = (y * 256) / h_den;
        const int32_t base_r = top_r + (((bot_r - top_r) * t_q8) >> 8);
        const int32_t base_g = top_g + (((bot_g - top_g) * t_q8) >> 8);
        const int32_t base_b = top_b + (((bot_b - top_b) * t_q8) >> 8);
        const int is_scanline = is_scan && ((y & 3) == 0);
        const int is_grid_h = is_grid && ((y % 44) == 0);
        const int32_t ga_q8 = 33 + ((31 * t_q8) >> 8);
        const int32_t ny_q8 = (y - half_h) * inv_hh_q8;
        const int32_t ny2_q16 = ny_q8 * ny_q8;
        uint16_t *line = fr->background + (size_t)y * (size_t)fr->width;
        const uint16_t *fall = fr->falloff + (size_t)y * (size_t)fr->width;
        for (int x = 0; x < fr->width; x++) {
            int32_t r = base_r, g = base_g, b = base_b;
            const uint32_t fv = fall[x];
            if (fv > 0u && strength_q16 > 0) {
                const int32_t amt_q8 = (int32_t)(((uint64_t)fv * (uint64_t)strength_q16) >> 24);
                if (amt_q8 > 0) {
                    r += ((glw_r - r) * amt_q8) >> 8;
                    g += ((glw_g - g) * amt_q8) >> 8;
                    b += ((glw_b - b) * amt_q8) >> 8;
                }
            }
            if (is_scan) {
                if (is_scanline) {
                    r = (r * 184) >> 8;
                    g = (g * 184) >> 8;
                    b = (b * 184) >> 8;
                }
                const int32_t nx_q8 = (x - half_w) * inv_hw_q8;
                const int32_t d2_q16 = nx_q8 * nx_q8 + ny2_q16;
                int32_t vig_q8 = 256 - ((77 * d2_q16) >> 16);
                if (vig_q8 < 141) vig_q8 = 141;
                if (vig_q8 > 256) vig_q8 = 256;
                r = (r * vig_q8) >> 8;
                g = (g * vig_q8) >> 8;
                b = (b * vig_q8) >> 8;
            } else if (is_grid) {
                if (is_grid_h || ((x % 44) == 0)) {
                    r += ((acc_r - r) * ga_q8) >> 8;
                    g += ((acc_g - g) * ga_q8) >> 8;
                    b += ((acc_b - b) * ga_q8) >> 8;
                }
            }
            const int32_t dither = (int32_t)(((unsigned)(x * 7 + y * 13)) & 15u) - 8;
            r = clampi(r + ((dither * 230) >> 8), 0, 255);
            g = clampi(g + ((dither * 230) >> 8), 0, 255);
            b = clampi(b + ((dither * 230) >> 8), 0, 255);
            line[x] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }

    if (th->bg_fx == FACE_BG_STARS) {
        uint32_t rng = 0xA531C9B7u;
        const int star_count = (fr->width * fr->height) / 5200;
        const int max_stars = (star_count < 30) ? 30 : (star_count > 160 ? 160 : star_count);
        for (int i = 0; i < max_stars; i++) {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            const int sx = (int)(rng % (uint32_t)fr->width);
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            const int sy = (int)(rng % (uint32_t)fr->height);
            const int size = (i % 9 == 0) ? 2 : 1;
            const int bright = 135 + (int)(rng & 0x7Fu);
            const uint32_t sc = (i % 5 == 0) ? th->accent_color
                              : (i % 7 == 0) ? th->highlight_color
                                             : 0xE8F0FFu;
            const int sr = (((int)((sc >> 16) & 255)) * bright) / 255;
            const int sg = (((int)((sc >> 8) & 255)) * bright) / 255;
            const int sb = (((int)(sc & 255)) * bright) / 255;
            const uint32_t col = ((uint32_t)sr << 16) | ((uint32_t)sg << 8) | (uint32_t)sb;
            const uint16_t sp = pack(col);
            for (int dy = 0; dy < size; dy++) {
                const int py = sy + dy;
                if (py < 0 || py >= fr->height) continue;
                for (int dx = 0; dx < size; dx++) {
                    const int px_i = sx + dx;
                    if (px_i < 0 || px_i >= fr->width) continue;
                    fr->background[(size_t)py * fr->width + px_i] = sp;
                }
            }
            if (size == 2) {
                /* Tiny soft cross twinkle */
                if (sx > 0) fr->background[(size_t)sy * fr->width + (sx - 1)] = blend_pixel(fr->background[(size_t)sy * fr->width + (sx - 1)], col, 110);
                if (sx + 2 < fr->width) fr->background[(size_t)sy * fr->width + (sx + 2)] = blend_pixel(fr->background[(size_t)sy * fr->width + (sx + 2)], col, 110);
                if (sy > 0) fr->background[(size_t)(sy - 1) * fr->width + sx] = blend_pixel(fr->background[(size_t)(sy - 1) * fr->width + sx], col, 110);
                if (sy + 2 < fr->height) fr->background[(size_t)(sy + 2) * fr->width + sx] = blend_pixel(fr->background[(size_t)(sy + 2) * fr->width + sx], col, 110);
            }
        }
    }
    fr->background_step = step;
}

/* Draw the head shape once, into a sprite covering a generous box around its
 * centre (including ears, antenna, ear pods, whiskers, nose). */
static void build_disc_sprite(face_renderer_t *fr)
{
    const face_theme_t *th = &fr->theme;
    const int r_int = (int)fr->radius;
    const float radius = fr->radius;
    const int pad_x = (int)(0.20f * radius) + 4;
    const int pad_y = (int)(0.26f * radius) + 4;
    const int ox = r_int + pad_x;
    const int oy = r_int + pad_y;
    const int w = 2 * ox + 1;
    const int h = 2 * oy + 1;

    if (fr->disc_rgb == NULL || fr->disc_alpha == NULL || fr->disc_w != w || fr->disc_h != h) {
        free(fr->disc_rgb);
        free(fr->disc_alpha);
        fr->disc_rgb = malloc((size_t)w * h * sizeof(uint16_t));
        fr->disc_alpha = malloc((size_t)w * h);
        fr->disc_w = w;
        fr->disc_h = h;
        fr->disc_ox = ox;
        fr->disc_oy = oy;
    }
    if (fr->disc_rgb == NULL || fr->disc_alpha == NULL) {
        return;
    }
    if (th->head_shape == FACE_HEAD_NONE) {
        memset(fr->disc_alpha, 0, (size_t)w * h);
        return;
    }

    const float hs = clampf(th->head_scale, 0.65f, 1.15f);
    const float aa = 1.3f / radius; /* ~1.3 px anti-alias feather */
    const uint32_t face_c = th->face_color;
    const uint32_t rim_c = th->rim_color;
    const uint32_t acc_c = th->accent_color;
    const uint32_t blush_c = th->blush_color;
    const uint32_t feat_c = th->feature_color;

    const int is_sym = (th->head_shape != FACE_HEAD_BLOB);
    const int i_limit = is_sym ? (ox + 1) : w;

    for (int j = 0; j < h; j++) {
        const float y = ((float)(j - oy) + 0.5f) / radius;
        const size_t row_off = (size_t)j * (size_t)w;
        for (int i = 0; i < i_limit; i++) {
            const float x = ((float)(i - ox) + 0.5f) / radius;
            uint32_t col = face_c;
            float alpha_f = 0.0f;

            if (th->head_shape == FACE_HEAD_CIRCLE) {
                const float dist = sqrtf(x * x + y * y) / hs;
                if (dist <= 0.84f) {
                    col = face_c;
                    alpha_f = 1.0f;
                } else if (dist < 1.004f) {
                    const float shade = clampf((dist - 0.84f) / 0.12f, 0.0f, 1.0f) * 0.6f;
                    col = lerp_rgb(face_c, rim_c, shade);
                    alpha_f = (dist > 0.996f) ? clampf((1.004f - dist) / 0.008f, 0.0f, 1.0f) : 1.0f;
                }
            } else if (th->head_shape == FACE_HEAD_SQUIRCLE) {
                const float d = sd_rounded_rect(x, y, 1.00f * hs, 0.88f * hs, 0.36f * hs);
                if (d < aa) {
                    alpha_f = clampf((aa - d) / (2.0f * aa), 0.0f, 1.0f);
                    const float shade = clampf((d + 0.13f * hs) / (0.13f * hs), 0.0f, 1.0f) * 0.65f;
                    col = lerp_rgb(face_c, rim_c, shade);
                }
            } else if (th->head_shape == FACE_HEAD_CAT) {
                const float hy = (y - 0.07f * hs) / (0.78f * hs);
                const float hx = x / (0.94f * hs);
                const float d_head = (sqrtf(hx * hx + hy * hy) - 1.0f) * (0.78f * hs);
                const float ax = fabsf(x);
                const float d_ear = sd_triangle(ax, y, 0.25f * hs, -0.45f * hs,
                                                0.82f * hs, -0.22f * hs,
                                                0.68f * hs, -0.96f * hs) - 0.045f * hs;
                const float d = fminf(d_head, d_ear);
                if (d < aa) {
                    alpha_f = clampf((aa - d) / (2.0f * aa), 0.0f, 1.0f);
                    const float shade = clampf((d + 0.10f * hs) / (0.10f * hs), 0.0f, 1.0f) * 0.55f;
                    col = lerp_rgb(face_c, rim_c, shade);
                    if (th->show_ear_inner) {
                        const float d_in = sd_triangle(ax, y, 0.37f * hs, -0.49f * hs,
                                                       0.72f * hs, -0.34f * hs,
                                                       0.63f * hs, -0.80f * hs) - 0.025f * hs;
                        if (d_in < aa) {
                            const float ia = clampf((aa - d_in) / (2.0f * aa), 0.0f, 1.0f);
                            col = lerp_rgb(col, blush_c, ia * 0.85f);
                        }
                    }
                }
                if (th->show_whiskers && alpha_f > 0.0f) {
                    const float dw1 = sd_segment(ax, y, 0.72f * hs, 0.12f * hs, 0.96f * hs, 0.06f * hs);
                    const float dw2 = sd_segment(ax, y, 0.73f * hs, 0.21f * hs, 0.96f * hs, 0.24f * hs);
                    const float dw = fminf(dw1, dw2) - 0.011f * hs;
                    if (dw < aa) {
                        const float wa = clampf((aa - dw) / (2.0f * aa), 0.0f, 1.0f);
                        col = lerp_rgb(col, rim_c, wa * 0.85f);
                    }
                }
                if (th->show_nose && alpha_f > 0.0f) {
                    const float dn = sd_triangle(x, y, -0.055f * hs, 0.11f * hs,
                                                 0.055f * hs, 0.11f * hs,
                                                 0.0f, 0.18f * hs) - 0.018f * hs;
                    if (dn < aa) {
                        const float na = clampf((aa - dn) / (2.0f * aa), 0.0f, 1.0f);
                        col = lerp_rgb(col, blush_c, na * 0.9f);
                    }
                }
            } else if (th->head_shape == FACE_HEAD_ROBOT) {
                const float d_outer = sd_rounded_rect(x, y + 0.03f, 1.04f * hs, 0.82f * hs, 0.22f * hs);
                const float d_inner = sd_rounded_rect(x, y + 0.03f, 0.94f * hs, 0.72f * hs, 0.16f * hs);
                const float d_pod = sd_rounded_rect(fabsf(x) - 1.06f * hs, y + 0.03f,
                                                    0.075f * hs, 0.21f * hs, 0.04f * hs);
                float d = fminf(d_outer, d_pod);
                if (th->show_antenna) {
                    const float d_stem = sd_segment(x, y, 0.0f, -0.78f * hs, 0.0f, -0.94f * hs) - 0.022f * hs;
                    const float d_orb = sqrtf(x * x + (y + 0.97f * hs) * (y + 0.97f * hs)) - 0.068f * hs;
                    const float d_ant = fminf(d_stem, d_orb);
                    if (d_ant < d) {
                        d = d_ant;
                    }
                    if (d < aa) {
                        alpha_f = clampf((aa - d) / (2.0f * aa), 0.0f, 1.0f);
                        if (d_orb < aa) {
                            const float oa = clampf((aa - d_orb) / (2.0f * aa), 0.0f, 1.0f);
                            const float spec = sqrtf((x + 0.022f * hs) * (x + 0.022f * hs) +
                                                     (y + 0.99f * hs) * (y + 0.99f * hs)) / (0.068f * hs);
                            col = lerp_rgb(rim_c, lerp_rgb(acc_c, 0xFFFFFFu, clampf(0.65f - spec, 0.0f, 0.65f)), oa);
                        } else if (d_stem < aa && d_outer >= aa) {
                            col = rim_c;
                        } else if (d_inner < aa) {
                            const float ia = clampf((aa - d_inner) / (2.0f * aa), 0.0f, 1.0f);
                            const float sheen = clampf((-y - 0.25f) * 0.16f, 0.0f, 0.12f);
                            col = lerp_rgb(rim_c, lerp_rgb(face_c, 0xFFFFFFu, sheen), ia);
                        } else {
                            col = rim_c;
                        }
                    }
                } else if (d < aa) {
                    alpha_f = clampf((aa - d) / (2.0f * aa), 0.0f, 1.0f);
                    if (d_inner < aa) {
                        const float ia = clampf((aa - d_inner) / (2.0f * aa), 0.0f, 1.0f);
                        const float sheen = clampf((-y - 0.25f) * 0.16f, 0.0f, 0.12f);
                        col = lerp_rgb(rim_c, lerp_rgb(face_c, 0xFFFFFFu, sheen), ia);
                    } else {
                        col = rim_c;
                    }
                }
                (void)feat_c;
            } else if (th->head_shape == FACE_HEAD_BLOB) {
                const float ex = x / (1.06f * hs);
                const float ey = (y - 0.04f * hs) / (0.86f * hs);
                const float r_len = sqrtf(ex * ex + ey * ey);
                const float inv_r = (r_len > 1e-5f) ? (1.0f / r_len) : 0.0f;
                const float cx_u = ex * inv_r;
                const float sy_u = ey * inv_r;
                /* Algebraic sin(t), cos(2t), sin(3t) — zero atan2f/sinf/cosf calls. */
                const float cos2 = 2.0f * cx_u * cx_u - 1.0f;
                const float sin3 = 3.0f * sy_u - 4.0f * sy_u * sy_u * sy_u;
                const float blob_r = 0.96f + 0.07f * sy_u - 0.03f * cos2 + 0.02f * sin3;
                const float dist = r_len / blob_r;
                if (dist < 1.006f) {
                    alpha_f = (dist > 0.992f) ? clampf((1.006f - dist) / 0.014f, 0.0f, 1.0f) : 1.0f;
                    const float rim = clampf((dist - 0.72f) / 0.28f, 0.0f, 1.0f);
                    col = lerp_rgb(face_c, rim_c, rim * 0.68f);
                    /* Glossy jelly highlight at upper left */
                    const float hx = (x + 0.38f * hs) / (0.28f * hs);
                    const float hy = (y + 0.34f * hs) / (0.14f * hs);
                    const float hd = hx * hx + hy * hy;
                    if (hd < 1.0f) {
                        col = lerp_rgb(col, th->highlight_color, (1.0f - hd) * 0.45f);
                    }
                }
            }

            const uint8_t alpha = (uint8_t)(alpha_f * 255.0f + 0.5f);
            const uint16_t packed = alpha > 0 ? pack(col) : 0;
            fr->disc_rgb[row_off + (size_t)i] = packed;
            fr->disc_alpha[row_off + (size_t)i] = alpha;
            if (is_sym) {
                const int mi = w - 1 - i;
                fr->disc_rgb[row_off + (size_t)mi] = packed;
                fr->disc_alpha[row_off + (size_t)mi] = alpha;
            }
        }
    }
}

static void stamp_disc(face_renderer_t *fr, int cx, int cy)
{
    if (fr->theme.head_shape == FACE_HEAD_NONE) {
        return;
    }
    const int x0 = cx - fr->disc_ox;
    const int y0 = cy - fr->disc_oy;
    const int i_start = (x0 < 0) ? -x0 : 0;
    const int i_end = (x0 + fr->disc_w > fr->width) ? (fr->width - x0) : fr->disc_w;
    if (i_end <= i_start) {
        return;
    }
    const int count = i_end - i_start;
    for (int j = 0; j < fr->disc_h; j++) {
        const int y = y0 + j;
        if (y < 0 || y >= fr->height) {
            continue;
        }
        const uint16_t *source = fr->disc_rgb + (size_t)j * fr->disc_w + i_start;
        const uint8_t *alpha = fr->disc_alpha + (size_t)j * fr->disc_w + i_start;
        uint16_t *target = fr->plate + (size_t)y * fr->width + (x0 + i_start);
        int i = 0;
        while (i < count) {
            const uint8_t a0 = alpha[i];
            if (a0 == 0u) {
                i++;
                while (i + 4 <= count && (((uintptr_t)(alpha + i) & 3u) != 0u) && alpha[i] == 0u) i++;
                while (i + 4 <= count) {
                    uint32_t w;
                    memcpy(&w, alpha + i, 4);
                    if (w != 0u) break;
                    i += 4;
                }
                while (i < count && alpha[i] == 0u) i++;
                continue;
            }
            if (a0 == 255u) {
                const int start = i;
                i++;
                while (i + 4 <= count && (((uintptr_t)(alpha + i) & 3u) != 0u) && alpha[i] == 255u) i++;
                while (i + 4 <= count) {
                    uint32_t w;
                    memcpy(&w, alpha + i, 4);
                    if (w != 0xFFFFFFFFu) break;
                    i += 4;
                }
                while (i < count && alpha[i] == 255u) i++;
                memcpy(target + start, source + start, (size_t)(i - start) * sizeof(uint16_t));
                continue;
            }
            target[i] = blend565_swar(target[i], source[i], (int)a0);
            i++;
        }
    }
}

/* Put the background back where the disc was drawn. */
static void clear_disc_area(face_renderer_t *fr, int cx, int cy)
{
    const int x0 = cx - fr->disc_ox;
    const int y0 = cy - fr->disc_oy;
    for (int j = 0; j < fr->disc_h; j++) {
        const int y = y0 + j;
        if (y < 0 || y >= fr->height) {
            continue;
        }
        const int from = clampi(x0, 0, fr->width);
        const int to = clampi(x0 + fr->disc_w, 0, fr->width);
        if (to <= from) {
            continue;
        }
        memcpy(fr->plate + (size_t)y * fr->width + from,
               fr->background + (size_t)y * fr->width + from,
               (size_t)(to - from) * sizeof(uint16_t));
    }
}

/* Compose the disc into the plate at whole-pixel position (cx, cy). Only what
 * changed is copied: the whole frame when the background itself changed, and
 * otherwise just the place the disc is leaving. */
static void build_plate(face_renderer_t *fr, int cx, int cy)
{
    if (fr->plate_step != fr->background_step) {
        memcpy(fr->plate, fr->background, (size_t)fr->width * fr->height * sizeof(uint16_t));
        fr->plate_step = fr->background_step;
    } else if (fr->plate_cx != cx || fr->plate_cy != cy) {
        clear_disc_area(fr, fr->plate_cx, fr->plate_cy);
    }
    stamp_disc(fr, cx, cy);
    fr->plate_cx = cx;
    fr->plate_cy = cy;
}

/* ---- the parts of the face ---- */

/* Symbols, about two units wide and centred on the origin. */

static int heart_symbol(point_t *out, int n)
{
    static point_t s_heart44[44];
    static int s_heart44_ready;
    if (n == 44) {
        if (!s_heart44_ready) {
            for (int i = 0; i < 44; i++) {
                const float t = 2.0f * 3.14159265f * i / 44.0f;
                const float s = sinf(t);
                s_heart44[i].x = 16.0f * s * s * s / 17.0f;
                s_heart44[i].y = -(13.0f * cosf(t) - 5.0f * cosf(2.0f * t) - 2.0f * cosf(3.0f * t) - cosf(4.0f * t))
                                 / 17.0f - 0.1f;
            }
            s_heart44_ready = 1;
        }
        memcpy(out, s_heart44, sizeof(s_heart44));
        return 44;
    }
    for (int i = 0; i < n; i++) {
        const float t = 2.0f * 3.14159265f * i / n;
        const float s = sinf(t);
        out[i].x = 16.0f * s * s * s / 17.0f;
        out[i].y = -(13.0f * cosf(t) - 5.0f * cosf(2.0f * t) - 2.0f * cosf(3.0f * t) - cosf(4.0f * t))
                   / 17.0f - 0.1f;
    }
    return n;
}

static int star_symbol(point_t *out)
{
    static point_t s_star10[10];
    static int s_star10_ready;
    if (!s_star10_ready) {
        for (int i = 0; i < 10; i++) {
            const float angle = -3.14159265f / 2.0f + 3.14159265f * i / 5.0f;
            const float r = (i % 2 == 0) ? 1.0f : 0.46f;
            s_star10[i].x = r * cosf(angle);
            s_star10[i].y = r * sinf(angle);
        }
        s_star10_ready = 1;
    }
    memcpy(out, s_star10, sizeof(s_star10));
    return 10;
}

/* A drop: pointed at the top, round at the bottom. About 1.8 units tall. */
static int drop_symbol(point_t *out)
{
    static point_t s_drop31[31];
    static int s_drop31_ready;
    if (!s_drop31_ready) {
        int count = 0;
        const point_t tip = { 0.0f, -0.9f };
        const point_t right = { 0.5f, 0.25f }, left = { -0.5f, 0.25f };
        quad(s_drop31, 8, tip, (point_t){ 0.40f, -0.25f }, right);
        count = 8;
        for (int i = 1; i < 16; i++) {
            const float angle = 3.14159265f * i / 16.0f;
            s_drop31[count].x = 0.5f * cosf(angle);
            s_drop31[count].y = 0.25f + 0.5f * sinf(angle);
            count++;
        }
        quad(s_drop31 + count, 8, left, (point_t){ -0.40f, -0.25f }, tip);
        s_drop31_ready = 1;
    }
    memcpy(out, s_drop31, sizeof(s_drop31));
    return 31;
}

/* Fast anti-aliased ellipse span filler for BOTH un-tilted AND tilted frames:
 * 32-bit solid2 writes on opaque interiors, hoisted SWAR on translucent fills,
 * and zero per-pixel sqrtf() on AA edges (row-invariant boundary gradient). */
static void fill_ellipse_fast(face_renderer_t *fr, uint16_t *pixels, float cx, float cy,
                              float rx, float ry, uint32_t rgb, int alpha)
{
    if (alpha <= 0 || rx <= 0.0f || ry <= 0.0f) {
        return;
    }
    const float prx = rx * fr->radius;
    const float pry = ry * fr->radius;
    if (prx < 0.5f || pry < 0.5f) {
        return;
    }
    const float inv_prx = 1.0f / prx;
    const float inv_pry = 1.0f / pry;
    const float inv_prx2 = inv_prx * inv_prx;
    const float inv_pry2 = inv_pry * inv_pry;
    const float min_r = (prx < pry) ? prx : pry;
    const float pad_px = 0.85f;
    const float outer_lim = 1.0f + pad_px / min_r;
    const float inner_lim = 1.0f - pad_px / min_r;
    const float outer_lim2 = outer_lim * outer_lim;
    const float inner_lim2 = (inner_lim > 0.0f) ? inner_lim * inner_lim : -1.0f;
    const uint16_t solid = pack(rgb);
    const float alpha_f = (float)alpha;
    long touched = 0;

    const int clip_x0 = clampi(fr->ex0, 0, fr->width);
    const int clip_y0 = clampi(fr->ey0, 0, fr->height);
    const int clip_x1 = clampi(fr->ex1, clip_x0, fr->width);
    const int clip_y1 = clampi(fr->ey1, clip_y0, fr->height);
    if (clip_x1 <= clip_x0 || clip_y1 <= clip_y0) {
        return;
    }

    if (fabsf(fr->tilt_sin) <= 1e-4f) {
        const float pcx = fr->cx + cx * fr->radius;
        const float pcy = fr->cy + cy * fr->radius;
        const int y0 = clampi((int)floorf(pcy - pry - pad_px), clip_y0, clip_y1);
        const int y1 = clampi((int)ceilf(pcy + pry + pad_px) + 1, y0, clip_y1);

        for (int y = y0; y < y1; y++) {
            const float ny = (((float)y + 0.5f) - pcy) * inv_pry;
            const float ny2 = ny * ny;
            if (ny2 >= outer_lim2) {
                continue;
            }
            const float outer_dx = prx * sqrtf(outer_lim2 - ny2);
            const float inner_dx = (ny2 < inner_lim2) ? prx * sqrtf(inner_lim2 - ny2) : 0.0f;
            const int ox0 = clampi((int)floorf(pcx - outer_dx), clip_x0, clip_x1);
            const int ox1 = clampi((int)ceilf(pcx + outer_dx), ox0, clip_x1);
            const int ix0 = clampi((int)ceilf(pcx - inner_dx), ox0, ox1);
            const int ix1 = clampi((int)floorf(pcx + inner_dx), ix0, ox1);
            /* Row-invariant boundary gradient magnitude: exact at f == 1, <= 1 LSB across AA band. */
            const float nx2_edge = (ny2 < 1.0f) ? (1.0f - ny2) : 0.0f;
            const float row_g = sqrtf(nx2_edge * inv_prx2 + ny2 * inv_pry2);
            const float row_k = (row_g > 1e-6f) ? (0.425f / row_g) : 0.85f;
            const float ny2_m1 = ny2 - 1.0f;
            uint16_t *row = pixels + (size_t)y * (size_t)fr->width;

            float nx = (((float)ox0 + 0.5f) - pcx) * inv_prx;
            for (int x = ox0; x < ix0; x++, nx += inv_prx) {
                const float cov = 0.5f - (nx * nx + ny2_m1) * row_k;
                if (cov > 0.0f) {
                    const float c = (cov >= 1.0f) ? 1.0f : cov;
                    const int a = (int)(c * alpha_f + 0.5f);
                    if (a > 0) {
                        row[x] = (a >= 255) ? solid : blend565_swar(row[x], solid, a);
                        touched++;
                    }
                }
            }
            if (ix1 > ix0) {
                blend_span_const(row + ix0, ix1 - ix0, solid, alpha);
                touched += (ix1 - ix0);
            }
            nx = (((float)ix1 + 0.5f) - pcx) * inv_prx;
            for (int x = ix1; x < ox1; x++, nx += inv_prx) {
                const float cov = 0.5f - (nx * nx + ny2_m1) * row_k;
                if (cov > 0.0f) {
                    const float c = (cov >= 1.0f) ? 1.0f : cov;
                    const int a = (int)(c * alpha_f + 0.5f);
                    if (a > 0) {
                        row[x] = (a >= 255) ? solid : blend565_swar(row[x], solid, a);
                        touched++;
                    }
                }
            }
        }
        fr->stats.pixels += touched;
        return;
    }

    /* Tilted ellipse direct scanline solver:
     * f(dx, dy) = A*dx^2 + 2*B*dx*dy + C*dy^2, det = A*C - B^2 = inv_prx2 * inv_pry2. */
    const point_t ctr = px(fr, cx, cy);
    const float pcx = ctr.x;
    const float pcy = ctr.y;
    const float ct = fr->tilt_cos;
    const float st = fr->tilt_sin;
    const float c2 = ct * ct;
    const float s2 = st * st;
    const float cs = ct * st;
    const float A = c2 * inv_prx2 + s2 * inv_pry2;
    const float B = cs * (inv_prx2 - inv_pry2);
    const float C = s2 * inv_prx2 + c2 * inv_pry2;
    const float inv_A = 1.0f / A;
    const float det = inv_prx2 * inv_pry2;
    const float y_span = sqrtf(c2 * pry * pry + s2 * prx * prx);
    const int y0 = clampi((int)floorf(pcy - outer_lim * y_span), clip_y0, clip_y1);
    const int y1 = clampi((int)ceilf(pcy + outer_lim * y_span) + 1, y0, clip_y1);

    for (int y = y0; y < y1; y++) {
        const float dy = ((float)y + 0.5f) - pcy;
        const float dy2 = dy * dy;
        const float det_dy2 = det * dy2;
        const float disc_out = A * outer_lim2 - det_dy2;
        if (disc_out <= 0.0f) {
            continue;
        }
        const float dx_mid = -(B * inv_A) * dy;
        const float outer_hw = inv_A * sqrtf(disc_out);
        const float disc_in = A * inner_lim2 - det_dy2;
        const float inner_hw = (inner_lim2 > 0.0f && disc_in > 0.0f) ? (inv_A * sqrtf(disc_in)) : 0.0f;
        const int ox0 = clampi((int)floorf(pcx + dx_mid - outer_hw), clip_x0, clip_x1);
        const int ox1 = clampi((int)ceilf(pcx + dx_mid + outer_hw), ox0, clip_x1);
        const int ix0 = clampi((int)ceilf(pcx + dx_mid - inner_hw), ox0, ox1);
        const int ix1 = clampi((int)floorf(pcx + dx_mid + inner_hw), ix0, ox1);

        const float disc1 = A - det_dy2;
        const float hw1 = (disc1 > 0.0f) ? (inv_A * sqrtf(disc1)) : 0.0f;
        const float b_dy = B * dy;
        const float two_b_dy = 2.0f * b_dy;
        const float c_dy2_m1 = C * dy2 - 1.0f;

        const float dx_l = dx_mid - hw1;
        const float glx = A * dx_l + b_dy;
        const float gly = B * dx_l + C * dy;
        const float gl = sqrtf(glx * glx + gly * gly);
        const float kl = (gl > 1e-6f) ? (0.425f / gl) : 0.85f;

        const float dx_r = dx_mid + hw1;
        const float grx = A * dx_r + b_dy;
        const float gry = B * dx_r + C * dy;
        const float gr = sqrtf(grx * grx + gry * gry);
        const float kr = (gr > 1e-6f) ? (0.425f / gr) : 0.85f;

        uint16_t *row = pixels + (size_t)y * (size_t)fr->width;
        for (int x = ox0; x < ix0; x++) {
            const float dx = ((float)x + 0.5f) - pcx;
            const float fm1 = (A * dx + two_b_dy) * dx + c_dy2_m1;
            const float cov = 0.5f - fm1 * kl;
            if (cov > 0.0f) {
                const float c = (cov >= 1.0f) ? 1.0f : cov;
                const int a = (int)(c * alpha_f + 0.5f);
                if (a > 0) {
                    row[x] = (a >= 255) ? solid : blend565_swar(row[x], solid, a);
                    touched++;
                }
            }
        }
        if (ix1 > ix0) {
            blend_span_const(row + ix0, ix1 - ix0, solid, alpha);
            touched += (ix1 - ix0);
        }
        for (int x = ix1; x < ox1; x++) {
            const float dx = ((float)x + 0.5f) - pcx;
            const float fm1 = (A * dx + two_b_dy) * dx + c_dy2_m1;
            const float cov = 0.5f - fm1 * kr;
            if (cov > 0.0f) {
                const float c = (cov >= 1.0f) ? 1.0f : cov;
                const int a = (int)(c * alpha_f + 0.5f);
                if (a > 0) {
                    row[x] = (a >= 255) ? solid : blend565_swar(row[x], solid, a);
                    touched++;
                }
            }
        }
    }
    fr->stats.pixels += touched;
}

static void draw_blush(face_renderer_t *fr, uint16_t *pixels, int side, uint32_t rgb, int alpha)
{
    const float x = side * fr->theme.blush_x;
    const float y = fr->theme.blush_y;
    fill_ellipse_fast(fr, pixels, x, y, 0.135f, 0.08f, rgb, alpha);
    fill_ellipse_fast(fr, pixels, x, y, 0.10f, 0.058f, rgb, alpha);
}

static void fill_rect_face(face_renderer_t *fr, uint16_t *pixels, float x0, float y0, float x1, float y1,
                           uint32_t rgb, int alpha)
{
    fr->pts[0] = px(fr, x0, y0);
    fr->pts[1] = px(fr, x1, y0);
    fr->pts[2] = px(fr, x1, y1);
    fr->pts[3] = px(fr, x0, y1);
    fill_shape(fr, pixels, fr->pts, 4, rgb, alpha);
}

static int rounded_rect_px(const face_renderer_t *fr, point_t *out, float cx, float cy,
                           float hw, float hh, float r)
{
    if (r > hw) r = hw;
    if (r > hh) r = hh;
    const int arc = 5;
    int n = 0;
    const float corners[4][2] = {
        { cx + hw - r, cy - hh + r },
        { cx + hw - r, cy + hh - r },
        { cx - hw + r, cy + hh - r },
        { cx - hw + r, cy - hh + r },
    };
    const float starts[4] = { -1.570796f, 0.0f, 1.570796f, 3.14159265f };
    for (int c = 0; c < 4; c++) {
        for (int k = 0; k < arc; k++) {
            const float a = starts[c] + (1.570796f * k) / (arc - 1);
            out[n++] = px(fr, corners[c][0] + r * cosf(a), corners[c][1] + r * sinf(a));
        }
    }
    return n;
}

/* Single-pass composite of outer rim (fr->cov) and inner fill (fr->cov2)
 * stamped at offset (dst_dx, dst_dy) clipped to [clip_x0..clip_x1, clip_y0..clip_y1).
 * Eliminates double overdraw to PSRAM and shares rasterization across L/R symbol eyes. */
static void blend_symbol_pair(face_renderer_t *fr, uint16_t *pixels,
                              int src_x0, int src_y0, int src_x1, int src_y1,
                              int dst_dx, int dst_dy,
                              int clip_x0, int clip_y0, int clip_x1, int clip_y1,
                              uint32_t edge_rgb, uint32_t inner_rgb)
{
    const int dx0 = clampi(src_x0 + dst_dx, clip_x0, clip_x1);
    const int dy0 = clampi(src_y0 + dst_dy, clip_y0, clip_y1);
    const int dx1 = clampi(src_x1 + dst_dx, dx0, clip_x1);
    const int dy1 = clampi(src_y1 + dst_dy, dy0, clip_y1);
    if (dx1 <= dx0 || dy1 <= dy0) {
        return;
    }

    const uint16_t ecol = pack(edge_rgb);
    const uint16_t icol = pack(inner_rgb);
    const int width = dx1 - dx0;
    const int sx_base = (dx0 - dst_dx) - fr->bx0;
    long touched = 0;

    for (int y = dy0; y < dy1; y++) {
        const size_t cov_off = (size_t)((y - dst_dy) - fr->by0) * (size_t)fr->cov_w + (size_t)sx_base;
        const uint8_t *outer = fr->cov + cov_off;
        const uint8_t *inner = fr->cov2 + cov_off;
        uint16_t *target = pixels + (size_t)y * (size_t)fr->width + dx0;
        int x = 0;
        while (x < width) {
            const uint8_t c_in = inner[x];
            if (c_in == 255u) {
                const int start = x;
                x++;
                while (x + 4 <= width && (((uintptr_t)(inner + x) & 3u) != 0u) && inner[x] == 255u) x++;
                while (x + 4 <= width) {
                    uint32_t w;
                    memcpy(&w, inner + x, 4);
                    if (w != 0xFFFFFFFFu) break;
                    x += 4;
                }
                while (x < width && inner[x] == 255u) x++;
                const int run = x - start;
                fill_span_solid(target + start, run, icol);
                touched += run;
                continue;
            }
            const uint8_t c_out = outer[x];
            if (c_in == 0u && c_out == 0u) {
                x++;
                while (x + 4 <= width) {
                    uint32_t wo, wi;
                    memcpy(&wo, outer + x, 4);
                    memcpy(&wi, inner + x, 4);
                    if ((wo | wi) != 0u) break;
                    x += 4;
                }
                while (x < width && outer[x] == 0u && inner[x] == 0u) x++;
                continue;
            }
            uint16_t dst = target[x];
            if (c_out == 255u) {
                dst = ecol;
            } else if (c_out > 0u) {
                dst = blend565_swar(dst, ecol, (int)c_out);
            }
            if (c_in > 0u) {
                dst = blend565_swar(dst, icol, (int)c_in);
            }
            target[x] = dst;
            touched++;
            x++;
        }
    }
    fr->stats.pixels += touched;
}

static void draw_eye(face_renderer_t *fr, uint16_t *pixels, const face_params_t *face, int side,
                     int symbols);

static void draw_symbol_eyes(face_renderer_t *fr, uint16_t *pixels, const face_params_t *face,
                             const int box_l[4], const int box_r[4])
{
    const face_theme_t *th = &fr->theme;
    const float scale = clampf(face->v[FACE_EYE_SCALE], 0.5f, 1.5f);
    const float look_x = clampf(face->v[FACE_LOOK_X], -1.0f, 1.0f);
    const float look_y = clampf(face->v[FACE_LOOK_Y], -1.0f, 1.0f);
    const float ex_l = -th->eye_spacing + look_x * 0.06f;
    const float ex_r =  th->eye_spacing + look_x * 0.06f;
    const float ey = th->eye_y + look_y * 0.05f;
    const float r = th->eye_radius * scale;
    const int hearts = (int)face->v[FACE_MARK] == FACE_MARK_HEARTS;

    int n;
    float outer_scale, inner_scale;
    uint32_t edge_col, inner_col;
    if (hearts) {
        n = heart_symbol(fr->path, 44);
        outer_scale = r * 1.72f;
        inner_scale = r * 1.6f;
        edge_col = th->heart_edge_color;
        inner_col = th->heart_color;
    } else {
        n = star_symbol(fr->path);
        const float turn = look_x * 0.35f;
        const float ct = cosf(turn), st = sinf(turn);
        for (int i = 0; i < n; i++) {
            const float x = fr->path[i].x, y = fr->path[i].y;
            fr->path[i].x = x * ct - y * st;
            fr->path[i].y = x * st + y * ct;
        }
        outer_scale = r * 1.72f;
        inner_scale = r * 1.55f;
        edge_col = th->star_edge_color;
        inner_col = th->star_color;
    }

    fr->bx0 = box_l[0];
    fr->by0 = box_l[1];
    fr->ex0 = box_l[0];
    fr->ey0 = box_l[1];
    fr->ex1 = box_l[2];
    fr->ey1 = box_l[3];
    to_pixels(fr, fr->path, n, fr->pts, outer_scale, ex_l, ey);

    /* L2: If left eye clips against box_l, screen edge, or coverage buffer,
     * fall back to independent per-eye rasterization so clipped left coverage
     * is never stamped onto a fully visible right eye. */
    float minx = fr->pts[0].x, maxx = fr->pts[0].x;
    float miny = fr->pts[0].y, maxy = fr->pts[0].y;
    for (int i = 1; i < n; i++) {
        if (fr->pts[i].x < minx) minx = fr->pts[i].x;
        if (fr->pts[i].x > maxx) maxx = fr->pts[i].x;
        if (fr->pts[i].y < miny) miny = fr->pts[i].y;
        if (fr->pts[i].y > maxy) maxy = fr->pts[i].y;
    }
    const int raw_x0 = (int)floorf(minx);
    const int raw_y0 = (int)floorf(miny);
    const int raw_x1 = (int)ceilf(maxx) + 1;
    const int raw_y1 = (int)ceilf(maxy) + 1;
    if (raw_x0 < box_l[0] || raw_y0 < box_l[1] ||
        raw_x1 > box_l[2] || raw_y1 > box_l[3] ||
        raw_x0 < 0 || raw_y0 < 0 ||
        raw_x1 > fr->width || raw_y1 > fr->height ||
        (raw_x1 - raw_x0) > fr->cov_w || (raw_y1 - raw_y0) > fr->cov_h) {
        fr->bx0 = box_l[0];
        fr->by0 = box_l[1];
        fr->ex0 = box_l[0];
        fr->ey0 = box_l[1];
        fr->ex1 = box_l[2];
        fr->ey1 = box_l[3];
        draw_eye(fr, pixels, face, -1, 1);
        fr->bx0 = box_r[0];
        fr->by0 = box_r[1];
        fr->ex0 = box_r[0];
        fr->ey0 = box_r[1];
        fr->ex1 = box_r[2];
        fr->ey1 = box_r[3];
        draw_eye(fr, pixels, face, 1, 1);
        return;
    }

    int x0, y0, x1, y1;
    box_of(fr, fr->pts, n, &x0, &y0, &x1, &y1);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    clear_box(fr, fr->cov, x0, y0, x1, y1);
    raster_polygon(fr, fr->cov, fr->pts, n, x0, y0, x1, y1);

    to_pixels(fr, fr->path, n, fr->pts, inner_scale, ex_l, ey);
    clear_box(fr, fr->cov2, x0, y0, x1, y1);
    raster_polygon(fr, fr->cov2, fr->pts, n, x0, y0, x1, y1);

    /* Stamp left eye (exact) and right eye (translated copy) in a single pass each. */
    blend_symbol_pair(fr, pixels, x0, y0, x1, y1, 0, 0,
                      box_l[0], box_l[1], box_l[2], box_l[3], edge_col, inner_col);
    const point_t pl = px(fr, ex_l, ey);
    const point_t pr = px(fr, ex_r, ey);
    const int dx = (int)roundf(pr.x - pl.x);
    const int dy = (int)roundf(pr.y - pl.y);
    blend_symbol_pair(fr, pixels, x0, y0, x1, y1, dx, dy,
                      box_r[0], box_r[1], box_r[2], box_r[3], edge_col, inner_col);
}

static void draw_eye(face_renderer_t *fr, uint16_t *pixels, const face_params_t *face, int side,
                     int symbols)
{
    const face_theme_t *th = &fr->theme;
    const float open = face->v[side < 0 ? FACE_EYE_OPEN_L : FACE_EYE_OPEN_R];
    const float squint = clampf(face->v[FACE_EYE_SQUINT], 0.0f, 1.0f);
    const float scale = clampf(face->v[FACE_EYE_SCALE], 0.5f, 1.5f);
    const float look_x = clampf(face->v[FACE_LOOK_X], -1.0f, 1.0f);
    const float look_y = clampf(face->v[FACE_LOOK_Y], -1.0f, 1.0f);
    const float glen = sqrtf(look_x * look_x + look_y * look_y);
    const float gx = (glen > 1.0f) ? (look_x / glen) : look_x;
    const float gy = (glen > 1.0f) ? (look_y / glen) : look_y;
    const float ex = side * th->eye_spacing + look_x * (symbols ? 0.06f : 0.105f);
    const float ey = th->eye_y + look_y * (symbols ? 0.05f : 0.085f);
    const float r = th->eye_radius * scale;

    if (symbols) {
        const int hearts = (int)face->v[FACE_MARK] == FACE_MARK_HEARTS;
        if (hearts) {
            const int n = heart_symbol(fr->path, 44);
            fill_symbol(fr, pixels, fr->path, n, r * 1.72f, ex, ey, th->heart_edge_color, 255);
            fill_symbol(fr, pixels, fr->path, n, r * 1.6f, ex, ey, th->heart_color, 255);
        } else {
            const int n = star_symbol(fr->path);
            /* The star turns a little as the eyes "look", so it seems alive. */
            const float turn = look_x * 0.35f;
            for (int i = 0; i < n; i++) {
                const float x = fr->path[i].x, y = fr->path[i].y;
                fr->path[i].x = x * cosf(turn) - y * sinf(turn);
                fr->path[i].y = x * sinf(turn) + y * cosf(turn);
            }
            fill_symbol(fr, pixels, fr->path, n, r * 1.72f, ex, ey, th->star_edge_color, 255);
            fill_symbol(fr, pixels, fr->path, n, r * 1.55f, ex, ey, th->star_color, 255);
        }
        return;
    }

    const float open_amount = clampf(open, 0.03f, 1.0f);

    if (th->eye_style == FACE_EYE_LED) {
        if (squint > 0.45f) {
            /* Happy upward glowing arc visor eye */
            const point_t p0 = { ex - r * 1.05f, ey + r * 0.30f };
            const point_t p1 = { ex, ey - r * 0.72f };
            const point_t p2 = { ex + r * 1.05f, ey + r * 0.30f };
            quad(fr->path, 14, p0, p1, p2);
            if (th->feature_glow) {
                stroke_path(fr, pixels, fr->path, 14, 0, r * 0.42f, 1.0f, 0.0f, 0.0f, th->accent_color, 65);
            }
            stroke_path(fr, pixels, fr->path, 14, 0, r * 0.24f, 1.0f, 0.0f, 0.0f, th->feature_color, 255);
            return;
        }
        const float hw = r * 0.88f;
        const float hh = r * (0.14f + 0.96f * open_amount);
        const float cr = fminf(hw, hh) * 0.55f;
        if (th->feature_glow) {
            const int gn = rounded_rect_px(fr, fr->pts, ex, ey, hw * 1.24f, hh * 1.22f, cr * 1.22f);
            fill_shape(fr, pixels, fr->pts, gn, th->accent_color, 68);
        }
        const int n = rounded_rect_px(fr, fr->pts, ex, ey, hw, hh, cr);
        fill_shape(fr, pixels, fr->pts, n, th->feature_color, 255);
        if (open_amount > 0.30f) {
            const int sn = rounded_rect_px(fr, fr->pts,
                                           ex - hw * 0.24f + gx * hw * 0.22f,
                                           ey - hh * 0.30f + gy * hh * 0.18f,
                                           hw * 0.26f, hh * 0.16f, hw * 0.10f);
            fill_shape(fr, pixels, fr->pts, sn, th->highlight_color, 175);
        }
        return;
    }

    if (th->eye_style == FACE_EYE_PIXEL) {
        const float px_u = r * 0.34f;
        if (squint > 0.45f) {
            /* Cute ^ pixel chevron */
            fill_rect_face(fr, pixels, ex - 2.5f * px_u, ey + 0.2f * px_u, ex - 1.5f * px_u, ey + 1.2f * px_u, th->feature_color, 255);
            fill_rect_face(fr, pixels, ex - 1.5f * px_u, ey - 0.8f * px_u, ex - 0.5f * px_u, ey + 0.2f * px_u, th->feature_color, 255);
            fill_rect_face(fr, pixels, ex - 0.5f * px_u, ey - 1.8f * px_u, ex + 0.5f * px_u, ey - 0.8f * px_u, th->feature_color, 255);
            fill_rect_face(fr, pixels, ex + 0.5f * px_u, ey - 0.8f * px_u, ex + 1.5f * px_u, ey + 0.2f * px_u, th->feature_color, 255);
            fill_rect_face(fr, pixels, ex + 1.5f * px_u, ey + 0.2f * px_u, ex + 2.5f * px_u, ey + 1.2f * px_u, th->feature_color, 255);
            return;
        }
        const float hw = 2.0f * px_u;
        const float hh = fmaxf(0.45f * px_u, 2.3f * px_u * open_amount);
        if (th->feature_glow) {
            fill_rect_face(fr, pixels, ex - hw - 0.4f * px_u, ey - hh - 0.4f * px_u,
                           ex + hw + 0.4f * px_u, ey + hh + 0.4f * px_u, th->accent_color, 60);
        }
        fill_rect_face(fr, pixels, ex - hw, ey - hh, ex + hw, ey + hh, th->feature_color, 255);
        if (open_amount > 0.35f) {
            const float sx = clampf(ex - hw + 0.4f * px_u + gx * 0.85f * px_u,
                                    ex - hw + 0.15f * px_u, ex + hw - 1.1f * px_u);
            const float sy = clampf(ey - hh + 0.4f * px_u + gy * 0.85f * px_u,
                                    ey - hh + 0.15f * px_u, ey + hh - 1.1f * px_u);
            fill_rect_face(fr, pixels, sx, sy, sx + 0.95f * px_u, sy + 0.95f * px_u,
                           th->highlight_color, 235);
        }
        return;
    }

    if (th->eye_style == FACE_EYE_ANIME) {
        const float ry = r * (0.14f + 1.06f * open_amount);
        const float rx = r * 0.94f;
        if (squint <= 0.02f) {
            fill_ellipse_fast(fr, pixels, ex, ey, rx, ry, th->feature_color, 255);
        } else {
            const int n = ellipse_px(fr, fr->pts, 36, ex, ey, rx, ry);
            int x0, y0, x1, y1;
            box_of(fr, fr->pts, n, &x0, &y0, &x1, &y1);
            if (x1 <= x0 || y1 <= y0) return;
            clear_box(fr, fr->cov, x0, y0, x1, y1);
            raster_polygon(fr, fr->cov, fr->pts, n, x0, y0, x1, y1);
            if (squint > 0.02f) {
                const float lid_y = ey + 0.80f - 0.22f * squint;
                const int m = ellipse_px(fr, fr->pts, 36, ex, lid_y, 0.60f, 0.60f);
                clear_box(fr, fr->cov2, x0, y0, x1, y1);
                raster_polygon(fr, fr->cov2, fr->pts, m, x0, y0, x1, y1);
                subtract_coverage(fr, x0, y0, x1, y1);
            }
            blend_box(fr, pixels, fr->cov, x0, y0, x1, y1, th->feature_color, 255);
        }
        if (open_amount > 0.25f && squint < 0.55f) {
            /* Glowing colored iris + deep inner pupil that actively track gaze. */
            fill_ellipse_fast(fr, pixels,
                              ex + gx * rx * 0.30f, ey + ry * 0.10f + gy * ry * 0.26f,
                              rx * 0.62f, ry * 0.54f, th->accent_color, 215);
            fill_ellipse_fast(fr, pixels,
                              ex + gx * rx * 0.38f, ey + ry * 0.06f + gy * ry * 0.32f,
                              rx * 0.34f, ry * 0.34f, th->feature_color, 255);
            /* Main upper-left sparkle + tiny lower-right sparkle shifting with gaze */
            fill_ellipse_fast(fr, pixels,
                              ex - rx * 0.24f + gx * rx * 0.22f,
                              ey - ry * 0.28f + gy * ry * 0.20f,
                              rx * 0.30f, ry * 0.26f, th->highlight_color, 250);
            fill_ellipse_fast(fr, pixels,
                              ex + rx * 0.28f + gx * rx * 0.20f,
                              ey + ry * 0.24f + gy * ry * 0.18f,
                              rx * 0.13f, ry * 0.11f, th->highlight_color, 220);
        }
        /* Thick upper lash line — fade out cleanly when squinting so no wing tips peek out. */
        if (squint < 0.35f) {
            const int lash_a = (int)(255.0f * clampf((0.35f - squint) / 0.25f, 0.0f, 1.0f));
            const point_t l0 = { ex - rx * 1.00f, ey - ry * 0.18f };
            const point_t l1 = { ex, ey - ry * 1.15f };
            const point_t l2 = { ex + rx * 1.00f, ey - ry * 0.18f };
            quad(fr->path, 8, l0, l1, l2);
            stroke_path(fr, pixels, fr->path, 8, 0, 0.022f, 1.0f, 0.0f, 0.0f, th->feature_color, lash_a);
        }
        return;
    }

    if (th->eye_style == FACE_EYE_CAT) {
        const float ry = r * (0.10f + 0.90f * open_amount);
        const float rx = r * 1.04f;
        if (squint <= 0.02f) {
            fill_ellipse_fast(fr, pixels, ex, ey, rx, ry, th->feature_color, 255);
        } else {
            const int n = ellipse_px(fr, fr->pts, 36, ex, ey, rx, ry);
            int x0, y0, x1, y1;
            box_of(fr, fr->pts, n, &x0, &y0, &x1, &y1);
            if (x1 <= x0 || y1 <= y0) return;
            clear_box(fr, fr->cov, x0, y0, x1, y1);
            raster_polygon(fr, fr->cov, fr->pts, n, x0, y0, x1, y1);
            if (squint > 0.02f) {
                const float lid_y = ey + 0.80f - 0.22f * squint;
                const int m = ellipse_px(fr, fr->pts, 36, ex, lid_y, 0.60f, 0.60f);
                clear_box(fr, fr->cov2, x0, y0, x1, y1);
                raster_polygon(fr, fr->cov2, fr->pts, m, x0, y0, x1, y1);
                subtract_coverage(fr, x0, y0, x1, y1);
            }
            blend_box(fr, pixels, fr->cov, x0, y0, x1, y1, th->feature_color, 255);
        }
        if (open_amount > 0.22f && squint < 0.50f) {
            /* Bright inner glint & colored iris ring tracking gaze strongly */
            fill_ellipse_fast(fr, pixels,
                              ex + gx * rx * 0.22f, ey + gy * ry * 0.18f,
                              rx * 0.72f, ry * 0.74f, th->accent_color, 170);
            fill_ellipse_fast(fr, pixels,
                              ex + gx * rx * 0.40f, ey + gy * ry * 0.26f,
                              rx * 0.30f, ry * 0.68f, th->feature_color, 255);
            fill_ellipse_fast(fr, pixels,
                              ex - rx * 0.30f + gx * rx * 0.18f,
                              ey - ry * 0.36f + gy * ry * 0.16f,
                              rx * 0.26f, ry * 0.22f, th->highlight_color, 245);
        }
        return;
    }

    /* Default: FACE_EYE_ROUND */
    const float ry = r * (0.10f + 0.90f * open_amount);
    if (squint <= 0.02f) {
        fill_ellipse_fast(fr, pixels, ex, ey, r, ry, th->feature_color, 255);
    } else {
        const int n = ellipse_px(fr, fr->pts, 36, ex, ey, r, ry);
        int x0, y0, x1, y1;
        box_of(fr, fr->pts, n, &x0, &y0, &x1, &y1);
        if (x1 <= x0 || y1 <= y0) {
            return;
        }
        clear_box(fr, fr->cov, x0, y0, x1, y1);
        raster_polygon(fr, fr->cov, fr->pts, n, x0, y0, x1, y1);
        if (squint > 0.02f) {
            const float lid_y = ey + 0.80f - 0.22f * squint;
            const int m = ellipse_px(fr, fr->pts, 36, ex, lid_y, 0.60f, 0.60f);
            clear_box(fr, fr->cov2, x0, y0, x1, y1);
            raster_polygon(fr, fr->cov2, fr->pts, m, x0, y0, x1, y1);
            subtract_coverage(fr, x0, y0, x1, y1);
        }
        blend_box(fr, pixels, fr->cov, x0, y0, x1, y1, th->feature_color, 255);
    }

    /* A small light in the upper left of the eye, shifting toward the gaze. */
    if (open_amount > 0.18f && squint < 0.5f) {
        const float hr = r * 0.28f * (0.2f + 0.8f * open_amount);
        fill_ellipse_fast(fr, pixels,
                          ex - r * 0.28f + gx * r * 0.22f,
                          ey - ry * 0.36f + gy * ry * 0.20f,
                          hr, hr * (0.3f + 0.7f * open_amount), th->highlight_color, 235);
    }
}

static void draw_brow(face_renderer_t *fr, uint16_t *pixels, const face_params_t *face, int side)
{
    const face_theme_t *th = &fr->theme;
    if (th->brow_style == FACE_BROW_NONE) {
        return;
    }
    const float lift = clampf(face->v[side < 0 ? FACE_BROW_LIFT_L : FACE_BROW_LIFT_R], -1.0f, 1.0f);
    const float tilt = clampf(face->v[side < 0 ? FACE_BROW_TILT_L : FACE_BROW_TILT_R], -1.0f, 1.0f);
    const float ex = side * th->eye_spacing + face->v[FACE_LOOK_X] * 0.045f;
    const float base_y = th->brow_y - lift * 0.045f + face->v[FACE_LOOK_Y] * 0.025f;
    const point_t inner = { ex - side * 0.125f, base_y - tilt * 0.055f };
    const point_t outer = { ex + side * 0.125f, base_y + tilt * 0.02f };
    const point_t pull = { ex, base_y - (th->brow_style == FACE_BROW_THICK ? 0.030f : 0.055f) };
    quad(fr->path, 14, inner, pull, outer);
    const float hw = (th->brow_style == FACE_BROW_THICK) ? 0.036f : 0.024f;
    stroke_path(fr, pixels, fr->path, 14, 0, hw, 1.0f, 0.0f, 0.0f, th->feature_color, 255);
}

static void draw_mouth(face_renderer_t *fr, uint16_t *pixels, const face_params_t *face)
{
    const face_theme_t *th = &fr->theme;
    const float smile = clampf(face->v[FACE_MOUTH_SMILE], -1.0f, 1.0f);
    const float open = clampf(face->v[FACE_MOUTH_OPEN], 0.0f, 1.0f);
    const float wide = clampf(face->v[FACE_MOUTH_WIDE], -1.0f, 1.0f);
    const float half_width = clampf(th->mouth_width * (1.0f + 0.45f * wide) + 0.05f * smile, 0.07f, 0.42f);
    const float corner_y = th->mouth_y - smile * 0.12f;

    if (th->mouth_style == FACE_MOUTH_CAT) {
        if (open > 0.25f) {
            const float rx = clampf(half_width * 0.55f, 0.06f, 0.20f);
            const float ry = clampf(0.05f + open * 0.20f, 0.06f, 0.24f);
            const int n = ellipse_px(fr, fr->pts, 36, 0.0f, th->mouth_y + 0.03f, rx, ry);
            fill_shape(fr, pixels, fr->pts, n, th->mouth_fill_color, 255);
            const int tn = ellipse_px(fr, fr->pts, 24, 0.0f, th->mouth_y + 0.03f + ry * 0.55f,
                                      rx * 0.65f, ry * 0.35f);
            fill_shape(fr, pixels, fr->pts, tn, th->tongue_color, 255);
            stroke_shape(fr, pixels, fr->pts, n, 1, 0.016f * fr->radius, th->feature_color, 255);
            return;
        }
        /* Cute double-arch :3 cat mouth */
        const float drop = clampf(0.02f + smile * 0.11f, -0.09f, 0.14f);
        const float hw = clampf(half_width * 0.85f, 0.10f, 0.28f);
        const float my = th->mouth_y - 0.02f;
        quad(fr->path, 12, (point_t){ -hw, my - smile * 0.04f }, (point_t){ -hw * 0.5f, my + drop }, (point_t){ 0.0f, my });
        stroke_path(fr, pixels, fr->path, 12, 0, 0.022f, 1.0f, 0.0f, 0.0f, th->feature_color, 255);
        quad(fr->path, 12, (point_t){ 0.0f, my }, (point_t){ hw * 0.5f, my + drop }, (point_t){ hw, my - smile * 0.04f });
        stroke_path(fr, pixels, fr->path, 12, 0, 0.022f, 1.0f, 0.0f, 0.0f, th->feature_color, 255);
        return;
    }

    if (th->mouth_style == FACE_MOUTH_WAVE) {
        const float w_len = clampf(half_width * 1.15f, 0.14f, 0.42f);
        const float amp = 0.025f + open * 0.14f;
        const int steps = 25;
        for (int i = 0; i < steps; i++) {
            const float u = -1.0f + 2.0f * (float)i / (float)(steps - 1);
            const float env = 1.0f - u * u * 0.85f;
            fr->path[i].x = u * w_len;
            fr->path[i].y = th->mouth_y + smile * (0.09f * (1.0f - u * u) - 0.04f)
                            + sinf(u * 3.14159265f * 3.0f) * amp * env;
        }
        if (th->feature_glow) {
            stroke_path(fr, pixels, fr->path, steps, 0, 0.036f, 1.0f, 0.0f, 0.0f, th->accent_color, 72);
        }
        stroke_path(fr, pixels, fr->path, steps, 0, 0.020f, 1.0f, 0.0f, 0.0f, th->feature_color, 255);
        return;
    }

    if (th->mouth_style == FACE_MOUTH_PIXEL) {
        const float px_u = 0.052f;
        const int segs = 7;
        for (int i = -segs / 2; i <= segs / 2; i++) {
            const float u = (float)i / (float)(segs / 2);
            const float curve = (1.0f - u * u) * smile * 0.10f;
            const float cx_p = (float)i * px_u * 1.2f;
            const float cy_p = th->mouth_y + curve;
            const float hh = px_u * (0.48f + open * 1.35f * (1.0f - 0.35f * u * u));
            if (th->feature_glow) {
                fill_rect_face(fr, pixels, cx_p - px_u * 0.65f, cy_p - hh - 0.015f,
                               cx_p + px_u * 0.65f, cy_p + hh + 0.015f, th->accent_color, 55);
            }
            fill_rect_face(fr, pixels, cx_p - px_u * 0.48f, cy_p - hh,
                           cx_p + px_u * 0.48f, cy_p + hh, th->feature_color, 255);
        }
        return;
    }

    if (th->mouth_style == FACE_MOUTH_MINIMAL) {
        if (open > 0.25f) {
            const float rx = clampf(0.055f + 0.06f * wide, 0.045f, 0.15f);
            const float ry = clampf(0.045f + open * 0.14f, 0.045f, 0.18f);
            const int n = ellipse_px(fr, fr->pts, 28, 0.0f, th->mouth_y, rx, ry);
            fill_shape(fr, pixels, fr->pts, n, th->feature_color, 255);
            return;
        }
        const float hw = clampf(half_width * 0.72f, 0.07f, 0.26f);
        quad(fr->path, 14, (point_t){ -hw, th->mouth_y - smile * 0.05f },
             (point_t){ 0.0f, th->mouth_y + smile * 0.10f },
             (point_t){ hw, th->mouth_y - smile * 0.05f });
        if (th->feature_glow) {
            stroke_path(fr, pixels, fr->path, 14, 0, 0.036f, 1.0f, 0.0f, 0.0f, th->accent_color, 70);
        }
        stroke_path(fr, pixels, fr->path, 14, 0, 0.020f, 1.0f, 0.0f, 0.0f, th->feature_color, 255);
        return;
    }

    /* Default: FACE_MOUTH_CLASSIC */
    const float upper_bulge = 0.26f * smile * (1.0f - 0.45f * open);
    const float lower_bulge = upper_bulge + 0.018f + open * 0.40f;
    const int steps = 20;

    point_t *shape = fr->pts;
    for (int i = 0; i < steps; i++) {
        const float t = -1.0f + 2.0f * i / (steps - 1);
        const float curve = 1.0f - t * t;
        shape[i].x = t * half_width;
        shape[i].y = corner_y + upper_bulge * curve;
    }
    const int count = 2 * steps;
    for (int i = 0; i < steps; i++) {
        const float t = 1.0f - 2.0f * i / (steps - 1);
        const float curve = 1.0f - t * t;
        shape[steps + i].x = t * half_width;
        shape[steps + i].y = corner_y + lower_bulge * curve;
    }
    to_pixels(fr, shape, count, fr->mouth, 1.0f, 0.0f, 0.0f);
    const point_t *mouth = fr->mouth;

    const float gap = lower_bulge - upper_bulge;
    const float openness = clampf((gap - 0.030f) / 0.040f, 0.0f, 1.0f);
    if (openness < 1.0f) {
        stroke_shape(fr, pixels, mouth, steps, 0, 0.022f * fr->radius, th->feature_color,
                     (int)(255.0f * (1.0f - openness)));
    }
    if (openness > 0.0f) {
        const int alpha = (int)(255.0f * openness);
        fill_shape(fr, pixels, mouth, count, th->mouth_fill_color, alpha);
        if (open > 0.22f) {
            const int n = ellipse_px(fr, fr->pts, 36, 0.0f, corner_y + lower_bulge * 0.92f,
                                     half_width * 0.62f, 0.085f * open);
            int x0, y0, x1, y1;
            box_of(fr, fr->pts, n, &x0, &y0, &x1, &y1);
            if (x1 > x0 && y1 > y0) {
                clear_box(fr, fr->cov, x0, y0, x1, y1);
                raster_polygon(fr, fr->cov, fr->pts, n, x0, y0, x1, y1);
                clear_box(fr, fr->cov2, x0, y0, x1, y1);
                raster_polygon(fr, fr->cov2, mouth, count, x0, y0, x1, y1);
                multiply_coverage(fr, x0, y0, x1, y1);
                blend_box(fr, pixels, fr->cov, x0, y0, x1, y1, th->tongue_color, alpha);
            }
        }
        stroke_shape(fr, pixels, mouth, count, 1, 0.016f * fr->radius, th->feature_color, alpha);
    }
}

static fbox_t mark_box(int mark)
{
    switch (mark) {
    case FACE_MARK_SWEAT:
        return (fbox_t){ 0.55f, -0.87f, 0.73f, -0.62f };
    case FACE_MARK_TEAR:
        return (fbox_t){ -0.51f, -0.09f, -0.35f, 0.15f };
    case FACE_MARK_ANGER:
        return (fbox_t){ -0.88f, -0.98f, -0.32f, -0.42f };
    case FACE_MARK_QUESTION:
        return (fbox_t){ 0.42f, -0.92f, 0.72f, -0.36f };
    case FACE_MARK_ZZZ:
        return (fbox_t){ 0.45f, -0.63f, 0.76f, -0.18f };
    default:
        return (fbox_t){ 0.0f, 0.0f, 0.0f, 0.0f };
    }
}

static void draw_mark(face_renderer_t *fr, uint16_t *pixels, const face_params_t *face)
{
    const int mark = (int)face->v[FACE_MARK];
    const float strength = clampf(face->v[FACE_MARK_ALPHA], 0.0f, 1.0f);
    if (mark == FACE_MARK_NONE || strength < 0.02f) {
        return;
    }
    const int alpha = (int)(strength * 255.0f);
    switch (mark) {
    case FACE_MARK_SWEAT: {
        const int n = drop_symbol(fr->path);
        fill_symbol(fr, pixels, fr->path, n, 0.12f, 0.64f, -0.74f, fr->theme.mark_blue_color, alpha);
        break;
    }
    case FACE_MARK_TEAR: {
        const int n = drop_symbol(fr->path);
        fill_symbol(fr, pixels, fr->path, n, 0.11f, -0.43f, 0.03f, fr->theme.mark_blue_color, alpha);
        break;
    }
    case FACE_MARK_ANGER: {
        /* Four short strokes that burst outwards in the four diagonal directions. */
        for (int k = 0; k < 4; k++) {
            const float angle = 0.785398f + 1.570796f * k;
            fr->path[0].x = 0.12f * cosf(angle - 0.42f), fr->path[0].y = 0.12f * sinf(angle - 0.42f);
            fr->path[1].x = 0.21f * cosf(angle), fr->path[1].y = 0.21f * sinf(angle);
            fr->path[2].x = 0.12f * cosf(angle + 0.42f), fr->path[2].y = 0.12f * sinf(angle + 0.42f);
            quad(fr->pts, 6, fr->path[0], fr->path[1], fr->path[2]);
            stroke_path(fr, pixels, fr->pts, 6, 0, 0.030f, 1.0f, -0.60f, -0.70f, fr->theme.mark_red_color, alpha);
        }
        break;
    }
    case FACE_MARK_QUESTION: {
        /* A hook that curls over at the top, a short stem, and a dot. */
        const point_t start = { -0.30f, -0.55f };
        const point_t over_left = { -0.28f, -1.05f }, over_right = { 0.36f, -1.05f };
        const point_t top_end = { 0.32f, -0.55f };
        const point_t hook_1 = { 0.32f, -0.22f }, hook_2 = { 0.12f, -0.14f };
        const point_t stem_top = { 0.03f, -0.02f };
        const point_t stem_end = { 0.03f, 0.16f };
        cubic(fr->path, 14, start, over_left, over_right, top_end);
        cubic(fr->path + 13, 10, top_end, hook_1, hook_2, stem_top);
        fr->path[22] = stem_end;
        stroke_path(fr, pixels, fr->path, 23, 0, 0.095f, 0.26f, 0.56f, -0.60f, fr->theme.feature_color, alpha);
        const int n = ellipse_px(fr, fr->pts, 20, 0.56f + 0.26f * 0.03f, -0.60f + 0.26f * 0.60f,
                                 0.26f * 0.115f, 0.26f * 0.115f);
        fill_shape(fr, pixels, fr->pts, n, fr->theme.feature_color, alpha);
        break;
    }
    case FACE_MARK_ZZZ: {
        static const float places[3][3] = {
            { 0.55f, -0.30f, 0.15f },
            { 0.66f, -0.44f, 0.11f },
            { 0.67f, -0.55f, 0.08f },
        };
        for (int k = 0; k < 3; k++) {
            fr->path[0].x = -0.5f, fr->path[0].y = -0.5f;
            fr->path[1].x = 0.5f, fr->path[1].y = -0.5f;
            fr->path[2].x = -0.5f, fr->path[2].y = 0.5f;
            fr->path[3].x = 0.5f, fr->path[3].y = 0.5f;
            stroke_path(fr, pixels, fr->path, 4, 0, 0.10f, places[k][2], places[k][0],
                        places[k][1], fr->theme.feature_color, alpha);
        }
        break;
    }
    default:
        break;
    }
}

/* ---- feature boxes and the frame ---- */

/* The full screen-clamped rectangle a feature may use (accounts for head tilt)
 * plus a symmetrically-centered sub-box bounded by the coverage buffer (R2-M3). */
static void pixel_box(const face_renderer_t *fr, const fbox_t *box,
                      int restore_out[4], int cov_out[4])
{
    const point_t c0 = px(fr, box->x0, box->y0);
    const point_t c1 = px(fr, box->x1, box->y0);
    const point_t c2 = px(fr, box->x1, box->y1);
    const point_t c3 = px(fr, box->x0, box->y1);
    const float minx = fminf(fminf(c0.x, c1.x), fminf(c2.x, c3.x));
    const float maxx = fmaxf(fmaxf(c0.x, c1.x), fmaxf(c2.x, c3.x));
    const float miny = fminf(fminf(c0.y, c1.y), fminf(c2.y, c3.y));
    const float maxy = fmaxf(fmaxf(c0.y, c1.y), fmaxf(c2.y, c3.y));
    const int rx0 = clampi((int)floorf(minx), 0, fr->width);
    const int ry0 = clampi((int)floorf(miny), 0, fr->height);
    const int rx1 = clampi((int)ceilf(maxx) + 1, rx0, fr->width);
    const int ry1 = clampi((int)ceilf(maxy) + 1, ry0, fr->height);
    restore_out[0] = rx0;
    restore_out[1] = ry0;
    restore_out[2] = rx1;
    restore_out[3] = ry1;

    int cx0 = rx0, cy0 = ry0, cx1 = rx1, cy1 = ry1;
    if (cx1 - cx0 > fr->cov_w) {
        const int mid_x = (cx0 + cx1) / 2;
        cx0 = clampi(mid_x - fr->cov_w / 2, rx0, rx1 - fr->cov_w);
        cx1 = cx0 + fr->cov_w;
    }
    if (cy1 - cy0 > fr->cov_h) {
        const int mid_y = (cy0 + cy1) / 2;
        cy0 = clampi(mid_y - fr->cov_h / 2, ry0, ry1 - fr->cov_h);
        cy1 = cy0 + fr->cov_h;
    }
    cov_out[0] = cx0;
    cov_out[1] = cy0;
    cov_out[2] = cx1;
    cov_out[3] = cy1;
}

static void select_box(face_renderer_t *fr, const int restore_box[4], const int cov_box[4])
{
    fr->bx0 = cov_box[0];
    fr->by0 = cov_box[1];
    fr->ex0 = restore_box[0];
    fr->ey0 = restore_box[1];
    fr->ex1 = restore_box[2];
    fr->ey1 = restore_box[3];
}

static void restore(face_renderer_t *fr, uint16_t *pixels, int x0, int y0, int x1, int y1)
{
    for (int y = y0; y < y1; y++) {
        memcpy(pixels + (size_t)y * fr->width + x0, fr->plate + (size_t)y * fr->width + x0,
               (size_t)(x1 - x0) * sizeof(uint16_t));
    }
}

static void draw_face(face_renderer_t *fr, uint16_t *pixels, const face_params_t *face)
{
    fr->stats.pixels = 0;
    fr->stats.changed = 1;

    const int mark = (int)face->v[FACE_MARK];
    const float mark_alpha = face->v[FACE_MARK_ALPHA];
    const int symbols = (mark == FACE_MARK_HEARTS || mark == FACE_MARK_STARS) && mark_alpha > 0.5f;
    const int blush_on = face->v[FACE_BLUSH] > 0.02f;
    /* A feature whose shape of box changes leaves something behind outside
     * its new box, so in that case the whole face area is put back first. */
    const float tilt = clampf(face->v[FACE_TILT], -0.22f, 0.22f);
    const int layout_changed = fr->has_last &&
                               (mark != fr->last_mark || symbols != fr->last_symbols ||
                                blush_on != fr->last_blush ||
                                fabsf(tilt - fr->last_tilt) > 0.004f);
    if (layout_changed) {
        fr->region_restores_left = fr->buffer_count;
    }

    const face_theme_t *th = &fr->theme;
    fbox_t boxes[F_COUNT];
    for (int side = -1; side <= 1; side += 2) {
        /* The eye's box is fixed in size and place, whatever the eyes do, so
         * that the frame buffers can alternate without leaving anything behind. */
        const float glow_pad = th->feature_glow ? 0.08f : 0.015f;
        const float half = (symbols ? th->eye_radius * 1.5f * 1.72f + 0.07f
                                    : th->eye_radius * 1.58f + 0.115f) + glow_pad;
        boxes[side < 0 ? F_EYE_L : F_EYE_R] =
            (fbox_t){ side * th->eye_spacing - half, th->eye_y - half,
                      side * th->eye_spacing + half, th->eye_y + half };
        boxes[side < 0 ? F_BROW_L : F_BROW_R] =
            (fbox_t){ side * th->eye_spacing - 0.22f, th->brow_y - 0.20f,
                      side * th->eye_spacing + 0.22f, th->brow_y + 0.19f };
        boxes[side < 0 ? F_BLUSH_L : F_BLUSH_R] =
            (fbox_t){ side * th->blush_x - 0.145f, th->blush_y - 0.09f,
                      side * th->blush_x + 0.145f, th->blush_y + 0.09f };
    }
    const float mouth_pad_x = clampf(th->mouth_width * 1.85f + 0.05f, 0.45f, 0.56f);
    boxes[F_MOUTH] = (fbox_t){ -mouth_pad_x, th->mouth_y - 0.43f, mouth_pad_x, th->mouth_y + 0.49f };
    boxes[F_MARK] = mark_box(mark);

    int px[F_COUNT][4];
    int cov_px[F_COUNT][4];
    for (int i = 0; i < F_COUNT; i++) {
        pixel_box(fr, &boxes[i], px[i], cov_px[i]);
    }

    /* 1. Put back what an earlier frame drew. */
    const int64_t restore_started = now_us();
    if (fr->fresh) {
        fr->fresh = 0;
        /* This buffer is complete now; it still counts as one of the buffers to treat. */
        if (fr->region_restores_left > 0) {
            fr->region_restores_left--;
        }
    } else if (fr->region_restores_left > 0) {
        restore(fr, pixels, clampi(fr->plate_cx - fr->disc_ox - 2, 0, fr->width),
                clampi(fr->plate_cy - fr->disc_oy - 2, 0, fr->height),
                clampi(fr->plate_cx + fr->disc_ox + 3, 0, fr->width),
                clampi(fr->plate_cy + fr->disc_oy + 3, 0, fr->height));
        fr->region_restores_left--;
    } else {
        for (int i = 0; i < F_COUNT; i++) {
            if ((i == F_BLUSH_L || i == F_BLUSH_R) && !blush_on && !fr->last_blush) {
                continue;
            }
            if (i == F_MARK && mark == FACE_MARK_NONE && fr->last_mark == FACE_MARK_NONE) {
                continue;
            }
            restore(fr, pixels, px[i][0], px[i][1], px[i][2], px[i][3]);
        }
    }

    /* 2. Draw each feature inside its own box. */
    const int64_t drawing_started = now_us();
    fr->stats.restore_us = drawing_started - restore_started;
    if (blush_on) {
        const int alpha = (int)(clampf(face->v[FACE_BLUSH], 0.0f, 1.0f) * 170.0f);
        select_box(fr, px[F_BLUSH_L], cov_px[F_BLUSH_L]);
        draw_blush(fr, pixels, -1, th->blush_color, alpha / 2);
        select_box(fr, px[F_BLUSH_R], cov_px[F_BLUSH_R]);
        draw_blush(fr, pixels, 1, th->blush_color, alpha / 2);
    }
    const int64_t eyes_started = now_us();
    fr->stats.part_us[0] = eyes_started - drawing_started;
    if (symbols) {
        draw_symbol_eyes(fr, pixels, face, cov_px[F_EYE_L], cov_px[F_EYE_R]);
    } else {
        for (int side = -1; side <= 1; side += 2) {
            const int eye = side < 0 ? F_EYE_L : F_EYE_R;
            select_box(fr, px[eye], cov_px[eye]);
            draw_eye(fr, pixels, face, side, 0);
        }
    }
    const int64_t brows_started = now_us();
    fr->stats.part_us[1] = brows_started - eyes_started;
    for (int side = -1; side <= 1; side += 2) {
        const int brow = side < 0 ? F_BROW_L : F_BROW_R;
        select_box(fr, px[brow], cov_px[brow]);
        draw_brow(fr, pixels, face, side);
    }
    const int64_t mouth_started = now_us();
    fr->stats.part_us[2] = mouth_started - brows_started;
    select_box(fr, px[F_MOUTH], cov_px[F_MOUTH]);
    draw_mouth(fr, pixels, face);
    const int64_t mark_started = now_us();
    fr->stats.part_us[3] = mark_started - mouth_started;
    if (mark != FACE_MARK_NONE && mark_alpha >= 0.02f) {
        select_box(fr, px[F_MARK], cov_px[F_MARK]);
        draw_mark(fr, pixels, face);
    }
    const int64_t drawing_done = now_us();
    fr->stats.part_us[4] = drawing_done - mark_started;
    fr->stats.draw_us = drawing_done - drawing_started;

    fr->last_mark = mark;
    fr->last_symbols = symbols;
    fr->last_blush = blush_on;
    fr->last_tilt = tilt;
}

/* ---- public ---- */

static void *(*s_allocate)(size_t) = malloc;
static void (*s_release)(void *) = free;
static int64_t (*s_microseconds)(void);

static int64_t now_us(void)
{
    return (s_microseconds != NULL) ? s_microseconds() : 0;
}

void fr_set_microseconds(int64_t (*microseconds)(void))
{
    s_microseconds = microseconds;
}

void fr_set_allocator(void *(*allocate)(size_t bytes), void (*release)(void *memory))
{
    s_allocate = (allocate != NULL) ? allocate : malloc;
    s_release = (release != NULL) ? release : free;
}

face_renderer_t *fr_create(int width, int height)
{
    if (width < 16 || height < 16) {
        return NULL;
    }
    face_renderer_t *fr = calloc(1, sizeof(*fr));
    if (fr == NULL) {
        return NULL;
    }
    fr->width = width;
    fr->height = height;
    fr->ex1 = width;
    fr->ey1 = height;
    fr->radius = 0.45f * (float)((width < height) ? width : height);
    face_theme_init_default(&fr->theme);
    /* Largest feature box: wide wave/classic mouth or glowing eye box, plus margin. */
    fr->cov_w = (int)(1.22f * fr->radius) + 12;
    fr->cov_h = (int)(1.04f * fr->radius) + 12;
    fr->background = malloc((size_t)width * height * sizeof(uint16_t));
    fr->plate = malloc((size_t)width * height * sizeof(uint16_t));
    fr->free_fn = s_release;
    fr->cov = s_allocate((size_t)fr->cov_w * fr->cov_h);
    fr->cov2 = s_allocate((size_t)fr->cov_w * fr->cov_h);
    if (fr->background == NULL || fr->plate == NULL || fr->cov == NULL || fr->cov2 == NULL) {
        fr_destroy(fr);
        return NULL;
    }
    fr->background_step = -1;
    fr->plate_step = -1;
    fr->buffer_count = 1;
    fr->tilt_cos = 1.0f;
    fr->tilt_sin = 0.0f;
    build_disc_sprite(fr);
    build_falloff(fr);
    if (fr->disc_rgb == NULL || fr->disc_alpha == NULL || fr->falloff == NULL) {
        fr_destroy(fr);
        return NULL;
    }
    return fr;
}

void fr_destroy(face_renderer_t *renderer)
{
    if (renderer == NULL) {
        return;
    }
    free(renderer->background);
    free(renderer->plate);
    free(renderer->disc_rgb);
    free(renderer->disc_alpha);
    free(renderer->falloff);
    void (*rel)(void *) = (renderer->free_fn != NULL) ? renderer->free_fn : s_release;
    rel(renderer->cov);
    rel(renderer->cov2);
    free(renderer);
}

/* Make the plate show the right glow and the disc at the right place.
 * Returns 2 if background changed (needs full copy), 1 if only disc moved
 * (needs dirty-box copy), or 0 if unchanged. */
static int update_plate(face_renderer_t *fr, const face_params_t *face)
{
    const int64_t background_started = now_us();
    const int step = glow_step(face->v[FACE_GLOW]);
    int background_changed = 0;
    if (step != fr->background_step) {
        build_background(fr, step);
        fr->plate_step = -1;
        background_changed = 1;
    }
    fr->stats.background_us = now_us() - background_started;

    const int64_t disc_started = now_us();
    const int cx = (int)roundf(fr->width * 0.5f + face->v[FACE_OFFSET_X] * fr->radius);
    const int cy = (int)roundf(fr->height * 0.5f + face->v[FACE_OFFSET_Y] * fr->radius);
    const int old_cx = fr->plate_cx;
    const int old_cy = fr->plate_cy;
    int disc_changed = 0;
    if (fr->plate_step != step || old_cx != cx || old_cy != cy) {
        build_plate(fr, cx, cy);
        disc_changed = 1;
    }
    fr->stats.disc_us = now_us() - disc_started;
    if (background_changed) {
        return 2;
    }
    if (disc_changed) {
        const int x0 = clampi((old_cx < cx ? old_cx : cx) - fr->disc_ox - 2, 0, fr->width);
        const int y0 = clampi((old_cy < cy ? old_cy : cy) - fr->disc_oy - 2, 0, fr->height);
        const int x1 = clampi((old_cx > cx ? old_cx : cx) + fr->disc_ox + 3, x0, fr->width);
        const int y1 = clampi((old_cy > cy ? old_cy : cy) + fr->disc_oy + 3, y0, fr->height);
        if (fr->dirty_plate_left > 0) {
            if (x0 < fr->dirty_x0) fr->dirty_x0 = x0;
            if (y0 < fr->dirty_y0) fr->dirty_y0 = y0;
            if (x1 > fr->dirty_x1) fr->dirty_x1 = x1;
            if (y1 > fr->dirty_y1) fr->dirty_y1 = y1;
        } else {
            fr->dirty_x0 = x0;
            fr->dirty_y0 = y0;
            fr->dirty_x1 = x1;
            fr->dirty_y1 = y1;
        }
        return 1;
    }
    return 0;
}

static void place_features(face_renderer_t *fr, const face_params_t *face)
{
    fr->cx = fr->width * 0.5f + face->v[FACE_OFFSET_X] * fr->radius;
    fr->cy = fr->height * 0.5f + face->v[FACE_OFFSET_Y] * fr->radius;
    const float tilt = clampf(face->v[FACE_TILT], -0.22f, 0.22f);
    fr->tilt_cos = cosf(tilt);
    fr->tilt_sin = sinf(tilt);
}

void fr_draw_full(face_renderer_t *fr, const face_params_t *face, uint16_t *pixels)
{
    memset(&fr->stats, 0, sizeof(fr->stats));
    const int64_t plate_started = now_us();
    update_plate(fr, face);
    memcpy(pixels, fr->plate, (size_t)fr->width * fr->height * sizeof(uint16_t));
    fr->stats.full_frame_copied = true;
    fr->stats.plate_us = now_us() - plate_started;
    place_features(fr, face);
    fr->fresh = 1;
    draw_face(fr, pixels, face);
    fr->last = *face;
    fr->has_last = 1;
}

void fr_set_theme(face_renderer_t *renderer, const face_theme_t *theme)
{
    if (renderer == NULL) {
        return;
    }
    if (theme == NULL) {
        face_theme_init_default(&renderer->theme);
    } else {
        renderer->theme = *theme;
    }
    renderer->theme.head_scale = clampf(renderer->theme.head_scale, 0.65f, 1.15f);
    renderer->theme.eye_spacing = clampf(renderer->theme.eye_spacing, 0.22f, 0.52f);
    renderer->theme.eye_y = clampf(renderer->theme.eye_y, -0.45f, 0.05f);
    renderer->theme.eye_radius = clampf(renderer->theme.eye_radius, 0.07f, 0.22f);
    renderer->theme.brow_y = clampf(renderer->theme.brow_y, -0.68f, -0.20f);
    renderer->theme.mouth_y = clampf(renderer->theme.mouth_y, 0.10f, 0.60f);
    renderer->theme.mouth_width = clampf(renderer->theme.mouth_width, 0.12f, 0.40f);
    renderer->theme.blush_x = clampf(renderer->theme.blush_x, 0.25f, 0.78f);
    renderer->theme.blush_y = clampf(renderer->theme.blush_y, -0.10f, 0.42f);
    build_disc_sprite(renderer);
    renderer->background_step = -1;
    renderer->plate_step = -1;
    renderer->full_copies_left = renderer->buffer_count;
    renderer->dirty_plate_left = 0;
    renderer->region_restores_left = renderer->buffer_count;
    renderer->force_features = 1;
}

void fr_draw_update(face_renderer_t *fr, const face_params_t *face, uint16_t *pixels)
{
    memset(&fr->stats, 0, sizeof(fr->stats));
    if (fr->has_last && !fr->force_features &&
        fr->full_copies_left == 0 && fr->dirty_plate_left == 0 &&
        fr->region_restores_left == 0 &&
        memcmp(&fr->last, face, sizeof(*face)) == 0) {
        return;
    }
    fr->force_features = 0;
    if (!fr->has_last) {
        fr->full_copies_left = fr->buffer_count;
    }
    const int64_t plate_started = now_us();
    const int plate_changed = update_plate(fr, face);
    fr->stats.plate_us = now_us() - plate_started;
    if (plate_changed == 2) {
        fr->full_copies_left = fr->buffer_count;
        fr->dirty_plate_left = 0;
    } else if (plate_changed == 1) {
        fr->dirty_plate_left = fr->buffer_count;
    }
    place_features(fr, face);
    if (fr->full_copies_left > 0) {
        /* The background changed: copy the whole plate to each buffer in turn. */
        memcpy(pixels, fr->plate, (size_t)fr->width * fr->height * sizeof(uint16_t));
        fr->fresh = 1;
        fr->full_copies_left--;
        fr->stats.full_frame_copied = true;
    } else if (fr->dirty_plate_left > 0) {
        /* Only the head shifted: copy only the union bounding box of old/new disc,
         * and let draw_face() restore any feature boxes (including outside marks). */
        restore(fr, pixels, fr->dirty_x0, fr->dirty_y0, fr->dirty_x1, fr->dirty_y1);
        fr->dirty_plate_left--;
    }
    /* Copying the plate to the buffer counts as plate work. */
    fr->stats.plate_us = now_us() - plate_started;
    draw_face(fr, pixels, face);
    fr->last = *face;
    fr->has_last = 1;
}

void fr_set_buffer_count(face_renderer_t *renderer, int count)
{
    renderer->buffer_count = (count < 1) ? 1 : count;
    renderer->full_copies_left = 0;
    renderer->dirty_plate_left = 0;
    renderer->region_restores_left = 0;
}

fr_stats_t fr_get_stats(const face_renderer_t *renderer)
{
    return renderer->stats;
}

void fr_restore_rect(face_renderer_t *renderer, uint16_t *pixels, int x0, int y0, int x1, int y1)
{
    if (renderer == NULL || pixels == NULL || renderer->plate == NULL) {
        return;
    }
    x0 = clampi(x0, 0, renderer->width);
    y0 = clampi(y0, 0, renderer->height);
    x1 = clampi(x1, x0, renderer->width);
    y1 = clampi(y1, y0, renderer->height);
    if (x1 > x0 && y1 > y0) {
        restore(renderer, pixels, x0, y0, x1, y1);
    }
}

void fr_force_redraw(face_renderer_t *renderer)
{
    if (renderer == NULL) {
        return;
    }
    renderer->force_features = 1;
}
