/*
 * battery: hardware-calibrated LiPo battery monitor on GPIO53 (ADC2_CHANNEL_4)
 * plus boot-time coin-cell RTC retention tracking (read-only internal RTC +
 * auto-detected external I2C RTC status).
 *
 * Verified on Guition JC1060P470 (p470v3):
 *   - Pin: GPIO53 -> ADC_UNIT_2, ADC_CHANNEL_4, 12-bit, ADC_ATTEN_DB_12
 *   - Divider: 68 kOhm upper / 100 kOhm lower (V_bat = V_pin * 1.68)
 *   - Li-ion OCV table: 2.85V (0%) .. 4.16V (100%)
 *   - No hardware charge-status pin (charging inferred conservatively).
 *   - Heavy Q8 EMA + step detector + monotonic hysteretic % filtering to
 *     eliminate Wi-Fi/backlight load ripple on the displayed percentage.
 *
 * Internal ESP_VBAT charging is intentionally NEVER enabled so primary
 * CR1220 coin cells stay safe.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool inited;
    bool present;
    bool charging;
    bool cali_ok;
    int raw;
    int adc_mv;
    int instant_mv;
    int voltage_mv;
    int percent;
    bool rtc_retained_at_boot;
    int64_t boot_epoch;
    bool rtc_present;
    bool rtc_vlf;
    uint8_t rtc_addr;
    char rtc_chip[24];
    int64_t rtc_epoch;
} battery_info_t;

/* Capture wall-clock epoch at boot before SNTP runs (strictly read-only). */
void battery_note_boot_rtc(void);

/* Publish external I2C RTC detection/time status into cached telemetry. */
void battery_set_ext_rtc_status(bool present, uint8_t addr, const char *chip,
                                bool vlf, int64_t rtc_epoch, bool synced_at_boot);

/* Initialize ADC2_CHANNEL_4 (GPIO53) + calibration and take initial sample. */
esp_err_t battery_init(void);

/* Force an immediate multi-sample ADC reading (blocks briefly on s_bat_lock). */
void battery_sample_now(void);

/* Return battery info, refreshing at most once every 3000 ms (non-hot paths). */
void battery_get_info(battery_info_t *out);

/* Return cached snapshot without blocking on ADC I/O (safe for Core 1 / locks). */
void battery_get_cached(battery_info_t *out);

#ifdef __cplusplus
}
#endif
