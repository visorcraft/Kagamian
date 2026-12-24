/* Sound for the face: the speaker and the microphone on the board.
 *
 * The board has an ES8311 codec reached over I2S, and Espressif's board
 * package starts it. Sounds are made on the spot instead of being stored, so
 * they cost no flash.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "face_synth.h"

/* What the board's original firmware used, and what works on this board:
 * 44100 samples a second. */
#define AUDIO_SAMPLE_RATE 44100

/* On this board (JC1060P470 / p470v3), two audio pins differ from
 * Espressif's public esp32_p4_function_ev_board BSP:
 *   - data from codec (I2S DSIN) is GPIO48 (BSP says GPIO11),
 *   - speaker amplifier enable (PA) is GPIO11 (BSP says GPIO53).
 * Verified from the board's original factory firmware. */
#define AUDIO_I2S_DSIN_GPIO  GPIO_NUM_48
#define AUDIO_PA_GPIO        GPIO_NUM_11
#define AUDIO_DEFAULT_VOLUME 60

/* Start the speaker. Safe to call more than once. */
esp_err_t audio_init(void);

/* Start the microphone as well. Call audio_init() first. */
esp_err_t audio_microphone_init(void);

/* Play a tone through the speaker. */
esp_err_t audio_play_tone(int frequency_hz, int milliseconds);

/* Play samples sent to the board: 16-bit, mono, AUDIO_SAMPLE_RATE a second. */
esp_err_t audio_play_samples(int16_t *samples, size_t count);

/* Record from the microphone into samples: 16-bit, mono, AUDIO_SAMPLE_RATE. */
esp_err_t audio_record(int16_t *samples, size_t count);

/* Play a short synthesized sound matching an expression name. */
esp_err_t audio_play_expression(const char *name);

/* Queue an expression sound to play in the background (non-blocking). */
void audio_play_expression_async(const char *name);

/* Play a WAV file (RIFF/WAVE PCM 8/16-bit, mono/stereo, 8..48 kHz) or raw
 * 16-bit mono 44100 Hz PCM samples. Can be interrupted via audio_stop_playback(). */
esp_err_t audio_play_wav(const uint8_t *data, size_t bytes);

/* Interrupt any in-flight WAV playback (barge-in). */
void audio_stop_playback(void);

/* Non-blocking playback on a dedicated Core-0 task. Takes ownership of wav_buf
 * on ESP_OK (caller frees on error). Preempts any currently playing WAV. */
esp_err_t audio_play_wav_async(uint8_t *wav_buf, size_t bytes);

/* Non-blocking push-to-talk recording session (records while held). */
esp_err_t audio_rec_start(uint32_t max_ms);
esp_err_t audio_rec_stop(uint8_t **wav_out, size_t *wav_bytes_out);
bool audio_rec_is_active(void);

/* Full-duplex streaming session (simultaneous ES8311 I2S TX + RX). */
esp_err_t audio_duplex_open(void);
void audio_duplex_close(void);
bool audio_duplex_is_active(void);
esp_err_t audio_duplex_read_44k(int16_t *mono_out, size_t frames, int *slot_hint);
esp_err_t audio_duplex_write_44k(const int16_t *mono_in, size_t frames);
void audio_notify_level(float level);

/* True whenever microphone RX is actively being read (privacy badge). */
bool audio_mic_is_active(void);

/* M25: Procedural expressive audio synthesizer (async Core-0 task, PSRAM state). */
esp_err_t audio_synth_start_motif(const char *name);
esp_err_t audio_synth_start_ambient(const char *name, uint32_t duration_ms);
esp_err_t audio_synth_start_notes(const face_synth_note_t *notes, size_t count);
void audio_synth_stop(void);
bool audio_synth_is_active(void);
int audio_synth_status_json(char *buf, size_t cap);

/* M26: Cooperative low-priority acoustic sense reader & privacy badge. */
void audio_mic_badge_acquire(void);
void audio_mic_badge_release(void);
esp_err_t audio_read_sense_chunk(int16_t *mono_out, size_t frames, int *slot_hint);

/* Speaker loudness, 0 to 100. */
esp_err_t audio_set_volume(int percent);
int audio_get_volume(void);

/* Optional callback invoked with normalized RMS amplitude (0..1) during
 * audio_play_wav() so the face mouth can lip-sync in real time. */
typedef void (*audio_level_cb_t)(float level);
void audio_set_level_callback(audio_level_cb_t cb);

/* Microphone gain in decibels. */
esp_err_t audio_set_microphone_gain(float decibels);

/* The speaker's codec, for looking at its registers. */
#include "esp_codec_dev.h"
esp_codec_dev_handle_t audio_speaker(void);

/* The two halves of the sound bus, for the diagnostic commands that write to
 * it and read from it without the codec in the way. */
#include "driver/i2s_std.h"
i2s_chan_handle_t audio_tx_channel(void);
i2s_chan_handle_t audio_rx_channel(void);
