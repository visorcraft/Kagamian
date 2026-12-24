/*
 * face_gif: compact GIF87a/GIF89a decoder with LZW, local color tables,
 * transparency, interlacing, and disposal methods 0..3.
 */
#include "face_gif.h"

#include <stdlib.h>
#include <string.h>

#define GIF_MAX_WIDTH  1024
#define GIF_MAX_HEIGHT 600
#define LZW_MAX_CODES  4096

static inline uint16_t rgb_to_565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static void skip_subblocks(const uint8_t *data, size_t size, size_t *pos)
{
    while (*pos < size) {
        const uint8_t len = data[(*pos)++];
        if (len == 0) return;
        if (*pos + len > size) {
            *pos = size;
            return;
        }
        *pos += len;
    }
}

int face_gif_open(face_gif_t *gif, const uint8_t *data, size_t size,
                  void *(*alloc_fn)(size_t), void (*free_fn)(void *))
{
    if (gif == NULL || data == NULL || size < 14) {
        return -1;
    }
    if (memcmp(data, "GIF87a", 6) != 0 && memcmp(data, "GIF89a", 6) != 0) {
        return -1;
    }
    memset(gif, 0, sizeof(*gif));
    gif->alloc_fn = alloc_fn ? alloc_fn : malloc;
    gif->free_fn = free_fn ? free_fn : free;
    gif->data = data;
    gif->size = size;

    gif->width = (int)read_le16(data + 6);
    gif->height = (int)read_le16(data + 8);
    if (gif->width <= 0 || gif->height <= 0 ||
        gif->width > GIF_MAX_WIDTH || gif->height > GIF_MAX_HEIGHT) {
        return -1;
    }

    const uint8_t packed = data[10];
    const uint8_t bg_idx = data[11];
    size_t pos = 13;

    if (packed & 0x80) {
        const int count = 1 << ((packed & 0x07) + 1);
        if (pos + (size_t)count * 3 > size) {
            return -1;
        }
        gif->gct_size = count;
        for (int i = 0; i < count; i++) {
            gif->gct[i] = rgb_to_565(data[pos], data[pos + 1], data[pos + 2]);
            pos += 3;
        }
        if (bg_idx < count) {
            gif->bg_color = gif->gct[bg_idx];
        }
    } else {
        gif->bg_color = rgb_to_565(16, 20, 30);
    }

    const size_t pixels = (size_t)gif->width * (size_t)gif->height;
    gif->canvas = (uint16_t *)gif->alloc_fn(pixels * sizeof(uint16_t));
    if (gif->canvas == NULL) {
        return -1;
    }
    gif->prev_canvas = (uint16_t *)gif->alloc_fn(pixels * sizeof(uint16_t));
    if (gif->prev_canvas == NULL) {
        gif->free_fn(gif->canvas);
        gif->canvas = NULL;
        return -1;
    }

    gif->frames_start = pos;
    gif->pos = pos;
    gif->delay_ms = 100;
    gif->loop_count = -1;
    face_gif_rewind(gif);
    return 0;
}

void face_gif_rewind(face_gif_t *gif)
{
    if (gif == NULL || gif->canvas == NULL) return;
    gif->pos = gif->frames_start;
    gif->frame_index = 0;
    gif->last_disposal = 0;
    gif->has_prev_frame = false;
    const size_t pixels = (size_t)gif->width * (size_t)gif->height;
    for (size_t i = 0; i < pixels; i++) {
        gif->canvas[i] = gif->bg_color;
    }
    memcpy(gif->prev_canvas, gif->canvas, pixels * sizeof(uint16_t));
}

void face_gif_close(face_gif_t *gif)
{
    if (gif == NULL) return;
    void (*fn)(void *) = gif->free_fn ? gif->free_fn : free;
    if (gif->canvas != NULL) {
        fn(gif->canvas);
        gif->canvas = NULL;
    }
    if (gif->prev_canvas != NULL) {
        fn(gif->prev_canvas);
        gif->prev_canvas = NULL;
    }
}

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t pos;
    int block_rem;
    uint32_t bit_buf;
    int bit_cnt;
} gif_bits_t;

static int bits_read(gif_bits_t *b, int nbits)
{
    while (b->bit_cnt < nbits) {
        if (b->block_rem == 0) {
            if (b->pos >= b->size) return -1;
            b->block_rem = b->data[b->pos++];
            if (b->block_rem == 0) return -1;
        }
        if (b->pos >= b->size) return -1;
        b->bit_buf |= ((uint32_t)b->data[b->pos++]) << b->bit_cnt;
        b->bit_cnt += 8;
        b->block_rem--;
    }
    const int val = (int)(b->bit_buf & ((1u << nbits) - 1u));
    b->bit_buf >>= nbits;
    b->bit_cnt -= nbits;
    return val;
}

static void apply_prev_disposal(face_gif_t *gif)
{
    if (!gif->has_prev_frame) return;
    if (gif->last_disposal == 2) {
        const int x0 = (gif->last_x < 0) ? 0 : gif->last_x;
        const int y0 = (gif->last_y < 0) ? 0 : gif->last_y;
        int x1 = gif->last_x + gif->last_w;
        int y1 = gif->last_y + gif->last_h;
        if (x1 > gif->width) x1 = gif->width;
        if (y1 > gif->height) y1 = gif->height;
        for (int y = y0; y < y1; y++) {
            uint16_t *row = gif->canvas + (size_t)y * (size_t)gif->width;
            for (int x = x0; x < x1; x++) {
                row[x] = gif->bg_color;
            }
        }
    } else if (gif->last_disposal == 3) {
        const size_t pixels = (size_t)gif->width * (size_t)gif->height;
        memcpy(gif->canvas, gif->prev_canvas, pixels * sizeof(uint16_t));
    }
}

static int decode_image(face_gif_t *gif, const uint16_t *palette, int pal_size,
                        int ix, int iy, int iw, int ih, bool interlaced,
                        int trans_idx, int disposal, uint16_t delay_ms)
{
    if (gif->pos >= gif->size) return -1;
    const int min_code_size = gif->data[gif->pos++];
    if (min_code_size < 2 || min_code_size > 8) {
        return -1;
    }

    if (disposal == 3) {
        const size_t pixels = (size_t)gif->width * (size_t)gif->height;
        memcpy(gif->prev_canvas, gif->canvas, pixels * sizeof(uint16_t));
    }

    int16_t *prefix = (int16_t *)gif->alloc_fn(LZW_MAX_CODES * sizeof(int16_t));
    uint8_t *suffix = (uint8_t *)gif->alloc_fn(LZW_MAX_CODES);
    uint8_t *stack = (uint8_t *)gif->alloc_fn(LZW_MAX_CODES);
    if (prefix == NULL || suffix == NULL || stack == NULL) {
        gif->free_fn(prefix);
        gif->free_fn(suffix);
        gif->free_fn(stack);
        return -1;
    }

    const int clear_code = 1 << min_code_size;
    const int eoi_code = clear_code + 1;
    int code_size = min_code_size + 1;
    int next_code = eoi_code + 1;
    int prev_code = -1;
    int first_char = 0;

    for (int i = 0; i < clear_code; i++) {
        prefix[i] = -1;
        suffix[i] = (uint8_t)i;
    }

    gif_bits_t bits = {
        .data = gif->data,
        .size = gif->size,
        .pos = gif->pos,
    };

    const size_t total_pixels = (size_t)iw * (size_t)ih;
    size_t out_idx = 0;
    bool decode_err = false;
    int pass = 0;
    int row_y = 0;
    int col_x = 0;
    static const int interlace_start[4] = { 0, 4, 2, 1 };
    static const int interlace_step[4]  = { 8, 8, 4, 2 };

    while (out_idx < total_pixels) {
        const int code = bits_read(&bits, code_size);
        if (code < 0) {
            decode_err = true;
            break;
        }
        if (code == eoi_code) {
            break;
        }
        if (code == clear_code) {
            code_size = min_code_size + 1;
            next_code = eoi_code + 1;
            prev_code = -1;
            continue;
        }
        int sp = 0;
        int cur = code;
        if (cur >= next_code) {
            if (prev_code < 0 || cur > next_code) {
                decode_err = true;
                break;
            }
            stack[sp++] = (uint8_t)first_char;
            cur = prev_code;
        }
        while (cur >= clear_code && sp < LZW_MAX_CODES) {
            stack[sp++] = suffix[cur];
            cur = prefix[cur];
            if (cur < 0) break;
        }
        if (cur < 0 || sp >= LZW_MAX_CODES) {
            decode_err = true;
            break;
        }
        first_char = suffix[cur];
        stack[sp++] = (uint8_t)first_char;

        while (sp > 0 && out_idx < total_pixels) {
            const uint8_t idx = stack[--sp];
            const int dst_x = ix + col_x;
            const int dst_y = iy + row_y;
            if (idx != trans_idx && idx < pal_size &&
                dst_x >= 0 && dst_x < gif->width &&
                dst_y >= 0 && dst_y < gif->height) {
                gif->canvas[(size_t)dst_y * (size_t)gif->width + (size_t)dst_x] = palette[idx];
            }
            out_idx++;
            col_x++;
            if (col_x >= iw) {
                col_x = 0;
                if (!interlaced) {
                    row_y++;
                } else {
                    row_y += interlace_step[pass];
                    while (row_y >= ih && pass < 3) {
                        pass++;
                        row_y = interlace_start[pass];
                    }
                }
            }
        }

        if (prev_code >= 0 && next_code < LZW_MAX_CODES) {
            prefix[next_code] = (int16_t)prev_code;
            suffix[next_code] = (uint8_t)first_char;
            next_code++;
            if (next_code == (1 << code_size) && code_size < 12) {
                code_size++;
            }
        }
        prev_code = code;
    }

    gif->free_fn(prefix);
    gif->free_fn(suffix);
    gif->free_fn(stack);

    /* Advance past remaining LZW sub-blocks cleanly. */
    size_t scan = bits.pos;
    if (bits.block_rem > 0) {
        if (scan + (size_t)bits.block_rem <= gif->size) scan += (size_t)bits.block_rem;
        else scan = gif->size;
    }
    skip_subblocks(gif->data, gif->size, &scan);
    gif->pos = scan;

    if (decode_err || out_idx < total_pixels) {
        return -1;
    }

    gif->last_disposal = disposal;
    gif->last_x = ix;
    gif->last_y = iy;
    gif->last_w = iw;
    gif->last_h = ih;
    gif->has_prev_frame = true;
    gif->delay_ms = (delay_ms < 20) ? 100 : delay_ms;
    gif->frame_index++;
    return 1;
}

int face_gif_next_frame(face_gif_t *gif, uint16_t *delay_ms_out)
{
    if (gif == NULL || gif->canvas == NULL) return -1;

    int disposal = 0;
    int trans_idx = -1;
    uint16_t delay_ms = 100;

    while (gif->pos < gif->size) {
        const uint8_t intro = gif->data[gif->pos++];
        if (intro == 0x3B) {
            /* Trailer: end of GIF stream. */
            return 0;
        }
        if (intro == 0x21) {
            if (gif->pos >= gif->size) return 0;
            const uint8_t label = gif->data[gif->pos++];
            if (label == 0xF9) {
                /* Graphic Control Extension */
                if (gif->pos >= gif->size) return -1;
                const uint8_t blk = gif->data[gif->pos++];
                if (gif->pos + blk > gif->size) return -1;
                if (blk == 4) {
                    const uint8_t packed = gif->data[gif->pos];
                    disposal = (packed >> 2) & 0x07;
                    const bool has_trans = (packed & 0x01) != 0;
                    const uint32_t raw_delay_ms = (uint32_t)read_le16(gif->data + gif->pos + 1) * 10u;
                    delay_ms = (raw_delay_ms > UINT16_MAX) ? UINT16_MAX : (uint16_t)raw_delay_ms;
                    const uint8_t t = gif->data[gif->pos + 3];
                    trans_idx = has_trans ? (int)t : -1;
                }
                gif->pos += blk;
                skip_subblocks(gif->data, gif->size, &gif->pos);
            } else if (label == 0xFF) {
                /* Application extension (check NETSCAPE2.0 loop count) */
                if (gif->pos < gif->size && gif->data[gif->pos] == 11 &&
                    gif->pos + 12 <= gif->size &&
                    memcmp(gif->data + gif->pos + 1, "NETSCAPE2.0", 11) == 0) {
                    gif->pos += 12;
                    if (gif->pos + 4 <= gif->size && gif->data[gif->pos] == 3) {
                        gif->loop_count = (int)read_le16(gif->data + gif->pos + 2);
                    }
                    skip_subblocks(gif->data, gif->size, &gif->pos);
                } else {
                    skip_subblocks(gif->data, gif->size, &gif->pos);
                }
            } else {
                skip_subblocks(gif->data, gif->size, &gif->pos);
            }
            continue;
        }
        if (intro == 0x2C) {
            /* Image Descriptor */
            if (gif->pos + 9 > gif->size) return -1;
            const int ix = (int)read_le16(gif->data + gif->pos);
            const int iy = (int)read_le16(gif->data + gif->pos + 2);
            const int iw = (int)read_le16(gif->data + gif->pos + 4);
            const int ih = (int)read_le16(gif->data + gif->pos + 6);
            const uint8_t packed = gif->data[gif->pos + 8];
            gif->pos += 9;

            const bool has_lct = (packed & 0x80) != 0;
            const bool interlaced = (packed & 0x40) != 0;
            uint16_t lct[256];
            const uint16_t *pal = gif->gct;
            int pal_size = gif->gct_size;

            if (has_lct) {
                pal_size = 1 << ((packed & 0x07) + 1);
                if (gif->pos + (size_t)pal_size * 3 > gif->size) return -1;
                for (int i = 0; i < pal_size; i++) {
                    lct[i] = rgb_to_565(gif->data[gif->pos], gif->data[gif->pos + 1],
                                        gif->data[gif->pos + 2]);
                    gif->pos += 3;
                }
                pal = lct;
            }
            if (pal_size <= 0 || iw <= 0 || ih <= 0 ||
                ix < 0 || iy < 0 ||
                iw > gif->width || ih > gif->height ||
                ix > gif->width || iy > gif->height) {
                return -1;
            }
            const size_t canvas_pixels = (size_t)gif->width * (size_t)gif->height;
            if ((size_t)iw > canvas_pixels / (size_t)ih) {
                return -1;
            }

            apply_prev_disposal(gif);
            const int rc = decode_image(gif, pal, pal_size, ix, iy, iw, ih,
                                        interlaced, trans_idx, disposal, delay_ms);
            if (rc == 1 && delay_ms_out != NULL) {
                *delay_ms_out = gif->delay_ms;
            }
            return rc;
        }
        return -1;
    }
    return 0;
}
