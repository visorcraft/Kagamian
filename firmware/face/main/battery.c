/*
 * battery.c: calibrated LiPo battery voltage/SoC monitor on GPIO53
 * (ADC_UNIT_2, ADC_CHANNEL_4) + read-only boot-time RTC retention check.
 *
 * Uses a 32-sample trimmed mean (middle 20), time-gated Q8 fixed-point EMA
 * filtering with a plug/unplug step detector, and monotonic hysteretic SoC
 * reporting so Wi-Fi/backlight load ripple never causes random % jumping.
 */
#include "battery.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "battery"

#define BAT_ADC_UNIT           ADC_UNIT_2
#define BAT_ADC_CHANNEL        ADC_CHANNEL_4 /* GPIO53 */
#define BAT_ADC_ATTEN          ADC_ATTEN_DB_12
#define BAT_ADC_BITWIDTH       ADC_BITWIDTH_DEFAULT
#define BAT_SAMPLE_COUNT       32
#define BAT_TRIM_COUNT         6
#define BAT_DIVIDER_NUM        168 /* JC1060P470 schematic: (68k + 100k) = 168k */
#define BAT_DIVIDER_DEN        100 /* 100k lower resistor */
#define BAT_REFRESH_MIN_US     3000000LL
#define BAT_FILTER_STEP_MIN_US 4000000LL
#define BAT_TREND_INTERVAL_US  30000000LL
#define BAT_STEP_MV_THRESHOLD  120
#define BAT_PCT_REBOUND_HYST   5

typedef struct {
    int mv;
    int pct;
} ocv_pt_t;

/* Exact 11-point Li-ion OCV-SOC curve extracted from factory firmware. */
static const ocv_pt_t k_ocv_table[] = {
    { 2850,   0 },
    { 3200,  10 },
    { 3380,  20 },
    { 3530,  30 },
    { 3610,  40 },
    { 3720,  50 },
    { 3820,  60 },
    { 3900,  70 },
    { 3990,  80 },
    { 4070,  90 },
    { 4160, 100 },
};

static portMUX_TYPE s_cache_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_bat_lock;
static adc_oneshot_unit_handle_t s_adc_handle;
static adc_cali_handle_t s_cali_handle;
static bool s_cali_ok;
static bool s_inited;
static int64_t s_last_sample_us;
static int64_t s_last_filter_us;
static int64_t s_trend_ref_us;
static int s_trend_ref_mv;
static int32_t s_ema_mv_q8;
static int s_display_pct;
static int s_step_streak;
static bool s_charging_state;
static bool s_rtc_noted;
static battery_info_t s_cached;

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int ocv_mv_to_pct(int mv)
{
    const size_t n = sizeof(k_ocv_table) / sizeof(k_ocv_table[0]);
    if (mv <= k_ocv_table[0].mv) return k_ocv_table[0].pct;
    if (mv >= k_ocv_table[n - 1].mv) return k_ocv_table[n - 1].pct;
    for (size_t i = 1; i < n; i++) {
        if (mv <= k_ocv_table[i].mv) {
            const int x0 = k_ocv_table[i - 1].mv;
            const int x1 = k_ocv_table[i].mv;
            const int y0 = k_ocv_table[i - 1].pct;
            const int y1 = k_ocv_table[i].pct;
            const int dx = x1 - x0;
            if (dx <= 0) return y0;
            return clamp_int(y0 + ((mv - x0) * (y1 - y0) + dx / 2) / dx, 0, 100);
        }
    }
    return 100;
}

static void sort_ints(int *arr, int n)
{
    for (int i = 1; i < n; i++) {
        const int key = arr[i];
        int j = i - 1;
        while (j >= 0 && arr[j] > key) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

void battery_note_boot_rtc(void)
{
    const int64_t epoch = (int64_t)time(NULL);
    const bool retained = (epoch > 1700000000LL);
    portENTER_CRITICAL(&s_cache_mux);
    if (!s_rtc_noted) {
        s_rtc_noted = true;
        s_cached.boot_epoch = epoch;
        s_cached.rtc_retained_at_boot = retained;
    }
    portEXIT_CRITICAL(&s_cache_mux);
    ESP_LOGI(TAG, "boot RTC epoch=%" PRId64 " retained=%s",
             epoch, retained ? "yes" : "no");
}

void battery_set_ext_rtc_status(bool present, uint8_t addr, const char *chip,
                                bool vlf, int64_t rtc_epoch, bool synced_at_boot)
{
    portENTER_CRITICAL(&s_cache_mux);
    s_cached.rtc_present = present;
    s_cached.rtc_addr = addr;
    s_cached.rtc_vlf = vlf;
    s_cached.rtc_epoch = rtc_epoch;
    snprintf(s_cached.rtc_chip, sizeof(s_cached.rtc_chip), "%s",
             (chip != NULL && chip[0] != '\0') ? chip : "none");
    if (synced_at_boot && rtc_epoch > 1700000000LL) {
        s_cached.rtc_retained_at_boot = true;
        s_cached.boot_epoch = rtc_epoch;
    }
    portEXIT_CRITICAL(&s_cache_mux);
}

static void sample_locked(void)
{
    if (!s_inited || s_adc_handle == NULL) {
        return;
    }

    int samples[BAT_SAMPLE_COUNT];
    int got = 0;
    for (int i = 0; i < BAT_SAMPLE_COUNT; i++) {
        int val = 0;
        if (adc_oneshot_read(s_adc_handle, BAT_ADC_CHANNEL, &val) == ESP_OK) {
            samples[got++] = val;
        }
    }
    if (got <= 0) {
        return;
    }

    sort_ints(samples, got);
    int start = 0;
    int end = got;
    if (got > BAT_TRIM_COUNT * 2) {
        start = BAT_TRIM_COUNT;
        end = got - BAT_TRIM_COUNT;
    }
    int64_t sum = 0;
    for (int i = start; i < end; i++) {
        sum += samples[i];
    }
    const int raw = (int)(sum / (int64_t)(end - start));

    int adc_mv = 0;
    if (s_cali_ok && s_cali_handle != NULL) {
        if (adc_cali_raw_to_voltage(s_cali_handle, raw, &adc_mv) != ESP_OK) {
            adc_mv = (raw * 3100) / 4095;
        }
    } else {
        adc_mv = (raw * 3100) / 4095;
    }

    const int instant_mv = (adc_mv * BAT_DIVIDER_NUM + (BAT_DIVIDER_DEN / 2)) / BAT_DIVIDER_DEN;
    const bool present = (instant_mv >= 2500 && instant_mv <= 4500);
    const int64_t now_us = esp_timer_get_time();

    /* Gate EMA/trend/SoC updates by elapsed time so rapid GET /api/battery
     * polling does not speed up the smoothing filter. */
    const bool step_filter = (s_last_filter_us == 0 ||
                              (now_us - s_last_filter_us) >= BAT_FILTER_STEP_MIN_US ||
                              !present);

    int filtered_mv = s_cached.voltage_mv;
    int display_pct = s_display_pct;
    bool charging = s_charging_state;

    if (!present) {
        s_ema_mv_q8 = 0;
        s_display_pct = 0;
        s_step_streak = 0;
        s_charging_state = false;
        s_trend_ref_mv = 0;
        s_trend_ref_us = now_us;
        s_last_filter_us = now_us;
        filtered_mv = instant_mv;
        display_pct = 0;
        charging = false;
    } else if (step_filter) {
        s_last_filter_us = now_us;
        const int32_t inst_q8 = (int32_t)instant_mv * 256;
        if (s_ema_mv_q8 == 0) {
            s_ema_mv_q8 = inst_q8;
            s_display_pct = ocv_mv_to_pct(instant_mv);
            s_charging_state = (instant_mv >= 4175);
            s_trend_ref_mv = instant_mv;
            s_trend_ref_us = now_us;
            s_step_streak = 0;
        } else {
            const int ema_mv = (int)((s_ema_mv_q8 + 128) >> 8);
            const int diff = instant_mv - ema_mv;
            if (diff >= BAT_STEP_MV_THRESHOLD || diff <= -BAT_STEP_MV_THRESHOLD) {
                s_step_streak++;
                if (s_step_streak >= 2) {
                    /* Fast catch-up for real plug/unplug transitions. */
                    s_ema_mv_q8 = (s_ema_mv_q8 + inst_q8) / 2;
                }
            } else {
                s_step_streak = 0;
                /* Slow EMA (alpha = 1/10) suppresses Wi-Fi/backlight load ripple. */
                s_ema_mv_q8 += (inst_q8 - s_ema_mv_q8) / 10;
            }

            filtered_mv = (int)((s_ema_mv_q8 + 128) >> 8);
            const int trend_mv = filtered_mv - s_trend_ref_mv;
            const bool trend_window_done = ((now_us - s_trend_ref_us) >= BAT_TREND_INTERVAL_US);

            if (filtered_mv >= 4175 || (instant_mv >= 4185 && s_step_streak >= 2)) {
                s_charging_state = true;
            } else if (trend_mv >= 15 && filtered_mv >= 3550) {
                s_charging_state = true;
            } else if (trend_mv <= -10 ||
                       (s_charging_state && filtered_mv < 4140 && trend_mv <= 0 && trend_window_done)) {
                s_charging_state = false;
            }
            if (trend_window_done) {
                s_trend_ref_mv = filtered_mv;
                s_trend_ref_us = now_us;
            }

            const int target_pct = ocv_mv_to_pct(filtered_mv);
            if (!s_charging_state) {
                if (target_pct < s_display_pct) {
                    const int drop = s_display_pct - target_pct;
                    const int step = (drop >= 8) ? (drop > 5 ? 5 : drop) : 1;
                    s_display_pct -= step;
                } else if (target_pct >= s_display_pct + BAT_PCT_REBOUND_HYST) {
                    s_display_pct += 1;
                }
            } else {
                if (target_pct > s_display_pct) {
                    const int rise = target_pct - s_display_pct;
                    const int step = (rise >= 8) ? (rise > 5 ? 5 : rise) : 1;
                    s_display_pct += step;
                } else if (target_pct <= s_display_pct - BAT_PCT_REBOUND_HYST) {
                    s_display_pct -= 1;
                }
            }
            s_display_pct = clamp_int(s_display_pct, 0, 100);
        }
        filtered_mv = (int)((s_ema_mv_q8 + 128) >> 8);
        display_pct = s_display_pct;
        charging = s_charging_state;
    }

    s_last_sample_us = now_us;
    portENTER_CRITICAL(&s_cache_mux);
    s_cached.inited = true;
    s_cached.present = present;
    s_cached.charging = charging;
    s_cached.cali_ok = s_cali_ok;
    s_cached.raw = raw;
    s_cached.adc_mv = adc_mv;
    s_cached.instant_mv = instant_mv;
    s_cached.voltage_mv = filtered_mv;
    s_cached.percent = display_pct;
    portEXIT_CRITICAL(&s_cache_mux);
}

esp_err_t battery_init(void)
{
    if (!s_rtc_noted) {
        battery_note_boot_rtc();
    }
    if (s_bat_lock == NULL) {
        s_bat_lock = xSemaphoreCreateMutex();
        if (s_bat_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s_bat_lock, portMAX_DELAY);
    if (s_inited) {
        xSemaphoreGive(s_bat_lock);
        return ESP_OK;
    }

    const adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = BAT_ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "adc_oneshot_new_unit(ADC2) failed: %s", esp_err_to_name(err));
        xSemaphoreGive(s_bat_lock);
        return err;
    }

    const adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    err = adc_oneshot_config_channel(s_adc_handle, BAT_ADC_CHANNEL, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "adc_oneshot_config_channel(CH4/GPIO53) failed: %s", esp_err_to_name(err));
        (void)adc_oneshot_del_unit(s_adc_handle);
        s_adc_handle = NULL;
        xSemaphoreGive(s_bat_lock);
        return err;
    }

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BAT_ADC_UNIT,
        .chan = BAT_ADC_CHANNEL,
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle) == ESP_OK) {
        s_cali_ok = true;
    } else {
        s_cali_handle = NULL;
        s_cali_ok = false;
        ESP_LOGW(TAG, "ADC2 curve-fitting calibration unavailable; using linear fallback");
    }
#else
    s_cali_handle = NULL;
    s_cali_ok = false;
#endif

    s_inited = true;
    sample_locked();
    battery_info_t snap;
    battery_get_cached(&snap);
    ESP_LOGI(TAG, "GPIO53 ADC2_CH4 ready: present=%s %dmV (inst=%dmV, %d%%) raw=%d adc_mv=%d cali=%s",
             snap.present ? "yes" : "no", snap.voltage_mv, snap.instant_mv,
             snap.percent, snap.raw, snap.adc_mv, snap.cali_ok ? "curve" : "linear");
    xSemaphoreGive(s_bat_lock);
    return ESP_OK;
}

void battery_sample_now(void)
{
    if (s_bat_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_bat_lock, portMAX_DELAY);
    sample_locked();
    xSemaphoreGive(s_bat_lock);
}

void battery_get_info(battery_info_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_bat_lock != NULL && s_inited) {
        const int64_t now_us = esp_timer_get_time();
        if (s_last_sample_us == 0 || (now_us - s_last_sample_us) >= BAT_REFRESH_MIN_US) {
            if (xSemaphoreTake(s_bat_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
                if (s_last_sample_us == 0 ||
                    (esp_timer_get_time() - s_last_sample_us) >= BAT_REFRESH_MIN_US) {
                    sample_locked();
                }
                xSemaphoreGive(s_bat_lock);
            }
        }
    }
    battery_get_cached(out);
}

void battery_get_cached(battery_info_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_cache_mux);
    *out = s_cached;
    portEXIT_CRITICAL(&s_cache_mux);
}
