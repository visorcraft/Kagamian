/* Sound for the face. See audio.h. */
#include "audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp32_p4_function_ev_board.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sd_storage.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TAG "audio"

/* The bus carries two 16-bit slots in every frame, which is what the sound
 * chip expects. The samples made here are put in both slots. */
#define AUDIO_CHANNELS 2

static int s_volume = AUDIO_DEFAULT_VOLUME;
static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx;
static const audio_codec_data_if_t *s_data_if;
static esp_codec_dev_handle_t s_speaker;
static esp_codec_dev_handle_t s_microphone;
static portMUX_TYPE s_audio_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_audio_init_lock;
static SemaphoreHandle_t s_audio_lock; /* TX speaker lock */
static SemaphoreHandle_t s_mic_lock;   /* RX microphone lock (independent of TX) */
static volatile int s_mic_active_count;
static volatile bool s_duplex_active;
static QueueHandle_t s_fx_queue;
static QueueHandle_t s_wav_queue;
static audio_level_cb_t s_level_cb;
static uint32_t s_playback_gen;
static uint32_t s_cancel_gen;

typedef struct {
    uint8_t *buf;
    size_t len;
    uint32_t gen;
} audio_wav_job_t;

static volatile bool s_rec_active;
static volatile bool s_rec_stop_req;
static bool s_rec_stopping;
static int s_sync_rec_count;
static int s_sense_in_read;
static int s_mic_priority_waiters;
static uint32_t s_rec_gen;
static TaskHandle_t s_rec_task;
static SemaphoreHandle_t s_rec_ctrl_lock;
static SemaphoreHandle_t s_rec_done_sem;
static uint8_t *s_rec_wav;
static size_t s_rec_samples;
static size_t s_rec_max_samples;
static esp_err_t s_rec_err;

/* M25: Procedural synth state (lazily allocated in PSRAM while playing, 0 B idle). */
static SemaphoreHandle_t s_synth_ctrl_lock; /* serializes launch/join control transactions (R2-M28-M5) */
static SemaphoreHandle_t s_synth_lock;
static SemaphoreHandle_t s_synth_done_sem;
static face_synth_t *s_synth;
static TaskHandle_t s_synth_task;
static volatile bool s_synth_active;
static volatile bool s_synth_stop_req;
static uint32_t s_synth_gen;
static uint32_t s_synth_stop_gen;

static uint32_t playback_begin_job(void)
{
    uint32_t gen;
    portENTER_CRITICAL(&s_audio_mux);
    s_cancel_gen = s_playback_gen;
    gen = ++s_playback_gen;
    portEXIT_CRITICAL(&s_audio_mux);
    return gen;
}

static bool playback_is_cancelled(uint32_t my_gen)
{
    if (s_duplex_active) return true;
    uint32_t cg, pg;
    portENTER_CRITICAL(&s_audio_mux);
    cg = s_cancel_gen;
    pg = s_playback_gen;
    portEXIT_CRITICAL(&s_audio_mux);
    return (int32_t)(cg - my_gen) >= 0 || my_gen != pg;
}

static void ensure_audio_sem(SemaphoreHandle_t *slot, bool is_mutex)
{
    if (*slot != NULL) return;
    SemaphoreHandle_t h = is_mutex ? xSemaphoreCreateMutex() : xSemaphoreCreateBinary();
    if (h == NULL) return;
    portENTER_CRITICAL(&s_audio_mux);
    if (*slot == NULL) {
        *slot = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_audio_mux);
    if (h != NULL) {
        vSemaphoreDelete(h);
    }
}

static bool ensure_audio_locks(void)
{
    ensure_audio_sem(&s_audio_init_lock, true);
    ensure_audio_sem(&s_audio_lock, true);
    ensure_audio_sem(&s_mic_lock, true);
    ensure_audio_sem(&s_rec_ctrl_lock, true);
    ensure_audio_sem(&s_rec_done_sem, false);
    ensure_audio_sem(&s_synth_ctrl_lock, true);
    ensure_audio_sem(&s_synth_lock, true);
    ensure_audio_sem(&s_synth_done_sem, false);
    return s_audio_init_lock != NULL && s_audio_lock != NULL &&
           s_mic_lock != NULL && s_rec_ctrl_lock != NULL &&
           s_rec_done_sem != NULL && s_synth_ctrl_lock != NULL &&
           s_synth_lock != NULL && s_synth_done_sem != NULL;
}

static void wait_yield_sense_locked(void)
{
    if (s_sense_in_read <= 0 || s_sync_rec_count != s_sense_in_read) {
        return;
    }
    s_mic_priority_waiters++;
    for (int i = 0; i < 20 && s_sense_in_read > 0; i++) {
        xSemaphoreGive(s_rec_ctrl_lock);
        vTaskDelay(pdMS_TO_TICKS(5));
        xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    }
    if (s_mic_priority_waiters > 0) {
        s_mic_priority_waiters--;
    }
}

static void mic_active_inc(void)
{
    portENTER_CRITICAL(&s_audio_mux);
    s_mic_active_count++;
    portEXIT_CRITICAL(&s_audio_mux);
}

static void mic_active_dec(void)
{
    portENTER_CRITICAL(&s_audio_mux);
    if (s_mic_active_count > 0) s_mic_active_count--;
    portEXIT_CRITICAL(&s_audio_mux);
}

bool audio_mic_is_active(void)
{
    return s_mic_active_count > 0;
}

void audio_mic_badge_acquire(void)
{
    mic_active_inc();
}

void audio_mic_badge_release(void)
{
    mic_active_dec();
}

esp_err_t audio_read_sense_chunk(int16_t *mono_out, size_t frames, int *slot_hint)
{
    if (mono_out == NULL || frames == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_microphone == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ensure_audio_locks()) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    if (s_duplex_active || s_rec_active || s_rec_task != NULL || s_rec_stopping ||
        s_sync_rec_count > 0 || s_mic_priority_waiters > 0) {
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_sync_rec_count++;
    s_sense_in_read++;
    xSemaphoreGive(s_rec_ctrl_lock);

    enum { CHUNK = 128 };
    int16_t stereo[CHUNK * AUDIO_CHANNELS];
    size_t done = 0;
    int pick = (slot_hint != NULL) ? *slot_hint : -1;
    esp_err_t err = ESP_OK;

    if (xSemaphoreTake(s_mic_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        while (done < frames && !s_duplex_active && s_mic_priority_waiters == 0) {
            const size_t n = (frames - done < CHUNK) ? (frames - done) : CHUNK;
            const int bytes = (int)(n * AUDIO_CHANNELS * sizeof(int16_t));
            if (esp_codec_dev_read(s_microphone, (uint8_t *)stereo, bytes) != ESP_CODEC_DEV_OK) {
                err = ESP_FAIL;
                break;
            }
            if (pick < 0) {
                long long left = 0, right = 0;
                for (size_t i = 0; i < n; i++) {
                    left += (long long)stereo[i * AUDIO_CHANNELS] * stereo[i * AUDIO_CHANNELS];
                    right += (long long)stereo[i * AUDIO_CHANNELS + 1] * stereo[i * AUDIO_CHANNELS + 1];
                }
                if (left > 0 || right > 0) pick = (right > left) ? 1 : 0;
            }
            const int slot = (pick >= 0) ? pick : 0;
            for (size_t i = 0; i < n; i++) {
                mono_out[done + i] = stereo[i * AUDIO_CHANNELS + slot];
            }
            done += n;
        }
        xSemaphoreGive(s_mic_lock);
        if (err == ESP_OK && done < frames) {
            err = ESP_ERR_INVALID_STATE;
        }
    }

    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    if (s_sense_in_read > 0) s_sense_in_read--;
    if (s_sync_rec_count > 0) s_sync_rec_count--;
    xSemaphoreGive(s_rec_ctrl_lock);

    if (err == ESP_OK && slot_hint != NULL && pick >= 0) {
        *slot_hint = pick;
    }
    return err;
}

void audio_notify_level(float level)
{
    if (s_level_cb != NULL) {
        s_level_cb(level);
    }
}

void audio_set_level_callback(audio_level_cb_t cb)
{
    s_level_cb = cb;
}

int audio_get_volume(void)
{
    return s_volume;
}

static esp_err_t open_codec(esp_codec_dev_handle_t codec)
{
    esp_codec_dev_sample_info_t format = {
        .bits_per_sample = 16,
        .channel = AUDIO_CHANNELS,
        .channel_mask = 0,
        .sample_rate = AUDIO_SAMPLE_RATE,
        .mclk_multiple = 0,
    };
    return (esp_codec_dev_open(codec, &format) == ESP_CODEC_DEV_OK) ? ESP_OK : ESP_FAIL;
}

/* The bus. Both channels are given the same pins, which is what makes the
 * driver join them into one bus with the second taking its clocks from the
 * first. The board package does the same; the handles are kept here because
 * the diagnostic commands write to the bus directly. */
static esp_err_t start_bus(void)
{
    if (s_data_if != NULL && s_tx != NULL && s_rx != NULL) {
        return ESP_OK;
    }
    const esp_err_t ldo_err = board_ensure_ldo4_3v3();
    if (ldo_err != ESP_OK) {
        return ldo_err;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true; /* clear what was left in the buffers */
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no sound channels: %s", esp_err_to_name(err));
        return err;
    }

    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg =
            I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = AUDIO_I2S_DSIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err == ESP_OK) {
        err = i2s_channel_enable(s_tx);
    }
    if (err == ESP_OK) {
        err = i2s_channel_init_std_mode(s_rx, &std_cfg);
    }
    if (err == ESP_OK) {
        err = i2s_channel_enable(s_rx);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the sound bus did not start: %s", esp_err_to_name(err));
        return err;
    }

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = CONFIG_BSP_I2S_NUM,
        .tx_handle = s_tx,
        .rx_handle = s_rx,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (s_data_if == NULL) {
        ESP_LOGE(TAG, "no data path to the sound chip");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* The sound chip itself, reached over the board's I2C bus. */
static esp_codec_dev_handle_t make_codec(esp_codec_dev_type_t codec_mode,
                                         esp_codec_dev_type_t dev_type, int pa_pin)
{
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bsp_i2c_get_handle(),
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl_if == NULL) {
        ESP_LOGE(TAG, "no I2C path to the sound chip");
        return NULL;
    }

    const esp_codec_dev_hw_gain_t gain = {
        .pa_voltage = 5.0f,
        .codec_dac_voltage = 3.3f,
    };
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = codec_mode,
        .pa_pin = pa_pin,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&es8311_cfg);
    if (codec_if == NULL) {
        ESP_LOGE(TAG, "the sound chip driver did not start");
        return NULL;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = dev_type,
        .codec_if = codec_if,
        .data_if = s_data_if,
    };
    esp_codec_dev_handle_t dev = esp_codec_dev_new(&dev_cfg);
    if (dev == NULL) {
        ESP_LOGE(TAG, "esp_codec_dev_new failed");
    }
    return dev;
}

esp_err_t audio_init(void)
{
    if (!ensure_audio_locks()) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_audio_init_lock, portMAX_DELAY);
    if (s_speaker != NULL) {
        xSemaphoreGive(s_audio_init_lock);
        return ESP_OK;
    }
    if (bsp_i2c_init() != ESP_OK || start_bus() != ESP_OK) {
        xSemaphoreGive(s_audio_init_lock);
        return ESP_FAIL;
    }
    esp_codec_dev_handle_t spk = make_codec(ESP_CODEC_DEV_TYPE_OUT, ESP_CODEC_DEV_TYPE_IN_OUT, AUDIO_PA_GPIO);
    if (spk == NULL) {
        xSemaphoreGive(s_audio_init_lock);
        return ESP_FAIL;
    }
    if (open_codec(spk) != ESP_OK) {
        ESP_LOGE(TAG, "the speaker could not be opened");
        esp_codec_dev_delete(spk);
        xSemaphoreGive(s_audio_init_lock);
        return ESP_FAIL;
    }
    (void)esp_codec_dev_set_out_vol(spk, s_volume);
    s_speaker = spk;
    xSemaphoreGive(s_audio_init_lock);
    ESP_LOGI(TAG, "speaker ready at %d samples a second, %d slots a frame (vol=%d)",
             AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, s_volume);
    return ESP_OK;
}

esp_err_t audio_microphone_init(void)
{
    if (!ensure_audio_locks()) {
        return ESP_ERR_NO_MEM;
    }
    if (audio_init() != ESP_OK) {
        return ESP_FAIL;
    }
    xSemaphoreTake(s_audio_init_lock, portMAX_DELAY);
    if (s_microphone != NULL) {
        xSemaphoreGive(s_audio_init_lock);
        return ESP_OK;
    }
    /* Pass -1 for pa_pin: the speaker handle already owns GPIO11, and claiming
     * it again logs a conflict warning and toggles the amplifier during open. */
    esp_codec_dev_handle_t mic = make_codec(ESP_CODEC_DEV_WORK_MODE_BOTH, ESP_CODEC_DEV_TYPE_IN, -1);
    if (mic == NULL) {
        xSemaphoreGive(s_audio_init_lock);
        return ESP_FAIL;
    }
    /* The board package leaves the gain at nothing, which records silence. It
     * is set before opening, as the driver's own example does. */
    esp_codec_dev_set_in_gain(mic, 30.0f);
    if (open_codec(mic) != ESP_OK) {
        ESP_LOGE(TAG, "the microphone could not be opened");
        esp_codec_dev_delete(mic);
        xSemaphoreGive(s_audio_init_lock);
        return ESP_FAIL;
    }
    s_microphone = mic;
    if (s_speaker != NULL) {
        (void)esp_codec_dev_set_out_vol(s_speaker, s_volume);
    }
    xSemaphoreGive(s_audio_init_lock);
    ESP_LOGI(TAG, "microphone ready");
    return ESP_OK;
}

esp_err_t audio_play_tone(int frequency_hz, int milliseconds)
{
    if (s_speaker == NULL || s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (frequency_hz < 40) {
        frequency_hz = 40;
    }
    if (frequency_hz > 8000) {
        frequency_hz = 8000;
    }
    if (milliseconds < 20) {
        milliseconds = 20;
    }
    if (milliseconds > 3000) {
        milliseconds = 3000;
    }

    const size_t count = (size_t)((int64_t)AUDIO_SAMPLE_RATE * milliseconds / 1000);
    /* The codec may change the samples in place, so they must be writable. */
    int16_t *samples = malloc(count * AUDIO_CHANNELS * sizeof(int16_t));
    if (samples == NULL) {
        return ESP_ERR_NO_MEM;
    }
    /* A short fade at both ends, so the tone does not click. */
    const size_t fade = AUDIO_SAMPLE_RATE / 100;
    for (size_t i = 0; i < count; i++) {
        const float t = (float)i / (float)AUDIO_SAMPLE_RATE;
        float envelope = 1.0f;
        if (i < fade) {
            envelope = (float)i / (float)fade;
        } else if (count - i < fade) {
            envelope = (float)(count - i) / (float)fade;
        }
        const float wave = sinf(6.2831853f * (float)frequency_hz * t);
        const int16_t value = (int16_t)(wave * envelope * 12000.0f);
        for (int channel = 0; channel < AUDIO_CHANNELS; channel++) {
            samples[i * AUDIO_CHANNELS + channel] = value;
        }
    }
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    if (s_duplex_active) {
        xSemaphoreGive(s_audio_lock);
        free(samples);
        return ESP_ERR_INVALID_STATE;
    }
    const int written =
        esp_codec_dev_write(s_speaker, samples, (int)(count * AUDIO_CHANNELS * sizeof(int16_t)));
    xSemaphoreGive(s_audio_lock);
    free(samples);
    return (written == ESP_CODEC_DEV_OK) ? ESP_OK : ESP_FAIL;
}

esp_err_t audio_play_samples(int16_t *samples, size_t count)
{
    if (s_speaker == NULL || s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    /* One channel in, two slots out: the same sample in both. */
    int16_t *stereo = malloc(count * AUDIO_CHANNELS * sizeof(int16_t));
    if (stereo == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < count; i++) {
        for (int channel = 0; channel < AUDIO_CHANNELS; channel++) {
            stereo[i * AUDIO_CHANNELS + channel] = samples[i];
        }
    }
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    if (s_duplex_active) {
        xSemaphoreGive(s_audio_lock);
        free(stereo);
        return ESP_ERR_INVALID_STATE;
    }
    const int written =
        esp_codec_dev_write(s_speaker, stereo, (int)(count * AUDIO_CHANNELS * sizeof(int16_t)));
    xSemaphoreGive(s_audio_lock);
    free(stereo);
    return (written == ESP_CODEC_DEV_OK) ? ESP_OK : ESP_FAIL;
}

esp_err_t audio_record(int16_t *samples, size_t count)
{
    if (s_microphone == NULL || samples == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (count == 0) {
        return ESP_OK;
    }
    if (!ensure_audio_locks()) {
        return ESP_ERR_NO_MEM;
    }
    /* Coordinate synchronous capture admission atomically with duplex/PTT (R2-M1). */
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    wait_yield_sense_locked();
    if (s_duplex_active || s_rec_active || s_rec_task != NULL || s_rec_stopping ||
        s_sync_rec_count > 0) {
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_sync_rec_count++;
    xSemaphoreGive(s_rec_ctrl_lock);

    /* Fixed 256-frame (1024 B) stereo scratch buffer: memory stays O(1)
     * regardless of recording duration (F35). */
    enum { CHUNK_FRAMES = 256 };
    int16_t stereo[CHUNK_FRAMES * AUDIO_CHANNELS];
    size_t done = 0;
    int first = 1;
    int pick = -1;
    esp_err_t err = ESP_OK;
    mic_active_inc();
    xSemaphoreTake(s_mic_lock, portMAX_DELAY);
    if (s_duplex_active) {
        err = ESP_ERR_INVALID_STATE;
    }
    while (err == ESP_OK && done < count) {
        const size_t frames = (count - done < CHUNK_FRAMES) ? (count - done) : CHUNK_FRAMES;
        const int bytes = (int)(frames * AUDIO_CHANNELS * sizeof(int16_t));
        if (esp_codec_dev_read(s_microphone, (uint8_t *)stereo, bytes) != ESP_CODEC_DEV_OK) {
            err = ESP_FAIL;
            break;
        }
        if (first) {
            first = 0;
            continue; /* discard initial stale DMA chunk */
        }
        if (pick < 0) {
            long long left = 0, right = 0;
            for (size_t i = 0; i < frames; i++) {
                left += (long long)stereo[i * AUDIO_CHANNELS] * stereo[i * AUDIO_CHANNELS];
                right += (long long)stereo[i * AUDIO_CHANNELS + 1] * stereo[i * AUDIO_CHANNELS + 1];
            }
            if (left > 0 || right > 0) {
                pick = (right > left) ? 1 : 0;
            }
        }
        const int slot = (pick >= 0) ? pick : 0;
        for (size_t i = 0; i < frames; i++) {
            samples[done + i] = stereo[i * AUDIO_CHANNELS + slot];
        }
        done += frames;
    }
    xSemaphoreGive(s_mic_lock);
    mic_active_dec();
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    if (s_sync_rec_count > 0) s_sync_rec_count--;
    xSemaphoreGive(s_rec_ctrl_lock);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "microphone captured %u samples on slot %d", (unsigned)count, (pick >= 0) ? pick : 0);
    }
    return err;
}

esp_codec_dev_handle_t audio_speaker(void)
{
    return s_speaker;
}

i2s_chan_handle_t audio_tx_channel(void)
{
    return s_tx;
}

i2s_chan_handle_t audio_rx_channel(void)
{
    return s_rx;
}

esp_err_t audio_set_microphone_gain(float decibels)
{
    if (s_microphone == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return (esp_codec_dev_set_in_gain(s_microphone, decibels) == ESP_CODEC_DEV_OK) ? ESP_OK
                                                                                  : ESP_FAIL;
}

esp_err_t audio_set_volume(int percent)
{
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    if (s_speaker == NULL) {
        s_volume = percent;
        return ESP_OK;
    }
    if (esp_codec_dev_set_out_vol(s_speaker, percent) != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    s_volume = percent;
    return ESP_OK;
}

/* ---- Expression chimes and WAV playback ---- */

typedef struct {
    float start_hz;
    float end_hz;
    int ms;
    float amp;
    float harmonic; /* blend of 2nd harmonic, 0..0.5 */
} audio_note_t;

typedef struct {
    const char *name;
    int count;
    audio_note_t notes[4];
} audio_chime_t;

static const audio_chime_t EXPRESSION_CHIMES[] = {
    { "neutral",     1, { { 440, 440, 90, 0.16f, 0.0f } } },
    { "happy",       2, { { 523, 523, 90, 0.28f, 0.15f }, { 659, 659, 130, 0.30f, 0.18f } } },
    { "joy",         3, { { 523, 523, 75, 0.28f, 0.18f }, { 659, 659, 75, 0.30f, 0.20f }, { 784, 1047, 160, 0.32f, 0.22f } } },
    { "surprised",   2, { { 360, 880, 110, 0.30f, 0.12f }, { 920, 980, 70, 0.24f, 0.08f } } },
    { "thinking",    2, { { 392, 392, 95, 0.20f, 0.05f }, { 466, 466, 130, 0.20f, 0.05f } } },
    { "curious",     2, { { 440, 554, 100, 0.24f, 0.10f }, { 587, 740, 120, 0.26f, 0.10f } } },
    { "confused",    2, { { 466, 370, 120, 0.24f, 0.08f }, { 370, 523, 130, 0.24f, 0.08f } } },
    { "sad",         2, { { 392, 349, 160, 0.22f, 0.0f }, { 330, 262, 220, 0.20f, 0.0f } } },
    { "crying",      3, { { 415, 349, 140, 0.22f, 0.05f }, { 330, 294, 140, 0.20f, 0.05f }, { 294, 220, 190, 0.18f, 0.0f } } },
    { "angry",       2, { { 220, 165, 110, 0.34f, 0.38f }, { 196, 131, 160, 0.36f, 0.42f } } },
    { "sleepy",      2, { { 330, 294, 190, 0.16f, 0.0f }, { 262, 196, 260, 0.14f, 0.0f } } },
    { "love",        3, { { 523, 523, 95, 0.26f, 0.12f }, { 659, 659, 95, 0.28f, 0.14f }, { 784, 784, 180, 0.30f, 0.16f } } },
    { "mischievous", 3, { { 440, 440, 75, 0.24f, 0.20f }, { 466, 466, 75, 0.24f, 0.20f }, { 659, 784, 110, 0.28f, 0.25f } } },
    { "unamused",    2, { { 294, 294, 120, 0.20f, 0.10f }, { 262, 247, 170, 0.18f, 0.08f } } },
    { "starstruck",  4, { { 587, 587, 70, 0.26f, 0.22f }, { 784, 784, 70, 0.28f, 0.24f }, { 988, 988, 70, 0.30f, 0.26f }, { 1175, 1319, 150, 0.30f, 0.22f } } },
};

static const audio_chime_t *find_chime(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    const size_t n = sizeof(EXPRESSION_CHIMES) / sizeof(EXPRESSION_CHIMES[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(EXPRESSION_CHIMES[i].name, name) == 0) {
            return &EXPRESSION_CHIMES[i];
        }
    }
    return NULL;
}

esp_err_t audio_play_expression(const char *name)
{
    if (s_speaker == NULL || s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    const audio_chime_t *chime = find_chime(name);
    if (chime == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    const float two_pi = 6.2831853f;
    const size_t fade = AUDIO_SAMPLE_RATE * 8 / 1000; /* 8 ms edge fade */
    int16_t *chunk = malloc(256u * AUDIO_CHANNELS * sizeof(int16_t));
    if (chunk == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t result = ESP_OK;

    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    if (s_duplex_active) {
        xSemaphoreGive(s_audio_lock);
        free(chunk);
        return ESP_ERR_INVALID_STATE;
    }
    for (int n = 0; n < chime->count; n++) {
        const audio_note_t *note = &chime->notes[n];
        const size_t total = (size_t)((int64_t)AUDIO_SAMPLE_RATE * note->ms / 1000);
        float phase = 0.0f;
        size_t pos = 0;
        while (pos < total && !s_duplex_active) {
            const size_t frames = (total - pos < 256) ? (total - pos) : 256;
            for (size_t i = 0; i < frames; i++) {
                const size_t idx = pos + i;
                const float frac = (total > 1) ? (float)idx / (float)(total - 1) : 0.0f;
                const float hz = note->start_hz + (note->end_hz - note->start_hz) * frac;
                float env = 1.0f;
                if (idx < fade) {
                    env = (float)idx / (float)fade;
                } else if (total - idx < fade) {
                    env = (float)(total - idx) / (float)fade;
                }
                phase += two_pi * hz / (float)AUDIO_SAMPLE_RATE;
                if (phase > two_pi) {
                    phase -= two_pi;
                }
                float wave = sinf(phase);
                if (note->harmonic > 0.0f) {
                    wave = (wave + note->harmonic * sinf(2.0f * phase)) / (1.0f + note->harmonic);
                }
                int32_t sample = (int32_t)(wave * env * note->amp * 32000.0f);
                if (sample > 32767) {
                    sample = 32767;
                } else if (sample < -32768) {
                    sample = -32768;
                }
                chunk[i * AUDIO_CHANNELS] = (int16_t)sample;
                chunk[i * AUDIO_CHANNELS + 1] = (int16_t)sample;
            }
            if (esp_codec_dev_write(s_speaker, chunk,
                                    (int)(frames * AUDIO_CHANNELS * sizeof(int16_t))) !=
                ESP_CODEC_DEV_OK) {
                result = ESP_FAIL;
                break;
            }
            pos += frames;
        }
        if (result != ESP_OK || s_duplex_active) {
            break;
        }
    }
    xSemaphoreGive(s_audio_lock);
    free(chunk);
    return result;
}

static void sound_fx_task(void *argument)
{
    (void)argument;
    char name[24];
    while (xQueueReceive(s_fx_queue, name, portMAX_DELAY) == pdTRUE) {
        if (audio_init() == ESP_OK) {
            audio_play_expression(name);
        }
    }
}

void audio_play_expression_async(const char *name)
{
    if (name == NULL || name[0] == '\0' || !ensure_audio_locks()) {
        return;
    }
    xSemaphoreTake(s_audio_init_lock, portMAX_DELAY);
    if (s_fx_queue == NULL) {
        s_fx_queue = xQueueCreate(4, 24);
        if (s_fx_queue != NULL) {
            if (xTaskCreate(sound_fx_task, "sound_fx", 4096, NULL, 4, NULL) != pdPASS) {
                vQueueDelete(s_fx_queue);
                s_fx_queue = NULL;
            }
        }
    }
    QueueHandle_t q = s_fx_queue;
    xSemaphoreGive(s_audio_init_lock);
    if (q == NULL) return;
    char item[24];
    snprintf(item, sizeof(item), "%s", name);
    xQueueSend(q, item, 0); /* drop if busy so the face never stalls */
}

static esp_err_t parse_wav_params(const uint8_t *data, size_t bytes,
                                  uint32_t *sample_rate_out, uint16_t *channels_out,
                                  uint16_t *bits_out, const uint8_t **pcm_out,
                                  size_t *pcm_bytes_out);
static esp_err_t audio_play_wav_with_gen(const uint8_t *data, size_t bytes, uint32_t my_gen);

void audio_stop_playback(void)
{
    s_synth_stop_req = true;
    portENTER_CRITICAL(&s_audio_mux);
    s_cancel_gen = s_playback_gen;
    portEXIT_CRITICAL(&s_audio_mux);
    if (s_level_cb != NULL) {
        s_level_cb(0.0f);
    }
}

static void audio_tx_task(void *argument)
{
    (void)argument;
    audio_wav_job_t job;
    while (xQueueReceive(s_wav_queue, &job, portMAX_DELAY) == pdTRUE) {
        if (job.buf != NULL && job.len > 0) {
            if (!playback_is_cancelled(job.gen)) {
                (void)audio_play_wav_with_gen(job.buf, job.len, job.gen);
            }
            free(job.buf);
        }
    }
}

esp_err_t audio_play_wav_async(uint8_t *wav_buf, size_t bytes)
{
    if (wav_buf == NULL || bytes < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ensure_audio_locks()) {
        return ESP_ERR_NO_MEM;
    }
    /* Validate WAV header up front so bad uploads get synchronous HTTP 400/500. */
    uint32_t sr = 0;
    uint16_t ch = 0, bits = 0;
    const uint8_t *pcm = NULL;
    size_t pcm_bytes = 0;
    const esp_err_t verr = parse_wav_params(wav_buf, bytes, &sr, &ch, &bits, &pcm, &pcm_bytes);
    if (verr != ESP_OK) {
        return verr;
    }
    xSemaphoreTake(s_audio_init_lock, portMAX_DELAY);
    if (s_wav_queue == NULL) {
        s_wav_queue = xQueueCreate(2, sizeof(audio_wav_job_t));
        if (s_wav_queue != NULL) {
            if (xTaskCreatePinnedToCore(audio_tx_task, "audio_tx", 6144, NULL, 4, NULL, 0) != pdPASS) {
                vQueueDelete(s_wav_queue);
                s_wav_queue = NULL;
            }
        }
    }
    QueueHandle_t q = s_wav_queue;
    xSemaphoreGive(s_audio_init_lock);
    if (q == NULL) {
        return ESP_ERR_NO_MEM;
    }
    /* Atomically cancel earlier jobs and assign a strictly newer generation ID
     * so audio_stop_playback() cannot race and cancel this new job (M-11). */
    s_synth_stop_req = true;
    uint32_t job_gen;
    portENTER_CRITICAL(&s_audio_mux);
    s_cancel_gen = s_playback_gen;
    job_gen = ++s_playback_gen;
    portEXIT_CRITICAL(&s_audio_mux);
    if (s_level_cb != NULL) {
        s_level_cb(0.0f);
    }
    audio_wav_job_t stale;
    while (xQueueReceive(q, &stale, 0) == pdTRUE) {
        free(stale.buf);
    }
    audio_wav_job_t job = { .buf = wav_buf, .len = bytes, .gen = job_gen };
    if (xQueueSend(q, &job, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static void write_wav_header(uint8_t *wav, size_t pcm_bytes)
{
    const uint32_t riff_sz = (uint32_t)(36u + pcm_bytes);
    const uint32_t fmt_sz = 16u;
    const uint16_t pcm_fmt = 1u, ch = 1u, align = 2u, bits = 16u;
    const uint32_t sr = AUDIO_SAMPLE_RATE;
    const uint32_t br = AUDIO_SAMPLE_RATE * 2u;
    const uint32_t data_sz = (uint32_t)pcm_bytes;
    memcpy(wav + 0, "RIFF", 4);
    memcpy(wav + 4, &riff_sz, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    memcpy(wav + 16, &fmt_sz, 4);
    memcpy(wav + 20, &pcm_fmt, 2);
    memcpy(wav + 22, &ch, 2);
    memcpy(wav + 24, &sr, 4);
    memcpy(wav + 28, &br, 4);
    memcpy(wav + 32, &align, 2);
    memcpy(wav + 34, &bits, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &data_sz, 4);
}

typedef struct {
    uint32_t gen;
    uint8_t *wav;
    size_t max_samples;
} rec_task_arg_t;

static void rec_session_task(void *arg)
{
    rec_task_arg_t *ra = (rec_task_arg_t *)arg;
    const uint32_t my_gen = ra->gen;
    int16_t *dst = (int16_t *)(ra->wav + 44);
    const size_t max_samples = ra->max_samples;
    free(ra);

    enum { CHUNK_FRAMES = 256 };
    int16_t stereo[CHUNK_FRAMES * AUDIO_CHANNELS];
    size_t written = 0;
    int first = 1;
    int pick = -1;
    esp_err_t err = ESP_OK;

    mic_active_inc();
    xSemaphoreTake(s_mic_lock, portMAX_DELAY);
    while (!s_rec_stop_req && written < max_samples) {
        const size_t rem = max_samples - written;
        const size_t frames = (rem < CHUNK_FRAMES) ? rem : CHUNK_FRAMES;
        const int bytes = (int)(frames * AUDIO_CHANNELS * sizeof(int16_t));
        if (esp_codec_dev_read(s_microphone, (uint8_t *)stereo, bytes) != ESP_CODEC_DEV_OK) {
            err = ESP_FAIL;
            break;
        }
        if (first) {
            first = 0;
            continue;
        }
        if (pick < 0) {
            long long left = 0, right = 0;
            for (size_t i = 0; i < frames; i++) {
                left += (long long)stereo[i * AUDIO_CHANNELS] * stereo[i * AUDIO_CHANNELS];
                right += (long long)stereo[i * AUDIO_CHANNELS + 1] * stereo[i * AUDIO_CHANNELS + 1];
            }
            if (left > 0 || right > 0) {
                pick = (right > left) ? 1 : 0;
            }
        }
        const int slot = (pick >= 0) ? pick : 0;
        for (size_t i = 0; i < frames; i++) {
            dst[written + i] = stereo[i * AUDIO_CHANNELS + slot];
        }
        written += frames;
    }
    xSemaphoreGive(s_mic_lock);
    mic_active_dec();

    /* Protect teardown state transitions & completion signal under s_rec_ctrl_lock (H-3). */
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    if (s_rec_gen == my_gen) {
        s_rec_samples = written;
        s_rec_err = err;
        s_rec_active = false;
        s_rec_task = NULL;
        xSemaphoreGive(s_rec_done_sem);
    }
    xSemaphoreGive(s_rec_ctrl_lock);
    vTaskDelete(NULL);
}

esp_err_t audio_rec_start(uint32_t max_ms)
{
    if (!ensure_audio_locks()) {
        return ESP_ERR_NO_MEM;
    }
    if (audio_microphone_init() != ESP_OK) {
        return ESP_FAIL;
    }
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    wait_yield_sense_locked();
    if (s_rec_active || s_rec_task != NULL || s_rec_stopping || s_duplex_active || s_sync_rec_count > 0) {
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (max_ms < 500u) max_ms = 500u;
    if (max_ms > 10000u) max_ms = 10000u;
    if (s_rec_wav != NULL) {
        free(s_rec_wav);
        s_rec_wav = NULL;
    }
    const size_t max_samples = (size_t)((uint64_t)AUDIO_SAMPLE_RATE * max_ms / 1000u);
    const size_t bytes = 44u + max_samples * sizeof(int16_t);
    s_rec_wav = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    rec_task_arg_t *ra = malloc(sizeof(*ra));
    if (s_rec_wav == NULL || ra == NULL) {
        free(ra);
        free(s_rec_wav);
        s_rec_wav = NULL;
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_NO_MEM;
    }
    s_rec_max_samples = max_samples;
    s_rec_samples = 0;
    s_rec_err = ESP_OK;
    s_rec_stop_req = false;
    s_rec_active = true;
    const uint32_t gen = ++s_rec_gen;
    ra->gen = gen;
    ra->wav = s_rec_wav;
    ra->max_samples = max_samples;
    (void)xSemaphoreTake(s_rec_done_sem, 0);

    if (xTaskCreatePinnedToCore(rec_session_task, "audio_rx", 6144, ra, 4, &s_rec_task, 0) != pdPASS) {
        free(ra);
        s_rec_task = NULL;
        s_rec_active = false;
        free(s_rec_wav);
        s_rec_wav = NULL;
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_rec_ctrl_lock);
    return ESP_OK;
}

esp_err_t audio_rec_stop(uint8_t **wav_out, size_t *wav_bytes_out)
{
    if (wav_out != NULL) *wav_out = NULL;
    if (wav_bytes_out != NULL) *wav_bytes_out = 0;
    if (s_rec_ctrl_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    if (s_rec_wav == NULL || s_rec_stopping) {
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_rec_stopping = true;
    s_rec_stop_req = true;
    const bool need_wait = (s_rec_task != NULL || s_rec_active);
    /* Release mutex before waiting so rec_session_task can acquire it on exit. */
    xSemaphoreGive(s_rec_ctrl_lock);

    if (need_wait) {
        (void)xSemaphoreTake(s_rec_done_sem, pdMS_TO_TICKS(2000));
    }

    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    if (s_rec_task != NULL || s_rec_active) {
        s_rec_stopping = false;
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_TIMEOUT;
    }
    uint8_t *wav = s_rec_wav;
    const size_t pcm_bytes = s_rec_samples * sizeof(int16_t);
    const esp_err_t err = s_rec_err;
    s_rec_wav = NULL;
    s_rec_samples = 0;
    s_rec_max_samples = 0;
    s_rec_stopping = false;
    xSemaphoreGive(s_rec_ctrl_lock);

    if (err != ESP_OK || wav_out == NULL) {
        free(wav);
        return (err != ESP_OK) ? err : ESP_OK;
    }
    write_wav_header(wav, pcm_bytes);
    *wav_out = wav;
    if (wav_bytes_out != NULL) *wav_bytes_out = 44u + pcm_bytes;
    return ESP_OK;
}

bool audio_rec_is_active(void)
{
    return s_rec_active;
}

esp_err_t audio_duplex_open(void)
{
    if (!ensure_audio_locks()) {
        return ESP_ERR_NO_MEM;
    }
    if (audio_microphone_init() != ESP_OK) {
        return ESP_FAIL;
    }
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    wait_yield_sense_locked();
    if (s_duplex_active || s_rec_active || s_rec_task != NULL || s_rec_stopping || s_sync_rec_count > 0) {
        xSemaphoreGive(s_rec_ctrl_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_duplex_active = true;
    xSemaphoreGive(s_rec_ctrl_lock);
    audio_stop_playback();
    audio_synth_stop();
    /* Fence against any in-flight non-duplex TX holding s_audio_lock (C-2). */
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    xSemaphoreGive(s_audio_lock);
    mic_active_inc();
    return ESP_OK;
}

void audio_duplex_close(void)
{
    if (s_rec_ctrl_lock == NULL) return;
    bool was = false;
    xSemaphoreTake(s_rec_ctrl_lock, portMAX_DELAY);
    if (s_duplex_active) {
        s_duplex_active = false;
        was = true;
    }
    xSemaphoreGive(s_rec_ctrl_lock);
    if (was) {
        mic_active_dec();
        audio_notify_level(0.0f);
    }
}

bool audio_duplex_is_active(void)
{
    return s_duplex_active;
}

esp_err_t audio_duplex_read_44k(int16_t *mono_out, size_t frames, int *slot_hint)
{
    if (!s_duplex_active || s_microphone == NULL || mono_out == NULL || frames == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    enum { CHUNK = 256 };
    int16_t stereo[CHUNK * AUDIO_CHANNELS];
    size_t done = 0;
    int pick = (slot_hint != NULL) ? *slot_hint : -1;
    xSemaphoreTake(s_mic_lock, portMAX_DELAY);
    while (done < frames) {
        const size_t n = (frames - done < CHUNK) ? (frames - done) : CHUNK;
        const int bytes = (int)(n * AUDIO_CHANNELS * sizeof(int16_t));
        if (esp_codec_dev_read(s_microphone, (uint8_t *)stereo, bytes) != ESP_CODEC_DEV_OK) {
            xSemaphoreGive(s_mic_lock);
            return ESP_FAIL;
        }
        if (pick < 0) {
            long long left = 0, right = 0;
            for (size_t i = 0; i < n; i++) {
                left += (long long)stereo[i * AUDIO_CHANNELS] * stereo[i * AUDIO_CHANNELS];
                right += (long long)stereo[i * AUDIO_CHANNELS + 1] * stereo[i * AUDIO_CHANNELS + 1];
            }
            if (left > 0 || right > 0) pick = (right > left) ? 1 : 0;
        }
        const int slot = (pick >= 0) ? pick : 0;
        for (size_t i = 0; i < n; i++) {
            mono_out[done + i] = stereo[i * AUDIO_CHANNELS + slot];
        }
        done += n;
    }
    xSemaphoreGive(s_mic_lock);
    if (slot_hint != NULL && pick >= 0) *slot_hint = pick;
    return ESP_OK;
}

esp_err_t audio_duplex_write_44k(const int16_t *mono_in, size_t frames)
{
    if (!s_duplex_active || s_speaker == NULL || mono_in == NULL || frames == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    enum { CHUNK = 256 };
    int16_t stereo[CHUNK * AUDIO_CHANNELS];
    size_t done = 0;
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    while (done < frames) {
        const size_t n = (frames - done < CHUNK) ? (frames - done) : CHUNK;
        for (size_t i = 0; i < n; i++) {
            const int16_t v = mono_in[done + i];
            stereo[i * AUDIO_CHANNELS] = v;
            stereo[i * AUDIO_CHANNELS + 1] = v;
        }
        if (esp_codec_dev_write(s_speaker, stereo, (int)(n * AUDIO_CHANNELS * sizeof(int16_t))) !=
            ESP_CODEC_DEV_OK) {
            xSemaphoreGive(s_audio_lock);
            return ESP_FAIL;
        }
        done += n;
    }
    xSemaphoreGive(s_audio_lock);
    return ESP_OK;
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int16_t decode_pcm_sample(const uint8_t *src, int bits, int channel, int channels)
{
    const size_t bytes_per_sample = (size_t)(bits / 8);
    const uint8_t *p = src + (size_t)channel * bytes_per_sample;
    if (bits == 8) {
        return (int16_t)(((int)p[0] - 128) << 8);
    }
    (void)channels;
    return (int16_t)read_le16(p);
}

static esp_err_t parse_wav_params(const uint8_t *data, size_t bytes,
                                  uint32_t *sample_rate_out, uint16_t *channels_out,
                                  uint16_t *bits_out, const uint8_t **pcm_out,
                                  size_t *pcm_bytes_out)
{
    uint32_t sample_rate = AUDIO_SAMPLE_RATE;
    uint16_t channels = 1;
    uint16_t bits = 16;
    const uint8_t *pcm = data;
    size_t pcm_bytes = bytes;

    if (bytes >= 44 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WAVE", 4) == 0) {
        bool have_fmt = false;
        bool have_data = false;
        size_t pos = 12;
        while (pos + 8 <= bytes) {
            const uint32_t chunk_size = read_le32(data + pos + 4);
            const size_t payload = pos + 8;
            if (payload > bytes || chunk_size > bytes - payload) {
                break;
            }
            if (memcmp(data + pos, "fmt ", 4) == 0 && chunk_size >= 16) {
                const uint16_t format = read_le16(data + payload);
                channels = read_le16(data + payload + 2);
                sample_rate = read_le32(data + payload + 4);
                bits = read_le16(data + payload + 14);
                if (format != 1 || (channels != 1 && channels != 2) ||
                    (bits != 8 && bits != 16) || sample_rate < 8000 || sample_rate > 48000) {
                    ESP_LOGE(TAG, "unsupported WAV: fmt=%u ch=%u rate=%lu bits=%u",
                             (unsigned)format, (unsigned)channels, (unsigned long)sample_rate,
                             (unsigned)bits);
                    return ESP_ERR_NOT_SUPPORTED;
                }
                have_fmt = true;
            } else if (memcmp(data + pos, "data", 4) == 0) {
                pcm = data + payload;
                pcm_bytes = chunk_size;
                have_data = true;
                break;
            }
            pos = payload + chunk_size + (chunk_size & 1u);
        }
        if (!have_fmt || !have_data || pcm_bytes == 0) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    const size_t frame_bytes = (size_t)channels * (size_t)(bits / 8);
    if (frame_bytes == 0 || pcm_bytes / frame_bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *sample_rate_out = sample_rate;
    *channels_out = channels;
    *bits_out = bits;
    *pcm_out = pcm;
    *pcm_bytes_out = pcm_bytes;
    return ESP_OK;
}

static esp_err_t audio_play_wav_with_gen(const uint8_t *data, size_t bytes, uint32_t my_gen)
{
    if (data == NULL || bytes < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (audio_init() != ESP_OK) {
        return ESP_FAIL;
    }

    uint32_t sample_rate = AUDIO_SAMPLE_RATE;
    uint16_t channels = 1;
    uint16_t bits = 16;
    const uint8_t *pcm = data;
    size_t pcm_bytes = bytes;
    const esp_err_t perr = parse_wav_params(data, bytes, &sample_rate, &channels, &bits,
                                            &pcm, &pcm_bytes);
    if (perr != ESP_OK) {
        return perr;
    }

    const size_t frame_bytes = (size_t)channels * (size_t)(bits / 8);
    const size_t in_frames = pcm_bytes / frame_bytes;
    const size_t out_frames = (size_t)((uint64_t)in_frames * AUDIO_SAMPLE_RATE / sample_rate);
    const double step = (double)sample_rate / (double)AUDIO_SAMPLE_RATE;
    /* Heap-allocate 2 KB DMA chunk instead of consuming caller task stack (C-1). */
    int16_t *chunk = malloc(512u * AUDIO_CHANNELS * sizeof(int16_t));
    if (chunk == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t result = ESP_OK;

    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    if (s_duplex_active) {
        xSemaphoreGive(s_audio_lock);
        free(chunk);
        return ESP_ERR_INVALID_STATE;
    }
    size_t out_pos = 0;
    while (out_pos < out_frames && !playback_is_cancelled(my_gen)) {
        const size_t n = (out_frames - out_pos < 512) ? (out_frames - out_pos) : 512;
        for (size_t i = 0; i < n; i++) {
            const double src_idx = (double)(out_pos + i) * step;
            size_t i0 = (size_t)src_idx;
            if (i0 >= in_frames) {
                i0 = in_frames - 1;
            }
            const size_t i1 = (i0 + 1 < in_frames) ? (i0 + 1) : i0;
            const float frac = (float)(src_idx - (double)i0);

            int16_t l0 = decode_pcm_sample(pcm + i0 * frame_bytes, bits, 0, channels);
            int16_t l1 = decode_pcm_sample(pcm + i1 * frame_bytes, bits, 0, channels);
            int16_t r0 = (channels == 2) ? decode_pcm_sample(pcm + i0 * frame_bytes, bits, 1, channels) : l0;
            int16_t r1 = (channels == 2) ? decode_pcm_sample(pcm + i1 * frame_bytes, bits, 1, channels) : l1;

            chunk[i * AUDIO_CHANNELS] = (int16_t)((float)l0 + ((float)l1 - (float)l0) * frac);
            chunk[i * AUDIO_CHANNELS + 1] = (int16_t)((float)r0 + ((float)r1 - (float)r0) * frac);
        }
        if (s_level_cb != NULL) {
            long long sum_sq = 0;
            for (size_t i = 0; i < n; i++) {
                const int s = chunk[i * AUDIO_CHANNELS];
                sum_sq += (long long)s * s;
            }
            const float rms = sqrtf((float)sum_sq / (float)n);
            float level = (rms < 120.0f) ? 0.0f : (rms / 9000.0f);
            if (level > 1.0f) level = 1.0f;
            s_level_cb(level);
        }
        if (esp_codec_dev_write(s_speaker, chunk,
                                (int)(n * AUDIO_CHANNELS * sizeof(int16_t))) != ESP_CODEC_DEV_OK) {
            result = ESP_FAIL;
            break;
        }
        out_pos += n;
    }
    if (s_level_cb != NULL) {
        s_level_cb(0.0f);
    }
    xSemaphoreGive(s_audio_lock);
    free(chunk);
    return result;
}

esp_err_t audio_play_wav(const uint8_t *data, size_t bytes)
{
    s_synth_stop_req = true;
    return audio_play_wav_with_gen(data, bytes, playback_begin_job());
}

/* ---- M25: Procedural Expressive Audio Synthesizer (PSRAM + async Core-0 task) ---- */

static void audio_synth_task(void *arg)
{
    const uint32_t my_gen = (uint32_t)(uintptr_t)arg;
    enum { CHUNK = 256 };
    int16_t *mono = malloc(CHUNK * sizeof(int16_t));
    int16_t *stereo = malloc(CHUNK * AUDIO_CHANNELS * sizeof(int16_t));

    if (mono != NULL && stereo != NULL) {
        while (!s_synth_stop_req && !playback_is_cancelled(my_gen)) {
            size_t n = 0;
            xSemaphoreTake(s_synth_lock, portMAX_DELAY);
            if (s_synth_gen == my_gen && s_synth != NULL && face_synth_is_active(s_synth)) {
                n = face_synth_render(s_synth, mono, CHUNK);
            }
            xSemaphoreGive(s_synth_lock);
            if (n == 0) {
                break;
            }
            if (s_volume <= 0) {
                memset(stereo, 0, n * AUDIO_CHANNELS * sizeof(int16_t));
            } else {
                for (size_t i = 0; i < n; i++) {
                    stereo[i * AUDIO_CHANNELS] = mono[i];
                    stereo[i * AUDIO_CHANNELS + 1] = mono[i];
                }
            }
            xSemaphoreTake(s_audio_lock, portMAX_DELAY);
            esp_err_t werr = ESP_OK;
            if (!s_synth_stop_req && !playback_is_cancelled(my_gen) && s_speaker != NULL) {
                if (esp_codec_dev_write(s_speaker, stereo,
                                        (int)(n * AUDIO_CHANNELS * sizeof(int16_t))) !=
                    ESP_CODEC_DEV_OK) {
                    werr = ESP_FAIL;
                }
            } else {
                werr = ESP_ERR_INVALID_STATE;
            }
            xSemaphoreGive(s_audio_lock);
            if (werr != ESP_OK) {
                break;
            }
        }
    }

    free(mono);
    free(stereo);

    xSemaphoreTake(s_synth_lock, portMAX_DELAY);
    if (s_synth_gen == my_gen) {
        free(s_synth);
        s_synth = NULL;
        s_synth_active = false;
        s_synth_task = NULL;
        xSemaphoreGive(s_synth_done_sem);
    }
    xSemaphoreGive(s_synth_lock);
    vTaskDelete(NULL);
}

/* Caller MUST hold s_synth_ctrl_lock. When check_gen is true, verifies my_gen has not
 * been superseded BEFORE setting s_synth_stop_req so an older launch can never kill a
 * newer running worker (R2-M28-M5). */
static bool synth_join_existing_ctrl_locked(bool check_gen, uint32_t my_gen, uint32_t stop_snap)
{
    xSemaphoreTake(s_synth_lock, portMAX_DELAY);
    if (check_gen && (playback_is_cancelled(my_gen) || s_synth_stop_gen != stop_snap)) {
        xSemaphoreGive(s_synth_lock);
        return false;
    }
    const bool need_wait = (s_synth_task != NULL || s_synth_active);
    if (need_wait) {
        s_synth_stop_req = true;
    }
    xSemaphoreGive(s_synth_lock);

    if (need_wait) {
        const TickType_t start_tick = xTaskGetTickCount();
        const TickType_t max_ticks = pdMS_TO_TICKS(1500);
        for (;;) {
            xSemaphoreTake(s_synth_lock, portMAX_DELAY);
            const bool done = (s_synth_task == NULL && !s_synth_active);
            xSemaphoreGive(s_synth_lock);
            if (done) {
                break;
            }
            const TickType_t elapsed = xTaskGetTickCount() - start_tick;
            if (elapsed >= max_ticks) {
                break;
            }
            TickType_t rem = max_ticks - elapsed;
            if (rem > pdMS_TO_TICKS(100)) rem = pdMS_TO_TICKS(100);
            (void)xSemaphoreTake(s_synth_done_sem, rem);
        }
    }
    return true;
}

void audio_synth_stop(void)
{
    if (!ensure_audio_locks()) {
        s_synth_stop_req = true;
        return;
    }
    /* Immediately signal stop & bump stop_gen before waiting on s_synth_ctrl_lock so
     * any in-flight synth_launch() aborts immediately instead of spawning a new task. */
    xSemaphoreTake(s_synth_lock, portMAX_DELAY);
    s_synth_stop_gen++;
    s_synth_stop_req = true;
    xSemaphoreGive(s_synth_lock);

    xSemaphoreTake(s_synth_ctrl_lock, portMAX_DELAY);
    (void)synth_join_existing_ctrl_locked(false, 0u, 0u);
    xSemaphoreGive(s_synth_ctrl_lock);
}

bool audio_synth_is_active(void)
{
    return s_synth_active;
}

int audio_synth_status_json(char *buf, size_t cap)
{
    if (buf == NULL || cap < 64u) return -1;
    if (s_synth_lock != NULL) {
        xSemaphoreTake(s_synth_lock, portMAX_DELAY);
        int n;
        if (s_synth != NULL) {
            n = face_synth_status_json(s_synth, buf, cap);
        } else {
            n = snprintf(buf, cap,
                         "{\"active\":false,\"mode\":\"idle\",\"name\":\"\","
                         "\"sample_rate\":%u,\"remaining_ms\":0}",
                         (unsigned)AUDIO_SAMPLE_RATE);
            if (n < 0 || (size_t)n >= cap) n = -1;
        }
        xSemaphoreGive(s_synth_lock);
        return n;
    }
    const int n = snprintf(buf, cap,
                           "{\"active\":false,\"mode\":\"idle\",\"name\":\"\","
                           "\"sample_rate\":%u,\"remaining_ms\":0}",
                           (unsigned)AUDIO_SAMPLE_RATE);
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

static esp_err_t synth_launch(face_synth_t *prepared)
{
    if (s_duplex_active) {
        free(prepared);
        return ESP_ERR_INVALID_STATE;
    }
    if (!ensure_audio_locks()) {
        free(prepared);
        return ESP_ERR_NO_MEM;
    }
    if (audio_init() != ESP_OK) {
        free(prepared);
        return ESP_FAIL;
    }

    /* Serialize launch/join transactions under s_synth_ctrl_lock so concurrent
     * USB/HTTP synth launches never race or kill a newer running worker (R2-M28-M5). */
    xSemaphoreTake(s_synth_ctrl_lock, portMAX_DELAY);
    if (s_duplex_active) {
        xSemaphoreGive(s_synth_ctrl_lock);
        free(prepared);
        return ESP_ERR_INVALID_STATE;
    }

    /* Claim a unified playback generation BEFORE joining any prior synth so a
     * newer WAV/explicit stop arriving during teardown supersedes us cleanly (M28-M7). */
    xSemaphoreTake(s_synth_lock, portMAX_DELAY);
    const uint32_t stop_snap = s_synth_stop_gen;
    xSemaphoreGive(s_synth_lock);
    const uint32_t my_gen = playback_begin_job();
    if (s_level_cb != NULL) {
        s_level_cb(0.0f);
    }

    if (!synth_join_existing_ctrl_locked(true, my_gen, stop_snap)) {
        xSemaphoreGive(s_synth_ctrl_lock);
        free(prepared);
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_synth_lock, portMAX_DELAY);
    if (playback_is_cancelled(my_gen) || s_synth_stop_gen != stop_snap || s_synth_task != NULL) {
        xSemaphoreGive(s_synth_lock);
        xSemaphoreGive(s_synth_ctrl_lock);
        free(prepared);
        return ESP_ERR_INVALID_STATE;
    }
    free(s_synth);
    s_synth = prepared;
    s_synth_stop_req = false;
    s_synth_active = true;
    s_synth_gen = my_gen;
    (void)xSemaphoreTake(s_synth_done_sem, 0);

    if (xTaskCreatePinnedToCore(audio_synth_task, "audio_synth", 4096,
                                (void *)(uintptr_t)my_gen, 4, &s_synth_task, 0) != pdPASS) {
        free(s_synth);
        s_synth = NULL;
        s_synth_active = false;
        s_synth_task = NULL;
        xSemaphoreGive(s_synth_lock);
        xSemaphoreGive(s_synth_ctrl_lock);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_synth_lock);
    xSemaphoreGive(s_synth_ctrl_lock);
    return ESP_OK;
}

esp_err_t audio_synth_start_motif(const char *name)
{
    if (name == NULL || !face_synth_motif_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    face_synth_t *fs = heap_caps_malloc(sizeof(*fs), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (fs == NULL) fs = malloc(sizeof(*fs));
    if (fs == NULL) return ESP_ERR_NO_MEM;
    face_synth_init(fs, AUDIO_SAMPLE_RATE);
    if (!face_synth_start_motif(fs, name)) {
        free(fs);
        return ESP_ERR_INVALID_ARG;
    }
    return synth_launch(fs);
}

esp_err_t audio_synth_start_ambient(const char *name, uint32_t duration_ms)
{
    if (name == NULL || !face_synth_ambient_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    face_synth_t *fs = heap_caps_malloc(sizeof(*fs), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (fs == NULL) fs = malloc(sizeof(*fs));
    if (fs == NULL) return ESP_ERR_NO_MEM;
    face_synth_init(fs, AUDIO_SAMPLE_RATE);
    if (!face_synth_start_ambient(fs, name, duration_ms)) {
        free(fs);
        return ESP_ERR_INVALID_ARG;
    }
    return synth_launch(fs);
}

esp_err_t audio_synth_start_notes(const face_synth_note_t *notes, size_t count)
{
    if (notes == NULL || count == 0 || count > FACE_SYNTH_MAX_NOTES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_duplex_active) {
        return ESP_ERR_INVALID_STATE;
    }
    face_synth_t *fs = heap_caps_malloc(sizeof(*fs), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (fs == NULL) fs = malloc(sizeof(*fs));
    if (fs == NULL) return ESP_ERR_NO_MEM;
    face_synth_init(fs, AUDIO_SAMPLE_RATE);
    if (!face_synth_start_notes(fs, notes, count)) {
        free(fs);
        return ESP_ERR_INVALID_ARG;
    }
    return synth_launch(fs);
}
