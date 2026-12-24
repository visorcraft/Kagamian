/*
 * kag_media.c — VCSD codec, libjpeg baseline encode/decode, KAG_MINIMAL_JPEG,
 * ffmpeg VCAF packer with exact L-5 GIF delay accumulation, and frame-diff scorer.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_media.h"
#include "kag_fs.h"
#include "kag_net.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <jpeglib.h>

/* Minimal valid 16x16 baseline 4:2:0 JPEG fallback (matches face_bench.py). */
const uint8_t KAG_MINIMAL_JPEG[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01,
    0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43,
    0x00, 0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09,
    0x09, 0x08, 0x0a, 0x0c, 0x14, 0x0d, 0x0c, 0x0b, 0x0b, 0x0c, 0x19, 0x12,
    0x13, 0x0f, 0x14, 0x1d, 0x1a, 0x1f, 0x1e, 0x1d, 0x1a, 0x1c, 0x1c, 0x20,
    0x24, 0x2e, 0x27, 0x20, 0x22, 0x2c, 0x23, 0x1c, 0x1c, 0x28, 0x37, 0x29,
    0x2c, 0x30, 0x31, 0x34, 0x34, 0x34, 0x1f, 0x27, 0x39, 0x3d, 0x38, 0x32,
    0x3c, 0x2e, 0x33, 0x34, 0x32, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x09, 0x09,
    0x09, 0x0c, 0x0b, 0x0c, 0x18, 0x0d, 0x0d, 0x18, 0x32, 0x21, 0x1c, 0x21,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0xff, 0xc0, 0x00, 0x11, 0x08, 0x00, 0x10, 0x00, 0x10, 0x03,
    0x01, 0x11, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xff, 0xc4, 0x00,
    0x15, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0xff, 0xc4, 0x00, 0x14,
    0x10, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xc4, 0x00, 0x15, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x05, 0xff, 0xc4, 0x00, 0x14, 0x11, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11,
    0x03, 0x11, 0x00, 0x3f, 0x00, 0x9d, 0x00, 0x1f, 0xff, 0xd9
};
const size_t KAG_MINIMAL_JPEG_LEN = sizeof(KAG_MINIMAL_JPEG);

static void set_media_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static inline void put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t get_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t get_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ---------- VCSD 12-byte LE Codec (M-6) ---------- */

int kag_vcsd_pack(const uint8_t *jpeg, size_t jpeg_len,
                  bool pip, bool dismiss_on_touch, uint16_t seq,
                  uint8_t **out_buf, size_t *out_len) {
    if (!jpeg || jpeg_len == 0 || jpeg_len > UINT32_MAX || !out_buf || !out_len) {
        return -1;
    }
    *out_buf = NULL;
    *out_len = 0;

    uint8_t *buf = (uint8_t *)malloc(KAG_VCSD_HDR_SIZE + jpeg_len);
    if (!buf) return -1;

    uint8_t flags = (uint8_t)((pip ? KAG_VCSD_FLAG_PIP : 0u) |
                              (dismiss_on_touch ? KAG_VCSD_FLAG_DISMISS_TOUCH : 0u));
    buf[0] = 'V';
    buf[1] = 'C';
    buf[2] = 'S';
    buf[3] = 'D';
    buf[4] = KAG_VCSD_VERSION;
    buf[5] = flags;
    put_u16_le(buf + 6, seq);
    put_u32_le(buf + 8, (uint32_t)jpeg_len);
    memcpy(buf + KAG_VCSD_HDR_SIZE, jpeg, jpeg_len);

    *out_buf = buf;
    *out_len = KAG_VCSD_HDR_SIZE + jpeg_len;
    return 0;
}

int kag_vcsd_unpack(const uint8_t *buf, size_t len,
                    kag_vcsd_frame_t *out, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!buf || !out) {
        set_media_err(err, err_cap, "NULL VCSD argument");
        return -1;
    }
    if (len < KAG_VCSD_HDR_SIZE) {
        set_media_err(err, err_cap, "VCSD frame too short (%zu < %u)", len, KAG_VCSD_HDR_SIZE);
        return -1;
    }
    if (memcmp(buf, "VCSD", 4) != 0) {
        set_media_err(err, err_cap, "bad VCSD magic");
        return -1;
    }
    uint8_t version = buf[4];
    if (version != KAG_VCSD_VERSION) {
        set_media_err(err, err_cap, "unsupported VCSD version %u", (unsigned int)version);
        return -1;
    }
    uint8_t flags = buf[5];
    uint16_t seq = get_u16_le(buf + 6);
    uint32_t jpeg_len = get_u32_le(buf + 8);
    if (jpeg_len == 0) {
        set_media_err(err, err_cap, "empty VCSD JPEG payload");
        return -1;
    }
    /* Exact M-6 check: jpeg_len must equal len - 12 (no truncation, no trailing garbage). */
    if ((size_t)jpeg_len != len - KAG_VCSD_HDR_SIZE) {
        set_media_err(err, err_cap,
                      "VCSD payload length mismatch (header=%u, actual=%zu)",
                      (unsigned int)jpeg_len, len - KAG_VCSD_HDR_SIZE);
        return -1;
    }

    out->version = version;
    out->flags = flags;
    out->pip = (flags & KAG_VCSD_FLAG_PIP) != 0;
    out->dismiss_on_touch = (flags & KAG_VCSD_FLAG_DISMISS_TOUCH) != 0;
    out->seq = seq;
    out->jpeg_len = jpeg_len;
    out->jpeg = buf + KAG_VCSD_HDR_SIZE;
    return 0;
}

/* ---------- libjpeg Baseline 4:2:0 Encode / Decode ---------- */

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf               jb;
} kag_jpeg_err_t;

static void kag_jpeg_error_exit(j_common_ptr cinfo) {
    kag_jpeg_err_t *jerr = (kag_jpeg_err_t *)cinfo->err;
    longjmp(jerr->jb, 1);
}

static void kag_jpeg_output_message(j_common_ptr cinfo) {
    (void)cinfo; /* suppress libjpeg stderr spam on malformed images */
}

/* P2-16: Isolate setjmp frame from jbuf ownership so C11 longjmp rules never
 * leave jbuf indeterminate or leaked on libjpeg error. */
static int jpeg_encode_rgb24_inner(const uint8_t *rgb, int width, int height, int quality,
                                   unsigned char **jbuf_io, unsigned long *mem_size_io) {
    struct jpeg_compress_struct cinfo;
    kag_jpeg_err_t jerr;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = kag_jpeg_error_exit;
    jerr.pub.output_message = kag_jpeg_output_message;

    if (setjmp(jerr.jb)) {
        jpeg_destroy_compress(&cinfo);
        return -1;
    }

    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, jbuf_io, mem_size_io);

    cinfo.image_width = (JDIMENSION)width;
    cinfo.image_height = (JDIMENSION)height;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE); /* baseline DCT */
    cinfo.num_scans = 0;
    cinfo.scan_info = NULL;
    /* Baseline 4:2:0 subsampling (matches ESP32-P4 HW JPEG decoder & PIL subsampling=2). */
    cinfo.comp_info[0].h_samp_factor = 2;
    cinfo.comp_info[0].v_samp_factor = 2;
    cinfo.comp_info[1].h_samp_factor = 1;
    cinfo.comp_info[1].v_samp_factor = 1;
    cinfo.comp_info[2].h_samp_factor = 1;
    cinfo.comp_info[2].v_samp_factor = 1;

    jpeg_start_compress(&cinfo, TRUE);
    size_t row_stride = (size_t)width * 3u;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(uintptr_t)(rgb + (size_t)cinfo.next_scanline * row_stride);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    return 0;
}

int kag_jpeg_encode_rgb24(const uint8_t *rgb, int width, int height, int quality,
                          uint8_t **out, size_t *out_len) {
    if (!rgb || width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
        !out || !out_len) {
        return -1;
    }
    *out = NULL;
    *out_len = 0;

    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;

    unsigned char *jbuf = NULL;
    unsigned long mem_size = 0;
    if (jpeg_encode_rgb24_inner(rgb, width, height, quality, &jbuf, &mem_size) != 0) {
        free(jbuf);
        return -1;
    }

    if (!jbuf || mem_size == 0) {
        free(jbuf);
        return -1;
    }
    *out = (uint8_t *)jbuf;
    *out_len = (size_t)mem_size;
    return 0;
}

int kag_jpeg_decode_rgb24(const uint8_t *jpeg, size_t jpeg_len,
                          uint8_t **out_rgb, int *out_w, int *out_h) {
    if (!jpeg || jpeg_len < 4 || !out_rgb || !out_w || !out_h) return -1;
    *out_rgb = NULL;
    *out_w = 0;
    *out_h = 0;

    struct jpeg_decompress_struct dinfo;
    kag_jpeg_err_t jerr;
    uint8_t *volatile rgb_buf = NULL;

    dinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = kag_jpeg_error_exit;
    jerr.pub.output_message = kag_jpeg_output_message;

    if (setjmp(jerr.jb)) {
        jpeg_destroy_decompress(&dinfo);
        free(rgb_buf);
        return -1;
    }

    jpeg_create_decompress(&dinfo);
    jpeg_mem_src(&dinfo, jpeg, (unsigned long)jpeg_len);
    if (jpeg_read_header(&dinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&dinfo);
        return -1;
    }
    dinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&dinfo);

    if (dinfo.output_width == 0 || dinfo.output_height == 0 ||
        dinfo.output_width > 16384 || dinfo.output_height > 16384 ||
        dinfo.output_components != 3) {
        jpeg_destroy_decompress(&dinfo);
        return -1;
    }

    size_t w = dinfo.output_width;
    size_t h = dinfo.output_height;
    size_t row_stride = w * 3u;
    uint8_t *buf = (uint8_t *)malloc(row_stride * h);
    if (!buf) {
        jpeg_destroy_decompress(&dinfo);
        return -1;
    }
    rgb_buf = buf;

    while (dinfo.output_scanline < dinfo.output_height) {
        JSAMPROW row = (JSAMPROW)(buf + (size_t)dinfo.output_scanline * row_stride);
        jpeg_read_scanlines(&dinfo, &row, 1);
    }
    jpeg_finish_decompress(&dinfo);
    jpeg_destroy_decompress(&dinfo);

    *out_rgb = buf;
    *out_w = (int)w;
    *out_h = (int)h;
    return 0;
}

bool kag_is_valid_jpeg(const uint8_t *data, size_t len) {
    if (!data || len < 64) return false;
    if (data[0] != 0xFFu || data[1] != 0xD8u) return false;
    size_t scan_start = (len > 64) ? (len - 64) : 2;
    for (size_t i = scan_start; i + 1 < len; i++) {
        if (data[i] == 0xFFu && data[i + 1] == 0xD9u) return true;
    }
    return false;
}

static int floor16(int v, int lo, int hi) {
    int hi_aligned = (hi / 16) * 16;
    if (hi_aligned < lo) hi_aligned = lo;
    int aligned = (v / 16) * 16;
    if (aligned < lo) aligned = lo;
    if (aligned > hi_aligned) aligned = hi_aligned;
    return aligned;
}

int kag_make_synthetic_jpeg(int width, int height, int frame_idx, int quality,
                            uint8_t **out, size_t *out_len) {
    int w = floor16(width, 16, 1024);
    int h = floor16(height, 16, 600);
    uint8_t *rgb = (uint8_t *)malloc((size_t)w * (size_t)h * 3u);
    if (!rgb) return -1;

    int shift = (frame_idx * 17) & 0xFF;
    int bx = (w > 64) ? ((frame_idx * 37) % (w - 64)) : 0;
    int cx = w / 2;
    int cy = h / 2;

    for (int y = 0; y < h; y++) {
        uint8_t br = (uint8_t)((24 + (y * 120) / h + shift / 3) & 0xFF);
        uint8_t bg = (uint8_t)((48 + (y * 90) / h) & 0xFF);
        uint8_t bb = (uint8_t)((96 + ((h - y) * 130) / h) & 0xFF);
        for (int x = 0; x < w; x++) {
            uint8_t r = br, g = bg, b = bb;
            if (x >= bx && x < bx + 64 && y >= h / 3 && y < (h * 2) / 3) {
                r = 56; g = 189; b = 248;
            }
            int dx = x - cx;
            int dy = y - cy;
            if (dx * dx + dy * dy <= 40 * 40) {
                r = 250; g = 204; b = 21;
            }
            size_t off = ((size_t)y * (size_t)w + (size_t)x) * 3u;
            rgb[off]     = r;
            rgb[off + 1] = g;
            rgb[off + 2] = b;
        }
    }

    int rc = kag_jpeg_encode_rgb24(rgb, w, h, quality, out, out_len);
    free(rgb);
    return rc;
}

int kag_vcaf_build(uint16_t width, uint16_t height,
                   const uint8_t *const *jpegs, const size_t *jpeg_lens,
                   const uint16_t *delays_ms, size_t n_frames,
                   uint8_t **out_buf, size_t *out_len) {
    if (!jpegs || !jpeg_lens || !delays_ms || n_frames == 0 || n_frames > 65535 ||
        !out_buf || !out_len) {
        return -1;
    }
    *out_buf = NULL;
    *out_len = 0;

    size_t table_size = KAG_VCAF_HDR_SIZE + n_frames * KAG_VCAF_ENTRY_SIZE;
    size_t total = table_size;
    for (size_t i = 0; i < n_frames; i++) {
        if (!jpegs[i] || jpeg_lens[i] == 0 || jpeg_lens[i] > UINT32_MAX) return -1;
        if (jpeg_lens[i] > SIZE_MAX - total) return -1;
        total += jpeg_lens[i];
    }
    if (total > UINT32_MAX) return -1;

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;

    buf[0] = 'V';
    buf[1] = 'C';
    buf[2] = 'A';
    buf[3] = 'F';
    put_u16_le(buf + 4, width);
    put_u16_le(buf + 6, height);
    put_u16_le(buf + 8, (uint16_t)n_frames);
    put_u16_le(buf + 10, 0);

    uint32_t offset = (uint32_t)table_size;
    for (size_t i = 0; i < n_frames; i++) {
        uint8_t *ent = buf + KAG_VCAF_HDR_SIZE + i * KAG_VCAF_ENTRY_SIZE;
        put_u32_le(ent + 0, offset);
        put_u32_le(ent + 4, (uint32_t)jpeg_lens[i]);
        put_u16_le(ent + 8, delays_ms[i]);
        put_u16_le(ent + 10, 0);
        memcpy(buf + offset, jpegs[i], jpeg_lens[i]);
        offset += (uint32_t)jpeg_lens[i];
    }

    *out_buf = buf;
    *out_len = total;
    return 0;
}

int kag_make_synthetic_vcaf(int num_frames, int width, int height,
                            int delay_ms, int quality,
                            uint8_t **out, size_t *out_len) {
    if (num_frames < 1 || num_frames > 256) return -1;
    int w = floor16(width, 16, 1024);
    int h = floor16(height, 16, 600);
    if (delay_ms < 30) delay_ms = 30;
    if (delay_ms > 65535) delay_ms = 65535;

    uint8_t **jpegs = (uint8_t **)calloc((size_t)num_frames, sizeof(uint8_t *));
    size_t   *lens  = (size_t *)calloc((size_t)num_frames, sizeof(size_t));
    uint16_t *dels  = (uint16_t *)calloc((size_t)num_frames, sizeof(uint16_t));
    if (!jpegs || !lens || !dels) {
        free(jpegs); free(lens); free(dels);
        return -1;
    }

    int rc = 0;
    for (int i = 0; i < num_frames; i++) {
        if (kag_make_synthetic_jpeg(w, h, i, quality, &jpegs[i], &lens[i]) != 0) {
            rc = -1;
            break;
        }
        dels[i] = (uint16_t)delay_ms;
    }
    if (rc == 0) {
        rc = kag_vcaf_build((uint16_t)w, (uint16_t)h,
                            (const uint8_t *const *)jpegs, lens, dels,
                            (size_t)num_frames, out, out_len);
    }
    for (int i = 0; i < num_frames; i++) free(jpegs[i]);
    free(jpegs);
    free(lens);
    free(dels);
    return rc;
}

/* ---------- Pure-C GIF Delay Parser (for exact L-5 accumulation) ---------- */

static bool gif_skip_subblocks(const uint8_t *gif, size_t len, size_t *pos) {
    while (*pos < len) {
        uint8_t sz = gif[(*pos)++];
        if (sz == 0) return true;
        if (*pos + sz > len) return false;
        *pos += sz;
    }
    return false;
}

int kag_gif_read_delays(const uint8_t *gif, size_t gif_len,
                        uint16_t **out_delays_ms, size_t *out_count,
                        int *out_w, int *out_h) {
    if (!gif || gif_len < 13 || !out_delays_ms || !out_count) return -1;
    *out_delays_ms = NULL;
    *out_count = 0;
    if (memcmp(gif, "GIF87a", 6) != 0 && memcmp(gif, "GIF89a", 6) != 0) return -1;

    int w = (int)get_u16_le(gif + 6);
    int h = (int)get_u16_le(gif + 8);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;

    uint8_t packed = gif[10];
    size_t pos = 13;
    if (packed & 0x80u) {
        size_t gct = 3u * (1u << ((packed & 0x07u) + 1u));
        if (pos + gct > gif_len) return -1;
        pos += gct;
    }

    uint16_t *delays = NULL;
    size_t count = 0;
    size_t cap = 0;
    uint16_t pending_delay_ms = 90;

    while (pos < gif_len) {
        uint8_t intro = gif[pos++];
        if (intro == 0x3Bu) { /* Trailer */
            break;
        } else if (intro == 0x21u) { /* Extension */
            if (pos >= gif_len) break;
            uint8_t label = gif[pos++];
            if (label == 0xF9u && pos + 6 <= gif_len && gif[pos] == 4u) {
                uint16_t delay_cs = get_u16_le(gif + pos + 2);
                uint32_t ms = (uint32_t)delay_cs * 10u;
                if (ms == 0) ms = 90u;
                if (ms < 30u) ms = 30u;
                if (ms > 65535u) ms = 65535u;
                pending_delay_ms = (uint16_t)ms;
                pos += 5;
                if (pos < gif_len && gif[pos] == 0) pos++;
            } else {
                if (!gif_skip_subblocks(gif, gif_len, &pos)) break;
            }
        } else if (intro == 0x2Cu) { /* Image Descriptor */
            if (pos + 9 > gif_len) break;
            uint8_t ipacked = gif[pos + 8];
            pos += 9;
            if (ipacked & 0x80u) {
                size_t lct = 3u * (1u << ((ipacked & 0x07u) + 1u));
                if (pos + lct > gif_len) break;
                pos += lct;
            }
            if (pos >= gif_len) break;
            pos++; /* LZW minimum code size */
            if (!gif_skip_subblocks(gif, gif_len, &pos)) break;

            if (count == cap) {
                size_t ncap = cap ? cap * 2 : 16;
                uint16_t *nd = (uint16_t *)realloc(delays, ncap * sizeof(uint16_t));
                if (!nd) {
                    free(delays);
                    return -1;
                }
                delays = nd;
                cap = ncap;
            }
            delays[count++] = pending_delay_ms;
            pending_delay_ms = 90;
        } else {
            break;
        }
    }

    if (count == 0) {
        free(delays);
        return -1;
    }
    *out_delays_ms = delays;
    *out_count = count;
    return 0;
}

/* ---------- Subprocess Media Packing via ffmpeg/ffprobe ---------- */

static int make_cloexec_pipe(int pfd[2]) {
    if (pipe(pfd) != 0) return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

static pid_t waitpid_eintr(pid_t pid, int *status, int options) {
    pid_t w;
    do {
        w = waitpid(pid, status, options);
    } while (w < 0 && errno == EINTR);
    return w;
}

static void kill_and_reap(pid_t pid) {
    if (pid <= 0) return;
    int status = 0;
    pid_t w = waitpid_eintr(pid, &status, WNOHANG);
    if (w == pid || (w < 0 && errno == ECHILD)) return;
    (void)kill(pid, SIGKILL);
    (void)waitpid_eintr(pid, &status, 0);
}

/* R2-06: Wait for child exit up to monotonic deadline_ms, then SIGKILL+reap. */
static int waitpid_bounded_reap(pid_t pid, int *status_out, int64_t deadline_ms) {
    int status = 0;
    for (;;) {
        pid_t w = waitpid_eintr(pid, &status, WNOHANG);
        if (w == pid) {
            if (status_out) *status_out = status;
            return 0;
        }
        if (w < 0) return -1;
        if (kag_monotonic_ms() >= deadline_ms) {
            kill_and_reap(pid);
            return -1;
        }
        struct timespec ts = { 0, 10000000L }; /* 10 ms */
        (void)nanosleep(&ts, NULL);
    }
}

static int run_cmd_capture_stdout(char *const argv[], uint8_t **out_data, size_t *out_len,
                                  size_t max_bytes) {
    *out_data = NULL;
    *out_len = 0;

    int pfd[2];
    if (make_cloexec_pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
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
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    kag_buf_t buf;
    kag_buf_init(&buf);
    uint8_t tmp[16384];
    bool err_flag = false;
    int64_t deadline = kag_monotonic_ms() + 30000;

    while (true) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) {
            err_flag = true;
            break;
        }
        struct pollfd fds = { pfd[0], POLLIN, 0 };
        int wait_ms = (rem > 250) ? 250 : (int)rem;
        int pr = poll(&fds, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            err_flag = true;
            break;
        }
        if (pr == 0) continue;
        ssize_t r = read(pfd[0], tmp, sizeof(tmp));
        if (r < 0) {
            if (errno == EINTR) continue;
            err_flag = true;
            break;
        }
        if (r == 0) break;
        if (max_bytes > 0 && buf.len + (size_t)r > max_bytes) {
            err_flag = true;
            break;
        }
        if (kag_buf_append(&buf, tmp, (size_t)r) != 0) {
            err_flag = true;
            break;
        }
    }
    close(pfd[0]);

    int status = 0;
    if (err_flag) {
        kill_and_reap(pid);
        kag_buf_free(&buf);
        return -1;
    }
    if (waitpid_bounded_reap(pid, &status, deadline) != 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        kag_buf_free(&buf);
        return -1;
    }

    uint8_t *out = (uint8_t *)realloc(buf.data, buf.len + 1);
    if (!out) {
        kag_buf_free(&buf);
        return -1;
    }
    out[buf.len] = '\0';
    *out_data = out;
    *out_len = buf.len;
    return 0;
}

static bool has_video_ext(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return false;
    static const char *exts[] = { ".mp4", ".webm", ".mov", ".avi", ".mkv", NULL };
    for (int i = 0; exts[i]; i++) {
        size_t l = strlen(exts[i]);
        if (strlen(dot) == l) {
            bool match = true;
            for (size_t k = 0; k < l; k++) {
                if (tolower((unsigned char)dot[k]) != exts[i][k]) {
                    match = false;
                    break;
                }
            }
            if (match) return true;
        }
    }
    return false;
}

static int probe_dimensions(const char *path, int *w_out, int *h_out) {
    char *const argv[] = {
        (char *)"ffprobe", (char *)"-v", (char *)"error",
        (char *)"-select_streams", (char *)"v:0",
        (char *)"-show_entries", (char *)"stream=width,height",
        (char *)"-of", (char *)"csv=s=x:p=0",
        (char *)path, NULL
    };
    uint8_t *raw = NULL;
    size_t len = 0;
    if (run_cmd_capture_stdout(argv, &raw, &len, 4096) != 0) return -1;
    int w = 0, h = 0;
    int matched = sscanf((const char *)raw, "%dx%d", &w, &h);
    free(raw);
    if (matched != 2 || w <= 0 || h <= 0) return -1;
    *w_out = w;
    *h_out = h;
    return 0;
}

static ssize_t read_exact_fd_deadline(int fd, uint8_t *dst, size_t n, int64_t deadline) {
    size_t got = 0;
    while (got < n) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) return -1;
        struct pollfd fds = { fd, POLLIN, 0 };
        int wait_ms = (rem > 250) ? 250 : (int)rem;
        int pr = poll(&fds, 1, wait_ms);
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

int kag_pack_media_to_vcaf(const char *source, int max_w, int max_h,
                           int max_frames, int target_fps, int quality,
                           uint8_t **out_buf, size_t *out_len,
                           char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!source || !source[0] || !out_buf || !out_len) {
        set_media_err(err, err_cap, "invalid media pack arguments");
        return -1;
    }
    *out_buf = NULL;
    *out_len = 0;

    if (max_w <= 0) max_w = 512;
    if (max_h <= 0) max_h = 300;
    if (max_w > 1024) max_w = 1024;
    if (max_h > 600) max_h = 600;
    if (max_frames <= 0) max_frames = 48;
    if (target_fps <= 0) target_fps = 12;
    if (quality <= 0) quality = 78;

    /* Download http(s):// source to a temporary file if needed. */
    char tmp_dl[512];
    tmp_dl[0] = '\0';
    const char *local_path = source;
    if (strncmp(source, "http://", 7) == 0 || strncmp(source, "https://", 8) == 0) {
        kag_http_resp_t dl;
        if (kag_curl_get(source, NULL, 30000, 16u * 1024u * 1024u, &dl) != 0 ||
            dl.status < 200 || dl.status >= 300) {
            set_media_err(err, err_cap, "media download failed: %s (HTTP %d)", dl.err, dl.status);
            kag_http_resp_free(&dl);
            return -1;
        }
        char pdir[256];
        if (kag_private_dir(NULL, "kagamian", pdir, sizeof(pdir)) != 0) {
            kag_http_resp_free(&dl);
            set_media_err(err, err_cap, "failed creating private temp dir");
            return -1;
        }
        char rhex[17];
        if (kag_random_hex(rhex, 8) != 0) {
            kag_http_resp_free(&dl);
            set_media_err(err, err_cap, "urandom failed");
            return -1;
        }
        snprintf(tmp_dl, sizeof(tmp_dl), "%s/media-%s.bin", pdir, rhex);
        if (kag_write_file_atomic(tmp_dl, dl.body, dl.body_len, false, err, err_cap) != 0) {
            kag_http_resp_free(&dl);
            return -1;
        }
        kag_http_resp_free(&dl);
        local_path = tmp_dl;
    }

    int rc = -1;
    uint16_t *gif_delays = NULL;
    size_t gif_count = 0;
    int w0 = 0, h0 = 0;
    bool is_gif = false;
    bool is_video = has_video_ext(source);

    /* Inspect file header for GIF delays (fast, pure C, exact L-5). */
    if (!is_video) {
        uint8_t *file_bytes = NULL;
        size_t file_len = 0;
        if (kag_read_file(local_path, &file_bytes, &file_len, 16u * 1024u * 1024u, NULL, 0) == 0) {
            if (file_len >= 6 &&
                (memcmp(file_bytes, "GIF87a", 6) == 0 || memcmp(file_bytes, "GIF89a", 6) == 0)) {
                if (kag_gif_read_delays(file_bytes, file_len, &gif_delays, &gif_count, &w0, &h0) == 0) {
                    is_gif = true;
                }
            }
            free(file_bytes);
        }
    }

    if (w0 <= 0 || h0 <= 0) {
        if (probe_dimensions(local_path, &w0, &h0) != 0) {
            w0 = max_w;
            h0 = max_h;
        }
    }

    double scale = 1.0;
    double sw = (double)max_w / (double)w0;
    double sh = (double)max_h / (double)h0;
    if (sw < scale) scale = sw;
    if (sh < scale) scale = sh;
    int tw = floor16((int)((double)w0 * scale), 16, max_w);
    int th = floor16((int)((double)h0 * scale), 16, max_h);

    /* Build ffmpeg filter graph compositing alpha onto #10141E background. */
    char vf[512];
    if (is_video) {
        snprintf(vf, sizeof(vf),
                 "fps=%d,scale=%d:%d:force_original_aspect_ratio=decrease,"
                 "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=#10141E",
                 target_fps, tw, th, tw, th);
    } else {
        snprintf(vf, sizeof(vf),
                 "scale=%d:%d:force_original_aspect_ratio=decrease,"
                 "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=#10141E",
                 tw, th, tw, th);
    }

    char max_frames_str[16];
    snprintf(max_frames_str, sizeof(max_frames_str), "%d", max_frames);

    char *argv_vid[] = {
        (char *)"ffmpeg", (char *)"-loglevel", (char *)"error",
        (char *)"-i", (char *)local_path,
        (char *)"-vf", vf,
        (char *)"-frames:v", max_frames_str,
        (char *)"-f", (char *)"rawvideo", (char *)"-pix_fmt", (char *)"rgb24",
        (char *)"pipe:1", NULL
    };
    char *argv_img[] = {
        (char *)"ffmpeg", (char *)"-loglevel", (char *)"error",
        (char *)"-i", (char *)local_path,
        (char *)"-fps_mode", (char *)"passthrough",
        (char *)"-vf", vf,
        (char *)"-f", (char *)"rawvideo", (char *)"-pix_fmt", (char *)"rgb24",
        (char *)"pipe:1", NULL
    };
    char **argv = is_video ? argv_vid : argv_img;

    int pfd[2];
    if (make_cloexec_pipe(pfd) != 0) {
        set_media_err(err, err_cap, "pipe failed: %s", strerror(errno));
        goto cleanup;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        set_media_err(err, err_cap, "fork failed: %s", strerror(errno));
        goto cleanup;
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
        execvp("ffmpeg", argv);
        _exit(127);
    }
    close(pfd[1]);

    size_t frame_bytes = (size_t)tw * (size_t)th * 3u;
    uint8_t *rgb = (uint8_t *)malloc(frame_bytes);
    uint8_t **jpegs = (uint8_t **)calloc((size_t)max_frames, sizeof(uint8_t *));
    size_t   *jlens = (size_t *)calloc((size_t)max_frames, sizeof(size_t));
    uint16_t *dels  = (uint16_t *)calloc((size_t)max_frames, sizeof(uint16_t));
    size_t kept = 0;

    if (!rgb || !jpegs || !jlens || !dels) {
        close(pfd[0]);
        kill_and_reap(pid);
        free(rgb); free(jpegs); free(jlens); free(dels);
        set_media_err(err, err_cap, "out of memory");
        goto cleanup;
    }

    size_t step = 1;
    if (is_gif && gif_count > (size_t)max_frames) {
        step = (gif_count + (size_t)max_frames - 1u) / (size_t)max_frames;
        if (step < 1) step = 1;
    }

    uint16_t video_delay = (uint16_t)(1000 / (target_fps > 0 ? target_fps : 12));
    if (video_delay < 40) video_delay = 40;

    size_t idx = 0;
    bool pipe_err = false;
    int64_t deadline = kag_monotonic_ms() + 60000;
    while (true) {
        ssize_t got = read_exact_fd_deadline(pfd[0], rgb, frame_bytes, deadline);
        if (got < 0) {
            pipe_err = true;
            break;
        }
        if (got == 0) break;
        if ((size_t)got < frame_bytes) break;

        uint32_t d_ms;
        if (is_video) {
            d_ms = video_delay;
        } else if (is_gif && idx < gif_count) {
            d_ms = gif_delays[idx];
        } else {
            d_ms = 90;
        }
        if (d_ms < 30) d_ms = 30;
        if (d_ms > 65535) d_ms = 65535;

        /* L-5: Add skipped frame durations to the *previous* kept frame so intervals
         * and trailing duration are preserved accurately! */
        if ((idx % step) == 0 && kept < (size_t)max_frames) {
            if (kag_jpeg_encode_rgb24(rgb, tw, th, quality, &jpegs[kept], &jlens[kept]) != 0) {
                pipe_err = true;
                break;
            }
            dels[kept] = (uint16_t)d_ms;
            kept++;
        } else if (kept > 0) {
            uint32_t acc = (uint32_t)dels[kept - 1] + d_ms;
            dels[kept - 1] = (uint16_t)(acc > 65535u ? 65535u : acc);
        }
        idx++;
        if (is_video && kept >= (size_t)max_frames) break;
    }

    close(pfd[0]);
    free(rgb);

    int status = 0;
    if (pipe_err || (is_video && kept >= (size_t)max_frames)) {
        kill_and_reap(pid);
    } else {
        if (waitpid_bounded_reap(pid, &status, deadline) != 0 ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            pipe_err = true;
        }
    }

    if (pipe_err || kept == 0) {
        set_media_err(err, err_cap, "ffmpeg produced no valid frames for %s", source);
        for (size_t i = 0; i < kept; i++) free(jpegs[i]);
        free(jpegs); free(jlens); free(dels);
        goto cleanup;
    }

    if (kept == 1) {
        *out_buf = jpegs[0];
        *out_len = jlens[0];
        jpegs[0] = NULL;
        rc = 0;
    } else {
        rc = kag_vcaf_build((uint16_t)tw, (uint16_t)th,
                            (const uint8_t *const *)jpegs, jlens, dels, kept,
                            out_buf, out_len);
        if (rc != 0) set_media_err(err, err_cap, "failed building VCAF container");
    }

    for (size_t i = 0; i < kept; i++) free(jpegs[i]);
    free(jpegs);
    free(jlens);
    free(dels);

cleanup:
    free(gif_delays);
    if (tmp_dl[0]) (void)unlink(tmp_dl);
    return rc;
}

/* ---------- Frame-Diff Scorer (face-desk --watch) ---------- */

static void downsample_luma_64x36(const uint8_t *rgb, int w, int h, uint8_t grid[64 * 36]) {
    const int gw = 64, gh = 36;
    for (int gy = 0; gy < gh; gy++) {
        int y0 = (gy * h) / gh;
        int y1 = ((gy + 1) * h) / gh;
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > h) y1 = h;
        for (int gx = 0; gx < gw; gx++) {
            int x0 = (gx * w) / gw;
            int x1 = ((gx + 1) * w) / gw;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > w) x1 = w;
            uint32_t acc = 0;
            uint32_t cnt = 0;
            for (int y = y0; y < y1; y++) {
                const uint8_t *row = rgb + (size_t)y * (size_t)w * 3u;
                for (int x = x0; x < x1; x++) {
                    const uint8_t *p = row + (size_t)x * 3u;
                    acc += (uint32_t)(77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8;
                    cnt++;
                }
            }
            grid[gy * gw + gx] = (uint8_t)(cnt ? (acc / cnt) : 0);
        }
    }
}

static double diff_luma_grids(const uint8_t g1[64 * 36], const uint8_t g2[64 * 36]) {
    const int n = 64 * 36;
    uint32_t abs_sum = 0;
    uint32_t changed = 0;
    for (int i = 0; i < n; i++) {
        int d = (int)g1[i] - (int)g2[i];
        if (d < 0) d = -d;
        abs_sum += (uint32_t)d;
        if (d > 18) changed++;
    }
    double mean_abs = ((double)abs_sum / (double)n) / 255.0;
    double changed_frac = (double)changed / (double)n;
    double score = 0.6 * mean_abs + 0.4 * changed_frac;
    if (score < 0.0) score = 0.0;
    if (score > 1.0) score = 1.0;
    return floor(score * 10000.0 + 0.5) / 10000.0;
}

double kag_frame_diff_score(const uint8_t *rgb_a, const uint8_t *rgb_b,
                            int width, int height) {
    if (!rgb_a && !rgb_b) return 0.0;
    if (!rgb_a || !rgb_b || width <= 0 || height <= 0) return 1.0;
    size_t nbytes = (size_t)width * (size_t)height * 3u;
    if (memcmp(rgb_a, rgb_b, nbytes) == 0) return 0.0;

    uint8_t g1[64 * 36];
    uint8_t g2[64 * 36];
    downsample_luma_64x36(rgb_a, width, height, g1);
    downsample_luma_64x36(rgb_b, width, height, g2);
    return diff_luma_grids(g1, g2);
}

static const uint8_t *jpeg_scan_slice(const uint8_t *buf, size_t len, size_t *out_len) {
    for (size_t i = 0; i + 14 < len; i++) {
        if (buf[i] == 0xFFu && buf[i + 1] == 0xDAu) {
            *out_len = len - (i + 12);
            return buf + i + 12;
        }
    }
    *out_len = len;
    return buf;
}

static double jpeg_diff_fallback(const uint8_t *a, size_t la, const uint8_t *b, size_t lb) {
    size_t sla = 0, slb = 0;
    const uint8_t *sa = jpeg_scan_slice(a, la, &sla);
    const uint8_t *sb = jpeg_scan_slice(b, lb, &slb);
    if (sla == slb && memcmp(sa, sb, sla) == 0) return 0.0;
    if (sla == 0 || slb == 0) return 1.0;

    double max_len = (double)(sla > slb ? sla : slb);
    double len_delta = fabs((double)sla - (double)slb) / max_len;

    uint32_t ha[64] = {0}, hb[64] = {0};
    size_t step_a = sla / 4096u;
    if (step_a < 1) step_a = 1;
    size_t step_b = slb / 4096u;
    if (step_b < 1) step_b = 1;
    uint32_t ca = 0, cb = 0;
    for (size_t i = 0; i < sla; i += step_a) { ha[sa[i] >> 2]++; ca++; }
    for (size_t i = 0; i < slb; i += step_b) { hb[sb[i] >> 2]++; cb++; }
    double hist_l1 = 0.0;
    for (int i = 0; i < 64; i++) {
        hist_l1 += fabs((double)ha[i] / (double)ca - (double)hb[i] / (double)cb);
    }
    hist_l1 *= 0.5;

    size_t ns = sla < slb ? sla : slb;
    if (ns > 256) ns = 256;
    double dsum = 0.0;
    for (size_t i = 0; i < ns; i++) {
        size_t ia = (ns > 1) ? (i * (sla - 1)) / (ns - 1) : 0;
        size_t ib = (ns > 1) ? (i * (slb - 1)) / (ns - 1) : 0;
        int d = (int)sa[ia] - (int)sb[ib];
        if (d < 0) d = -d;
        dsum += (double)d / 255.0;
    }
    double sample_diff = dsum / (double)ns;
    double score = 0.35 * len_delta + 0.35 * hist_l1 + 0.30 * sample_diff;
    if (score < 0.0) score = 0.0;
    if (score > 1.0) score = 1.0;
    return floor(score * 10000.0 + 0.5) / 10000.0;
}

double kag_jpeg_diff_score(const uint8_t *jpeg_a, size_t len_a,
                           const uint8_t *jpeg_b, size_t len_b) {
    if ((!jpeg_a || len_a == 0) && (!jpeg_b || len_b == 0)) return 0.0;
    if (!jpeg_a || len_a == 0 || !jpeg_b || len_b == 0) return 1.0;
    if (len_a == len_b && memcmp(jpeg_a, jpeg_b, len_a) == 0) return 0.0;

    uint8_t *rgb_a = NULL, *rgb_b = NULL;
    int wa = 0, ha = 0, wb = 0, hb = 0;
    if (kag_jpeg_decode_rgb24(jpeg_a, len_a, &rgb_a, &wa, &ha) == 0 &&
        kag_jpeg_decode_rgb24(jpeg_b, len_b, &rgb_b, &wb, &hb) == 0) {
        uint8_t g1[64 * 36];
        uint8_t g2[64 * 36];
        downsample_luma_64x36(rgb_a, wa, ha, g1);
        downsample_luma_64x36(rgb_b, wb, hb, g2);
        free(rgb_a);
        free(rgb_b);
        return diff_luma_grids(g1, g2);
    }
    free(rgb_a);
    free(rgb_b);
    return jpeg_diff_fallback(jpeg_a, len_a, jpeg_b, len_b);
}

void kag_fit_rgb24_letterbox(const uint8_t *src, int sw, int sh,
                             uint8_t *dst, int tw, int th) {
    if (!dst || tw <= 0 || th <= 0) return;
    /* Fill #10141E background */
    size_t n = (size_t)tw * (size_t)th;
    uint8_t *bg = dst;
    for (size_t i = 0; i < n; i++) {
        bg[0] = 16;
        bg[1] = 20;
        bg[2] = 30;
        bg += 3;
    }
    if (!src || sw <= 0 || sh <= 0) return;

    double scale = (double)tw / (double)sw;
    double sy = (double)th / (double)sh;
    if (sy < scale) scale = sy;
    if (scale > 1.0) scale = 1.0;

    int nw = (int)llround((double)sw * scale);
    int nh = (int)llround((double)sh * scale);
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    if (nw > tw) nw = tw;
    if (nh > th) nh = th;
    int ox = (tw - nw) / 2;
    int oy = (th - nh) / 2;

    if (nw == sw && nh == sh) {
        size_t row_bytes = (size_t)nw * 3u;
        for (int y = 0; y < nh; y++) {
            memcpy(dst + ((size_t)(oy + y) * (size_t)tw + (size_t)ox) * 3u,
                   src + (size_t)y * row_bytes, row_bytes);
        }
        return;
    }

    /* Precompute integer fixed-point horizontal LUTs (0..256 weights) once per resize. */
    enum { STACK_LUT_MAX = 1024 };
    size_t   stack_x0[STACK_LUT_MAX];
    size_t   stack_x1[STACK_LUT_MAX];
    uint16_t stack_wx[STACK_LUT_MAX];
    size_t   *x0_off = stack_x0;
    size_t   *x1_off = stack_x1;
    uint16_t *wx_lut = stack_wx;
    bool heap_lut = (nw > STACK_LUT_MAX);
    if (heap_lut) {
        x0_off = (size_t *)malloc((size_t)nw * sizeof(size_t));
        x1_off = (size_t *)malloc((size_t)nw * sizeof(size_t));
        wx_lut = (uint16_t *)malloc((size_t)nw * sizeof(uint16_t));
        if (!x0_off || !x1_off || !wx_lut) {
            free(x0_off);
            free(x1_off);
            free(wx_lut);
            return;
        }
    }

    for (int x = 0; x < nw; x++) {
        uint32_t fx = (nw > 1 && sw > 1)
            ? (uint32_t)(((uint64_t)x * (uint64_t)(sw - 1) * 256u +
                          (uint64_t)(nw - 1) / 2u) / (uint64_t)(nw - 1))
            : 0u;
        int ix0 = (int)(fx >> 8);
        if (ix0 >= sw) ix0 = sw - 1;
        int ix1 = (ix0 + 1 < sw) ? (ix0 + 1) : ix0;
        x0_off[x] = (size_t)ix0 * 3u;
        x1_off[x] = (size_t)ix1 * 3u;
        wx_lut[x] = (ix0 == ix1) ? 0u : (uint16_t)(fx & 0xFFu);
    }

    size_t src_stride = (size_t)sw * 3u;
    size_t dst_stride = (size_t)tw * 3u;
    for (int y = 0; y < nh; y++) {
        uint32_t fy = (nh > 1 && sh > 1)
            ? (uint32_t)(((uint64_t)y * (uint64_t)(sh - 1) * 256u +
                          (uint64_t)(nh - 1) / 2u) / (uint64_t)(nh - 1))
            : 0u;
        int iy0 = (int)(fy >> 8);
        if (iy0 >= sh) iy0 = sh - 1;
        int iy1 = (iy0 + 1 < sh) ? (iy0 + 1) : iy0;
        uint32_t wy = (iy0 == iy1) ? 0u : (fy & 0xFFu);
        uint32_t iwy = 256u - wy;

        const uint8_t *r0 = src + (size_t)iy0 * src_stride;
        const uint8_t *r1 = src + (size_t)iy1 * src_stride;
        uint8_t *drow = dst + (size_t)(oy + y) * dst_stride + (size_t)ox * 3u;
        for (int x = 0; x < nw; x++) {
            uint32_t wx = wx_lut[x];
            uint32_t iwx = 256u - wx;
            uint32_t w00 = iwx * iwy;
            uint32_t w10 = wx  * iwy;
            uint32_t w01 = iwx * wy;
            uint32_t w11 = wx  * wy;
            const uint8_t *p00 = r0 + x0_off[x];
            const uint8_t *p10 = r0 + x1_off[x];
            const uint8_t *p01 = r1 + x0_off[x];
            const uint8_t *p11 = r1 + x1_off[x];
            drow[0] = (uint8_t)(((uint32_t)p00[0] * w00 + (uint32_t)p10[0] * w10 +
                                 (uint32_t)p01[0] * w01 + (uint32_t)p11[0] * w11) >> 16);
            drow[1] = (uint8_t)(((uint32_t)p00[1] * w00 + (uint32_t)p10[1] * w10 +
                                 (uint32_t)p01[1] * w01 + (uint32_t)p11[1] * w11) >> 16);
            drow[2] = (uint8_t)(((uint32_t)p00[2] * w00 + (uint32_t)p10[2] * w10 +
                                 (uint32_t)p01[2] * w01 + (uint32_t)p11[2] * w11) >> 16);
            drow += 3;
        }
    }

    if (heap_lut) {
        free(x0_off);
        free(x1_off);
        free(wx_lut);
    }
}
