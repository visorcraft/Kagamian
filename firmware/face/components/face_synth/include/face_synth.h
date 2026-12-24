/*
 * face_synth: pure-C99 procedural expressive audio synthesizer ("R2-D2 / WALL-E"
 * chirps, marimba strikes, warm chords, custom note sequences, and continuous
 * ambient soundscapes). Zero heap allocation, zero flash WAV tables.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_SYNTH_DEFAULT_RATE   44100u
#define FACE_SYNTH_MAX_NOTES      24
#define FACE_SYNTH_MOTIF_COUNT    10
#define FACE_SYNTH_AMBIENT_COUNT  3
#define FACE_SYNTH_PEAK_LIMIT     28000

typedef enum {
    FACE_SYNTH_SINE = 0,    /* warm pure sine */
    FACE_SYNTH_TRI,         /* soft triangle wave */
    FACE_SYNTH_FM,          /* 2-op FM chirp with smooth pitch glide */
    FACE_SYNTH_MARIMBA,     /* wooden harmonic strike + fast exponential decay */
    FACE_SYNTH_CHORD,       /* warm multi-voice triad / maj9 / min7 / sus2 */
    FACE_SYNTH_NOISE,       /* Paul Kellet pink-filtered noise */
} face_synth_wave_t;

typedef enum {
    FACE_SYNTH_CHORD_MAJ9 = 0,
    FACE_SYNTH_CHORD_MAJ  = 1,
    FACE_SYNTH_CHORD_MIN7 = 2,
    FACE_SYNTH_CHORD_SUS2 = 3,
} face_synth_chord_t;

typedef enum {
    FACE_SYNTH_MODE_IDLE = 0,
    FACE_SYNTH_MODE_MOTIF,
    FACE_SYNTH_MODE_AMBIENT,
    FACE_SYNTH_MODE_NOTES,
} face_synth_mode_t;

typedef enum {
    FACE_SYNTH_AMB_NONE = 0,
    FACE_SYNTH_AMB_RAIN,
    FACE_SYNTH_AMB_LOFI_HUM,
    FACE_SYNTH_AMB_HEARTH,
} face_synth_ambient_t;

typedef struct {
    face_synth_wave_t wave;
    float freq_start_hz;  /* starting frequency in Hz (<= 0 for rest/silence) */
    float freq_end_hz;    /* ending frequency in Hz (<= 0 uses freq_start_hz) */
    uint32_t duration_ms; /* note duration in ms */
    float gain;           /* 0..1 (<= 0 defaults to 0.65f) */
    float fm_ratio;       /* FM modulator ratio (<= 0 defaults to 2.0f) */
    float fm_index;       /* FM modulation index (<= 0 defaults to 2.0f) */
    uint16_t attack_ms;   /* envelope attack in ms (0 = wave default) */
    uint16_t release_ms;  /* envelope release in ms (0 = wave default) */
    int8_t chord_mode;    /* face_synth_chord_t for FACE_SYNTH_CHORD */
    uint32_t delay_ms;    /* optional leading silence before this note (ms) */
} face_synth_note_t;

typedef struct {
    uint32_t sample_rate;
    face_synth_mode_t mode;
    face_synth_ambient_t ambient_kind;
    char active_name[24];
    bool active;

    /* Note sequence playback state */
    face_synth_note_t notes[FACE_SYNTH_MAX_NOTES];
    size_t note_count;
    size_t note_idx;
    uint32_t note_delay_samples;
    uint32_t note_sample_pos;
    uint32_t note_sample_len;

    /* Oscillator phase accumulators [0, 1) */
    double phase_car;
    double phase_mod;
    double phase_v[4];
    double lfo_phase_a;
    double lfo_phase_b;

    /* Ambient duration & shaping state */
    uint64_t amb_sample_pos;
    uint64_t amb_sample_len; /* 0 = infinite until face_synth_stop() */
    float lp_state_a;
    float lp_state_b;
    float event_env;
    float event_freq_hz;
    double event_phase;
    uint32_t event_cooldown;

    /* Paul Kellet pink-noise filter bank */
    float pink_b0;
    float pink_b1;
    float pink_b2;
    float pink_b3;
    float pink_b4;
    float pink_b5;
    float pink_b6;

    /* Deterministic per-instance PRNG & output DC blocker */
    uint32_t rng;
    float dc_prev_in;
    float dc_prev_out;
} face_synth_t;

/* Initialize synth with sample_rate_hz (0 defaults to 44100 Hz). */
void face_synth_init(face_synth_t *s, uint32_t sample_rate_hz);

/* Stop playback immediately and return to idle. */
void face_synth_stop(face_synth_t *s);

/* Check if a motif or ambient name is supported (case-insensitive). */
bool face_synth_motif_valid(const char *name);
bool face_synth_ambient_valid(const char *name);

/* Enumerate built-in motif (0..9) and ambient (0..2) names. */
const char *face_synth_motif_name(size_t idx);
const char *face_synth_ambient_name(size_t idx);

/* Start one of the 10 named motifs ("curious", "eureka", "success", "fail",
 * "thinking", "greeting", "warning", "celebrate", "listening", "sleepy"). */
bool face_synth_start_motif(face_synth_t *s, const char *name);

/* Start one of the 3 ambient soundscapes ("rain", "lofi_hum", "hearth").
 * Passing duration_ms == 0 runs continuously until face_synth_stop(). */
bool face_synth_start_ambient(face_synth_t *s, const char *name, uint32_t duration_ms);

/* Start a custom sequence of 1..FACE_SYNTH_MAX_NOTES notes. */
bool face_synth_start_notes(face_synth_t *s, const face_synth_note_t *notes, size_t count);

/* Render up to max_frames mono int16_t PCM samples into out.
 * Output is click-free and soft-clipped within [-28000, 28000].
 * Returns number of frames generated (0 when finished or idle). */
size_t face_synth_render(face_synth_t *s, int16_t *out, size_t max_frames);

/* Inspection & JSON status helpers. */
bool face_synth_is_active(const face_synth_t *s);
const char *face_synth_mode_name(const face_synth_t *s);
const char *face_synth_active_name(const face_synth_t *s);
uint32_t face_synth_remaining_ms(const face_synth_t *s);
int face_synth_status_json(const face_synth_t *s, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
