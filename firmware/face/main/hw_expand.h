/*
 * hw_expand: opt-in hardware expansion module (Milestone 28) for
 * ESP32-P4X-Function-EV-Board.
 *
 * Supports three independent, strictly opt-in peripherals on header J1:
 *   1. Pan-Tilt Servo Neck       (LEDC 50 Hz, 14-bit, 500..2500 us pulse)
 *   2. WS2812 Desk Bias-Light    (RMT TX 10 MHz byte+copy encoder, 1..60 LEDs)
 *   3. I2C Environmental Sensor  (ESP-IDF v6.1 i2c_master: SCD41 / BME280)
 *
 * Safety invariants:
 *   - All features default to DISABLED (enabled = false, GPIOs = -1).
 *   - Zero GPIO/LEDC/RMT/I2C touches and zero background tasks when disabled.
 *   - Strict reserved-GPIO deny-list protects display, touch, audio, ESP32-C6
 *     SDIO, RMII Ethernet, camera SCCB, MicroSD, and USB Serial/JTAG pins.
 *   - Persisted in NVS namespace "face_hw".
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HW_EXPAND_NVS_NS          "face_hw"
#define HW_EXPAND_MAX_LEDS        60
#define HW_EXPAND_PAN_MIN_DEG     (-60.0f)
#define HW_EXPAND_PAN_MAX_DEG     (60.0f)
#define HW_EXPAND_TILT_MIN_DEG    (-30.0f)
#define HW_EXPAND_TILT_MAX_DEG    (30.0f)
#define HW_EXPAND_STUFFY_CO2_PPM  1200.0f

typedef struct {
    /* Pan-Tilt Servo Neck (LEDC 50 Hz, 14-bit, 500..2500 us) */
    bool servo_enabled;
    int servo_pan_gpio;       /* -1 if unused */
    int servo_tilt_gpio;      /* -1 if unused */
    bool servo_track_eyes;

    /* WS2812 Desk Bias-Light Aura (RMT TX 10 MHz, GRB, 1..60 LEDs) */
    bool aura_enabled;
    int aura_gpio;            /* -1 if unused */
    int aura_led_count;       /* 1..60 (default 12) */

    /* I2C Environmental Sensor (SCD41 @ 0x62 or BME280 @ 0x76/0x77) */
    bool env_enabled;
    int i2c_sda_gpio;         /* -1 if unused */
    int i2c_scl_gpio;         /* -1 if unused */
} hw_expand_config_t;

typedef struct {
    bool enabled;
    bool detected;
    char sensor[16];          /* "none", "scd41", "bme280" */
    uint8_t address;          /* 0, 0x62, 0x76, or 0x77 */
    bool valid;               /* true once a valid reading has been obtained */
    float temp_c;
    float humidity_pct;
    float pressure_hpa;       /* BME280 only; 0 when unavailable */
    float co2_ppm;            /* SCD41 only; 0 when unavailable */
    bool stuffy;              /* true when co2_ppm >= 1200 */
    int64_t updated_ms;       /* monotonic ms of last valid reading */
} hw_expand_env_t;

typedef struct {
    hw_expand_config_t cfg;

    /* Servo state */
    float pan_deg;
    float tilt_deg;
    char gesture[24];

    /* Aura state */
    char aura_mode[16];       /* "off", "solid", "breathe", "pulse", "mood_sync" */
    char aura_color[8];       /* "#rrggbb" */
    uint8_t aura_r;
    uint8_t aura_g;
    uint8_t aura_b;
    uint8_t aura_brightness;  /* 0..255 */
    bool aura_mood_sync;

    /* Environmental sensor state */
    hw_expand_env_t env;
} hw_expand_state_t;

/* Populate safe all-disabled defaults (all enabled=false, all GPIOs=-1). */
void hw_expand_default_config(hw_expand_config_t *out);

/* Return true iff gpio is within ESP32-P4 valid range (0..54) AND not in the
 * board's reserved-GPIO deny-list. */
bool hw_expand_gpio_is_safe(int gpio);

/* Initialize locks and load any persisted configuration from NVS ("face_hw").
 * Does NOT touch any GPIO/peripheral or spawn tasks when all features are off. */
esp_err_t hw_expand_init(void);

/* Validate pins (rejecting reserved/out-of-range/duplicate GPIOs with
 * ESP_ERR_INVALID_ARG), reconfigure peripherals, start/stop worker task,
 * and optionally persist to NVS ("face_hw"). */
esp_err_t hw_expand_set_config(const hw_expand_config_t *cfg, bool save_nvs);

/* Copy current configuration or full live state (thread-safe). */
void hw_expand_get_config(hw_expand_config_t *out);
void hw_expand_get_state(hw_expand_state_t *out);

/* Pan-Tilt Servo Neck controls.
 * Angles are clamped to [-60..+60] deg pan and [-30..+30] deg tilt. */
esp_err_t hw_expand_servo_set(float pan_deg, float tilt_deg, bool track_eyes);

/* Trigger a named smooth servo gesture:
 * "center", "nod", "shake", "curious", "privacy_bow". */
esp_err_t hw_expand_servo_gesture(const char *gesture);

/* Lightweight Core-1 face gaze hook: maps normalized look_x/look_y (-1..+1)
 * to pan/tilt targets ONLY when servo.enabled && servo.track_eyes. Lock-free
 * fast-path no-op when disabled. */
void hw_expand_servo_track_target(float look_x, float look_y);

/* WS2812 Desk Bias-Light Aura controls.
 * mode: "off", "solid", "breathe", "pulse", "mood_sync" (NULL/"" keeps current).
 * hex_color: "#rrggbb" or "rrggbb" (NULL/"" keeps current).
 * brightness: 0..255 (< 0 keeps current). */
esp_err_t hw_expand_aura_set(const char *mode, const char *hex_color,
                             int brightness, bool mood_sync);

/* Update aura target color from current face mood/activity when mood sync is active. */
void hw_expand_aura_sync_mood(const char *mood, const char *activity);

/* Periodic/event mood hook (updates aura mood sync; fast no-op when disabled). */
void hw_expand_tick_mood(const char *mood, const char *activity);

/* Lock-free fast check so callers can skip mood formatting when disabled. */
bool hw_expand_is_mood_sync_active(void);

/* Copy latest environmental reading (triggers an immediate read if detected
 * and stale). Returns ESP_OK even when no sensor is detected (check out->detected). */
esp_err_t hw_expand_env_read(hw_expand_env_t *out);

/* Serialize full hardware expansion status or environmental sensor state to JSON.
 * Returns bytes written (excluding NUL), or 0 on invalid arguments. */
int hw_expand_status_json(char *buf, size_t cap);
int hw_expand_env_json(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
