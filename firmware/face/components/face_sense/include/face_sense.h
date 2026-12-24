/*
 * face_sense: pure-C99 Living Room Sense acoustic cue & ambient light-sync
 * analyzer. Detects double-claps, knocks, narrow-band alarms, and sustained
 * noisy environments from PCM16 audio chunks with zero heap allocation, and
 * computes humane brightness & warmth/tint policies from room luminance + time.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_SENSE_CUE_COUNT 5

typedef enum {
    FACE_SENSE_CUE_NONE = 0,
    FACE_SENSE_CUE_DOUBLE_CLAP = 1,
    FACE_SENSE_CUE_KNOCK = 2,
    FACE_SENSE_CUE_ALARM = 3,
    FACE_SENSE_CUE_NOISY = 4,
} face_sense_cue_t;

typedef struct {
    float rms;            /* normalized chunk RMS in 0..1 */
    float peak;           /* normalized chunk peak in 0..1 */
    float chunk_db;       /* instantaneous chunk RMS in dBFS (-90..0) */
    float ambient_db;     /* smoothed ambient floor / level in dBFS (-90..0) */
    float zcr;            /* zero-crossing rate per sample (0..1) */
    float zcr_hz;         /* estimated dominant crossing frequency (Hz) */
    float tonality;       /* 0..1 periodicity score (high for narrow-band beeps) */
    bool transient;       /* true when this chunk contains a sharp impulse onset */
    bool noisy_env;       /* true while sustained loud environment is active */
    face_sense_cue_t cue; /* cooldown-gated acoustic cue (NONE if none fired) */
    float cue_confidence; /* 0..1 confidence of emitted cue */
} face_sense_result_t;

typedef struct {
    float warmth;         /* 0.0 (cool daylight) .. 1.0 (warm candlelight) */
    uint16_t kelvin;      /* recommended white-point temperature 2700..6500 K */
    uint32_t tint_rgb;    /* subtle 24-bit RGB ambient tint color */
    const char *label;    /* "candle", "warm", "neutral", "daylight" */
} face_sense_tint_t;

typedef struct {
    bool initialized;
    uint64_t now_ms;
    float ambient_db;
    float noise_floor_rms;
    float prev_rms;
    float prev_peak;
    int32_t impulse_lockout_ms;

    /* Double-clap state */
    bool clap_pending;
    bool clap_gap_seen;
    uint64_t clap_first_ms;
    float clap_first_rms;
    uint32_t clap_loud_ms;

    /* Knock confirmation state (requires short percussive decay) */
    bool knock_pending;
    uint32_t knock_age_ms;
    float knock_peak_rms;
    float knock_zcr_hz;

    /* Narrow-band alarm state (steady OR periodic pulsing beeps) */
    bool alarm_in_beep;
    float alarm_freq_hz;
    uint32_t alarm_tonal_ms;
    uint32_t alarm_gap_ms;
    int alarm_beep_count;

    /* Sustained noisy environment state */
    uint32_t noisy_hold_ms;
    bool noisy_env;

    /* Cooldowns per cue kind */
    int32_t cue_cooldown_ms[FACE_SENSE_CUE_COUNT];
    face_sense_cue_t last_cue;
    uint32_t cue_count;
} face_sense_t;

void face_sense_init(face_sense_t *s);
void face_sense_reset(face_sense_t *s);

/* Analyze one mono PCM16 audio chunk (e.g. 10..50 ms at 16000 or 44100 Hz). */
void face_sense_process_pcm16(face_sense_t *s, const int16_t *samples, size_t count,
                              uint32_t sample_rate_hz, face_sense_result_t *out);

const char *face_sense_cue_name(face_sense_cue_t cue);

/* Compute humane target screen brightness (12..100%) from room_luma (0..1),
 * local hour (0..23, or -1 if unknown), and user base_brightness (10..100). */
int face_sense_target_brightness(float room_luma, int hour, int base_brightness);

/* Compute ambient color warmth / tint recommendation from room_luma & hour. */
void face_sense_room_tint(float room_luma, int hour, face_sense_tint_t *out);

/* Serialize current sense metrics & room-sync recommendation to JSON. */
int face_sense_status_json(const face_sense_t *s, float room_luma, int hour,
                           int base_brightness, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
