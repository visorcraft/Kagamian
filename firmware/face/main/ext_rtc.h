/*
 * ext_rtc: auto-detecting external coin-cell I2C RTC driver on the shared
 * board I2C bus (GPIO7 SDA / GPIO8 SCL).
 *
 * Supports Epson RX8025T (0x32), Epson RX8130CE (0x32), PCF8563/BM8563 (0x51),
 * and DS3231 (0x68). For RX8130CE, CHGEN (bit 5 of 0x1F) is ALWAYS kept 0 so
 * non-rechargeable CR1220 coin cells are never charged.
 *
 * Thread safety: protected by an internal mutex; NEVER call from Core 1.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool present;
    uint8_t addr;
    char chip[24];
    bool vlf;
    bool synced_boot;
    int64_t epoch;
} ext_rtc_info_t;

/* Probe the shared I2C bus for a coin-cell RTC and sync system time if valid. */
esp_err_t ext_rtc_init_and_sync_system(void);

/* Write UTC epoch to the detected external RTC (clears VLF/VL/OSF flags). */
esp_err_t ext_rtc_write_epoch(int64_t utc_epoch);

/* Read current UTC epoch & VLF status from the detected external RTC. */
esp_err_t ext_rtc_read_epoch(int64_t *out_epoch, bool *out_vlf);

/* Copy cached external RTC status. */
void ext_rtc_get_info(ext_rtc_info_t *out);

/* Scan I2C 0x03..0x77 and format diagnostic JSON (plus RTC 0x00..0x1F regs). */
size_t ext_rtc_i2c_scan_json(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
