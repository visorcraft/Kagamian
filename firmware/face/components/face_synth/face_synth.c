/*
 * face_synth: pure-C99 procedural expressive audio synthesizer.
 * Zero heap allocation, zero flash WAV tables, click-free & bounded PCM16.
 */
#include "face_synth.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define SYNTH_PI     3.14159265358979323846
#define SYNTH_TWO_PI 6.28318530717958647692

static const char *const k_motif_names[FACE_SYNTH_MOTIF_COUNT] = {
    "curious",
    "eureka",
    "success",
    "fail",
    "thinking",
    "greeting",
    "warning",
    "celebrate",
    "listening",
    "sleepy",
};

static const char *const k_ambient_names[FACE_SYNTH_AMBIENT_COUNT] = {
    "rain",
    "lofi_hum",
    "hearth",
};

static int str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    while (*a != '\0' && *b != '\0') {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static float clampf(float v, float lo, float hi)
{
    if (!(v == v)) return 0.0f; /* NaN guard */
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static double wrap_phase(double p)
{
    p -= floor(p);
    if (p < 0.0) p += 1.0;
    return p;
}

static float next_white(face_synth_t *s)
{
    uint32_t x = s->rng;
    if (x == 0u) x = 0x6D2B79F5u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    /* Map to [-1.0, 1.0] */
    return ((float)(x >> 8) * (1.0f / 8388608.0f)) - 1.0f;
}

/* Paul Kellet 7-pole pink noise filter (-3 dB/octave warm spectrum). */
static float next_pink(face_synth_t *s)
{
    const float w = next_white(s);
    s->pink_b0 = 0.99886f * s->pink_b0 + w * 0.0555179f;
    s->pink_b1 = 0.99332f * s->pink_b1 + w * 0.0750759f;
    s->pink_b2 = 0.96900f * s->pink_b2 + w * 0.1538520f;
    s->pink_b3 = 0.86650f * s->pink_b3 + w * 0.3104856f;
    s->pink_b4 = 0.55000f * s->pink_b4 + w * 0.5329522f;
    s->pink_b5 = -0.7616f * s->pink_b5 - w * 0.0168980f;
    const float out = (s->pink_b0 + s->pink_b1 + s->pink_b2 + s->pink_b3 +
                       s->pink_b4 + s->pink_b5 + s->pink_b6 + w * 0.5362f) * 0.11f;
    s->pink_b6 = w * 0.115926f;
    return out;
}

static float tri_from_phase(double p)
{
    /* Continuous zero-mean triangle in [-1, 1] starting at 0 */
    const double q = wrap_phase(p + 0.25);
    return (float)(1.0 - 4.0 * fabs(q - 0.5));
}

/* Smooth raised-cosine envelope so note boundaries are 100% click-free. */
static float note_envelope(uint32_t pos, uint32_t len, uint32_t atk_s, uint32_t rel_s)
{
    if (len == 0u || pos >= len) return 0.0f;
    if (atk_s > len / 2u) atk_s = len / 2u;
    if (rel_s > len - atk_s) rel_s = len - atk_s;

    if (atk_s > 0u && pos < atk_s) {
        const float u = (float)pos / (float)atk_s;
        return 0.5f - 0.5f * cosf((float)SYNTH_PI * u);
    }
    if (rel_s > 0u && pos >= len - rel_s) {
        const uint32_t rem = len - 1u - pos;
        const float u = (float)rem / (float)rel_s;
        return 0.5f - 0.5f * cosf((float)SYNTH_PI * u);
    }
    return 1.0f;
}

/* Soft-clip normalized sample strictly inside [-FACE_SYNTH_PEAK_LIMIT, +FACE_SYNTH_PEAK_LIMIT]. */
static int16_t soft_limit_pcm16(face_synth_t *s, float x)
{
    if (!isfinite(x)) x = 0.0f;
    /* One-pole DC blocker (fc ~ 20 Hz @ 44.1 kHz) prevents DC thumps */
    const float y = x - s->dc_prev_in + 0.995f * s->dc_prev_out;
    s->dc_prev_in = x;
    s->dc_prev_out = isfinite(y) ? y : 0.0f;

    /* Smooth rational tanh-like soft clipper: maps (-inf, +inf) -> (-1, +1) */
    const float drive = y * 1.15f;
    const float shaped = drive / (1.0f + fabsf(drive) * 0.45f + (drive * drive) * 0.12f);
    const float clamped = clampf(shaped, -1.0f, 1.0f);
    float scaled = clamped * (float)FACE_SYNTH_PEAK_LIMIT;
    if (scaled > (float)FACE_SYNTH_PEAK_LIMIT) scaled = (float)FACE_SYNTH_PEAK_LIMIT;
    if (scaled < -(float)FACE_SYNTH_PEAK_LIMIT) scaled = -(float)FACE_SYNTH_PEAK_LIMIT;
    return (int16_t)lrintf(scaled);
}

static uint32_t ms_to_samples(uint32_t sr, uint32_t ms)
{
    const uint64_t n = ((uint64_t)sr * (uint64_t)ms + 500u) / 1000u;
    if (n > 0x7FFFFFFFu) return 0x7FFFFFFFu;
    return (uint32_t)n;
}

static void reset_oscillators(face_synth_t *s)
{
    s->phase_car = 0.0;
    s->phase_mod = 0.0;
    for (int i = 0; i < 4; i++) s->phase_v[i] = 0.0;
    s->lfo_phase_a = 0.0;
    s->lfo_phase_b = 0.0;
    s->lp_state_a = 0.0f;
    s->lp_state_b = 0.0f;
    s->event_env = 0.0f;
    s->event_freq_hz = 1200.0f;
    s->event_phase = 0.0;
    s->event_cooldown = 0u;
    s->pink_b0 = s->pink_b1 = s->pink_b2 = s->pink_b3 = 0.0f;
    s->pink_b4 = s->pink_b5 = s->pink_b6 = 0.0f;
    s->dc_prev_in = 0.0f;
    s->dc_prev_out = 0.0f;
}

static void prepare_current_note(face_synth_t *s)
{
    if (s->note_idx >= s->note_count) {
        s->active = false;
        s->mode = FACE_SYNTH_MODE_IDLE;
        s->active_name[0] = '\0';
        s->note_delay_samples = 0u;
        s->note_sample_pos = 0u;
        s->note_sample_len = 0u;
        return;
    }
    const face_synth_note_t *n = &s->notes[s->note_idx];
    uint32_t dms = n->delay_ms;
    if (dms > 10000u) dms = 10000u;
    s->note_delay_samples = (dms > 0u) ? ms_to_samples(s->sample_rate, dms) : 0u;
    uint32_t len = ms_to_samples(s->sample_rate, n->duration_ms);
    if (len == 0u) len = 1u;
    s->note_sample_pos = 0u;
    s->note_sample_len = len;
    s->phase_car = 0.0;
    s->phase_mod = 0.0;
    for (int i = 0; i < 4; i++) s->phase_v[i] = 0.0;
    s->lp_state_a = 0.0f;
}

void face_synth_init(face_synth_t *s, uint32_t sample_rate_hz)
{
    if (s == NULL) return;
    memset(s, 0, sizeof(*s));
    if (sample_rate_hz < 8000u || sample_rate_hz > 96000u) {
        sample_rate_hz = FACE_SYNTH_DEFAULT_RATE;
    }
    s->sample_rate = sample_rate_hz;
    s->rng = 0x5A17C3E1u;
}

void face_synth_stop(face_synth_t *s)
{
    if (s == NULL) return;
    s->active = false;
    s->mode = FACE_SYNTH_MODE_IDLE;
    s->ambient_kind = FACE_SYNTH_AMB_NONE;
    s->active_name[0] = '\0';
    s->note_count = 0u;
    s->note_idx = 0u;
    s->note_delay_samples = 0u;
    s->note_sample_pos = 0u;
    s->note_sample_len = 0u;
    s->amb_sample_pos = 0u;
    s->amb_sample_len = 0u;
    reset_oscillators(s);
}

bool face_synth_motif_valid(const char *name)
{
    if (name == NULL || name[0] == '\0') return false;
    for (size_t i = 0; i < FACE_SYNTH_MOTIF_COUNT; i++) {
        if (str_eq_ci(name, k_motif_names[i])) return true;
    }
    return false;
}

bool face_synth_ambient_valid(const char *name)
{
    if (name == NULL || name[0] == '\0') return false;
    for (size_t i = 0; i < FACE_SYNTH_AMBIENT_COUNT; i++) {
        if (str_eq_ci(name, k_ambient_names[i])) return true;
    }
    return false;
}

const char *face_synth_motif_name(size_t idx)
{
    if (idx >= FACE_SYNTH_MOTIF_COUNT) return NULL;
    return k_motif_names[idx];
}

const char *face_synth_ambient_name(size_t idx)
{
    if (idx >= FACE_SYNTH_AMBIENT_COUNT) return NULL;
    return k_ambient_names[idx];
}

static face_synth_note_t mk_note(face_synth_wave_t wave, float f0, float f1,
                                 uint32_t dur_ms, float gain,
                                 float fm_ratio, float fm_index,
                                 uint16_t atk_ms, uint16_t rel_ms,
                                 int8_t chord_mode)
{
    face_synth_note_t n;
    memset(&n, 0, sizeof(n));
    n.wave = wave;
    n.freq_start_hz = f0;
    n.freq_end_hz = f1;
    n.duration_ms = dur_ms;
    n.gain = gain;
    n.fm_ratio = fm_ratio;
    n.fm_index = fm_index;
    n.attack_ms = atk_ms;
    n.release_ms = rel_ms;
    n.chord_mode = chord_mode;
    return n;
}

static size_t build_motif_notes(const char *name, face_synth_note_t out[FACE_SYNTH_MAX_NOTES],
                                const char **canon_out)
{
    size_t k = 0;
    if (str_eq_ci(name, "curious")) {
        /* WALL-E inquisitive rising two-syllable chirp */
        *canon_out = "curious";
        out[k++] = mk_note(FACE_SYNTH_FM, 460.0f, 590.0f, 110, 0.58f, 2.0f, 1.4f, 8, 22, 0);
        out[k++] = mk_note(FACE_SYNTH_SINE, 0.0f, 0.0f, 35, 0.0f, 0.0f, 0.0f, 0, 0, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 560.0f, 980.0f, 195, 0.64f, 1.5f, 1.8f, 10, 45, 0);
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 1046.5f, 1046.5f, 110, 0.35f, 0.0f, 0.0f, 4, 70, 0);
    } else if (str_eq_ci(name, "eureka")) {
        /* Bright spark arpeggio -> soaring FM chime -> warm maj9 bloom */
        *canon_out = "eureka";
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 587.33f, 587.33f, 75, 0.55f, 0.0f, 0.0f, 4, 45, 0);
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 739.99f, 739.99f, 75, 0.58f, 0.0f, 0.0f, 4, 45, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 880.0f, 1318.5f, 135, 0.62f, 2.0f, 2.1f, 6, 35, 0);
        out[k++] = mk_note(FACE_SYNTH_CHORD, 587.33f, 587.33f, 330, 0.68f, 0.0f, 0.0f, 18, 170, FACE_SYNTH_CHORD_MAJ9);
    } else if (str_eq_ci(name, "success")) {
        /* Crisp warm marimba triad resolving into bright Cmaj9 chord */
        *canon_out = "success";
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 523.25f, 523.25f, 90, 0.60f, 0.0f, 0.0f, 4, 50, 0);
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 659.25f, 659.25f, 90, 0.62f, 0.0f, 0.0f, 4, 50, 0);
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 783.99f, 783.99f, 100, 0.65f, 0.0f, 0.0f, 4, 55, 0);
        out[k++] = mk_note(FACE_SYNTH_CHORD, 523.25f, 523.25f, 320, 0.68f, 0.0f, 0.0f, 16, 160, FACE_SYNTH_CHORD_MAJ9);
    } else if (str_eq_ci(name, "fail")) {
        /* Gentle empathetic downward sigh (never harsh or buzzing) */
        *canon_out = "fail";
        out[k++] = mk_note(FACE_SYNTH_TRI, 440.0f, 369.99f, 170, 0.56f, 0.0f, 0.0f, 12, 35, 0);
        out[k++] = mk_note(FACE_SYNTH_SINE, 0.0f, 0.0f, 30, 0.0f, 0.0f, 0.0f, 0, 0, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 349.23f, 246.94f, 290, 0.54f, 1.5f, 0.9f, 14, 120, 0);
    } else if (str_eq_ci(name, "thinking")) {
        /* Playful contemplative boop-bop-beep cadence */
        *canon_out = "thinking";
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 440.0f, 440.0f, 105, 0.50f, 0.0f, 0.0f, 5, 65, 0);
        out[k++] = mk_note(FACE_SYNTH_SINE, 0.0f, 0.0f, 55, 0.0f, 0.0f, 0.0f, 0, 0, 0);
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 523.25f, 523.25f, 105, 0.48f, 0.0f, 0.0f, 5, 65, 0);
        out[k++] = mk_note(FACE_SYNTH_SINE, 0.0f, 0.0f, 55, 0.0f, 0.0f, 0.0f, 0, 0, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 493.88f, 587.33f, 155, 0.52f, 2.0f, 1.1f, 8, 70, 0);
    } else if (str_eq_ci(name, "greeting")) {
        /* Friendly two-part robot hello */
        *canon_out = "greeting";
        out[k++] = mk_note(FACE_SYNTH_FM, 523.25f, 783.99f, 130, 0.62f, 2.0f, 1.9f, 8, 28, 0);
        out[k++] = mk_note(FACE_SYNTH_SINE, 0.0f, 0.0f, 40, 0.0f, 0.0f, 0.0f, 0, 0, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 659.25f, 1046.5f, 150, 0.64f, 1.5f, 1.5f, 8, 35, 0);
        out[k++] = mk_note(FACE_SYNTH_CHORD, 523.25f, 523.25f, 200, 0.55f, 0.0f, 0.0f, 12, 110, FACE_SYNTH_CHORD_SUS2);
    } else if (str_eq_ci(name, "warning")) {
        /* Clear double-pulse amber alert: attentive, warm, non-grating */
        *canon_out = "warning";
        out[k++] = mk_note(FACE_SYNTH_FM, 622.25f, 587.33f, 140, 0.64f, 1.5f, 1.6f, 8, 35, 0);
        out[k++] = mk_note(FACE_SYNTH_SINE, 0.0f, 0.0f, 85, 0.0f, 0.0f, 0.0f, 0, 0, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 622.25f, 523.25f, 180, 0.66f, 1.5f, 1.8f, 8, 60, 0);
    } else if (str_eq_ci(name, "celebrate")) {
        /* Sparkling fanfare + playful R2-D2 trill + lush maj9 chord */
        *canon_out = "celebrate";
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 523.25f, 523.25f, 75, 0.58f, 0.0f, 0.0f, 4, 40, 0);
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 659.25f, 659.25f, 75, 0.60f, 0.0f, 0.0f, 4, 40, 0);
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 783.99f, 783.99f, 75, 0.62f, 0.0f, 0.0f, 4, 40, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 987.77f, 1318.5f, 110, 0.62f, 1.5f, 1.5f, 6, 25, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 1174.7f, 987.77f, 85, 0.56f, 1.5f, 1.3f, 6, 22, 0);
        out[k++] = mk_note(FACE_SYNTH_FM, 1046.5f, 1396.9f, 115, 0.62f, 1.5f, 1.5f, 6, 30, 0);
        out[k++] = mk_note(FACE_SYNTH_CHORD, 523.25f, 523.25f, 380, 0.72f, 0.0f, 0.0f, 18, 200, FACE_SYNTH_CHORD_MAJ9);
    } else if (str_eq_ci(name, "listening")) {
        /* Crisp inviting ready chime */
        *canon_out = "listening";
        out[k++] = mk_note(FACE_SYNTH_MARIMBA, 659.25f, 659.25f, 85, 0.56f, 0.0f, 0.0f, 4, 45, 0);
        out[k++] = mk_note(FACE_SYNTH_SINE, 987.77f, 1046.5f, 170, 0.58f, 0.0f, 0.0f, 8, 95, 0);
    } else if (str_eq_ci(name, "sleepy")) {
        /* Dreamy gentle descending lullaby yawn */
        *canon_out = "sleepy";
        out[k++] = mk_note(FACE_SYNTH_SINE, 440.0f, 329.63f, 260, 0.48f, 0.0f, 0.0f, 35, 70, 0);
        out[k++] = mk_note(FACE_SYNTH_TRI, 329.63f, 261.63f, 260, 0.44f, 0.0f, 0.0f, 30, 80, 0);
        out[k++] = mk_note(FACE_SYNTH_CHORD, 261.63f, 261.63f, 360, 0.42f, 0.0f, 0.0f, 45, 220, FACE_SYNTH_CHORD_MIN7);
    }
    return k;
}

bool face_synth_start_motif(face_synth_t *s, const char *name)
{
    if (s == NULL || name == NULL || name[0] == '\0') return false;
    if (s->sample_rate < 8000u) face_synth_init(s, FACE_SYNTH_DEFAULT_RATE);

    face_synth_note_t seq[FACE_SYNTH_MAX_NOTES];
    const char *canon = NULL;
    const size_t count = build_motif_notes(name, seq, &canon);
    if (count == 0u || canon == NULL) return false;

    reset_oscillators(s);
    memcpy(s->notes, seq, count * sizeof(seq[0]));
    s->note_count = count;
    s->note_idx = 0u;
    s->mode = FACE_SYNTH_MODE_MOTIF;
    s->ambient_kind = FACE_SYNTH_AMB_NONE;
    snprintf(s->active_name, sizeof(s->active_name), "%s", canon);
    s->active = true;
    prepare_current_note(s);
    return true;
}

bool face_synth_start_ambient(face_synth_t *s, const char *name, uint32_t duration_ms)
{
    if (s == NULL || name == NULL || name[0] == '\0') return false;
    if (s->sample_rate < 8000u) face_synth_init(s, FACE_SYNTH_DEFAULT_RATE);

    face_synth_ambient_t kind = FACE_SYNTH_AMB_NONE;
    const char *canon = NULL;
    if (str_eq_ci(name, "rain")) {
        kind = FACE_SYNTH_AMB_RAIN;
        canon = "rain";
    } else if (str_eq_ci(name, "lofi_hum")) {
        kind = FACE_SYNTH_AMB_LOFI_HUM;
        canon = "lofi_hum";
    } else if (str_eq_ci(name, "hearth")) {
        kind = FACE_SYNTH_AMB_HEARTH;
        canon = "hearth";
    } else {
        return false;
    }

    reset_oscillators(s);
    s->mode = FACE_SYNTH_MODE_AMBIENT;
    s->ambient_kind = kind;
    snprintf(s->active_name, sizeof(s->active_name), "%s", canon);
    s->amb_sample_pos = 0u;
    s->amb_sample_len = (duration_ms > 0u)
                            ? (((uint64_t)s->sample_rate * (uint64_t)duration_ms + 500u) / 1000u)
                            : 0u;
    s->note_count = 0u;
    s->note_idx = 0u;
    s->active = true;
    return true;
}

bool face_synth_start_notes(face_synth_t *s, const face_synth_note_t *notes, size_t count)
{
    if (s == NULL || notes == NULL || count == 0u || count > FACE_SYNTH_MAX_NOTES) {
        return false;
    }
    if (s->sample_rate < 8000u) face_synth_init(s, FACE_SYNTH_DEFAULT_RATE);

    for (size_t i = 0; i < count; i++) {
        if (notes[i].duration_ms == 0u) return false;
    }

    reset_oscillators(s);
    memcpy(s->notes, notes, count * sizeof(notes[0]));
    for (size_t i = 0; i < count; i++) {
        if (s->notes[i].duration_ms > 30000u) s->notes[i].duration_ms = 30000u;
    }
    s->note_count = count;
    s->note_idx = 0u;
    s->mode = FACE_SYNTH_MODE_NOTES;
    s->ambient_kind = FACE_SYNTH_AMB_NONE;
    snprintf(s->active_name, sizeof(s->active_name), "custom");
    s->active = true;
    prepare_current_note(s);
    return true;
}

static float synth_note_sample(face_synth_t *s)
{
    const face_synth_note_t *n = &s->notes[s->note_idx];
    const float sr = (float)s->sample_rate;
    const float u = (s->note_sample_len > 1u)
                        ? ((float)s->note_sample_pos / (float)(s->note_sample_len - 1u))
                        : 0.0f;

    const float f0 = (n->freq_start_hz > 0.0f && isfinite(n->freq_start_hz))
                         ? clampf(n->freq_start_hz, 20.0f, sr * 0.42f)
                         : 0.0f;
    const float f1 = (n->freq_end_hz > 0.0f && isfinite(n->freq_end_hz))
                         ? clampf(n->freq_end_hz, 20.0f, sr * 0.42f)
                         : f0;
    const float gain = (n->gain > 0.0f && isfinite(n->gain)) ? clampf(n->gain, 0.0f, 1.0f) : 0.65f;

    /* Rest / silence */
    if (f0 <= 0.0f && n->wave != FACE_SYNTH_NOISE) {
        return 0.0f;
    }

    /* Smooth cosine-eased frequency glide */
    const float ease = 0.5f - 0.5f * cosf((float)SYNTH_PI * u);
    const float freq = f0 + (f1 - f0) * ease;

    uint32_t atk_ms = n->attack_ms;
    uint32_t rel_ms = n->release_ms;
    if (atk_ms == 0u) {
        atk_ms = (n->wave == FACE_SYNTH_MARIMBA) ? 4u : 10u;
    }
    if (rel_ms == 0u) {
        rel_ms = (n->wave == FACE_SYNTH_MARIMBA) ? 45u : 28u;
    }
    const float env = note_envelope(s->note_sample_pos, s->note_sample_len,
                                    ms_to_samples(s->sample_rate, atk_ms),
                                    ms_to_samples(s->sample_rate, rel_ms));
    float sample = 0.0f;

    switch (n->wave) {
    case FACE_SYNTH_SINE: {
        const double inc = (double)freq / (double)s->sample_rate;
        sample = (float)sin(SYNTH_TWO_PI * s->phase_car) * 0.92f +
                 (float)sin(SYNTH_TWO_PI * wrap_phase(s->phase_car * 2.0)) * 0.08f;
        s->phase_car = wrap_phase(s->phase_car + inc);
        break;
    }
    case FACE_SYNTH_TRI: {
        const double inc = (double)freq / (double)s->sample_rate;
        sample = tri_from_phase(s->phase_car);
        s->phase_car = wrap_phase(s->phase_car + inc);
        break;
    }
    case FACE_SYNTH_FM: {
        const float ratio = (n->fm_ratio > 0.0f && isfinite(n->fm_ratio))
                                ? clampf(n->fm_ratio, 0.25f, 8.0f)
                                : 2.0f;
        const float idx_base = (n->fm_index > 0.0f && isfinite(n->fm_index))
                                   ? clampf(n->fm_index, 0.0f, 6.0f)
                                   : 2.0f;
        /* Modulation depth decays gracefully + gentle upper-register anti-harsh rolloff */
        const float mod_hz = freq * ratio;
        const float reg_scale = (mod_hz > 2800.0f) ? clampf(2800.0f / mod_hz, 0.35f, 1.0f) : 1.0f;
        const float mod_idx = idx_base * reg_scale * (0.35f + 0.65f * expf(-3.2f * u));
        const double mod_val = sin(SYNTH_TWO_PI * s->phase_mod);
        sample = (float)sin(SYNTH_TWO_PI * s->phase_car + (double)mod_idx * mod_val);
        s->phase_car = wrap_phase(s->phase_car + (double)freq / (double)s->sample_rate);
        s->phase_mod = wrap_phase(s->phase_mod + (double)(freq * ratio) / (double)s->sample_rate);
        break;
    }
    case FACE_SYNTH_MARIMBA: {
        /* Wooden marimba bar: fundamental + fast-decaying ~3.98x overtone + gentle 2x warmth */
        const float t_sec = (float)s->note_sample_pos / sr;
        const float body_dec = expf(-t_sec * 10.5f);
        const float wood_dec = expf(-t_sec * 42.0f);
        const float f_fund = (float)sin(SYNTH_TWO_PI * s->phase_car) * body_dec;
        const float f_wood = (float)sin(SYNTH_TWO_PI * s->phase_mod) * wood_dec * 0.28f;
        const float f_warm = (float)sin(SYNTH_TWO_PI * s->phase_v[0]) * expf(-t_sec * 18.0f) * 0.14f;
        sample = (f_fund + f_wood + f_warm) * 0.90f;
        s->phase_car = wrap_phase(s->phase_car + (double)freq / (double)s->sample_rate);
        s->phase_mod = wrap_phase(s->phase_mod + (double)(freq * 3.98f) / (double)s->sample_rate);
        s->phase_v[0] = wrap_phase(s->phase_v[0] + (double)(freq * 2.0f) / (double)s->sample_rate);
        break;
    }
    case FACE_SYNTH_CHORD: {
        /* Warm 4-voice chord (ratios: root, 3rd/2nd, 5th, 9th/7th/oct) */
        static const float k_ratios[4][4] = {
            { 1.0f, 1.25992f, 1.49831f, 2.24492f }, /* MAJ9: 1, M3, 5, 9 */
            { 1.0f, 1.25992f, 1.49831f, 2.00000f }, /* MAJ:  1, M3, 5, 8 */
            { 1.0f, 1.18921f, 1.49831f, 1.78180f }, /* MIN7: 1, m3, 5, m7 */
            { 1.0f, 1.12246f, 1.49831f, 2.00000f }, /* SUS2: 1, M2, 5, 8 */
        };
        int cm = (int)n->chord_mode;
        if (cm < 0 || cm > 3) cm = 0;
        const float wts[4] = { 0.34f, 0.26f, 0.24f, 0.16f };
        float acc = 0.0f;
        for (int vi = 0; vi < 4; vi++) {
            const float vf = freq * k_ratios[cm][vi];
            if (vf < sr * 0.44f) {
                const float voice = 0.75f * (float)sin(SYNTH_TWO_PI * s->phase_v[vi]) +
                                    0.25f * tri_from_phase(s->phase_v[vi]);
                acc += voice * wts[vi];
                s->phase_v[vi] = wrap_phase(s->phase_v[vi] + (double)vf / (double)s->sample_rate);
            }
        }
        sample = acc;
        break;
    }
    case FACE_SYNTH_NOISE: {
        const float pink = next_pink(s);
        /* Gentle one-pole low-pass tuned by freq (defaults to warm ~1800 Hz) */
        const float fc = (freq > 40.0f) ? freq : 1800.0f;
        const float alpha = clampf((float)(SYNTH_TWO_PI * (double)fc / ((double)sr + SYNTH_TWO_PI * (double)fc)),
                                   0.01f, 0.95f);
        s->lp_state_a += alpha * (pink - s->lp_state_a);
        sample = s->lp_state_a * 1.45f;
        break;
    }
    default:
        sample = 0.0f;
        break;
    }

    return sample * env * gain;
}

static float synth_ambient_sample(face_synth_t *s)
{
    const float sr = (float)s->sample_rate;
    const uint32_t fade_s = ms_to_samples(s->sample_rate, 250u);
    float fade = 1.0f;
    if (fade_s > 0u && s->amb_sample_pos < (uint64_t)fade_s) {
        const float u = (float)s->amb_sample_pos / (float)fade_s;
        fade = 0.5f - 0.5f * cosf((float)SYNTH_PI * u);
    }
    if (s->amb_sample_len > 0u && fade_s > 0u) {
        const uint64_t rem = (s->amb_sample_pos < s->amb_sample_len)
                                 ? (s->amb_sample_len - 1u - s->amb_sample_pos)
                                 : 0u;
        if (rem < (uint64_t)fade_s) {
            const float u = (float)rem / (float)fade_s;
            const float f_out = 0.5f - 0.5f * cosf((float)SYNTH_PI * u);
            if (f_out < fade) fade = f_out;
        }
    }

    float out = 0.0f;
    switch (s->ambient_kind) {
    case FACE_SYNTH_AMB_RAIN: {
        /* Gentle LFO-modulated rainfall pink noise + delicate occasional raindrop pings */
        const float pink = next_pink(s);
        const float lfo = 0.5f + 0.5f * (float)sin(SYNTH_TWO_PI * s->lfo_phase_a);
        s->lfo_phase_a = wrap_phase(s->lfo_phase_a + 0.17 / (double)s->sample_rate);
        const float fc = 900.0f + 750.0f * lfo;
        const float alpha = clampf((float)(SYNTH_TWO_PI * (double)fc / ((double)sr + SYNTH_TWO_PI * (double)fc)),
                                   0.02f, 0.55f);
        s->lp_state_a += alpha * (pink - s->lp_state_a);

        /* Soft occasional water droplet ping */
        if (s->event_cooldown > 0u) {
            s->event_cooldown--;
        } else {
            const float r = next_white(s);
            if (r > 0.9965f) {
                s->event_env = 0.16f + 0.10f * fabsf(next_white(s));
                s->event_freq_hz = 1200.0f + 1600.0f * (0.5f + 0.5f * next_white(s));
                s->event_phase = 0.0;
                s->event_cooldown = ms_to_samples(s->sample_rate, 65u);
            }
        }
        float drop = 0.0f;
        if (s->event_env > 0.0005f) {
            drop = (float)sin(SYNTH_TWO_PI * s->event_phase) * s->event_env;
            s->event_phase = wrap_phase(s->event_phase + (double)s->event_freq_hz / (double)s->sample_rate);
            s->event_env *= expf(-65.0f / sr);
        }
        out = (s->lp_state_a * 0.55f + drop * 0.45f) * 0.72f;
        break;
    }
    case FACE_SYNTH_AMB_LOFI_HUM: {
        /* Cozy warm lo-fi desk drone: subtle tape hiss + breathing maj7 pad */
        const float pink = next_pink(s);
        const float a_tape = clampf((float)(SYNTH_TWO_PI * 420.0 / ((double)sr + SYNTH_TWO_PI * 420.0)), 0.01f, 0.35f);
        s->lp_state_a += a_tape * (pink - s->lp_state_a);

        const float breath = 0.78f + 0.22f * (float)sin(SYNTH_TWO_PI * s->lfo_phase_a);
        const float wobble = 1.0f + 0.0022f * (float)sin(SYNTH_TWO_PI * s->lfo_phase_b);
        s->lfo_phase_a = wrap_phase(s->lfo_phase_a + 0.14 / (double)s->sample_rate);
        s->lfo_phase_b = wrap_phase(s->lfo_phase_b + 0.62 / (double)s->sample_rate);

        /* Warm Cmaj7 low pad: C3, E3, G3, B3 */
        static const float k_pad[4] = { 130.81f, 164.81f, 196.00f, 246.94f };
        const float wts[4] = { 0.36f, 0.24f, 0.24f, 0.16f };
        float pad = 0.0f;
        for (int vi = 0; vi < 4; vi++) {
            pad += (float)sin(SYNTH_TWO_PI * s->phase_v[vi]) * wts[vi];
            s->phase_v[vi] = wrap_phase(s->phase_v[vi] + (double)(k_pad[vi] * wobble) / (double)s->sample_rate);
        }
        out = (pad * 0.44f * breath + s->lp_state_a * 0.24f) * 0.80f;
        break;
    }
    case FACE_SYNTH_AMB_HEARTH: {
        /* Cozy fireplace: deep warm ember rumble + organic soft wood crackles */
        const float pink = next_pink(s);
        const float flicker = 0.72f + 0.28f * (float)sin(SYNTH_TWO_PI * s->lfo_phase_a);
        s->lfo_phase_a = wrap_phase(s->lfo_phase_a + 0.43 / (double)s->sample_rate);
        const float a_low = clampf((float)(SYNTH_TWO_PI * 190.0 / ((double)sr + SYNTH_TWO_PI * 190.0)), 0.005f, 0.25f);
        s->lp_state_a += a_low * (pink - s->lp_state_a);
        s->lp_state_b += a_low * (s->lp_state_a - s->lp_state_b);

        if (s->event_cooldown > 0u) {
            s->event_cooldown--;
        } else {
            const float r = next_white(s);
            if (r > 0.9972f) {
                s->event_env = 0.30f + 0.25f * fabsf(next_white(s));
                s->event_freq_hz = 1600.0f + 2200.0f * (0.5f + 0.5f * next_white(s));
                s->event_phase = 0.0;
                s->event_cooldown = ms_to_samples(s->sample_rate, 35u);
            }
        }
        float crackle = 0.0f;
        if (s->event_env > 0.001f) {
            const float pop_w = next_white(s);
            crackle = (0.55f * pop_w + 0.45f * (float)sin(SYNTH_TWO_PI * s->event_phase)) * s->event_env;
            s->event_phase = wrap_phase(s->event_phase + (double)s->event_freq_hz / (double)s->sample_rate);
            s->event_env *= expf(-240.0f / sr);
        }
        out = (s->lp_state_b * 1.15f * flicker + crackle * 0.42f) * 0.72f;
        break;
    }
    default:
        out = 0.0f;
        break;
    }

    return out * fade;
}

size_t face_synth_render(face_synth_t *s, int16_t *out, size_t max_frames)
{
    if (s == NULL || out == NULL || max_frames == 0u || !s->active) {
        return 0u;
    }
    if (s->sample_rate < 8000u) {
        s->active = false;
        return 0u;
    }

    size_t produced = 0u;
    if (s->mode == FACE_SYNTH_MODE_AMBIENT) {
        while (produced < max_frames && s->active) {
            if (s->amb_sample_len > 0u && s->amb_sample_pos >= s->amb_sample_len) {
                s->active = false;
                s->mode = FACE_SYNTH_MODE_IDLE;
                s->ambient_kind = FACE_SYNTH_AMB_NONE;
                s->active_name[0] = '\0';
                break;
            }
            const float v = synth_ambient_sample(s);
            out[produced++] = soft_limit_pcm16(s, v);
            s->amb_sample_pos++;
        }
        return produced;
    }

    if (s->mode == FACE_SYNTH_MODE_MOTIF || s->mode == FACE_SYNTH_MODE_NOTES) {
        while (produced < max_frames && s->active) {
            if (s->note_idx >= s->note_count) {
                s->active = false;
                s->mode = FACE_SYNTH_MODE_IDLE;
                s->active_name[0] = '\0';
                break;
            }
            if (s->note_delay_samples > 0u) {
                out[produced++] = soft_limit_pcm16(s, 0.0f);
                s->note_delay_samples--;
                continue;
            }
            const float v = synth_note_sample(s);
            out[produced++] = soft_limit_pcm16(s, v);
            s->note_sample_pos++;
            if (s->note_sample_pos >= s->note_sample_len) {
                s->note_idx++;
                prepare_current_note(s);
            }
        }
        return produced;
    }

    s->active = false;
    return 0u;
}

bool face_synth_is_active(const face_synth_t *s)
{
    return s != NULL && s->active;
}

const char *face_synth_mode_name(const face_synth_t *s)
{
    if (s == NULL || !s->active) return "idle";
    switch (s->mode) {
    case FACE_SYNTH_MODE_MOTIF:   return "motif";
    case FACE_SYNTH_MODE_AMBIENT: return "ambient";
    case FACE_SYNTH_MODE_NOTES:   return "notes";
    default:                      return "idle";
    }
}

const char *face_synth_active_name(const face_synth_t *s)
{
    if (s == NULL || !s->active) return "";
    return s->active_name;
}

uint32_t face_synth_remaining_ms(const face_synth_t *s)
{
    if (s == NULL || !s->active || s->sample_rate < 8000u) return 0u;
    if (s->mode == FACE_SYNTH_MODE_AMBIENT) {
        if (s->amb_sample_len == 0u) return 0u; /* continuous / unbounded */
        if (s->amb_sample_pos >= s->amb_sample_len) return 0u;
        const uint64_t rem = s->amb_sample_len - s->amb_sample_pos;
        return (uint32_t)((rem * 1000u) / s->sample_rate);
    }
    uint64_t rem_samples = 0u;
    if (s->note_idx < s->note_count) {
        rem_samples += (uint64_t)s->note_delay_samples;
        if (s->note_sample_pos < s->note_sample_len) {
            rem_samples += (uint64_t)(s->note_sample_len - s->note_sample_pos);
        }
    }
    for (size_t i = s->note_idx + 1u; i < s->note_count; i++) {
        uint32_t dms = s->notes[i].delay_ms;
        if (dms > 10000u) dms = 10000u;
        if (dms > 0u) {
            rem_samples += (uint64_t)ms_to_samples(s->sample_rate, dms);
        }
        rem_samples += (uint64_t)ms_to_samples(s->sample_rate, s->notes[i].duration_ms);
    }
    return (uint32_t)((rem_samples * 1000u) / s->sample_rate);
}

int face_synth_status_json(const face_synth_t *s, char *buf, size_t cap)
{
    if (s == NULL || buf == NULL || cap < 64u) return -1;
    const int n = snprintf(buf, cap,
                           "{\"active\":%s,\"mode\":\"%s\",\"name\":\"%s\","
                           "\"sample_rate\":%u,\"remaining_ms\":%u}",
                           s->active ? "true" : "false",
                           face_synth_mode_name(s),
                           face_synth_active_name(s),
                           (unsigned)(s->sample_rate ? s->sample_rate : FACE_SYNTH_DEFAULT_RATE),
                           (unsigned)face_synth_remaining_ms(s));
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}
