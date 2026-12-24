/*
 * kagamian: an expressive face for AI agents on the ESP32-P4X-Function-EV-Board.
 *
 * Starts the screen and the face, then answers commands typed on the console
 * (the USB cable). Docs: README.md and docs/12-api-voice-vision-agents.md
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_err.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_stdio.h"
#include "face_app.h"
#include "face_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Touch and bus diagnostics live in this file; the screen is in display.c. */
#include "bsp/esp32_p4_function_ev_board.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_rom_sys.h"
#include "audio.h"
#include "battery.h"
#include "ext_rtc.h"
#include "camera.h"
#include "cmd_dispatch.h"
#include "display.h"
#include "display_stream.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"
#include "face_text.h"
#include "hw_expand.h"
#include "media_player.h"
#include "net_server.h"
#include "pack_storage.h"
#if CONFIG_IDF_TARGET_ESP32P4
#include "hal/cache_ll.h"
#include "hal/cache_types.h"
#endif
#include "ruview_bridge.h"
#include "scrapbook.h"
#include "sd_storage.h"

#define TAG "main"

static esp_lcd_touch_handle_t s_touch;
static volatile bool s_blinking;
static volatile bool s_cycling;
static volatile bool s_screentest;
static volatile bool s_bltest;

/* Switch the backlight off and on until told to stop, so that a person can
 * see whether the backlight works whatever moment they look. */
static void blink_task(void *argument)
{
    (void)argument;
    bool on = true;
    while (s_blinking) {
        display_brightness(on ? 95 : 0);
        on = !on;
        vTaskDelay(pdMS_TO_TICKS(700));
    }
    display_brightness(95);
    vTaskDelete(NULL);
}

/* Step through every way of driving the backlight pin, slowly, so that a
 * person watching the screen can say which one lights it. */
static void backlight_cycle_task(void *argument)
{
    (void)argument;
    static const struct {
        display_backlight_mode_t mode;
        int percent;
        const char *name;
    } steps[] = {
        { DISPLAY_BACKLIGHT_FLOAT, 0, "pin left alone" },
        { DISPLAY_BACKLIGHT_HIGH, 0, "pin held high" },
        { DISPLAY_BACKLIGHT_LOW, 0, "pin held low" },
        { DISPLAY_BACKLIGHT_PWM, 95, "pulses at 95 percent" },
        { DISPLAY_BACKLIGHT_PWM, 50, "pulses at 50 percent" },
        { DISPLAY_BACKLIGHT_PWM, 5, "pulses at 5 percent" },
    };
    size_t step = 0;
    while (s_cycling) {
        display_backlight_set(steps[step].mode, steps[step].percent);
        printf("backlight now: %s\n", steps[step].name);
        step = (step + 1) % (sizeof(steps) / sizeof(steps[0]));
        vTaskDelay(pdMS_TO_TICKS(2500));
    }
    display_backlight_set(DISPLAY_BACKLIGHT_FLOAT, 0);
    vTaskDelete(NULL);
}

/* Restart the screen with each set of settings in turn, showing bright colour
 * bars, until told to stop. A person watching the screen says which setting, if
 * any, shows something. */
static const char *const s_screentest_colours[] = {
    "white", "red", "green", "blue", "yellow", "magenta", "cyan",
};

static void screentest_task(void *argument)
{
    (void)argument;
    if (!face_app_stop()) {
        puts("screentest aborted: face renderer did not stop cleanly");
        s_screentest = false;
        vTaskDelete(NULL);
        return;
    }
    int index = 0;
    while (s_screentest) {
        if (display_start_variant(index) != ESP_OK) {
            printf("setting %d (%s): the screen could not be started\n", index,
                   display_variant_name(index));
        } else {
            display_test_pattern(index);
            printf("setting %d, %s screen: %s\n", index,
                   s_screentest_colours[index % (int)(sizeof(s_screentest_colours) /
                                                      sizeof(s_screentest_colours[0]))],
                   display_variant_name(index));
        }
        index = (index + 1) % display_variant_count();
        vTaskDelay(pdMS_TO_TICKS(4000));
    }
    display_start_variant(0);
    face_app_start();
    puts("screentest stopped; the first setting is back and the face runs again");
    vTaskDelete(NULL);
}

/* Try the backlight on both pins the board's documents and its original
 * firmware mention, showing one solid colour per step so that a person watching
 * the screen can say which step lit it. */
static void bltest_task(void *argument)
{
    (void)argument;
    static const struct {
        int pin;
        display_backlight_mode_t mode;
        int percent;
        int colour;
        const char *name;
    } steps[] = {
        { 26, DISPLAY_BACKLIGHT_PWM, 95, 0, "GPIO26 with pulses at 95 percent" },
        { 26, DISPLAY_BACKLIGHT_HIGH, 0, 1, "GPIO26 held high" },
        { 23, DISPLAY_BACKLIGHT_PWM, 95, 2, "GPIO23 with pulses at 95 percent" },
        { 23, DISPLAY_BACKLIGHT_HIGH, 0, 3, "GPIO23 held high" },
    };
    static const char *const colours[] = { "white", "red", "green", "blue" };

    if (!face_app_stop()) {
        puts("backlight test aborted: face renderer did not stop cleanly");
        s_bltest = false;
        vTaskDelete(NULL);
        return;
    }
    int index = 0;
    while (s_bltest) {
        const size_t step = (size_t)index % (sizeof(steps) / sizeof(steps[0]));
        display_backlight_pin(steps[step].pin);
        display_backlight_set(steps[step].mode, steps[step].percent);
        display_test_pattern(steps[step].colour);
        printf("backlight test: %s, %s screen\n", steps[step].name, colours[steps[step].colour]);
        index++;
        vTaskDelay(pdMS_TO_TICKS(4000));
    }
    display_backlight_pin(23);
    display_brightness(face_app_get_day_brightness());
    face_app_start();
    puts("backlight test stopped; the face runs again");
    vTaskDelete(NULL);
}

static const char *ota_state_name(esp_ota_img_states_t state)
{
    switch (state) {
    case ESP_OTA_IMG_NEW: return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "waiting to be confirmed";
    case ESP_OTA_IMG_VALID: return "valid";
    case ESP_OTA_IMG_INVALID: return "invalid";
    case ESP_OTA_IMG_ABORTED: return "aborted";
    case ESP_OTA_IMG_UNDEFINED: return "never used";
    default: return "unknown";
    }
}

/* What the two application slots hold, and which one starts next. */
static void ota_report(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    printf("running from %s, next start %s, next update %s\n",
           running ? running->label : "?", boot ? boot->label : "?", next ? next->label : "?");
    esp_partition_iterator_t iterator =
        esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    while (iterator != NULL) {
        const esp_partition_t *part = esp_partition_get(iterator);
        esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
        const esp_err_t err = esp_ota_get_state_partition(part, &state);
        printf("  %-8s at 0x%08lx, %lu bytes: %s\n", part->label, (unsigned long)part->address,
               (unsigned long)part->size, (err == ESP_OK) ? ota_state_name(state) : esp_err_to_name(err));
        iterator = esp_partition_next(iterator);
    }
    esp_partition_iterator_release(iterator);
}

/* Make another application slot the one that starts next. */
static void ota_set_boot(const char *label)
{
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label);
    if (part == NULL) {
        printf("there is no application slot called %s\n", label);
        return;
    }
    const esp_err_t err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) {
        printf("could not make %s the slot to start from: %s\n", label, esp_err_to_name(err));
        return;
    }
    printf("%s starts next; restart the board to switch\n", label);
}

/* Print a long text in short lines, so that no terminal chokes on it. */
static void print_lines(const char *text, size_t length)
{
    const size_t line = 120;
    for (size_t at = 0; at < length; at += line) {
        const size_t n = (length - at < line) ? (length - at) : line;
        fwrite(text + at, 1, n, stdout);
        fputc('\n', stdout);
    }
    fflush(stdout);
}

/* Record from the microphone and send the samples back, base64 encoded,
 * between MIC_BEGIN and MIC_END lines. */
static void mic_capture(int milliseconds)
{
    if (milliseconds < 50) {
        milliseconds = 50;
    }
    if (milliseconds > 3000) {
        milliseconds = 3000;
    }
    if (audio_init() != ESP_OK || audio_microphone_init() != ESP_OK) {
        puts("mic: the speaker and microphone did not start");
        return;
    }
    const size_t count = (size_t)((int64_t)AUDIO_SAMPLE_RATE * milliseconds / 1000);
    int16_t *samples = malloc(count * sizeof(int16_t));
    if (samples == NULL) {
        puts("mic: no memory for the recording");
        return;
    }
    const esp_err_t err = audio_record(samples, count);
    if (err != ESP_OK) {
        free(samples);
        printf("mic: recording failed: %s\n", esp_err_to_name(err));
        return;
    }
    /* Say how loud it was, so that a silent microphone is obvious at once. */
    long long sum_squares = 0;
    int peak = 0;
    for (size_t i = 0; i < count; i++) {
        const int value = samples[i];
        sum_squares += (long long)value * value;
        if (abs(value) > peak) {
            peak = abs(value);
        }
    }
    printf("mic: %u samples, peak %d, average level %.1f\n", (unsigned)count, peak,
           sqrt((double)sum_squares / (double)count));

    const size_t bytes = count * sizeof(int16_t);
    char *text = malloc(bytes * 4 / 3 + 8);
    if (text == NULL) {
        free(samples);
        puts("mic: no memory for the answer");
        return;
    }
    size_t text_bytes = 0;
    if (mbedtls_base64_encode((unsigned char *)text, bytes * 4 / 3 + 8, &text_bytes,
                              (const unsigned char *)samples, bytes) != 0) {
        free(text);
        free(samples);
        puts("mic: the recording could not be encoded");
        return;
    }
    printf("MIC_BEGIN %u\n", (unsigned)bytes);
    print_lines(text, text_bytes);
    printf("MIC_END\n");
    free(text);
    free(samples);
}

/* A running signal gives changing readings; a stopped one does not. Only the
 * input side of each pin is switched on, so the sound bus keeps driving it.
 * The pin is watched for a fixed time, not for a fixed number of reads: a
 * few hundred reads take a few microseconds, which is shorter than one
 * sample at 44100 a second, so a quiet moment looks like a dead line. */
static void sample_pin(int pin, const char *name, int microseconds)
{
    gpio_input_enable(pin);
    int changes = 0;
    int reads = 0;
    int last = gpio_get_level(pin);
    const int64_t end = esp_timer_get_time() + microseconds;
    while (esp_timer_get_time() < end) {
        const int now = gpio_get_level(pin);
        reads++;
        if (now != last) {
            changes++;
            last = now;
        }
    }
    printf("%-22s GPIO%-2d: %5d changes in %6d reads over %d us%s\n", name, pin, changes, reads,
           microseconds, changes ? "" : "   <-- not moving");
}

static void sample_sound_pins(int microseconds)
{
    sample_pin(BSP_I2S_MCLK, "master clock", microseconds);
    sample_pin(BSP_I2S_SCLK, "bit clock", microseconds);
    sample_pin(BSP_I2S_LCLK, "word select", microseconds);
    sample_pin(BSP_I2S_DOUT, "data to the chip", microseconds);
    sample_pin(AUDIO_I2S_DSIN_GPIO, "data from the chip", microseconds);
}

/* Play a tone in the background until it is told to stop, so that the data
 * lines can be looked at while sound is actually being sent. */
static volatile bool s_background_tone;
static int s_background_hz = 440;

static void background_tone(void *argument)
{
    (void)argument;
    while (s_background_tone) {
        audio_play_tone(s_background_hz, 500);
    }
    vTaskDelete(NULL);
}

static void background_tone_start(int hz)
{
    s_background_tone = false; /* an older one stops after its current half second */
    vTaskDelay(pdMS_TO_TICKS(600));
    s_background_hz = hz;
    s_background_tone = true;
    xTaskCreate(background_tone, "tone", 4096, NULL, 5, NULL);
}

static void background_tone_stop(void)
{
    s_background_tone = false;
    vTaskDelay(pdMS_TO_TICKS(600));
}

/* What comes back from the chip, read without the codec driver in the way. */
static void sound_read(size_t bytes)
{
    if (audio_init() != ESP_OK || audio_microphone_init() != ESP_OK) {
        puts("soundread: the sound did not start");
        return;
    }
    if (bytes < 64) {
        bytes = 64;
    }
    if (bytes > 65536) {
        bytes = 65536;
    }
    uint8_t *raw = malloc(bytes);
    if (raw == NULL) {
        puts("soundread: no memory");
        return;
    }
    size_t got = 0;
    const esp_err_t err = i2s_channel_read(audio_rx_channel(), raw, bytes, &got, 500);
    if (err != ESP_OK) {
        printf("soundread: reading the bus failed: %s\n", esp_err_to_name(err));
        free(raw);
        return;
    }
    int nonzero = 0;
    int peak = 0;
    for (size_t i = 0; i + 1 < got; i += 2) {
        const int sample = (int16_t)(raw[i] | (raw[i + 1] << 8));
        if (raw[i] != 0 || raw[i + 1] != 0) {
            nonzero++;
        }
        const int magnitude = (sample < 0) ? -sample : sample;
        if (magnitude > peak) {
            peak = magnitude;
        }
    }
    printf("read %u bytes from the chip: %d samples are not zero, the largest is %d\n",
           (unsigned)got, nonzero, peak);
    printf("first samples:");
    for (int i = 0; i < 8 && (size_t)(i * 2 + 1) < got; i++) {
        printf(" %d", (int16_t)(raw[i * 2] | (raw[i * 2 + 1] << 8)));
    }
    printf("\n");
    free(raw);
}

/* Whether the chip is driving the line back to the board at all. A line that
 * nothing drives follows a pull-up; a line the chip drives does not. */
static void sound_pull(void)
{
    if (audio_init() != ESP_OK || audio_microphone_init() != ESP_OK) {
        puts("soundpull: the sound did not start");
        return;
    }
    gpio_set_pull_mode(AUDIO_I2S_DSIN_GPIO, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(50));
    const int with_pull_up = gpio_get_level(AUDIO_I2S_DSIN_GPIO);
    gpio_set_pull_mode(AUDIO_I2S_DSIN_GPIO, GPIO_FLOATING);
    vTaskDelay(pdMS_TO_TICKS(50));
    const int left_alone = gpio_get_level(AUDIO_I2S_DSIN_GPIO);
    printf("data from the chip: %d with a pull-up, %d left alone\n", with_pull_up, left_alone);
    puts(with_pull_up ? "nothing is driving that line" : "something holds it low");
}

/* Send a pattern in which every bit differs from the one before it, so the
 * data line has to move as fast as the bus allows. */
static void probe_writer(void *argument)
{
    const bool straight_to_the_bus = (bool)(intptr_t)argument;
    static int16_t block[256 * 2];
    for (size_t i = 0; i < 256; i++) {
        const int16_t value = (i & 1) ? (int16_t)0xAAAA : (int16_t)0x5555;
        block[i * 2] = value;
        block[i * 2 + 1] = value;
    }
    const int64_t end = esp_timer_get_time() + 1500000;
    while (esp_timer_get_time() < end) {
        if (straight_to_the_bus) {
            size_t written = 0;
            if (i2s_channel_write(audio_tx_channel(), block, sizeof(block), &written, 1000) !=
                ESP_OK) {
                puts("soundprobe: writing straight to the bus failed");
                break;
            }
        } else if (esp_codec_dev_write(audio_speaker(), block, sizeof(block)) !=
                   ESP_CODEC_DEV_OK) {
            puts("soundprobe: writing through the sound chip's driver failed");
            break;
        }
    }
    vTaskDelete(NULL);
}

static void report_channel(i2s_chan_handle_t channel, const char *name)
{
    i2s_chan_info_t info = {0};
    if (channel == NULL || i2s_channel_get_info(channel, &info) != ESP_OK) {
        printf("%s channel: there is none\n", name);
        return;
    }
    printf("%s channel: port %d, %s, %s, master clock %lu Hz, bit clock %lu Hz, %s\n", name,
           info.id, info.dir == I2S_DIR_TX ? "sending" : "receiving",
           info.role == I2S_ROLE_MASTER ? "master" : "slave", (unsigned long)info.mclk_hz,
           (unsigned long)info.bclk_hz,
           info.pair_chan ? "shares the bus with the other channel" : "alone on its port");
}

/* Everything known about the sound bus in one go: how the two channels were
 * joined, whether the lines move while samples are sent straight to the bus
 * and while they go through the chip's driver, and whether anything comes
 * back from the chip. */
static void sound_probe(void)
{
    if (audio_init() != ESP_OK || audio_microphone_init() != ESP_OK) {
        puts("soundprobe: the sound did not start");
        return;
    }
    report_channel(audio_tx_channel(), "sending");
    report_channel(audio_rx_channel(), "receiving");

    puts("while samples go straight to the bus:");
    xTaskCreate(probe_writer, "probe", 4096, (void *)(intptr_t)1, 5, NULL);
    vTaskDelay(pdMS_TO_TICKS(200));
    sample_sound_pins(3000);
    vTaskDelay(pdMS_TO_TICKS(1600));

    puts("while samples go through the sound chip's driver:");
    xTaskCreate(probe_writer, "probe", 4096, (void *)(intptr_t)0, 5, NULL);
    vTaskDelay(pdMS_TO_TICKS(200));
    sample_sound_pins(3000);
    vTaskDelay(pdMS_TO_TICKS(1600));

    /* What comes back from the chip, read without the driver in the way. */
    static uint8_t raw[2048];
    size_t got = 0;
    const esp_err_t err = i2s_channel_read(audio_rx_channel(), raw, sizeof(raw), &got, 500);
    if (err != ESP_OK) {
        printf("reading the bus back failed: %s\n", esp_err_to_name(err));
        return;
    }
    int nonzero = 0;
    for (size_t i = 0; i < got; i++) {
        if (raw[i] != 0) {
            nonzero++;
        }
    }
    printf("read %u bytes back from the chip, %d of them not zero\n", (unsigned)got, nonzero);
}

static void print_help(void)
{
    puts("face commands:");
    puts("  face NAME [INTENSITY] [HOLD_MS]   show an expression (type \"faces\" for the list)");
    puts("  mood NAME                          the expression returned to afterwards");
    puts("  look X Y                           where the eyes look, -1..1");
    puts("  talk LEVEL                         let the mouth move as if speaking, 0..1");
    puts("  blink | faces | state | fps");
    puts("  ruview [on|off|sense|stop|status|recal|c6]   Wi-Fi CSI human sensing (M29)");
    puts("  launcher [on|off|status|launch ID]           Kagamian OS app launcher");
    puts("  battery                                      read battery ADC & RTC retention");
    puts("board commands:");
    puts("  shot          a JPEG of the screen, saved by tools/bin/face-cmd");
    puts("  gpio          state of the backlight and screen-reset pins");
    puts("  blblink       blink the backlight until told to stop (watch the screen)");
    puts("  bl PERCENT    backlight as pulses, 0 to 100");
    puts("  blmode MODE   float | high | low | pwm PERCENT");
    puts("  blcycle       step through the backlight modes every 2.5 s (watch the screen)");
    puts("  bltest        try the backlight on GPIO26 and GPIO23, one colour each (watch the screen)");
    puts("  panel         read the panel's own registers over the display link");
    puts("  paneltest     switch the panel's display and pixel format, reading them back");
    puts("  pattern       show bright colour bars instead of the face (watch the screen)");
    puts("  screentest    start the screen again with each set of settings in turn, one solid");
    puts("                colour each (white, red, green, blue, yellow, magenta, cyan)");
    puts("  screen N      start the screen with one set of settings (see screentest)");
    puts("  wifi          start the wireless module and list the networks it can see");
    puts("  wificonnect SSID [PASS]  connect and save to NVS for auto-connect");
    puts("  wifistatus    show current Wi-Fi connection and IP address");
    puts("  wififorget    erase saved Wi-Fi credentials from NVS");
    puts("  netinfo       show hostname, Wi-Fi, and TCP/HTTP/WS server status");
    puts("  wifireset     reset the wireless module (it has its own power and software)");
    puts("  ota           the two application slots and which one starts next");
    puts("  ota boot NAME make that slot the one that starts next");
    puts("  restart       restart the board");
    puts("  tone [HZ] [MS]   play a tone through the speaker (default 440 Hz, 300 ms)");
    puts("  chime NAME        play the short sound for an expression");
    puts("  sound [on|off]    enable or disable automatic expression sounds");
    puts("  playwav BYTES     play a base64 WAV/PCM clip terminated by PLAY_END");
    puts("  volume PERCENT    speaker loudness, 0 to 100");
    puts("  codecdump     the sound chip's registers");
    puts("  soundclocks   whether the sound bus's clocks are running");
    puts("  soundprobe    how the bus was joined, whether its lines move while samples are sent");
    puts("                straight to the bus and through the chip's driver, and what comes back");
    puts("  soundread [BYTES]  what comes back from the chip, read without the driver in the way");
    puts("  soundpull     whether the chip is driving the line back to the board at all");
    puts("  tonebg [HZ]   keep a tone sounding in the background; tonestop ends it");
    puts("  codecget REG | codecset REG VALUE   the sound chip's registers, in decimal or 0x.. hex");
    puts("  mic [MS]          record from the microphone and send the samples back");
    puts("  poke [X] [Y]  react as if the screen had been touched there");
    puts("  caminfo       the camera's devices, formats and picture sizes");
    puts("  photo [W] [H] take a picture with the camera and send it back");
    puts("  say TEXT          show a speech bubble on screen for 5 s");
    puts("  cleartext         hide any active speech bubble");
    puts("  clearmedia        dismiss any active image/GIF/animation");
    puts("  pack [reset]      show active custom face pack or revert to classic");
    puts("  animate NAME [N]  play keyframe animation (loops N; 0 = forever)");
    puts("  anims | stopanim  list or stop animations");
    puts("  eth | clock       show wired Ethernet or SNTP/RTC clock & night schedule");
    puts("  timeout [SEC|off] screen auto-timeout in seconds (default 300 = 5m)");
    puts("  sleep | wake      turn screen off or wake it back up");
    puts("  hud [on|off]      open or close the on-screen Quick Controls card");
    puts("  mirror [on|off]   toggle live on-device mirrored camera preview");
    puts("  vision [on|off|status]  anonymous presence & eye-contact tracking");
    puts("  profile [NAME]    personality (companion|playful|focused|zen|expressive)");
    puts("  agents [clear]    show or clear active agent attention leases");
    puts("  voice             show full-duplex voice WS (:82) stats");
    puts("  display [close]   show or close live display stream (:83)");
    puts("  prompt [clear]    show or clear active touch prompt card");
    puts("  widget [clear]    show or clear active native widget");
    puts("  mind [clear]      show or clear Glass Mind / Swarm overlay");
    puts("  canvas [draw|clear]  show status, open draw pad, or clear canvas");
    puts("  synth [MOTIF|ambient NAME [MS]|stop]  procedural audio synth");
    puts("  sense [room_sync|acoustic|gestures|palm] [on|off]  Living Room Sense");
    puts("  world [on|off|scene NAME|idle sleep|world]  Living Desk World");
    puts("  scrapbook [pin [TITLE]|show [IDX]|clear|delete ID|all]  Memory Wall");
    puts("  hw [env]          show opt-in hardware expansion or env sensor status");
    puts("  sd [mount|unmount|ls|savephoto|saveshot]  MicroSD storage");
    puts("  i2c | touch | info | help");
}

static void i2c_scan(void)
{
    ESP_ERROR_CHECK(bsp_i2c_init());
    const i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    printf("I2C devices:");
    for (uint8_t address = 1; address < 0x78; address++) {
        if (i2c_master_probe(bus, address, 20) == ESP_OK) {
            printf(" 0x%02X", address);
        }
    }
    printf("\n");
}

static void touch_read(void)
{
    if (s_touch == NULL) {
        const esp_err_t err = bsp_touch_new(NULL, &s_touch);
        if (err != ESP_OK) {
            printf("touch: could not start the touch controller: %s\n", esp_err_to_name(err));
            return;
        }
        (void)esp_lcd_touch_set_mirror_x(s_touch, false);
        (void)esp_lcd_touch_set_mirror_y(s_touch, false);
        (void)esp_lcd_touch_set_swap_xy(s_touch, false);
        uint8_t cfg_xy[4] = { 0 };
        if (s_touch->io != NULL &&
            esp_lcd_panel_io_rx_param(s_touch->io, 0x8048, cfg_xy, sizeof(cfg_xy)) == ESP_OK) {
            const uint16_t rx = (uint16_t)((uint16_t)cfg_xy[0] | ((uint16_t)cfg_xy[1] << 8));
            const uint16_t ry = (uint16_t)((uint16_t)cfg_xy[2] | ((uint16_t)cfg_xy[3] << 8));
            printf("touch: unmirrored, GT911 range %ux%u -> %dx%d\n",
                   (unsigned)rx, (unsigned)ry, display_width(), display_height());
        }
    }
    const esp_err_t err = esp_lcd_touch_read_data(s_touch);
    if (err != ESP_OK) {
        printf("touch: reading failed: %s\n", esp_err_to_name(err));
        return;
    }
    esp_lcd_touch_point_data_t pts[2];
    memset(pts, 0, sizeof(pts));
    uint8_t count = 0;
    if (esp_lcd_touch_get_data(s_touch, pts, &count, 2) != ESP_OK) {
        printf("touch: get_data failed\n");
        return;
    }
    if (count == 0) {
        printf("touch: none (controller answers)\n");
    }
    for (uint8_t i = 0; i < count; i++) {
        printf("touch: %u at x=%u y=%u strength=%u\n", (unsigned)(i + 1), (unsigned)pts[i].x,
               (unsigned)pts[i].y, (unsigned)pts[i].strength);
    }
}

static void print_info(void)
{
    printf("screen: %d x %d\n", display_width(), display_height());
    printf("free internal RAM: %u KB, free extra RAM: %u KB\n",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

/* Split a line into words. Returns the number of words. */
static int split(char *line, char **argv, int maximum)
{
    int argc = 0;
    char *save = NULL;
    for (char *word = strtok_r(line, " \t", &save); word != NULL; word = strtok_r(NULL, " \t", &save)) {
        if (argc < maximum) {
            argv[argc++] = word;
        }
    }
    return argc;
}

static void canvas_open_draw_cb(face_canvas_t *cv, void *u)
{
    (void)u;
    face_canvas_set_mode(cv, FACE_CANVAS_DRAW, "Sketchpad");
}

static void handle(char *line)
{
    char *argv[8];
    const int argc = split(line, argv, 8);
    if (argc == 0) {
        return;
    }
    for (char *p = argv[0]; *p; p++) {
        *p = (char)((*p >= 'A' && *p <= 'Z') ? *p + ('a' - 'A') : *p);
    }
    const char *command = argv[0];
    const char *argument = (argc > 1) ? argv[1] : "";

    if (face_app_command(argc, argv) == 1) {
        /* a face command; it has answered */
    } else if (strcmp(command, "shot") == 0) {
        display_screenshot();
    } else if (strcmp(command, "gpio") == 0) {
        /* What the board actually puts on the pins that go to the screen adapter
         * board. A pin set as an output only cannot be read back (its input is
         * switched off and it reads low), so the input is switched on briefly. */
        if (s_blinking) {
            s_blinking = false;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        const int duty = (int)ledc_get_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
        /* Switch on only the pins' input buffers; whoever drives them stays in place. */
        gpio_input_enable(GPIO_NUM_27);
        gpio_input_enable(GPIO_NUM_23);
        gpio_input_enable(AUDIO_PA_GPIO);
        esp_rom_delay_us(50);
        const int reset_level = gpio_get_level(GPIO_NUM_27);
        const int backlight_level = gpio_get_level(GPIO_NUM_23);
        const int amplifier_level = gpio_get_level(AUDIO_PA_GPIO);
        printf("speaker amplifier pin GPIO%d: %s\n", (int)AUDIO_PA_GPIO,
               amplifier_level ? "high (amplifier on)" : "LOW (amplifier off: no sound)");
        printf("backlight pin GPIO23: %s (pulse-width modulator duty %d of 1023)\n",
               backlight_level ? "high" : "LOW", duty);
        printf("screen reset pin GPIO27: %s\n",
               reset_level ? "high (screen released from reset, normal)" : "LOW (screen held in reset: it stays black)");
        printf("(GPIO23 and GPIO27 run from header J1 to the J6 header of the screen adapter board)\n");
    } else if (strcmp(command, "blblink") == 0) {
        if (s_blinking) {
            s_blinking = false;
            puts("backlight blink stopped");
        } else {
            s_blinking = true;
            xTaskCreate(blink_task, "backlight_test", 3072, NULL, 4, NULL);
            puts("backlight now blinking off and on about once a second; type blblink again to stop");
        }
    } else if (strcmp(command, "bl") == 0 && *argument) {
        const int percent = atoi(argument);
        const esp_err_t err = display_brightness(percent);
        if (err != ESP_OK) {
            printf("brightness takes 0 to 100\n");
        } else if (percent >= 5) {
            face_app_set_day_brightness(percent);
        }
    } else if (strcmp(command, "panel") == 0) {
        display_panel_report();
    } else if (strcmp(command, "paneltest") == 0) {
        display_panel_selftest();
    } else if (strcmp(command, "screentest") == 0) {
        if (s_screentest) {
            s_screentest = false;
            puts("screentest stopping");
        } else {
            s_screentest = true;
            xTaskCreate(screentest_task, "screentest", 4096, NULL, 4, NULL);
            puts("screentest running: the screen restarts with each set of settings in turn, "
                 "4 seconds each; type screentest again to stop");
        }
    } else if (strcmp(command, "screen") == 0 && *argument) {
        const int index = atoi(argument);
        /* Stop and join Core-1 renderer before display_start_variant() frees FBs (H-1). */
        if (!face_app_stop()) {
            puts("screen: aborted because face renderer did not stop cleanly");
        } else if (display_start_variant(index) != ESP_OK) {
            printf("no setting %d; there are 0 to %d\n", index, display_variant_count() - 1);
            (void)face_app_start();
        } else {
            display_test_pattern(-1);
            printf("setting %d: %s (face paused; run screentest or restart to resume)\n",
                   index, display_variant_name(index));
        }
    } else if (strcmp(command, "pattern") == 0) {
        static bool on = false;
        on = !on;
        face_app_pattern(on);
        puts(on ? "bright colour bars are now shown instead of the face"
                : "the face is shown again");
    } else if (strcmp(command, "blmode") == 0) {
        if (strcmp(argument, "float") == 0) {
            display_backlight_set(DISPLAY_BACKLIGHT_FLOAT, 0);
            puts("backlight pin left alone");
        } else if (strcmp(argument, "high") == 0) {
            display_backlight_set(DISPLAY_BACKLIGHT_HIGH, 0);
            puts("backlight pin held high");
        } else if (strcmp(argument, "low") == 0) {
            display_backlight_set(DISPLAY_BACKLIGHT_LOW, 0);
            puts("backlight pin held low");
        } else if (strcmp(argument, "pwm") == 0 && argc > 2) {
            const int percent = atoi(argv[2]);
            display_backlight_set(DISPLAY_BACKLIGHT_PWM, percent);
            printf("backlight pulses at %d percent\n", percent);
        } else {
            puts("usage: blmode float | high | low | pwm PERCENT");
        }
    } else if (strcmp(command, "bltest") == 0) {
        if (s_bltest) {
            s_bltest = false;
            puts("backlight test stopping");
        } else {
            s_bltest = true;
            xTaskCreate(bltest_task, "bltest", 4096, NULL, 4, NULL);
            puts("backlight test running: white = GPIO26 pulses, red = GPIO26 high, "
                 "green = GPIO23 pulses, blue = GPIO23 high; 4 seconds each. Type bltest again to stop.");
        }
    } else if (strcmp(command, "blcycle") == 0) {
        if (s_cycling) {
            s_cycling = false;
            vTaskDelay(pdMS_TO_TICKS(3000));
            puts("backlight cycle stopped; the pin is left alone again");
        } else {
            s_cycling = true;
            xTaskCreate(backlight_cycle_task, "backlight_cycle", 3072, NULL, 4, NULL);
            puts("backlight now steps through its modes every 2.5 s; type blcycle again to stop");
        }
    } else if (strcmp(command, "wifi") == 0) {
        net_wifi_scan();
    } else if (strcmp(command, "wificonnect") == 0) {
        if (argc < 2) {
            puts("usage: wificonnect SSID [PASSWORD]");
        } else {
            net_wifi_connect(argv[1], (argc > 2) ? argv[2] : "", true);
        }
    } else if (strcmp(command, "wifistatus") == 0) {
        net_wifi_status();
    } else if (strcmp(command, "wififorget") == 0) {
        net_wifi_forget();
    } else if (strcmp(command, "netinfo") == 0) {
        net_print_info();
    } else if (strcmp(command, "wifireset") == 0) {
        net_wifi_reset();
        puts("wireless module reset; try wifi again");
    } else if (strcmp(command, "restart") == 0) {
        puts("restarting");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else if (strcmp(command, "ota") == 0) {
        if (strcmp(argument, "boot") == 0 && argc > 2) {
            ota_set_boot(argv[2]);
        } else {
            ota_report();
        }
    } else if (strcmp(command, "soundclocks") == 0) {
        if (audio_init() != ESP_OK) {
            puts("soundclocks: the speaker did not start");
        } else {
            audio_microphone_init();
            background_tone_start(440);
            vTaskDelay(pdMS_TO_TICKS(300));
            sample_sound_pins(3000);
            background_tone_stop();
        }
    } else if (strcmp(command, "soundprobe") == 0) {
        sound_probe();
    } else if (strcmp(command, "soundread") == 0) {
        sound_read((argc > 1) ? (size_t)atoi(argv[1]) : 4096);
    } else if (strcmp(command, "soundpull") == 0) {
        sound_pull();
    } else if (strcmp(command, "tonebg") == 0) {
        if (audio_init() != ESP_OK) {
            puts("tonebg: the speaker did not start");
        } else {
            background_tone_start((argc > 1) ? atoi(argv[1]) : 440);
            printf("a %d Hz tone is sounding in the background; stop it with tonestop\n",
                   (argc > 1) ? atoi(argv[1]) : 440);
        }
    } else if (strcmp(command, "tonestop") == 0) {
        background_tone_stop();
        puts("the tone has stopped");
    } else if (strcmp(command, "codecget") == 0 && argc > 1) {
        if (audio_init() != ESP_OK) {
            puts("codecget: the sound did not start");
        } else {
            const int reg = (int)strtol(argv[1], NULL, 0);
            int value = 0;
            esp_codec_dev_read_reg(audio_speaker(), reg, &value);
            printf("register 0x%02x holds 0x%02x\n", reg, value);
        }
    } else if (strcmp(command, "codecset") == 0 && argc > 2) {
        if (audio_init() != ESP_OK) {
            puts("codecset: the sound did not start");
        } else {
            const int reg = (int)strtol(argv[1], NULL, 0);
            const int value = (int)strtol(argv[2], NULL, 0);
            esp_codec_dev_write_reg(audio_speaker(), reg, value);
            int back = 0;
            esp_codec_dev_read_reg(audio_speaker(), reg, &back);
            printf("register 0x%02x set to 0x%02x, and holds 0x%02x\n", reg, value, back);
        }
    } else if (strcmp(command, "codecdump") == 0) {
        if (audio_init() != ESP_OK) {
            puts("codecdump: the speaker did not start");
        } else {
            esp_codec_dev_dump_reg(audio_speaker());
        }
    } else if (strcmp(command, "poke") == 0) {
        const int x = (argc > 1) ? atoi(argv[1]) : display_width() / 2;
        const int y = (argc > 2) ? atoi(argv[2]) : display_height() / 2;
        face_app_poke(x, y);
        printf("reacted as if touched at %d, %d\n", x, y);
    } else if (strcmp(command, "caminfo") == 0) {
        camera_report();
    } else if (strcmp(command, "photo") == 0) {
        int width = (argc > 1) ? atoi(argv[1]) : 1288;
        int height = (argc > 2) ? atoi(argv[2]) : 728;
        uint8_t *picture = NULL;
        size_t bytes = 0;
        const int64_t started = esp_timer_get_time();
        const esp_err_t err = camera_take_jpeg(&picture, &bytes, &width, &height);
        if (err != ESP_OK) {
            printf("photo: the camera did not deliver: %s\n", esp_err_to_name(err));
        } else {
            printf("photo: %d x %d, %u bytes of JPEG in %" PRId64 " ms\n", width, height,
                   (unsigned)bytes, (esp_timer_get_time() - started) / 1000);
            char *text = malloc(bytes * 4 / 3 + 8);
            if (text != NULL) {
                size_t text_bytes = 0;
                if (mbedtls_base64_encode((unsigned char *)text, bytes * 4 / 3 + 8, &text_bytes, picture,
                                          bytes) == 0) {
                    printf("PHOTO_BEGIN %u\n", (unsigned)bytes);
                    print_lines(text, text_bytes);
                    printf("PHOTO_END\n");
                }
                free(text);
            }
            free(picture);
        }
    } else if (strcmp(command, "tone") == 0) {
        const int frequency = (argc > 1) ? atoi(argv[1]) : 440;
        const int milliseconds = (argc > 2) ? atoi(argv[2]) : 300;
        if (audio_init() != ESP_OK) {
            puts("tone: the speaker did not start");
        } else {
            const int64_t started = esp_timer_get_time();
            const esp_err_t err = audio_play_tone(frequency, milliseconds);
            const int64_t took = (esp_timer_get_time() - started) / 1000;
            printf("tone %d Hz for %d ms: %s, and handing it over took %" PRId64 " ms\n", frequency,
                   milliseconds, (err == ESP_OK) ? "accepted" : esp_err_to_name(err), took);
        }
    } else if (strcmp(command, "chime") == 0) {
        if (argc < 2) {
            puts("usage: chime NAME");
        } else if (audio_init() != ESP_OK) {
            puts("chime: the speaker did not start");
        } else {
            const esp_err_t err = audio_play_expression(argv[1]);
            if (err == ESP_ERR_NOT_FOUND) {
                printf("no chime named \"%s\" (type faces for the list)\n", argv[1]);
            } else if (err != ESP_OK) {
                printf("chime: failed: %s\n", esp_err_to_name(err));
            } else {
                printf("ok chime %s\n", argv[1]);
            }
        }
    } else if (strcmp(command, "volume") == 0 && *argument) {
        const int percent = atoi(argument);
        if (audio_init() != ESP_OK) {
            puts("volume: the speaker did not start");
        } else {
            audio_set_volume(percent);
            face_app_set_volume_pref(percent, true);
            printf("volume %d\n", percent);
        }
    } else if (strcmp(command, "mic") == 0) {
        mic_capture((argc > 1) ? atoi(argv[1]) : 500);
    } else if (strcmp(command, "say") == 0 && argc > 1) {
        char msg[220] = { 0 };
        size_t w = 0;
        for (int i = 1; i < argc && w + 2 < sizeof(msg); i++) {
            w += (size_t)snprintf(msg + w, sizeof(msg) - w, "%s%s", i == 1 ? "" : " ", argv[i]);
        }
        face_app_say(msg, 5000, FACE_TEXT_BUBBLE, NULL, true);
        printf("ok say %s\n", msg);
    } else if (strcmp(command, "cleartext") == 0) {
        face_app_clear_text();
        puts("ok cleartext");
    } else if (strcmp(command, "clearmedia") == 0) {
        media_player_clear("cleared");
        puts("ok clearmedia");
    } else if (strcmp(command, "pack") == 0) {
        if (strcmp(argument, "reset") == 0) {
            (void)face_app_reset_pack();
            puts("ok pack reset");
        } else {
            char *sum = malloc(2048);
            if (sum != NULL && face_app_get_pack_summary(sum, 2048) > 0) {
                puts(sum);
            } else {
                puts("pack: unavailable");
            }
            free(sum);
        }
    } else if (strcmp(command, "animate") == 0 && argc > 1) {
        const int loops = (argc > 2) ? atoi(argv[2]) : -1;
        if (face_app_animate(argv[1], loops) == 0) {
            printf("ok animate %s\n", argv[1]);
        } else {
            printf("no animation named \"%s\" (type anims for the list)\n", argv[1]);
        }
    } else if (strcmp(command, "anims") == 0) {
        char *list = malloc(768);
        if (list != NULL && face_app_animation_list_json(list, 768) > 0) {
            printf("anims: %s\n", list);
        } else {
            puts("anims: []");
        }
        free(list);
    } else if (strcmp(command, "stopanim") == 0) {
        face_app_stop_anim();
        puts("ok stopanim");
    } else if (strcmp(command, "eth") == 0) {
        net_print_eth();
    } else if (strcmp(command, "clock") == 0) {
        net_print_clock();
    } else if (strcmp(command, "sd") == 0) {
        if (strcmp(argument, "mount") == 0) {
            printf("sd mount: %s\n", esp_err_to_name(sd_mount()));
        } else if (strcmp(argument, "unmount") == 0) {
            sd_unmount();
            puts("sd unmounted");
        } else if (strcmp(argument, "ls") == 0) {
            char *list = malloc(2048);
            if (list != NULL) {
                (void)sd_list_json((argc > 2) ? argv[2] : "/", list, 2048);
                puts(list);
                free(list);
            } else {
                puts("[]");
            }
        } else if (strcmp(argument, "savephoto") == 0) {
            int w0 = 1288, h0 = 728;
            uint8_t *jpg = NULL;
            size_t jlen = 0;
            esp_err_t err = camera_take_jpeg(&jpg, &jlen, &w0, &h0);
            if (err == ESP_OK) err = sd_write_file((argc > 2) ? argv[2] : "photo.jpg", jpg, jlen);
            free(jpg);
            printf("sd savephoto: %s\n", esp_err_to_name(err));
        } else if (strcmp(argument, "saveshot") == 0) {
            uint8_t *jpg = NULL;
            size_t jlen = 0;
            esp_err_t err = display_screenshot_jpeg(&jpg, &jlen);
            if (err == ESP_OK) err = sd_write_file((argc > 2) ? argv[2] : "screen.jpg", jpg, jlen);
            free(jpg);
            printf("sd saveshot: %s\n", esp_err_to_name(err));
        } else {
            sd_info_t info;
            sd_get_info(&info);
            printf("sd: %s (%s, %lu MB total, %lu MB free)\n",
                   info.mounted ? "mounted" : "not mounted",
                   info.name[0] ? info.name : "-",
                   (unsigned long)info.total_mb, (unsigned long)info.free_mb);
        }
    } else if (strcmp(command, "timeout") == 0) {
        if (argc > 1) {
            uint32_t sec = (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "0") == 0)
                               ? 0u
                               : (uint32_t)atoi(argv[1]);
            face_app_set_screen_timeout(sec, true);
        }
        printf("timeout: %lu s\n", (unsigned long)face_app_get_screen_timeout());
    } else if (strcmp(command, "sleep") == 0) {
        face_app_sleep();
        puts("ok sleeping");
    } else if (strcmp(command, "wake") == 0) {
        face_app_wake();
        puts("ok awake");
    } else if (strcmp(command, "hud") == 0) {
        if (argc > 1) {
            face_app_set_hud_open(strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0 ||
                                  strcmp(argv[1], "open") == 0);
        }
        printf("hud: %s\n", face_app_is_hud_open() ? "open" : "closed");
    } else if (strcmp(command, "mirror") == 0) {
        bool target = !face_app_is_mirror();
        if (argc > 1) {
            if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0 || strcmp(argv[1], "true") == 0) {
                target = true;
            } else if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "0") == 0 || strcmp(argv[1], "false") == 0) {
                target = false;
            } else {
                puts("usage: mirror [on|off]");
                fflush(stdout);
                return;
            }
        }
        const esp_err_t err = face_app_set_mirror(target);
        if (err != ESP_OK) {
            printf("mirror: %s\n", esp_err_to_name(err));
        } else {
            printf("mirror: %s\n", face_app_is_mirror() ? "on" : "off");
        }
    } else if (strcmp(command, "stopspeak") == 0) {
        audio_stop_playback();
        puts("ok stopspeak");
    } else if (strcmp(command, "vision") == 0) {
        if (argc > 1 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
            const esp_err_t err = face_app_set_vision(strcmp(argv[1], "on") == 0, true, false);
            printf("vision: %s\n", esp_err_to_name(err));
        }
        bool en = false, ec = false, pres = false;
        float vx = 0, vy = 0, vc = 0;
        face_app_get_vision(&en, &ec, &pres, &vx, &vy, &vc);
        printf("vision: enabled=%s eye_contact=%s present=%s pos=(%.2f,%.2f) conf=%.2f\n",
               en ? "yes" : "no", ec ? "yes" : "no", pres ? "yes" : "no", vx, vy, vc);
    } else if (strcmp(command, "profile") == 0) {
        if (argc > 1) {
            if (face_app_set_personality(argv[1]) != 0) {
                puts("usage: profile [companion|playful|focused|zen|expressive]");
                fflush(stdout);
                return;
            }
        }
        printf("profile: %s\n", face_app_get_personality());
    } else if (strcmp(command, "agents") == 0) {
        if (argc > 1 && strcmp(argv[1], "clear") == 0) {
            face_app_clear_agents();
        }
        char *aj = malloc(2048);
        if (aj != NULL) {
            (void)face_app_agent_status_json(aj, 2048);
            puts(aj);
            free(aj);
        } else {
            puts("{}");
        }
    } else if (strcmp(command, "voice") == 0) {
        net_voice_stats_t vs;
        net_voice_get_stats(&vs);
        printf("voice: port=%d active=%s ref=%s gen=%u rx=%u tx=%u stale=%u under=%u over=%u barge=%u\n",
               vs.port, vs.active ? "yes" : "no", vs.ref_enabled ? "yes" : "no",
               (unsigned)vs.gen, (unsigned)vs.rx_frames, (unsigned)vs.tx_frames,
               (unsigned)vs.stale_dropped, (unsigned)vs.underruns, (unsigned)vs.overruns,
               (unsigned)vs.barge_ins);
    } else if (strcmp(command, "display") == 0) {
        if (argc > 1 && (strcmp(argv[1], "close") == 0 || strcmp(argv[1], "stop") == 0)) {
            display_stream_close();
            puts("ok display close");
        } else {
            display_stream_stats_t ds;
            display_stream_get_stats(&ds);
            printf("display: port=%d active=%s pip=%s dismiss=%s frames=%lu dropped=%lu size=%dx%d fps=%d caption=\"%s\"\n",
                   NET_DISPLAY_PORT, ds.active ? "yes" : "no", ds.pip ? "yes" : "no",
                   ds.dismiss_on_touch ? "yes" : "no", (unsigned long)ds.frames,
                   (unsigned long)ds.dropped, ds.width, ds.height, ds.fps, ds.caption);
        }
    } else if (strcmp(command, "prompt") == 0) {
        if (argc > 1 && strcmp(argv[1], "clear") == 0) {
            face_app_clear_prompt();
            puts("ok prompt clear");
        } else {
            char *pj = malloc(2048);
            if (pj != NULL && face_app_prompt_status_json(pj, 2048) > 0) {
                puts(pj);
            } else {
                puts("{\"active\":false}");
            }
            free(pj);
        }
    } else if (strcmp(command, "widget") == 0) {
        if (argc > 1 && strcmp(argv[1], "clear") == 0) {
            face_app_clear_widget();
            puts("ok widget clear");
        } else {
            char *wj = malloc(2048);
            if (wj != NULL && face_app_widget_status_json(wj, 2048) > 0) {
                puts(wj);
            } else {
                puts("{\"active\":false}");
            }
            free(wj);
        }
    } else if (strcmp(command, "mind") == 0) {
        if (argc > 1 && strcmp(argv[1], "clear") == 0) {
            face_app_mind_clear();
            puts("ok mind clear");
        } else {
            char *mj = heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (mj != NULL && face_app_mind_status_json(mj, 32768) > 0) {
                puts(mj);
            } else {
                puts("{\"active\":false}");
            }
            free(mj);
        }
    } else if (strcmp(command, "canvas") == 0) {
        if (argc > 1 && strcmp(argv[1], "clear") == 0) {
            face_app_canvas_clear();
            puts("ok canvas clear");
        } else if (argc > 1 && strcmp(argv[1], "draw") == 0) {
            (void)face_app_canvas_mutate(true, true, canvas_open_draw_cb, NULL);
            puts("ok canvas draw");
        } else {
            char *cj = malloc(1024);
            if (cj != NULL && face_app_canvas_status_json(cj, 1024) > 0) {
                puts(cj);
            } else {
                puts("{\"active\":false}");
            }
            free(cj);
        }
    } else if (strcmp(command, "synth") == 0) {
        if (argc > 1 && strcmp(argv[1], "stop") == 0) {
            audio_synth_stop();
            puts("ok synth stop");
        } else if (argc > 2 && strcmp(argv[1], "ambient") == 0) {
            const uint32_t ms = (argc > 3) ? (uint32_t)atoi(argv[3]) : 0u;
            printf("synth ambient: %s\n", esp_err_to_name(audio_synth_start_ambient(argv[2], ms)));
        } else if (argc > 1) {
            printf("synth motif: %s\n", esp_err_to_name(audio_synth_start_motif(argv[1])));
        } else {
            char *sj = malloc(256);
            if (sj != NULL && audio_synth_status_json(sj, 256) > 0) puts(sj);
            else puts("{\"active\":false}");
            free(sj);
        }
    } else if (strcmp(command, "sense") == 0) {
        if (argc > 2) {
            face_sense_cfg_patch_t p;
            memset(&p, 0, sizeof(p));
            const bool val = (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "1") == 0);
            if (strcmp(argv[1], "room_sync") == 0)      { p.has_room_sync = true; p.room_sync = val; }
            else if (strcmp(argv[1], "acoustic") == 0)  { p.has_acoustic = true; p.acoustic = val; }
            else if (strcmp(argv[1], "gestures") == 0)  { p.has_gestures = true; p.gestures = val; }
            else if (strcmp(argv[1], "palm") == 0)      { p.has_auto_pause_on_palm = true; p.auto_pause_on_palm = val; }
            printf("sense: %s\n", esp_err_to_name(face_app_set_sense(&p)));
        }
        char *sj = malloc(512);
        if (sj != NULL && face_app_sense_status_json(sj, 512) > 0) puts(sj);
        else puts("{}");
        free(sj);
    } else if (strcmp(command, "world") == 0) {
        if (argc > 1 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
            printf("world: %s\n", esp_err_to_name(face_app_set_world(true, strcmp(argv[1], "on") == 0, NULL, NULL)));
        } else if (argc > 2 && strcmp(argv[1], "scene") == 0) {
            printf("world scene: %s\n", esp_err_to_name(face_app_set_world(false, false, NULL, argv[2])));
        } else if (argc > 2 && strcmp(argv[1], "idle") == 0) {
            printf("world idle: %s\n", esp_err_to_name(face_app_set_world(false, false, argv[2], NULL)));
        }
        char *wj = malloc(384);
        if (wj != NULL && face_app_world_status_json(wj, 384) > 0) puts(wj);
        else puts("{}");
        free(wj);
    } else if (strcmp(command, "scrapbook") == 0) {
        if (argc > 1 && strcmp(argv[1], "pin") == 0) {
            uint8_t *jpg = NULL;
            size_t jlen = 0;
            esp_err_t err = display_screenshot_jpeg(&jpg, &jlen);
            char cid[32] = { 0 };
            if (err == ESP_OK && jpg != NULL) {
                err = scrapbook_pin((argc > 2) ? argv[2] : "Pinned", "", "happy", "screen",
                                    jpg, jlen, cid, sizeof(cid));
            }
            free(jpg);
            printf("scrapbook pin: %s (id=%s)\n", esp_err_to_name(err), cid);
        } else if (argc > 1 && strcmp(argv[1], "show") == 0) {
            const int idx = (argc > 2) ? atoi(argv[2]) : 0;
            printf("scrapbook show: %s\n", esp_err_to_name(face_app_scrapbook_show(idx)));
        } else if (argc > 1 && strcmp(argv[1], "clear") == 0) {
            face_app_scrapbook_close();
            puts("ok scrapbook clear");
        } else if (argc > 2 && strcmp(argv[1], "delete") == 0) {
            if (strcmp(argv[2], "all") == 0) {
                face_app_scrapbook_close();
                printf("scrapbook delete all: %s\n", esp_err_to_name(scrapbook_clear_all()));
            } else {
                printf("scrapbook delete: %s\n", esp_err_to_name(scrapbook_delete(argv[2])));
                face_app_scrapbook_clamp_after_delete();
            }
        } else {
            bool sh = false;
            int idx = 0;
            face_app_scrapbook_get_view(&sh, &idx);
            char *buf = heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (buf != NULL && scrapbook_list_json(buf, 32768, sh, idx) > 0) puts(buf);
            else puts("{}");
            free(buf);
        }
    } else if (strcmp(command, "hw") == 0) {
        char *buf = malloc(1536);
        if (buf != NULL) {
            const int n = (argc > 1 && strcmp(argv[1], "env") == 0)
                              ? hw_expand_env_json(buf, 1536)
                              : hw_expand_status_json(buf, 1536);
            if (n > 0) puts(buf);
            else puts("{}");
            free(buf);
        }
    } else if (strcmp(command, "battery") == 0) {
        battery_sample_now();
        battery_info_t bi;
        battery_get_info(&bi);
        printf("battery: present=%s voltage_mv=%d instant_mv=%d percent=%d charging=%s raw=%d adc_mv=%d cali=%s rtc_retained=%s boot_epoch=%" PRId64 " ext_rtc=%s(0x%02x) rtc_vlf=%s rtc_epoch=%" PRId64 "\n",
               bi.present ? "yes" : "no", bi.voltage_mv, bi.instant_mv, bi.percent,
               bi.charging ? "yes" : "no", bi.raw, bi.adc_mv,
               bi.cali_ok ? "curve" : "linear",
               bi.rtc_retained_at_boot ? "yes" : "no", bi.boot_epoch,
               bi.rtc_chip[0] ? bi.rtc_chip : "none", bi.rtc_addr,
               bi.rtc_vlf ? "yes" : "no", bi.rtc_epoch);
    } else if (strcmp(command, "launcher") == 0) {
        if (argc > 1 && strcmp(argv[1], "on") == 0) {
            printf("launcher on: %s\n", esp_err_to_name(face_app_launcher_open(true)));
        } else if (argc > 1 && strcmp(argv[1], "off") == 0) {
            printf("launcher off: %s\n", esp_err_to_name(face_app_launcher_open(false)));
        } else if (argc > 2 && strcmp(argv[1], "launch") == 0) {
            printf("launcher launch %s: %s\n", argv[2],
                   esp_err_to_name(face_app_launcher_launch(argv[2])));
        }
        char *lj = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (lj != NULL) {
            if (face_app_launcher_status_json(lj, 8192) > 0) puts(lj);
            else puts("{}");
            free(lj);
        }
    } else if (strcmp(command, "ruview") == 0) {
        if (argc > 1 && strcmp(argv[1], "on") == 0) {
            printf("ruview on: %s\n", esp_err_to_name(face_app_ruview_set(
                true, true, true, true, true, true, true, true, 20, false, false, false, false, false, true, false)));
        } else if (argc > 1 && strcmp(argv[1], "off") == 0) {
            face_app_ruview_clear(true);
            puts("ruview off");
        } else if (argc > 1 && strcmp(argv[1], "sense") == 0) {
            printf("ruview sense: %s\n", esp_err_to_name(face_app_ruview_set(
                false, false, true, true, true, true, true, true, 20, false, false, false, false, false, true, false)));
        } else if (argc > 1 && strcmp(argv[1], "stop") == 0) {
            printf("ruview stop: %s\n", esp_err_to_name(face_app_ruview_set(
                false, false, true, false, false, false, false, false, 0, false, false, false, false, false, true, false)));
        } else if (argc > 1 && strcmp(argv[1], "3d") == 0) {
            printf("ruview 3d: %s\n", esp_err_to_name(face_app_ruview_set(
                false, false, false, false, false, false, false, false, 0, false, false, false, false, true, true, false)));
        } else if (argc > 1 && strcmp(argv[1], "2d") == 0) {
            printf("ruview 2d: %s\n", esp_err_to_name(face_app_ruview_set(
                false, false, false, false, false, false, false, false, 0, false, false, false, false, true, false, false)));
        } else if (argc > 1 && strcmp(argv[1], "recal") == 0) {
            printf("ruview recal: %s\n", esp_err_to_name(face_app_ruview_set(
                false, false, false, false, false, false, false, false, 0, false, false, false, false, false, true, true)));
        } else if (argc > 1 && strcmp(argv[1], "c6") == 0) {
            char *cb = malloc(512);
            if (cb != NULL && ruview_bridge_c6_status_json(cb, 512) == ESP_OK) puts(cb);
            else puts("{}");
            free(cb);
        }
        char *rb = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (rb != NULL) {
            if (face_app_ruview_status_json(rb, 4096) > 0) puts(rb);
            else puts("{}");
            free(rb);
        }
    } else if (strcmp(command, "auth") == 0) {
        if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
            (void)net_auth_clear();
            puts("auth disabled");
        } else if (argc >= 3 && strcmp(argv[1], "set") == 0) {
            const esp_err_t err = net_auth_set_token(argv[2]);
            printf("auth set: %s\n", esp_err_to_name(err));
        } else {
            printf("auth: %s\n", net_auth_is_enabled() ? "enabled" : "disabled");
        }
    } else if (strcmp(command, "i2c") == 0) {
        i2c_scan();
    } else if (strcmp(command, "touch") == 0) {
        touch_read();
    } else if (strcmp(command, "info") == 0) {
        print_info();
    } else if (strcmp(command, "help") == 0) {
        print_help();
    } else if (argc == 1 && face_app_express(command, 1.0f, 0, false) == 0) {
        printf("ok face %s\n", command);
    } else {
        printf("unknown command \"%s\"; type help\n", command);
    }
    fflush(stdout);
}

#define PLAYWAV_MAX_BYTES (512 * 1024)

static void console_task(void *argument)
{
    (void)argument;
    const size_t line_cap = 1024;
    char *line = malloc(line_cap);
    if (line == NULL) {
        ESP_LOGE(TAG, "console: out of memory");
        vTaskDelete(NULL);
        return;
    }
    size_t used = 0;
    bool in_playwav = false;
    char *wav_b64 = NULL;
    size_t wav_b64_cap = 0;
    size_t wav_b64_len = 0;
    printf("\nface ready. Type help for commands.\n");
    while (true) {
        /* Wait for input from the USB cable. A line ends with a newline or a return. */
        char chunk[64];
        const int received = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), portMAX_DELAY);
        for (int i = 0; i < received; i++) {
            const char c = chunk[i];
            if (c == '\n' || c == '\r') {
                if (used > 0) {
                    line[used] = '\0';
                    used = 0;
                    if (in_playwav) {
                        if (strcmp(line, "PLAY_END") == 0) {
                            in_playwav = false;
                            if (wav_b64 == NULL || wav_b64_len == 0) {
                                puts("playwav: empty or out of memory");
                            } else {
                                const size_t raw_cap = (wav_b64_len * 3) / 4 + 4;
                                uint8_t *raw = heap_caps_malloc(raw_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                                if (raw == NULL) {
                                    raw = malloc(raw_cap);
                                }
                                if (raw == NULL) {
                                    puts("playwav: no memory for decoded audio");
                                } else {
                                    size_t raw_len = 0;
                                    const int rc = mbedtls_base64_decode(
                                        raw, raw_cap, &raw_len, (const unsigned char *)wav_b64,
                                        wav_b64_len);
                                    if (rc != 0) {
                                        printf("playwav: base64 decode failed (%d, %u chars)\n", rc,
                                               (unsigned)wav_b64_len);
                                    } else {
                                        const esp_err_t err = audio_play_wav(raw, raw_len);
                                        if (err == ESP_OK) {
                                            printf("ok playwav %u\n", (unsigned)raw_len);
                                        } else {
                                            printf("playwav: %s\n", esp_err_to_name(err));
                                        }
                                    }
                                    free(raw);
                                }
                            }
                            free(wav_b64);
                            wav_b64 = NULL;
                            wav_b64_cap = 0;
                            wav_b64_len = 0;
                            fflush(stdout);
                        } else if (wav_b64 != NULL) {
                            const size_t n = strlen(line);
                            if (wav_b64_len + n < wav_b64_cap) {
                                memcpy(wav_b64 + wav_b64_len, line, n);
                                wav_b64_len += n;
                            }
                        }
                    } else if (strncmp(line, "playwav ", 8) == 0) {
                        const long expected = strtol(line + 8, NULL, 10);
                        if (expected <= 0 || expected > PLAYWAV_MAX_BYTES) {
                            printf("playwav: size must be 1..%d bytes\n", PLAYWAV_MAX_BYTES);
                            fflush(stdout);
                        } else {
                            wav_b64_cap = (size_t)((expected + 2) / 3) * 4 + 16;
                            wav_b64 = heap_caps_malloc(wav_b64_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                            if (wav_b64 == NULL) {
                                wav_b64 = malloc(wav_b64_cap);
                            }
                            wav_b64_len = 0;
                            in_playwav = true;
                            if (wav_b64 == NULL) {
                                puts("playwav: no memory for buffer");
                                fflush(stdout);
                            }
                        }
                    } else {
                        const char *p = line;
                        while (*p == ' ' || *p == '\t') p++;
                        if (*p == '{') {
                            bool should_reboot = false;
                            char *reply = cmd_dispatch_json(p, strlen(p), &should_reboot);
                            if (reply != NULL) {
                                fputs(reply, stdout);
                                fflush(stdout);
                                free(reply);
                            }
                            if (should_reboot) {
                                vTaskDelay(pdMS_TO_TICKS(200));
                                esp_restart();
                            }
                        } else {
                            handle(line);
                        }
                    }
                }
            } else if (used < line_cap - 1) {
                line[used++] = c;
            }
        }
    }
}

#if CONFIG_IDF_TARGET_ESP32P4
/* Work around ESP32-P4 L1 D-cache arbiter livelock (espressif/esp-idf#19369 /
 * IDFGH-18624): ESP-IDF v6.1.1's cache_hal_init() sets l1_dcache_undef_op = 2
 * (random arbitration), which can livelock CPU0 during early task-stack memset
 * while CPU1 spins waiting for FreeRTOS, causing a DBUS timeout Store access
 * fault (MCAUSE=7) and OTA PENDING_VERIFY rollback. Reset only L1 D-cache to
 * mode 0 (round-robin) before CPU1 starts; keep L1 I-cache and L2 at mode 2. */
__attribute__((constructor(101))) static void esp32p4_fix_l1_dcache_arbiter(void)
{
    cache_ll_preload_set_strategy(CACHE_LL_LEVEL_INT_MEM, CACHE_TYPE_DATA,
                                  CACHE_LL_ID_ALL, CACHE_LL_PRELOAD_UNTIL_FETCH_DONE);
}
#endif

void app_main(void)
{
    battery_note_boot_rtc();
    (void)ext_rtc_init_and_sync_system();
    (void)battery_init();
    cmd_dispatch_init();
#if CONFIG_IDF_TARGET_ESP32P4
    ESP_LOGI(TAG, "cache arbiter modes: L1D=%u L1I=%u L2=%u (IDFGH-18624 workaround)",
             (unsigned)CACHE.l1_dcache_ctrl.l1_dcache_undef_op,
             (unsigned)CACHE.l1_icache_ctrl.l1_icache_undef_op,
             (unsigned)CACHE.l2_cache_ctrl.l2_cache_undef_op);
#endif
    /* Must run BEFORE esp_ota_mark_app_valid_cancel_rollback(). */
    net_check_ota_rollback_self_test();
    (void)pack_storage_init();
    (void)media_player_init();
    (void)sd_mount(); /* non-fatal if no card is slotted */
    (void)scrapbook_init();
    (void)hw_expand_init(); /* strictly no-op when opt-in expansion is disabled */

#ifdef FACE_WITHOUT_DISPLAY
    ESP_LOGW(TAG, "screen and face switched off for a test");
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "no-display build marked valid");
    }
#else
    /* A screen that does not start must not leave the board restarting for
     * ever with no way to find out why: the console stays available, and the
     * screentest and panel commands can be used to look. Pending OTA images
     * are only confirmed by face_app's boot health gate after real frames
     * reach the glass (F06). */
    const esp_err_t screen = display_init();
    if (screen != ESP_OK) {
        ESP_LOGE(TAG, "the screen did not start: %s", esp_err_to_name(screen));
        ESP_LOGE(TAG, "the face cannot run; try screentest and panel");
    } else {
        ESP_LOGI(TAG, "screen on, starting the face");
        const esp_err_t face = face_app_start();
        if (face != ESP_OK) {
            ESP_LOGE(TAG, "the face did not start: %s", esp_err_to_name(face));
        }
    }
#endif
    /* ESP-IDF v6.1 does not install the USB console driver on its own. Output
     * works without it, but input never arrives, and reading crashes. This call
     * installs the driver. See docs/06-troubleshooting.md. */
    ESP_ERROR_CHECK(esp_stdio_install_io_driver());
    xTaskCreate(console_task, "console", 16384, NULL, 5, NULL);

    /* Auto-connect to saved Wi-Fi in the background and start TCP/HTTP/WS/mDNS. */
    net_init_and_autoconnect();
}
