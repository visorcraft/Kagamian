/*
 * face_sense: pure-C99 acoustic cue & room light-sync analyzer.
 * Zero heap allocation; safe across 8..48 kHz PCM16 chunk sizes.
 */
#include "face_sense.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define SENSE_MIN_DB               (-90.0f)
#define SENSE_CLAP_COOLDOWN_MS     2500
#define SENSE_KNOCK_COOLDOWN_MS    2200
#define SENSE_ALARM_COOLDOWN_MS    4000
#define SENSE_NOISY_COOLDOWN_MS    4000

static float clampf(float v, float lo, float hi)
{
    if (!(v == v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float rms_to_db(float rms)
{
    if (rms <= 3.16228e-5f) return SENSE_MIN_DB; /* 10^(-90/20) */
    const float db = 20.0f * log10f(rms);
    return clampf(db, SENSE_MIN_DB, 0.0f);
}

void face_sense_init(face_sense_t *s)
{
    if (s == NULL) return;
    memset(s, 0, sizeof(*s));
    s->ambient_db = SENSE_MIN_DB;
    s->noise_floor_rms = 0.005f;
}

void face_sense_reset(face_sense_t *s)
{
    face_sense_init(s);
}

const char *face_sense_cue_name(face_sense_cue_t cue)
{
    switch (cue) {
    case FACE_SENSE_CUE_DOUBLE_CLAP: return "double_clap";
    case FACE_SENSE_CUE_KNOCK:       return "knock";
    case FACE_SENSE_CUE_ALARM:       return "alarm";
    case FACE_SENSE_CUE_NOISY:       return "noisy";
    default:                         return "none";
    }
}

static bool try_emit_cue(face_sense_t *s, face_sense_cue_t cue, int32_t cooldown_ms,
                         float conf, face_sense_result_t *res)
{
    if ((int)cue <= 0 || (int)cue >= FACE_SENSE_CUE_COUNT) return false;
    if (s->cue_cooldown_ms[cue] > 0) return false;
    s->cue_cooldown_ms[cue] = cooldown_ms;
    s->last_cue = cue;
    s->cue_count++;
    if (res != NULL) {
        res->cue = cue;
        res->cue_confidence = clampf(conf, 0.0f, 1.0f);
    }
    return true;
}

void face_sense_process_pcm16(face_sense_t *s, const int16_t *samples, size_t count,
                              uint32_t sample_rate_hz, face_sense_result_t *out)
{
    face_sense_result_t res;
    memset(&res, 0, sizeof(res));
    res.chunk_db = SENSE_MIN_DB;
    res.ambient_db = (s != NULL) ? s->ambient_db : SENSE_MIN_DB;

    if (s == NULL || samples == NULL || count == 0u || sample_rate_hz == 0u) {
        if (out != NULL) *out = res;
        return;
    }

    uint32_t dt_ms = (uint32_t)(((uint64_t)count * 1000u + (sample_rate_hz / 2u)) / sample_rate_hz);
    if (dt_ms == 0u) dt_ms = 1u;
    if (dt_ms > 500u) dt_ms = 500u;

    /* Tick down cooldowns & refractory timers. */
    s->now_ms += dt_ms;
    for (int i = 0; i < FACE_SENSE_CUE_COUNT; i++) {
        if (s->cue_cooldown_ms[i] > 0) {
            s->cue_cooldown_ms[i] -= (int32_t)dt_ms;
            if (s->cue_cooldown_ms[i] < 0) s->cue_cooldown_ms[i] = 0;
        }
    }
    if (s->impulse_lockout_ms > 0) {
        s->impulse_lockout_ms -= (int32_t)dt_ms;
        if (s->impulse_lockout_ms < 0) s->impulse_lockout_ms = 0;
    }

    /* 1. Compute DC mean first so hardware mic bias doesn't skew ZCR or RMS. */
    double sum_dc = 0.0;
    for (size_t i = 0; i < count; i++) {
        sum_dc += (double)samples[i];
    }
    const float dc = (float)(sum_dc / (double)count);

    /* 2. Compute RMS, peak, zero crossings, and fractional positive-crossing period regularity. */
    double sum_sq = 0.0;
    float max_abs = 0.0f;
    size_t crossings = 0u;
    float prev_v = (float)samples[0] - dc;
    float last_pos_zc = -1.0f;
    double per_sum = 0.0;
    double per_sq_sum = 0.0;
    int per_count = 0;

    for (size_t i = 0; i < count; i++) {
        const float v = (float)samples[i] - dc;
        const float av = fabsf(v);
        sum_sq += (double)v * (double)v;
        if (av > max_abs) max_abs = av;

        if (i > 0u) {
            if ((prev_v < 0.0f && v >= 0.0f) || (prev_v >= 0.0f && v < 0.0f)) {
                crossings++;
            }
            if (prev_v < 0.0f && v >= 0.0f) {
                const float denom = v - prev_v;
                const float frac = (denom > 1e-6f) ? (-prev_v / denom) : 0.0f;
                const float zc_pos = (float)(i - 1u) + clampf(frac, 0.0f, 1.0f);
                if (last_pos_zc >= 0.0f) {
                    const float period = zc_pos - last_pos_zc;
                    if (period >= 1.5f) {
                        per_sum += (double)period;
                        per_sq_sum += (double)period * (double)period;
                        per_count++;
                    }
                }
                last_pos_zc = zc_pos;
            }
        }
        prev_v = v;
    }

    const float rms = clampf((float)sqrt(sum_sq / (double)count) / 32768.0f, 0.0f, 1.0f);
    const float peak = clampf(max_abs / 32768.0f, 0.0f, 1.0f);
    const float crest = (rms > 1e-4f) ? (peak / rms) : 1.0f;
    const float chunk_db = rms_to_db(rms);
    const float zcr = (count > 1u) ? ((float)crossings / (float)(count - 1u)) : 0.0f;
    const float zcr_hz = 0.5f * zcr * (float)sample_rate_hz;

    /* Tonality score from period regularity (near 1.0 for pure narrow-band sine/beep). */
    float tonality = 0.0f;
    if (per_count >= 4 && rms >= 0.025f) {
        const double mean_p = per_sum / (double)per_count;
        double var_p = (per_sq_sum / (double)per_count) - (mean_p * mean_p);
        if (var_p < 0.0) var_p = 0.0;
        const float cv = (mean_p > 1e-3) ? (float)(sqrt(var_p) / mean_p) : 1.0f;
        /* Pure tone has cv < 0.08 and crest ~ 1.414 */
        const float reg = clampf(1.0f - cv * 4.5f, 0.0f, 1.0f);
        const float crest_ok = (crest >= 1.15f && crest <= 1.95f) ? 1.0f : 0.35f;
        tonality = reg * crest_ok;
    }

    if (!s->initialized) {
        s->initialized = true;
        s->ambient_db = chunk_db;
        s->noise_floor_rms = clampf(rms, 0.002f, 0.12f);
        s->prev_rms = rms;
        s->prev_peak = peak;
    }

    /* Update smoothed ambient dB & slow adaptive noise floor. */
    s->ambient_db = s->ambient_db * 0.90f + chunk_db * 0.10f;
    const float floor_before = s->noise_floor_rms;
    if (rms < s->noise_floor_rms) {
        s->noise_floor_rms = s->noise_floor_rms * 0.85f + rms * 0.15f;
    } else if (rms < s->noise_floor_rms * 2.5f) {
        s->noise_floor_rms = s->noise_floor_rms * 0.985f + rms * 0.015f;
    }
    s->noise_floor_rms = clampf(s->noise_floor_rms, 0.002f, 0.15f);

    /* 3. Narrow-band steady / periodic alarm detection. */
    const bool tonal_alarm_chunk = (rms >= 0.045f && tonality >= 0.72f &&
                                    zcr_hz >= 700.0f && zcr_hz <= 6500.0f);
    if (tonal_alarm_chunk) {
        const bool same_freq = (s->alarm_freq_hz <= 0.0f) ||
                               (fabsf(zcr_hz - s->alarm_freq_hz) <= s->alarm_freq_hz * 0.12f);
        if (!same_freq) {
            s->alarm_tonal_ms = 0u;
            s->alarm_beep_count = 0;
            s->alarm_freq_hz = zcr_hz;
        } else if (s->alarm_freq_hz <= 0.0f) {
            s->alarm_freq_hz = zcr_hz;
        } else {
            s->alarm_freq_hz = s->alarm_freq_hz * 0.85f + zcr_hz * 0.15f;
        }
        s->alarm_tonal_ms += dt_ms;
        s->alarm_gap_ms = 0u;
        if (!s->alarm_in_beep && s->alarm_tonal_ms >= 60u) {
            s->alarm_in_beep = true;
            s->alarm_beep_count++;
        }
        /* Trigger alarm on steady continuous tone >= 550 ms OR >= 3 periodic beeps */
        if (s->alarm_tonal_ms >= 550u || s->alarm_beep_count >= 3) {
            if (try_emit_cue(s, FACE_SENSE_CUE_ALARM, SENSE_ALARM_COOLDOWN_MS,
                             clampf(tonality, 0.75f, 1.0f), &res)) {
                s->alarm_beep_count = 0;
                s->alarm_tonal_ms = 0u;
                s->alarm_in_beep = false;
            }
        }
    } else {
        if (s->alarm_in_beep) {
            s->alarm_in_beep = false;
            s->alarm_tonal_ms = 0u;
        } else if (s->alarm_tonal_ms > 0u) {
            s->alarm_tonal_ms = 0u;
        }
        if (s->alarm_beep_count > 0) {
            s->alarm_gap_ms += dt_ms;
            if (s->alarm_gap_ms > 700u) {
                s->alarm_beep_count = 0;
                s->alarm_freq_hz = 0.0f;
                s->alarm_gap_ms = 0u;
            }
        }
    }

    /* 4. Sharp transient detection (claps vs knocks distinguished by ZCR & envelope decay). */
    const bool sharp_onset = (s->impulse_lockout_ms == 0) &&
                             !tonal_alarm_chunk &&
                             (peak >= 0.16f) && (rms >= 0.038f) &&
                             (peak >= floor_before * 4.0f) &&
                             ((rms >= s->prev_rms * 1.9f) || (peak >= s->prev_peak * 2.1f)) &&
                             (crest >= 1.55f);

    res.transient = sharp_onset;

    /* Pending knock confirmation: must decay sharply within 140 ms (not sustained low rumble). */
    if (s->knock_pending) {
        s->knock_age_ms += dt_ms;
        if (rms <= s->knock_peak_rms * 0.55f || rms < 0.04f) {
            s->knock_pending = false;
            if (res.cue == FACE_SENSE_CUE_NONE) {
                const float conf = clampf(0.65f + (s->knock_peak_rms * 0.8f), 0.65f, 0.98f);
                (void)try_emit_cue(s, FACE_SENSE_CUE_KNOCK, SENSE_KNOCK_COOLDOWN_MS, conf, &res);
            }
        } else if (s->knock_age_ms > 150u) {
            /* Sustained loud signal, not a percussive knock. */
            s->knock_pending = false;
        }
    }

    /* Pending first clap tracking: requires quiet gap before 2nd clap within 140..850 ms. */
    if (s->clap_pending) {
        const uint64_t elapsed = s->now_ms - s->clap_first_ms;
        if (elapsed > 850u) {
            s->clap_pending = false;
            s->clap_gap_seen = false;
            s->clap_loud_ms = 0u;
        } else if (!s->clap_gap_seen) {
            if (rms <= s->clap_first_rms * 0.45f || rms < 0.045f) {
                s->clap_gap_seen = true;
            } else {
                s->clap_loud_ms += dt_ms;
                if (s->clap_loud_ms > 140u) {
                    /* Sustained loud broadband noise, not a sharp clap. */
                    s->clap_pending = false;
                    s->clap_loud_ms = 0u;
                }
            }
        }
    }

    if (sharp_onset) {
        s->impulse_lockout_ms = 110;
        if (zcr_hz >= 1000.0f) {
            /* Broadband high-ZCR impulse -> clap candidate */
            if (s->clap_pending && s->clap_gap_seen) {
                const uint64_t elapsed = s->now_ms - s->clap_first_ms;
                if (elapsed >= 130u && elapsed <= 850u) {
                    s->clap_pending = false;
                    s->clap_gap_seen = false;
                    s->clap_loud_ms = 0u;
                    if (res.cue == FACE_SENSE_CUE_NONE) {
                        const float conf = clampf(0.70f + peak * 0.30f, 0.70f, 1.0f);
                        (void)try_emit_cue(s, FACE_SENSE_CUE_DOUBLE_CLAP,
                                           SENSE_CLAP_COOLDOWN_MS, conf, &res);
                    }
                }
            } else {
                s->clap_pending = true;
                s->clap_gap_seen = false;
                s->clap_first_ms = s->now_ms;
                s->clap_first_rms = rms;
                s->clap_loud_ms = dt_ms;
            }
        } else if (zcr_hz >= 60.0f && zcr_hz < 950.0f) {
            /* Low-ZCR damped thud -> desk/door knock candidate */
            s->knock_pending = true;
            s->knock_age_ms = 0u;
            s->knock_peak_rms = rms;
            s->knock_zcr_hz = zcr_hz;
        }
    }

    /* 5. Sustained loud broadband noise detection ("noisy"). */
    const bool loud_broadband = !tonal_alarm_chunk &&
                                (chunk_db >= -23.0f) && (rms >= 0.07f);
    if (loud_broadband) {
        s->noisy_hold_ms += dt_ms;
        if (s->noisy_hold_ms > 10000u) s->noisy_hold_ms = 10000u;
    } else {
        const uint32_t dec = dt_ms * 2u;
        s->noisy_hold_ms = (s->noisy_hold_ms > dec) ? (s->noisy_hold_ms - dec) : 0u;
    }

    s->noisy_env = (s->noisy_hold_ms >= 900u);
    if (s->noisy_env && res.cue == FACE_SENSE_CUE_NONE) {
        const float conf = clampf((chunk_db + 26.0f) / 18.0f, 0.60f, 1.0f);
        (void)try_emit_cue(s, FACE_SENSE_CUE_NOISY, SENSE_NOISY_COOLDOWN_MS, conf, &res);
    }

    s->prev_rms = rms;
    s->prev_peak = peak;

    res.rms = rms;
    res.peak = peak;
    res.chunk_db = chunk_db;
    res.ambient_db = s->ambient_db;
    res.zcr = zcr;
    res.zcr_hz = zcr_hz;
    res.tonality = tonality;
    res.noisy_env = s->noisy_env;

    if (out != NULL) *out = res;
}

int face_sense_target_brightness(float room_luma, int hour, int base_brightness)
{
    if (base_brightness <= 0) base_brightness = 80;
    if (base_brightness < 10) base_brightness = 10;
    if (base_brightness > 100) base_brightness = 100;

    const float l = clampf(room_luma, 0.0f, 1.0f);

    /* Smooth monotonic luminance gain curve: dark 0.30 .. indoor 0.95 .. bright 1.15 */
    float luma_gain;
    if (l < 0.12f) {
        luma_gain = 0.30f + (l / 0.12f) * 0.16f;           /* 0.30 .. 0.46 */
    } else if (l < 0.30f) {
        luma_gain = 0.46f + ((l - 0.12f) / 0.18f) * 0.26f; /* 0.46 .. 0.72 */
    } else if (l < 0.65f) {
        luma_gain = 0.72f + ((l - 0.30f) / 0.35f) * 0.28f; /* 0.72 .. 1.00 */
    } else {
        luma_gain = 1.00f + ((l - 0.65f) / 0.35f) * 0.15f; /* 1.00 .. 1.15 */
    }

    /* Circadian comfort factor (ignored if hour out of 0..23) */
    float time_gain = 1.0f;
    if (hour >= 0 && hour <= 23) {
        if (hour >= 22 || hour <= 5) {
            time_gain = 0.72f;
        } else if (hour == 6 || hour == 21) {
            time_gain = 0.88f;
        }
    }

    int target = (int)lrintf((float)base_brightness * luma_gain * time_gain);
    if (target < 12) target = 12;
    if (target > 100) target = 100;
    return target;
}

void face_sense_room_tint(float room_luma, int hour, face_sense_tint_t *out)
{
    if (out == NULL) return;
    const float l = clampf(room_luma, 0.0f, 1.0f);

    /* Base warmth from dimness (darker rooms feel better warmer) */
    float w_luma = clampf(1.0f - l * 1.15f, 0.05f, 0.85f);

    /* Circadian warmth bias */
    float w_time = 0.25f;
    if (hour >= 0 && hour <= 23) {
        if (hour >= 22 || hour <= 5) {
            w_time = 0.95f;
        } else if (hour >= 19 || hour == 6) {
            w_time = 0.72f;
        } else if (hour >= 17 || hour == 7) {
            w_time = 0.48f;
        } else {
            w_time = 0.12f;
        }
    }

    const float warmth = clampf(w_luma * 0.45f + w_time * 0.55f, 0.0f, 1.0f);
    const uint16_t kelvin = (uint16_t)lrintf(6500.0f - warmth * 3800.0f);

    /* Interpolate subtle RGB tint from crisp daylight (#F0F7FF) to warm candle (#FFE0B2) */
    const int r = (int)lrintf(240.0f + warmth * 15.0f);
    const int g = (int)lrintf(247.0f - warmth * 23.0f);
    const int b = (int)lrintf(255.0f - warmth * 77.0f);

    out->warmth = warmth;
    out->kelvin = kelvin;
    out->tint_rgb = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    if (warmth >= 0.75f) {
        out->label = "candle";
    } else if (warmth >= 0.45f) {
        out->label = "warm";
    } else if (warmth >= 0.22f) {
        out->label = "neutral";
    } else {
        out->label = "daylight";
    }
}

int face_sense_status_json(const face_sense_t *s, float room_luma, int hour,
                           int base_brightness, char *buf, size_t cap)
{
    if (s == NULL || buf == NULL || cap < 96u) return -1;
    face_sense_tint_t tint;
    face_sense_room_tint(room_luma, hour, &tint);
    const int target_br = face_sense_target_brightness(room_luma, hour, base_brightness);
    const int n = snprintf(buf, cap,
                           "{\"ambient_db\":%.1f,\"noisy\":%s,\"last_cue\":\"%s\","
                           "\"cue_count\":%u,\"target_brightness\":%d,"
                           "\"warmth\":%.2f,\"kelvin\":%u,\"tint\":\"%s\"}",
                           (double)s->ambient_db,
                           s->noisy_env ? "true" : "false",
                           face_sense_cue_name(s->last_cue),
                           (unsigned)s->cue_count,
                           target_br,
                           (double)tint.warmth,
                           (unsigned)tint.kelvin,
                           tint.label);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}
