/*
 * ext_rtc.c: auto-detecting external coin-cell I2C RTC driver.
 *
 * Probes the shared BSP I2C bus (GPIO7 SDA / GPIO8 SCL) for:
 *   - 0x32: Epson RX8025T (registers 0x00..0x0F, aliased at 0x10..0x1F)
 *   - 0x32: Epson RX8130CE (registers 0x10..0x1F; CHGEN bit 5 ALWAYS kept 0!)
 *   - 0x51: PCF8563 / BM8563 (registers 0x00..0x08)
 *   - 0x68: DS3231 (registers 0x00..0x0F)
 *
 * Uses pure-C99 UTC civil-date math (Howard Hinnant's algorithm) instead of
 * mktime() so RTC timestamps never depend on the configured local TZ.
 */
#include "ext_rtc.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "battery.h"
#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "ext_rtc"

#define RTC_I2C_SPEED_HZ   100000
#define RTC_I2C_TIMEOUT_MS 50
#define RTC_VALID_MIN      1700000000LL /* 2023-11-14 UTC */
#define RTC_VALID_MAX      4102444800LL /* 2100-01-01 UTC */

#define RTC_ADDR_EPSON     0x32u
#define RTC_ADDR_PCF8563   0x51u
#define RTC_ADDR_DS3231    0x68u

typedef enum {
    EXT_RTC_NONE = 0,
    EXT_RTC_RX8025T,
    EXT_RTC_RX8130,
    EXT_RTC_PCF8563,
    EXT_RTC_DS3231,
} ext_rtc_kind_t;

static SemaphoreHandle_t s_rtc_lock;
static i2c_master_dev_handle_t s_rtc_dev;
static ext_rtc_kind_t s_kind;
static ext_rtc_info_t s_info;

static const char *kind_name(ext_rtc_kind_t k)
{
    switch (k) {
    case EXT_RTC_RX8025T: return "rx8025t";
    case EXT_RTC_RX8130:  return "rx8130";
    case EXT_RTC_PCF8563: return "pcf8563";
    case EXT_RTC_DS3231:  return "ds3231";
    default:              return "none";
    }
}

static uint8_t bcd_to_bin(uint8_t v)
{
    return (uint8_t)(((v >> 4) * 10u) + (v & 0x0Fu));
}

static uint8_t bin_to_bcd(int v)
{
    if (v < 0) v = 0;
    if (v > 99) v = 99;
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

/* Howard Hinnant's days_from_civil: exact UTC epoch without TZ/mktime(). */
static int64_t utc_ymd_hms_to_epoch(int y, int m, int d, int hh, int mm, int ss)
{
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = (int64_t)y - era * 400;
    const int64_t mp = m + (m > 2 ? -3 : 9);
    const int64_t doy = (153 * mp + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = era * 146097 + doe - 719468;
    return days * 86400LL + (int64_t)hh * 3600LL + (int64_t)mm * 60LL + (int64_t)ss;
}

static bool validate_and_convert(int year, int mon, int day, int hh, int mm, int ss,
                                 int64_t *out_epoch)
{
    if (year < 2020 || year > 2099 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) {
        return false;
    }
    const int64_t ep = utc_ymd_hms_to_epoch(year, mon, day, hh, mm, ss);
    if (ep < RTC_VALID_MIN || ep > RTC_VALID_MAX) {
        return false;
    }
    if (out_epoch != NULL) {
        *out_epoch = ep;
    }
    return true;
}

static esp_err_t ensure_lock(void)
{
    if (s_rtc_lock == NULL) {
        s_rtc_lock = xSemaphoreCreateMutex();
        if (s_rtc_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

static esp_err_t dev_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, out, len, RTC_I2C_TIMEOUT_MS);
}

static esp_err_t dev_write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(dev, buf, sizeof(buf), RTC_I2C_TIMEOUT_MS);
}

static esp_err_t dev_write_buf(i2c_master_dev_handle_t dev, uint8_t start_reg,
                               const uint8_t *data, size_t len)
{
    if (len > 16) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t buf[17];
    buf[0] = start_reg;
    memcpy(buf + 1, data, len);
    return i2c_master_transmit(dev, buf, len + 1, RTC_I2C_TIMEOUT_MS);
}

static esp_err_t attach_dev_locked(i2c_master_bus_handle_t bus, uint8_t addr)
{
    if (s_rtc_dev != NULL) {
        (void)i2c_master_bus_rm_device(s_rtc_dev);
        s_rtc_dev = NULL;
    }
    const i2c_device_config_t dcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = RTC_I2C_SPEED_HZ,
    };
    return i2c_master_bus_add_device(bus, &dcfg, &s_rtc_dev);
}

static esp_err_t read_locked(int64_t *out_epoch, bool *out_vlf)
{
    if (s_rtc_dev == NULL || s_kind == EXT_RTC_NONE) {
        return ESP_ERR_NOT_FOUND;
    }
    bool vlf = true;
    int64_t epoch = 0;
    uint8_t b[16];
    esp_err_t err = ESP_OK;

    switch (s_kind) {
    case EXT_RTC_RX8025T: {
        err = dev_read(s_rtc_dev, 0x00, b, 16);
        if (err != ESP_OK) return err;
        vlf = (b[0x0E] & 0x02u) != 0u;
        const int ss = bcd_to_bin(b[0x00] & 0x7Fu);
        const int mm = bcd_to_bin(b[0x01] & 0x7Fu);
        const int hh = bcd_to_bin(b[0x02] & 0x3Fu);
        const int dd = bcd_to_bin(b[0x04] & 0x3Fu);
        const int mo = bcd_to_bin(b[0x05] & 0x1Fu);
        const int yy = 2000 + bcd_to_bin(b[0x06]);
        if (!validate_and_convert(yy, mo, dd, hh, mm, ss, &epoch)) {
            epoch = 0;
        }
        break;
    }
    case EXT_RTC_RX8130: {
        err = dev_read(s_rtc_dev, 0x10, b, 16);
        if (err != ESP_OK) return err;
        vlf = (b[0x0D] & 0x02u) != 0u; /* reg 0x1D */
        const int ss = bcd_to_bin(b[0x00] & 0x7Fu);
        const int mm = bcd_to_bin(b[0x01] & 0x7Fu);
        const int hh = bcd_to_bin(b[0x02] & 0x3Fu);
        const int dd = bcd_to_bin(b[0x04] & 0x3Fu);
        const int mo = bcd_to_bin(b[0x05] & 0x1Fu);
        const int yy = 2000 + bcd_to_bin(b[0x06]);
        if (!validate_and_convert(yy, mo, dd, hh, mm, ss, &epoch)) {
            epoch = 0;
        }
        break;
    }
    case EXT_RTC_PCF8563: {
        err = dev_read(s_rtc_dev, 0x02, b, 7);
        if (err != ESP_OK) return err;
        vlf = (b[0] & 0x80u) != 0u; /* VL bit in VL_seconds */
        const int ss = bcd_to_bin(b[0] & 0x7Fu);
        const int mm = bcd_to_bin(b[1] & 0x7Fu);
        const int hh = bcd_to_bin(b[2] & 0x3Fu);
        const int dd = bcd_to_bin(b[3] & 0x3Fu);
        const int mo = bcd_to_bin(b[5] & 0x1Fu);
        const int yy = 2000 + bcd_to_bin(b[6]);
        if (!validate_and_convert(yy, mo, dd, hh, mm, ss, &epoch)) {
            epoch = 0;
        }
        break;
    }
    case EXT_RTC_DS3231: {
        uint8_t st = 0;
        err = dev_read(s_rtc_dev, 0x00, b, 7);
        if (err != ESP_OK) return err;
        err = dev_read(s_rtc_dev, 0x0F, &st, 1);
        if (err != ESP_OK) return err;
        vlf = (st & 0x80u) != 0u; /* OSF bit */
        const int ss = bcd_to_bin(b[0] & 0x7Fu);
        const int mm = bcd_to_bin(b[1] & 0x7Fu);
        const int hh = (b[2] & 0x40u)
            ? ((bcd_to_bin(b[2] & 0x1Fu) % 12) + ((b[2] & 0x20u) ? 12 : 0))
            : bcd_to_bin(b[2] & 0x3Fu);
        const int dd = bcd_to_bin(b[4] & 0x3Fu);
        const int mo = bcd_to_bin(b[5] & 0x1Fu);
        const int yy = 2000 + bcd_to_bin(b[6]);
        if (!validate_and_convert(yy, mo, dd, hh, mm, ss, &epoch)) {
            epoch = 0;
        }
        break;
    }
    default:
        return ESP_ERR_NOT_FOUND;
    }

    s_info.vlf = vlf;
    s_info.epoch = epoch;
    battery_set_ext_rtc_status(s_info.present, s_info.addr, s_info.chip,
                               s_info.vlf, s_info.epoch, false);
    if (out_epoch != NULL) *out_epoch = epoch;
    if (out_vlf != NULL) *out_vlf = vlf;
    return ESP_OK;
}

esp_err_t ext_rtc_init_and_sync_system(void)
{
    esp_err_t err = ensure_lock();
    if (err != ESP_OK) return err;

    err = bsp_i2c_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "bsp_i2c_init failed: %s", esp_err_to_name(err));
        return err;
    }
    const i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_rtc_lock, portMAX_DELAY);
    memset(&s_info, 0, sizeof(s_info));
    snprintf(s_info.chip, sizeof(s_info.chip), "none");
    s_kind = EXT_RTC_NONE;

    if (i2c_master_probe(bus, RTC_ADDR_EPSON, 25) == ESP_OK) {
        if (attach_dev_locked(bus, RTC_ADDR_EPSON) == ESP_OK) {
            uint8_t b0[16] = { 0 };
            uint8_t b1[16] = { 0 };
            const esp_err_t r0 = dev_read(s_rtc_dev, 0x00, b0, 16);
            const esp_err_t r1 = dev_read(s_rtc_dev, 0x10, b1, 16);
            if (r0 == ESP_OK) {
                /* RX8025T wraps/mirrors 0x00..0x0F at 0x10..0x1F; RX8130 has
                 * independent registers at 0x10..0x1F. */
                if (r1 != ESP_OK || memcmp(b0 + 1, b1 + 1, 15) == 0) {
                    s_kind = EXT_RTC_RX8025T;
                } else {
                    s_kind = EXT_RTC_RX8130;
                }
                s_info.present = true;
                s_info.addr = RTC_ADDR_EPSON;
                snprintf(s_info.chip, sizeof(s_info.chip), "%s", kind_name(s_kind));
            }
        }
    } else if (i2c_master_probe(bus, RTC_ADDR_PCF8563, 25) == ESP_OK) {
        if (attach_dev_locked(bus, RTC_ADDR_PCF8563) == ESP_OK) {
            s_kind = EXT_RTC_PCF8563;
            s_info.present = true;
            s_info.addr = RTC_ADDR_PCF8563;
            snprintf(s_info.chip, sizeof(s_info.chip), "%s", kind_name(s_kind));
        }
    } else if (i2c_master_probe(bus, RTC_ADDR_DS3231, 25) == ESP_OK) {
        if (attach_dev_locked(bus, RTC_ADDR_DS3231) == ESP_OK) {
            s_kind = EXT_RTC_DS3231;
            s_info.present = true;
            s_info.addr = RTC_ADDR_DS3231;
            snprintf(s_info.chip, sizeof(s_info.chip), "%s", kind_name(s_kind));
        }
    }

    if (!s_info.present) {
        battery_set_ext_rtc_status(false, 0, "none", false, 0, false);
        ESP_LOGI(TAG, "no external I2C RTC detected on GPIO7/GPIO8");
        xSemaphoreGive(s_rtc_lock);
        return ESP_ERR_NOT_FOUND;
    }

    int64_t epoch = 0;
    bool vlf = true;
    err = read_locked(&epoch, &vlf);
    bool synced_boot = false;
    if (err == ESP_OK && !vlf && epoch >= RTC_VALID_MIN && epoch <= RTC_VALID_MAX) {
        const time_t cur = time(NULL);
        if ((int64_t)cur < RTC_VALID_MIN) {
            struct timeval tv = { .tv_sec = (time_t)epoch, .tv_usec = 0 };
            if (settimeofday(&tv, NULL) == 0) {
                synced_boot = true;
            }
        }
    }
    s_info.synced_boot = synced_boot;
    battery_set_ext_rtc_status(s_info.present, s_info.addr, s_info.chip,
                               s_info.vlf, s_info.epoch, synced_boot);
    ESP_LOGI(TAG, "detected %s at 0x%02x vlf=%s epoch=%" PRId64 " synced_boot=%s",
             s_info.chip, s_info.addr, s_info.vlf ? "yes" : "no",
             s_info.epoch, synced_boot ? "yes" : "no");
    xSemaphoreGive(s_rtc_lock);
    return ESP_OK;
}

esp_err_t ext_rtc_write_epoch(int64_t utc_epoch)
{
    if (utc_epoch < RTC_VALID_MIN || utc_epoch > RTC_VALID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ensure_lock();
    if (err != ESP_OK) return err;

    time_t t = (time_t)utc_epoch;
    struct tm gtm;
    if (gmtime_r(&t, &gtm) == NULL) {
        return ESP_FAIL;
    }
    const int yr = (gtm.tm_year + 1900) - 2000;
    if (yr < 20 || yr > 99) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_rtc_lock, portMAX_DELAY);
    if (s_rtc_dev == NULL || s_kind == EXT_RTC_NONE) {
        xSemaphoreGive(s_rtc_lock);
        return ESP_ERR_NOT_FOUND;
    }

    const uint8_t bcd_time[7] = {
        bin_to_bcd(gtm.tm_sec),
        bin_to_bcd(gtm.tm_min),
        bin_to_bcd(gtm.tm_hour),
        (uint8_t)(1u << (gtm.tm_wday & 7)),
        bin_to_bcd(gtm.tm_mday),
        bin_to_bcd(gtm.tm_mon + 1),
        bin_to_bcd(yr),
    };

    switch (s_kind) {
    case EXT_RTC_RX8025T:
        err = dev_write_reg(s_rtc_dev, 0x0D, 0x00);
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x0F, 0x41); /* CSEL=1 (2s), RESET=1 */
        if (err == ESP_OK) err = dev_write_buf(s_rtc_dev, 0x00, bcd_time, 7);
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x0E, 0x00); /* clear VLF/flags */
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x0F, 0x40); /* CSEL=1, RESET=0 */
        break;
    case EXT_RTC_RX8130:
        /* CR1220 SAFETY: reg 0x1F = 0x10 (INIEN=1 for backup switchover,
         * CHGEN=0 bit 5 STRICTLY OFF so primary coin cells are never charged). */
        err = dev_write_reg(s_rtc_dev, 0x1E, 0x40); /* STOP=1 */
        if (err == ESP_OK) err = dev_write_buf(s_rtc_dev, 0x10, bcd_time, 7);
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x1C, 0x00);
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x1D, 0x00); /* clear VLF/flags */
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x1F, 0x10); /* INIEN=1, CHGEN=0 */
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x1E, 0x00); /* STOP=0 */
        break;
    case EXT_RTC_PCF8563: {
        const uint8_t pcf_time[7] = {
            bin_to_bcd(gtm.tm_sec), /* VL=0 */
            bin_to_bcd(gtm.tm_min),
            bin_to_bcd(gtm.tm_hour),
            bin_to_bcd(gtm.tm_mday),
            (uint8_t)(gtm.tm_wday & 7),
            bin_to_bcd(gtm.tm_mon + 1), /* century=0 (20xx) */
            bin_to_bcd(yr),
        };
        err = dev_write_reg(s_rtc_dev, 0x00, 0x00);
        if (err == ESP_OK) err = dev_write_reg(s_rtc_dev, 0x01, 0x00);
        if (err == ESP_OK) err = dev_write_buf(s_rtc_dev, 0x02, pcf_time, 7);
        break;
    }
    case EXT_RTC_DS3231: {
        const uint8_t ds_time[7] = {
            bin_to_bcd(gtm.tm_sec),
            bin_to_bcd(gtm.tm_min),
            bin_to_bcd(gtm.tm_hour), /* 24-hour mode */
            (uint8_t)((gtm.tm_wday & 7) + 1),
            bin_to_bcd(gtm.tm_mday),
            bin_to_bcd(gtm.tm_mon + 1),
            bin_to_bcd(yr),
        };
        uint8_t st = 0;
        err = dev_write_buf(s_rtc_dev, 0x00, ds_time, 7);
        if (err == ESP_OK && dev_read(s_rtc_dev, 0x0F, &st, 1) == ESP_OK) {
            err = dev_write_reg(s_rtc_dev, 0x0F, (uint8_t)(st & ~0x80u)); /* clear OSF */
        }
        break;
    }
    default:
        err = ESP_ERR_NOT_FOUND;
        break;
    }

    if (err == ESP_OK) {
        s_info.vlf = false;
        s_info.epoch = utc_epoch;
        battery_set_ext_rtc_status(s_info.present, s_info.addr, s_info.chip,
                                   s_info.vlf, s_info.epoch, false);
        ESP_LOGI(TAG, "synced %s (0x%02x) to UTC epoch %" PRId64,
                 s_info.chip, s_info.addr, utc_epoch);
    } else {
        ESP_LOGW(TAG, "write %s (0x%02x) failed: %s",
                 s_info.chip, s_info.addr, esp_err_to_name(err));
    }
    xSemaphoreGive(s_rtc_lock);
    return err;
}

esp_err_t ext_rtc_read_epoch(int64_t *out_epoch, bool *out_vlf)
{
    esp_err_t err = ensure_lock();
    if (err != ESP_OK) return err;
    xSemaphoreTake(s_rtc_lock, portMAX_DELAY);
    err = read_locked(out_epoch, out_vlf);
    xSemaphoreGive(s_rtc_lock);
    return err;
}

void ext_rtc_get_info(ext_rtc_info_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_rtc_lock != NULL) {
        xSemaphoreTake(s_rtc_lock, portMAX_DELAY);
        *out = s_info;
        xSemaphoreGive(s_rtc_lock);
    } else {
        memset(out, 0, sizeof(*out));
        snprintf(out->chip, sizeof(out->chip), "none");
    }
}

size_t ext_rtc_i2c_scan_json(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    if (ensure_lock() != ESP_OK || bsp_i2c_init() != ESP_OK) {
        return (size_t)snprintf(buf, cap, "{\"ok\":false,\"error\":\"i2c_init\"}\n");
    }
    const i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        return (size_t)snprintf(buf, cap, "{\"ok\":false,\"error\":\"i2c_bus\"}\n");
    }

    char addrs[256];
    size_t ap = 0;
    addrs[0] = '\0';
    bool first = true;
    uint8_t dump_addr = 0;

    xSemaphoreTake(s_rtc_lock, portMAX_DELAY);
    for (uint8_t addr = 0x03; addr <= 0x77; addr++) {
        if (i2c_master_probe(bus, addr, 20) == ESP_OK) {
            const int n = snprintf(addrs + ap, sizeof(addrs) - ap,
                                   "%s\"0x%02x\"", first ? "" : ",", addr);
            if (n > 0 && (size_t)n < sizeof(addrs) - ap) {
                ap += (size_t)n;
            }
            first = false;
            if (dump_addr == 0 &&
                (addr == RTC_ADDR_EPSON || addr == RTC_ADDR_PCF8563 || addr == RTC_ADDR_DS3231)) {
                dump_addr = addr;
            }
        }
    }

    char regs_hex[80] = { 0 };
    if (s_rtc_dev != NULL && s_info.present) {
        uint8_t r0[16] = { 0 };
        uint8_t r1[16] = { 0 };
        if (dev_read(s_rtc_dev, 0x00, r0, 16) == ESP_OK &&
            dev_read(s_rtc_dev, 0x10, r1, 16) == ESP_OK) {
            size_t hp = 0;
            for (int i = 0; i < 16 && hp + 3 < sizeof(regs_hex); i++) {
                hp += (size_t)snprintf(regs_hex + hp, sizeof(regs_hex) - hp, "%02x", r0[i]);
            }
            for (int i = 0; i < 16 && hp + 3 < sizeof(regs_hex); i++) {
                hp += (size_t)snprintf(regs_hex + hp, sizeof(regs_hex) - hp, "%02x", r1[i]);
            }
        }
        (void)read_locked(NULL, NULL);
    }
    const ext_rtc_info_t info = s_info;
    xSemaphoreGive(s_rtc_lock);

    const int written = snprintf(
        buf, cap,
        "{\"ok\":true,\"sda\":7,\"scl\":8,\"addrs\":[%s]"
        ",\"rtc\":{\"present\":%s,\"chip\":\"%s\",\"addr\":\"0x%02x\""
        ",\"vlf\":%s,\"synced_boot\":%s,\"epoch\":%" PRId64 ",\"regs_00_1f\":\"%s\"}}\n",
        addrs,
        info.present ? "true" : "false",
        info.chip[0] ? info.chip : "none",
        info.addr,
        info.vlf ? "true" : "false",
        info.synced_boot ? "true" : "false",
        info.epoch,
        regs_hex);
    return (written > 0 && (size_t)written < cap) ? (size_t)written : (cap - 1);
}
