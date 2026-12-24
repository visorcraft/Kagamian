/*
 * media_player: ephemeral PSRAM JPEG, VCAF (HW JPEG stream), and GIF player.
 */
#include "media_player.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display_stream.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_app.h"
#include "face_gif.h"
#include "face_proto.h"
#include "face_text.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "media"

typedef enum {
    MEDIA_NONE = 0,
    MEDIA_JPEG,
    MEDIA_VCAF,
    MEDIA_GIF,
} media_kind_t;

typedef struct {
    uint32_t offset;
    uint32_t length;
    uint16_t delay_ms;
} vcaf_entry_t;

static SemaphoreHandle_t s_lock;
static jpeg_decoder_handle_t s_jdec;
static ppa_client_handle_t s_ppa_fill;
static ppa_client_handle_t s_ppa_srm;
static face_text_sprite_t s_caption_sprite;
static media_done_cb_t s_done_cb;

static volatile bool s_active;
static volatile bool s_pip;
static media_kind_t s_kind;
static uint8_t *s_raw_data;
static size_t s_raw_len;
static uint8_t *s_jdec_in;
static size_t s_jdec_in_cap;
static uint16_t *s_rgb565;
static size_t s_rgb565_cap;
static int s_width;
static int s_height;
static int s_stride_px;

static vcaf_entry_t *s_vcaf_entries;
static int s_frame_count;
static int s_frame_index;
static face_gif_t s_gif;
static bool s_gif_open;

static int64_t s_started_us;
static int64_t s_expires_us;
static int64_t s_next_frame_us;
static bool s_dismiss_on_touch;
static size_t s_total_psram_bytes;

static char s_caption[220];
static char s_after_face[24];
static uint32_t s_after_ms;
static char s_after_say[220];

static void *psram_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(bytes);
}

static void psram_free(void *p)
{
    free(p);
}

static inline uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int align_up(int v, int m)
{
    return ((v + m - 1) / m) * m;
}

static inline int align16(int v)
{
    return align_up(v, 16);
}

static int jpeg_mcu_stride(const jpeg_decode_picture_info_t *info)
{
    int mcux = 16;
    if (info->sample_method == JPEG_DOWN_SAMPLING_YUV444 ||
        info->sample_method == JPEG_DOWN_SAMPLING_GRAY) {
        mcux = 8;
    }
    return align_up((int)info->width, mcux);
}

esp_err_t media_player_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) return ESP_ERR_NO_MEM;
    }
    if (s_jdec == NULL) {
        const jpeg_decode_engine_cfg_t cfg = {
            .intr_priority = 0,
            .timeout_ms = 120,
        };
        const esp_err_t err = jpeg_new_decoder_engine(&cfg, &s_jdec);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "jpeg decoder init failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    face_text_sprite_init(&s_caption_sprite);
    if (s_ppa_fill == NULL) {
        const ppa_client_config_t fill_cfg = {
            .oper_type = PPA_OPERATION_FILL,
            .max_pending_trans_num = 1,
            .data_burst_length = PPA_DATA_BURST_LENGTH_64,
        };
        if (ppa_register_client(&fill_cfg, &s_ppa_fill) != ESP_OK) {
            ESP_LOGW(TAG, "PPA fill unavailable; using CPU fallback");
            s_ppa_fill = NULL;
        }
    }
    if (s_ppa_srm == NULL) {
        const ppa_client_config_t srm_cfg = {
            .oper_type = PPA_OPERATION_SRM,
            .max_pending_trans_num = 1,
            .data_burst_length = PPA_DATA_BURST_LENGTH_64,
        };
        if (ppa_register_client(&srm_cfg, &s_ppa_srm) != ESP_OK) {
            ESP_LOGW(TAG, "PPA SRM unavailable; using CPU fallback");
            s_ppa_srm = NULL;
        }
    }
    return ESP_OK;
}

void media_player_set_done_callback(media_done_cb_t cb)
{
    s_done_cb = cb;
}

static void release_locked(void)
{
    if (s_gif_open) {
        face_gif_close(&s_gif);
        s_gif_open = false;
    }
    if (s_vcaf_entries != NULL) {
        free(s_vcaf_entries);
        s_vcaf_entries = NULL;
    }
    if (s_rgb565 != NULL) {
        heap_caps_free(s_rgb565);
        s_rgb565 = NULL;
        s_rgb565_cap = 0;
    }
    if (s_jdec_in != NULL) {
        heap_caps_free(s_jdec_in);
        s_jdec_in = NULL;
        s_jdec_in_cap = 0;
    }
    if (s_raw_data != NULL) {
        free(s_raw_data);
        s_raw_data = NULL;
        s_raw_len = 0;
    }
    face_text_sprite_free(&s_caption_sprite);
    s_active = false;
    s_pip = false;
    s_kind = MEDIA_NONE;
    s_width = 0;
    s_height = 0;
    s_stride_px = 0;
    s_frame_count = 0;
    s_frame_index = 0;
    s_total_psram_bytes = 0;
    s_caption[0] = '\0';
}

static void fire_after_and_done(const char *reason, const char *after_face,
                                uint32_t after_ms, const char *after_say)
{
    const bool apply_after = (strcmp(reason, "expired") == 0 || strcmp(reason, "touched") == 0);
    if (apply_after && after_face != NULL && after_face[0] != '\0') {
        (void)face_app_express(after_face, 1.0f, after_ms, false);
    }
    if (apply_after && after_say != NULL && after_say[0] != '\0') {
        face_app_say(after_say, after_ms ? after_ms : 4000u, FACE_TEXT_BUBBLE, NULL, true);
    }
    if (s_done_cb != NULL) {
        s_done_cb(reason);
    }
}

void media_player_clear(const char *reason)
{
    if (s_lock == NULL) return;
    char after_face[24] = { 0 };
    uint32_t after_ms = 0;
    char after_say[220] = { 0 };
    bool was_active = false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        was_active = true;
        snprintf(after_face, sizeof(after_face), "%s", s_after_face);
        after_ms = s_after_ms;
        snprintf(after_say, sizeof(after_say), "%s", s_after_say);
        release_locked();
    }
    s_after_face[0] = '\0';
    s_after_say[0] = '\0';
    s_after_ms = 0;
    xSemaphoreGive(s_lock);

    if (was_active) {
        ESP_LOGI(TAG, "media cleared (%s); PSRAM released", reason ? reason : "done");
        fire_after_and_done(reason ? reason : "cleared", after_face, after_ms, after_say);
    }
}

bool media_player_handle_touch(void)
{
    if (s_lock == NULL) return false;
    bool dismiss = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    dismiss = (s_active && s_dismiss_on_touch);
    xSemaphoreGive(s_lock);
    if (!dismiss) return false;
    media_player_clear("touched");
    return true;
}

static esp_err_t decode_jpeg_frame_locked(const uint8_t *src, size_t src_len, uint32_t *out_bytes)
{
    if (s_jdec == NULL || s_jdec_in == NULL || s_rgb565 == NULL || src_len > s_jdec_in_cap) {
        return ESP_ERR_INVALID_STATE;
    }
    jpeg_decode_picture_info_t info = { 0 };
    if (jpeg_decoder_get_info(src, (uint32_t)src_len, &info) == ESP_OK &&
        info.width > 0 && info.height > 0) {
        s_stride_px = jpeg_mcu_stride(&info);
    }
    memcpy(s_jdec_in, src, src_len);
    const jpeg_decode_cfg_t cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t decoded = 0;
    const esp_err_t err = jpeg_decoder_process(s_jdec, &cfg, s_jdec_in, (uint32_t)src_len,
                                               (uint8_t *)s_rgb565, (uint32_t)s_rgb565_cap,
                                               &decoded);
    if (out_bytes) *out_bytes = decoded;
    return err;
}

esp_err_t media_player_show(uint8_t *psram_data, size_t len, uint32_t duration_ms,
                            const char *caption, const char *after_face,
                            uint32_t after_ms, const char *after_say,
                            bool dismiss_on_touch)
{
    return media_player_show_ex(psram_data, len, duration_ms, caption, after_face,
                                after_ms, after_say, dismiss_on_touch, false);
}

esp_err_t media_player_show_ex(uint8_t *psram_data, size_t len, uint32_t duration_ms,
                               const char *caption, const char *after_face,
                               uint32_t after_ms, const char *after_say,
                               bool dismiss_on_touch, bool pip)
{
    if (s_lock == NULL || s_jdec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (psram_data == NULL || len < 12 || len > MEDIA_MAX_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (duration_ms < 250) duration_ms = 5000;
    if (duration_ms > 120000) duration_ms = 120000;

    /* Pre-validate container BEFORE stopping mirror or releasing active media (F05, F22). */
    bool is_vcaf = (memcmp(psram_data, "VCAF", 4) == 0);
    bool is_jpeg = (psram_data[0] == 0xFF && psram_data[1] == 0xD8);
    bool is_gif  = (memcmp(psram_data, "GIF87a", 6) == 0 || memcmp(psram_data, "GIF89a", 6) == 0);
    if (!is_vcaf && !is_jpeg && !is_gif) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (is_vcaf) {
        int vw = 0, vh = 0, vc = 0;
        if (face_proto_validate_vcaf_header(psram_data, len, &vw, &vh, &vc) != 0) {
            return ESP_ERR_INVALID_SIZE;
        }
        const int vpw = align16(vw);
        const int vph = align16(vh);
        for (int i = 0; i < vc; i++) {
            const uint8_t *e = psram_data + 12u + (size_t)i * 12u;
            const uint32_t off = read_le32(e);
            const uint32_t flen = read_le32(e + 4);
            jpeg_decode_picture_info_t info = { 0 };
            if (jpeg_decoder_get_info(psram_data + off, flen, &info) != ESP_OK ||
                info.width == 0 || info.height == 0 ||
                (int)info.width > vpw || (int)info.height > vph) {
                return ESP_ERR_INVALID_SIZE;
            }
        }
    } else if (is_jpeg) {
        jpeg_decode_picture_info_t info = { 0 };
        esp_err_t ierr = jpeg_decoder_get_info(psram_data, (uint32_t)len, &info);
        if (ierr != ESP_OK || info.width == 0 || info.height == 0 ||
            info.width > 1024 || info.height > 600) {
            return (ierr == ESP_OK) ? ESP_ERR_INVALID_SIZE : ierr;
        }
    }

    (void)face_app_set_mirror(false);
    display_stream_close();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    release_locked();

    esp_err_t err = ESP_OK;
    int64_t now = esp_timer_get_time();

    if (is_vcaf) {
        const int w = (int)read_le16(psram_data + 4);
        const int h = (int)read_le16(psram_data + 6);
        const int count = (int)read_le16(psram_data + 8);
        const size_t table_end = 12u + (size_t)count * 12u;
        vcaf_entry_t *entries = malloc((size_t)count * sizeof(vcaf_entry_t));
        if (entries == NULL) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
        size_t max_frame = 0;
        for (int i = 0; i < count; i++) {
            const uint8_t *e = psram_data + 12u + (size_t)i * 12u;
            const uint32_t off = read_le32(e);
            const uint32_t flen = read_le32(e + 4);
            const uint16_t dms = read_le16(e + 8);
            if (flen == 0u || (size_t)off < table_end || (size_t)off > len ||
                (size_t)flen > len - (size_t)off) {
                free(entries);
                err = ESP_ERR_INVALID_SIZE;
                goto fail;
            }
            entries[i].offset = off;
            entries[i].length = flen;
            entries[i].delay_ms = (dms < 25) ? 80 : dms;
            if (flen > max_frame) max_frame = flen;
        }

        const int pw = align16(w);
        const int ph = align16(h);
        const jpeg_decode_memory_alloc_cfg_t in_cfg = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
        const jpeg_decode_memory_alloc_cfg_t out_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
        s_jdec_in = jpeg_alloc_decoder_mem(max_frame, &in_cfg, &s_jdec_in_cap);
        s_rgb565 = jpeg_alloc_decoder_mem((size_t)pw * (size_t)ph * 2u, &out_cfg, &s_rgb565_cap);
        if (s_jdec_in == NULL || s_rgb565 == NULL) {
            free(entries);
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
        s_vcaf_entries = entries;
        s_raw_data = psram_data;
        s_raw_len = len;
        s_width = w;
        s_height = h;
        s_stride_px = pw;
        s_frame_count = count;
        s_frame_index = 0;
        s_kind = MEDIA_VCAF;

        err = decode_jpeg_frame_locked(s_raw_data + s_vcaf_entries[0].offset,
                                       s_vcaf_entries[0].length, NULL);
        if (err != ESP_OK) {
            s_raw_data = NULL; /* caller frees on error */
            goto fail;
        }
        s_next_frame_us = now + (int64_t)s_vcaf_entries[0].delay_ms * 1000LL;
        s_total_psram_bytes = s_raw_len + s_jdec_in_cap + s_rgb565_cap;
    } else if (psram_data[0] == 0xFF && psram_data[1] == 0xD8) {
        jpeg_decode_picture_info_t info = { 0 };
        err = jpeg_decoder_get_info(psram_data, (uint32_t)len, &info);
        if (err != ESP_OK || info.width == 0 || info.height == 0 ||
            info.width > 1024 || info.height > 600) {
            err = (err == ESP_OK) ? ESP_ERR_INVALID_SIZE : err;
            goto fail;
        }
        const int pw = align16((int)info.width);
        const int ph = align16((int)info.height);
        const jpeg_decode_memory_alloc_cfg_t in_cfg = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
        const jpeg_decode_memory_alloc_cfg_t out_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
        s_jdec_in = jpeg_alloc_decoder_mem(len, &in_cfg, &s_jdec_in_cap);
        s_rgb565 = jpeg_alloc_decoder_mem((size_t)pw * (size_t)ph * 2u, &out_cfg, &s_rgb565_cap);
        if (s_jdec_in == NULL || s_rgb565 == NULL) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
        s_stride_px = jpeg_mcu_stride(&info);
        err = decode_jpeg_frame_locked(psram_data, len, NULL);
        /* Free compressed input buffer immediately — still image lives decoded in RGB565. */
        heap_caps_free(s_jdec_in);
        s_jdec_in = NULL;
        s_jdec_in_cap = 0;
        if (err != ESP_OK) {
            goto fail;
        }
        free(psram_data); /* ownership consumed */
        s_raw_data = NULL;
        s_raw_len = 0;
        s_width = (int)info.width;
        s_height = (int)info.height;
        s_stride_px = jpeg_mcu_stride(&info);
        s_frame_count = 1;
        s_frame_index = 0;
        s_kind = MEDIA_JPEG;
        s_next_frame_us = INT64_MAX;
        s_total_psram_bytes = s_rgb565_cap;
    } else if (memcmp(psram_data, "GIF87a", 6) == 0 || memcmp(psram_data, "GIF89a", 6) == 0) {
        if (face_gif_open(&s_gif, psram_data, len, psram_alloc, psram_free) != 0) {
            err = ESP_ERR_INVALID_ARG;
            goto fail;
        }
        s_gif_open = true;
        uint16_t delay_ms = 100;
        if (face_gif_next_frame(&s_gif, &delay_ms) != 1) {
            err = ESP_ERR_INVALID_ARG;
            goto fail;
        }
        s_raw_data = psram_data;
        s_raw_len = len;
        s_width = s_gif.width;
        s_height = s_gif.height;
        s_stride_px = s_gif.width;
        s_frame_count = 0; /* streaming */
        s_frame_index = 0;
        s_kind = MEDIA_GIF;
        s_next_frame_us = now + (int64_t)delay_ms * 1000LL;
        s_total_psram_bytes = s_raw_len + (size_t)s_width * (size_t)s_height * 4u;
    } else {
        err = ESP_ERR_NOT_SUPPORTED;
        goto fail;
    }

    s_started_us = now;
    s_expires_us = now + (int64_t)duration_ms * 1000LL;
    s_dismiss_on_touch = dismiss_on_touch;
    s_pip = pip;
    snprintf(s_caption, sizeof(s_caption), "%s", caption ? caption : "");
    snprintf(s_after_face, sizeof(s_after_face), "%s", after_face ? after_face : "");
    s_after_ms = after_ms;
    snprintf(s_after_say, sizeof(s_after_say), "%s", after_say ? after_say : "");
    s_active = true;

    ESP_LOGI(TAG, "media active: kind=%d %dx%d frames=%d pip=%d ms=%" PRIu32 " psram=%u B",
             (int)s_kind, s_width, s_height, s_frame_count, (int)s_pip,
             duration_ms, (unsigned)s_total_psram_bytes);
    xSemaphoreGive(s_lock);
    return ESP_OK;

fail:
    s_raw_data = NULL; /* let caller free psram_data on error */
    release_locked();
    xSemaphoreGive(s_lock);
    return err;
}

bool media_player_is_pip(void)
{
    return s_active && s_pip;
}

void media_player_get_state(media_state_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->active = s_active;
    out->pip = s_active && s_pip;
    if (s_active) {
        const char *k = (s_kind == MEDIA_JPEG) ? "jpeg"
                        : (s_kind == MEDIA_VCAF) ? "vcaf"
                        : (s_kind == MEDIA_GIF) ? "gif" : "none";
        snprintf(out->kind, sizeof(out->kind), "%s", k);
        out->width = s_width;
        out->height = s_height;
        out->frame_count = s_frame_count;
        out->frame_index = s_frame_index;
        const int64_t rem = s_expires_us - esp_timer_get_time();
        out->remaining_ms = (rem > 0) ? (uint32_t)(rem / 1000LL) : 0u;
        out->psram_bytes = s_total_psram_bytes;
    }
    xSemaphoreGive(s_lock);
}

static inline uint16_t media_pack565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline uint16_t media_blend565(uint16_t dst, uint16_t src, int alpha)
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

static bool fill_rect_hw_or_cpu(uint16_t *dst_fb, int screen_w, int screen_h,
                                size_t fb_bytes, int x0, int y0, int rw, int rh,
                                uint8_t r, uint8_t g, uint8_t b)
{
    if (rw <= 0 || rh <= 0) return true;
    if (s_ppa_fill != NULL && (((uintptr_t)dst_fb & 127u) == 0) && ((fb_bytes & 127u) == 0)) {
        const ppa_fill_oper_config_t fill_op = {
            .out = {
                .buffer = dst_fb,
                .buffer_size = (uint32_t)fb_bytes,
                .pic_w = (uint32_t)screen_w,
                .pic_h = (uint32_t)screen_h,
                .block_offset_x = (uint32_t)x0,
                .block_offset_y = (uint32_t)y0,
                .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
            },
            .fill_block_w = (uint32_t)rw,
            .fill_block_h = (uint32_t)rh,
            .fill_argb_color = { .a = 255, .r = r, .g = g, .b = b },
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        if (ppa_do_fill(s_ppa_fill, &fill_op) == ESP_OK) {
            return true;
        }
    }
    const uint16_t col = media_pack565(r, g, b);
    for (int y = y0; y < y0 + rh && y < screen_h; y++) {
        uint16_t *row = dst_fb + (size_t)y * (size_t)screen_w + x0;
        for (int x = 0; x < rw && x0 + x < screen_w; x++) {
            row[x] = col;
        }
    }
    return true;
}

static void draw_media_border(uint16_t *fb, int sw, int sh,
                              int x0, int y0, int x1, int y1,
                              int thickness, uint16_t col)
{
    for (int t = 0; t < thickness; t++) {
        const int lx = x0 + t;
        const int rx = x1 - 1 - t;
        const int ty = y0 + t;
        const int by = y1 - 1 - t;
        if (lx > rx || ty > by) break;
        if (ty >= 0 && ty < sh) {
            uint16_t *row = fb + (size_t)ty * (size_t)sw;
            for (int x = (lx < 0 ? 0 : lx); x <= rx && x < sw; x++) row[x] = col;
        }
        if (by >= 0 && by < sh) {
            uint16_t *row = fb + (size_t)by * (size_t)sw;
            for (int x = (lx < 0 ? 0 : lx); x <= rx && x < sw; x++) row[x] = col;
        }
        for (int y = (ty < 0 ? 0 : ty); y <= by && y < sh; y++) {
            uint16_t *row = fb + (size_t)y * (size_t)sw;
            if (lx >= 0 && lx < sw) row[lx] = col;
            if (rx >= 0 && rx < sw) row[rx] = col;
        }
    }
}

static void cpu_scale_fit_blit(uint16_t *dst_fb, int screen_w,
                               int vp_x, int vp_y, int vp_w, int vp_h,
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
            memcpy(dst_fb + (size_t)(oy + y) * (size_t)screen_w + ox,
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
        uint16_t *drow = dst_fb + (size_t)(oy + y) * (size_t)screen_w + ox;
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

static void draw_pip_caption(uint16_t *dst_fb, int screen_w, int screen_h,
                             int vp_x, int vp_y, int vp_w, int vp_h, const char *cap)
{
    if (cap == NULL || cap[0] == '\0') return;
    const int max_pw = vp_w - 24;
    if (max_pw < 64) return;
    int scale = 2;
    int pad_x = 14;
    int text_w = face_text_measure_str(cap, scale);
    if (text_w + 2 * pad_x > max_pw) {
        scale = 1;
        pad_x = 10;
        text_w = face_text_measure_str(cap, scale);
    }
    char line[220];
    snprintf(line, sizeof(line), "%s", cap);
    const int max_tw = max_pw - 2 * pad_x;
    if (text_w > max_tw) {
        /* UTF-8 safe truncation so caption never overflows left viewport. */
        size_t keep = strlen(line);
        while (keep > 0) {
            keep--;
            while (keep > 0 && ((unsigned char)line[keep] & 0xC0u) == 0x80u) {
                keep--;
            }
            if (keep + 4 <= sizeof(line)) {
                memcpy(line + keep, "...", 4);
                text_w = face_text_measure_str(line, scale);
                if (text_w <= max_tw) break;
            }
        }
        if (text_w > max_tw) text_w = max_tw;
    }
    const int pad_y = (scale == 2) ? 8 : 5;
    const int pw = text_w + 2 * pad_x;
    const int ph = 16 * scale + 2 * pad_y;
    const int px0 = vp_x + (vp_w - pw) / 2;
    const int py1 = vp_y + vp_h - 10;
    const int py0 = py1 - ph;
    const uint16_t bg = media_pack565(12, 18, 32);
    const uint16_t bd = media_pack565(56, 189, 248);
    for (int y = py0; y < py1 && y < screen_h; y++) {
        if (y < 0) continue;
        uint16_t *row = dst_fb + (size_t)y * (size_t)screen_w;
        const bool ey = (y == py0 || y == py1 - 1);
        for (int x = px0; x < px0 + pw && x < screen_w; x++) {
            if (x < 0) continue;
            const bool e = ey || x == px0 || x == px0 + pw - 1;
            row[x] = media_blend565(row[x], e ? bd : bg, e ? 210 : 200);
        }
    }
    face_text_draw_str(dst_fb, screen_w, screen_h, px0 + pad_x, py0 + pad_y,
                       line, scale, 0xF8FAFCu, 248);
}

bool media_player_render(uint16_t *dst_fb, int screen_w, int screen_h,
                         int64_t now_us, bool *just_ended_out)
{
    if (just_ended_out) *just_ended_out = false;
    if (s_lock == NULL || dst_fb == NULL) return false;

    bool expired = false;
    char after_face[24] = { 0 };
    uint32_t after_ms = 0;
    char after_say[220] = { 0 };

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_active) {
        xSemaphoreGive(s_lock);
        return false;
    }
    if (now_us >= s_expires_us) {
        expired = true;
        snprintf(after_face, sizeof(after_face), "%s", s_after_face);
        after_ms = s_after_ms;
        snprintf(after_say, sizeof(after_say), "%s", s_after_say);
        release_locked();
        s_after_face[0] = '\0';
        s_after_say[0] = '\0';
        s_after_ms = 0;
        xSemaphoreGive(s_lock);
        if (just_ended_out) *just_ended_out = true;
        ESP_LOGI(TAG, "media expired; PSRAM released");
        fire_after_and_done("expired", after_face, after_ms, after_say);
        return false;
    }

    /* Advance animation frame when due; stop cleanly on decode failure (F23). */
    if (s_kind == MEDIA_VCAF && s_frame_count > 1 && now_us >= s_next_frame_us) {
        s_frame_index = (s_frame_index + 1) % s_frame_count;
        const vcaf_entry_t *e = &s_vcaf_entries[s_frame_index];
        const esp_err_t derr = decode_jpeg_frame_locked(s_raw_data + e->offset, e->length, NULL);
        if (derr != ESP_OK) {
            ESP_LOGW(TAG, "VCAF frame %d decode failed (%s); stopping", s_frame_index, esp_err_to_name(derr));
            release_locked();
            xSemaphoreGive(s_lock);
            if (just_ended_out) *just_ended_out = true;
            fire_after_and_done("error", NULL, 0, NULL);
            return false;
        }
        s_next_frame_us = now_us + (int64_t)e->delay_ms * 1000LL;
    } else if (s_kind == MEDIA_GIF && s_gif_open && now_us >= s_next_frame_us) {
        uint16_t delay_ms = 100;
        int rc = face_gif_next_frame(&s_gif, &delay_ms);
        if (rc == 0) {
            face_gif_rewind(&s_gif);
            rc = face_gif_next_frame(&s_gif, &delay_ms);
            s_frame_index = 0;
        } else if (rc == 1) {
            s_frame_index++;
        }
        if (rc < 0) {
            ESP_LOGW(TAG, "GIF frame decode failed; stopping");
            release_locked();
            xSemaphoreGive(s_lock);
            if (just_ended_out) *just_ended_out = true;
            fire_after_and_done("error", NULL, 0, NULL);
            return false;
        }
        s_next_frame_us = now_us + (int64_t)((rc == 1) ? delay_ms : 100u) * 1000LL;
    }

    const uint16_t *src = (s_kind == MEDIA_GIF) ? s_gif.canvas : s_rgb565;
    if (src == NULL) {
        xSemaphoreGive(s_lock);
        return false;
    }

    const size_t fb_bytes = (size_t)screen_w * (size_t)screen_h * sizeof(uint16_t);
    const bool use_pip = s_pip && (screen_w >= DISPLAY_STREAM_WIDTH) && (screen_h >= DISPLAY_STREAM_HEIGHT);

    if (use_pip) {
        /* Fill #0B1020 around [688,1008)x[140,460) WITHOUT touching the PiP face panel. */
        const int fx0 = DISPLAY_STREAM_PIP_FACE_X;
        const int fy0 = DISPLAY_STREAM_PIP_FACE_Y;
        const int fx1 = fx0 + DISPLAY_STREAM_PIP_FACE_W;
        const int fy1 = fy0 + DISPLAY_STREAM_PIP_FACE_H;
        (void)fill_rect_hw_or_cpu(dst_fb, screen_w, screen_h, fb_bytes, 0, 0, screen_w, fy0, 11, 16, 32);
        (void)fill_rect_hw_or_cpu(dst_fb, screen_w, screen_h, fb_bytes, 0, fy1, screen_w, screen_h - fy1, 11, 16, 32);
        (void)fill_rect_hw_or_cpu(dst_fb, screen_w, screen_h, fb_bytes, 0, fy0, fx0, fy1 - fy0, 11, 16, 32);
        (void)fill_rect_hw_or_cpu(dst_fb, screen_w, screen_h, fb_bytes, fx1, fy0, screen_w - fx1, fy1 - fy0, 11, 16, 32);

        const int vp_x = DISPLAY_STREAM_PIP_X;
        const int vp_y = DISPLAY_STREAM_PIP_Y;
        const int vp_w = DISPLAY_STREAM_PIP_W;
        const int vp_h = DISPLAY_STREAM_PIP_H;
        (void)fill_rect_hw_or_cpu(dst_fb, screen_w, screen_h, fb_bytes, vp_x, vp_y, vp_w, vp_h, 16, 20, 30);

        const int qx = (vp_w * 16) / s_width;
        const int qy = (vp_h * 16) / s_height;
        int scale_q16 = (qx < qy) ? qx : qy;
        if (scale_q16 > 255 * 16) scale_q16 = 255 * 16;

        bool blitted = false;
        if (s_ppa_srm != NULL && s_kind != MEDIA_GIF && scale_q16 >= 1 &&
            (((uintptr_t)dst_fb & 127u) == 0) && ((fb_bytes & 127u) == 0) &&
            (((uintptr_t)src & 63u) == 0)) {
            const uint32_t s_int = (uint32_t)(scale_q16 / 16);
            const uint32_t s_frag = (uint32_t)(scale_q16 % 16);
            const int dw = (int)(s_int * (uint32_t)s_width + (s_frag * (uint32_t)s_width) / 16u);
            const int dh = (int)(s_int * (uint32_t)s_height + (s_frag * (uint32_t)s_height) / 16u);
            if (dw > 0 && dh > 0 && dw <= vp_w && dh <= vp_h) {
                const int ox = vp_x + (vp_w - dw) / 2;
                const int oy = vp_y + (vp_h - dh) / 2;
                const float scale_f = (float)scale_q16 * 0.0625f;
                const ppa_srm_oper_config_t srm_op = {
                    .in = {
                        .buffer = src,
                        .pic_w = (uint32_t)s_stride_px,
                        .pic_h = (uint32_t)s_height,
                        .block_w = (uint32_t)s_width,
                        .block_h = (uint32_t)s_height,
                        .block_offset_x = 0,
                        .block_offset_y = 0,
                        .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    },
                    .out = {
                        .buffer = dst_fb,
                        .buffer_size = (uint32_t)fb_bytes,
                        .pic_w = (uint32_t)screen_w,
                        .pic_h = (uint32_t)screen_h,
                        .block_offset_x = (uint32_t)ox,
                        .block_offset_y = (uint32_t)oy,
                        .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    },
                    .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
                    .scale_x = scale_f,
                    .scale_y = scale_f,
                    .mode = PPA_TRANS_MODE_BLOCKING,
                };
                blitted = (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_op) == ESP_OK);
            }
        }
        if (!blitted) {
            cpu_scale_fit_blit(dst_fb, screen_w, vp_x, vp_y, vp_w, vp_h,
                               src, s_width, s_height, s_stride_px);
        }

        /* Post-PPA CPU overlays: subtle #38BDF8 viewport border, PiP face frame,
         * caption pill, and bottom countdown bar (never touches [688,1008)x[140,460)). */
        const uint16_t vp_bd = media_pack565(56, 189, 248); /* #38BDF8 */
        const uint16_t face_bd = media_pack565(46, 94, 138);
        draw_media_border(dst_fb, screen_w, screen_h,
                          vp_x - 2, vp_y - 2, vp_x + vp_w + 2, vp_y + vp_h + 2, 2, vp_bd);
        draw_media_border(dst_fb, screen_w, screen_h,
                          fx0 - 2, fy0 - 2, fx1 + 2, fy1 + 2, 2, face_bd);

        if (s_caption[0] != '\0') {
            draw_pip_caption(dst_fb, screen_w, screen_h, vp_x, vp_y, vp_w, vp_h, s_caption);
        }

        const int64_t total_us = s_expires_us - s_started_us;
        const int64_t rem_us = s_expires_us - now_us;
        if (total_us > 0 && rem_us > 0) {
            const int bar_w = (int)((rem_us * vp_w) / total_us);
            const int by0 = vp_y + vp_h + 6;
            const int by1 = by0 + 4;
            for (int y = by0; y < by1 && y < screen_h; y++) {
                uint16_t *row = dst_fb + (size_t)y * (size_t)screen_w + vp_x;
                for (int x = 0; x < bar_w && x < vp_w; x++) {
                    row[x] = vp_bd;
                }
            }
        }
    } else {
        /* Fill letterbox background (#10141E) using ESP32-P4 PPA hardware when aligned. */
        (void)fill_rect_hw_or_cpu(dst_fb, screen_w, screen_h, fb_bytes, 0, 0, screen_w, screen_h, 16, 20, 30);

        /* Hardware PPA 2x scale/blit for HW-decoded JPEG/VCAF buffers (CPU fallback for GIF or error). */
        const int scale = (s_width * 2 <= screen_w && s_height * 2 <= screen_h) ? 2 : 1;
        const int dw = s_width * scale;
        const int dh = s_height * scale;
        const int ox = (screen_w - dw) / 2;
        const int oy = (screen_h - dh) / 2;

        bool blitted = false;
        if (s_ppa_srm != NULL && s_kind != MEDIA_GIF &&
            (((uintptr_t)dst_fb & 127u) == 0) && ((fb_bytes & 127u) == 0) &&
            (((uintptr_t)src & 63u) == 0) && ox >= 0 && oy >= 0 &&
            ox + dw <= screen_w && oy + dh <= screen_h) {
            const ppa_srm_oper_config_t srm_op = {
                .in = {
                    .buffer = src,
                    .pic_w = (uint32_t)s_stride_px,
                    .pic_h = (uint32_t)s_height,
                    .block_w = (uint32_t)s_width,
                    .block_h = (uint32_t)s_height,
                    .block_offset_x = 0,
                    .block_offset_y = 0,
                    .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                },
                .out = {
                    .buffer = dst_fb,
                    .buffer_size = (uint32_t)fb_bytes,
                    .pic_w = (uint32_t)screen_w,
                    .pic_h = (uint32_t)screen_h,
                    .block_offset_x = (uint32_t)ox,
                    .block_offset_y = (uint32_t)oy,
                    .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                },
                .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
                .scale_x = (float)scale,
                .scale_y = (float)scale,
                .mode = PPA_TRANS_MODE_BLOCKING,
            };
            blitted = (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_op) == ESP_OK);
        }

        if (!blitted && scale == 1) {
            const int copy_w = (s_width < screen_w) ? s_width : screen_w;
            const int copy_h = (s_height < screen_h) ? s_height : screen_h;
            for (int y = 0; y < copy_h; y++) {
                const int dy = oy + y;
                if (dy < 0 || dy >= screen_h) continue;
                memcpy(dst_fb + (size_t)dy * (size_t)screen_w + (ox > 0 ? ox : 0),
                       src + (size_t)y * (size_t)s_stride_px,
                       (size_t)copy_w * sizeof(uint16_t));
            }
        } else if (!blitted) {
            for (int y = 0; y < s_height; y++) {
                const int dy0 = oy + y * 2;
                if (dy0 < 0 || dy0 + 1 >= screen_h) continue;
                const uint16_t *srow = src + (size_t)y * (size_t)s_stride_px;
                uint16_t *drow0 = dst_fb + (size_t)dy0 * (size_t)screen_w + ox;
                uint16_t *drow1 = drow0 + screen_w;
                for (int x = 0; x < s_width; x++) {
                    const uint16_t p = srow[x];
                    drow0[x * 2] = p;
                    drow0[x * 2 + 1] = p;
                    drow1[x * 2] = p;
                    drow1[x * 2 + 1] = p;
                }
            }
        }

        /* Draw cached caption banner if present. */
        if (s_caption[0] != '\0') {
            if (face_text_sprite_prepare(&s_caption_sprite, screen_w, screen_h, s_caption,
                                         FACE_TEXT_BANNER, 0x121724u, 0x6078A0u, 0xF8FAFCu,
                                         psram_alloc, psram_free)) {
                (void)face_text_sprite_blit(dst_fb, screen_w, screen_h, &s_caption_sprite, 255);
            } else {
                (void)face_text_draw(dst_fb, screen_w, screen_h, s_caption, FACE_TEXT_BANNER, 255);
            }
        }

        /* Subtle Snapchat-style countdown bar along the bottom 4 pixels. */
        const int64_t total_us = s_expires_us - s_started_us;
        const int64_t rem_us = s_expires_us - now_us;
        if (total_us > 0 && rem_us > 0) {
            const int bar_w = (int)((rem_us * screen_w) / total_us);
            const uint16_t bar_col = 0xFFE0; /* bright yellow matching the face */
            for (int y = screen_h - 4; y < screen_h; y++) {
                uint16_t *row = dst_fb + (size_t)y * (size_t)screen_w;
                for (int x = 0; x < bar_w && x < screen_w; x++) {
                    row[x] = bar_col;
                }
            }
        }
    }

    xSemaphoreGive(s_lock);
    (void)expired;
    return true;
}
