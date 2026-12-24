/* Write PNG pictures from raw pixels, for looking at test renders. */
#pragma once

#include <stdint.h>

/* rgb: width*height pixels, 3 bytes each (red, green, blue). Returns 0 on success. */
int png_write_rgb(const char *path, const uint8_t *rgb, int width, int height);

/* pixels: width*height values in the screen's 16-bit colour format. */
int png_write_rgb565(const char *path, const uint16_t *pixels, int width, int height);
