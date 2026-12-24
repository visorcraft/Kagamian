/*
 * The screen of the ESP32-P4X-Function-EV-Board: 1024 x 600, 16-bit colour.
 *
 * The 7-inch screen fitted to this kit has a JD9165 controller. (The board's
 * original firmware says so in its start-up log. Espressif's board support
 * package expects an EK79007 instead, which leaves this screen dark, so the
 * panel is started here directly, with the public JD9165 driver.)
 *
 * Two full frame buffers live in the extra RAM. One is shown while the other
 * is drawn into; display_show() makes a buffer the shown one at the next frame.
 * display_wait_vsync() waits for that moment, so a caller never draws into a
 * buffer the screen is still reading.
 */
#include "display.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/jpeg_encode.h"
#include "driver/ledc.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_jd9165.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

#define TAG "display"

/* Wiring, from the board's user guide: two short wires from header J1 to the
 * J6 header of the screen's adapter board. */
#define LCD_RESET_GPIO 27     /* to RST_LCD */
/* The kit's guide names GPIO26 for the backlight, but on this board the wire
 * that works is GPIO23: the board's original firmware used it, and driving
 * GPIO26 leaves the screen unlit. Verified on this board on 2026-12-21. */
#define BACKLIGHT_GPIO 23
/* The backlight is driven with pulses. */
#define DISPLAY_FULL_BRIGHTNESS 95
#define DSI_LANES 2
/* Wire speed of the display interface. The JD9165 driver's own configuration for
 * this screen uses 750 Mbit/s; the board support package's 1000 is for the
 * older EK79007 screen. */
#define DSI_LANE_BITRATE_MBPS 750
#define PHY_POWER_LDO_CHANNEL 3     /* LDO_VO3 feeds the display interface */
#define PHY_POWER_MILLIVOLTS 2500

/* The backlight is driven at start-up, on the pin that works on this board
 * (see BACKLIGHT_GPIO). display_backlight_set() and display_backlight_pin() are
 * there to try other pins and ways of driving it. */

#define FB_COUNT 2
#define FB_BYTES ((uint32_t)DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t))

static esp_lcd_dsi_bus_handle_t s_bus;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static esp_ldo_channel_handle_t s_phy_power;
static uint16_t *s_fb[FB_COUNT];
static uint16_t *s_shown;
static jpeg_encoder_handle_t s_jpeg;
static SemaphoreHandle_t s_jpeg_lock;
static SemaphoreHandle_t s_buf_done_sem;

static bool IRAM_ATTR on_frame_buf_complete(esp_lcd_panel_handle_t panel,
                                            esp_lcd_dpi_panel_event_data_t *event,
                                            void *user_ctx)
{
    (void)panel;
    (void)event;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    if (s_buf_done_sem != NULL) {
        xSemaphoreGiveFromISR(s_buf_done_sem, &woken);
    }
    return woken == pdTRUE;
}

static bool s_backlight_pwm_ready;
static display_backlight_mode_t s_backlight_mode = DISPLAY_BACKLIGHT_FLOAT;
static int s_backlight_gpio = BACKLIGHT_GPIO;

void display_backlight_pin(int gpio)
{
    if (s_backlight_pwm_ready) {
        ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
        s_backlight_pwm_ready = false;
    }
    gpio_reset_pin(s_backlight_gpio);
    s_backlight_gpio = gpio;
}

/* Hand the backlight pin to the pulse-width modulator. */
static esp_err_t backlight_pwm_start(void)
{
    if (s_backlight_pwm_ready) {
        return ESP_OK;
    }
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_1,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t channel = {
        .gpio_num = s_backlight_gpio,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_1,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight channel");
    s_backlight_pwm_ready = true;
    return ESP_OK;
}

/* The panel's own start-up sequence.
 *
 * The public JD9165 driver sends only "sleep out" and "display on". The panel
 * on this board needs the whole table below as well, or it stays dark although
 * it answers commands. The table was read out of the board's original firmware
 * on 2026-12-21, and it is the same table that ESPHome ships for the
 * JC1060P470-V2 panel, which is the same panel behind the same JD9165 driver.
 * That project's copy also supplied the nine parameters the original firmware
 * kept in memory that its program file does not contain.
 *
 * The panel needs 120 ms after its reset before it accepts this table, and
 * 120 ms after "sleep out" before "display on". The first entry is a "no
 * operation" command that only waits. */
static const jd9165_lcd_init_cmd_t s_panel_init[] = {
    { 0x00, NULL, 0, 120 },
    { 0x30, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0xF7, (const uint8_t[]){ 0x49, 0x61, 0x02, 0x00 }, 4, 0 },
    { 0x30, (const uint8_t[]){ 0x01 }, 1, 0 },
    { 0x04, (const uint8_t[]){ 0x0c }, 1, 0 },
    { 0x05, (const uint8_t[]){ 0x08 }, 1, 0 },
    { 0x0B, (const uint8_t[]){ 0x11 }, 1, 0 },
    { 0x20, (const uint8_t[]){ 0x04 }, 1, 0 },
    { 0x1F, (const uint8_t[]){ 0x05 }, 1, 0 },
    { 0x23, (const uint8_t[]){ 0x38 }, 1, 0 },
    { 0x28, (const uint8_t[]){ 0x18 }, 1, 0 },
    { 0x29, (const uint8_t[]){ 0x29 }, 1, 0 },
    { 0x2A, (const uint8_t[]){ 0x01 }, 1, 0 },
    { 0x2B, (const uint8_t[]){ 0x29 }, 1, 0 },
    { 0x2C, (const uint8_t[]){ 0x01 }, 1, 0 },
    { 0x30, (const uint8_t[]){ 0x02 }, 1, 0 },
    { 0x00, (const uint8_t[]){ 0x05 }, 1, 0 },
    { 0x01, (const uint8_t[]){ 0x22 }, 1, 0 },
    { 0x02, (const uint8_t[]){ 0x08 }, 1, 0 },
    { 0x03, (const uint8_t[]){ 0x12 }, 1, 0 },
    { 0x04, (const uint8_t[]){ 0x16 }, 1, 0 },
    { 0x05, (const uint8_t[]){ 0x64 }, 1, 0 },
    { 0x06, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x07, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x08, (const uint8_t[]){ 0x78 }, 1, 0 },
    { 0x09, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x0A, (const uint8_t[]){ 0x04 }, 1, 0 },
    { 0x0B, (const uint8_t[]){ 0x16, 0x17, 0x0b, 0x0d, 0x0d, 0x0d, 0x11, 0x10, 0x07, 0x07, 0x09 }, 11, 0 },
    { 0x0C, (const uint8_t[]){ 0x09, 0x1e, 0x1e, 0x1c, 0x1c, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d }, 11, 0 },
    { 0x0D, (const uint8_t[]){ 0x0a, 0x05, 0x0b, 0x0d, 0x0d, 0x0d, 0x11, 0x10, 0x06, 0x06, 0x08 }, 11, 0 },
    { 0x0E, (const uint8_t[]){ 0x08, 0x1f, 0x1f, 0x1d, 0x1d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d }, 11, 0 },
    { 0x0F, (const uint8_t[]){ 0x0a, 0x05, 0x0d, 0x0b, 0x0d, 0x0d, 0x11, 0x10, 0x1d, 0x1d, 0x1f }, 11, 0 },
    { 0x10, (const uint8_t[]){ 0x1f, 0x08, 0x08, 0x06, 0x06, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d }, 11, 0 },
    { 0x11, (const uint8_t[]){ 0x16, 0x17, 0x0d, 0x0b, 0x0d, 0x0d, 0x11, 0x10, 0x1c, 0x1c, 0x1e }, 11, 0 },
    { 0x12, (const uint8_t[]){ 0x1e, 0x09, 0x09, 0x07, 0x07, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d }, 11, 0 },
    { 0x13, (const uint8_t[]){ 0x00, 0x00, 0x00, 0x00 }, 4, 0 },
    { 0x14, (const uint8_t[]){ 0x00, 0x00, 0x41, 0x41 }, 4, 0 },
    { 0x15, (const uint8_t[]){ 0x00, 0x00, 0x00, 0x00 }, 4, 0 },
    { 0x17, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x18, (const uint8_t[]){ 0x85 }, 1, 0 },
    { 0x19, (const uint8_t[]){ 0x06, 0x09 }, 2, 0 },
    { 0x1A, (const uint8_t[]){ 0x05, 0x08 }, 2, 0 },
    { 0x1B, (const uint8_t[]){ 0x0a, 0x04 }, 2, 0 },
    { 0x26, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x27, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x30, (const uint8_t[]){ 0x06 }, 1, 0 },
    { 0x12, (const uint8_t[]){ 0x3f, 0x25, 0x27, 0x35, 0x1d, 0x1b, 0x1b, 0x1a, 0x18, 0x0a, 0x2a, 0x21, 0x19, 0x30 }, 14, 0 },
    { 0x13, (const uint8_t[]){ 0x3f, 0x26, 0x27, 0x35, 0x1e, 0x1c, 0x1c, 0x1a, 0x18, 0x0b, 0x2a, 0x21, 0x19, 0x30 }, 14, 0 },
    { 0x30, (const uint8_t[]){ 0x0a }, 1, 0 },
    { 0x02, (const uint8_t[]){ 0x4f }, 1, 0 },
    { 0x0B, (const uint8_t[]){ 0x40 }, 1, 0 },
    { 0x30, (const uint8_t[]){ 0x0d }, 1, 0 },
    { 0x0D, (const uint8_t[]){ 0x04 }, 1, 0 },
    { 0x10, (const uint8_t[]){ 0x05 }, 1, 0 },
    { 0x11, (const uint8_t[]){ 0x0c }, 1, 0 },
    { 0x12, (const uint8_t[]){ 0x05 }, 1, 0 },
    { 0x13, (const uint8_t[]){ 0x0c }, 1, 0 },
    { 0x30, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x3A, (const uint8_t[]){ 0x55 }, 1, 0 },   /* 16 bits per pixel */
    { 0x11, (const uint8_t[]){ 0x00 }, 1, 120 }, /* sleep out, then wait */
    { 0x29, (const uint8_t[]){ 0x00 }, 1, 20 },  /* display on */
};

/* One way of driving the panel. The frame buffers always hold 16-bit colour;
 * what differs is what reaches the panel and how. */
typedef struct {
    const char *name;
    int lane_bit_rate_mbps;
    lcd_color_format_t out_color_format;      /* 0 = the same 16 bits as the buffers */
    mipi_dsi_video_burst_type_t burst;
    uint8_t num_fbs;
    bool panel_timing;                        /* this board's panel, not the driver's guess */
    const jd9165_lcd_init_cmd_t *init_cmds;   /* NULL = the driver's own two commands */
    uint16_t init_cmds_size;
} display_variant_t;

#define PANEL_INIT_COUNT ((uint16_t)(sizeof(s_panel_init) / sizeof(s_panel_init[0])))

static const display_variant_t s_variants[] = {
    { "the panel's own start-up and timing, 750 Mbit/s, 16 bits", 750, 0,
      MIPI_DSI_VIDEO_BURST_WITH_SYNC_PULSES, 2, true, s_panel_init, PANEL_INIT_COUNT },
    { "the panel's own start-up and timing, 1000 Mbit/s, 16 bits", 1000, 0,
      MIPI_DSI_VIDEO_BURST_WITH_SYNC_PULSES, 2, true, s_panel_init, PANEL_INIT_COUNT },
    { "the panel's own start-up, the driver's timing, 750 Mbit/s", 750, 0,
      MIPI_DSI_VIDEO_BURST_WITH_SYNC_PULSES, 2, false, s_panel_init, PANEL_INIT_COUNT },
    { "the driver's two commands only, 750 Mbit/s, 16 bits", 750, 0,
      MIPI_DSI_VIDEO_BURST_WITH_SYNC_PULSES, 2, false, NULL, 0 },
};

static void screen_stop(void)
{
    if (s_panel != NULL) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io != NULL) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    if (s_bus != NULL) {
        esp_lcd_del_dsi_bus(s_bus);
        s_bus = NULL;
    }
    if (s_phy_power != NULL) {
        esp_ldo_release_channel(s_phy_power);
        s_phy_power = NULL;
    }
    s_shown = NULL;
    s_fb[0] = NULL;
    s_fb[1] = NULL;
}

static esp_err_t screen_start(const display_variant_t *variant)
{
    /* 1. Power for the display interface. */
    const esp_ldo_channel_config_t power = {
        .chan_id = PHY_POWER_LDO_CHANNEL,
        .voltage_mv = PHY_POWER_MILLIVOLTS,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&power, &s_phy_power), TAG, "display interface power");
    ESP_LOGI(TAG, "display interface powered");

    /* 2. The MIPI DSI bus; it starts the interface's physical layer as well. */
    const esp_lcd_dsi_bus_config_t bus_config = {
        .bus_id = 0,
        .num_data_lanes = DSI_LANES,
        .phy_clk_src = 0, /* let the driver choose its default clock */
        .lane_bit_rate_mbps = variant->lane_bit_rate_mbps,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_config, &s_bus), TAG, "DSI bus");

    /* 3. The command channel to the screen controller. */
    const esp_lcd_dbi_io_config_t io_config = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(s_bus, &io_config, &s_io), TAG, "command channel");

    /* 4. The pixel stream: 1024 x 600 at 60 frames per second, two frame buffers. */
    esp_lcd_dpi_panel_config_t dpi_config = JD9165_1024_600_PANEL_60HZ_DPI_CONFIG_CF(LCD_COLOR_FMT_RGB565);
    dpi_config.num_fbs = variant->num_fbs;
    dpi_config.out_color_format = variant->out_color_format;
    dpi_config.video_burst_type = variant->burst;
    if (variant->panel_timing) {
        /* The timing of this board's panel. The driver's own numbers are for a
         * different panel behind the same driver chip, and do not sync here. */
        dpi_config.dpi_clock_freq_mhz = 52;
        dpi_config.video_timing.hsync_pulse_width = 24;
        dpi_config.video_timing.hsync_back_porch = 136;
        dpi_config.video_timing.hsync_front_porch = 160;
        dpi_config.video_timing.vsync_pulse_width = 2;
        dpi_config.video_timing.vsync_back_porch = 21;
        dpi_config.video_timing.vsync_front_porch = 12;
    }
    jd9165_vendor_config_t vendor_config = {
        .mipi_config = {
            .dsi_bus = s_bus,
            .dpi_config = &dpi_config,
        },
        .init_cmds = variant->init_cmds,
        .init_cmds_size = variant->init_cmds_size,
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .bits_per_pixel = 16,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .reset_gpio_num = LCD_RESET_GPIO,
        .vendor_config = &vendor_config,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_jd9165(s_io, &panel_config, &s_panel), TAG, "JD9165 panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "panel reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init");
    /* The driver switches the display on as part of its start-up commands; this
     * repeats it explicitly and is harmless if the driver refuses. */
    (void)esp_lcd_panel_disp_on_off(s_panel, true);

    if (variant->num_fbs >= 2) {
        ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_panel, 2, (void **)&s_fb[0],
                                                                (void **)&s_fb[1]),
                            TAG, "frame buffers");
    } else {
        ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_panel, 1, (void **)&s_fb[0]),
                            TAG, "frame buffers");
        s_fb[1] = s_fb[0];
    }
    for (int i = 0; i < FB_COUNT; i++) {
        ESP_LOGI(TAG, "frame buffer %d at %p (%" PRIu32 " bytes)", i, s_fb[i], FB_BYTES);
    }
    return ESP_OK;
}

int display_variant_count(void)
{
    return (int)(sizeof(s_variants) / sizeof(s_variants[0]));
}

const char *display_variant_name(int index)
{
    if (index < 0 || index >= display_variant_count()) {
        return "none";
    }
    return s_variants[index].name;
}

esp_err_t display_start_variant(int index)
{
    if (index < 0 || index >= display_variant_count()) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_jpeg_lock != NULL) {
        xSemaphoreTake(s_jpeg_lock, portMAX_DELAY);
        screen_stop();
        xSemaphoreGive(s_jpeg_lock);
    } else {
        screen_stop();
    }
    ESP_RETURN_ON_ERROR(screen_start(&s_variants[index]), TAG, "screen");

    if (s_buf_done_sem == NULL) {
        s_buf_done_sem = xSemaphoreCreateBinary();
        if (s_buf_done_sem == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    const esp_lcd_dpi_panel_event_callbacks_t callbacks = {
        .on_frame_buf_complete = on_frame_buf_complete,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_register_event_callbacks(s_panel, &callbacks, NULL),
                        TAG, "frame notifications");

    s_shown = s_fb[0];
    ESP_RETURN_ON_ERROR(display_show(s_shown), TAG, "first frame");
    ESP_RETURN_ON_ERROR(display_backlight_set(DISPLAY_BACKLIGHT_PWM, DISPLAY_FULL_BRIGHTNESS),
                        TAG, "backlight");
    return ESP_OK;
}

void display_test_pattern(int colour_index)
{
    static const uint16_t bars[] = {
        0xFFFF, 0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF, 0x0000,
    };
    static const uint16_t solids[] = {
        0xFFFF, /* white */
        0xF800, /* red */
        0x07E0, /* green */
        0x001F, /* blue */
        0xFFE0, /* yellow */
        0xF81F, /* magenta */
        0x07FF, /* cyan */
    };
    const int bar_count = (int)(sizeof(bars) / sizeof(bars[0]));
    const int solid_count = (int)(sizeof(solids) / sizeof(solids[0]));
    const bool solid = colour_index >= 0 && colour_index < solid_count;

    for (int i = 0; i < FB_COUNT; i++) {
        uint16_t *frame = s_fb[i];
        if (frame == NULL) {
            continue;
        }
        for (int y = 0; y < DISPLAY_HEIGHT; y++) {
            uint16_t *row = frame + (size_t)y * DISPLAY_WIDTH;
            for (int x = 0; x < DISPLAY_WIDTH; x++) {
                row[x] = solid ? solids[colour_index] : bars[(x * bar_count) / DISPLAY_WIDTH];
            }
        }
    }
    (void)display_show(s_fb[0]);
}

esp_err_t display_init(void)
{
    ESP_RETURN_ON_ERROR(display_start_variant(0), TAG, "screen");

    const jpeg_encode_engine_cfg_t engine_config = {
        .intr_priority = 0,
        .timeout_ms = 200,
    };
    s_jpeg_lock = xSemaphoreCreateMutex();
    if (s_jpeg_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "screen started: %d x %d, %d frame buffers", DISPLAY_WIDTH, DISPLAY_HEIGHT, FB_COUNT);
    return jpeg_new_encoder_engine(&engine_config, &s_jpeg);
}

int display_width(void)
{
    return DISPLAY_WIDTH;
}

int display_height(void)
{
    return DISPLAY_HEIGHT;
}

uint16_t *display_frame_buffer(int index)
{
    return (index >= 0 && index < FB_COUNT) ? s_fb[index] : NULL;
}

esp_err_t display_wait_vsync(uint32_t timeout_ms)
{
    if (s_buf_done_sem == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_buf_done_sem, 0); /* forget earlier signals */
    const BaseType_t got = xSemaphoreTake(s_buf_done_sem, pdMS_TO_TICKS(timeout_ms));
    return (got == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t display_show(uint16_t *frame)
{
    if (s_panel == NULL || frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, frame);
    if (err != ESP_OK) {
        return err;
    }
    if (s_buf_done_sem != NULL) {
        /* Wait until the DMA finishes scanning out the previous frame buffer
         * and has switched over to `frame`, so the caller may safely reuse
         * the previous buffer without causing tearing or flicker. */
        xSemaphoreTake(s_buf_done_sem, 0);
        if (xSemaphoreTake(s_buf_done_sem, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "timed out waiting for frame buffer swap");
            return ESP_ERR_TIMEOUT;
        }
    }
    if (s_jpeg_lock != NULL) {
        xSemaphoreTake(s_jpeg_lock, portMAX_DELAY);
        s_shown = frame;
        xSemaphoreGive(s_jpeg_lock);
    } else {
        s_shown = frame;
    }
    return ESP_OK;
}

uint16_t *display_shown(void)
{
    return s_shown;
}

esp_err_t display_backlight_set(display_backlight_mode_t mode, int percent)
{
    switch (mode) {
    case DISPLAY_BACKLIGHT_FLOAT:
        if (s_backlight_pwm_ready) {
            ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
            s_backlight_pwm_ready = false;
        }
        gpio_reset_pin(s_backlight_gpio);
        ESP_RETURN_ON_ERROR(gpio_set_direction(s_backlight_gpio, GPIO_MODE_INPUT), TAG, "backlight pin");
        s_backlight_mode = mode;
        return ESP_OK;

    case DISPLAY_BACKLIGHT_HIGH:
    case DISPLAY_BACKLIGHT_LOW:
        if (s_backlight_pwm_ready) {
            ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
            s_backlight_pwm_ready = false;
        }
        gpio_reset_pin(s_backlight_gpio);
        ESP_RETURN_ON_ERROR(gpio_set_direction(s_backlight_gpio, GPIO_MODE_OUTPUT), TAG, "backlight pin");
        ESP_RETURN_ON_ERROR(gpio_set_level(s_backlight_gpio, mode == DISPLAY_BACKLIGHT_HIGH), TAG, "backlight pin");
        s_backlight_mode = mode;
        return ESP_OK;

    case DISPLAY_BACKLIGHT_PWM:
        if (percent < 0) {
            percent = 0;
        }
        if (percent > 100) {
            percent = 100;
        }
        ESP_RETURN_ON_ERROR(backlight_pwm_start(), TAG, "backlight");
        /* 10-bit resolution: 1023 is the widest pulse. */
        const uint32_t duty = (1023u * (uint32_t)percent) / 100u;
        ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty), TAG, "brightness");
        ESP_RETURN_ON_ERROR(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0), TAG, "brightness");
        s_backlight_mode = mode;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

esp_err_t display_brightness(int percent)
{
    return display_backlight_set(DISPLAY_BACKLIGHT_PWM, percent);
}

static void read_register(uint8_t command, uint8_t bytes, const char *name)
{
    uint8_t value[3] = { 0 };
    const esp_err_t err = esp_lcd_panel_io_rx_param(s_io, command, value, bytes);
    if (err == ESP_OK) {
        printf("    0x%02X %-28s ", command, name);
        for (uint8_t b = 0; b < bytes; b++) {
            printf("%02X ", value[b]);
        }
        printf("\n");
    } else {
        printf("    0x%02X %-28s read failed: %s\n", command, name, esp_err_to_name(err));
    }
}

static void send_command(uint8_t command, uint8_t value, bool with_value)
{
    const esp_err_t err = with_value ? esp_lcd_panel_io_tx_param(s_io, command, &value, 1)
                                     : esp_lcd_panel_io_tx_param(s_io, command, NULL, 0);
    if (err != ESP_OK) {
        printf("    sending 0x%02X failed: %s\n", command, esp_err_to_name(err));
    }
    vTaskDelay(pdMS_TO_TICKS(150));
}

void display_panel_selftest(void)
{
    printf("panel self-test: do the panel's own registers change when it is told to?\n");
    printf("  as it is now:\n");
    read_register(0x0A, 1, "power mode");
    read_register(0x0C, 1, "pixel format");

    printf("  after display off (0x28):\n");
    send_command(0x28, 0, false);
    read_register(0x0A, 1, "power mode");

    printf("  after display on (0x29):\n");
    send_command(0x29, 0, false);
    read_register(0x0A, 1, "power mode");

    printf("  after asking for 16 bits per pixel (0x3A = 0x55):\n");
    send_command(0x3A, 0x55, true);
    read_register(0x0C, 1, "pixel format");

    printf("  after asking for 24 bits per pixel (0x3A = 0x77):\n");
    send_command(0x3A, 0x77, true);
    read_register(0x0C, 1, "pixel format");

    /* Back to what the firmware sends: 16 bits per pixel, display on. */
    send_command(0x3A, 0x55, true);
    send_command(0x29, 0, false);
    printf("  left at 16 bits per pixel, display on\n");
}

void display_panel_report(void)
{
    /* Standard display commands: read the panel's own view of itself. */
    static const struct {
        uint8_t command;
        uint8_t bytes;
        const char *name;
    } registers[] = {
        { 0x04, 3, "identification" },
        { 0x0A, 1, "power mode" },
        { 0x0B, 1, "MADCTL (memory data access control)" },
        { 0x0C, 1, "pixel format (COLMOD)" },
        { 0x0D, 1, "image mode" },
        { 0x0E, 1, "signal mode" },
        { 0x0F, 1, "self-diagnostic result" },
        { 0xDA, 1, "module manufacturer" },
        { 0xDB, 1, "module version" },
        { 0xDC, 1, "driver version" },
    };
    printf("panel registers, read back over the display link:\n");
    for (size_t i = 0; i < sizeof(registers) / sizeof(registers[0]); i++) {
        uint8_t value[3] = { 0 };
        const esp_err_t err = esp_lcd_panel_io_rx_param(s_io, registers[i].command, value,
                                                        registers[i].bytes);
        if (err == ESP_OK) {
            printf("  0x%02X %-38s ", registers[i].command, registers[i].name);
            for (uint8_t b = 0; b < registers[i].bytes; b++) {
                printf("%02X ", value[b]);
            }
            printf("\n");
        } else {
            printf("  0x%02X %-38s read failed: %s\n", registers[i].command, registers[i].name,
                   esp_err_to_name(err));
        }
    }
    printf("  (pixel format: 0x55 = 16 bits, 0x66 = 18 bits, 0x77 = 24 bits)\n");
    printf("  (power mode bit 0: 1 = display on, 0 = display off)\n");
}

static void print_base64(const char *text, size_t length)
{
    /* Keep the lines short enough for any terminal. */
    const size_t line = 120;
    char buffer[128];
    for (size_t at = 0; at < length; at += line) {
        const size_t n = (length - at < line) ? (length - at) : line;
        memcpy(buffer, text + at, n);
        buffer[n] = '\n';
        buffer[n + 1] = '\0';
        fputs(buffer, stdout);
    }
    fflush(stdout);
}

esp_err_t display_screenshot_jpeg(uint8_t **jpeg_out, size_t *jpeg_bytes_out)
{
    if (jpeg_out == NULL || jpeg_bytes_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *jpeg_out = NULL;
    *jpeg_bytes_out = 0;
    if (s_shown == NULL || s_jpeg == NULL || s_jpeg_lock == NULL) {
        ESP_LOGE(TAG, "there is no picture to photograph: the screen did not start");
        return ESP_ERR_INVALID_STATE;
    }
    const jpeg_encode_memory_alloc_cfg_t memory_config = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    size_t allocated = 0;
    uint8_t *jpeg = jpeg_alloc_encoder_mem(FB_BYTES, &memory_config, &allocated);
    if (jpeg == NULL) {
        ESP_LOGE(TAG, "no memory for a screenshot");
        return ESP_ERR_NO_MEM;
    }
    /* Take the lock first, so that a frame swap or panel restart cannot change the buffer under us. */
    xSemaphoreTake(s_jpeg_lock, portMAX_DELAY);
    const uint16_t *frame = s_shown;
    if (frame == NULL) {
        xSemaphoreGive(s_jpeg_lock);
        heap_caps_free(jpeg);
        return ESP_ERR_INVALID_STATE;
    }
    const jpeg_encode_cfg_t config = {
        .width = DISPLAY_WIDTH,
        .height = DISPLAY_HEIGHT,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = 80,
    };
    uint32_t jpeg_bytes = 0;
    esp_err_t err = jpeg_encoder_process(s_jpeg, &config, (const uint8_t *)frame, FB_BYTES, jpeg,
                                         allocated, &jpeg_bytes);
    xSemaphoreGive(s_jpeg_lock);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "encoding failed: %s", esp_err_to_name(err));
        heap_caps_free(jpeg);
        return err;
    }
    uint8_t *compact = heap_caps_malloc(jpeg_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (compact == NULL) {
        compact = malloc(jpeg_bytes);
    }
    if (compact == NULL) {
        ESP_LOGE(TAG, "no memory to copy screenshot");
        heap_caps_free(jpeg);
        return ESP_ERR_NO_MEM;
    }
    memcpy(compact, jpeg, jpeg_bytes);
    heap_caps_free(jpeg);
    *jpeg_out = compact;
    *jpeg_bytes_out = jpeg_bytes;
    return ESP_OK;
}

esp_err_t display_screenshot(void)
{
    const int64_t started = esp_timer_get_time();
    uint8_t *jpeg = NULL;
    size_t jpeg_bytes = 0;
    esp_err_t err = display_screenshot_jpeg(&jpeg, &jpeg_bytes);
    if (err != ESP_OK) {
        return err;
    }
    const size_t text_cap = jpeg_bytes * 4 / 3 + 8;
    char *text = heap_caps_malloc(text_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (text == NULL) {
        text = malloc(text_cap);
    }
    if (text == NULL) {
        ESP_LOGE(TAG, "no memory for screenshot text");
        free(jpeg);
        return ESP_ERR_NO_MEM;
    }
    size_t text_bytes = 0;
    if (mbedtls_base64_encode((unsigned char *)text, text_cap, &text_bytes, jpeg, jpeg_bytes) != 0) {
        ESP_LOGE(TAG, "base64 failed");
        err = ESP_ERR_NO_MEM;
    } else {
        printf("SHOT_BEGIN %" PRIu32 "\n", (uint32_t)jpeg_bytes);
        print_base64(text, text_bytes);
        printf("SHOT_END\n");
        ESP_LOGI(TAG, "screenshot: %" PRIu32 " bytes of JPEG in %" PRId32 " ms", (uint32_t)jpeg_bytes,
                 (int32_t)((esp_timer_get_time() - started) / 1000));
    }
    free(text);
    free(jpeg);
    return err;
}
