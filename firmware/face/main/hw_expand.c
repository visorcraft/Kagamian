/*
 * hw_expand.c: Opt-in hardware expansion module (Milestone 28) for
 * ESP32-P4X-Function-EV-Board.
 *
 * Implements:
 *   - Strict board-specific reserved-GPIO deny-list (ESP32-P4X-Function-EV-Board)
 *   - Pan-Tilt Servo Neck via LEDC (50 Hz, 14-bit, 500..2500 us)
 *   - WS2812 Desk Bias-Light Aura via RMT TX (10 MHz composite byte+copy encoder)
 *   - I2C Environmental Sensor via ESP-IDF v6.1 i2c_master (SCD41 & BME280)
 *   - NVS ("face_hw") persistence, default-disabled zero-touch lifecycle
 */
#include "hw_expand.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "bsp/esp32_p4_function_ev_board.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_proto.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sd_storage.h"
#include "soc/soc_caps.h"

#define TAG "hw_expand"

/* Valid ESP32-P4 GPIO range is 0..54 (SOC_GPIO_PIN_COUNT == 55). */
#define HW_GPIO_MIN 0
#define HW_GPIO_MAX 54

/* Dedicated LEDC resources that never collide with display.c backlight
 * (display.c uses LEDC_TIMER_1 and LEDC_CHANNEL_0). */
#define SERVO_LEDC_MODE       LEDC_LOW_SPEED_MODE
#define SERVO_LEDC_TIMER      LEDC_TIMER_2
#define SERVO_LEDC_RES        LEDC_TIMER_14_BIT
#define SERVO_LEDC_MAX_DUTY   (1u << 14)
#define SERVO_LEDC_FREQ_HZ    50u
#define SERVO_PAN_CHANNEL     LEDC_CHANNEL_1
#define SERVO_TILT_CHANNEL    LEDC_CHANNEL_2
#define SERVO_PERIOD_US       20000.0f
#define SERVO_MIN_PULSE_US    500.0f
#define SERVO_CENTER_PULSE_US 1500.0f
#define SERVO_MAX_PULSE_US    2500.0f

/* Dedicated I2C port that never collides with BSP_I2C_NUM (CONFIG_BSP_I2C_NUM=1). */
#if defined(CONFIG_BSP_I2C_NUM) && (CONFIG_BSP_I2C_NUM == 0)
#define HW_I2C_PORT           ((i2c_port_num_t)1)
#else
#define HW_I2C_PORT           ((i2c_port_num_t)0)
#endif
#define HW_I2C_FREQ_HZ        100000u
#define HW_I2C_TIMEOUT_MS     50

/* WS2812 RMT timing at 10 MHz (1 tick = 0.1 us = 100 ns). */
#define AURA_RMT_RES_HZ       10000000u
#define AURA_RMT_MEM_SYMBOLS  SOC_RMT_MEM_WORDS_PER_CHANNEL

/* Sensor I2C addresses. */
#define SCD41_ADDR            0x62u
#define BME280_ADDR_PRIMARY   0x76u
#define BME280_ADDR_ALT       0x77u
#define BME280_CHIP_ID_VAL    0x60u

/* Worker timing. */
#define ENV_POLL_INTERVAL_US  5000000LL /* 5 s (matches SCD41 measurement cadence) */
#define WORKER_FAST_TICK_MS   33u       /* ~30 Hz for smooth aura / servo motion */
#define WORKER_IDLE_TICK_MS   250u      /* responsive shutdown when only polling env */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* =========================================================================
 * Strict ESP32-P4X-Function-EV-Board Reserved-GPIO Deny-List
 *
 * Verified against Espressif ESP32-P4-Function-EV-Board user guide,
 * docs/01-the-board.md, audio.h, display.c, camera.c, sd_storage.c,
 * net_conn.c, and ESP-IDF v6.1.1 ETH_ESP32_EMAC_DEFAULT_CONFIG:
 *   -  0,  1: 32.768 kHz RTC crystal (XTAL_32K_P/N via default R61/R59)
 *   -  7,  8: On-board I2C bus (ES8311 codec, GT911 touch, OV02C10 camera SCCB)
 *   -  9, 10, 12, 13, 48: Audio I2S (DOUT=9, LCLK=10, SCLK=12, MCLK=13, DSIN=48)
 *   - 11:     Audio NS4150B Speaker PA enable
 *   - 14..19: ESP32-C6 SDIO Slot 1 (D0..D3=14..17, CLK=18, CMD=19)
 *   - 20:     Reserved conservatively (BSP_USB_POS / docs/01-the-board.md USB)
 *   - 23:     JD9165 LCD backlight PWM
 *   - 24, 25: USB Serial/JTAG console (D-, D+)
 *   - 27:     JD9165 LCD reset
 *   - 28..35: Ethernet RMII (CRS_DV=28, RXD0=29, RXD1=30, MDC=31, RMII=32..33,
 *             TXD0=34, TXD1=35/BOOT)
 *   - 39..44: MicroSD SDMMC Slot 0 (D0..D3=39..42, CLK=43, CMD=44)
 *   - 45:     MicroSD power control (SD_PWRn via default R231)
 *   - 49..52: Ethernet RMII/PHY (TX_EN=49, RMII_CLK=50, PHY_RST=51, MDIO=52)
 *   - 53:     Battery voltage monitor ADC (ADC2_CHANNEL_4)
 *   - 54:     ESP32-C6 reset (active-high)
 *
 * Safe header-J1 GPIOs permitted by this mask:
 *   2..6, 21..22, 26, 36..38, 46..47.
 * ========================================================================= */
#define GPIO_BIT(n) (1ULL << (n))

static const uint64_t k_reserved_gpio_mask =
    /* 32.768 kHz RTC crystal (default board resistors R61/R59) */
    GPIO_BIT(0)  | GPIO_BIT(1)  |
    /* I2C0/BSP (codec, touch, camera SCCB) */
    GPIO_BIT(7)  | GPIO_BIT(8)  |
    /* Audio I2S & Speaker PA */
    GPIO_BIT(9)  | GPIO_BIT(10) | GPIO_BIT(11) | GPIO_BIT(12) | GPIO_BIT(13) | GPIO_BIT(48) |
    /* ESP32-C6 SDIO & Reset */
    GPIO_BIT(14) | GPIO_BIT(15) | GPIO_BIT(16) | GPIO_BIT(17) | GPIO_BIT(18) | GPIO_BIT(19) |
    GPIO_BIT(54) |
    /* USB (BSP_USB_POS = GPIO20, USB Serial/JTAG = GPIO24/25) */
    GPIO_BIT(20) | GPIO_BIT(24) | GPIO_BIT(25) |
    /* LCD Backlight & Reset */
    GPIO_BIT(23) | GPIO_BIT(27) |
    /* Ethernet RMII & IP101GR PHY */
    GPIO_BIT(28) | GPIO_BIT(29) | GPIO_BIT(30) | GPIO_BIT(31) |
    GPIO_BIT(32) | GPIO_BIT(33) | GPIO_BIT(34) | GPIO_BIT(35) |
    GPIO_BIT(49) | GPIO_BIT(50) | GPIO_BIT(51) | GPIO_BIT(52) |
    /* MicroSD SDMMC Slot 0 + SD_PWRn (GPIO45 via default R231) */
    GPIO_BIT(39) | GPIO_BIT(40) | GPIO_BIT(41) | GPIO_BIT(42) | GPIO_BIT(43) | GPIO_BIT(44) |
    GPIO_BIT(45) |
    /* Battery ADC2_CHANNEL_4 */
    GPIO_BIT(53);

/* ---- WS2812 composite RMT encoder (bytes_encoder + copy_encoder reset) ---- */
typedef struct {
    rmt_encoder_t base;
    rmt_encoder_handle_t bytes_encoder;
    rmt_encoder_handle_t copy_encoder;
    int state;
    rmt_symbol_word_t reset_code;
} ws2812_encoder_t;

/* ---- BME280 Bosch calibration data ---- */
typedef struct {
    uint16_t dig_T1;
    int16_t  dig_T2;
    int16_t  dig_T3;
    uint16_t dig_P1;
    int16_t  dig_P2;
    int16_t  dig_P3;
    int16_t  dig_P4;
    int16_t  dig_P5;
    int16_t  dig_P6;
    int16_t  dig_P7;
    int16_t  dig_P8;
    int16_t  dig_P9;
    uint8_t  dig_H1;
    int16_t  dig_H2;
    uint8_t  dig_H3;
    int16_t  dig_H4;
    int16_t  dig_H5;
    int8_t   dig_H6;
    int32_t  t_fine;
} bme280_calib_t;

/* ---- Servo gesture keyframe sequencer ---- */
typedef struct {
    float pan_deg;
    float tilt_deg;
    uint16_t duration_ms;
} servo_keyframe_t;

#define MAX_GESTURE_STEPS 6

/* ---- Module state ---- */
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_cfg_lock;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_task_done_sem;
static bool s_initialized;

/* Fast lock-free mirrors for Core-1 hot hooks */
static volatile bool s_servo_enabled_fast;
static volatile bool s_servo_track_fast;
static volatile bool s_aura_enabled_fast;
static volatile bool s_aura_mood_sync_fast;

/* Core-1 gaze target passed coherently to Core-0 worker via spinlock (M28-M8) */
static portMUX_TYPE s_track_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_track_dirty;
static float s_track_pan_deg;
static float s_track_tilt_deg;

/* Guarded by s_lock */
static hw_expand_config_t s_cfg;

/* Servo hardware & motion state */
static bool s_servo_hw_ready;
static bool s_servo_timer_ready;
static int s_servo_pan_pin_active = -1;
static int s_servo_tilt_pin_active = -1;
static float s_pan_cur;
static float s_tilt_cur;
static float s_pan_target;
static float s_tilt_target;
static char s_gesture_name[24] = "idle";
static bool s_gesture_active;
static servo_keyframe_t s_gesture_steps[MAX_GESTURE_STEPS];
static int s_gesture_count;
static int s_gesture_idx;
static int64_t s_gesture_step_start_us;
static float s_gesture_start_pan;
static float s_gesture_start_tilt;

/* WS2812 aura hardware & animation state */
static rmt_channel_handle_t s_rmt_chan;
static rmt_encoder_handle_t s_ws2812_enc;
static int s_aura_pin_active = -1;
static int s_aura_count_active;
static char s_aura_mode[16] = "off";
static uint8_t s_aura_r = 56;
static uint8_t s_aura_g = 189;
static uint8_t s_aura_b = 248;
static uint8_t s_aura_brightness = 96;
static bool s_aura_mood_sync;
static bool s_aura_dirty;
static uint8_t s_aura_grb[HW_EXPAND_MAX_LEDS * 3];

/* I2C environmental sensor hardware & state */
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_i2c_dev;
static int s_i2c_sda_active = -1;
static int s_i2c_scl_active = -1;
static hw_expand_env_t s_env;
static bme280_calib_t s_bme_calib;
static int64_t s_env_last_poll_us;

/* Background worker task (only exists while >= 1 subsystem is enabled) */
static TaskHandle_t s_worker_task;
static volatile bool s_worker_stop_req;

/* =========================================================================
 * Utilities & Lock Initialization
 * ========================================================================= */

static void ensure_sem(SemaphoreHandle_t *slot, bool is_mutex)
{
    if (*slot != NULL) return;
    SemaphoreHandle_t h = is_mutex ? xSemaphoreCreateMutex() : xSemaphoreCreateBinary();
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
    ensure_sem(&s_cfg_lock, true);
    ensure_sem(&s_lock, true);
    ensure_sem(&s_task_done_sem, false);
    return (s_cfg_lock != NULL && s_lock != NULL && s_task_done_sem != NULL);
}

static esp_err_t ensure_nvs_ready(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        esp_err_t eerr = nvs_flash_erase();
        if (eerr != ESP_OK) return eerr;
        err = nvs_flash_init();
    }
    return err;
}

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool parse_hex_color(const char *hex, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (hex == NULL) return false;
    if (hex[0] == '#') hex++;
    if (strlen(hex) != 6u) return false;
    int n[6];
    for (int i = 0; i < 6; i++) {
        n[i] = hex_nibble(hex[i]);
        if (n[i] < 0) return false;
    }
    *r = (uint8_t)((n[0] << 4) | n[1]);
    *g = (uint8_t)((n[2] << 4) | n[3]);
    *b = (uint8_t)((n[4] << 4) | n[5]);
    return true;
}

/* GPIOs 39..48 sit on VDD_IO_5 powered by internal LDO_VO4 (3.3 V). */
static void maybe_power_ldo4_for_gpio(int gpio)
{
    if (gpio >= 39 && gpio <= 48) {
        (void)board_ensure_ldo4_3v3();
    }
}

void hw_expand_default_config(hw_expand_config_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->servo_enabled = false;
    out->servo_pan_gpio = -1;
    out->servo_tilt_gpio = -1;
    out->servo_track_eyes = false;

    out->aura_enabled = false;
    out->aura_gpio = -1;
    out->aura_led_count = 12;

    out->env_enabled = false;
    out->i2c_sda_gpio = -1;
    out->i2c_scl_gpio = -1;
}

bool hw_expand_gpio_is_safe(int gpio)
{
    if (gpio < HW_GPIO_MIN || gpio > HW_GPIO_MAX) {
        return false;
    }
    return ((k_reserved_gpio_mask & (1ULL << (unsigned)gpio)) == 0ULL);
}

static esp_err_t validate_config(const hw_expand_config_t *cfg)
{
    if (cfg == NULL) return ESP_ERR_INVALID_ARG;

    /* Validate any non-negative GPIO even on disabled slots if caller supplied
     * a pin, while permitting -1 on disabled/unused slots. */
    const int all_pins[5] = {
        cfg->servo_pan_gpio,
        cfg->servo_tilt_gpio,
        cfg->aura_gpio,
        cfg->i2c_sda_gpio,
        cfg->i2c_scl_gpio,
    };
    for (int i = 0; i < 5; i++) {
        if (all_pins[i] != -1 && !hw_expand_gpio_is_safe(all_pins[i])) {
            ESP_LOGW(TAG, "rejected unsafe/reserved GPIO %d", all_pins[i]);
            return ESP_ERR_INVALID_ARG;
        }
    }

    int active_pins[5];
    int active_count = 0;

    if (cfg->servo_enabled) {
        if (cfg->servo_pan_gpio < 0 && cfg->servo_tilt_gpio < 0) {
            ESP_LOGW(TAG, "servo enabled without pan or tilt GPIO");
            return ESP_ERR_INVALID_ARG;
        }
        if (cfg->servo_pan_gpio >= 0) {
            active_pins[active_count++] = cfg->servo_pan_gpio;
        }
        if (cfg->servo_tilt_gpio >= 0) {
            active_pins[active_count++] = cfg->servo_tilt_gpio;
        }
    }

    if (cfg->aura_enabled) {
        if (cfg->aura_gpio < 0) {
            ESP_LOGW(TAG, "aura enabled without GPIO");
            return ESP_ERR_INVALID_ARG;
        }
        if (cfg->aura_led_count < 1 || cfg->aura_led_count > HW_EXPAND_MAX_LEDS) {
            ESP_LOGW(TAG, "invalid aura_led_count %d (must be 1..%d)",
                     cfg->aura_led_count, HW_EXPAND_MAX_LEDS);
            return ESP_ERR_INVALID_ARG;
        }
        active_pins[active_count++] = cfg->aura_gpio;
    }

    if (cfg->env_enabled) {
        if (cfg->i2c_sda_gpio < 0 || cfg->i2c_scl_gpio < 0) {
            ESP_LOGW(TAG, "env sensor enabled without both SDA and SCL GPIOs");
            return ESP_ERR_INVALID_ARG;
        }
        active_pins[active_count++] = cfg->i2c_sda_gpio;
        active_pins[active_count++] = cfg->i2c_scl_gpio;
    }

    /* Reject pin collisions among active peripherals. */
    for (int i = 0; i < active_count; i++) {
        for (int j = i + 1; j < active_count; j++) {
            if (active_pins[i] == active_pins[j]) {
                ESP_LOGW(TAG, "duplicate GPIO %d across expansion peripherals", active_pins[i]);
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    return ESP_OK;
}

/* =========================================================================
 * 1. Pan-Tilt Servo Neck (LEDC 50 Hz, 14-bit, 500..2500 us)
 * ========================================================================= */

static uint32_t servo_deg_to_duty(float deg)
{
    /* Standard RC servo: 0 deg = 1500 us, +/-90 deg = 500..2500 us. */
    float pulse_us = SERVO_CENTER_PULSE_US + (deg / 90.0f) * 1000.0f;
    pulse_us = clampf(pulse_us, SERVO_MIN_PULSE_US, SERVO_MAX_PULSE_US);
    float ticks = (pulse_us / SERVO_PERIOD_US) * (float)SERVO_LEDC_MAX_DUTY;
    if (ticks < 0.0f) ticks = 0.0f;
    if (ticks > (float)(SERVO_LEDC_MAX_DUTY - 1u)) {
        ticks = (float)(SERVO_LEDC_MAX_DUTY - 1u);
    }
    return (uint32_t)lroundf(ticks);
}

static void servo_apply_hw_locked(float pan_deg, float tilt_deg)
{
    if (!s_servo_hw_ready) return;
    if (s_servo_pan_pin_active >= 0) {
        const uint32_t duty = servo_deg_to_duty(pan_deg);
        (void)ledc_set_duty(SERVO_LEDC_MODE, SERVO_PAN_CHANNEL, duty);
        (void)ledc_update_duty(SERVO_LEDC_MODE, SERVO_PAN_CHANNEL);
    }
    if (s_servo_tilt_pin_active >= 0) {
        const uint32_t duty = servo_deg_to_duty(tilt_deg);
        (void)ledc_set_duty(SERVO_LEDC_MODE, SERVO_TILT_CHANNEL, duty);
        (void)ledc_update_duty(SERVO_LEDC_MODE, SERVO_TILT_CHANNEL);
    }
}

static void servo_teardown_locked(void)
{
    if (s_servo_pan_pin_active >= 0) {
        (void)ledc_stop(SERVO_LEDC_MODE, SERVO_PAN_CHANNEL, 0);
        (void)gpio_reset_pin((gpio_num_t)s_servo_pan_pin_active);
        s_servo_pan_pin_active = -1;
    }
    if (s_servo_tilt_pin_active >= 0) {
        (void)ledc_stop(SERVO_LEDC_MODE, SERVO_TILT_CHANNEL, 0);
        (void)gpio_reset_pin((gpio_num_t)s_servo_tilt_pin_active);
        s_servo_tilt_pin_active = -1;
    }
    if (s_servo_timer_ready) {
        (void)ledc_timer_pause(SERVO_LEDC_MODE, SERVO_LEDC_TIMER);
        const ledc_timer_config_t deconf = {
            .speed_mode = SERVO_LEDC_MODE,
            .timer_num = SERVO_LEDC_TIMER,
            .deconfigure = true,
        };
        (void)ledc_timer_config(&deconf);
        s_servo_timer_ready = false;
    }
    s_servo_hw_ready = false;
    s_gesture_active = false;
    s_servo_enabled_fast = false;
    s_servo_track_fast = false;
}

static esp_err_t servo_setup_locked(const hw_expand_config_t *cfg)
{
    servo_teardown_locked();
    if (!cfg->servo_enabled) {
        return ESP_OK;
    }

    const ledc_timer_config_t timer_cfg = {
        .speed_mode = SERVO_LEDC_MODE,
        .duty_resolution = SERVO_LEDC_RES,
        .timer_num = SERVO_LEDC_TIMER,
        .freq_hz = SERVO_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "servo LEDC timer config failed: %s", esp_err_to_name(err));
        return err;
    }
    s_servo_timer_ready = true;

    if (cfg->servo_pan_gpio >= 0) {
        maybe_power_ldo4_for_gpio(cfg->servo_pan_gpio);
        const ledc_channel_config_t pan_cfg = {
            .gpio_num = cfg->servo_pan_gpio,
            .speed_mode = SERVO_LEDC_MODE,
            .channel = SERVO_PAN_CHANNEL,
            .timer_sel = SERVO_LEDC_TIMER,
            .duty = servo_deg_to_duty(s_pan_cur),
            .hpoint = 0,
        };
        err = ledc_channel_config(&pan_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "servo pan channel (GPIO%d) failed: %s",
                     cfg->servo_pan_gpio, esp_err_to_name(err));
            servo_teardown_locked();
            return err;
        }
        s_servo_pan_pin_active = cfg->servo_pan_gpio;
    }

    if (cfg->servo_tilt_gpio >= 0) {
        maybe_power_ldo4_for_gpio(cfg->servo_tilt_gpio);
        const ledc_channel_config_t tilt_cfg = {
            .gpio_num = cfg->servo_tilt_gpio,
            .speed_mode = SERVO_LEDC_MODE,
            .channel = SERVO_TILT_CHANNEL,
            .timer_sel = SERVO_LEDC_TIMER,
            .duty = servo_deg_to_duty(s_tilt_cur),
            .hpoint = 0,
        };
        err = ledc_channel_config(&tilt_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "servo tilt channel (GPIO%d) failed: %s",
                     cfg->servo_tilt_gpio, esp_err_to_name(err));
            servo_teardown_locked();
            return err;
        }
        s_servo_tilt_pin_active = cfg->servo_tilt_gpio;
    }

    s_servo_hw_ready = true;
    s_servo_enabled_fast = true;
    s_servo_track_fast = cfg->servo_track_eyes;
    servo_apply_hw_locked(s_pan_cur, s_tilt_cur);
    ESP_LOGI(TAG, "servo neck ready (pan=GPIO%d, tilt=GPIO%d, track=%d)",
             s_servo_pan_pin_active, s_servo_tilt_pin_active, (int)cfg->servo_track_eyes);
    return ESP_OK;
}

static void servo_step_motion_locked(int64_t now_us)
{
    if (!s_servo_hw_ready) return;

    if (s_gesture_active && s_gesture_idx < s_gesture_count) {
        const servo_keyframe_t *kf = &s_gesture_steps[s_gesture_idx];
        const int64_t elapsed_us = now_us - s_gesture_step_start_us;
        const int64_t dur_us = (int64_t)(kf->duration_ms > 0 ? kf->duration_ms : 1u) * 1000LL;
        float t = (elapsed_us <= 0) ? 0.0f : (float)elapsed_us / (float)dur_us;
        if (t >= 1.0f) {
            s_pan_cur = kf->pan_deg;
            s_tilt_cur = kf->tilt_deg;
            s_pan_target = s_pan_cur;
            s_tilt_target = s_tilt_cur;
            s_gesture_idx++;
            if (s_gesture_idx >= s_gesture_count) {
                s_gesture_active = false;
            } else {
                s_gesture_start_pan = s_pan_cur;
                s_gesture_start_tilt = s_tilt_cur;
                s_gesture_step_start_us = now_us;
            }
        } else {
            /* Smoothstep ease-in-out: 3t^2 - 2t^3 */
            const float ease = t * t * (3.0f - 2.0f * t);
            s_pan_cur = s_gesture_start_pan + (kf->pan_deg - s_gesture_start_pan) * ease;
            s_tilt_cur = s_gesture_start_tilt + (kf->tilt_deg - s_gesture_start_tilt) * ease;
        }
        servo_apply_hw_locked(s_pan_cur, s_tilt_cur);
        return;
    }

    if (s_cfg.servo_track_eyes) {
        bool have_track = false;
        float tpan = 0.0f;
        float ttilt = 0.0f;
        portENTER_CRITICAL(&s_track_mux);
        if (s_track_dirty) {
            tpan = s_track_pan_deg;
            ttilt = s_track_tilt_deg;
            s_track_dirty = false;
            have_track = true;
        }
        portEXIT_CRITICAL(&s_track_mux);
        if (have_track) {
            s_pan_target = clampf(tpan, HW_EXPAND_PAN_MIN_DEG, HW_EXPAND_PAN_MAX_DEG);
            s_tilt_target = clampf(ttilt, HW_EXPAND_TILT_MIN_DEG, HW_EXPAND_TILT_MAX_DEG);
        }
    }

    const float dp = s_pan_target - s_pan_cur;
    const float dt = s_tilt_target - s_tilt_cur;
    if (fabsf(dp) > 0.15f || fabsf(dt) > 0.15f) {
        /* Gentle first-order slew so the neck glides without jitter. */
        s_pan_cur += dp * 0.25f;
        s_tilt_cur += dt * 0.25f;
        if (fabsf(s_pan_target - s_pan_cur) <= 0.15f) s_pan_cur = s_pan_target;
        if (fabsf(s_tilt_target - s_tilt_cur) <= 0.15f) s_tilt_cur = s_tilt_target;
        servo_apply_hw_locked(s_pan_cur, s_tilt_cur);
    }
}

/* =========================================================================
 * 2. WS2812 Desk Bias-Light Aura (RMT TX 10 MHz, GRB byte+copy encoder)
 * ========================================================================= */

static RMT_ENCODER_FUNC_ATTR size_t ws2812_rmt_encode(rmt_encoder_t *encoder,
                                                      rmt_channel_handle_t channel,
                                                      const void *primary_data,
                                                      size_t data_size,
                                                      rmt_encode_state_t *ret_state)
{
    ws2812_encoder_t *enc = (ws2812_encoder_t *)encoder;
    rmt_encode_state_t session_state = RMT_ENCODING_RESET;
    rmt_encode_state_t state = RMT_ENCODING_RESET;
    size_t encoded_symbols = 0;

    switch (enc->state) {
    case 0:
        encoded_symbols += enc->bytes_encoder->encode(
            enc->bytes_encoder, channel, primary_data, data_size, &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            enc->state = 1;
        }
        if (session_state & RMT_ENCODING_MEM_FULL) {
            state = (rmt_encode_state_t)(state | RMT_ENCODING_MEM_FULL);
            goto out;
        }
        __attribute__((fallthrough));
    case 1:
        encoded_symbols += enc->copy_encoder->encode(
            enc->copy_encoder, channel, &enc->reset_code,
            sizeof(enc->reset_code), &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            enc->state = RMT_ENCODING_RESET;
            state = (rmt_encode_state_t)(state | RMT_ENCODING_COMPLETE);
        }
        if (session_state & RMT_ENCODING_MEM_FULL) {
            state = (rmt_encode_state_t)(state | RMT_ENCODING_MEM_FULL);
            goto out;
        }
        break;
    default:
        enc->state = 0;
        break;
    }

out:
    *ret_state = state;
    return encoded_symbols;
}

static esp_err_t ws2812_rmt_del(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *enc = (ws2812_encoder_t *)encoder;
    if (enc->bytes_encoder != NULL) {
        (void)rmt_del_encoder(enc->bytes_encoder);
    }
    if (enc->copy_encoder != NULL) {
        (void)rmt_del_encoder(enc->copy_encoder);
    }
    free(enc);
    return ESP_OK;
}

static esp_err_t ws2812_rmt_reset(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *enc = (ws2812_encoder_t *)encoder;
    (void)rmt_encoder_reset(enc->bytes_encoder);
    (void)rmt_encoder_reset(enc->copy_encoder);
    enc->state = 0;
    return ESP_OK;
}

static esp_err_t ws2812_new_encoder(rmt_encoder_handle_t *ret_encoder)
{
    ws2812_encoder_t *enc = rmt_alloc_encoder_mem(sizeof(ws2812_encoder_t));
    if (enc == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(enc, 0, sizeof(*enc));
    enc->base.encode = ws2812_rmt_encode;
    enc->base.del = ws2812_rmt_del;
    enc->base.reset = ws2812_rmt_reset;

    /* At 10 MHz (0.1 us/tick):
     *   bit0 = 0.4 us HIGH (4 ticks), 0.8 us LOW (8 ticks)
     *   bit1 = 0.8 us HIGH (8 ticks), 0.4 us LOW (4 ticks)
     *   reset = 280 us LOW (1400 + 1400 ticks) */
    const rmt_bytes_encoder_config_t bytes_cfg = {
        .bit0 = {
            .level0 = 1,
            .duration0 = 4,
            .level1 = 0,
            .duration1 = 8,
        },
        .bit1 = {
            .level0 = 1,
            .duration0 = 8,
            .level1 = 0,
            .duration1 = 4,
        },
        .flags = {
            .msb_first = 1,
        },
    };
    esp_err_t err = rmt_new_bytes_encoder(&bytes_cfg, &enc->bytes_encoder);
    if (err != ESP_OK) {
        free(enc);
        return err;
    }
    const rmt_copy_encoder_config_t copy_cfg = {};
    err = rmt_new_copy_encoder(&copy_cfg, &enc->copy_encoder);
    if (err != ESP_OK) {
        (void)rmt_del_encoder(enc->bytes_encoder);
        free(enc);
        return err;
    }
    enc->reset_code.level0 = 0;
    enc->reset_code.duration0 = 1400;
    enc->reset_code.level1 = 0;
    enc->reset_code.duration1 = 1400;

    *ret_encoder = &enc->base;
    return ESP_OK;
}

static void aura_flush_locked(void)
{
    if (s_rmt_chan == NULL || s_ws2812_enc == NULL || s_aura_count_active <= 0) {
        return;
    }
    const rmt_transmit_config_t tx_cfg = {
        .loop_count = 0,
        .flags = {
            .eot_level = 0,
            .queue_nonblocking = 0,
        },
    };
    const size_t nbytes = (size_t)s_aura_count_active * 3u;
    if (rmt_transmit(s_rmt_chan, s_ws2812_enc, s_aura_grb, nbytes, &tx_cfg) == ESP_OK) {
        (void)rmt_tx_wait_all_done(s_rmt_chan, 50);
    }
}

static void aura_render_locked(int64_t now_us)
{
    if (s_rmt_chan == NULL || s_ws2812_enc == NULL || s_aura_count_active <= 0) {
        return;
    }

    const bool is_off = (strcmp(s_aura_mode, "off") == 0) || (s_aura_brightness == 0u);
    const bool is_solid = (strcmp(s_aura_mode, "solid") == 0);
    const bool is_breathe = (strcmp(s_aura_mode, "breathe") == 0) ||
                            (strcmp(s_aura_mode, "mood_sync") == 0);
    const bool is_pulse = (strcmp(s_aura_mode, "pulse") == 0);

    if ((is_off || is_solid) && !s_aura_dirty) {
        return;
    }

    const float base_scale = (float)s_aura_brightness / 255.0f;
    const float t_sec = (float)(now_us % 60000000LL) * 1e-6f;

    if (is_off) {
        memset(s_aura_grb, 0, (size_t)s_aura_count_active * 3u);
    } else if (is_solid) {
        const uint8_t r = (uint8_t)lroundf((float)s_aura_r * base_scale);
        const uint8_t g = (uint8_t)lroundf((float)s_aura_g * base_scale);
        const uint8_t b = (uint8_t)lroundf((float)s_aura_b * base_scale);
        for (int i = 0; i < s_aura_count_active; i++) {
            s_aura_grb[i * 3 + 0] = g;
            s_aura_grb[i * 3 + 1] = r;
            s_aura_grb[i * 3 + 2] = b;
        }
    } else if (is_breathe) {
        /* Calm 4-second cosine breath between 25% and 100% brightness. */
        const float wave = 0.5f - 0.5f * cosf(t_sec * (float)(2.0 * M_PI / 4.0));
        const float scale = base_scale * (0.25f + 0.75f * wave);
        const uint8_t r = (uint8_t)lroundf((float)s_aura_r * scale);
        const uint8_t g = (uint8_t)lroundf((float)s_aura_g * scale);
        const uint8_t b = (uint8_t)lroundf((float)s_aura_b * scale);
        for (int i = 0; i < s_aura_count_active; i++) {
            s_aura_grb[i * 3 + 0] = g;
            s_aura_grb[i * 3 + 1] = r;
            s_aura_grb[i * 3 + 2] = b;
        }
    } else if (is_pulse) {
        /* Energetic 1.4-second traveling shimmer wave along the strip. */
        const float phase_base = t_sec * (float)(2.0 * M_PI / 1.4);
        const float inv_n = 1.0f / (float)s_aura_count_active;
        for (int i = 0; i < s_aura_count_active; i++) {
            const float ph = phase_base - (float)i * inv_n * (float)(2.0 * M_PI);
            const float wave = 0.5f + 0.5f * sinf(ph);
            const float scale = base_scale * (0.15f + 0.85f * wave * wave);
            s_aura_grb[i * 3 + 0] = (uint8_t)lroundf((float)s_aura_g * scale);
            s_aura_grb[i * 3 + 1] = (uint8_t)lroundf((float)s_aura_r * scale);
            s_aura_grb[i * 3 + 2] = (uint8_t)lroundf((float)s_aura_b * scale);
        }
    }

    s_aura_dirty = false;
    aura_flush_locked();
}

static void aura_teardown_locked(void)
{
    if (s_rmt_chan != NULL) {
        /* Blank LEDs gently before disabling the channel. */
        if (s_ws2812_enc != NULL && s_aura_count_active > 0) {
            memset(s_aura_grb, 0, (size_t)s_aura_count_active * 3u);
            aura_flush_locked();
        }
        (void)rmt_disable(s_rmt_chan);
        (void)rmt_del_channel(s_rmt_chan);
        s_rmt_chan = NULL;
    }
    if (s_ws2812_enc != NULL) {
        (void)rmt_del_encoder(s_ws2812_enc);
        s_ws2812_enc = NULL;
    }
    if (s_aura_pin_active >= 0) {
        (void)gpio_reset_pin((gpio_num_t)s_aura_pin_active);
        s_aura_pin_active = -1;
    }
    s_aura_count_active = 0;
    s_aura_enabled_fast = false;
    s_aura_mood_sync_fast = false;
}

static esp_err_t aura_setup_locked(const hw_expand_config_t *cfg)
{
    aura_teardown_locked();
    if (!cfg->aura_enabled) {
        return ESP_OK;
    }

    maybe_power_ldo4_for_gpio(cfg->aura_gpio);

    const rmt_tx_channel_config_t tx_cfg = {
        .gpio_num = (gpio_num_t)cfg->aura_gpio,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = AURA_RMT_RES_HZ,
        .mem_block_symbols = AURA_RMT_MEM_SYMBOLS,
        .trans_queue_depth = 2,
        .intr_priority = 0,
        .flags = {
            .invert_out = 0,
            .with_dma = 0,
            .allow_pd = 0,
            .init_level = 0,
        },
    };
    esp_err_t err = rmt_new_tx_channel(&tx_cfg, &s_rmt_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT TX channel (GPIO%d) failed: %s",
                 cfg->aura_gpio, esp_err_to_name(err));
        return err;
    }
    err = ws2812_new_encoder(&s_ws2812_enc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WS2812 encoder alloc failed: %s", esp_err_to_name(err));
        (void)rmt_del_channel(s_rmt_chan);
        s_rmt_chan = NULL;
        return err;
    }
    err = rmt_enable(s_rmt_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT enable failed: %s", esp_err_to_name(err));
        (void)rmt_del_encoder(s_ws2812_enc);
        s_ws2812_enc = NULL;
        (void)rmt_del_channel(s_rmt_chan);
        s_rmt_chan = NULL;
        return err;
    }

    s_aura_pin_active = cfg->aura_gpio;
    s_aura_count_active = cfg->aura_led_count;
    s_aura_enabled_fast = true;
    s_aura_mood_sync_fast = s_aura_mood_sync || (strcmp(s_aura_mode, "mood_sync") == 0);
    s_aura_dirty = true;
    aura_render_locked(esp_timer_get_time());
    ESP_LOGI(TAG, "WS2812 aura ready (GPIO%d, %d LEDs, mode=%s)",
             s_aura_pin_active, s_aura_count_active, s_aura_mode);
    return ESP_OK;
}

/* =========================================================================
 * 3. I2C Environmental Sensor (SCD41 @ 0x62 and BME280 @ 0x76/0x77)
 * ========================================================================= */

static uint8_t sensirion_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x31u) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static esp_err_t scd41_start_locked(void)
{
    const uint8_t cmd[2] = { 0x21u, 0xB1u }; /* start_periodic_measurement */
    return i2c_master_transmit(s_i2c_dev, cmd, sizeof(cmd), HW_I2C_TIMEOUT_MS);
}

static void scd41_stop_locked(void)
{
    if (s_i2c_dev == NULL) return;
    const uint8_t cmd[2] = { 0x3Fu, 0x86u }; /* stop_periodic_measurement */
    (void)i2c_master_transmit(s_i2c_dev, cmd, sizeof(cmd), HW_I2C_TIMEOUT_MS);
}

static esp_err_t scd41_read_locked(void)
{
    if (s_i2c_dev == NULL) return ESP_ERR_INVALID_STATE;

    /* 1. Check data-ready flag (0xE4B8). */
    const uint8_t ready_cmd[2] = { 0xE4u, 0xB8u };
    uint8_t ready_buf[3] = { 0 };
    esp_err_t err = i2c_master_transmit(s_i2c_dev, ready_cmd, sizeof(ready_cmd), HW_I2C_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(2));
    err = i2c_master_receive(s_i2c_dev, ready_buf, sizeof(ready_buf), HW_I2C_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    if (sensirion_crc8(ready_buf, 2) != ready_buf[2]) {
        return ESP_ERR_INVALID_CRC;
    }
    const uint16_t status = (uint16_t)(((uint16_t)ready_buf[0] << 8) | ready_buf[1]);
    if ((status & 0x07FFu) == 0u) {
        return ESP_ERR_NOT_FINISHED; /* Not ready yet; keep last reading. */
    }

    /* 2. Read measurement (0xEC05 -> 9 bytes: CO2, T, RH each with CRC8). */
    const uint8_t read_cmd[2] = { 0xECu, 0x05u };
    uint8_t raw[9] = { 0 };
    err = i2c_master_transmit(s_i2c_dev, read_cmd, sizeof(read_cmd), HW_I2C_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(2));
    err = i2c_master_receive(s_i2c_dev, raw, sizeof(raw), HW_I2C_TIMEOUT_MS);
    if (err != ESP_OK) return err;

    if (sensirion_crc8(&raw[0], 2) != raw[2] ||
        sensirion_crc8(&raw[3], 2) != raw[5] ||
        sensirion_crc8(&raw[6], 2) != raw[8]) {
        return ESP_ERR_INVALID_CRC;
    }

    const uint16_t raw_co2 = (uint16_t)(((uint16_t)raw[0] << 8) | raw[1]);
    const uint16_t raw_t   = (uint16_t)(((uint16_t)raw[3] << 8) | raw[4]);
    const uint16_t raw_rh  = (uint16_t)(((uint16_t)raw[6] << 8) | raw[7]);

    s_env.co2_ppm = (float)raw_co2;
    s_env.temp_c = -45.0f + 175.0f * ((float)raw_t / 65535.0f);
    s_env.humidity_pct = clampf(100.0f * ((float)raw_rh / 65535.0f), 0.0f, 100.0f);
    s_env.pressure_hpa = 0.0f;
    s_env.stuffy = (s_env.co2_ppm >= HW_EXPAND_STUFFY_CO2_PPM);
    s_env.valid = true;
    s_env.updated_ms = esp_timer_get_time() / 1000LL;
    return ESP_OK;
}

static esp_err_t bme280_read_reg(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_i2c_dev, &reg, 1, out, len, HW_I2C_TIMEOUT_MS);
}

static esp_err_t bme280_write_reg(uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_i2c_dev, buf, sizeof(buf), HW_I2C_TIMEOUT_MS);
}

static esp_err_t bme280_init_calib_locked(void)
{
    uint8_t chip_id = 0;
    esp_err_t err = bme280_read_reg(0xD0u, &chip_id, 1);
    if (err != ESP_OK || chip_id != BME280_CHIP_ID_VAL) {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t c1[26] = { 0 };
    uint8_t c2[7] = { 0 };
    err = bme280_read_reg(0x88u, c1, sizeof(c1));
    if (err != ESP_OK) return err;
    err = bme280_read_reg(0xE1u, c2, sizeof(c2));
    if (err != ESP_OK) return err;

    memset(&s_bme_calib, 0, sizeof(s_bme_calib));
    s_bme_calib.dig_T1 = (uint16_t)(c1[0] | ((uint16_t)c1[1] << 8));
    s_bme_calib.dig_T2 = (int16_t)(c1[2]  | ((uint16_t)c1[3] << 8));
    s_bme_calib.dig_T3 = (int16_t)(c1[4]  | ((uint16_t)c1[5] << 8));
    s_bme_calib.dig_P1 = (uint16_t)(c1[6] | ((uint16_t)c1[7] << 8));
    s_bme_calib.dig_P2 = (int16_t)(c1[8]  | ((uint16_t)c1[9] << 8));
    s_bme_calib.dig_P3 = (int16_t)(c1[10] | ((uint16_t)c1[11] << 8));
    s_bme_calib.dig_P4 = (int16_t)(c1[12] | ((uint16_t)c1[13] << 8));
    s_bme_calib.dig_P5 = (int16_t)(c1[14] | ((uint16_t)c1[15] << 8));
    s_bme_calib.dig_P6 = (int16_t)(c1[16] | ((uint16_t)c1[17] << 8));
    s_bme_calib.dig_P7 = (int16_t)(c1[18] | ((uint16_t)c1[19] << 8));
    s_bme_calib.dig_P8 = (int16_t)(c1[20] | ((uint16_t)c1[21] << 8));
    s_bme_calib.dig_P9 = (int16_t)(c1[22] | ((uint16_t)c1[23] << 8));
    s_bme_calib.dig_H1 = c1[25];

    s_bme_calib.dig_H2 = (int16_t)(c2[0] | ((uint16_t)c2[1] << 8));
    s_bme_calib.dig_H3 = c2[2];
    s_bme_calib.dig_H4 = (int16_t)(((int16_t)(int8_t)c2[3] << 4) | (c2[4] & 0x0Fu));
    s_bme_calib.dig_H5 = (int16_t)(((int16_t)(int8_t)c2[5] << 4) | ((c2[4] >> 4) & 0x0Fu));
    s_bme_calib.dig_H6 = (int8_t)c2[6];

    /* Configure 1x humidity, 1x temp/pressure, normal mode, 1000 ms standby. */
    if ((err = bme280_write_reg(0xF2u, 0x01u)) != ESP_OK) return err;
    if ((err = bme280_write_reg(0xF5u, 0xA0u)) != ESP_OK) return err;
    if ((err = bme280_write_reg(0xF4u, 0x27u)) != ESP_OK) return err;
    return ESP_OK;
}

static esp_err_t bme280_read_locked(void)
{
    if (s_i2c_dev == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t raw[8] = { 0 };
    esp_err_t err = bme280_read_reg(0xF7u, raw, sizeof(raw));
    if (err != ESP_OK) return err;

    const int32_t adc_P = (int32_t)(((uint32_t)raw[0] << 12) | ((uint32_t)raw[1] << 4) | ((uint32_t)raw[2] >> 4));
    const int32_t adc_T = (int32_t)(((uint32_t)raw[3] << 12) | ((uint32_t)raw[4] << 4) | ((uint32_t)raw[5] >> 4));
    const int32_t adc_H = (int32_t)(((uint32_t)raw[6] << 8)  | (uint32_t)raw[7]);

    /* Bosch official integer temperature compensation (0.01 deg C). */
    const int32_t tvar1 = ((((adc_T >> 3) - ((int32_t)s_bme_calib.dig_T1 << 1))) *
                           ((int32_t)s_bme_calib.dig_T2)) >> 11;
    const int32_t tdiff = ((adc_T >> 4) - (int32_t)s_bme_calib.dig_T1);
    const int32_t tvar2 = (((tdiff * tdiff) >> 12) * ((int32_t)s_bme_calib.dig_T3)) >> 14;
    s_bme_calib.t_fine = tvar1 + tvar2;
    const int32_t temp_x100 = (s_bme_calib.t_fine * 5 + 128) >> 8;

    /* Bosch official 64-bit integer pressure compensation (Q24.8 Pa). */
    int64_t pvar1 = (int64_t)s_bme_calib.t_fine - 128000LL;
    int64_t pvar2 = pvar1 * pvar1 * (int64_t)s_bme_calib.dig_P6;
    pvar2 = pvar2 + ((pvar1 * (int64_t)s_bme_calib.dig_P5) << 17);
    pvar2 = pvar2 + (((int64_t)s_bme_calib.dig_P4) << 35);
    pvar1 = ((pvar1 * pvar1 * (int64_t)s_bme_calib.dig_P3) >> 8) +
            ((pvar1 * (int64_t)s_bme_calib.dig_P2) << 12);
    pvar1 = (((((int64_t)1) << 47) + pvar1) * ((int64_t)s_bme_calib.dig_P1)) >> 33;
    float pressure_hpa = 0.0f;
    if (pvar1 != 0) {
        int64_t p = 1048576LL - adc_P;
        p = (((p << 31) - pvar2) * 3125LL) / pvar1;
        pvar1 = (((int64_t)s_bme_calib.dig_P9) * (p >> 13) * (p >> 13)) >> 25;
        pvar2 = (((int64_t)s_bme_calib.dig_P8) * p) >> 19;
        p = ((p + pvar1 + pvar2) >> 8) + (((int64_t)s_bme_calib.dig_P7) << 4);
        pressure_hpa = (float)((double)p / 25600.0);
    }

    /* Bosch official integer humidity compensation (Q22.10 %RH). */
    int32_t vx = s_bme_calib.t_fine - 76800;
    vx = (((((adc_H << 14) - (((int32_t)s_bme_calib.dig_H4) << 20) -
             (((int32_t)s_bme_calib.dig_H5) * vx)) + 16384) >> 15) *
          (((((((vx * ((int32_t)s_bme_calib.dig_H6)) >> 10) *
               (((vx * ((int32_t)s_bme_calib.dig_H3)) >> 11) + 32768)) >> 10) + 2097152) *
            ((int32_t)s_bme_calib.dig_H2) + 8192) >> 14));
    vx = vx - (((((vx >> 15) * (vx >> 15)) >> 7) * ((int32_t)s_bme_calib.dig_H1)) >> 4);
    if (vx < 0) vx = 0;
    if (vx > 419430400) vx = 419430400;
    const uint32_t hum_q10 = (uint32_t)(vx >> 12);

    const float temp_c = (float)temp_x100 * 0.01f;
    const float hum_pct = clampf((float)hum_q10 / 1024.0f, 0.0f, 100.0f);
    s_env.temp_c = isfinite(temp_c) ? temp_c : 0.0f;
    s_env.pressure_hpa = isfinite(pressure_hpa) ? pressure_hpa : 0.0f;
    s_env.humidity_pct = isfinite(hum_pct) ? hum_pct : 0.0f;
    s_env.co2_ppm = 0.0f;
    s_env.stuffy = false;
    s_env.valid = true;
    s_env.updated_ms = esp_timer_get_time() / 1000LL;
    return ESP_OK;
}

static void env_reset_state_locked(bool enabled)
{
    memset(&s_env, 0, sizeof(s_env));
    s_env.enabled = enabled;
    s_env.detected = false;
    snprintf(s_env.sensor, sizeof(s_env.sensor), "none");
    s_env.address = 0;
    s_env.valid = false;
    s_env.stuffy = false;
    s_env_last_poll_us = 0;
}

static void env_teardown_locked(void)
{
    if (s_i2c_dev != NULL) {
        if (strcmp(s_env.sensor, "scd41") == 0) {
            scd41_stop_locked();
        }
        (void)i2c_master_bus_rm_device(s_i2c_dev);
        s_i2c_dev = NULL;
    }
    if (s_i2c_bus != NULL) {
        (void)i2c_del_master_bus(s_i2c_bus);
        s_i2c_bus = NULL;
    }
    if (s_i2c_sda_active >= 0) {
        (void)gpio_reset_pin((gpio_num_t)s_i2c_sda_active);
        s_i2c_sda_active = -1;
    }
    if (s_i2c_scl_active >= 0) {
        (void)gpio_reset_pin((gpio_num_t)s_i2c_scl_active);
        s_i2c_scl_active = -1;
    }
    env_reset_state_locked(false);
}

static esp_err_t env_setup_locked(const hw_expand_config_t *cfg)
{
    env_teardown_locked();
    if (!cfg->env_enabled) {
        return ESP_OK;
    }

    maybe_power_ldo4_for_gpio(cfg->i2c_sda_gpio);
    maybe_power_ldo4_for_gpio(cfg->i2c_scl_gpio);

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = HW_I2C_PORT,
        .sda_io_num = (gpio_num_t)cfg->i2c_sda_gpio,
        .scl_io_num = (gpio_num_t)cfg->i2c_scl_gpio,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {
            .enable_internal_pullup = true,
            .allow_pd = false,
        },
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2C env bus init (SDA=%d, SCL=%d) failed: %s",
                 cfg->i2c_sda_gpio, cfg->i2c_scl_gpio, esp_err_to_name(err));
        env_reset_state_locked(true);
        return ESP_OK; /* non-fatal: report detected=false, sensor="none" */
    }
    s_i2c_sda_active = cfg->i2c_sda_gpio;
    s_i2c_scl_active = cfg->i2c_scl_gpio;
    env_reset_state_locked(true);

    /* 1. Probe SCD41 at 0x62. */
    if (i2c_master_probe(s_i2c_bus, SCD41_ADDR, HW_I2C_TIMEOUT_MS) == ESP_OK) {
        const i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = SCD41_ADDR,
            .scl_speed_hz = HW_I2C_FREQ_HZ,
        };
        if (i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_i2c_dev) == ESP_OK) {
            if (scd41_start_locked() == ESP_OK) {
                s_env.detected = true;
                snprintf(s_env.sensor, sizeof(s_env.sensor), "scd41");
                s_env.address = SCD41_ADDR;
                ESP_LOGI(TAG, "detected SCD41 CO2 sensor at 0x%02x (SDA=%d, SCL=%d)",
                         SCD41_ADDR, s_i2c_sda_active, s_i2c_scl_active);
                return ESP_OK;
            }
            (void)i2c_master_bus_rm_device(s_i2c_dev);
            s_i2c_dev = NULL;
        }
    }

    /* 2. Probe BME280 at 0x76 then 0x77 (verify chip ID 0x60). */
    const uint8_t bme_addrs[2] = { BME280_ADDR_PRIMARY, BME280_ADDR_ALT };
    for (int i = 0; i < 2; i++) {
        if (i2c_master_probe(s_i2c_bus, bme_addrs[i], HW_I2C_TIMEOUT_MS) != ESP_OK) {
            continue;
        }
        const i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = bme_addrs[i],
            .scl_speed_hz = HW_I2C_FREQ_HZ,
        };
        if (i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_i2c_dev) != ESP_OK) {
            continue;
        }
        if (bme280_init_calib_locked() == ESP_OK) {
            s_env.detected = true;
            snprintf(s_env.sensor, sizeof(s_env.sensor), "bme280");
            s_env.address = bme_addrs[i];
            vTaskDelay(pdMS_TO_TICKS(15));
            (void)bme280_read_locked();
            s_env_last_poll_us = esp_timer_get_time();
            ESP_LOGI(TAG, "detected BME280 sensor at 0x%02x (SDA=%d, SCL=%d)",
                     bme_addrs[i], s_i2c_sda_active, s_i2c_scl_active);
            return ESP_OK;
        }
        (void)i2c_master_bus_rm_device(s_i2c_dev);
        s_i2c_dev = NULL;
    }

    ESP_LOGI(TAG, "I2C env bus active (SDA=%d, SCL=%d): no SCD41/BME280 detected",
             s_i2c_sda_active, s_i2c_scl_active);
    return ESP_OK;
}

static void env_poll_if_due_locked(int64_t now_us, bool force)
{
    if (!s_cfg.env_enabled || !s_env.detected || s_i2c_dev == NULL) {
        return;
    }
    if (!force && s_env_last_poll_us != 0 &&
        (now_us - s_env_last_poll_us) < ENV_POLL_INTERVAL_US) {
        return;
    }
    s_env_last_poll_us = now_us;
    if (strcmp(s_env.sensor, "scd41") == 0) {
        (void)scd41_read_locked();
    } else if (strcmp(s_env.sensor, "bme280") == 0) {
        (void)bme280_read_locked();
    }
}

/* =========================================================================
 * Worker Task (only spawned when >= 1 subsystem is enabled)
 * ========================================================================= */

static bool any_feature_enabled_locked(void)
{
    return s_cfg.servo_enabled || s_cfg.aura_enabled || s_cfg.env_enabled;
}

static void hw_worker_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "hw_expand worker started");
    while (!s_worker_stop_req) {
        uint32_t sleep_ms = WORKER_IDLE_TICK_MS;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_worker_stop_req) {
            xSemaphoreGive(s_lock);
            break;
        }
        const int64_t now_us = esp_timer_get_time();

        if (s_servo_hw_ready) {
            servo_step_motion_locked(now_us);
            if (s_gesture_active || s_cfg.servo_track_eyes ||
                fabsf(s_pan_target - s_pan_cur) > 0.15f ||
                fabsf(s_tilt_target - s_tilt_cur) > 0.15f) {
                sleep_ms = WORKER_FAST_TICK_MS;
            }
        }

        if (s_rmt_chan != NULL) {
            aura_render_locked(now_us);
            if (strcmp(s_aura_mode, "breathe") == 0 ||
                strcmp(s_aura_mode, "pulse") == 0 ||
                strcmp(s_aura_mode, "mood_sync") == 0) {
                sleep_ms = WORKER_FAST_TICK_MS;
            }
        }

        if (s_cfg.env_enabled && s_env.detected) {
            env_poll_if_due_locked(now_us, false);
        }

        const bool keep_alive = any_feature_enabled_locked();
        xSemaphoreGive(s_lock);

        if (!keep_alive) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_worker_task = NULL;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_task_done_sem);
    ESP_LOGI(TAG, "hw_expand worker stopped");
    vTaskDelete(NULL);
}

static esp_err_t stop_worker_unlocked(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_worker_task == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    s_worker_stop_req = true;
    xSemaphoreGive(s_lock);

    const int64_t deadline = esp_timer_get_time() + 2000000LL;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        const bool stopped = (s_worker_task == NULL);
        xSemaphoreGive(s_lock);
        if (stopped) {
            return ESP_OK;
        }
        const int64_t now = esp_timer_get_time();
        if (now >= deadline) {
            ESP_LOGE(TAG, "hw_expand worker did not stop within 2s");
            return ESP_ERR_TIMEOUT;
        }
        const uint32_t rem_ms = (uint32_t)((deadline - now + 999LL) / 1000LL);
        (void)xSemaphoreTake(s_task_done_sem, pdMS_TO_TICKS(rem_ms > 100u ? 100u : rem_ms));
    }
}

static esp_err_t ensure_worker_started_locked(void)
{
    if (!any_feature_enabled_locked()) {
        return ESP_OK;
    }
    if (s_worker_task != NULL) {
        ESP_LOGE(TAG, "cannot start hw_expand worker while prior worker is still active");
        return ESP_ERR_TIMEOUT;
    }
    (void)xSemaphoreTake(s_task_done_sem, 0);
    s_worker_stop_req = false;
    if (xTaskCreatePinnedToCore(hw_worker_task, "hw_expand", 4096, NULL, 2,
                                &s_worker_task, 0) != pdPASS) {
        s_worker_task = NULL;
        ESP_LOGE(TAG, "failed to create hw_expand worker task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* =========================================================================
 * NVS Persistence ("face_hw")
 * ========================================================================= */

static esp_err_t save_config_nvs(const hw_expand_config_t *cfg)
{
    esp_err_t err = ensure_nvs_ready();
    if (err != ESP_OK) return err;
    nvs_handle_t h;
    err = nvs_open(HW_EXPAND_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    esp_err_t werr = ESP_OK;
    if (werr == ESP_OK) werr = nvs_set_u8(h, "srv_en", cfg->servo_enabled ? 1u : 0u);
    if (werr == ESP_OK) werr = nvs_set_i32(h, "srv_pan", cfg->servo_pan_gpio);
    if (werr == ESP_OK) werr = nvs_set_i32(h, "srv_tlt", cfg->servo_tilt_gpio);
    if (werr == ESP_OK) werr = nvs_set_u8(h, "srv_trk", cfg->servo_track_eyes ? 1u : 0u);
    if (werr == ESP_OK) werr = nvs_set_u8(h, "aur_en", cfg->aura_enabled ? 1u : 0u);
    if (werr == ESP_OK) werr = nvs_set_i32(h, "aur_pin", cfg->aura_gpio);
    if (werr == ESP_OK) werr = nvs_set_i32(h, "aur_cnt", cfg->aura_led_count);
    if (werr == ESP_OK) werr = nvs_set_u8(h, "env_en", cfg->env_enabled ? 1u : 0u);
    if (werr == ESP_OK) werr = nvs_set_i32(h, "i2c_sda", cfg->i2c_sda_gpio);
    if (werr == ESP_OK) werr = nvs_set_i32(h, "i2c_scl", cfg->i2c_scl_gpio);
    if (werr == ESP_OK) werr = nvs_commit(h);
    nvs_close(h);
    return werr;
}

static void load_config_nvs(hw_expand_config_t *cfg)
{
    hw_expand_default_config(cfg);
    if (ensure_nvs_ready() != ESP_OK) return;

    nvs_handle_t h;
    if (nvs_open(HW_EXPAND_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return; /* Never configured: remain completely disabled. */
    }
    uint8_t u8 = 0;
    int32_t i32 = -1;
    if (nvs_get_u8(h, "srv_en", &u8) == ESP_OK) cfg->servo_enabled = (u8 != 0);
    if (nvs_get_i32(h, "srv_pan", &i32) == ESP_OK) cfg->servo_pan_gpio = (int)i32;
    if (nvs_get_i32(h, "srv_tlt", &i32) == ESP_OK) cfg->servo_tilt_gpio = (int)i32;
    if (nvs_get_u8(h, "srv_trk", &u8) == ESP_OK) cfg->servo_track_eyes = (u8 != 0);
    if (nvs_get_u8(h, "aur_en", &u8) == ESP_OK) cfg->aura_enabled = (u8 != 0);
    if (nvs_get_i32(h, "aur_pin", &i32) == ESP_OK) cfg->aura_gpio = (int)i32;
    if (nvs_get_i32(h, "aur_cnt", &i32) == ESP_OK) cfg->aura_led_count = (int)i32;
    if (nvs_get_u8(h, "env_en", &u8) == ESP_OK) cfg->env_enabled = (u8 != 0);
    if (nvs_get_i32(h, "i2c_sda", &i32) == ESP_OK) cfg->i2c_sda_gpio = (int)i32;
    if (nvs_get_i32(h, "i2c_scl", &i32) == ESP_OK) cfg->i2c_scl_gpio = (int)i32;
    nvs_close(h);

    if (validate_config(cfg) != ESP_OK) {
        ESP_LOGW(TAG, "saved NVS hw config failed pin safety check; falling back to disabled");
        hw_expand_default_config(cfg);
    }
}

/* =========================================================================
 * Public API
 * ========================================================================= */

esp_err_t hw_expand_init(void)
{
    if (!ensure_locks()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_initialized) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    hw_expand_default_config(&s_cfg);
    env_reset_state_locked(false);
    s_initialized = true;
    xSemaphoreGive(s_lock);

    hw_expand_config_t loaded;
    load_config_nvs(&loaded);

    /* If everything is disabled (default), touch ZERO hardware and spawn ZERO tasks. */
    if (!loaded.servo_enabled && !loaded.aura_enabled && !loaded.env_enabled) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_cfg = loaded;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "hw_expand ready (all expansion features disabled by default)");
        return ESP_OK;
    }

    return hw_expand_set_config(&loaded, false);
}

esp_err_t hw_expand_set_config(const hw_expand_config_t *cfg, bool save_nvs)
{
    if (!ensure_locks()) return ESP_ERR_NO_MEM;

    const esp_err_t verr = validate_config(cfg);
    if (verr != ESP_OK) {
        return verr;
    }

    xSemaphoreTake(s_cfg_lock, portMAX_DELAY);

    /* Stop worker cleanly before modifying peripheral handles (R2-M28-H4). */
    const esp_err_t stop_err = stop_worker_unlocked();
    if (stop_err != ESP_OK) {
        xSemaphoreGive(s_cfg_lock);
        return stop_err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_worker_task != NULL) {
        xSemaphoreGive(s_lock);
        xSemaphoreGive(s_cfg_lock);
        return ESP_ERR_TIMEOUT;
    }
    const hw_expand_config_t prev_cfg = s_cfg;
    s_initialized = true;

    /* Tear down ALL existing peripherals BEFORE setting up any new ones so
     * cross-peripheral pin reassignment never resets a newly routed pin (M28-M9). */
    servo_teardown_locked();
    aura_teardown_locked();
    env_teardown_locked();

    s_cfg = *cfg;
    esp_err_t err = servo_setup_locked(&s_cfg);
    if (err == ESP_OK) {
        err = aura_setup_locked(&s_cfg);
    }
    if (err == ESP_OK) {
        err = env_setup_locked(&s_cfg);
    }
    if (err == ESP_OK) {
        err = ensure_worker_started_locked();
    }
    if (err != ESP_OK) {
        /* Route BOTH peripheral AND worker-start failures through full teardown (M28-H6). */
        servo_teardown_locked();
        aura_teardown_locked();
        env_teardown_locked();
        hw_expand_default_config(&s_cfg);
        xSemaphoreGive(s_lock);
        xSemaphoreGive(s_cfg_lock);
        return err;
    }

    const hw_expand_config_t to_save = s_cfg;
    xSemaphoreGive(s_lock);

    if (save_nvs) {
        const esp_err_t nerr = save_config_nvs(&to_save);
        if (nerr != ESP_OK) {
            ESP_LOGW(TAG, "failed to persist hw config to NVS: %s; rolling back",
                     esp_err_to_name(nerr));
            const esp_err_t rb_stop = stop_worker_unlocked();
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (rb_stop != ESP_OK || s_worker_task != NULL) {
                ESP_LOGE(TAG, "NVS rollback aborted: worker did not stop cleanly (%s)",
                         esp_err_to_name(rb_stop));
                xSemaphoreGive(s_lock);
                xSemaphoreGive(s_cfg_lock);
                return (rb_stop != ESP_OK) ? rb_stop : ESP_ERR_TIMEOUT;
            }
            servo_teardown_locked();
            aura_teardown_locked();
            env_teardown_locked();
            /* Restore previous persisted configuration if any was active, else disabled. */
            s_cfg = prev_cfg;
            esp_err_t rerr = servo_setup_locked(&s_cfg);
            if (rerr == ESP_OK) rerr = aura_setup_locked(&s_cfg);
            if (rerr == ESP_OK) rerr = env_setup_locked(&s_cfg);
            if (rerr == ESP_OK) rerr = ensure_worker_started_locked();
            if (rerr != ESP_OK) {
                servo_teardown_locked();
                aura_teardown_locked();
                env_teardown_locked();
                hw_expand_default_config(&s_cfg);
            }
            xSemaphoreGive(s_lock);
            xSemaphoreGive(s_cfg_lock);
            return nerr;
        }
    }
    xSemaphoreGive(s_cfg_lock);
    return ESP_OK;
}

void hw_expand_get_config(hw_expand_config_t *out)
{
    if (out == NULL) return;
    if (!ensure_locks()) {
        hw_expand_default_config(out);
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

void hw_expand_get_state(hw_expand_state_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (!ensure_locks()) {
        hw_expand_default_config(&out->cfg);
        snprintf(out->aura_mode, sizeof(out->aura_mode), "off");
        snprintf(out->aura_color, sizeof(out->aura_color), "#38bdf8");
        snprintf(out->env.sensor, sizeof(out->env.sensor), "none");
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->cfg = s_cfg;
    out->pan_deg = s_pan_cur;
    out->tilt_deg = s_tilt_cur;
    snprintf(out->gesture, sizeof(out->gesture), "%s", s_gesture_name);
    snprintf(out->aura_mode, sizeof(out->aura_mode), "%s", s_aura_mode);
    snprintf(out->aura_color, sizeof(out->aura_color), "#%02x%02x%02x",
             s_aura_r, s_aura_g, s_aura_b);
    out->aura_r = s_aura_r;
    out->aura_g = s_aura_g;
    out->aura_b = s_aura_b;
    out->aura_brightness = s_aura_brightness;
    out->aura_mood_sync = s_aura_mood_sync;
    out->env = s_env;
    xSemaphoreGive(s_lock);
}

esp_err_t hw_expand_servo_set(float pan_deg, float tilt_deg, bool track_eyes)
{
    if (!isfinite(pan_deg) || !isfinite(tilt_deg)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ensure_locks()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_cfg.servo_enabled || !s_servo_hw_ready) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const float clamped_pan = clampf(pan_deg, HW_EXPAND_PAN_MIN_DEG, HW_EXPAND_PAN_MAX_DEG);
    const float clamped_tilt = clampf(tilt_deg, HW_EXPAND_TILT_MIN_DEG, HW_EXPAND_TILT_MAX_DEG);

    s_cfg.servo_track_eyes = track_eyes;
    s_servo_track_fast = track_eyes;
    s_gesture_active = false;
    snprintf(s_gesture_name, sizeof(s_gesture_name), "manual");
    s_pan_cur = clamped_pan;
    s_tilt_cur = clamped_tilt;
    s_pan_target = clamped_pan;
    s_tilt_target = clamped_tilt;
    servo_apply_hw_locked(s_pan_cur, s_tilt_cur);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t hw_expand_servo_gesture(const char *gesture)
{
    if (gesture == NULL || gesture[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ensure_locks()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_cfg.servo_enabled || !s_servo_hw_ready) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    servo_keyframe_t steps[MAX_GESTURE_STEPS];
    int count = 0;

    if (strcasecmp(gesture, "center") == 0) {
        steps[count++] = (servo_keyframe_t){ 0.0f, 0.0f, 350u };
    } else if (strcasecmp(gesture, "nod") == 0) {
        const float p = s_pan_cur;
        steps[count++] = (servo_keyframe_t){ p, -14.0f, 200u };
        steps[count++] = (servo_keyframe_t){ p,  14.0f, 240u };
        steps[count++] = (servo_keyframe_t){ p, -10.0f, 200u };
        steps[count++] = (servo_keyframe_t){ p,   0.0f, 220u };
    } else if (strcasecmp(gesture, "shake") == 0) {
        const float t = s_tilt_cur;
        steps[count++] = (servo_keyframe_t){ -24.0f, t, 180u };
        steps[count++] = (servo_keyframe_t){  24.0f, t, 240u };
        steps[count++] = (servo_keyframe_t){ -16.0f, t, 200u };
        steps[count++] = (servo_keyframe_t){  16.0f, t, 200u };
        steps[count++] = (servo_keyframe_t){   0.0f, t, 200u };
    } else if (strcasecmp(gesture, "curious") == 0) {
        steps[count++] = (servo_keyframe_t){ 20.0f, 14.0f, 420u };
    } else if (strcasecmp(gesture, "privacy_bow") == 0) {
        steps[count++] = (servo_keyframe_t){ 0.0f, HW_EXPAND_TILT_MIN_DEG, 480u };
    } else {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(s_gesture_steps, steps, (size_t)count * sizeof(servo_keyframe_t));
    s_gesture_count = count;
    s_gesture_idx = 0;
    s_gesture_start_pan = s_pan_cur;
    s_gesture_start_tilt = s_tilt_cur;
    s_gesture_step_start_us = esp_timer_get_time();
    s_gesture_active = true;
    snprintf(s_gesture_name, sizeof(s_gesture_name), "%s", gesture);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void hw_expand_servo_track_target(float look_x, float look_y)
{
    if (!s_servo_enabled_fast || !s_servo_track_fast) {
        return;
    }
    if (!isfinite(look_x) || !isfinite(look_y)) {
        return;
    }
    const float lx = clampf(look_x, -1.0f, 1.0f);
    const float ly = clampf(look_y, -1.0f, 1.0f);
    const float pan = clampf(lx * 45.0f, HW_EXPAND_PAN_MIN_DEG, HW_EXPAND_PAN_MAX_DEG);
    const float tilt = clampf(ly * 20.0f, HW_EXPAND_TILT_MIN_DEG, HW_EXPAND_TILT_MAX_DEG);
    portENTER_CRITICAL(&s_track_mux);
    s_track_pan_deg = pan;
    s_track_tilt_deg = tilt;
    s_track_dirty = true;
    portEXIT_CRITICAL(&s_track_mux);
}

bool hw_expand_is_mood_sync_active(void)
{
    return s_aura_enabled_fast && s_aura_mood_sync_fast;
}

static bool aura_mode_valid(const char *mode)
{
    return (strcmp(mode, "off") == 0 ||
            strcmp(mode, "solid") == 0 ||
            strcmp(mode, "breathe") == 0 ||
            strcmp(mode, "pulse") == 0 ||
            strcmp(mode, "mood_sync") == 0);
}

esp_err_t hw_expand_aura_set(const char *mode, const char *hex_color,
                             int brightness, bool mood_sync)
{
    if (!ensure_locks()) return ESP_ERR_NO_MEM;

    uint8_t nr = 0, ng = 0, nb = 0;
    bool has_color = false;
    if (hex_color != NULL && hex_color[0] != '\0') {
        if (!parse_hex_color(hex_color, &nr, &ng, &nb)) {
            return ESP_ERR_INVALID_ARG;
        }
        has_color = true;
    }

    char norm_mode[16] = { 0 };
    bool has_mode = false;
    if (mode != NULL && mode[0] != '\0') {
        size_t i = 0;
        for (; mode[i] != '\0' && i + 1 < sizeof(norm_mode); i++) {
            norm_mode[i] = (char)tolower((unsigned char)mode[i]);
        }
        norm_mode[i] = '\0';
        if (!aura_mode_valid(norm_mode)) {
            return ESP_ERR_INVALID_ARG;
        }
        has_mode = true;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_cfg.aura_enabled || s_rmt_chan == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (has_mode) {
        snprintf(s_aura_mode, sizeof(s_aura_mode), "%s", norm_mode);
    }
    if (has_color) {
        s_aura_r = nr;
        s_aura_g = ng;
        s_aura_b = nb;
    }
    if (brightness >= 0) {
        if (brightness > 255) brightness = 255;
        s_aura_brightness = (uint8_t)brightness;
    }
    if (strcmp(s_aura_mode, "mood_sync") == 0) {
        s_aura_mood_sync = true;
    } else if (strcmp(s_aura_mode, "off") == 0) {
        s_aura_mood_sync = false;
    } else {
        s_aura_mood_sync = mood_sync;
    }
    s_aura_mood_sync_fast = s_aura_mood_sync;
    s_aura_dirty = true;
    aura_render_locked(esp_timer_get_time());
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

static void mood_to_rgb(const char *mood, const char *activity,
                        uint8_t *r, uint8_t *g, uint8_t *b)
{
    const char *key = (activity != NULL && activity[0] != '\0' &&
                       strcasecmp(activity, "idle") != 0 &&
                       strcasecmp(activity, "none") != 0)
                          ? activity
                          : (mood != NULL ? mood : "neutral");

    if (strcasecmp(key, "happy") == 0 || strcasecmp(key, "excited") == 0 ||
        strcasecmp(key, "success") == 0 || strcasecmp(key, "celebrate") == 0) {
        *r = 52;  *g = 211; *b = 153; /* warm emerald */
    } else if (strcasecmp(key, "love") == 0 || strcasecmp(key, "blush") == 0) {
        *r = 244; *g = 114; *b = 182; /* soft rose */
    } else if (strcasecmp(key, "starstruck") == 0 || strcasecmp(key, "eureka") == 0) {
        *r = 251; *g = 191; *b = 36;  /* golden amber */
    } else if (strcasecmp(key, "thinking") == 0 || strcasecmp(key, "working") == 0 ||
               strcasecmp(key, "coding") == 0 || strcasecmp(key, "searching") == 0) {
        *r = 139; *g = 92;  *b = 246; /* focused violet */
    } else if (strcasecmp(key, "listening") == 0 || strcasecmp(key, "speaking") == 0 ||
               strcasecmp(key, "curious") == 0) {
        *r = 56;  *g = 189; *b = 248; /* bright sky */
    } else if (strcasecmp(key, "angry") == 0 || strcasecmp(key, "error") == 0 ||
               strcasecmp(key, "fail") == 0 || strcasecmp(key, "alert") == 0) {
        *r = 239; *g = 68;  *b = 68;  /* alert red */
    } else if (strcasecmp(key, "warning") == 0 || strcasecmp(key, "surprised") == 0) {
        *r = 245; *g = 158; *b = 11;  /* warm orange */
    } else if (strcasecmp(key, "sad") == 0 || strcasecmp(key, "sleepy") == 0 ||
               strcasecmp(key, "sleeping") == 0) {
        *r = 59;  *g = 130; *b = 246; /* calm indigo-blue */
    } else {
        *r = 56;  *g = 189; *b = 248; /* neutral visor cyan */
    }
}

void hw_expand_aura_sync_mood(const char *mood, const char *activity)
{
    if (!s_aura_enabled_fast || !s_aura_mood_sync_fast) {
        return;
    }
    if (!ensure_locks()) return;

    uint8_t r = 56, g = 189, b = 248;
    mood_to_rgb(mood, activity, &r, &g, &b);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_cfg.aura_enabled && (s_aura_mood_sync || strcmp(s_aura_mode, "mood_sync") == 0)) {
        if (s_aura_r != r || s_aura_g != g || s_aura_b != b) {
            s_aura_r = r;
            s_aura_g = g;
            s_aura_b = b;
            s_aura_dirty = true;
        }
    }
    xSemaphoreGive(s_lock);
}

void hw_expand_tick_mood(const char *mood, const char *activity)
{
    if (!s_aura_enabled_fast && !s_servo_enabled_fast) {
        return;
    }
    hw_expand_aura_sync_mood(mood, activity);
}

esp_err_t hw_expand_env_read(hw_expand_env_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    snprintf(out->sensor, sizeof(out->sensor), "none");
    if (!ensure_locks()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_cfg.env_enabled && s_env.detected) {
        const int64_t now_us = esp_timer_get_time();
        env_poll_if_due_locked(now_us, !s_env.valid);
    }
    *out = s_env;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

int hw_expand_env_json(char *buf, size_t cap)
{
    if (buf == NULL || cap < 8u) return 0;

    hw_expand_env_t e;
    (void)hw_expand_env_read(&e);

    char sensor_esc[32];
    face_proto_json_escape(sensor_esc, sizeof(sensor_esc),
                           e.sensor[0] ? e.sensor : "none");

    const int n = snprintf(
        buf, cap,
        "{\"enabled\":%s,\"detected\":%s,\"sensor\":\"%s\",\"address\":\"0x%02x\","
        "\"valid\":%s,\"temp_c\":%.2f,\"humidity_pct\":%.1f,\"pressure_hpa\":%.2f,"
        "\"co2_ppm\":%.0f,\"stuffy\":%s,\"updated_ms\":%lld}",
        e.enabled ? "true" : "false",
        e.detected ? "true" : "false",
        sensor_esc,
        (unsigned)e.address,
        e.valid ? "true" : "false",
        (double)e.temp_c,
        (double)e.humidity_pct,
        (double)e.pressure_hpa,
        (double)e.co2_ppm,
        e.stuffy ? "true" : "false",
        (long long)e.updated_ms);
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    return ((size_t)n >= cap) ? (int)(cap - 1u) : n;
}

int hw_expand_status_json(char *buf, size_t cap)
{
    if (buf == NULL || cap < 16u) return 0;

    hw_expand_state_t st;
    hw_expand_get_state(&st);

    char gesture_esc[48];
    char mode_esc[32];
    char sensor_esc[32];
    face_proto_json_escape(gesture_esc, sizeof(gesture_esc),
                           st.gesture[0] ? st.gesture : "idle");
    face_proto_json_escape(mode_esc, sizeof(mode_esc),
                           st.aura_mode[0] ? st.aura_mode : "off");
    face_proto_json_escape(sensor_esc, sizeof(sensor_esc),
                           st.env.sensor[0] ? st.env.sensor : "none");

    const int n = snprintf(
        buf, cap,
        "{\"ok\":true,"
        "\"servo\":{\"enabled\":%s,\"pan_gpio\":%d,\"tilt_gpio\":%d,"
        "\"pan_deg\":%.1f,\"tilt_deg\":%.1f,\"track_eyes\":%s,\"gesture\":\"%s\"},"
        "\"aura\":{\"enabled\":%s,\"gpio\":%d,\"led_count\":%d,"
        "\"mode\":\"%s\",\"color\":\"%s\",\"brightness\":%u,\"mood_sync\":%s},"
        "\"env\":{\"enabled\":%s,\"sda_gpio\":%d,\"scl_gpio\":%d,"
        "\"detected\":%s,\"sensor\":\"%s\",\"address\":\"0x%02x\",\"valid\":%s,"
        "\"temp_c\":%.2f,\"humidity_pct\":%.1f,\"pressure_hpa\":%.2f,"
        "\"co2_ppm\":%.0f,\"stuffy\":%s,\"updated_ms\":%lld}}",
        st.cfg.servo_enabled ? "true" : "false",
        st.cfg.servo_pan_gpio,
        st.cfg.servo_tilt_gpio,
        (double)st.pan_deg,
        (double)st.tilt_deg,
        st.cfg.servo_track_eyes ? "true" : "false",
        gesture_esc,
        st.cfg.aura_enabled ? "true" : "false",
        st.cfg.aura_gpio,
        st.cfg.aura_led_count,
        mode_esc,
        st.aura_color,
        (unsigned)st.aura_brightness,
        st.aura_mood_sync ? "true" : "false",
        st.cfg.env_enabled ? "true" : "false",
        st.cfg.i2c_sda_gpio,
        st.cfg.i2c_scl_gpio,
        st.env.detected ? "true" : "false",
        sensor_esc,
        (unsigned)st.env.address,
        st.env.valid ? "true" : "false",
        (double)st.env.temp_c,
        (double)st.env.humidity_pct,
        (double)st.env.pressure_hpa,
        (double)st.env.co2_ppm,
        st.env.stuffy ? "true" : "false",
        (long long)st.env.updated_ms);
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    return ((size_t)n >= cap) ? (int)(cap - 1u) : n;
}
