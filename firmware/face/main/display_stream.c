/*
 * display_stream.c: hardware JPEG decoder + PPA scaler + PiP compositor for
 * live inbound display streaming (:83/ws/display).
 */
#include "display_stream.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_app.h"
#include "face_text.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "media_player.h"

#define TAG "disp_stream"

#define MAX_SRC_WIDTH           1920
#define MAX_SRC_HEIGHT          1088
#define MAX_DECODED_BYTES       (4u * 1024u * 1024u)
#define FB_BYTES                ((size_t)DISPLAY_STREAM_WIDTH * (size_t)DISPLAY_STREAM_HEIGHT * sizeof(uint16_t))

/* RGB565 packed helpers matching display/face_text byte order. */
static inline uint16_t pack_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline uint16_t blend_rgb565(uint16_t dst, uint16_t src, int alpha)
{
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

static inline int align_up(int v, int m)
{
    return ((v + m - 1) / m) * m;
}

static inline size_t align128(size_t v)
{
    return (v + 127u) & ~((size_t)127u);
}

/* Lock hierarchy: always acquire s_op_lock BEFORE s_fb_lock.
 * Core 1 (display_stream_copy_frame) acquires ONLY s_fb_lock with a short
 * timeout and never waits on JPEG decoding or PPA operations. */
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_op_lock;
static SemaphoreHandle_t s_fb_lock;

/* Guarded by s_op_lock */
static jpeg_decoder_handle_t s_jdec;
static ppa_client_handle_t s_ppa_fill;
static ppa_client_handle_t s_ppa_srm;
static uint8_t *s_jdec_in;
static size_t s_jdec_in_cap;
static uint16_t *s_jdec_out;
static size_t s_jdec_out_cap;
static uint16_t *s_work;

/* Guarded by s_fb_lock (with volatile mirrors for fast lock-free queries) */
static uint16_t *s_front;
static volatile bool s_active;
static volatile bool s_pip;
static bool s_front_pip;
static volatile bool s_has_frame;
static bool s_dismiss_on_touch;
static uint32_t s_frames;
static uint32_t s_dropped;
static int s_width;
static int s_height;
static int s_fps;
static uint32_t s_fps_count;
static int64_t s_fps_window_us;
static int64_t s_last_frame_us;
static char s_caption[128];

static void ensure_mutex(SemaphoreHandle_t *slot)
{
    if (*slot != NULL) return;
    SemaphoreHandle_t h = xSemaphoreCreateMutex();
    if (h == NULL) return;
    portENTER_CRITICAL(&s_init_mux);
    if (*slot == NULL) {
        *slot = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_init_mux);
    if (h != NULL) {
        vSemaphoreDelete(h);
    }
}

static bool ensure_locks(void)
{
    ensure_mutex(&s_op_lock);
    ensure_mutex(&s_fb_lock);
    return (s_op_lock != NULL && s_fb_lock != NULL);
}

static void record_drop(void)
{
    if (s_fb_lock == NULL) return;
    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    if (s_active) {
        s_dropped++;
    }
    xSemaphoreGive(s_fb_lock);
}

static void release_resources_locked(void)
{
    uint16_t *front_to_free = NULL;
    uint16_t *work_to_free = NULL;

    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    s_active = false;
    s_pip = false;
    s_front_pip = false;
    s_has_frame = false;
    s_dismiss_on_touch = false;
    front_to_free = s_front;
    work_to_free = s_work;
    s_front = NULL;
    s_work = NULL;
    s_fps = 0;
    s_fps_count = 0;
    s_fps_window_us = 0;
    s_last_frame_us = 0;
    s_caption[0] = '\0';
    xSemaphoreGive(s_fb_lock);

    if (front_to_free != NULL) {
        heap_caps_free(front_to_free);
    }
    if (work_to_free != NULL) {
        heap_caps_free(work_to_free);
    }
    if (s_jdec_out != NULL) {
        heap_caps_free(s_jdec_out);
        s_jdec_out = NULL;
        s_jdec_out_cap = 0;
    }
    if (s_jdec_in != NULL) {
        heap_caps_free(s_jdec_in);
        s_jdec_in = NULL;
        s_jdec_in_cap = 0;
    }
    if (s_ppa_srm != NULL) {
        (void)ppa_unregister_client(s_ppa_srm);
        s_ppa_srm = NULL;
    }
    if (s_ppa_fill != NULL) {
        (void)ppa_unregister_client(s_ppa_fill);
        s_ppa_fill = NULL;
    }
    if (s_jdec != NULL) {
        (void)jpeg_del_decoder_engine(s_jdec);
        s_jdec = NULL;
    }
}

esp_err_t display_stream_open(bool pip, bool dismiss_on_touch)
{
    if (!ensure_locks()) {
        return ESP_ERR_NO_MEM;
    }

    /* Quick reject before clearing mirror/media if already active. */
    if (s_active) {
        return ESP_ERR_INVALID_STATE;
    }

    (void)face_app_set_mirror(false);
    media_player_clear("display_stream");

    xSemaphoreTake(s_op_lock, portMAX_DELAY);
    if (s_active) {
        xSemaphoreGive(s_op_lock);
        return ESP_ERR_INVALID_STATE;
    }

    const size_t fb_alloc_bytes = align128(FB_BYTES);
    uint16_t *front = heap_caps_aligned_alloc(128, fb_alloc_bytes,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint16_t *work = heap_caps_aligned_alloc(128, fb_alloc_bytes,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (front == NULL || work == NULL) {
        if (front) heap_caps_free(front);
        if (work) heap_caps_free(work);
        xSemaphoreGive(s_op_lock);
        ESP_LOGE(TAG, "PSRAM alloc failed for display stream double-buffers");
        return ESP_ERR_NO_MEM;
    }
    memset(front, 0, fb_alloc_bytes);
    memset(work, 0, fb_alloc_bytes);

    const jpeg_decode_memory_alloc_cfg_t in_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
    };
    s_jdec_in = jpeg_alloc_decoder_mem(DISPLAY_STREAM_MAX_JPEG_BYTES, &in_cfg, &s_jdec_in_cap);
    if (s_jdec_in == NULL) {
        heap_caps_free(front);
        heap_caps_free(work);
        xSemaphoreGive(s_op_lock);
        ESP_LOGE(TAG, "DMA input buffer alloc failed");
        return ESP_ERR_NO_MEM;
    }

    const jpeg_decode_engine_cfg_t jcfg = {
        .intr_priority = 0,
        .timeout_ms = 120,
    };
    esp_err_t err = jpeg_new_decoder_engine(&jcfg, &s_jdec);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "jpeg_new_decoder_engine failed: %s", esp_err_to_name(err));
        heap_caps_free(s_jdec_in);
        s_jdec_in = NULL;
        s_jdec_in_cap = 0;
        heap_caps_free(front);
        heap_caps_free(work);
        xSemaphoreGive(s_op_lock);
        return err;
    }

    const ppa_client_config_t fill_cfg = {
        .oper_type = PPA_OPERATION_FILL,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_64,
    };
    if (ppa_register_client(&fill_cfg, &s_ppa_fill) != ESP_OK) {
        ESP_LOGW(TAG, "PPA fill unavailable; using CPU fallback");
        s_ppa_fill = NULL;
    }

    const ppa_client_config_t srm_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_64,
    };
    if (ppa_register_client(&srm_cfg, &s_ppa_srm) != ESP_OK) {
        ESP_LOGW(TAG, "PPA SRM unavailable; using CPU fallback");
        s_ppa_srm = NULL;
    }

    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    s_front = front;
    s_work = work;
    s_pip = pip;
    s_front_pip = pip;
    s_dismiss_on_touch = dismiss_on_touch;
    s_has_frame = false;
    s_frames = 0;
    s_dropped = 0;
    s_width = 0;
    s_height = 0;
    s_fps = 0;
    s_fps_count = 0;
    s_fps_window_us = 0;
    s_last_frame_us = 0;
    s_caption[0] = '\0';
    s_active = true;
    xSemaphoreGive(s_fb_lock);

    xSemaphoreGive(s_op_lock);
    face_app_wake();
    ESP_LOGI(TAG, "display stream opened (pip=%d dismiss=%d)", (int)pip, (int)dismiss_on_touch);
    return ESP_OK;
}

void display_stream_close(void)
{
    if (s_op_lock == NULL || s_fb_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_op_lock, portMAX_DELAY);
    const bool was_active = s_active || s_front != NULL || s_work != NULL ||
                            s_jdec != NULL || s_jdec_in != NULL || s_jdec_out != NULL ||
                            s_ppa_fill != NULL || s_ppa_srm != NULL;
    release_resources_locked();
    xSemaphoreGive(s_op_lock);
    if (was_active) {
        ESP_LOGI(TAG, "display stream closed; all PSRAM & HW handles released");
    }
}

void display_stream_configure(bool pip, bool dismiss_on_touch, const char *caption)
{
    if (!ensure_locks()) return;
    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    if (s_active) {
        s_pip = pip;
        s_dismiss_on_touch = dismiss_on_touch;
        if (caption != NULL) {
            snprintf(s_caption, sizeof(s_caption), "%s", caption);
        }
    }
    xSemaphoreGive(s_fb_lock);
}

bool display_stream_is_active(void)
{
    return s_active;
}

bool display_stream_has_frame(void)
{
    return s_active && s_has_frame;
}

bool display_stream_is_pip(void)
{
    return s_active && s_pip;
}

bool display_stream_handle_touch(void)
{
    if (!s_active || s_fb_lock == NULL) {
        return false;
    }
    bool should_dismiss = false;
    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    should_dismiss = (s_active && s_dismiss_on_touch);
    xSemaphoreGive(s_fb_lock);
    if (!should_dismiss) {
        return false;
    }
    ESP_LOGI(TAG, "display stream dismissed by touch");
    display_stream_close();
    return true;
}

static void draw_rect_border(uint16_t *fb, int x0, int y0, int x1, int y1,
                             int thickness, uint16_t col)
{
    for (int t = 0; t < thickness; t++) {
        const int lx = x0 + t;
        const int rx = x1 - 1 - t;
        const int ty = y0 + t;
        const int by = y1 - 1 - t;
        if (lx > rx || ty > by) break;
        if (ty >= 0 && ty < DISPLAY_STREAM_HEIGHT) {
            uint16_t *row = fb + (size_t)ty * (size_t)DISPLAY_STREAM_WIDTH;
            for (int x = (lx < 0 ? 0 : lx); x <= rx && x < DISPLAY_STREAM_WIDTH; x++) {
                row[x] = col;
            }
        }
        if (by >= 0 && by < DISPLAY_STREAM_HEIGHT) {
            uint16_t *row = fb + (size_t)by * (size_t)DISPLAY_STREAM_WIDTH;
            for (int x = (lx < 0 ? 0 : lx); x <= rx && x < DISPLAY_STREAM_WIDTH; x++) {
                row[x] = col;
            }
        }
        for (int y = (ty < 0 ? 0 : ty); y <= by && y < DISPLAY_STREAM_HEIGHT; y++) {
            uint16_t *row = fb + (size_t)y * (size_t)DISPLAY_STREAM_WIDTH;
            if (lx >= 0 && lx < DISPLAY_STREAM_WIDTH) row[lx] = col;
            if (rx >= 0 && rx < DISPLAY_STREAM_WIDTH) row[rx] = col;
        }
    }
}

static void draw_translucent_pill(uint16_t *fb, int x0, int y0, int x1, int y1,
                                  uint16_t bg_col, int bg_alpha,
                                  uint16_t bd_col, int bd_alpha)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > DISPLAY_STREAM_WIDTH) x1 = DISPLAY_STREAM_WIDTH;
    if (y1 > DISPLAY_STREAM_HEIGHT) y1 = DISPLAY_STREAM_HEIGHT;
    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)DISPLAY_STREAM_WIDTH;
        const bool edge_y = (y == y0 || y == y1 - 1);
        for (int x = x0; x < x1; x++) {
            /* Subtle 1px chamfered corners */
            if (edge_y && (x == x0 || x == x1 - 1)) continue;
            const bool edge = edge_y || x == x0 || x == x1 - 1;
            row[x] = edge ? blend_rgb565(row[x], bd_col, bd_alpha)
                          : blend_rgb565(row[x], bg_col, bg_alpha);
        }
    }
}

static int count_utf8_glyphs(const char *s)
{
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if ((*p & 0xC0u) != 0x80u) {
            n++;
        }
    }
    return n;
}

static size_t utf8_seq_len(unsigned char lead)
{
    if (lead < 0x80u) return 1u;
    if ((lead & 0xE0u) == 0xC0u) return 2u;
    if ((lead & 0xF0u) == 0xE0u) return 3u;
    if ((lead & 0xF8u) == 0xF0u) return 4u;
    return 1u;
}

static void truncate_utf8_glyphs(char *dst, size_t cap, const char *src, int max_glyphs)
{
    if (cap == 0) return;
    if (max_glyphs <= 0 || src == NULL) {
        dst[0] = '\0';
        return;
    }
    const int total = count_utf8_glyphs(src);
    const bool ellipsis = (total > max_glyphs && max_glyphs > 3);
    const int keep = (total > max_glyphs) ? (ellipsis ? (max_glyphs - 3) : max_glyphs) : total;
    const size_t reserve = ellipsis ? 4u : 1u; /* "..." + NUL, or NUL */

    size_t w = 0;
    int g = 0;
    const unsigned char *p = (const unsigned char *)src;
    bool truncated = (total > max_glyphs);
    while (*p != '\0' && g < keep) {
        size_t slen = utf8_seq_len(*p);
        /* Ensure the source actually contains all continuation bytes. */
        size_t avail = 1u;
        while (avail < slen && (p[avail] & 0xC0u) == 0x80u) {
            avail++;
        }
        if (w + avail + reserve > cap) {
            truncated = true;
            break;
        }
        memcpy(dst + w, p, avail);
        w += avail;
        p += avail;
        g++;
    }
    if (truncated && max_glyphs > 3 && w + 4u <= cap) {
        dst[w++] = '.';
        dst[w++] = '.';
        dst[w++] = '.';
    }
    dst[w] = '\0';
}

static void draw_caption_overlay(uint16_t *fb, int vp_x, int vp_y, int vp_w, int vp_h,
                                 const char *caption, bool reserve_bottom_hint)
{
    if (caption == NULL || caption[0] == '\0') return;

    const int max_pill_w = vp_w - 24;
    if (max_pill_w < 64) return;

    const int glyphs = count_utf8_glyphs(caption);
    const int scale = (glyphs * 16 + 32 <= max_pill_w) ? 2 : 1;
    const int glyph_w = 8 * scale;
    const int glyph_h = 16 * scale;
    const int pad_x = (scale == 2) ? 16 : 12;
    const int pad_y = (scale == 2) ? 8 : 6;
    const int max_chars = (max_pill_w - 2 * pad_x) / glyph_w;

    char line[128];
    truncate_utf8_glyphs(line, sizeof(line), caption, max_chars);
    const int vis_glyphs = count_utf8_glyphs(line);
    if (vis_glyphs <= 0) return;

    const int text_w = vis_glyphs * glyph_w;
    const int pill_w = text_w + 2 * pad_x;
    const int pill_h = glyph_h + 2 * pad_y;
    const int px0 = vp_x + (vp_w - pill_w) / 2;
    const int py1 = vp_y + vp_h - (reserve_bottom_hint ? 42 : 12);
    const int py0 = py1 - pill_h;

    const uint16_t bg = pack_rgb565(12, 18, 32);
    const uint16_t bd = pack_rgb565(72, 118, 176);
    draw_translucent_pill(fb, px0, py0, px0 + pill_w, py1, bg, 205, bd, 210);
    face_text_draw_str(fb, DISPLAY_STREAM_WIDTH, DISPLAY_STREAM_HEIGHT,
                       px0 + pad_x + 1, py0 + pad_y + 1, line, scale, 0x080C14u, 220);
    face_text_draw_str(fb, DISPLAY_STREAM_WIDTH, DISPLAY_STREAM_HEIGHT,
                       px0 + pad_x, py0 + pad_y, line, scale, 0xF8FAFCu, 248);
}

static void draw_dismiss_hint(uint16_t *fb, bool use_pip)
{
    static const char k_hint[] = "TAP TO EXIT";
    const int text_w = (int)(sizeof(k_hint) - 1u) * 8;
    const int pill_w = text_w + 24;
    const int pill_h = 24;
    int px0, py0;
    if (use_pip) {
        /* Place cleanly in the #0B1020 bottom margin beneath the left viewport. */
        px0 = DISPLAY_STREAM_PIP_X + (DISPLAY_STREAM_PIP_W - pill_w) / 2;
        py0 = DISPLAY_STREAM_PIP_Y + DISPLAY_STREAM_PIP_H + 4;
    } else {
        px0 = (DISPLAY_STREAM_WIDTH - pill_w) / 2;
        py0 = DISPLAY_STREAM_HEIGHT - 32;
    }
    const uint16_t bg = pack_rgb565(10, 16, 28);
    const uint16_t bd = pack_rgb565(56, 132, 188);
    draw_translucent_pill(fb, px0, py0, px0 + pill_w, py0 + pill_h, bg, 185, bd, 190);
    face_text_draw_str(fb, DISPLAY_STREAM_WIDTH, DISPLAY_STREAM_HEIGHT,
                       px0 + 12, py0 + 4, k_hint, 1, 0xCBD5E1u, 225);
}

static void cpu_fill_rect(uint16_t *fb, int x0, int y0, int w, int h, uint16_t col)
{
    for (int y = y0; y < y0 + h && y < DISPLAY_STREAM_HEIGHT; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)DISPLAY_STREAM_WIDTH + x0;
        for (int x = 0; x < w; x++) {
            row[x] = col;
        }
    }
}

static void cpu_scale_blit(uint16_t *dst_fb, int vp_x, int vp_y, int vp_w, int vp_h,
                           const uint16_t *src, int src_w, int src_h, int src_stride)
{
    int dw, dh;
    if ((int64_t)src_w * (int64_t)vp_h >= (int64_t)vp_w * (int64_t)src_h) {
        dw = vp_w;
        dh = (int)(((int64_t)src_h * (int64_t)vp_w + (src_w / 2)) / src_w);
    } else {
        dh = vp_h;
        dw = (int)(((int64_t)src_w * (int64_t)vp_h + (src_h / 2)) / src_h);
    }
    if (dw < 1) dw = 1;
    if (dw > vp_w) dw = vp_w;
    if (dh < 1) dh = 1;
    if (dh > vp_h) dh = vp_h;

    const int ox = vp_x + (vp_w - dw) / 2;
    const int oy = vp_y + (vp_h - dh) / 2;

    if (dw == src_w && dh == src_h) {
        for (int y = 0; y < dh; y++) {
            memcpy(dst_fb + (size_t)(oy + y) * (size_t)DISPLAY_STREAM_WIDTH + ox,
                   src + (size_t)y * (size_t)src_stride,
                   (size_t)dw * sizeof(uint16_t));
        }
        return;
    }

    const uint32_t x_step = (uint32_t)(((uint64_t)src_w << 16) / (uint32_t)dw);
    const uint32_t y_step = (uint32_t)(((uint64_t)src_h << 16) / (uint32_t)dh);
    uint32_t sy_fp = 0;
    for (int y = 0; y < dh; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= src_h) sy = src_h - 1;
        const uint16_t *srow = src + (size_t)sy * (size_t)src_stride;
        uint16_t *drow = dst_fb + (size_t)(oy + y) * (size_t)DISPLAY_STREAM_WIDTH + ox;
        uint32_t sx_fp = 0;
        for (int x = 0; x < dw; x++) {
            int sx = (int)(sx_fp >> 16);
            if (sx >= src_w) sx = src_w - 1;
            drow[x] = srow[sx];
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }
}

esp_err_t display_stream_push_jpeg(const uint8_t *jpeg, size_t len,
                                   bool has_mode, bool pip, bool dismiss_on_touch)
{
    if (!ensure_locks() || !s_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (jpeg == NULL || len < 4u || jpeg[0] != 0xFFu || jpeg[1] != 0xD8u) {
        record_drop();
        return ESP_ERR_INVALID_ARG;
    }
    if (len > DISPLAY_STREAM_MAX_JPEG_BYTES) {
        record_drop();
        return ESP_ERR_INVALID_SIZE;
    }

    xSemaphoreTake(s_op_lock, portMAX_DELAY);
    if (!s_active || s_jdec == NULL || s_jdec_in == NULL || s_work == NULL) {
        xSemaphoreGive(s_op_lock);
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    if (has_mode) {
        s_pip = pip;
        s_dismiss_on_touch = dismiss_on_touch;
    }
    const bool use_pip = s_pip;
    const bool use_dismiss = s_dismiss_on_touch;
    char caption_copy[sizeof(s_caption)];
    memcpy(caption_copy, s_caption, sizeof(caption_copy));
    xSemaphoreGive(s_fb_lock);

    face_app_wake();

    jpeg_decode_picture_info_t info = { 0 };
    esp_err_t err = jpeg_decoder_get_info(jpeg, (uint32_t)len, &info);
    if (err != ESP_OK || info.width == 0 || info.height == 0 ||
        info.width > MAX_SRC_WIDTH || info.height > MAX_SRC_HEIGHT) {
        record_drop();
        xSemaphoreGive(s_op_lock);
        return (err == ESP_OK) ? ESP_ERR_INVALID_SIZE : err;
    }

    const int src_w = (int)info.width;
    const int src_h = (int)info.height;
    int mcux = 16;
    int mcuy = 16;
    if (info.sample_method == JPEG_DOWN_SAMPLING_YUV422) {
        mcux = 16;
        mcuy = 8;
    } else if (info.sample_method == JPEG_DOWN_SAMPLING_YUV444 ||
               info.sample_method == JPEG_DOWN_SAMPLING_GRAY) {
        mcux = 8;
        mcuy = 8;
    }
    const int pw = align_up(src_w, mcux);
    const int ph = align_up(src_h, mcuy);
    const size_t alloc_out = (size_t)align_up(src_w, 16) * (size_t)align_up(src_h, 16) * sizeof(uint16_t);
    if (alloc_out > MAX_DECODED_BYTES) {
        record_drop();
        xSemaphoreGive(s_op_lock);
        return ESP_ERR_INVALID_SIZE;
    }

    if (s_jdec_out == NULL || s_jdec_out_cap < alloc_out) {
        if (s_jdec_out != NULL) {
            heap_caps_free(s_jdec_out);
            s_jdec_out = NULL;
            s_jdec_out_cap = 0;
        }
        const jpeg_decode_memory_alloc_cfg_t out_cfg = {
            .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
        };
        s_jdec_out = jpeg_alloc_decoder_mem(alloc_out, &out_cfg, &s_jdec_out_cap);
        if (s_jdec_out == NULL) {
            record_drop();
            xSemaphoreGive(s_op_lock);
            return ESP_ERR_NO_MEM;
        }
    }

    if (len > s_jdec_in_cap) {
        record_drop();
        xSemaphoreGive(s_op_lock);
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(s_jdec_in, jpeg, len);
    const jpeg_decode_cfg_t dec_cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t decoded_bytes = 0;
    err = jpeg_decoder_process(s_jdec, &dec_cfg, s_jdec_in, (uint32_t)len,
                               (uint8_t *)s_jdec_out, (uint32_t)s_jdec_out_cap,
                               &decoded_bytes);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HW JPEG decode failed (%dx%d, %u B): %s",
                 src_w, src_h, (unsigned)len, esp_err_to_name(err));
        record_drop();
        xSemaphoreGive(s_op_lock);
        return err;
    }

    const int vp_x = use_pip ? DISPLAY_STREAM_PIP_X : 0;
    const int vp_y = use_pip ? DISPLAY_STREAM_PIP_Y : 0;
    const int vp_w = use_pip ? DISPLAY_STREAM_PIP_W : DISPLAY_STREAM_WIDTH;
    const int vp_h = use_pip ? DISPLAY_STREAM_PIP_H : DISPLAY_STREAM_HEIGHT;

    /* Quantize aspect-fit scale down to 1/16 steps matching ESP32-P4 PPA SRM. */
    const int qx = (vp_w * 16) / src_w;
    const int qy = (vp_h * 16) / src_h;
    int scale_q16 = (qx < qy) ? qx : qy;
    if (scale_q16 > 255 * 16) scale_q16 = 255 * 16;

    bool used_ppa = false;
    const bool fb_aligned = ((((uintptr_t)s_work & 127u) == 0) && ((FB_BYTES & 127u) == 0));

    if (s_ppa_fill != NULL && s_ppa_srm != NULL && fb_aligned &&
        scale_q16 >= 1 && (((uintptr_t)s_jdec_out & 63u) == 0)) {
        const uint32_t s_int = (uint32_t)(scale_q16 / 16);
        const uint32_t s_frag = (uint32_t)(scale_q16 % 16);
        const int dw = (int)(s_int * (uint32_t)src_w + (s_frag * (uint32_t)src_w) / 16u);
        const int dh = (int)(s_int * (uint32_t)src_h + (s_frag * (uint32_t)src_h) / 16u);
        if (dw > 0 && dh > 0 && dw <= vp_w && dh <= vp_h) {
            const int ox = vp_x + (vp_w - dw) / 2;
            const int oy = vp_y + (vp_h - dh) / 2;
            bool fill_ok = true;

            /* Skip redundant background fill only on exact-fit fullscreen frames. */
            if (use_pip || dw < vp_w || dh < vp_h) {
                const ppa_fill_oper_config_t bg_fill = {
                    .out = {
                        .buffer = s_work,
                        .buffer_size = (uint32_t)FB_BYTES,
                        .pic_w = DISPLAY_STREAM_WIDTH,
                        .pic_h = DISPLAY_STREAM_HEIGHT,
                        .block_offset_x = 0,
                        .block_offset_y = 0,
                        .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
                    },
                    .fill_block_w = DISPLAY_STREAM_WIDTH,
                    .fill_block_h = DISPLAY_STREAM_HEIGHT,
                    .fill_argb_color = {
                        .a = 255,
                        .r = use_pip ? 11 : 16,
                        .g = use_pip ? 16 : 20,
                        .b = use_pip ? 32 : 30,
                    },
                    .mode = PPA_TRANS_MODE_BLOCKING,
                };
                fill_ok = (ppa_do_fill(s_ppa_fill, &bg_fill) == ESP_OK);
            }

            /* In PiP mode, fill left viewport letterbox background (#10141E) when needed. */
            if (fill_ok && use_pip && (dw < vp_w || dh < vp_h)) {
                const ppa_fill_oper_config_t vp_fill = {
                    .out = {
                        .buffer = s_work,
                        .buffer_size = (uint32_t)FB_BYTES,
                        .pic_w = DISPLAY_STREAM_WIDTH,
                        .pic_h = DISPLAY_STREAM_HEIGHT,
                        .block_offset_x = (uint32_t)vp_x,
                        .block_offset_y = (uint32_t)vp_y,
                        .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
                    },
                    .fill_block_w = (uint32_t)vp_w,
                    .fill_block_h = (uint32_t)vp_h,
                    .fill_argb_color = { .a = 255, .r = 16, .g = 20, .b = 30 },
                    .mode = PPA_TRANS_MODE_BLOCKING,
                };
                fill_ok = (ppa_do_fill(s_ppa_fill, &vp_fill) == ESP_OK);
            }

            if (fill_ok) {
                const float scale_f = (float)scale_q16 * 0.0625f;
                const ppa_srm_oper_config_t srm_op = {
                    .in = {
                        .buffer = s_jdec_out,
                        .pic_w = (uint32_t)pw,
                        .pic_h = (uint32_t)ph,
                        .block_w = (uint32_t)src_w,
                        .block_h = (uint32_t)src_h,
                        .block_offset_x = 0,
                        .block_offset_y = 0,
                        .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    },
                    .out = {
                        .buffer = s_work,
                        .buffer_size = (uint32_t)FB_BYTES,
                        .pic_w = DISPLAY_STREAM_WIDTH,
                        .pic_h = DISPLAY_STREAM_HEIGHT,
                        .block_offset_x = (uint32_t)ox,
                        .block_offset_y = (uint32_t)oy,
                        .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    },
                    .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
                    .scale_x = scale_f,
                    .scale_y = scale_f,
                    .mode = PPA_TRANS_MODE_BLOCKING,
                };
                used_ppa = (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_op) == ESP_OK);
            }
        }
    }

    if (!used_ppa) {
        const uint16_t outer_bg = use_pip ? pack_rgb565(11, 16, 32) : pack_rgb565(16, 20, 30);
        cpu_fill_rect(s_work, 0, 0, DISPLAY_STREAM_WIDTH, DISPLAY_STREAM_HEIGHT, outer_bg);
        if (use_pip) {
            cpu_fill_rect(s_work, vp_x, vp_y, vp_w, vp_h, pack_rgb565(16, 20, 30));
        }
        cpu_scale_blit(s_work, vp_x, vp_y, vp_w, vp_h, s_jdec_out, src_w, src_h, pw);
    }

    /* Draw borders, caption, and dismiss hint AFTER PPA DMA finishes so CPU
     * writes are never discarded by PPA M2C cache invalidation. */
    if (use_pip) {
        const uint16_t vp_border = pack_rgb565(56, 86, 128);
        const uint16_t face_border = pack_rgb565(46, 72, 108);
        /* 2px subtle border around the 656x540 left viewport (outside viewport). */
        draw_rect_border(s_work,
                         DISPLAY_STREAM_PIP_X - 2,
                         DISPLAY_STREAM_PIP_Y - 2,
                         DISPLAY_STREAM_PIP_X + DISPLAY_STREAM_PIP_W + 2,
                         DISPLAY_STREAM_PIP_Y + DISPLAY_STREAM_PIP_H + 2,
                         2, vp_border);
        /* 2px subtle border strictly outside the 320x320 right PiP face panel. */
        draw_rect_border(s_work,
                         DISPLAY_STREAM_PIP_FACE_X - 2,
                         DISPLAY_STREAM_PIP_FACE_Y - 2,
                         DISPLAY_STREAM_PIP_FACE_X + DISPLAY_STREAM_PIP_FACE_W + 2,
                         DISPLAY_STREAM_PIP_FACE_Y + DISPLAY_STREAM_PIP_FACE_H + 2,
                         2, face_border);
    }

    if (caption_copy[0] != '\0') {
        draw_caption_overlay(s_work, vp_x, vp_y, vp_w, vp_h, caption_copy,
                             (!use_pip && use_dismiss));
    }
    if (use_dismiss) {
        draw_dismiss_hint(s_work, use_pip);
    }

    const int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    if (s_active && s_front != NULL && s_work != NULL) {
        uint16_t *tmp = s_front;
        s_front = s_work;
        s_work = tmp;
        s_front_pip = use_pip;
        s_has_frame = true;
        s_frames++;
        s_width = src_w;
        s_height = src_h;
        s_last_frame_us = now_us;
        s_fps_count++;
        if (s_fps_window_us == 0) {
            s_fps_window_us = now_us;
        } else {
            const int64_t elapsed = now_us - s_fps_window_us;
            if (elapsed >= 1000000LL) {
                s_fps = (int)((s_fps_count * 1000000LL + elapsed / 2) / elapsed);
                s_fps_count = 0;
                s_fps_window_us = now_us;
            }
        }
    }
    xSemaphoreGive(s_fb_lock);

    xSemaphoreGive(s_op_lock);
    return ESP_OK;
}

bool display_stream_copy_frame(uint16_t *dst_fb, int w, int h, bool *is_pip_out)
{
    if (is_pip_out != NULL) {
        *is_pip_out = false;
    }
    if (!s_active || dst_fb == NULL ||
        w != DISPLAY_STREAM_WIDTH || h != DISPLAY_STREAM_HEIGHT || s_fb_lock == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_fb_lock, pdMS_TO_TICKS(5)) != pdTRUE) {
        return false;
    }
    if (!s_active || !s_has_frame || s_front == NULL) {
        xSemaphoreGive(s_fb_lock);
        return false;
    }

    const bool pip = s_front_pip;
    if (is_pip_out != NULL) {
        *is_pip_out = pip;
    }

    if (!pip) {
        memcpy(dst_fb, s_front, FB_BYTES);
    } else {
        /* Copy left viewport 656x540 @ (20,30), #0B1020 background & border frames,
         * leaving right panel x=688..1008, y=140..460 untouched for Core 1's PiP face. */
        const int face_x0 = DISPLAY_STREAM_PIP_FACE_X;
        const int face_x1 = DISPLAY_STREAM_PIP_FACE_X + DISPLAY_STREAM_PIP_FACE_W;
        const int face_y0 = DISPLAY_STREAM_PIP_FACE_Y;
        const int face_y1 = DISPLAY_STREAM_PIP_FACE_Y + DISPLAY_STREAM_PIP_FACE_H;

        /* Top rows above the right PiP face panel. */
        memcpy(dst_fb, s_front, (size_t)face_y0 * (size_t)w * sizeof(uint16_t));

        /* Middle band: copy columns [0, 688) and [1008, 1024), skip [688, 1008). */
        const size_t left_bytes = (size_t)face_x0 * sizeof(uint16_t);
        const size_t right_bytes = (size_t)(w - face_x1) * sizeof(uint16_t);
        for (int y = face_y0; y < face_y1; y++) {
            const size_t row_off = (size_t)y * (size_t)w;
            memcpy(dst_fb + row_off, s_front + row_off, left_bytes);
            if (right_bytes > 0) {
                memcpy(dst_fb + row_off + face_x1, s_front + row_off + face_x1, right_bytes);
            }
        }

        /* Bottom rows below the right PiP face panel. */
        memcpy(dst_fb + (size_t)face_y1 * (size_t)w,
               s_front + (size_t)face_y1 * (size_t)w,
               (size_t)(h - face_y1) * (size_t)w * sizeof(uint16_t));
    }

    xSemaphoreGive(s_fb_lock);
    return true;
}

void display_stream_get_stats(display_stream_stats_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_fb_lock == NULL) return;

    const int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    out->active = s_active;
    out->pip = s_pip;
    out->dismiss_on_touch = s_dismiss_on_touch;
    out->frames = s_frames;
    out->dropped = s_dropped;
    out->width = s_width;
    out->height = s_height;
    int fps = s_fps;
    if (s_active) {
        if (s_last_frame_us > 0 && (now_us - s_last_frame_us) > 2000000LL) {
            fps = 0;
        } else if (fps == 0 && s_fps_count >= 2 && s_fps_window_us > 0) {
            const int64_t elapsed = now_us - s_fps_window_us;
            if (elapsed >= 200000LL) {
                fps = (int)((s_fps_count * 1000000LL + elapsed / 2) / elapsed);
            }
        }
    } else {
        fps = 0;
    }
    out->fps = fps;
    snprintf(out->caption, sizeof(out->caption), "%s", s_caption);
    xSemaphoreGive(s_fb_lock);
}
