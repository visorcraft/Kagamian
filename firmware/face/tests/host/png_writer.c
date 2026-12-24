/*
 * Write a PNG picture from raw RGB pixels, with no library: the data is stored
 * uncompressed, which keeps this file small and is plenty for test pictures.
 */
#include "png_writer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t s_crc_table[256];
static int s_crc_ready;

static void crc_init(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) {
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        s_crc_table[n] = c;
    }
    s_crc_ready = 1;
}

static uint32_t crc32_of(uint32_t crc, const uint8_t *data, size_t length)
{
    if (!s_crc_ready) {
        crc_init();
    }
    crc ^= 0xFFFFFFFFu;
    for (size_t i = 0; i < length; i++) {
        crc = s_crc_table[(crc ^ data[i]) & 255] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

static void put_big_endian(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)(value >> 24);
    out[1] = (uint8_t)(value >> 16);
    out[2] = (uint8_t)(value >> 8);
    out[3] = (uint8_t)value;
}

static int append(uint8_t **out, size_t *length, size_t *capacity, const void *data, size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (n > SIZE_MAX - *length) {
        return -1;
    }
    const size_t needed = *length + n;
    if (needed > *capacity) {
        size_t next_cap;
        if (needed > (SIZE_MAX - 1024u) / 2u) {
            next_cap = needed;
        } else {
            next_cap = needed * 2u + 1024u;
        }
        uint8_t *grown = realloc(*out, next_cap);
        if (grown == NULL) {
            return -1;
        }
        *out = grown;
        *capacity = next_cap;
    }
    memcpy(*out + *length, data, n);
    *length += n;
    return 0;
}

static int append_chunk(uint8_t **out, size_t *length, size_t *capacity, const char type[4],
                        const uint8_t *data, size_t n)
{
    uint8_t header[8];
    put_big_endian(header, (uint32_t)n);
    memcpy(header + 4, type, 4);
    if (append(out, length, capacity, header, 8) != 0) {
        return -1;
    }
    if (n > 0 && append(out, length, capacity, data, n) != 0) {
        return -1;
    }
    uint32_t crc = crc32_of(0, (const uint8_t *)type, 4);
    crc = crc32_of(crc, data, n); /* continue the same crc */
    uint8_t tail[4];
    put_big_endian(tail, crc);
    if (append(out, length, capacity, tail, 4) != 0) {
        return -1;
    }
    return 0;
}

int png_write_rgb(const char *path, const uint8_t *rgb, int width, int height)
{
    if (path == NULL || rgb == NULL || width <= 0 || height <= 0) {
        return -1;
    }
    const size_t row_bytes = 1u + (size_t)width * 3u;
    if ((size_t)height > SIZE_MAX / row_bytes) {
        return -1;
    }
    const size_t raw_length = (size_t)height * row_bytes;
    uint8_t *raw = malloc(raw_length);
    uint8_t *file = NULL;
    uint8_t *zlib = NULL;
    size_t length = 0, capacity = 0;
    size_t zlib_length = 0, zlib_capacity = 0;
    int result = -1;
    if (raw == NULL) {
        return -1;
    }
    for (int y = 0; y < height; y++) {
        raw[(size_t)y * row_bytes] = 0; /* filter: none */
        memcpy(raw + (size_t)y * row_bytes + 1, rgb + (size_t)y * (size_t)width * 3u,
               (size_t)width * 3u);
    }

    static const uint8_t signature[8] = { 137, 'P', 'N', 'G', 13, 10, 26, 10 };
    if (append(&file, &length, &capacity, signature, 8) != 0) {
        goto cleanup;
    }

    uint8_t ihdr[13];
    put_big_endian(ihdr, (uint32_t)width);
    put_big_endian(ihdr + 4, (uint32_t)height);
    ihdr[8] = 8; /* bits per sample */
    ihdr[9] = 2; /* colour type: RGB */
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    if (append_chunk(&file, &length, &capacity, "IHDR", ihdr, 13) != 0) {
        goto cleanup;
    }

    /* zlib stream made of stored (uncompressed) blocks. */
    if (append(&zlib, &zlib_length, &zlib_capacity, "\x78\x01", 2) != 0) {
        goto cleanup;
    }
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw_length; i++) {
        a = (a + raw[i]) % 65521;
        b = (b + a) % 65521;
    }
    size_t at = 0;
    while (at < raw_length) {
        size_t block = raw_length - at;
        if (block > 65535) {
            block = 65535;
        }
        uint8_t header[5];
        header[0] = (at + block == raw_length) ? 1 : 0;
        header[1] = (uint8_t)(block & 255);
        header[2] = (uint8_t)(block >> 8);
        header[3] = (uint8_t)(~block & 255);
        header[4] = (uint8_t)((~block >> 8) & 255);
        if (append(&zlib, &zlib_length, &zlib_capacity, header, 5) != 0 ||
            append(&zlib, &zlib_length, &zlib_capacity, raw + at, block) != 0) {
            goto cleanup;
        }
        at += block;
    }
    uint8_t adler[4];
    put_big_endian(adler, (b << 16) | a);
    if (append(&zlib, &zlib_length, &zlib_capacity, adler, 4) != 0 ||
        append_chunk(&file, &length, &capacity, "IDAT", zlib, zlib_length) != 0 ||
        append_chunk(&file, &length, &capacity, "IEND", NULL, 0) != 0) {
        goto cleanup;
    }

    FILE *handle = fopen(path, "wb");
    if (handle != NULL) {
        if (fwrite(file, 1, length, handle) == length) {
            result = 0;
        }
        fclose(handle);
    }

cleanup:
    free(zlib);
    free(file);
    free(raw);
    return result;
}

int png_write_rgb565(const char *path, const uint16_t *pixels, int width, int height)
{
    if (path == NULL || pixels == NULL || width <= 0 || height <= 0) {
        return -1;
    }
    const size_t n = (size_t)width * (size_t)height;
    if (n > SIZE_MAX / 3u) {
        return -1;
    }
    uint8_t *rgb = malloc(n * 3u);
    if (rgb == NULL) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        rgb[i * 3] = (uint8_t)(((pixels[i] >> 11) & 31) << 3);
        rgb[i * 3 + 1] = (uint8_t)(((pixels[i] >> 5) & 63) << 2);
        rgb[i * 3 + 2] = (uint8_t)((pixels[i] & 31) << 3);
    }
    const int result = png_write_rgb(path, rgb, width, height);
    free(rgb);
    return result;
}
