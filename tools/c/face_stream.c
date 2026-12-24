/*
 * face_stream.c — Pure-C11 live inbound display streamer for Kagamian (:83/ws/display).
 *
 * Parity replacement for tools/face_stream.py on top of tools/c/kag_*.{h,c}.
 * Streams baseline 4:2:0 JPEG frames over binary WebSocket using the 12-byte
 * little-endian VCSD header:
 *   magic("VCSD") | version(1) | flags(u8) | seq(u16 LE) | jpeg_len(u32 LE) + JPEG
 *
 * Modes:
 *   --demo        Native C RGB24 animated gradient + orbiting accent + bars + HUD
 *   --image PATH  Local or HTTP(S) image / animated GIF (libjpeg or ffmpeg pipe)
 *   --video PATH  Live fork/execvp ffmpeg MJPEG pipe (zero shell injection)
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_client.h"
#include "kag_fs.h"
#include "kag_json.h"
#include "kag_media.h"
#include "kag_net.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STREAM_FULL_W     1024
#define STREAM_FULL_H     600
#define STREAM_PIP_W      656
#define STREAM_PIP_H      540
#define STREAM_MAX_IMG_FRAMES 256

typedef enum {
    MODE_NONE = 0,
    MODE_DEMO,
    MODE_IMAGE,
    MODE_VIDEO
} stream_mode_t;

typedef struct {
    char          host[256];
    uint16_t      port;
    uint16_t      http_port;
    char          token[256];
    stream_mode_t mode;
    char          source[1024];
    bool          pip;
    int           width;
    int           height;
    char          caption[256];
    bool          dismiss_on_touch;
    double        fps;
    double        seconds;
    bool          seconds_set;
    int           max_frames;
    bool          loop;
    int           quality;
    double        timeout_s;
    bool          dry_run;
    bool          json_out;
} stream_opts_t;

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_sec(double s) {
    if (s <= 0.0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    nanosleep(&ts, NULL);
}

static bool starts_with_ci(const char *s, const char *pfx) {
    while (*pfx) {
        if (!*s) return false;
        if (tolower((unsigned char)*s) != tolower((unsigned char)*pfx)) return false;
        s++;
        pfx++;
    }
    return true;
}

static bool is_http_url(const char *s) {
    return starts_with_ci(s, "http://") || starts_with_ci(s, "https://");
}

static bool is_stream_url(const char *s) {
    return is_http_url(s) || starts_with_ci(s, "rtsp://");
}

static pid_t waitpid_eintr_s(pid_t pid, int *status, int options) {
    pid_t w;
    do {
        w = waitpid(pid, status, options);
    } while (w < 0 && errno == EINTR);
    return w;
}

static void reap_child_clean(pid_t pid) {
    if (pid <= 0) return;
    int status = 0;
    pid_t w = waitpid_eintr_s(pid, &status, WNOHANG);
    if (w == pid || (w < 0 && errno == ECHILD)) return;
    (void)kill(pid, SIGTERM);
    for (int i = 0; i < 30; i++) {
        w = waitpid_eintr_s(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) return;
        sleep_sec(0.01);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid_eintr_s(pid, &status, 0);
}

static int make_cloexec_pipe_s(int pfd[2]) {
    if (pipe(pfd) != 0) return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

/* ============================================================================
 * Compact 5x7 ASCII Bitmap Font & RGB24 Drawing Primitives for --demo
 * ============================================================================ */

static void glyph_5x7(char c, uint8_t rows[7]) {
    /* 5-bit-wide rows (bit 4 = leftmost pixel, bit 0 = rightmost) */
    static const uint8_t blank[7] = {0, 0, 0, 0, 0, 0, 0};
    memcpy(rows, blank, 7);
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');

    switch (c) {
    case '0': { static const uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '1': { static const uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,g,7); break; }
    case '2': { static const uint8_t g[7]={0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}; memcpy(rows,g,7); break; }
    case '3': { static const uint8_t g[7]={0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '4': { static const uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; memcpy(rows,g,7); break; }
    case '5': { static const uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '6': { static const uint8_t g[7]={0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '7': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; memcpy(rows,g,7); break; }
    case '8': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '9': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}; memcpy(rows,g,7); break; }
    case 'A': { static const uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
    case 'B': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; memcpy(rows,g,7); break; }
    case 'C': { static const uint8_t g[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; memcpy(rows,g,7); break; }
    case 'D': { static const uint8_t g[7]={0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; memcpy(rows,g,7); break; }
    case 'E': { static const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; memcpy(rows,g,7); break; }
    case 'F': { static const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; memcpy(rows,g,7); break; }
    case 'G': { static const uint8_t g[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; memcpy(rows,g,7); break; }
    case 'H': { static const uint8_t g[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
    case 'I': { static const uint8_t g[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,g,7); break; }
    case 'J': { static const uint8_t g[7]={0x07,0x02,0x02,0x02,0x02,0x12,0x0C}; memcpy(rows,g,7); break; }
    case 'K': { static const uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; memcpy(rows,g,7); break; }
    case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; memcpy(rows,g,7); break; }
    case 'M': { static const uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
    case 'N': { static const uint8_t g[7]={0x11,0x11,0x19,0x15,0x13,0x11,0x11}; memcpy(rows,g,7); break; }
    case 'O': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
    case 'P': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; memcpy(rows,g,7); break; }
    case 'Q': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; memcpy(rows,g,7); break; }
    case 'R': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; memcpy(rows,g,7); break; }
    case 'S': { static const uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(rows,g,7); break; }
    case 'T': { static const uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
    case 'U': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
    case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(rows,g,7); break; }
    case 'W': { static const uint8_t g[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; memcpy(rows,g,7); break; }
    case 'X': { static const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; memcpy(rows,g,7); break; }
    case 'Y': { static const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
    case 'Z': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; memcpy(rows,g,7); break; }
    case ':': { static const uint8_t g[7]={0x00,0x04,0x04,0x00,0x04,0x04,0x00}; memcpy(rows,g,7); break; }
    case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; memcpy(rows,g,7); break; }
    case '#': { static const uint8_t g[7]={0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A}; memcpy(rows,g,7); break; }
    case '|': { static const uint8_t g[7]={0x04,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
    case '-': { static const uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(rows,g,7); break; }
    case '_': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x00,0x1F}; memcpy(rows,g,7); break; }
    case '/': { static const uint8_t g[7]={0x01,0x01,0x02,0x04,0x08,0x10,0x10}; memcpy(rows,g,7); break; }
    case '!': { static const uint8_t g[7]={0x04,0x04,0x04,0x04,0x04,0x00,0x04}; memcpy(rows,g,7); break; }
    case '(': { static const uint8_t g[7]={0x02,0x04,0x08,0x08,0x08,0x04,0x02}; memcpy(rows,g,7); break; }
    case ')': { static const uint8_t g[7]={0x08,0x04,0x02,0x02,0x02,0x04,0x08}; memcpy(rows,g,7); break; }
    default: break;
    }
}

static void draw_rect_alpha(uint8_t *rgb, int w, int h,
                            int x0, int y0, int x1, int y1,
                            uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x0 >= x1 || y0 >= y1) return;

    size_t row_stride = (size_t)w * 3u;
    size_t span = (size_t)(x1 - x0);
    if (a == 255) {
        for (int y = y0; y < y1; y++) {
            uint8_t *p = rgb + (size_t)y * row_stride + (size_t)x0 * 3u;
            for (size_t i = 0; i < span; i++) {
                p[0] = r; p[1] = g; p[2] = b;
                p += 3;
            }
        }
        return;
    }

    uint32_t inv = 255u - (uint32_t)a;
    uint32_t ra = (uint32_t)r * (uint32_t)a;
    uint32_t ga = (uint32_t)g * (uint32_t)a;
    uint32_t ba = (uint32_t)b * (uint32_t)a;
    for (int y = y0; y < y1; y++) {
        uint8_t *p = rgb + (size_t)y * row_stride + (size_t)x0 * 3u;
        for (size_t i = 0; i < span; i++) {
            p[0] = (uint8_t)((ra + (uint32_t)p[0] * inv) / 255u);
            p[1] = (uint8_t)((ga + (uint32_t)p[1] * inv) / 255u);
            p[2] = (uint8_t)((ba + (uint32_t)p[2] * inv) / 255u);
            p += 3;
        }
    }
}

static void draw_rect_outline(uint8_t *rgb, int w, int h,
                              int x0, int y0, int x1, int y1, int thick,
                              uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    draw_rect_alpha(rgb, w, h, x0, y0, x1, y0 + thick, r, g, b, a);
    draw_rect_alpha(rgb, w, h, x0, y1 - thick, x1, y1, r, g, b, a);
    draw_rect_alpha(rgb, w, h, x0, y0 + thick, x0 + thick, y1 - thick, r, g, b, a);
    draw_rect_alpha(rgb, w, h, x1 - thick, y0 + thick, x1, y1 - thick, r, g, b, a);
}

static void draw_circle_alpha(uint8_t *rgb, int w, int h,
                              int cx, int cy, int rad, int ring_thick,
                              uint8_t fr, uint8_t fg, uint8_t fb, uint8_t fa,
                              uint8_t or_, uint8_t og, uint8_t ob, uint8_t oa) {
    int y0 = cy - rad - 1;
    int y1 = cy + rad + 1;
    int x0 = cx - rad - 1;
    int x1 = cx + rad + 1;
    if (y0 < 0) y0 = 0;
    if (y1 > h) y1 = h;
    if (x0 < 0) x0 = 0;
    if (x1 > w) x1 = w;
    int r2 = rad * rad;
    int inner = (rad > ring_thick) ? (rad - ring_thick) : 0;
    int inner2 = inner * inner;
    uint32_t finv = 255u - (uint32_t)fa;
    uint32_t fra = (uint32_t)fr * (uint32_t)fa;
    uint32_t fga = (uint32_t)fg * (uint32_t)fa;
    uint32_t fba = (uint32_t)fb * (uint32_t)fa;
    uint32_t oinv = 255u - (uint32_t)oa;
    uint32_t ora = (uint32_t)or_ * (uint32_t)oa;
    uint32_t oga = (uint32_t)og * (uint32_t)oa;
    uint32_t oba = (uint32_t)ob * (uint32_t)oa;
    size_t row_stride = (size_t)w * 3u;

    for (int y = y0; y < y1; y++) {
        int dy = y - cy;
        int dy2 = dy * dy;
        uint8_t *p = rgb + (size_t)y * row_stride + (size_t)x0 * 3u;
        for (int x = x0; x < x1; x++, p += 3) {
            int dx = x - cx;
            int d2 = dx * dx + dy2;
            if (d2 <= r2) {
                if (ring_thick > 0 && d2 >= inner2 && oa > 0) {
                    if (oa == 255) {
                        p[0] = or_; p[1] = og; p[2] = ob;
                    } else {
                        p[0] = (uint8_t)((ora + (uint32_t)p[0] * oinv) / 255u);
                        p[1] = (uint8_t)((oga + (uint32_t)p[1] * oinv) / 255u);
                        p[2] = (uint8_t)((oba + (uint32_t)p[2] * oinv) / 255u);
                    }
                } else if (fa > 0) {
                    if (fa == 255) {
                        p[0] = fr; p[1] = fg; p[2] = fb;
                    } else {
                        p[0] = (uint8_t)((fra + (uint32_t)p[0] * finv) / 255u);
                        p[1] = (uint8_t)((fga + (uint32_t)p[1] * finv) / 255u);
                        p[2] = (uint8_t)((fba + (uint32_t)p[2] * finv) / 255u);
                    }
                }
            }
        }
    }
}

static void draw_text_5x7(uint8_t *rgb, int w, int h, int x, int y, int scale,
                          const char *text, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (!text || scale < 1) return;
    int cur_x = x;
    for (const char *p = text; *p; p++) {
        uint8_t rows[7];
        glyph_5x7(*p, rows);
        for (int ry = 0; ry < 7; ry++) {
            uint8_t bits = rows[ry];
            for (int rx = 0; rx < 5; rx++) {
                if (bits & (1u << (4 - rx))) {
                    draw_rect_alpha(rgb, w, h,
                                    cur_x + rx * scale, y + ry * scale,
                                    cur_x + (rx + 1) * scale, y + (ry + 1) * scale,
                                    r, g, b, a);
                }
            }
        }
        cur_x += 6 * scale;
        if (cur_x >= w) break;
    }
}

static int encode_rgb_capped(const uint8_t *rgb, int w, int h, int quality,
                             size_t max_bytes, uint8_t **out_jpeg, size_t *out_len) {
    int q = quality;
    if (q < 20) q = 20;
    if (q > 95) q = 95;
    while (true) {
        uint8_t *jpg = NULL;
        size_t jlen = 0;
        if (kag_jpeg_encode_rgb24(rgb, w, h, q, &jpg, &jlen) != 0) return -1;
        if (jlen <= max_bytes || q <= 25) {
            *out_jpeg = jpg;
            *out_len = jlen;
            return 0;
        }
        free(jpg);
        q -= 12;
        if (q < 25) q = 25;
    }
}

static uint8_t clamp_u8_d(double v, double lo, double hi) {
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (uint8_t)llround(v);
}

#define DEMO_GRID_W 64
#define DEMO_GRID_H 36

typedef struct {
    int      w;
    int      h;
    double   nx[DEMO_GRID_W];
    double   ny[DEMO_GRID_H];
    uint16_t x0_off[STREAM_FULL_W];
    uint16_t x1_off[STREAM_FULL_W];
    uint16_t wx[STREAM_FULL_W];
    uint16_t y0[STREAM_FULL_H];
    uint16_t y1[STREAM_FULL_H];
    uint16_t wy[STREAM_FULL_H];
    uint8_t *hbuf;
} demo_upscale_t;

static int demo_upscale_init(demo_upscale_t *u, int w, int h) {
    memset(u, 0, sizeof(*u));
    if (w <= 0 || h <= 0 || w > STREAM_FULL_W || h > STREAM_FULL_H) return -1;
    u->w = w;
    u->h = h;
    u->hbuf = (uint8_t *)malloc((size_t)DEMO_GRID_H * (size_t)w * 3u);
    if (!u->hbuf) return -1;

    for (int gx = 0; gx < DEMO_GRID_W; gx++) {
        u->nx[gx] = (double)gx / (double)(DEMO_GRID_W - 1);
    }
    for (int gy = 0; gy < DEMO_GRID_H; gy++) {
        u->ny[gy] = (double)gy / (double)(DEMO_GRID_H - 1);
    }
    for (int x = 0; x < w; x++) {
        uint32_t fx = (w > 1)
            ? (uint32_t)(((uint64_t)x * (uint64_t)(DEMO_GRID_W - 1) * 256u +
                          (uint64_t)(w - 1) / 2u) / (uint64_t)(w - 1))
            : 0u;
        int ix0 = (int)(fx >> 8);
        if (ix0 >= DEMO_GRID_W) ix0 = DEMO_GRID_W - 1;
        int ix1 = (ix0 + 1 < DEMO_GRID_W) ? (ix0 + 1) : ix0;
        u->x0_off[x] = (uint16_t)(ix0 * 3);
        u->x1_off[x] = (uint16_t)(ix1 * 3);
        u->wx[x] = (ix0 == ix1) ? 0u : (uint16_t)(fx & 0xFFu);
    }
    for (int y = 0; y < h; y++) {
        uint32_t fy = (h > 1)
            ? (uint32_t)(((uint64_t)y * (uint64_t)(DEMO_GRID_H - 1) * 256u +
                          (uint64_t)(h - 1) / 2u) / (uint64_t)(h - 1))
            : 0u;
        int iy0 = (int)(fy >> 8);
        if (iy0 >= DEMO_GRID_H) iy0 = DEMO_GRID_H - 1;
        int iy1 = (iy0 + 1 < DEMO_GRID_H) ? (iy0 + 1) : iy0;
        u->y0[y] = (uint16_t)iy0;
        u->y1[y] = (uint16_t)iy1;
        u->wy[y] = (iy0 == iy1) ? 0u : (uint16_t)(fy & 0xFFu);
    }
    return 0;
}

static void demo_upscale_free(demo_upscale_t *u) {
    if (!u) return;
    free(u->hbuf);
    u->hbuf = NULL;
}

static void v_blend_row_u8(uint8_t *restrict dst,
                           const uint8_t *restrict r0,
                           const uint8_t *restrict r1,
                           size_t n_bytes, uint32_t wy, uint32_t iwy) {
    for (size_t i = 0; i < n_bytes; i++) {
        dst[i] = (uint8_t)(((uint32_t)r0[i] * iwy + (uint32_t)r1[i] * wy) >> 8);
    }
}

static int render_demo_frame(uint8_t *rgb, const demo_upscale_t *up,
                             int w, int h, int frame_idx,
                             double elapsed_s, double fps, bool pip,
                             int quality, const char *caption,
                             double duration_s, size_t max_bytes,
                             uint8_t **out_jpeg, size_t *out_len) {
    /* 64x36 wave gradient matching tools/face_stream.py, fixed-point bilinearly upscaled. */
    const int gw = DEMO_GRID_W;
    const int gh = DEMO_GRID_H;
    uint8_t grid[DEMO_GRID_W * DEMO_GRID_H * 3];

    /* Hoist row-invariant sin term for green channel out of the 64x36 inner loop. */
    double sin_g[DEMO_GRID_W];
    double el_21 = elapsed_s * 2.1;
    double el_17 = elapsed_s * 1.7;
    double el_26 = elapsed_s * 2.6;
    for (int gx = 0; gx < gw; gx++) {
        sin_g[gx] = 45.0 * sin(elapsed_s + up->nx[gx] * 2.5);
    }

    for (int gy = 0; gy < gh; gy++) {
        double ny = up->ny[gy];
        double ny14 = ny * 1.4 + el_21;
        double ny32 = ny * 3.2 - el_17;
        uint8_t *grow = grid + (size_t)gy * (size_t)gw * 3u;
        for (int gx = 0; gx < gw; gx++) {
            double nx = up->nx[gx];
            double wave1 = sin(nx * 3.8 + ny14);
            double wave2 = cos(ny32 + nx * 1.8);
            double wave3 = sin((nx + ny) * 3.0 - el_26);
            grow[gx * 3 + 0] = clamp_u8_d(70.0 + 75.0 * wave1 + 55.0 * wave3, 12.0, 245.0);
            grow[gx * 3 + 1] = clamp_u8_d(85.0 + 70.0 * wave2 + sin_g[gx], 16.0, 245.0);
            grow[gx * 3 + 2] = clamp_u8_d(135.0 - 65.0 * wave1 + 45.0 * wave2, 30.0, 250.0);
        }
    }

    /* Separable integer fixed-point bilinear upscale using precomputed LUTs:
     * Pass 1: horizontal 64 -> w for each of the 36 grid rows (rounded >> 8).
     * Pass 2: vertical 36 -> h across contiguous row bytes (auto-vectorized). */
    const size_t row_bytes = (size_t)w * 3u;
    for (int gy = 0; gy < gh; gy++) {
        const uint8_t *srow = grid + (size_t)gy * (size_t)gw * 3u;
        uint8_t *drow = up->hbuf + (size_t)gy * row_bytes;
        for (int x = 0; x < w; x++) {
            uint32_t o0 = up->x0_off[x];
            uint32_t o1 = up->x1_off[x];
            uint32_t wx = up->wx[x];
            uint32_t iwx = 256u - wx;
            drow[0] = (uint8_t)(((uint32_t)srow[o0 + 0] * iwx + (uint32_t)srow[o1 + 0] * wx + 128u) >> 8);
            drow[1] = (uint8_t)(((uint32_t)srow[o0 + 1] * iwx + (uint32_t)srow[o1 + 1] * wx + 128u) >> 8);
            drow[2] = (uint8_t)(((uint32_t)srow[o0 + 2] * iwx + (uint32_t)srow[o1 + 2] * wx + 128u) >> 8);
            drow += 3;
        }
    }
    for (int y = 0; y < h; y++) {
        uint32_t wy = up->wy[y];
        uint32_t iwy = 256u - wy;
        v_blend_row_u8(rgb + (size_t)y * row_bytes,
                       up->hbuf + (size_t)up->y0[y] * row_bytes,
                       up->hbuf + (size_t)up->y1[y] * row_bytes,
                       row_bytes, wy, iwy);
    }

    /* Orbiting translucent geometric accent. */
    int cx = (int)((double)w * (0.5 + 0.30 * cos(elapsed_s * 1.6)));
    int cy = (int)((double)h * (0.5 + 0.24 * sin(elapsed_s * 2.2)));
    int rad = pip ? 36 : 48;
    draw_circle_alpha(rgb, w, h, cx, cy, rad + 10, 3,
                      255, 255, 255, 38,
                      255, 255, 255, 160);
    draw_circle_alpha(rgb, w, h, cx, cy, rad / 2, 0,
                      110, 235, 255, 130,
                      0, 0, 0, 0);

    /* Animated 16-bar equalizer along bottom edge. */
    const int n_bars = 16;
    int bar_area_w = (w > 80) ? (w - 80) : w;
    double bar_step = (double)bar_area_w / (double)n_bars;
    int base_y = h - 46;
    if (base_y < 20) base_y = h - 4;
    for (int i = 0; i < n_bars; i++) {
        double amp = 0.5 + 0.5 * sin(elapsed_s * 4.5 + (double)i * 0.55);
        int bh = (int)(12.0 + amp * (pip ? 44.0 : 56.0));
        int bx0 = (int)(40.0 + (double)i * bar_step + 4.0);
        int bx1 = (int)(40.0 + (double)(i + 1) * bar_step - 4.0);
        if (bx1 > bx0) {
            draw_rect_alpha(rgb, w, h, bx0, base_y - bh, bx1, base_y,
                            255, 255, 255, 150);
        }
    }

    /* Centered frosted dark-glass telemetry card. */
    int card_w = pip ? 520 : 620;
    if (card_w > w - 32) card_w = w - 32;
    int card_h = pip ? 230 : 250;
    if (card_h > h - 32) card_h = h - 32;
    int x0 = (w - card_w) / 2;
    int y0 = (h - card_h) / 2 - 12;
    if (y0 < 8) y0 = 8;

    draw_rect_alpha(rgb, w, h, x0, y0, x0 + card_w, y0 + card_h, 11, 16, 32, 195);
    draw_rect_outline(rgb, w, h, x0, y0, x0 + card_w, y0 + card_h, 3, 120, 210, 255, 210);

    /* Telemetry text inside card. */
    char title_buf[64];
    if (caption && caption[0]) {
        kag_utf8_truncate(caption, 36, title_buf, sizeof(title_buf));
    } else {
        snprintf(title_buf, sizeof(title_buf), "KAGAMIAN LIVE STREAM");
    }

    time_t now_t = time(NULL);
    struct tm tm_now;
    localtime_r(&now_t, &tm_now);
    int tenths = (int)(fmod(elapsed_s, 1.0) * 10.0);
    if (tenths < 0) tenths = 0;
    if (tenths > 9) tenths = 9;
    char clock_buf[32];
    snprintf(clock_buf, sizeof(clock_buf), "%02d:%02d:%02d.%d",
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, tenths);

    char meta_buf[96];
    snprintf(meta_buf, sizeof(meta_buf), "FRAME #%04d | %.0f FPS | %s %dx%d",
             frame_idx, fps, pip ? "PIP" : "FULL", w, h);

    int title_scale = pip ? 2 : 3;
    int clock_scale = pip ? 5 : 6;
    int meta_scale  = 2;

    draw_text_5x7(rgb, w, h, x0 + 24, y0 + 22, title_scale, title_buf, 135, 220, 255, 255);
    draw_text_5x7(rgb, w, h, x0 + 24, y0 + 76, clock_scale, clock_buf, 255, 255, 255, 255);
    draw_text_5x7(rgb, w, h, x0 + 24, y0 + 150, meta_scale, meta_buf, 215, 230, 245, 240);

    /* Progress bar inside card. */
    double prog = (duration_s > 0.0)
                  ? (elapsed_s / (duration_s > 0.1 ? duration_s : 0.1))
                  : fmod(elapsed_s * 0.25, 1.0);
    if (prog < 0.0) prog = 0.0;
    if (prog > 1.0) prog = 1.0;

    int px0 = x0 + 24;
    int py0 = y0 + card_h - 36;
    int px1 = x0 + card_w - 24;
    int py1 = y0 + card_h - 18;
    if (px1 > px0 && py1 > py0) {
        draw_rect_alpha(rgb, w, h, px0, py0, px1, py1, 255, 255, 255, 45);
        int fill_w = (int)((double)(px1 - px0) * prog);
        if (fill_w < 16) fill_w = 16;
        if (fill_w > px1 - px0) fill_w = px1 - px0;
        draw_rect_alpha(rgb, w, h, px0, py0, px0 + fill_w, py1, 75, 220, 255, 235);
    }

    return encode_rgb_capped(rgb, w, h, quality, max_bytes, out_jpeg, out_len);
}

/* ============================================================================
 * Image / Animated GIF Loader (libjpeg fast path + fork/execvp ffmpeg fallback)
 * ============================================================================ */

typedef struct {
    uint8_t **jpegs;
    size_t   *lens;
    double   *delays;
    size_t    count;
} image_seq_t;

static void image_seq_free(image_seq_t *seq) {
    if (!seq) return;
    for (size_t i = 0; i < seq->count; i++) free(seq->jpegs[i]);
    free(seq->jpegs);
    free(seq->lens);
    free(seq->delays);
    memset(seq, 0, sizeof(*seq));
}

static void fit_rgb24_letterbox(const uint8_t *src, int sw, int sh,
                                uint8_t *dst, int tw, int th) {
    kag_fit_rgb24_letterbox(src, sw, sh, dst, tw, th);
}

static ssize_t read_exact_pipe(int fd, uint8_t *dst, size_t n) {
    size_t got = 0;
    while (got < n && !g_stop) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;
        ssize_t r = read(fd, dst + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return (ssize_t)got;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static int load_image_seq(const char *source, int tw, int th, double fps,
                          int quality, size_t max_bytes, image_seq_t *seq,
                          char *err, size_t err_cap) {
    memset(seq, 0, sizeof(*seq));
    char tmp_dl[512] = {0};
    const char *local_path = source;

    if (is_http_url(source)) {
        kag_http_resp_t dl;
        if (kag_curl_get(source, NULL, 30000, 16u * 1024u * 1024u, &dl) != 0 ||
            dl.status < 200 || dl.status >= 300) {
            snprintf(err, err_cap, "failed downloading image URL (%d): %.180s", dl.status, dl.err);
            kag_http_resp_free(&dl);
            return -1;
        }
        char pdir[256], rhex[17];
        if (kag_private_dir(NULL, "kagamian", pdir, sizeof(pdir)) != 0 ||
            kag_random_hex(rhex, 8) != 0) {
            kag_http_resp_free(&dl);
            snprintf(err, err_cap, "failed creating private temp dir");
            return -1;
        }
        snprintf(tmp_dl, sizeof(tmp_dl), "%s/stream-img-%s.bin", pdir, rhex);
        if (kag_write_file_private(tmp_dl, dl.body, dl.body_len, false, err, err_cap) != 0) {
            kag_http_resp_free(&dl);
            return -1;
        }
        kag_http_resp_free(&dl);
        local_path = tmp_dl;
    }

    uint8_t *file_bytes = NULL;
    size_t file_len = 0;
    if (kag_read_file(local_path, &file_bytes, &file_len, 32u * 1024u * 1024u, err, err_cap) != 0) {
        if (tmp_dl[0]) unlink(tmp_dl);
        return -1;
    }

    double default_dt = 1.0 / (fps > 0.1 ? fps : 10.0);
    bool is_gif = (file_len >= 6 &&
                   (memcmp(file_bytes, "GIF87a", 6) == 0 || memcmp(file_bytes, "GIF89a", 6) == 0));

    /* Fast path: native libjpeg for single-frame JPEG files. */
    if (!is_gif && kag_is_valid_jpeg(file_bytes, file_len)) {
        uint8_t *src_rgb = NULL;
        int sw = 0, sh = 0;
        if (kag_jpeg_decode_rgb24(file_bytes, file_len, &src_rgb, &sw, &sh) == 0) {
            uint8_t *canvas = (uint8_t *)malloc((size_t)tw * (size_t)th * 3u);
            if (!canvas) {
                free(src_rgb);
                free(file_bytes);
                if (tmp_dl[0]) unlink(tmp_dl);
                snprintf(err, err_cap, "out of memory");
                return -1;
            }
            fit_rgb24_letterbox(src_rgb, sw, sh, canvas, tw, th);
            free(src_rgb);

            uint8_t *enc = NULL;
            size_t enc_len = 0;
            int rc = encode_rgb_capped(canvas, tw, th, quality, max_bytes, &enc, &enc_len);
            free(canvas);
            free(file_bytes);
            if (tmp_dl[0]) unlink(tmp_dl);
            if (rc != 0) {
                snprintf(err, err_cap, "failed encoding JPEG frame");
                return -1;
            }
            seq->jpegs = (uint8_t **)calloc(1, sizeof(uint8_t *));
            seq->lens = (size_t *)calloc(1, sizeof(size_t));
            seq->delays = (double *)calloc(1, sizeof(double));
            if (!seq->jpegs || !seq->lens || !seq->delays) {
                free(enc);
                image_seq_free(seq);
                snprintf(err, err_cap, "out of memory");
                return -1;
            }
            seq->jpegs[0] = enc;
            seq->lens[0] = enc_len;
            seq->delays[0] = default_dt;
            seq->count = 1;
            return 0;
        }
    }

    /* Non-JPEG / animated GIF path via fork/execvp ffmpeg -> rawvideo RGB24. */
    uint16_t *gif_delays = NULL;
    size_t gif_count = 0;
    if (is_gif) {
        (void)kag_gif_read_delays(file_bytes, file_len, &gif_delays, &gif_count, NULL, NULL);
    }
    free(file_bytes);

    char vf[256];
    snprintf(vf, sizeof(vf),
             "scale=%d:%d:force_original_aspect_ratio=decrease,"
             "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=#10141E",
             tw, th, tw, th);

    int pfd[2];
    if (make_cloexec_pipe_s(pfd) != 0) {
        free(gif_delays);
        if (tmp_dl[0]) unlink(tmp_dl);
        snprintf(err, err_cap, "pipe failed: %s", strerror(errno));
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        free(gif_delays);
        if (tmp_dl[0]) unlink(tmp_dl);
        snprintf(err, err_cap, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *const argv[] = {
            (char *)"ffmpeg", (char *)"-loglevel", (char *)"error",
            (char *)"-i", (char *)local_path,
            (char *)"-fps_mode", (char *)"passthrough",
            (char *)"-vf", vf,
            (char *)"-f", (char *)"rawvideo", (char *)"-pix_fmt", (char *)"rgb24",
            (char *)"pipe:1", NULL
        };
        execvp("ffmpeg", argv);
        _exit(127);
    }
    close(pfd[1]);

    size_t frame_bytes = (size_t)tw * (size_t)th * 3u;
    uint8_t *rgb = (uint8_t *)malloc(frame_bytes);
    size_t cap = 0;
    bool ok = (rgb != NULL);

    while (ok && !g_stop && seq->count < STREAM_MAX_IMG_FRAMES) {
        ssize_t got = read_exact_pipe(pfd[0], rgb, frame_bytes);
        if (got < 0) { ok = false; break; }
        if ((size_t)got < frame_bytes) break;

        uint8_t *enc = NULL;
        size_t enc_len = 0;
        if (encode_rgb_capped(rgb, tw, th, quality, max_bytes, &enc, &enc_len) != 0) {
            ok = false;
            break;
        }
        if (seq->count == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            uint8_t **nj = (uint8_t **)realloc(seq->jpegs, ncap * sizeof(uint8_t *));
            size_t   *nl = (size_t *)realloc(seq->lens, ncap * sizeof(size_t));
            double   *nd = (double *)realloc(seq->delays, ncap * sizeof(double));
            if (!nj || !nl || !nd) {
                if (nj) seq->jpegs = nj;
                if (nl) seq->lens = nl;
                if (nd) seq->delays = nd;
                free(enc);
                ok = false;
                break;
            }
            seq->jpegs = nj;
            seq->lens = nl;
            seq->delays = nd;
            cap = ncap;
        }
        double d_s = default_dt;
        if (is_gif && gif_delays && seq->count < gif_count) {
            d_s = (double)gif_delays[seq->count] / 1000.0;
            if (d_s < 0.03) d_s = 0.03;
            if (d_s > 1.0) d_s = 1.0;
        }
        seq->jpegs[seq->count] = enc;
        seq->lens[seq->count] = enc_len;
        seq->delays[seq->count] = d_s;
        seq->count++;
    }

    close(pfd[0]);
    free(rgb);
    free(gif_delays);
    reap_child_clean(pid);
    if (tmp_dl[0]) unlink(tmp_dl);

    if (!ok || seq->count == 0) {
        image_seq_free(seq);
        snprintf(err, err_cap, "image has no decodable frames: %.180s", source);
        return -1;
    }
    return 0;
}

/* ============================================================================
 * Live Video Pipe (fork/execvp ffmpeg MJPEG, zero shell injection)
 * ============================================================================ */

typedef struct {
    pid_t     pid;
    int       fd;
    kag_buf_t buf;
    double    dt;
    bool      eof;
} video_pipe_t;

static int ffmpeg_qv_from_quality(int quality) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int qv = (int)llround(31.0 - ((double)quality / 100.0) * 29.0);
    if (qv < 2) qv = 2;
    if (qv > 31) qv = 31;
    return qv;
}

static int video_pipe_open(video_pipe_t *vp, const char *path, double seconds,
                           double fps, int tw, int th, int quality, bool loop,
                           char *err, size_t err_cap) {
    memset(vp, 0, sizeof(*vp));
    vp->pid = -1;
    vp->fd = -1;
    kag_buf_init(&vp->buf);
    if (fps < 0.5) fps = 0.5;
    vp->dt = 1.0 / fps;

    if (!is_stream_url(path) && access(path, R_OK) != 0) {
        snprintf(err, err_cap, "video file not found or unreadable: %.180s", path);
        return -1;
    }

    char vf[256];
    snprintf(vf, sizeof(vf),
             "fps=%g,scale=%d:%d:force_original_aspect_ratio=decrease,"
             "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=#10141E",
             fps, tw, th, tw, th);
    char sec_str[32];
    snprintf(sec_str, sizeof(sec_str), "%g", seconds);
    char qv_str[16];
    snprintf(qv_str, sizeof(qv_str), "%d", ffmpeg_qv_from_quality(quality));

    int pfd[2];
    if (make_cloexec_pipe_s(pfd) != 0) {
        snprintf(err, err_cap, "pipe failed: %s", strerror(errno));
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        snprintf(err, err_cap, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *argv[24];
        int argc = 0;
        argv[argc++] = (char *)"ffmpeg";
        argv[argc++] = (char *)"-loglevel";
        argv[argc++] = (char *)"error";
        if (loop) {
            argv[argc++] = (char *)"-stream_loop";
            argv[argc++] = (char *)"-1";
        }
        argv[argc++] = (char *)"-i";
        argv[argc++] = (char *)path;
        if (seconds > 0.0) {
            argv[argc++] = (char *)"-t";
            argv[argc++] = sec_str;
        }
        argv[argc++] = (char *)"-vf";
        argv[argc++] = vf;
        argv[argc++] = (char *)"-pix_fmt";
        argv[argc++] = (char *)"yuvj420p";
        argv[argc++] = (char *)"-f";
        argv[argc++] = (char *)"mjpeg";
        argv[argc++] = (char *)"-q:v";
        argv[argc++] = qv_str;
        argv[argc++] = (char *)"pipe:1";
        argv[argc] = NULL;
        execvp("ffmpeg", argv);
        _exit(127);
    }

    close(pfd[1]);
    vp->pid = pid;
    vp->fd = pfd[0];
    return 0;
}

static ssize_t find_marker(const uint8_t *buf, size_t len, size_t start, uint8_t m0, uint8_t m1) {
    for (size_t i = start; i + 1 < len; i++) {
        if (buf[i] == m0 && buf[i + 1] == m1) return (ssize_t)i;
    }
    return -1;
}

/* Returns 1 on frame extracted (caller frees *out_jpeg), 0 on EOF/stop, -1 on error. */
static int video_pipe_next(video_pipe_t *vp, uint8_t **out_jpeg, size_t *out_len) {
    *out_jpeg = NULL;
    *out_len = 0;

    while (!g_stop) {
        ssize_t soi = find_marker(vp->buf.data, vp->buf.len, 0, 0xFFu, 0xD8u);
        if (soi < 0) {
            if (vp->buf.len > 1) kag_buf_consume(&vp->buf, vp->buf.len - 1);
        } else {
            if (soi > 0) kag_buf_consume(&vp->buf, (size_t)soi);
            ssize_t eoi = find_marker(vp->buf.data, vp->buf.len, 2, 0xFFu, 0xD9u);
            if (eoi >= 0) {
                size_t flen = (size_t)eoi + 2u;
                uint8_t *frame = (uint8_t *)malloc(flen);
                if (!frame) return -1;
                memcpy(frame, vp->buf.data, flen);
                kag_buf_consume(&vp->buf, flen);
                *out_jpeg = frame;
                *out_len = flen;
                return 1;
            }
        }
        if (vp->eof) return 0;

        struct pollfd pfd;
        pfd.fd = vp->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;

        uint8_t chunk[16384];
        ssize_t r = read(vp->fd, chunk, sizeof(chunk));
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) {
            vp->eof = true;
            return 0;
        }
        if (kag_buf_append(&vp->buf, chunk, (size_t)r) != 0) return -1;
        if (vp->buf.len > 4u * 1024u * 1024u) {
            /* Guard against runaway non-MJPEG stream */
            kag_buf_clear(&vp->buf);
            return -1;
        }
    }
    return 0;
}

static void video_pipe_close(video_pipe_t *vp) {
    if (!vp) return;
    if (vp->fd >= 0) {
        close(vp->fd);
        vp->fd = -1;
    }
    if (vp->pid > 0) {
        reap_child_clean(vp->pid);
        vp->pid = -1;
    }
    kag_buf_free(&vp->buf);
}

/* ============================================================================
 * WebSocket Incoming Poll & Main Stream Orchestrator
 * ============================================================================ */

static void poll_ws_incoming(kag_ws_t *ws, bool *dismissed) {
    if (!ws || !ws->connected || ws->fd < 0 || *dismissed) return;
    while (!g_stop && !*dismissed) {
        if (!kag_ws_has_buffered(ws)) {
            struct pollfd pfd;
            pfd.fd = ws->fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 0);
            if (pr <= 0) break;
        }
        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rc = kag_ws_recv_frame(ws, &op, &pay, &plen, 150);
        if (rc == KAG_NET_TIMEOUT) break;
        if (rc != KAG_NET_OK) {
            *dismissed = true;
            break;
        }
        if (op == KAG_WS_OP_TEXT) {
            kag_json_t *obj = kag_json_parse((const char *)pay, plen, NULL);
            if (obj) {
                if (strcmp(kag_json_get_str(obj, "type", ""), "dismissed") == 0) {
                    *dismissed = true;
                }
                kag_json_free(obj);
            }
        }
        free(pay);
    }
}

static const char *mode_name(stream_mode_t m) {
    switch (m) {
    case MODE_DEMO:  return "demo";
    case MODE_IMAGE: return "image";
    case MODE_VIDEO: return "video";
    default:         return "unknown";
    }
}

static int run_stream(const stream_opts_t *opts) {
    int tw = opts->width > 0 ? opts->width : (opts->pip ? STREAM_PIP_W : STREAM_FULL_W);
    int th = opts->height > 0 ? opts->height : (opts->pip ? STREAM_PIP_H : STREAM_FULL_H);
    if (tw < 16) tw = 16;
    if (tw > 1024) tw = 1024;
    if (th < 16) th = 16;
    if (th > 600) th = 600;

    double fps = (opts->fps >= 0.1) ? opts->fps : 1.0;
    double dt_default = 1.0 / fps;
    char ws_url[320];
    snprintf(ws_url, sizeof(ws_url), "ws://%s:%u/ws/display", opts->host, (unsigned int)opts->port);

    char err[256] = {0};
    uint8_t *demo_rgb = NULL;
    demo_upscale_t demo_up;
    memset(&demo_up, 0, sizeof(demo_up));
    image_seq_t img_seq;
    memset(&img_seq, 0, sizeof(img_seq));
    video_pipe_t vpipe;
    memset(&vpipe, 0, sizeof(vpipe));
    vpipe.pid = -1;
    vpipe.fd = -1;

    if (opts->mode == MODE_DEMO) {
        demo_rgb = (uint8_t *)malloc((size_t)tw * (size_t)th * 3u);
        if (!demo_rgb || demo_upscale_init(&demo_up, tw, th) != 0) {
            free(demo_rgb);
            demo_upscale_free(&demo_up);
            fprintf(stderr, "face-stream: out of memory allocating RGB24 buffer\n");
            return 1;
        }
    } else if (opts->mode == MODE_IMAGE) {
        if (load_image_seq(opts->source, tw, th, fps, opts->quality,
                           KAG_VCSD_MAX_JPEG_BYTES, &img_seq, err, sizeof(err)) != 0) {
            fprintf(stderr, "face-stream: %s\n", err);
            return 1;
        }
    } else if (opts->mode == MODE_VIDEO) {
        if (video_pipe_open(&vpipe, opts->source, opts->seconds, fps, tw, th,
                            opts->quality, opts->loop, err, sizeof(err)) != 0) {
            fprintf(stderr, "face-stream: %s\n", err);
            return 1;
        }
    }

    int demo_total = 0;
    if (opts->mode == MODE_DEMO) {
        if (opts->max_frames > 0 && !opts->seconds_set) {
            demo_total = opts->max_frames;
        } else if (opts->loop && opts->seconds <= 0.0 && opts->max_frames == 0) {
            demo_total = INT_MAX;
        } else {
            double dur = (opts->seconds > 0.1) ? opts->seconds : 0.1;
            double prod = dur * fps;
            if (!isfinite(prod) || prod < 1.0) prod = 1.0;
            if (prod > (double)INT_MAX) prod = (double)INT_MAX;
            demo_total = (int)llround(prod);
            if (demo_total < 1) demo_total = 1;
            if (opts->max_frames > 0 && opts->max_frames < demo_total) {
                demo_total = opts->max_frames;
            }
        }
    }

    kag_ws_t ws;
    memset(&ws, 0, sizeof(ws));
    ws.fd = -1;
    kag_json_t *ready_obj = NULL;
    size_t max_jpeg_bytes = KAG_VCSD_MAX_JPEG_BYTES;

    if (!opts->dry_run) {
        double tms_d = opts->timeout_s * 1000.0;
        if (!isfinite(tms_d) || tms_d < 500.0) tms_d = 500.0;
        if (tms_d > 3600000.0) tms_d = 3600000.0;
        int timeout_ms = (int)llround(tms_d);
        if (kag_ws_connect(&ws, opts->host, opts->port, "/ws/display",
                           opts->token[0] ? opts->token : NULL,
                           timeout_ms, err, sizeof(err)) != KAG_NET_OK) {
            fprintf(stderr, "face-stream: WebSocket connect failed: %s\n", err);
            free(demo_rgb);
            demo_upscale_free(&demo_up);
            image_seq_free(&img_seq);
            video_pipe_close(&vpipe);
            return 1;
        }

        /* Read optional ready greeting from net_display.c. */
        char *greeting = NULL;
        size_t glen = 0;
        if (kag_ws_recv_text(&ws, &greeting, &glen, 2000) == KAG_NET_OK && greeting) {
            ready_obj = kag_json_parse(greeting, glen, NULL);
            if (ready_obj) {
                int64_t mjb = kag_json_get_int(ready_obj, "max_jpeg_bytes", 0);
                if (mjb > 0 && mjb <= 4 * 1024 * 1024) {
                    max_jpeg_bytes = (size_t)mjb;
                }
            }
            free(greeting);
        }

        /* Send initial session config (UTF-8 caption truncated to 127 bytes). */
        char cap_trunc[128];
        kag_utf8_truncate(opts->caption, 127, cap_trunc, sizeof(cap_trunc));
        kag_json_t *cfg = kag_json_object();
        kag_json_obj_set_str(cfg, "type", "config");
        kag_json_obj_set_bool(cfg, "pip", opts->pip);
        kag_json_obj_set_str(cfg, "caption", cap_trunc);
        kag_json_obj_set_bool(cfg, "dismiss_on_touch", opts->dismiss_on_touch);
        char *cfg_str = kag_json_stringify(cfg);
        kag_json_free(cfg);
        if (cfg_str) {
            (void)kag_ws_send_text(&ws, cfg_str, strlen(cfg_str));
            free(cfg_str);
        }
    }

    double t_start = mono_sec();
    double next_deadline = t_start;
    int frames_sent = 0;
    int skipped_oversize = 0;
    size_t total_jpeg_bytes = 0;
    size_t max_jpeg_seen = 0;
    size_t min_jpeg_seen = SIZE_MAX;
    bool dismissed = false;
    bool dry_err = false;
    uint32_t seq = 0;
    double img_elapsed = 0.0;
    size_t img_idx = 0;

    while (!g_stop && !dismissed) {
        if (opts->max_frames > 0 && frames_sent >= opts->max_frames) break;

        uint8_t *jpeg_owned = NULL;
        const uint8_t *jpeg = NULL;
        size_t jpeg_len = 0;
        double frame_dt = dt_default;

        if (opts->mode == MODE_DEMO) {
            if ((int)seq >= demo_total) break;
            double el = (double)seq * dt_default;
            if (render_demo_frame(demo_rgb, &demo_up, tw, th, (int)seq + 1, el, fps,
                                  opts->pip, opts->quality, opts->caption,
                                  opts->seconds, max_jpeg_bytes,
                                  &jpeg_owned, &jpeg_len) != 0) {
                dry_err = true;
                break;
            }
            jpeg = jpeg_owned;
            frame_dt = dt_default;
        } else if (opts->mode == MODE_IMAGE) {
            double dur = (opts->seconds > 0.0) ? opts->seconds : 0.1;
            if (!opts->loop && opts->max_frames == 0 && img_idx > 0 && img_elapsed >= dur) {
                break;
            }
            if (opts->seconds_set && opts->seconds > 0.0 && img_idx > 0 && img_elapsed >= dur) {
                break;
            }
            size_t fi = img_idx % img_seq.count;
            jpeg = img_seq.jpegs[fi];
            jpeg_len = img_seq.lens[fi];
            frame_dt = img_seq.delays[fi];
            img_elapsed += frame_dt;
            img_idx++;
        } else if (opts->mode == MODE_VIDEO) {
            int vr = video_pipe_next(&vpipe, &jpeg_owned, &jpeg_len);
            if (vr <= 0) break;
            jpeg = jpeg_owned;
            frame_dt = vpipe.dt;
        }

        if (!opts->dry_run) {
            poll_ws_incoming(&ws, &dismissed);
            if (dismissed) {
                free(jpeg_owned);
                break;
            }
        }

        if (!jpeg || jpeg_len < 4 ||
            jpeg[0] != 0xFFu || jpeg[1] != 0xD8u ||
            jpeg[jpeg_len - 2] != 0xFFu || jpeg[jpeg_len - 1] != 0xD9u) {
            free(jpeg_owned);
            dry_err = true;
            break;
        }

        if (jpeg_len > max_jpeg_bytes) {
            skipped_oversize++;
            free(jpeg_owned);
            seq++;
            continue;
        }

        uint8_t *pkt = NULL;
        size_t pkt_len = 0;
        if (kag_vcsd_pack(jpeg, jpeg_len, opts->pip, opts->dismiss_on_touch,
                          (uint16_t)(seq & 0xFFFFu), &pkt, &pkt_len) != 0) {
            free(jpeg_owned);
            dry_err = true;
            break;
        }

        if (opts->dry_run) {
            kag_vcsd_frame_t unpacked;
            char uerr[128];
            if (kag_vcsd_unpack(pkt, pkt_len, &unpacked, uerr, sizeof(uerr)) != 0 ||
                unpacked.pip != opts->pip ||
                unpacked.dismiss_on_touch != opts->dismiss_on_touch ||
                unpacked.seq != (uint16_t)(seq & 0xFFFFu) ||
                unpacked.jpeg_len != jpeg_len) {
                free(pkt);
                free(jpeg_owned);
                dry_err = true;
                break;
            }
        } else {
            if (kag_ws_send_binary(&ws, pkt, pkt_len) != KAG_NET_OK) {
                free(pkt);
                free(jpeg_owned);
                dismissed = true;
                break;
            }
        }

        free(pkt);
        free(jpeg_owned);

        frames_sent++;
        total_jpeg_bytes += jpeg_len;
        if (jpeg_len > max_jpeg_seen) max_jpeg_seen = jpeg_len;
        if (jpeg_len < min_jpeg_seen) min_jpeg_seen = jpeg_len;
        seq++;

        if (!opts->dry_run) {
            if (opts->max_frames > 0 && frames_sent >= opts->max_frames) break;
            next_deadline += frame_dt;
            double rem = next_deadline - mono_sec();
            if (rem > 0.0) {
                while (rem > 0.0 && !g_stop && !dismissed) {
                    double step = (rem < 0.05) ? rem : 0.05;
                    sleep_sec(step);
                    poll_ws_incoming(&ws, &dismissed);
                    rem = next_deadline - mono_sec();
                }
            } else {
                next_deadline = mono_sec();
            }
        }
    }

    if (!opts->dry_run) {
        if (!dismissed) {
            const char *stop_msg = "{\"type\":\"stop\"}";
            (void)kag_ws_send_text(&ws, stop_msg, strlen(stop_msg));
        }
        kag_ws_close(&ws);
    }

    free(demo_rgb);
    demo_upscale_free(&demo_up);
    image_seq_free(&img_seq);
    video_pipe_close(&vpipe);

    double elapsed = mono_sec() - t_start;
    if (elapsed < 0.001) elapsed = 0.001;

    char resolved_ip[64] = {0};
    (void)kag_resolve_host(opts->host, resolved_ip, sizeof(resolved_ip));

    bool ok = !dry_err && (frames_sent > 0) && (!opts->dry_run || skipped_oversize == 0);
    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", ok);
    if (opts->dry_run) kag_json_obj_set_bool(res, "dry_run", true);
    kag_json_obj_set_str(res, "mode", mode_name(opts->mode));
    if (opts->source[0]) kag_json_obj_set_str(res, "source", opts->source);
    else kag_json_obj_set_null(res, "source");
    kag_json_obj_set_str(res, "ws_url", ws_url);
    if (opts->dry_run) kag_json_obj_set_str(res, "resolved_host", resolved_ip);

    kag_json_t *tsize = kag_json_array();
    kag_json_arr_push(tsize, kag_json_int(tw));
    kag_json_arr_push(tsize, kag_json_int(th));
    kag_json_obj_set(res, "target_size", tsize);

    kag_json_obj_set_bool(res, "pip", opts->pip);
    kag_json_obj_set_bool(res, "dismiss_on_touch", opts->dismiss_on_touch);
    kag_json_obj_set_str(res, "caption", opts->caption);
    kag_json_obj_set_int(res, "frames_sent", frames_sent);
    kag_json_obj_set_int(res, "frames", frames_sent);
    kag_json_obj_set_int(res, "skipped_oversize", skipped_oversize);
    kag_json_obj_set_int(res, "total_jpeg_bytes", (int64_t)total_jpeg_bytes);
    kag_json_obj_set_int(res, "avg_jpeg_bytes",
                         frames_sent ? (int64_t)(total_jpeg_bytes / (size_t)frames_sent) : 0);
    if (opts->dry_run) {
        kag_json_obj_set_num(res, "fps", fps);
        kag_json_obj_set_num(res, "seconds", opts->seconds);
        kag_json_obj_set_int(res, "quality", opts->quality);
        kag_json_obj_set_bool(res, "token_configured", opts->token[0] != '\0');
        kag_json_obj_set_int(res, "min_jpeg_bytes",
                             min_jpeg_seen == SIZE_MAX ? 0 : (int64_t)min_jpeg_seen);
        kag_json_obj_set_int(res, "max_jpeg_bytes", (int64_t)max_jpeg_seen);
        kag_json_obj_set_int(res, "vcsd_header_bytes", KAG_VCSD_HDR_SIZE);
        kag_json_obj_set_num(res, "render_seconds", floor(elapsed * 1000.0 + 0.5) / 1000.0);
    } else {
        kag_json_obj_set_num(res, "duration_s", floor(elapsed * 100.0 + 0.5) / 100.0);
        kag_json_obj_set_num(res, "achieved_fps",
                             floor(((double)frames_sent / elapsed) * 100.0 + 0.5) / 100.0);
        kag_json_obj_set_bool(res, "dismissed", dismissed);
        kag_json_obj_set(res, "ready", ready_obj ? ready_obj : kag_json_object());
        ready_obj = NULL;
    }

    kag_json_free(ready_obj);

    char *out_str = kag_json_stringify_pretty(res, 2);
    kag_json_free(res);
    if (out_str) {
        printf("%s\n", out_str);
        free(out_str);
    }
    return ok ? 0 : 1;
}

static void print_usage(FILE *fp) {
    fprintf(fp,
        "Usage: face-stream [OPTIONS] (--demo | --image PATH | --video PATH)\n"
        "\n"
        "Live inbound display streamer for Kagamian (:83/ws/display).\n"
        "\n"
        "Options:\n"
        "  --host HOST          Board hostname or IP (default: FACE_HOST or %s)\n"
        "  --port PORT          Display WebSocket port (default: %u; alias: --display-port)\n"
        "  --http-port PORT     Board HTTP port (default: %u)\n"
        "  --token TOKEN        Optional Bearer access token (or FACE_TOKEN env)\n"
        "  --demo               Stream animated native RGB24 demo frames\n"
        "  --image PATH         Stream local/HTTP(S) image or animated GIF\n"
        "  --video PATH         Stream live ffmpeg MJPEG frames from video/URL\n"
        "  --pip                Stream into PiP left viewport (656x540)\n"
        "  --fullscreen         Stream fullscreen (1024x600, default)\n"
        "  --width N            Override target frame width (16..1024)\n"
        "  --height N           Override target frame height (16..600)\n"
        "  --caption TEXT       Optional caption overlay text\n"
        "  --no-dismiss         Do not dismiss stream when user taps screen\n"
        "  --fps FLOAT          Target frames per second (default: 10)\n"
        "  --seconds FLOAT      Stream duration in seconds (default: 5; 0 = full video)\n"
        "  --max-frames N       Maximum number of frames to send (default: 0 = unlimited)\n"
        "  --loop               Loop video/image/demo continuously\n"
        "  --quality N          JPEG quality 20..95 (default: 72)\n"
        "  --timeout FLOAT      Socket timeout in seconds (default: 15)\n"
        "  --dry-run            Generate and validate VCSD frames offline without connecting\n"
        "  --json               Emit JSON summary (default)\n"
        "  -h, --help           Show this help message and exit\n",
        KAG_DEFAULT_HOST, (unsigned int)KAG_DEFAULT_DISPLAY_PORT,
        (unsigned int)KAG_DEFAULT_HTTP_PORT);
}

static bool parse_double_strict_s(const char *s, double min_v, double max_v, double *out) {
    if (!s || !s[0] || !out) return false;
    errno = 0;
    char *ep = NULL;
    double v = strtod(s, &ep);
    if (errno == ERANGE || ep == s || !ep || *ep != '\0' || !isfinite(v)) return false;
    if (v < min_v || v > max_v) return false;
    *out = v;
    return true;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    stream_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    const char *env_host = getenv("FACE_HOST");
    snprintf(opts.host, sizeof(opts.host), "%s",
             (env_host && env_host[0]) ? env_host : KAG_DEFAULT_HOST);
    opts.port = KAG_DEFAULT_DISPLAY_PORT;
    opts.http_port = KAG_DEFAULT_HTTP_PORT;
    const char *env_tok = getenv("FACE_TOKEN");
    if (env_tok && env_tok[0]) {
        snprintf(opts.token, sizeof(opts.token), "%s", env_tok);
    }
    opts.dismiss_on_touch = true;
    opts.fps = 10.0;
    opts.seconds = 5.0;
    opts.quality = 72;
    opts.timeout_s = 15.0;
    opts.json_out = true;

    int mode_count = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--host") == 0 && i + 1 < argc) {
            snprintf(opts.host, sizeof(opts.host), "%s", argv[++i]);
        } else if ((strcmp(arg, "--port") == 0 || strcmp(arg, "--display-port") == 0) && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p <= 0 || p > 65535) {
                fprintf(stderr, "face-stream: invalid --port\n");
                return 2;
            }
            opts.port = (uint16_t)p;
        } else if (strcmp(arg, "--http-port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p <= 0 || p > 65535) {
                fprintf(stderr, "face-stream: invalid --http-port\n");
                return 2;
            }
            opts.http_port = (uint16_t)p;
        } else if (strcmp(arg, "--token") == 0 && i + 1 < argc) {
            snprintf(opts.token, sizeof(opts.token), "%s", argv[++i]);
        } else if (strcmp(arg, "--demo") == 0) {
            opts.mode = MODE_DEMO;
            mode_count++;
        } else if (strcmp(arg, "--image") == 0 && i + 1 < argc) {
            opts.mode = MODE_IMAGE;
            snprintf(opts.source, sizeof(opts.source), "%s", argv[++i]);
            mode_count++;
        } else if (strcmp(arg, "--video") == 0 && i + 1 < argc) {
            opts.mode = MODE_VIDEO;
            snprintf(opts.source, sizeof(opts.source), "%s", argv[++i]);
            mode_count++;
        } else if (strcmp(arg, "--pip") == 0) {
            opts.pip = true;
        } else if (strcmp(arg, "--fullscreen") == 0) {
            opts.pip = false;
        } else if (strcmp(arg, "--width") == 0 && i + 1 < argc) {
            opts.width = atoi(argv[++i]);
        } else if (strcmp(arg, "--height") == 0 && i + 1 < argc) {
            opts.height = atoi(argv[++i]);
        } else if (strcmp(arg, "--caption") == 0 && i + 1 < argc) {
            snprintf(opts.caption, sizeof(opts.caption), "%s", argv[++i]);
        } else if (strcmp(arg, "--no-dismiss") == 0) {
            opts.dismiss_on_touch = false;
        } else if (strcmp(arg, "--fps") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (!parse_double_strict_s(v, 0.1, 60.0, &opts.fps)) {
                fprintf(stderr, "face-stream: invalid --fps '%s' (expected 0.1..60.0)\n", v);
                return 2;
            }
        } else if (strcmp(arg, "--seconds") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (!parse_double_strict_s(v, 0.0, 86400.0, &opts.seconds)) {
                fprintf(stderr, "face-stream: invalid --seconds '%s' (expected 0..86400)\n", v);
                return 2;
            }
            opts.seconds_set = true;
        } else if (strcmp(arg, "--max-frames") == 0 && i + 1 < argc) {
            opts.max_frames = atoi(argv[++i]);
            if (opts.max_frames < 0) opts.max_frames = 0;
        } else if (strcmp(arg, "--loop") == 0) {
            opts.loop = true;
        } else if (strcmp(arg, "--quality") == 0 && i + 1 < argc) {
            opts.quality = atoi(argv[++i]);
        } else if (strcmp(arg, "--timeout") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (!parse_double_strict_s(v, 0.1, 3600.0, &opts.timeout_s)) {
                fprintf(stderr, "face-stream: invalid --timeout '%s' (expected 0.1..3600)\n", v);
                return 2;
            }
        } else if (strcmp(arg, "--dry-run") == 0) {
            opts.dry_run = true;
        } else if (strcmp(arg, "--json") == 0) {
            opts.json_out = true;
        } else {
            fprintf(stderr, "face-stream: unknown or incomplete option '%s'\n", arg);
            print_usage(stderr);
            return 2;
        }
    }

    if (mode_count > 1) {
        fprintf(stderr, "face-stream: --demo, --image, and --video are mutually exclusive\n");
        return 2;
    }
    if (mode_count == 0) {
        if (opts.dry_run) {
            opts.mode = MODE_DEMO;
            if (!opts.seconds_set && opts.max_frames == 0) {
                opts.max_frames = 5;
            }
        } else {
            fprintf(stderr, "face-stream: one of --demo, --image PATH, or --video PATH is required\n");
            print_usage(stderr);
            return 2;
        }
    }

    return run_stream(&opts);
}
