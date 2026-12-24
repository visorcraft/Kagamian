/*
 * The screen of the ESP32-P4X-Function-EV-Board: 1024 x 600, 16-bit colour.
 *
 * Two full frame buffers live in the extra RAM. One is shown while the other
 * is drawn into; display_show() makes a buffer the shown one at the next frame.
 * display_wait_vsync() waits for that moment, so a caller never draws into a
 * buffer the screen is still reading.
 */
#pragma once

#include <stdint.h>

#include "esp_err.h"

#define DISPLAY_WIDTH 1024
#define DISPLAY_HEIGHT 600

/* Switch the screen on. Returns an error if it could not be started. */
esp_err_t display_init(void);

int display_width(void);
int display_height(void);

/* The two frame buffers, 0 and 1. */
uint16_t *display_frame_buffer(int index);

/* Wait until the screen has finished showing a frame. Returns ESP_OK, or
 * ESP_ERR_TIMEOUT when no frame completed in time. */
esp_err_t display_wait_vsync(uint32_t timeout_ms);

/* Start showing a frame buffer. Takes effect at the next frame. */
esp_err_t display_show(uint16_t *frame);

/* The frame buffer being shown at the moment. */
uint16_t *display_shown(void);

/* What to do with the backlight pin (GPIO26, which the kit wires to the PWM
 * input of the screen's adapter board). At start-up the pin is left alone,
 * because the board's original firmware never drove it and its screen was lit. */
typedef enum {
    DISPLAY_BACKLIGHT_FLOAT, /* leave the pin alone */
    DISPLAY_BACKLIGHT_HIGH,  /* hold the pin high */
    DISPLAY_BACKLIGHT_LOW,   /* hold the pin low */
    DISPLAY_BACKLIGHT_PWM,   /* pulses, `percent` wide (0 to 100) */
} display_backlight_mode_t;

esp_err_t display_backlight_set(display_backlight_mode_t mode, int percent);

/* Choose which pin drives the backlight. The kit's guide wires GPIO26; the
 * board's original firmware tried GPIO23. */
void display_backlight_pin(int gpio);

/* Backlight as pulses, 0 to 100 percent. */
esp_err_t display_brightness(int percent);

/* Read the panel's own registers over the display link and print them. */
void display_panel_report(void);

/* Check whether the panel really answers: switch its display off and on and
 * set its pixel format, reading the registers back after each step. */
void display_panel_selftest(void);

/* Encode the shown frame as a JPEG. Caller frees *jpeg_out with free(). */
esp_err_t display_screenshot_jpeg(uint8_t **jpeg_out, size_t *jpeg_bytes_out);

/* Print a JPEG of the shown frame to the console, between a SHOT_BEGIN line
 * with the byte count and a SHOT_END line. */
esp_err_t display_screenshot(void);

/* The ways of driving the panel that can be tried (see display.c). */
int display_variant_count(void);
const char *display_variant_name(int index);

/* Stop the screen and start it again with the settings of one variant. */
esp_err_t display_start_variant(int index);

/* Fill the frame buffers and show them: with -1 eight bright vertical bars,
 * with 0 to 6 one solid colour (white, red, green, blue, yellow, magenta, cyan). */
void display_test_pattern(int colour_index);
