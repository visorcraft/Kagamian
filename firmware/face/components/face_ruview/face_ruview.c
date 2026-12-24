/*
 * face_ruview: portable C99 RuView Wi-Fi CSI human sensing engine and
 * 1024x600 RGB565 dark-glass visualizer.
 *
 * Pure C99, zero heap allocation, zero ESP-IDF dependencies.
 */
#include "face_ruview.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define RV_PI       3.14159265358979323846
#define RV_TWO_PI   6.28318530717958647692
#define RV_PI_F     3.14159265f
#define RV_TWO_PI_F 6.28318531f
#define RV_SQRT2    1.41421356237309504880

#define RV_WELFORD_CAP          400u
#define RV_CLEAR_DEBOUNCE_MAX   18u
#define RV_FALL_DEBOUNCE_MAX    3u
#define RV_FALL_ACCEL_THRESH    220.0f
#define RV_PERSON_ENERGY_RATIO  0.45f
#define RV_PERSON_DEDUP_GAP     16
#define RV_RETUNE_RATIO         0.15f
#define RV_THRESH_FLOOR         0.20f
#define RV_CALIB_WARMUP_FRAMES  5u

/* Screen layout constants (designed for 1024x600, gracefully clamped) */
#define RV_SCREEN_W             1024
#define RV_SCREEN_H             600

/* Palette (24-bit RGB) */
#define RV_COL_BG               0x060B14u
#define RV_COL_CARD_BG          0x0C1524u
#define RV_COL_CARD_BG2         0x101C30u
#define RV_COL_BORDER           0x1E3352u
#define RV_COL_CYAN             0x22D3EEu
#define RV_COL_EMERALD          0x10B981u
#define RV_COL_AMBER            0xF59E0Bu
#define RV_COL_CORAL            0xFB7185u
#define RV_COL_RED              0xEF4444u
#define RV_COL_SKY              0x38BDF8u
#define RV_COL_TEXT             0xF1F5F9u
#define RV_COL_MUTED            0x94A3B8u
#define RV_COL_DIM              0x475569u

/* ------------------------------------------------------------------------- */
/* Safe Math & Little-Endian Wire Helpers                                    */
/* ------------------------------------------------------------------------- */

static float rv_clampf(float v, float lo, float hi) {
    if (!isfinite(v)) {
        return lo;
    }
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static int rv_clampi(int v, int lo, int hi) {
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static uint16_t rv_read_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t rv_read_i16_le(const uint8_t *p) {
    return (int16_t)rv_read_u16_le(p);
}

static uint32_t rv_read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static float rv_read_f32_le(const uint8_t *p) {
    uint32_t u = rv_read_u32_le(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return isfinite(f) ? f : 0.0f;
}

/* ------------------------------------------------------------------------- */
/* Biquad Butterworth Filter Helpers                                         */
/* ------------------------------------------------------------------------- */

static void rv_biquad_reset(face_ruview_biquad_t *bq) {
    bq->z1 = 0.0;
    bq->z2 = 0.0;
}

static void rv_biquad_design_lpf(face_ruview_biquad_t *bq, double fc, double fs) {
    double ratio;
    double k;
    double q = 1.0 / RV_SQRT2;
    double norm;

    if (fs < 1.0) {
        fs = 20.0;
    }
    ratio = fc / fs;
    if (ratio < 0.0005) {
        ratio = 0.0005;
    }
    if (ratio > 0.45) {
        ratio = 0.45;
    }
    k = tan(RV_PI * ratio);
    norm = 1.0 / (1.0 + k / q + k * k);

    bq->b0 = k * k * norm;
    bq->b1 = 2.0 * bq->b0;
    bq->b2 = bq->b0;
    bq->a1 = 2.0 * (k * k - 1.0) * norm;
    bq->a2 = (1.0 - k / q + k * k) * norm;
    rv_biquad_reset(bq);
}

static void rv_biquad_design_hpf(face_ruview_biquad_t *bq, double fc, double fs) {
    double ratio;
    double k;
    double q = 1.0 / RV_SQRT2;
    double norm;

    if (fs < 1.0) {
        fs = 20.0;
    }
    ratio = fc / fs;
    if (ratio < 0.0005) {
        ratio = 0.0005;
    }
    if (ratio > 0.45) {
        ratio = 0.45;
    }
    k = tan(RV_PI * ratio);
    norm = 1.0 / (1.0 + k / q + k * k);

    bq->b0 = 1.0 * norm;
    bq->b1 = -2.0 * norm;
    bq->b2 = 1.0 * norm;
    bq->a1 = 2.0 * (k * k - 1.0) * norm;
    bq->a2 = (1.0 - k / q + k * k) * norm;
    rv_biquad_reset(bq);
}

static float rv_biquad_step(face_ruview_biquad_t *bq, float x_in) {
    double x = isfinite(x_in) ? (double)x_in : 0.0;
    double y = bq->b0 * x + bq->z1;
    bq->z1 = bq->b1 * x - bq->a1 * y + bq->z2;
    bq->z2 = bq->b2 * x - bq->a2 * y;
    if (!isfinite(y) || !isfinite(bq->z1) || !isfinite(bq->z2)) {
        rv_biquad_reset(bq);
        return 0.0f;
    }
    return (float)y;
}

static void rv_node_tune_filters(face_ruview_node_t *n, float fs) {
    float clamped_fs = rv_clampf(fs, 8.0f, 50.0f);
    rv_biquad_design_hpf(&n->breath_hpf, 0.10, (double)clamped_fs);
    rv_biquad_design_lpf(&n->breath_lpf, 0.50, (double)clamped_fs);
    rv_biquad_design_hpf(&n->hr_hpf, 0.80, (double)clamped_fs);
    rv_biquad_design_lpf(&n->hr_lpf, 2.00, (double)clamped_fs);
    n->tuned_hz = clamped_fs;
    n->breath_eff_hz = (clamped_fs > 25.0f) ? (clamped_fs * 0.5f) : clamped_fs;
}

/* ------------------------------------------------------------------------- */
/* Node Allocation & Calibration Helpers                                     */
/* ------------------------------------------------------------------------- */

static uint32_t rv_elapsed_ms(uint32_t now_ms, uint32_t then_ms) {
    int32_t diff = (int32_t)(now_ms - then_ms);
    return (diff > 0) ? (uint32_t)diff : 0u;
}

static void rv_touch_node_ms(face_ruview_node_t *n, uint32_t now_ms) {
    if (!n->used || (int32_t)(now_ms - n->last_seen_ms) >= 0) {
        n->last_seen_ms = now_ms;
    }
}

static void rv_node_reset_calibration(face_ruview_node_t *n, uint32_t now_ms) {
    n->calibrating = true;
    n->calib_start_ms = now_ms;
    n->calib_frames = 0;
    n->calib_mean = 0.0;
    n->calib_m2 = 0.0;
    n->thresh_high = 0.80f;
    n->thresh_low = 0.52f;
    n->quiet_score_ema = 0.0f;
    n->dyn_energy = 0.0f;
    n->static_shift = 0.0f;
    n->locked_n_sc = 0u;
    n->sc_mismatch_streak = 0u;
    n->clear_debounce = 0;
    n->present = false;
    n->n_persons = 0;
    memset(n->sc_init_bits, 0, sizeof(n->sc_init_bits));
    memset(n->m2_amp, 0, sizeof(n->m2_amp));
    memset(n->m2_phase, 0, sizeof(n->m2_phase));
    memset(n->base_namp, 0, sizeof(n->base_namp));
    n->person_hold_frames = 0;
    n->fall_alert = false;
    n->fall_debounce = 0;
    n->has_prev_phase_vel = false;
}

static void rv_node_init(face_ruview_node_t *n, uint8_t node_id, bool is_c6, uint32_t now_ms) {
    memset(n, 0, sizeof(*n));
    n->used = true;
    n->is_c6 = is_c6;
    n->node_id = node_id;
    n->rssi = -127;
    n->sample_hz = 20.0f;
    n->last_seen_ms = now_ms;
    n->rate_win_start_ms = now_ms;
    rv_node_tune_filters(n, 20.0f);
    rv_node_reset_calibration(n, now_ms);
}

static face_ruview_node_t *rv_get_or_alloc_node(face_ruview_t *rv, uint8_t node_id,
                                                bool is_c6, uint32_t now_ms) {
    int i;
    int free_idx = -1;
    int oldest_idx = 1;
    uint32_t oldest_ms = UINT32_MAX;

    if (is_c6) {
        face_ruview_node_t *c6 = &rv->nodes[0];
        if (!c6->used) {
            rv_node_init(c6, 0, true, now_ms);
        }
        return c6;
    }

    /* Direct slot match if 1..7 and unused or matching node_id */
    if (node_id >= 1 && node_id < FACE_RUVIEW_MAX_NODES) {
        face_ruview_node_t *slot = &rv->nodes[node_id];
        if (!slot->used) {
            rv_node_init(slot, node_id, false, now_ms);
            return slot;
        }
        if (slot->node_id == node_id && !slot->is_c6) {
            return slot;
        }
    }

    /* Search existing external slots 1..7 */
    for (i = 1; i < FACE_RUVIEW_MAX_NODES; ++i) {
        if (rv->nodes[i].used && rv->nodes[i].node_id == node_id) {
            return &rv->nodes[i];
        }
        if (!rv->nodes[i].used && free_idx < 0) {
            free_idx = i;
        }
        if (rv->nodes[i].used && rv->nodes[i].last_seen_ms < oldest_ms) {
            oldest_ms = rv->nodes[i].last_seen_ms;
            oldest_idx = i;
        }
    }

    if (free_idx >= 1) {
        rv_node_init(&rv->nodes[free_idx], node_id, false, now_ms);
        return &rv->nodes[free_idx];
    }

    /* Evict oldest external slot */
    rv_node_init(&rv->nodes[oldest_idx], node_id, false, now_ms);
    return &rv->nodes[oldest_idx];
}

/* ------------------------------------------------------------------------- */
/* DSP Estimators (Breathing, Heart Rate, Presence, Falls, Multi-Person)     */
/* ------------------------------------------------------------------------- */

static void rv_push_ring(float *buf, uint16_t *head, uint16_t *count, float val) {
    uint16_t cap = FACE_RUVIEW_DSP_BUF_LEN;
    buf[*head] = isfinite(val) ? val : 0.0f;
    *head = (uint16_t)((*head + 1u) % cap);
    if (*count < cap) {
        (*count)++;
    }
}

static float rv_ring_get(const float *buf, uint16_t head, uint16_t count, uint16_t idx) {
    /* idx = 0 is oldest sample in current window, idx = count-1 is newest */
    uint16_t cap = FACE_RUVIEW_DSP_BUF_LEN;
    uint16_t start = (uint16_t)((head + cap - count) % cap);
    return buf[(start + idx) % cap];
}

static float rv_estimate_breathing_bpm(const face_ruview_node_t *n) {
    uint16_t count = n->breath_count;
    float fs = n->breath_eff_hz;
    uint16_t min_samples;
    float sum_sq = 0.0f;
    float rms;
    float hyst;
    int state = 0; /* -1 below -hyst, +1 above +hyst */
    int crossings = 0;
    uint16_t first_idx = 0;
    uint16_t last_idx = 0;
    uint16_t i;

    if (fs < 4.0f) {
        fs = 10.0f;
    }
    min_samples = (uint16_t)(fs * 4.5f);
    if (count < min_samples || count < 16u) {
        return 0.0f;
    }

    for (i = 0; i < count; ++i) {
        float v = rv_ring_get(n->breath_buf, n->breath_head, count, i);
        sum_sq += v * v;
    }
    rms = sqrtf(sum_sq / (float)count);
    if (!isfinite(rms) || rms < 1e-5f) {
        return 0.0f;
    }

    hyst = 0.15f * rms;
    for (i = 0; i < count; ++i) {
        float v = rv_ring_get(n->breath_buf, n->breath_head, count, i);
        if (state <= 0 && v > hyst) {
            if (state < 0) {
                if (crossings == 0) {
                    first_idx = i;
                }
                last_idx = i;
                crossings++;
            }
            state = 1;
        } else if (state >= 0 && v < -hyst) {
            state = -1;
        }
    }

    if (crossings >= 2 && last_idx > first_idx) {
        float cycles = (float)(crossings - 1);
        float bpm = 60.0f * cycles * fs / (float)(last_idx - first_idx);
        if (isfinite(bpm) && bpm >= 6.0f && bpm <= 35.0f) {
            return bpm;
        }
    }

    /* Autocorrelation fallback in 6..35 BPM */
    {
        int lag_min = (int)floorf(fs * 60.0f / 35.0f);
        int lag_max = (int)ceilf(fs * 60.0f / 6.0f);
        int best_lag = -1;
        float best_corr = 0.25f;
        int lag;

        if (lag_min < 2) {
            lag_min = 2;
        }
        if (lag_max > (int)(count / 2u)) {
            lag_max = (int)(count / 2u);
        }
        for (lag = lag_min; lag <= lag_max; ++lag) {
            float acc = 0.0f;
            float norm_corr;
            uint16_t k;
            for (k = (uint16_t)lag; k < count; ++k) {
                float a = rv_ring_get(n->breath_buf, n->breath_head, count, k);
                float b = rv_ring_get(n->breath_buf, n->breath_head, count, (uint16_t)(k - lag));
                acc += a * b;
            }
            norm_corr = acc / sum_sq;
            if (isfinite(norm_corr) && norm_corr > best_corr) {
                best_corr = norm_corr;
                best_lag = lag;
            }
        }
        if (best_lag > 0) {
            float bpm = 60.0f * fs / (float)best_lag;
            return rv_clampf(bpm, 6.0f, 35.0f);
        }
    }

    return 0.0f;
}

static float rv_median_13(const float *arr, uint8_t count) {
    float tmp[FACE_RUVIEW_HR_MED_LEN];
    uint8_t i;
    uint8_t j;
    if (count == 0u) {
        return 0.0f;
    }
    if (count > FACE_RUVIEW_HR_MED_LEN) {
        count = FACE_RUVIEW_HR_MED_LEN;
    }
    for (i = 0; i < count; ++i) {
        tmp[i] = arr[i];
    }
    for (i = 1; i < count; ++i) {
        float key = tmp[i];
        j = i;
        while (j > 0 && tmp[j - 1] > key) {
            tmp[j] = tmp[j - 1];
            j--;
        }
        tmp[j] = key;
    }
    return tmp[count / 2u];
}

static float rv_estimate_heartrate_bpm(face_ruview_node_t *n) {
    uint16_t count = n->hr_count;
    float fs = n->sample_hz;
    float sum_sq = 0.0f;
    float ac[FACE_RUVIEW_DSP_BUF_LEN];
    int lag_min;
    int lag_max;
    int best_lag = -1;
    float best_score = 0.14f;
    int lag;
    uint16_t i;

    if (fs < 8.0f) {
        fs = 20.0f;
    }
    if (count < (uint16_t)(fs * 2.5f) || count < 20u) {
        return 0.0f;
    }

    for (i = 0; i < count; ++i) {
        float v = rv_ring_get(n->hr_buf, n->hr_head, count, i);
        sum_sq += v * v;
    }
    if (!isfinite(sum_sq) || sum_sq < 1e-8f) {
        return 0.0f;
    }

    lag_min = (int)floorf(fs * 60.0f / 130.0f);
    lag_max = (int)ceilf(fs * 60.0f / 40.0f);
    if (lag_min < 2) {
        lag_min = 2;
    }
    if (lag_max > (int)(count / 2u) - 1) {
        lag_max = (int)(count / 2u) - 1;
    }
    if (lag_max <= lag_min) {
        return 0.0f;
    }

    memset(ac, 0, sizeof(ac));
    for (lag = lag_min - 1; lag <= lag_max + 1; ++lag) {
        float acc = 0.0f;
        uint16_t k;
        if (lag < 1 || lag >= (int)count) {
            continue;
        }
        for (k = (uint16_t)lag; k < count; ++k) {
            float a = rv_ring_get(n->hr_buf, n->hr_head, count, k);
            float b = rv_ring_get(n->hr_buf, n->hr_head, count, (uint16_t)(k - lag));
            acc += a * b;
        }
        ac[lag] = acc / sum_sq;
    }

    for (lag = lag_min; lag <= lag_max; ++lag) {
        float score = ac[lag];
        float cand_bpm;
        int k;

        if (!isfinite(score) || score <= 0.0f) {
            continue;
        }
        cand_bpm = 60.0f * fs / (float)lag;

        /* Reject breathing harmonics k = 1..6 within +/-8% notch */
        if (n->breathing_bpm >= 6.0f) {
            for (k = 1; k <= 6; ++k) {
                float harm = (float)k * n->breathing_bpm;
                if (fabsf(cand_bpm - harm) <= 0.08f * harm) {
                    score *= 0.10f;
                    break;
                }
            }
        }

        if (score > best_score) {
            best_score = score;
            best_lag = lag;
        }
    }

    if (best_lag < 0) {
        return (n->hr_med_count > 0u) ? rv_median_13(n->hr_med_buf, n->hr_med_count) : 0.0f;
    }

    /* Parabolic peak refinement */
    {
        float y_l = ac[best_lag - 1];
        float y_c = ac[best_lag];
        float y_r = ac[best_lag + 1];
        float denom = y_l - 2.0f * y_c + y_r;
        float delta = 0.0f;
        float refined_lag;
        float raw_bpm;

        if (fabsf(denom) > 1e-9f) {
            delta = rv_clampf(0.5f * (y_l - y_r) / denom, -0.5f, 0.5f);
        }
        refined_lag = (float)best_lag + delta;
        if (refined_lag < 1.0f) {
            refined_lag = (float)best_lag;
        }
        raw_bpm = rv_clampf(60.0f * fs / refined_lag, 40.0f, 130.0f);

        n->hr_med_buf[n->hr_med_head] = raw_bpm;
        n->hr_med_head = (uint8_t)((n->hr_med_head + 1u) % FACE_RUVIEW_HR_MED_LEN);
        if (n->hr_med_count < FACE_RUVIEW_HR_MED_LEN) {
            n->hr_med_count++;
        }
        return rv_median_13(n->hr_med_buf, n->hr_med_count);
    }
}

static uint8_t rv_cluster_persons(face_ruview_node_t *n) {
    uint16_t active_idx[FACE_RUVIEW_TOPK];
    uint8_t active_cnt = 0;
    uint8_t clusters = 0;
    uint8_t i;
    uint8_t j;

    if (!n->present) {
        n->person_hold_frames = 0;
        return 0u;
    }

    float max_e = 0.0f;
    for (i = 0; i < n->topk_count; ++i) {
        if (n->topk_energy[i] > max_e) {
            max_e = n->topk_energy[i];
        }
    }
    if (max_e > 0.0f) {
        float gate = max_e * RV_PERSON_ENERGY_RATIO;
        for (i = 0; i < n->topk_count; ++i) {
            if (n->topk_energy[i] >= gate) {
                active_idx[active_cnt++] = n->topk_idx[i];
            }
        }
    }

    if (active_cnt == 0u) {
        if (n->person_hold_frames > 0u) {
            n->person_hold_frames--;
            return (n->n_persons > 0u) ? n->n_persons : 1u;
        }
        return 1u; /* Present invariant: present => >= 1 person */
    }

    /* Insertion sort active subcarrier indices for spatial dedup */
    for (i = 1; i < active_cnt; ++i) {
        uint16_t key = active_idx[i];
        j = i;
        while (j > 0 && active_idx[j - 1] > key) {
            active_idx[j] = active_idx[j - 1];
            j--;
        }
        active_idx[j] = key;
    }

    clusters = 1u;
    for (i = 1; i < active_cnt; ++i) {
        if ((int)active_idx[i] - (int)active_idx[i - 1] > RV_PERSON_DEDUP_GAP) {
            clusters++;
            if (clusters >= FACE_RUVIEW_MAX_PERSONS) {
                clusters = FACE_RUVIEW_MAX_PERSONS;
                break;
            }
        }
    }

    n->person_hold_frames = 10u;
    return clusters;
}

static void rv_process_csi_frame(face_ruview_t *rv, face_ruview_node_t *n,
                                 const uint8_t *payload, uint16_t n_sc, uint32_t now_ms) {
    uint16_t k;
    float sum_sq = 0.0f;
    uint16_t active_cnt = 0u;
    float frame_rms = 1.0f;
    float dt_s;
    uint32_t dt_ms;
    float wf_bins[FACE_RUVIEW_WATERFALL_COLS];
    uint16_t wf_counts[FACE_RUVIEW_WATERFALL_COLS];
    uint32_t active_bits[FACE_RUVIEW_MAX_SUBCARRIERS / 32];
    float *raw_amp = rv->work_amp;
    float *sph = rv->work_sph;
    bool geom_changed = false;

    if (n_sc == 0u) {
        return;
    }
    if (n_sc > FACE_RUVIEW_MAX_SUBCARRIERS) {
        n_sc = FACE_RUVIEW_MAX_SUBCARRIERS;
    }
    n->n_subcarriers = n_sc;
    n->frames++;

    /* Update measured sample-rate EMA over 1..3 s arrival window */
    n->rate_win_frames++;
    {
        uint32_t win_ms = rv_elapsed_ms(now_ms, n->rate_win_start_ms);
        if (win_ms >= 1000u) {
            if (win_ms <= 3000u && n->rate_win_frames >= 2u) {
                float inst_hz = 1000.0f * (float)n->rate_win_frames / (float)win_ms;
                inst_hz = rv_clampf(inst_hz, 8.0f, 50.0f);
                n->sample_hz = rv_clampf(0.7f * n->sample_hz + 0.3f * inst_hz, 8.0f, 50.0f);
                if (fabsf(n->sample_hz - n->tuned_hz) > RV_RETUNE_RATIO * n->tuned_hz) {
                    rv_node_tune_filters(n, n->sample_hz);
                }
            }
            n->rate_win_start_ms = now_ms;
            n->rate_win_frames = 0u;
        }
    }

    dt_ms = (n->prev_csi_ms > 0u) ? rv_elapsed_ms(now_ms, n->prev_csi_ms) : 0u;
    if (dt_ms == 0u || dt_ms > 2000u) {
        dt_s = 1.0f / ((n->sample_hz >= 1.0f) ? n->sample_hz : 20.0f);
    } else {
        dt_s = (float)dt_ms * 0.001f;
    }
    if (n->prev_csi_ms == 0u || (int32_t)(now_ms - n->prev_csi_ms) > 0) {
        n->prev_csi_ms = now_ms;
    }

    /* 1. Extract raw amplitude/phase & active mask (skips null/DC/edge bins) */
    memset(active_bits, 0, sizeof(active_bits));
    for (k = 0; k < n_sc; ++k) {
        float i_val = (float)(int8_t)payload[2u * k];
        float q_val = (float)(int8_t)payload[2u * k + 1u];
        float amp = sqrtf(i_val * i_val + q_val * q_val);
        float ph = atan2f(q_val, i_val);
        if (!isfinite(amp)) amp = 0.0f;
        if (!isfinite(ph)) ph = 0.0f;
        raw_amp[k] = amp;
        sph[k] = ph;

        bool is_edge = (n_sc >= 32u) && (k < 2u || k >= (uint16_t)(n_sc - 2u));
        if (!is_edge && amp >= 1.5f) {
            active_bits[k >> 5] |= (1u << (k & 31u));
            sum_sq += amp * amp;
            active_cnt++;
        }
    }
    if (active_cnt < 4u) {
        sum_sq = 0.0f;
        active_cnt = 0u;
        memset(active_bits, 0, sizeof(active_bits));
        for (k = 0; k < n_sc; ++k) {
            if (raw_amp[k] > 0.0f) {
                active_bits[k >> 5] |= (1u << (k & 31u));
                sum_sq += raw_amp[k] * raw_amp[k];
                active_cnt++;
            }
        }
    }
    if (active_cnt > 0u) {
        float ms = sum_sq / (float)active_cnt;
        frame_rms = (ms > 1e-4f) ? sqrtf(ms) : 1.0f;
    }

    /* 2. Push clean AGC-normalized waterfall row (0.0..2.0 -> 0..255) */
    memset(wf_bins, 0, sizeof(wf_bins));
    memset(wf_counts, 0, sizeof(wf_counts));
    for (k = 0; k < n_sc; ++k) {
        bool act = (active_bits[k >> 5] & (1u << (k & 31u))) != 0u;
        float namp = act ? (raw_amp[k] / frame_rms) : 0.0f;
        uint16_t wf_col = (uint16_t)(((uint32_t)k * FACE_RUVIEW_WATERFALL_COLS) / n_sc);
        if (wf_col >= FACE_RUVIEW_WATERFALL_COLS) wf_col = FACE_RUVIEW_WATERFALL_COLS - 1u;
        wf_bins[wf_col] += namp;
        wf_counts[wf_col]++;
    }
    {
        uint8_t row = rv->waterfall_head;
        for (uint16_t c = 0; c < FACE_RUVIEW_WATERFALL_COLS; ++c) {
            float v = (wf_counts[c] > 0u) ? (wf_bins[c] / (float)wf_counts[c]) : 0.0f;
            int px = (int)(v * 128.0f);
            rv->waterfall[row][c] = (uint8_t)rv_clampi(px, 0, 255);
        }
        rv->waterfall_head = (uint8_t)((row + 1u) % FACE_RUVIEW_WATERFALL_ROWS);
    }

    if (active_cnt < 4u) {
        return;
    }

    /* 3. Mixed subcarrier geometry guard: avoid polluting baselines when a
     *    sporadic legacy frame arrives on a locked HE20 stream. */
    if (n->locked_n_sc == 0u) {
        n->locked_n_sc = n_sc;
        n->sc_mismatch_streak = 0u;
    } else if (n_sc != n->locked_n_sc) {
        if (n->frames <= 5u || ++n->sc_mismatch_streak >= 8u) {
            n->locked_n_sc = n_sc;
            n->sc_mismatch_streak = 0u;
            memset(n->m2_amp, 0, sizeof(n->m2_amp));
            memset(n->m2_phase, 0, sizeof(n->m2_phase));
            memset(n->sc_init_bits, 0, sizeof(n->sc_init_bits));
            geom_changed = true;
        } else {
            return;
        }
    } else {
        n->sc_mismatch_streak = 0u;
    }

    /* 4. Wrap-slip-free circular-mean STO slope & CFO offset sanitization */
    {
        float sum_cos_d = 0.0f, sum_sin_d = 0.0f;
        uint16_t pair_cnt = 0u;
        for (k = 1; k < n_sc; ++k) {
            bool a0 = (active_bits[(k - 1u) >> 5] & (1u << ((k - 1u) & 31u))) != 0u;
            bool a1 = (active_bits[k >> 5] & (1u << (k & 31u))) != 0u;
            if (!a0 || !a1) continue;
            float d = sph[k] - sph[k - 1u];
            if (d > RV_PI_F) d -= RV_TWO_PI_F;
            else if (d <= -RV_PI_F) d += RV_TWO_PI_F;
            if (fabsf(d) < 1.5f) {
                sum_cos_d += cosf(d);
                sum_sin_d += sinf(d);
                pair_cnt++;
            }
        }
        float sto = (pair_cnt >= 4u) ? atan2f(sum_sin_d, sum_cos_d) : 0.0f;

        float sum_cos_p = 0.0f, sum_sin_p = 0.0f;
        for (k = 0; k < n_sc; ++k) {
            if ((active_bits[k >> 5] & (1u << (k & 31u))) == 0u) {
                sph[k] = 0.0f;
                continue;
            }
            float p = sph[k] - sto * (float)k;
            p = atan2f(sinf(p), cosf(p));
            sph[k] = p;
            sum_cos_p += cosf(p);
            sum_sin_p += sinf(p);
        }
        float cfo = atan2f(sum_sin_p, sum_cos_p);

        for (k = 0; k < n_sc; ++k) {
            if ((active_bits[k >> 5] & (1u << (k & 31u))) == 0u) continue;
            float r = sph[k] - cfo;
            if (r > RV_PI_F) r -= RV_TWO_PI_F;
            else if (r <= -RV_PI_F) r += RV_TWO_PI_F;
            sph[k] = isfinite(r) ? r : 0.0f;
        }
    }

    /* 5. Un-normalized short-term sliding variance (NO self-normalizing z-score!) */
    if (n->welford_n < RV_WELFORD_CAP) {
        n->welford_n++;
    }
    for (k = 0; k < n_sc; ++k) {
        bool act = (active_bits[k >> 5] & (1u << (k & 31u))) != 0u;
        float i_val = (float)(int8_t)payload[2u * k];
        float q_val = (float)(int8_t)payload[2u * k + 1u];
        float rph = atan2f(q_val, i_val);
        float amp = raw_amp[k];
        float namp = act ? (amp / frame_rms) : 0.0f;
        if (!isfinite(rph)) rph = 0.0f;

        if ((n->sc_init_bits[k >> 5] & (1u << (k & 31u))) == 0u) {
            n->sc_init_bits[k >> 5] |= (1u << (k & 31u));
            n->prev_phase[k] = rph;
            n->unwrapped_phase[k] = rph;
            n->mean_amp[k] = amp;
            n->fast_namp[k] = namp;
            n->base_namp[k] = namp;
            n->m2_amp[k] = 0.0f;
            n->mean_phase[k] = sph[k];
            n->m2_phase[k] = 0.0f;
        } else {
            /* Update raw unwrapped phase for uniform-jump fall detection */
            float dp_raw = rph - n->prev_phase[k];
            if (dp_raw > RV_PI_F) dp_raw -= RV_TWO_PI_F;
            else if (dp_raw <= -RV_PI_F) dp_raw += RV_TWO_PI_F;
            n->prev_phase[k] = rph;
            n->unwrapped_phase[k] += dp_raw;
            if (!isfinite(n->unwrapped_phase[k]) || fabsf(n->unwrapped_phase[k]) > 1e5f) {
                n->unwrapped_phase[k] = rph;
            }
            n->mean_amp[k] += 0.05f * (amp - n->mean_amp[k]);

            if (act) {
                float da = namp - n->fast_namp[k];
                n->fast_namp[k] += 0.15f * da;
                n->m2_amp[k] = 0.88f * n->m2_amp[k] + 0.12f * (da * da);

                float dp = sph[k] - n->mean_phase[k];
                if (dp > RV_PI_F) dp -= RV_TWO_PI_F;
                else if (dp <= -RV_PI_F) dp += RV_TWO_PI_F;
                n->mean_phase[k] += 0.15f * dp;
                n->m2_phase[k] = 0.88f * n->m2_phase[k] + 0.12f * (dp * dp);
            }
        }
    }
    (void)geom_changed;

    /* 6. Select Top-K (K=8) non-fade subcarriers by dynamic amplitude+phase energy */
    {
        uint8_t k_max = (n_sc < FACE_RUVIEW_TOPK) ? (uint8_t)n_sc : (uint8_t)FACE_RUVIEW_TOPK;
        uint8_t ti;
        float sum_topk_sph = 0.0f;
        float sum_topk_dnamp = 0.0f;
        float sum_static_sq = 0.0f;
        uint16_t static_cnt = 0u;
        float dyn_energy = 0.0f;
        float static_shift = 0.0f;

        n->topk_count = 0u;
        for (ti = 0; ti < k_max; ++ti) {
            n->topk_var[ti] = -1.0f;
            n->topk_idx[ti] = 0u;
            n->topk_energy[ti] = 0.0f;
        }

        for (k = 0; k < n_sc; ++k) {
            bool act = (active_bits[k >> 5] & (1u << (k & 31u))) != 0u;
            float namp = act ? (raw_amp[k] / frame_rms) : 0.0f;
            if (!act || namp < 0.08f) continue;

            float sd = n->fast_namp[k] - n->base_namp[k];
            sum_static_sq += sd * sd;
            static_cnt++;

            float sc_dyn = sqrtf(n->m2_amp[k] > 0.0f ? n->m2_amp[k] : 0.0f) * 10.0f +
                           sqrtf(n->m2_phase[k] > 0.0f ? n->m2_phase[k] : 0.0f) * 1.2f;
            if (!isfinite(sc_dyn)) sc_dyn = 0.0f;

            if (sc_dyn > n->topk_var[k_max - 1u]) {
                uint8_t pos = k_max - 1u;
                while (pos > 0u && sc_dyn > n->topk_var[pos - 1u]) {
                    n->topk_var[pos] = n->topk_var[pos - 1u];
                    n->topk_idx[pos] = n->topk_idx[pos - 1u];
                    pos--;
                }
                n->topk_var[pos] = sc_dyn;
                n->topk_idx[pos] = k;
                if (n->topk_count < k_max) n->topk_count++;
            }
        }
        if (n->topk_count == 0u) {
            return;
        }

        for (ti = 0; ti < n->topk_count; ++ti) {
            uint16_t sc_idx = n->topk_idx[ti];
            float namp = raw_amp[sc_idx] / frame_rms;
            n->topk_energy[ti] = (n->topk_var[ti] > 0.0f) ? n->topk_var[ti] : 0.0f;
            sum_topk_sph += sph[sc_idx];
            sum_topk_dnamp += (namp - n->base_namp[sc_idx]);
        }

        /* Trimmed mean across Top-K (drops top 2 outliers when k >= 6, top 1 when k >= 4) */
        if (n->topk_count >= 6u) {
            float sum_d = 0.0f;
            for (ti = 2; ti < n->topk_count; ++ti) {
                sum_d += n->topk_energy[ti];
            }
            dyn_energy = sum_d / (float)(n->topk_count - 2u);
        } else if (n->topk_count >= 4u) {
            float sum_d = 0.0f;
            for (ti = 1; ti < n->topk_count; ++ti) {
                sum_d += n->topk_energy[ti];
            }
            dyn_energy = sum_d / (float)(n->topk_count - 1u);
        } else {
            float sum_d = 0.0f;
            for (ti = 0; ti < n->topk_count; ++ti) {
                sum_d += n->topk_energy[ti];
            }
            dyn_energy = sum_d / (float)n->topk_count;
        }
        if (static_cnt > 0u) {
            static_shift = sqrtf(sum_static_sq / (float)static_cnt) * 6.0f;
        }
        if (!isfinite(dyn_energy)) dyn_energy = 0.0f;
        if (!isfinite(static_shift)) static_shift = 0.0f;

        n->dyn_energy = dyn_energy;
        n->static_shift = static_shift;

        float mean_topk_sph = sum_topk_sph / (float)n->topk_count;
        float mean_topk_dnamp = sum_topk_dnamp / (float)n->topk_count;
        float raw_score = dyn_energy + (n->calibrating ? 0.0f : 0.60f * static_shift);

        n->motion_energy = rv_clampf(0.70f * n->motion_energy + 0.30f * dyn_energy, 0.0f, 100.0f);
        n->presence_score = rv_clampf(0.70f * n->presence_score + 0.30f * raw_score, 0.0f, 100.0f);

        /* 7. Adaptive presence calibration (~6 s / ~120 frames, after 10 warmup frames) */
        if (n->calibrating) {
            if (n->calib_frames == 0u) {
                n->calib_start_ms = now_ms;
            }
            if (n->frames > RV_CALIB_WARMUP_FRAMES) {
                double x = (double)dyn_energy;
                double delta = x - n->calib_mean;
                n->calib_frames++;
                n->calib_mean += delta / (double)n->calib_frames;
                n->calib_m2 += delta * (x - n->calib_mean);

                /* Learn empty-room normalized amplitude profile */
                double inv_cf = 1.0 / (double)n->calib_frames;
                for (k = 0; k < n_sc; ++k) {
                    if ((active_bits[k >> 5] & (1u << (k & 31u))) == 0u) continue;
                    float namp = raw_amp[k] / frame_rms;
                    if (n->calib_frames == 1u) {
                        n->base_namp[k] = namp;
                    } else {
                        n->base_namp[k] += (float)((double)(namp - n->base_namp[k]) * inv_cf);
                    }
                }
            }

            if (n->calib_frames >= FACE_RUVIEW_CALIB_MIN_FRAMES ||
                (rv_elapsed_ms(now_ms, n->calib_start_ms) >= FACE_RUVIEW_CALIB_MIN_MS && n->calib_frames >= 16u)) {
                double var = (n->calib_frames > 1u) ? (n->calib_m2 / (double)(n->calib_frames - 1u)) : 0.0025;
                double std = (var > 0.0) ? sqrt(var) : 0.05;
                float hi = (float)(n->calib_mean + 2.2 * std);
                float min_floor = (float)(n->calib_mean * 1.28) + 0.10f;
                if (hi < min_floor) hi = min_floor;
                if (hi < RV_THRESH_FLOOR) hi = RV_THRESH_FLOOR;
                n->thresh_high = hi;
                n->thresh_low = 0.65f * hi;
                n->quiet_score_ema = (float)n->calib_mean;
                n->calibrating = false;
            }
        }

        /* 8. Presence hysteresis + downward-only quiet-floor adaptation */
        if (!n->calibrating) {
            if (!n->present) {
                if (n->presence_score >= n->thresh_high) {
                    n->present = true;
                    n->clear_debounce = 0u;
                } else {
                    n->quiet_score_ema = 0.96f * n->quiet_score_ema + 0.04f * dyn_energy;
                    float cand_hi = n->quiet_score_ema * 1.32f + 0.10f;
                    if (cand_hi < RV_THRESH_FLOOR) cand_hi = RV_THRESH_FLOOR;
                    if (cand_hi < n->thresh_high) {
                        n->thresh_high = 0.985f * n->thresh_high + 0.015f * cand_hi;
                        if (n->thresh_high < RV_THRESH_FLOOR) n->thresh_high = RV_THRESH_FLOOR;
                        n->thresh_low = 0.65f * n->thresh_high;
                    }
                }
            } else {
                if (n->presence_score < n->thresh_low) {
                    n->clear_debounce++;
                    if (n->clear_debounce >= RV_CLEAR_DEBOUNCE_MAX) {
                        n->present = false;
                        n->clear_debounce = 0u;
                    }
                } else {
                    n->clear_debounce = 0u;
                }
            }
        } else {
            n->present = false;
        }

        /* 9. Fall detection strictly on CFO/STO-sanitized phase + impact energy gate */
        if (n->frames > 2u && dt_s > 0.001f) {
            float vel_sph = (mean_topk_sph - n->prev_topk_phase) / dt_s;
            float a_sph = 0.0f;
            if (n->has_prev_phase_vel) {
                float cand_a = fabsf((vel_sph - n->prev_phase_vel) / dt_s);
                if (isfinite(cand_a)) a_sph = cand_a;
            }
            n->prev_phase_vel = isfinite(vel_sph) ? vel_sph : 0.0f;
            n->has_prev_phase_vel = true;

            float impact_gate = n->thresh_high * 2.2f;
            if (impact_gate < 2.5f) impact_gate = 2.5f;

            if (n->present && a_sph > RV_FALL_ACCEL_THRESH && n->dyn_energy > impact_gate) {
                if (n->fall_debounce < RV_FALL_DEBOUNCE_MAX) {
                    n->fall_debounce++;
                }
                if (n->fall_debounce >= RV_FALL_DEBOUNCE_MAX &&
                    (int32_t)(now_ms - n->fall_cooldown_until_ms) >= 0) {
                    n->fall_alert = true;
                    n->fall_cooldown_until_ms = now_ms + FACE_RUVIEW_FALL_COOLDOWN_MS;
                }
            } else {
                n->fall_debounce = 0u;
            }
        }
        n->prev_topk_phase = mean_topk_sph;
        if (n->fall_alert && (int32_t)(now_ms - n->fall_cooldown_until_ms) >= 0) {
            n->fall_alert = false;
        }

        /* 10. Bandpass filtering & vital signs extraction from sanitized phase + amp */
        {
            float vital_sig = mean_topk_sph + 2.5f * mean_topk_dnamp;
            float br_hp = rv_biquad_step(&n->breath_hpf, vital_sig);
            float br_bp = rv_biquad_step(&n->breath_lpf, br_hp);
            float hr_hp = rv_biquad_step(&n->hr_hpf, vital_sig);
            float hr_bp = rv_biquad_step(&n->hr_lpf, hr_hp);

            if (n->sample_hz > 25.0f) {
                n->breath_decim ^= 1u;
                if (n->breath_decim == 0u) {
                    rv_push_ring(n->breath_buf, &n->breath_head, &n->breath_count, br_bp);
                }
                n->breath_eff_hz = n->sample_hz * 0.5f;
            } else {
                rv_push_ring(n->breath_buf, &n->breath_head, &n->breath_count, br_bp);
                n->breath_eff_hz = n->sample_hz;
            }

            rv_push_ring(n->hr_buf, &n->hr_head, &n->hr_count, hr_bp);

            /* Push display waveforms only from the single primary active node */
            int primary_idx = -1;
            if (rv->nodes[0].used) {
                primary_idx = 0;
            } else {
                for (int pi = 1; pi < FACE_RUVIEW_MAX_NODES; ++pi) {
                    if (rv->nodes[pi].used) { primary_idx = pi; break; }
                }
            }
            if (primary_idx >= 0 && n == &rv->nodes[primary_idx]) {
                rv->disp_breath[rv->disp_head] = br_bp;
                rv->disp_hr[rv->disp_head] = hr_bp;
                rv->disp_head = (uint16_t)((rv->disp_head + 1u) % FACE_RUVIEW_DISP_WAVE_LEN);
            }
        }

        if (n->present) {
            float br = rv_estimate_breathing_bpm(n);
            float hr;
            if (br >= 6.0f) {
                n->breathing_bpm = (n->breathing_bpm >= 6.0f)
                                       ? (0.75f * n->breathing_bpm + 0.25f * br)
                                       : br;
            }
            hr = rv_estimate_heartrate_bpm(n);
            if (hr >= 40.0f) {
                n->heartrate_bpm = hr;
            }
            n->n_persons = rv_cluster_persons(n);
        } else {
            n->n_persons = 0u;
            n->breathing_bpm = 0.0f;
            n->heartrate_bpm = 0.0f;
        }
    }

    /* Strict invariant: !present => n_persons == 0 */
    if (!n->present) {
        n->n_persons = 0u;
    }
}

/* ------------------------------------------------------------------------- */
/* Global Aggregation                                                        */
/* ------------------------------------------------------------------------- */

static void rv_refresh_aggregates(face_ruview_t *rv, uint32_t now_ms) {
    int i;
    bool any_present = false;
    bool any_fall = false;
    bool any_calib = false;
    uint32_t min_calib_pct = 100u;
    uint8_t max_persons = 0u;
    float max_motion = 0.0f;
    float max_score = 0.0f;
    float sum_br = 0.0f;
    int cnt_br = 0;
    float sum_hr = 0.0f;
    int cnt_hr = 0;
    float best_hz = 0.0f;
    int8_t best_rssi = -127;
    bool has_rssi = false;

    for (i = 0; i < FACE_RUVIEW_MAX_NODES; ++i) {
        face_ruview_node_t *n = &rv->nodes[i];
        if (!n->used) {
            continue;
        }
        /* Strict per-node invariant */
        if (!n->present) {
            n->n_persons = 0u;
        } else if (n->n_persons == 0u) {
            n->n_persons = 1u;
        }
        if (n->n_persons > FACE_RUVIEW_MAX_PERSONS) {
            n->n_persons = FACE_RUVIEW_MAX_PERSONS;
        }

        if (n->calibrating) {
            uint32_t pct_f = (n->calib_frames * 100u) / FACE_RUVIEW_CALIB_MIN_FRAMES;
            uint32_t el = rv_elapsed_ms(now_ms, n->calib_start_ms);
            if (el > FACE_RUVIEW_CALIB_MIN_MS) {
                el = FACE_RUVIEW_CALIB_MIN_MS;
            }
            uint32_t pct_t = (el * 100u) / FACE_RUVIEW_CALIB_MIN_MS;
            uint32_t pct = (pct_f > pct_t) ? pct_f : pct_t;
            if (pct > 99u) {
                pct = 99u;
            }
            any_calib = true;
            if (pct < min_calib_pct) {
                min_calib_pct = pct;
            }
        }

        if (n->present) {
            any_present = true;
        }
        if (n->fall_alert) {
            any_fall = true;
        }
        if (n->n_persons > max_persons) {
            max_persons = n->n_persons;
        }
        if (n->motion_energy > max_motion) {
            max_motion = n->motion_energy;
        }
        if (n->presence_score > max_score) {
            max_score = n->presence_score;
        }
        if (n->present && n->breathing_bpm >= 6.0f && n->breathing_bpm <= 35.0f) {
            sum_br += n->breathing_bpm;
            cnt_br++;
        }
        if (n->present && n->heartrate_bpm >= 40.0f && n->heartrate_bpm <= 130.0f) {
            sum_hr += n->heartrate_bpm;
            cnt_hr++;
        }
        if (n->sample_hz > best_hz) {
            best_hz = n->sample_hz;
        }
        if (!has_rssi || n->rssi > best_rssi) {
            best_rssi = n->rssi;
            has_rssi = true;
        }
    }

    rv->calibrating = any_calib;
    rv->calib_pct = any_calib ? (uint8_t)min_calib_pct : 100u;
    rv->present = any_present;
    rv->n_persons = any_present ? max_persons : 0u;
    if (!rv->present) {
        rv->n_persons = 0u;
    }
    rv->fall_alert = any_fall;
    rv->motion_energy = isfinite(max_motion) ? max_motion : 0.0f;
    rv->presence_score = isfinite(max_score) ? max_score : 0.0f;
    {
        float th = 0.80f, tl = 0.52f;
        if (rv->nodes[0].used && isfinite(rv->nodes[0].thresh_high) && rv->nodes[0].thresh_high > 0.0f) {
            th = rv->nodes[0].thresh_high;
            tl = rv->nodes[0].thresh_low;
        } else {
            for (i = 1; i < FACE_RUVIEW_MAX_NODES; ++i) {
                if (rv->nodes[i].used && isfinite(rv->nodes[i].thresh_high) && rv->nodes[i].thresh_high > 0.0f) {
                    th = rv->nodes[i].thresh_high;
                    tl = rv->nodes[i].thresh_low;
                    break;
                }
            }
        }
        rv->thresh_high = th;
        rv->thresh_low = tl;
    }
    rv->breathing_bpm = (cnt_br > 0) ? (sum_br / (float)cnt_br) : 0.0f;
    rv->heartrate_bpm = (cnt_hr > 0) ? (sum_hr / (float)cnt_hr) : 0.0f;
    rv->sample_hz = (best_hz > 0.0f) ? best_hz : 20.0f;
    rv->rssi = has_rssi ? best_rssi : -127;

    /* Sync radar person halos */
    for (i = 0; i < FACE_RUVIEW_MAX_PERSONS; ++i) {
        if (i < (int)rv->n_persons) {
            float angle = -0.95f + (float)i * 1.45f + 0.12f * sinf((float)rv->anim_ms * 0.0007f + (float)i);
            float dist = 0.36f + 0.16f * (float)(i % 3);
            rv->persons[i].active = true;
            rv->persons[i].norm_x = cosf(angle) * dist;
            rv->persons[i].norm_y = sinf(angle) * dist;
            rv->persons[i].energy = rv_clampf(0.45f + rv->motion_energy * 0.08f, 0.35f, 1.0f);
            rv->persons[i].phase = (float)rv->anim_ms * 0.004f + (float)i * 1.2f;
        } else {
            rv->persons[i].active = false;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Public Lifecycle & Ingestion API                                          */
/* ------------------------------------------------------------------------- */

void face_ruview_init(face_ruview_t *rv) {
    if (!rv) {
        return;
    }
    memset(rv, 0, sizeof(*rv));
    rv->sensing = true;
    rv->view_3d = true;
    rv->sample_hz = 20.0f;
    rv->rssi = -127;
    rv->touch_down_btn = -1;
}

void face_ruview_reset(face_ruview_t *rv) {
    bool active;
    bool sensing;
    bool react_face;
    bool view_3d;
    if (!rv) {
        return;
    }
    active = rv->active;
    sensing = rv->sensing;
    react_face = rv->react_face;
    view_3d = rv->view_3d;
    face_ruview_init(rv);
    rv->active = active;
    rv->sensing = sensing;
    rv->react_face = react_face;
    rv->view_3d = view_3d;
}

void face_ruview_set_active(face_ruview_t *rv, bool active) {
    if (rv) {
        rv->active = active;
    }
}

void face_ruview_set_sensing(face_ruview_t *rv, bool sensing) {
    if (rv) {
        rv->sensing = sensing;
    }
}

void face_ruview_set_react_face(face_ruview_t *rv, bool react_face) {
    if (rv) {
        rv->react_face = react_face;
    }
}

void face_ruview_set_view_3d(face_ruview_t *rv, bool view_3d) {
    if (rv) {
        rv->view_3d = view_3d;
    }
}

void face_ruview_recalibrate(face_ruview_t *rv) {
    int i;
    if (!rv) {
        return;
    }
    for (i = 0; i < FACE_RUVIEW_MAX_NODES; ++i) {
        if (rv->nodes[i].used) {
            rv_node_reset_calibration(&rv->nodes[i], rv->nodes[i].last_seen_ms);
        }
    }
    rv->calibrating = true;
    rv->calib_pct = 0u;
    rv->present = false;
    rv->n_persons = 0u;
    rv->fall_alert = false;
    rv->breathing_bpm = 0.0f;
    rv->heartrate_bpm = 0.0f;
}

bool face_ruview_ingest_packet(face_ruview_t *rv, const uint8_t *data, size_t len,
                               uint32_t now_ms, bool is_c6_onboard,
                               bool sanitize_first_word) {
    uint32_t magic;
    uint8_t node_id;
    face_ruview_node_t *n;

    if (!rv || !data || len < 8u || !rv->sensing) {
        return false;
    }

    magic = rv_read_u32_le(data);

    if (magic == FACE_RUVIEW_MAGIC_CSI) {
        /* ADR-018 Raw CSI: 20-byte header + up to 512 bytes I/Q payload */
        uint16_t n_subcarriers;
        uint8_t flags;
        size_t payload_len;
        uint16_t n_sc;
        uint8_t payload[512];

        if (len < 20u) {
            return false;
        }
        node_id = data[4];
        n = rv_get_or_alloc_node(rv, node_id, is_c6_onboard, now_ms);
        rv_touch_node_ms(n, now_ms);
        n->n_antennas = data[5];
        n_subcarriers = rv_read_u16_le(data + 6);
        n->freq_mhz = rv_read_u32_le(data + 8);
        n->seq = rv_read_u32_le(data + 12);
        n->rssi = (int8_t)data[16];
        n->noise_floor = (int8_t)data[17];
        n->ppdu_type = data[18];
        flags = data[19];
        n->flags = flags;
        n->has_external_vitals = false;

        payload_len = len - 20u;
        if (payload_len > sizeof(payload)) {
            payload_len = sizeof(payload);
        }
        size_t expected_sc = (n_subcarriers > FACE_RUVIEW_MAX_SUBCARRIERS)
                                 ? FACE_RUVIEW_MAX_SUBCARRIERS
                                 : (size_t)n_subcarriers;
        if (expected_sc > 0u && payload_len < expected_sc * 2u) {
            return false; /* Truncated ADR-018 payload */
        }
        if (payload_len > 0u) {
            memcpy(payload, data + 20u, payload_len);
        }
        if ((sanitize_first_word || (flags & FACE_RUVIEW_CSI_FLAG_FIRST_WORD_SANITIZED) != 0u) &&
            payload_len >= 4u) {
            payload[0] = 0u;
            payload[1] = 0u;
            payload[2] = 0u;
            payload[3] = 0u;
        }

        n_sc = (uint16_t)(payload_len / 2u);
        if (n_subcarriers > 0u && n_subcarriers < n_sc) {
            n_sc = n_subcarriers;
        }
        if (n_sc > FACE_RUVIEW_MAX_SUBCARRIERS) {
            n_sc = FACE_RUVIEW_MAX_SUBCARRIERS;
        }

        rv_process_csi_frame(rv, n, payload, n_sc, now_ms);
    } else if (magic == FACE_RUVIEW_MAGIC_VITALS || magic == FACE_RUVIEW_MAGIC_FUSED) {
        /* ADR-039 Vitals (32 bytes) / ADR-063 Fused Vitals (48 bytes) */
        bool is_fused = (magic == FACE_RUVIEW_MAGIC_FUSED);
        uint8_t flags;
        uint16_t br_raw;
        uint32_t hr_raw;
        uint8_t np;
        float me;
        float ps;

        if (len < (is_fused ? 48u : 32u)) {
            return false;
        }
        node_id = data[4];
        n = rv_get_or_alloc_node(rv, node_id, is_c6_onboard, now_ms);
        rv_touch_node_ms(n, now_ms);
        n->has_external_vitals = true;
        n->calibrating = false;
        n->frames++;

        flags = data[5];
        n->flags = flags;
        br_raw = rv_read_u16_le(data + 6);
        hr_raw = rv_read_u32_le(data + 8);
        n->rssi = (int8_t)data[12];
        np = data[13];
        if (is_fused) {
            n->mmwave_present = (flags & FACE_RUVIEW_VITAL_FLAG_MMWAVE_PRESENT) != 0u;
            n->mmwave_type = data[14];
            n->fusion_confidence = data[15];
        }
        me = rv_read_f32_le(data + 16);
        ps = rv_read_f32_le(data + 20);

        n->present = (flags & FACE_RUVIEW_VITAL_FLAG_PRESENCE) != 0u;
        n->fall_alert = (flags & FACE_RUVIEW_VITAL_FLAG_FALL) != 0u;
        n->motion_energy = rv_clampf(me, 0.0f, 100.0f);
        n->presence_score = rv_clampf(ps, 0.0f, 100.0f);
        if (!n->present) {
            n->n_persons = 0u;
            n->breathing_bpm = 0.0f;
            n->heartrate_bpm = 0.0f;
        } else {
            if (np == 0u) {
                np = 1u;
            }
            if (np > FACE_RUVIEW_MAX_PERSONS) {
                np = FACE_RUVIEW_MAX_PERSONS;
            }
            n->n_persons = np;
            n->breathing_bpm = (br_raw > 0u) ? rv_clampf((float)br_raw * 0.01f, 6.0f, 35.0f) : 0.0f;
            n->heartrate_bpm = (hr_raw > 0u) ? rv_clampf((float)hr_raw * 0.0001f, 40.0f, 130.0f) : 0.0f;
        }
    } else if (magic == FACE_RUVIEW_MAGIC_FEATURES) {
        /* ADR-069 Features (48 bytes) */
        int k;
        if (len < 48u) {
            return false;
        }
        node_id = data[4];
        n = rv_get_or_alloc_node(rv, node_id, is_c6_onboard, now_ms);
        rv_touch_node_ms(n, now_ms);
        n->seq = (uint32_t)rv_read_u16_le(data + 6);
        n->frames++;
        for (k = 0; k < 8; ++k) {
            n->features[k] = rv_read_f32_le(data + 16u + (size_t)k * 4u);
        }
    } else if (magic == FACE_RUVIEW_MAGIC_POSE3D) {
        /* Host-fed COCO-17 3D Skeletons:
         * 16-byte header + n_persons * 106-byte records */
        uint8_t n_persons;
        uint8_t flags;
        uint8_t p;
        if (len < 16u) {
            return false;
        }
        node_id = data[4];
        n_persons = data[5];
        flags = data[6];
        if (n_persons > FACE_RUVIEW_MAX_PERSONS) {
            return false;
        }
        if (len < 16u + (size_t)n_persons * 106u) {
            return false;
        }

        memset(rv->poses, 0, sizeof(rv->poses));
        for (p = 0; p < n_persons; ++p) {
            const uint8_t *rec = data + 16u + (size_t)p * 106u;
            face_ruview_pose_t *po = &rv->poses[p];
            uint8_t j;
            po->active = true;
            po->person_id = rec[0];
            po->confidence = (rec[1] <= 100u) ? rec[1] : 100u;
            po->posture = (rec[2] <= 3u) ? rec[2] : 0u;
            for (j = 0; j < FACE_RUVIEW_POSE_JOINTS; ++j) {
                const uint8_t *jp = rec + 4u + (size_t)j * 6u;
                float xmm = (float)rv_read_i16_le(jp + 0);
                float ymm = (float)rv_read_i16_le(jp + 2);
                float zmm = (float)rv_read_i16_le(jp + 4);
                po->jx[j] = rv_clampf(xmm / 2000.0f, -1.0f, 1.0f);
                po->jy[j] = rv_clampf(ymm / 1500.0f, 0.0f, 1.45f);
                po->jz[j] = rv_clampf(zmm / 2000.0f, -1.0f, 1.0f);
            }
        }
        rv->pose_stream_active = true;
        rv->pose_last_ms = now_ms;
        rv->frames_pose++;

        n = rv_get_or_alloc_node(rv, node_id, is_c6_onboard, now_ms);
        rv_touch_node_ms(n, now_ms);
        n->has_external_vitals = true;
        n->calibrating = false;
        n->seq = rv_read_u32_le(data + 8);
        n->frames++;
        n->present = (n_persons > 0u) || ((flags & 1u) != 0u);
        n->n_persons = n->present ? ((n_persons > 0u) ? n_persons : 1u) : 0u;
        n->fall_alert = (flags & 2u) != 0u;
        if (n->rssi == -127) {
            n->rssi = -45;
        }
    } else {
        return false;
    }

    if (is_c6_onboard) {
        rv->frames_c6++;
    } else {
        rv->frames_udp++;
    }

    /* Update PPS sliding bucket */
    if (rv->pps_win_start_ms == 0u) {
        rv->pps_win_start_ms = now_ms;
    }
    rv->pps_win_frames++;
    {
        uint32_t win_ms = rv_elapsed_ms(now_ms, rv->pps_win_start_ms);
        if (win_ms >= 1000u) {
            if (win_ms <= 4000u) {
                float inst_pps = 1000.0f * (float)rv->pps_win_frames / (float)win_ms;
                rv->pps = isfinite(inst_pps) ? inst_pps : 0.0f;
            } else {
                rv->pps = 0.0f;
            }
            rv->pps_win_start_ms = now_ms;
            rv->pps_win_frames = 0u;
        }
    }

    rv_refresh_aggregates(rv, now_ms);
    return true;
}

void face_ruview_tick(face_ruview_t *rv, uint32_t now_ms, uint32_t dt_ms) {
    int i;
    if (!rv) {
        return;
    }
    rv->anim_ms += dt_ms;

    for (i = 0; i < FACE_RUVIEW_MAX_NODES; ++i) {
        face_ruview_node_t *n = &rv->nodes[i];
        if (!n->used) {
            continue;
        }
        if (rv_elapsed_ms(now_ms, n->last_seen_ms) >= FACE_RUVIEW_STALE_MS) {
            memset(n, 0, sizeof(*n));
            continue;
        }
        if (n->fall_alert && !n->has_external_vitals &&
            (int32_t)(now_ms - n->fall_cooldown_until_ms) >= 0) {
            n->fall_alert = false;
        }
    }

    if (rv->pose_stream_active &&
        rv_elapsed_ms(now_ms, rv->pose_last_ms) >= FACE_RUVIEW_POSE_STALE_MS) {
        rv->pose_stream_active = false;
        memset(rv->poses, 0, sizeof(rv->poses));
    }

    if (rv->pps_win_start_ms != 0u && rv_elapsed_ms(now_ms, rv->pps_win_start_ms) >= 4000u) {
        rv->pps = 0.0f;
        rv->pps_win_frames = 0u;
        rv->pps_win_start_ms = now_ms;
    }

    rv_refresh_aggregates(rv, now_ms);
}

/* ------------------------------------------------------------------------- */
/* 1024x600 RGB565 Dark-Glass Renderer                                       */
/* ------------------------------------------------------------------------- */

static uint16_t rv_rgb565(uint32_t rgb) {
    uint32_t r = (rgb >> 16) & 0xFFu;
    uint32_t g = (rgb >> 8) & 0xFFu;
    uint32_t b = rgb & 0xFFu;
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static uint16_t rv_blend565(uint16_t dst, uint32_t rgb, uint8_t alpha) {
    uint32_t inv;
    uint32_t dr, dg, db;
    uint32_t sr, sg, sb;
    uint32_t rr, rg, rb;
    if (alpha == 0u) {
        return dst;
    }
    if (alpha == 255u) {
        return rv_rgb565(rgb);
    }
    inv = 255u - (uint32_t)alpha;
    dr = (uint32_t)((dst >> 11) & 0x1Fu) * 255u / 31u;
    dg = (uint32_t)((dst >> 5) & 0x3Fu) * 255u / 63u;
    db = (uint32_t)(dst & 0x1Fu) * 255u / 31u;
    sr = (rgb >> 16) & 0xFFu;
    sg = (rgb >> 8) & 0xFFu;
    sb = rgb & 0xFFu;
    rr = (sr * alpha + dr * inv) / 255u;
    rg = (sg * alpha + dg * inv) / 255u;
    rb = (sb * alpha + db * inv) / 255u;
    return (uint16_t)(((rr & 0xF8u) << 8) | ((rg & 0xFCu) << 3) | (rb >> 3));
}

static void rv_put_px(uint16_t *fb, int w, int h, int x, int y, uint32_t rgb, uint8_t alpha) {
    if (x < 0 || y < 0 || x >= w || y >= h || alpha == 0u) {
        return;
    }
    fb[y * w + x] = rv_blend565(fb[y * w + x], rgb, alpha);
}

static void rv_fill_rect(uint16_t *fb, int w, int h, int x0, int y0, int x1, int y1,
                         uint32_t rgb, uint8_t alpha) {
    int x, y;
    int cx0 = rv_clampi(x0, 0, w - 1);
    int cy0 = rv_clampi(y0, 0, h - 1);
    int cx1 = rv_clampi(x1, 0, w - 1);
    int cy1 = rv_clampi(y1, 0, h - 1);
    if (cx0 > cx1 || cy0 > cy1) {
        return;
    }
    if (alpha == 255u) {
        uint16_t c = rv_rgb565(rgb);
        for (y = cy0; y <= cy1; ++y) {
            uint16_t *row = fb + y * w;
            for (x = cx0; x <= cx1; ++x) {
                row[x] = c;
            }
        }
    } else {
        for (y = cy0; y <= cy1; ++y) {
            uint16_t *row = fb + y * w;
            for (x = cx0; x <= cx1; ++x) {
                row[x] = rv_blend565(row[x], rgb, alpha);
            }
        }
    }
}

static void rv_draw_round_card(uint16_t *fb, int w, int h,
                               int x0, int y0, int x1, int y1,
                               int r, uint32_t bg_rgb, uint8_t bg_alpha,
                               uint32_t border_rgb, uint8_t border_alpha) {
    int x, y;
    int cx0 = rv_clampi(x0, 0, w - 1);
    int cy0 = rv_clampi(y0, 0, h - 1);
    int cx1 = rv_clampi(x1, 0, w - 1);
    int cy1 = rv_clampi(y1, 0, h - 1);
    int r2 = r * r;
    int ri = (r > 1) ? (r - 1) : 0;
    int ri2 = ri * ri;

    for (y = cy0; y <= cy1; ++y) {
        uint16_t *row = fb + y * w;
        for (x = cx0; x <= cx1; ++x) {
            int dx = 0;
            int dy = 0;
            int d2;
            bool is_border = false;

            if (x < x0 + r && y < y0 + r) {
                dx = (x0 + r) - x;
                dy = (y0 + r) - y;
            } else if (x > x1 - r && y < y0 + r) {
                dx = x - (x1 - r);
                dy = (y0 + r) - y;
            } else if (x < x0 + r && y > y1 - r) {
                dx = (x0 + r) - x;
                dy = y - (y1 - r);
            } else if (x > x1 - r && y > y1 - r) {
                dx = x - (x1 - r);
                dy = y - (y1 - r);
            }

            if (dx != 0 || dy != 0) {
                d2 = dx * dx + dy * dy;
                if (d2 > r2) {
                    continue;
                }
                if (d2 >= ri2) {
                    is_border = true;
                }
            } else if (x == x0 || x == x1 || y == y0 || y == y1) {
                is_border = true;
            }

            if (is_border) {
                row[x] = rv_blend565(row[x], border_rgb, border_alpha);
            } else {
                row[x] = rv_blend565(row[x], bg_rgb, bg_alpha);
            }
        }
    }
}

static void rv_draw_line(uint16_t *fb, int w, int h, int x0, int y0, int x1, int y1,
                         uint32_t rgb, uint8_t alpha) {
    int dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int sx = (x0 < x1) ? 1 : -1;
    int dy = -((y1 > y0) ? (y1 - y0) : (y0 - y1));
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    for (;;) {
        rv_put_px(fb, w, h, x0, y0, rgb, alpha);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        {
            int e2 = 2 * err;
            if (e2 >= dy) {
                err += dy;
                x0 += sx;
            }
            if (e2 <= dx) {
                err += dx;
                y0 += sy;
            }
        }
    }
}

static void rv_draw_circle(uint16_t *fb, int w, int h, int cx, int cy, int r,
                           uint32_t rgb, uint8_t alpha) {
    int x = r;
    int y = 0;
    int err = 1 - x;
    while (x >= y) {
        rv_put_px(fb, w, h, cx + x, cy + y, rgb, alpha);
        rv_put_px(fb, w, h, cx + y, cy + x, rgb, alpha);
        rv_put_px(fb, w, h, cx - y, cy + x, rgb, alpha);
        rv_put_px(fb, w, h, cx - x, cy + y, rgb, alpha);
        rv_put_px(fb, w, h, cx - x, cy - y, rgb, alpha);
        rv_put_px(fb, w, h, cx - y, cy - x, rgb, alpha);
        rv_put_px(fb, w, h, cx + y, cy - x, rgb, alpha);
        rv_put_px(fb, w, h, cx + x, cy - y, rgb, alpha);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

static void rv_fill_circle_glow(uint16_t *fb, int w, int h, int cx, int cy, int r,
                                uint32_t rgb, uint8_t max_alpha) {
    int dx, dy;
    int r2 = r * r;
    if (r <= 0) {
        return;
    }
    for (dy = -r; dy <= r; ++dy) {
        for (dx = -r; dx <= r; ++dx) {
            int d2 = dx * dx + dy * dy;
            if (d2 <= r2) {
                float norm = 1.0f - sqrtf((float)d2) / (float)r;
                uint8_t a = (uint8_t)(norm * norm * (float)max_alpha);
                rv_put_px(fb, w, h, cx + dx, cy + dy, rgb, a);
            }
        }
    }
}

static uint32_t rv_waterfall_color(uint8_t v) {
    /* 0..255 -> deep navy -> cyan -> emerald -> amber -> coral */
    if (v < 64u) {
        return 0x0A1E3Cu + ((uint32_t)v << 1) * 0x000201u;
    } else if (v < 128u) {
        uint32_t t = (uint32_t)(v - 64u);
        uint32_t g = 90u + t * 2u;
        uint32_t b = 170u + t;
        return (12u << 16) | (g << 8) | b;
    } else if (v < 192u) {
        uint32_t t = (uint32_t)(v - 128u);
        uint32_t r = 20u + t * 3u;
        uint32_t g = 210u - (t / 2u);
        uint32_t b = 180u - t * 2u;
        return (r << 16) | (g << 8) | b;
    } else {
        uint32_t t = (uint32_t)(v - 192u);
        uint32_t r = 240u;
        uint32_t g = 180u - t * 2u;
        uint32_t b = 60u + t;
        return (r << 16) | (g << 8) | b;
    }
}

static void rv_draw_centered_str(uint16_t *fb, int w, int h,
                                 int x0, int y0, int x1, int y1,
                                 const char *str, int scale,
                                 uint32_t fg_rgb, uint8_t alpha) {
    int tw = face_text_measure_str(str, scale);
    int th = 16 * scale;
    int tx = x0 + ((x1 - x0 + 1) - tw) / 2;
    int ty = y0 + ((y1 - y0 + 1) - th) / 2;
    face_text_draw_str(fb, w, h, tx, ty, str, scale, fg_rgb, alpha);
}

static void rv_draw_waveform(uint16_t *fb, int w, int h,
                             int x0, int y0, int ww, int hh,
                             const float *buf, uint16_t head,
                             uint32_t line_rgb) {
    int i;
    float max_abs = 0.001f;
    int prev_x = x0;
    int prev_y = y0 + hh / 2;
    int mid_y = y0 + hh / 2;

    rv_draw_line(fb, w, h, x0, mid_y, x0 + ww - 1, mid_y, RV_COL_BORDER, 140);

    for (i = 0; i < FACE_RUVIEW_DISP_WAVE_LEN; ++i) {
        float v = fabsf(buf[i]);
        if (isfinite(v) && v > max_abs) {
            max_abs = v;
        }
    }

    for (i = 0; i < FACE_RUVIEW_DISP_WAVE_LEN; ++i) {
        uint16_t idx = (uint16_t)((head + (uint16_t)i) % FACE_RUVIEW_DISP_WAVE_LEN);
        float val = isfinite(buf[idx]) ? (buf[idx] / max_abs) : 0.0f;
        int px = x0 + (i * (ww - 1)) / (FACE_RUVIEW_DISP_WAVE_LEN - 1);
        int py = mid_y - (int)(rv_clampf(val, -1.0f, 1.0f) * (float)(hh / 2 - 3));
        if (i > 0) {
            rv_draw_line(fb, w, h, prev_x, prev_y, px, py, line_rgb, 230);
            rv_draw_line(fb, w, h, prev_x, prev_y + 1, px, py + 1, line_rgb, 110);
        }
        prev_x = px;
        prev_y = py;
    }
}

face_rect_t face_ruview_exit_rect(int w, int h) {
    face_rect_t r;
    (void)h;
    r.x0 = w - 120;
    r.y0 = 10;
    r.x1 = w - 16;
    r.y1 = 46;
    r.valid = (w >= 200);
    return r;
}

static void rv_draw_line_glow(uint16_t *fb, int w, int h, int x0, int y0, int x1, int y1,
                              uint32_t core_rgb, uint32_t glow_rgb, uint8_t alpha) {
    uint8_t ga = (uint8_t)(alpha / 3u);
    rv_draw_line(fb, w, h, x0 - 1, y0, x1 - 1, y1, glow_rgb, ga);
    rv_draw_line(fb, w, h, x0 + 1, y0, x1 + 1, y1, glow_rgb, ga);
    rv_draw_line(fb, w, h, x0, y0 - 1, x1, y1 - 1, glow_rgb, ga);
    rv_draw_line(fb, w, h, x0, y0 + 1, x1, y1 + 1, glow_rgb, ga);
    rv_draw_line(fb, w, h, x0, y0, x1, y1, core_rgb, alpha);
}

static void rv_project_3d(float x, float y, float z,
                          float yaw, float pitch,
                          int cx, int cy, float scale,
                          int *sx, int *sy, float *depth_out) {
    float cyaw = cosf(yaw), syaw = sinf(yaw);
    float cp = cosf(pitch), sp = sinf(pitch);
    float yc = y - 0.42f;
    float xr = x * cyaw - z * syaw;
    float zr = x * syaw + z * cyaw;
    float yr = yc * cp + zr * sp;
    float zf = -yc * sp + zr * cp;
    float denom = 4.0f + zf;
    float persp;
    if (denom < 0.8f) denom = 0.8f;
    persp = 4.0f / denom;
    if (sx) *sx = cx + (int)(xr * persp * scale);
    if (sy) *sy = cy - (int)(yr * persp * scale);
    if (depth_out) *depth_out = zf;
}

static void rv_draw_3d_line(uint16_t *fb, int w, int h,
                            float x0, float y0, float z0,
                            float x1, float y1, float z1,
                            float yaw, float pitch, int cx, int cy, float scale,
                            uint32_t rgb, uint8_t alpha, bool glow) {
    int sx0, sy0, sx1, sy1;
    rv_project_3d(x0, y0, z0, yaw, pitch, cx, cy, scale, &sx0, &sy0, NULL);
    rv_project_3d(x1, y1, z1, yaw, pitch, cx, cy, scale, &sx1, &sy1, NULL);
    if (glow) {
        rv_draw_line_glow(fb, w, h, sx0, sy0, sx1, sy1, rgb, rgb, alpha);
    } else {
        rv_draw_line(fb, w, h, sx0, sy0, sx1, sy1, rgb, alpha);
    }
}

static void rv_draw_3d_ring(uint16_t *fb, int w, int h,
                            float px, float py, float pz, float rad,
                            float yaw, float pitch, int cx, int cy, float scale,
                            uint32_t rgb, uint8_t alpha) {
    const int segs = 20;
    int px0 = 0, py0 = 0;
    int s;
    for (s = 0; s <= segs; ++s) {
        float ang = (float)s * RV_TWO_PI_F / (float)segs;
        int sx, sy;
        rv_project_3d(px + cosf(ang) * rad, py, pz + sinf(ang) * rad,
                      yaw, pitch, cx, cy, scale, &sx, &sy, NULL);
        if (s > 0) {
            rv_draw_line(fb, w, h, px0, py0, sx, sy, rgb, alpha);
        }
        px0 = sx;
        py0 = sy;
    }
}

static void rv_draw_3d_skeleton(uint16_t *fb, int w, int h,
                                const face_ruview_pose_t *po,
                                float yaw, float pitch, int cx, int cy, float scale,
                                uint32_t bone_col, uint32_t joint_col) {
    static const uint8_t bones[14][2] = {
        {0, 1}, {0, 2}, {5, 6}, {5, 11}, {6, 12}, {11, 12},
        {5, 7}, {7, 9}, {6, 8}, {8, 10},
        {11, 13}, {13, 15}, {12, 14}, {14, 16},
    };
    int b;
    int sx[FACE_RUVIEW_POSE_JOINTS];
    int sy[FACE_RUVIEW_POSE_JOINTS];
    int j;
    for (j = 0; j < FACE_RUVIEW_POSE_JOINTS; ++j) {
        rv_project_3d(rv_clampf(po->jx[j], -1.15f, 1.15f),
                      rv_clampf(po->jy[j], 0.0f, 1.45f),
                      rv_clampf(po->jz[j], -1.15f, 1.15f),
                      yaw, pitch, cx, cy, scale, &sx[j], &sy[j], NULL);
    }

    /* Neck line: nose (0) to shoulder midpoint (5, 6) */
    {
        int mx = (sx[5] + sx[6]) / 2;
        int my = (sy[5] + sy[6]) / 2;
        rv_draw_line_glow(fb, w, h, sx[0], sy[0], mx, my, bone_col, bone_col, 240);
    }

    for (b = 0; b < 14; ++b) {
        uint8_t u = bones[b][0];
        uint8_t v = bones[b][1];
        rv_draw_line_glow(fb, w, h, sx[u], sy[u], sx[v], sy[v], bone_col, bone_col, 235);
    }

    /* Wireframe head ring at joint 0 */
    {
        int head_r = 9;
        float dist_h = sqrtf((float)((sx[5] - sx[6]) * (sx[5] - sx[6]) +
                                     (sy[5] - sy[6]) * (sy[5] - sy[6])));
        if (dist_h > 8.0f) {
            head_r = rv_clampi((int)(dist_h * 0.42f), 6, 16);
        }
        rv_fill_circle_glow(fb, w, h, sx[0], sy[0], head_r + 4, bone_col, 95);
        rv_draw_circle(fb, w, h, sx[0], sy[0], head_r, joint_col, 235);
    }

    /* Glowing joint dots */
    for (j = 5; j < FACE_RUVIEW_POSE_JOINTS; ++j) {
        rv_fill_circle_glow(fb, w, h, sx[j], sy[j], 4, joint_col, 160);
        rv_put_px(fb, w, h, sx[j], sy[j], RV_COL_TEXT, 255);
    }
}

static void rv_build_synth_pose(face_ruview_pose_t *po, float px, float pz,
                                uint32_t anim_ms, float br_bpm, float motion_e,
                                bool fallen, int idx) {
    float br_hz = ((br_bpm >= 6.0f) ? br_bpm : 15.0f) / 60.0f;
    float br_ph = (float)anim_ms * 0.001f * RV_TWO_PI_F * br_hz + (float)idx * 1.4f;
    float breath = 0.028f * sinf(br_ph);
    float sway = rv_clampf(motion_e * 0.022f, 0.01f, 0.14f) *
                 sinf((float)anim_ms * 0.0032f + (float)idx * 2.1f);
    float sh_w = 0.135f + breath * 0.65f;
    float hp_w = 0.088f;
    float x0 = px, z0 = pz;
    int j;

    memset(po, 0, sizeof(*po));
    po->active = true;
    po->person_id = (uint8_t)idx;
    po->confidence = 85u;
    po->posture = fallen ? 2u : 0u;

    /* Head & eyes/ears (0..4) */
    po->jx[0] = x0;         po->jy[0] = 1.04f + breath * 0.25f; po->jz[0] = z0;
    po->jx[1] = x0 - 0.03f; po->jy[1] = 1.06f + breath * 0.25f; po->jz[1] = z0 - 0.03f;
    po->jx[2] = x0 + 0.03f; po->jy[2] = 1.06f + breath * 0.25f; po->jz[2] = z0 - 0.03f;
    po->jx[3] = x0 - 0.05f; po->jy[3] = 1.04f;                  po->jz[3] = z0;
    po->jx[4] = x0 + 0.05f; po->jy[4] = 1.04f;                  po->jz[4] = z0;
    /* Shoulders (5, 6) */
    po->jx[5] = x0 - sh_w; po->jy[5] = 0.86f + breath; po->jz[5] = z0;
    po->jx[6] = x0 + sh_w; po->jy[6] = 0.86f + breath; po->jz[6] = z0;
    /* Elbows (7, 8) & Wrists (9, 10) */
    po->jx[7] = x0 - sh_w - 0.07f; po->jy[7] = 0.68f + sway * 0.35f; po->jz[7] = z0 - sway * 0.6f;
    po->jx[8] = x0 + sh_w + 0.07f; po->jy[8] = 0.68f - sway * 0.35f; po->jz[8] = z0 + sway * 0.6f;
    po->jx[9] = x0 - sh_w - 0.11f; po->jy[9] = 0.51f + sway * 0.7f;  po->jz[9] = z0 - sway * 1.1f;
    po->jx[10]= x0 + sh_w + 0.11f; po->jy[10]= 0.51f - sway * 0.7f;  po->jz[10]= z0 + sway * 1.1f;
    /* Hips (11, 12), Knees (13, 14), Ankles (15, 16) */
    po->jx[11] = x0 - hp_w; po->jy[11] = 0.56f; po->jz[11] = z0;
    po->jx[12] = x0 + hp_w; po->jy[12] = 0.56f; po->jz[12] = z0;
    po->jx[13] = x0 - hp_w - 0.02f; po->jy[13] = 0.31f; po->jz[13] = z0 + sway * 0.2f;
    po->jx[14] = x0 + hp_w + 0.02f; po->jy[14] = 0.31f; po->jz[14] = z0 - sway * 0.2f;
    po->jx[15] = x0 - hp_w - 0.03f; po->jy[15] = 0.03f; po->jz[15] = z0;
    po->jx[16] = x0 + hp_w + 0.03f; po->jy[16] = 0.03f; po->jz[16] = z0;

    if (fallen) {
        /* Rotate 80 degrees around X onto the floor */
        const float ca = 0.1736f; /* cos(80 deg) */
        const float sa = 0.9848f; /* sin(80 deg) */
        for (j = 0; j < FACE_RUVIEW_POSE_JOINTS; ++j) {
            float dy = po->jy[j] - 0.05f;
            float dz = po->jz[j] - z0;
            po->jy[j] = 0.12f + dy * ca - dz * sa;
            if (po->jy[j] < 0.03f) po->jy[j] = 0.03f;
            po->jz[j] = z0 + dy * sa + dz * ca - 0.45f;
        }
    }
}

static void rv_draw_3d_scene(const face_ruview_t *rv, uint16_t *fb, int w, int h,
                             int lx0, int ly0, int lx1, int ly1) {
    int cx = (lx0 + lx1) / 2;
    int cy = ly0 + 164;
    float scale = 110.0f;
    float yaw = 0.52f + 0.24f * sinf((float)rv->anim_ms * 0.00038f);
    float pitch = 0.38f;
    int g, i;

    face_text_draw_str(fb, w, h, lx0 + 16, ly0 + 12,
                       rv->pose_stream_active ? "3D POSE STREAM (17-KP)" : "3D HOLO ROOM (CSI)",
                       1, rv->pose_stream_active ? RV_COL_SKY : RV_COL_CYAN, 255);

    /* 1. 6x6 floor grid (y = 0) */
    for (g = 0; g <= 6; ++g) {
        float t = -1.0f + (float)g * (2.0f / 6.0f);
        uint8_t ga = (g == 0 || g == 6) ? 175u : 75u;
        uint32_t gc = (g == 0 || g == 6) ? RV_COL_CYAN : RV_COL_BORDER;
        rv_draw_3d_line(fb, w, h, t, 0.0f, -1.0f, t, 0.0f, 1.0f,
                        yaw, pitch, cx, cy, scale, gc, ga, false);
        rv_draw_3d_line(fb, w, h, -1.0f, 0.0f, t, 1.0f, 0.0f, t,
                        yaw, pitch, cx, cy, scale, gc, ga, false);
    }

    /* Room vertical wireframe corner posts & back upper rail */
    rv_draw_3d_line(fb, w, h, -1.0f, 0.0f, 1.0f, -1.0f, 1.15f, 1.0f,
                    yaw, pitch, cx, cy, scale, RV_COL_BORDER, 160, false);
    rv_draw_3d_line(fb, w, h, 1.0f, 0.0f, 1.0f, 1.0f, 1.15f, 1.0f,
                    yaw, pitch, cx, cy, scale, RV_COL_BORDER, 160, false);
    rv_draw_3d_line(fb, w, h, -1.0f, 0.0f, -1.0f, -1.0f, 1.15f, -1.0f,
                    yaw, pitch, cx, cy, scale, RV_COL_BORDER, 110, false);
    rv_draw_3d_line(fb, w, h, -1.0f, 1.15f, 1.0f, 1.0f, 1.15f, 1.0f,
                    yaw, pitch, cx, cy, scale, RV_COL_BORDER, 145, false);
    rv_draw_3d_line(fb, w, h, -1.0f, 1.15f, -1.0f, -1.0f, 1.15f, 1.0f,
                    yaw, pitch, cx, cy, scale, RV_COL_BORDER, 100, false);

    /* 2. ESP32-C6 sensor beacon at (0, 0.02, -0.92) + expanding RF arcs */
    {
        int bx, by;
        rv_project_3d(0.0f, 0.03f, -0.92f, yaw, pitch, cx, cy, scale, &bx, &by, NULL);
        rv_fill_circle_glow(fb, w, h, bx, by, 10, RV_COL_CYAN, 175);
        rv_draw_line(fb, w, h, bx, by - 5, bx + 5, by, RV_COL_TEXT, 230);
        rv_draw_line(fb, w, h, bx + 5, by, bx, by + 5, RV_COL_TEXT, 230);
        rv_draw_line(fb, w, h, bx, by + 5, bx - 5, by, RV_COL_TEXT, 230);
        rv_draw_line(fb, w, h, bx - 5, by, bx, by - 5, RV_COL_TEXT, 230);

        if (rv->sensing) {
            for (i = 0; i < 2; ++i) {
                float phase = fmodf((float)rv->anim_ms * 0.00055f + (float)i * 0.5f, 1.0f);
                float rad = 0.16f + phase * 1.15f;
                uint8_t a = (uint8_t)((1.0f - phase) * 140.0f);
                int seg, prev_x = 0, prev_y = 0;
                for (seg = 0; seg <= 14; ++seg) {
                    float ang = 0.25f + (float)seg * (RV_PI_F - 0.50f) / 14.0f;
                    int sx, sy;
                    rv_project_3d(cosf(ang) * rad, 0.01f, -0.92f + sinf(ang) * rad,
                                  yaw, pitch, cx, cy, scale, &sx, &sy, NULL);
                    if (seg > 0) {
                        rv_draw_line(fb, w, h, prev_x, prev_y, sx, sy, RV_COL_CYAN, a);
                    }
                    prev_x = sx;
                    prev_y = sy;
                }
            }
        }
    }

    /* 3. 3D CSI Subcarrier Wave Ribbon along back wall (z = 0.94) */
    {
        uint8_t latest = (uint8_t)((rv->waterfall_head + FACE_RUVIEW_WATERFALL_ROWS - 1) %
                                   FACE_RUVIEW_WATERFALL_ROWS);
        int prev_x = 0, prev_y = 0;
        for (i = 0; i < 32; ++i) {
            uint8_t v = rv->waterfall[latest][i * 2];
            float wx = -0.95f + 1.90f * ((float)i / 31.0f);
            float wy = 0.04f + ((float)v / 255.0f) * 0.72f;
            uint32_t col = rv_waterfall_color(v);
            int bx, by, tx, ty;
            rv_project_3d(wx, 0.02f, 0.94f, yaw, pitch, cx, cy, scale, &bx, &by, NULL);
            rv_project_3d(wx, wy, 0.94f, yaw, pitch, cx, cy, scale, &tx, &ty, NULL);
            rv_draw_line(fb, w, h, bx, by, tx, ty, col, 130);
            if (i > 0) {
                rv_draw_line_glow(fb, w, h, prev_x, prev_y, tx, ty, col, col, 225);
            }
            prev_x = tx;
            prev_y = ty;
        }
    }

    /* 4. Host-fed 17-KP 3D skeletons OR synthesized CSI 3D figures + floor ripples */
    if (rv->pose_stream_active) {
        for (i = 0; i < FACE_RUVIEW_MAX_PERSONS; ++i) {
            const face_ruview_pose_t *po = &rv->poses[i];
            if (!po->active) continue;
            uint32_t col = (rv->fall_alert || po->posture == 2u) ? RV_COL_RED : RV_COL_SKY;
            float fpx = rv_clampf((po->jx[11] + po->jx[12]) * 0.5f, -1.0f, 1.0f);
            float fpz = rv_clampf((po->jz[11] + po->jz[12]) * 0.5f, -1.0f, 1.0f);
            float rp = fmodf((float)rv->anim_ms * 0.0008f + (float)i * 0.35f, 1.0f);
            rv_draw_3d_ring(fb, w, h, fpx, 0.01f, fpz, 0.18f + rp * 0.32f,
                            yaw, pitch, cx, cy, scale, col, (uint8_t)((1.0f - rp) * 180.0f));
            rv_draw_3d_ring(fb, w, h, fpx, 0.01f, fpz, 0.16f,
                            yaw, pitch, cx, cy, scale, col, 160);
            rv_draw_3d_skeleton(fb, w, h, po, yaw, pitch, cx, cy, scale, col, RV_COL_CYAN);
        }
    } else {
        for (i = 0; i < FACE_RUVIEW_MAX_PERSONS; ++i) {
            const face_ruview_person_t *p = &rv->persons[i];
            if (!p->active) continue;
            float px = rv_clampf(p->norm_x * 0.72f, -0.78f, 0.78f);
            float pz = rv_clampf(p->norm_y * 0.72f, -0.68f, 0.72f);
            uint32_t pcol = rv->fall_alert ? RV_COL_RED : RV_COL_EMERALD;
            uint32_t jcol = rv->fall_alert ? RV_COL_AMBER : RV_COL_CYAN;
            int r;
            for (r = 0; r < 2; ++r) {
                float ph = fmodf((float)rv->anim_ms * 0.00075f + (float)i * 0.3f + (float)r * 0.5f, 1.0f);
                uint8_t a = (uint8_t)((1.0f - ph) * 185.0f);
                rv_draw_3d_ring(fb, w, h, px, 0.01f, pz, 0.15f + ph * 0.36f,
                                yaw, pitch, cx, cy, scale, pcol, a);
            }
            face_ruview_pose_t synth;
            rv_build_synth_pose(&synth, px, pz, rv->anim_ms, rv->breathing_bpm,
                                rv->motion_energy, rv->fall_alert, i);
            rv_draw_3d_skeleton(fb, w, h, &synth, yaw, pitch, cx, cy, scale, pcol, jcol);
        }
    }
    (void)ly1;
}

face_rect_t face_ruview_toolbar_rect(int idx, int w, int h) {
    face_rect_t r;
    int margin = 16;
    int gap = 12;
    int usable = w - 2 * margin - 4 * gap;
    int btn_w = usable / 5;
    if (idx < 0 || idx > 4 || btn_w <= 20 || h < 120) {
        r.x0 = r.y0 = r.x1 = r.y1 = 0;
        r.valid = false;
        return r;
    }
    r.x0 = margin + idx * (btn_w + gap);
    r.x1 = r.x0 + btn_w - 1;
    r.y0 = h - 64;
    r.y1 = h - 12;
    r.valid = true;
    return r;
}

void face_ruview_draw(const face_ruview_t *rv, uint16_t *fb, int w, int h) {
    bool has_c6 = false;
    bool has_udp = false;
    const char *badge_txt = "IDLE";
    uint32_t badge_col = RV_COL_DIM;
    char buf[96];
    int i;

    if (!rv || !fb || w < 320 || h < 240 || !rv->active) {
        return;
    }

    has_c6 = rv->nodes[0].used;
    for (i = 1; i < FACE_RUVIEW_MAX_NODES; ++i) {
        if (rv->nodes[i].used) {
            has_udp = true;
            break;
        }
    }

    if (!rv->sensing) {
        badge_txt = "IDLE";
        badge_col = RV_COL_DIM;
    } else if (rv->pose_stream_active) {
        badge_txt = "3D POSE";
        badge_col = RV_COL_SKY;
    } else if (rv->calibrating) {
        badge_txt = "CALIBRATING";
        badge_col = RV_COL_AMBER;
    } else if (has_c6 && has_udp) {
        badge_txt = "C6 + MESH";
        badge_col = RV_COL_EMERALD;
    } else if (has_c6) {
        badge_txt = "ONBOARD C6";
        badge_col = RV_COL_CYAN;
    } else if (has_udp) {
        badge_txt = "UDP :5005";
        badge_col = RV_COL_SKY;
    }

    /* Fullscreen dark-glass backdrop */
    rv_fill_rect(fb, w, h, 0, 0, w - 1, h - 1, RV_COL_BG, 255);

    /* ---------------- Header Bar ---------------- */
    rv_draw_round_card(fb, w, h, 16, 8, w - 16, 52, 10,
                       RV_COL_CARD_BG, 240, RV_COL_BORDER, 200);
    face_text_draw_str(fb, w, h, 30, 22, "RUVIEW WIFI CSI", 1, RV_COL_TEXT, 255);

    /* Live source badge */
    {
        int bx0 = 186;
        int bx1 = bx0 + face_text_measure_str(badge_txt, 1) + 24;
        rv_draw_round_card(fb, w, h, bx0, 15, bx1, 43, 8,
                           badge_col, 55, badge_col, 220);
        rv_draw_centered_str(fb, w, h, bx0, 15, bx1, 43, badge_txt, 1, badge_col, 255);
    }

    /* PPS & RSSI readout */
    snprintf(buf, sizeof(buf), "%.0f PPS   %d dBm",
             (double)rv->pps, (int)rv->rssi);
    face_text_draw_str(fb, w, h, w - 320, 22, buf, 1, RV_COL_MUTED, 255);

    /* Top-right EXIT button */
    {
        face_rect_t er = face_ruview_exit_rect(w, h);
        rv_draw_round_card(fb, w, h, er.x0, er.y0, er.x1, er.y1, 8,
                           RV_COL_RED, 45, RV_COL_RED, 210);
        rv_draw_centered_str(fb, w, h, er.x0, er.y0, er.x1, er.y1, "EXIT", 1, RV_COL_TEXT, 255);
    }

    /* ---------------- Left Panel: Radar + Waterfall ---------------- */
    {
        int lx0 = 16;
        int ly0 = 64;
        int lx1 = (w >= 900) ? 516 : (w / 2 - 8);
        int ly1 = h - 76;
        int rcx = (lx0 + lx1) / 2;
        int rcy = ly0 + 162;
        int rmax = 136;
        int ring;
        float sweep_ang = (float)rv->anim_ms * 0.0022f;

        rv_draw_round_card(fb, w, h, lx0, ly0, lx1, ly1, 14,
                           RV_COL_CARD_BG, 245,
                           rv->fall_alert ? RV_COL_RED : RV_COL_BORDER,
                           rv->fall_alert ? 240 : 180);

        if (rv->view_3d) {
            rv_draw_3d_scene(rv, fb, w, h, lx0, ly0, lx1, ly1);
        } else {
            face_text_draw_str(fb, w, h, lx0 + 16, ly0 + 12, "FRESNEL SPATIAL RADAR", 1, RV_COL_MUTED, 255);

            /* Concentric RF rings & crosshairs */
            for (ring = 1; ring <= 4; ++ring) {
                int rr = (rmax * ring) / 4;
                rv_draw_circle(fb, w, h, rcx, rcy, rr, RV_COL_BORDER, (ring == 4) ? 200 : 120);
            }
            rv_draw_line(fb, w, h, rcx - rmax, rcy, rcx + rmax, rcy, RV_COL_BORDER, 90);
            rv_draw_line(fb, w, h, rcx, rcy - rmax, rcx, rcy + rmax, RV_COL_BORDER, 90);

            /* Animated radar sweep line */
            if (rv->sensing) {
                int sx = rcx + (int)(cosf(sweep_ang) * (float)rmax);
                int sy = rcy + (int)(sinf(sweep_ang) * (float)rmax);
                rv_draw_line(fb, w, h, rcx, rcy, sx, sy, RV_COL_CYAN, 210);
            }

            /* Animated glowing occupant halos */
            for (i = 0; i < FACE_RUVIEW_MAX_PERSONS; ++i) {
                const face_ruview_person_t *p = &rv->persons[i];
                if (!p->active) {
                    continue;
                }
                {
                    int px = rcx + (int)(p->norm_x * (float)rmax);
                    int py = rcy + (int)(p->norm_y * (float)rmax);
                    int pulse = 18 + (int)(6.0f * sinf(p->phase));
                    uint32_t pcol = rv->fall_alert ? RV_COL_RED : RV_COL_EMERALD;
                    rv_fill_circle_glow(fb, w, h, px, py, pulse + 10, pcol, 150);
                    rv_draw_circle(fb, w, h, px, py, pulse, pcol, 230);
                    rv_fill_circle_glow(fb, w, h, px, py, 7, RV_COL_TEXT, 230);
                }
            }
        }

        if (rv->calibrating) {
            snprintf(buf, sizeof(buf), "CALIBRATING %u%%", (unsigned)rv->calib_pct);
            rv_draw_centered_str(fb, w, h, lx0 + 20, rcy - 12, lx1 - 20, rcy + 12,
                                 buf, 1, RV_COL_AMBER, 255);
        }

        /* Bottom 64-col x 36-row subcarrier waterfall strip */
        {
            int wx0 = lx0 + 26;
            int wy0 = ly1 - 126;
            int col_w = 7;
            int row_h = 3;
            int r_idx, c_idx;

            face_text_draw_str(fb, w, h, wx0, wy0 - 18, "SUBCARRIER WATERFALL (64ch)", 1, RV_COL_MUTED, 255);
            rv_draw_round_card(fb, w, h, wx0 - 2, wy0 - 2,
                               wx0 + FACE_RUVIEW_WATERFALL_COLS * col_w + 1,
                               wy0 + FACE_RUVIEW_WATERFALL_ROWS * row_h + 1,
                               4, RV_COL_BG, 255, RV_COL_BORDER, 180);

            for (r_idx = 0; r_idx < FACE_RUVIEW_WATERFALL_ROWS; ++r_idx) {
                uint8_t src_row = (uint8_t)((rv->waterfall_head + FACE_RUVIEW_WATERFALL_ROWS - 1 - r_idx) %
                                            FACE_RUVIEW_WATERFALL_ROWS);
                int py0 = wy0 + r_idx * row_h;
                for (c_idx = 0; c_idx < FACE_RUVIEW_WATERFALL_COLS; ++c_idx) {
                    uint8_t val = rv->waterfall[src_row][c_idx];
                    uint32_t col = rv_waterfall_color(val);
                    int px0 = wx0 + c_idx * col_w;
                    rv_fill_rect(fb, w, h, px0, py0, px0 + col_w - 1, py0 + row_h - 1, col, 255);
                }
            }
        }
    }

    /* ---------------- Right Panel: 5 Telemetry Cards ---------------- */
    {
        int rx0 = (w >= 900) ? 532 : (w / 2 + 8);
        int rx1 = w - 16;

        /* 1. Presence & Person Count Card */
        {
            int y0 = 64, y1 = 138;
            const char *p_label = rv->fall_alert ? "FALL ALERT!" : (rv->present ? "DETECTED" : "CLEAR");
            uint32_t p_col = rv->fall_alert ? RV_COL_RED : (rv->present ? RV_COL_EMERALD : RV_COL_MUTED);

            rv_draw_round_card(fb, w, h, rx0, y0, rx1, y1, 12,
                               RV_COL_CARD_BG, 245,
                               rv->fall_alert ? RV_COL_RED : RV_COL_BORDER, 190);
            face_text_draw_str(fb, w, h, rx0 + 16, y0 + 10, "PRESENCE & OCCUPANCY", 1, RV_COL_MUTED, 255);
            snprintf(buf, sizeof(buf), (rv->n_persons == 1u) ? "%u PERSON" : "%u PERSONS",
                     (unsigned)rv->n_persons);
            face_text_draw_str(fb, w, h, rx0 + 16, y0 + 36, buf, 2, RV_COL_TEXT, 255);

            rv_draw_round_card(fb, w, h, rx1 - 148, y0 + 20, rx1 - 14, y0 + 54, 8,
                               p_col, 50, p_col, 220);
            rv_draw_centered_str(fb, w, h, rx1 - 148, y0 + 20, rx1 - 14, y0 + 54,
                                 p_label, 1, p_col, 255);
        }

        /* 2. Motion Energy Card */
        {
            int y0 = 146, y1 = 204;
            int bar_x0 = rx0 + 16;
            int bar_x1 = rx1 - 16;
            int bar_w = bar_x1 - bar_x0;
            float th = (isfinite(rv->thresh_high) && rv->thresh_high > 0.0f) ? rv->thresh_high : 0.80f;
            float scale_max = th * 2.5f;
            if (scale_max < 1.0f) scale_max = 1.0f;
            float norm_e = rv_clampf(rv->presence_score / scale_max, 0.0f, 1.0f);
            int fill_x = bar_x0 + (int)(norm_e * (float)bar_w);
            int tick_x = bar_x0 + (int)(rv_clampf(th / scale_max, 0.05f, 0.95f) * (float)bar_w);
            uint32_t bar_col = (rv->presence_score >= th)
                                   ? (rv->fall_alert ? RV_COL_RED : RV_COL_EMERALD)
                                   : RV_COL_CYAN;

            rv_draw_round_card(fb, w, h, rx0, y0, rx1, y1, 12,
                               RV_COL_CARD_BG, 245, RV_COL_BORDER, 180);
            face_text_draw_str(fb, w, h, rx0 + 16, y0 + 10, "MOTION ENERGY", 1, RV_COL_MUTED, 255);
            snprintf(buf, sizeof(buf), "%.2f  (score %.2f / %.2f)",
                     (double)rv->motion_energy, (double)rv->presence_score, (double)th);
            face_text_draw_str(fb, w, h, rx1 - 246, y0 + 10, buf, 1, bar_col, 255);

            rv_draw_round_card(fb, w, h, bar_x0, y0 + 34, bar_x1, y0 + 48, 5,
                               RV_COL_BG, 255, RV_COL_BORDER, 160);
            if (fill_x > bar_x0 + 2) {
                rv_fill_rect(fb, w, h, bar_x0 + 1, y0 + 35, fill_x - 1, y0 + 47,
                             bar_col, 235);
            }
            /* Crisp vertical threshold marker */
            rv_fill_rect(fb, w, h, tick_x - 1, y0 + 32, tick_x + 1, y0 + 50, RV_COL_AMBER, 240);
        }

        /* 3. Breathing Waveform + BPM Card */
        {
            int y0 = 212, y1 = 312;
            rv_draw_round_card(fb, w, h, rx0, y0, rx1, y1, 12,
                               RV_COL_CARD_BG, 245, RV_COL_BORDER, 180);
            face_text_draw_str(fb, w, h, rx0 + 16, y0 + 10, "BREATHING", 1, RV_COL_MUTED, 255);
            if (rv->present && rv->breathing_bpm >= 6.0f) {
                snprintf(buf, sizeof(buf), "%.1f BPM", (double)rv->breathing_bpm);
            } else {
                snprintf(buf, sizeof(buf), "-- BPM");
            }
            face_text_draw_str(fb, w, h, rx1 - 154, y0 + 14, buf, 2, RV_COL_EMERALD, 255);
            rv_draw_waveform(fb, w, h, rx0 + 16, y0 + 34, (rx1 - rx0) - 184, 58,
                             rv->disp_breath, rv->disp_head, RV_COL_EMERALD);
        }

        /* 4. Heart Rate Waveform + BPM Card */
        {
            int y0 = 320, y1 = 420;
            rv_draw_round_card(fb, w, h, rx0, y0, rx1, y1, 12,
                               RV_COL_CARD_BG, 245, RV_COL_BORDER, 180);
            face_text_draw_str(fb, w, h, rx0 + 16, y0 + 10, "HEART RATE", 1, RV_COL_MUTED, 255);
            if (rv->present && rv->heartrate_bpm >= 40.0f) {
                snprintf(buf, sizeof(buf), "%.0f BPM", (double)rv->heartrate_bpm);
            } else {
                snprintf(buf, sizeof(buf), "-- BPM");
            }
            face_text_draw_str(fb, w, h, rx1 - 154, y0 + 14, buf, 2, RV_COL_CORAL, 255);
            rv_draw_waveform(fb, w, h, rx0 + 16, y0 + 34, (rx1 - rx0) - 184, 58,
                             rv->disp_hr, rv->disp_head, RV_COL_CORAL);
        }

        /* 5. Active Nodes List Card */
        {
            int y0 = 428, y1 = h - 76;
            int row_idx = 0;
            rv_draw_round_card(fb, w, h, rx0, y0, rx1, y1, 12,
                               RV_COL_CARD_BG, 245, RV_COL_BORDER, 180);
            face_text_draw_str(fb, w, h, rx0 + 16, y0 + 8, "ACTIVE NODES", 1, RV_COL_MUTED, 255);

            for (i = 0; i < FACE_RUVIEW_MAX_NODES; ++i) {
                const face_ruview_node_t *n = &rv->nodes[i];
                int col = row_idx % 2;
                int rw = row_idx / 2;
                int nx = rx0 + 16 + col * ((rx1 - rx0 - 32) / 2);
                int ny = y0 + 28 + rw * 18;
                if (!n->used || ny + 14 > y1) {
                    continue;
                }
                if (n->is_c6) {
                    snprintf(buf, sizeof(buf), "C6-ONBOARD %ddBm", (int)n->rssi);
                } else {
                    snprintf(buf, sizeof(buf), "UDP-N%u %ddBm", (unsigned)n->node_id, (int)n->rssi);
                }
                face_text_draw_str(fb, w, h, nx, ny, buf, 1,
                                   n->present ? RV_COL_EMERALD : RV_COL_TEXT, 255);
                row_idx++;
            }
            if (row_idx == 0) {
                face_text_draw_str(fb, w, h, rx0 + 16, y0 + 36, "Waiting for CSI packets...",
                                   1, RV_COL_DIM, 255);
            }
        }
    }

    /* ---------------- Bottom 5-Button Touch Toolbar ---------------- */
    {
        const char *labels[5] = {
            "SENSING",
            "RECAL",
            rv->view_3d ? "3D VIEW" : "2D RADAR",
            "REACT",
            "EXIT"
        };
        for (i = 0; i < 5; ++i) {
            face_rect_t tr = face_ruview_toolbar_rect(i, w, h);
            uint32_t bg = RV_COL_CARD_BG2;
            uint32_t brd = RV_COL_BORDER;
            uint32_t fg = RV_COL_TEXT;
            uint8_t bga = 240;

            if (i == 0 && rv->sensing) {
                bg = RV_COL_EMERALD;
                brd = RV_COL_EMERALD;
                bga = 55;
            } else if (i == 1 && rv->calibrating) {
                bg = RV_COL_AMBER;
                brd = RV_COL_AMBER;
                bga = 55;
            } else if (i == 2 && rv->view_3d) {
                bg = RV_COL_SKY;
                brd = RV_COL_SKY;
                bga = 55;
            } else if (i == 3 && rv->react_face) {
                bg = RV_COL_CYAN;
                brd = RV_COL_CYAN;
                bga = 55;
            } else if (i == 4) {
                bg = RV_COL_RED;
                brd = RV_COL_RED;
                bga = 45;
            }

            if (rv->touch_active && rv->touch_down_btn == i) {
                bga = 120;
            }

            rv_draw_round_card(fb, w, h, tr.x0, tr.y0, tr.x1, tr.y1, 10, bg, bga, brd, 220);
            rv_draw_centered_str(fb, w, h, tr.x0, tr.y0, tr.x1, tr.y1, labels[i], 1, fg, 255);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Touch Hit-Testing                                                         */
/* ------------------------------------------------------------------------- */

static int rv_hit_button(int x, int y, int w, int h) {
    int i;
    face_rect_t er = face_ruview_exit_rect(w, h);
    if (er.valid && x >= er.x0 - 8 && x <= er.x1 + 8 && y >= er.y0 - 8 && y <= er.y1 + 8) {
        return 5; /* header EXIT */
    }
    for (i = 0; i < 5; ++i) {
        face_rect_t tr = face_ruview_toolbar_rect(i, w, h);
        if (tr.valid && x >= tr.x0 && x <= tr.x1 && y >= tr.y0 && y <= tr.y1) {
            return i;
        }
    }
    return -1;
}

face_ruview_action_t face_ruview_touch_down(face_ruview_t *rv, int x, int y, uint32_t now_ms) {
    int hit;
    (void)now_ms;
    if (!rv || !rv->active) {
        return FACE_RUVIEW_ACT_NONE;
    }
    hit = rv_hit_button(x, y, RV_SCREEN_W, RV_SCREEN_H);
    rv->touch_active = true;
    rv->touch_down_btn = (int8_t)hit;
    return FACE_RUVIEW_ACT_NONE;
}

face_ruview_action_t face_ruview_touch_up(face_ruview_t *rv, int x, int y, uint32_t now_ms) {
    int hit;
    int down_btn;
    (void)now_ms;
    if (!rv || !rv->active) {
        return FACE_RUVIEW_ACT_NONE;
    }
    down_btn = rv->touch_down_btn;
    rv->touch_active = false;
    rv->touch_down_btn = -1;

    hit = rv_hit_button(x, y, RV_SCREEN_W, RV_SCREEN_H);
    if (hit < 0 || hit != down_btn) {
        return FACE_RUVIEW_ACT_NONE;
    }

    switch (hit) {
    case 0:
        rv->sensing = !rv->sensing;
        return FACE_RUVIEW_ACT_SENSING;
    case 1:
        face_ruview_recalibrate(rv);
        return FACE_RUVIEW_ACT_RECAL;
    case 2:
        rv->view_3d = !rv->view_3d;
        return FACE_RUVIEW_ACT_VIEW3D;
    case 3:
        rv->react_face = !rv->react_face;
        return FACE_RUVIEW_ACT_REACT;
    case 4:
    case 5:
        return FACE_RUVIEW_ACT_EXIT;
    default:
        return FACE_RUVIEW_ACT_NONE;
    }
}

/* ------------------------------------------------------------------------- */
/* JSON Status Serialization                                                 */
/* ------------------------------------------------------------------------- */

#define RV_APPEND_JSON(...)                                                    \
    do {                                                                       \
        int _n = snprintf(out + pos, cap - pos, __VA_ARGS__);                  \
        if (_n < 0 || (size_t)_n >= (cap - pos)) {                             \
            return -1;                                                         \
        }                                                                      \
        pos += (size_t)_n;                                                     \
    } while (0)

int face_ruview_status_json(const face_ruview_t *rv, char *out, size_t cap) {
    size_t pos = 0u;
    int i;
    bool first_node = true;
    uint8_t agg_persons;

    if (!rv || !out || cap < 32u) {
        return -1;
    }

    agg_persons = rv->present ? rv->n_persons : 0u;

    RV_APPEND_JSON(
        "{\"active\":%s,\"sensing\":%s,\"react_face\":%s,\"view_3d\":%s,"
        "\"pose_stream\":%s,\"frames_pose\":%lu,"
        "\"calibrating\":%s,\"calib_pct\":%u,"
        "\"present\":%s,\"n_persons\":%u,\"fall_alert\":%s,"
        "\"breathing_bpm\":%.2f,\"heartrate_bpm\":%.2f,"
        "\"motion_energy\":%.3f,\"presence_score\":%.3f,"
        "\"thresh_high\":%.3f,\"thresh_low\":%.3f,"
        "\"sample_hz\":%.2f,\"pps\":%.2f,"
        "\"frames_c6\":%lu,\"frames_udp\":%lu,\"rssi\":%d,\"nodes\":[",
        rv->active ? "true" : "false",
        rv->sensing ? "true" : "false",
        rv->react_face ? "true" : "false",
        rv->view_3d ? "true" : "false",
        rv->pose_stream_active ? "true" : "false",
        (unsigned long)rv->frames_pose,
        rv->calibrating ? "true" : "false",
        (unsigned)rv->calib_pct,
        rv->present ? "true" : "false",
        (unsigned)agg_persons,
        rv->fall_alert ? "true" : "false",
        (double)(isfinite(rv->breathing_bpm) ? rv->breathing_bpm : 0.0f),
        (double)(isfinite(rv->heartrate_bpm) ? rv->heartrate_bpm : 0.0f),
        (double)(isfinite(rv->motion_energy) ? rv->motion_energy : 0.0f),
        (double)(isfinite(rv->presence_score) ? rv->presence_score : 0.0f),
        (double)(isfinite(rv->thresh_high) ? rv->thresh_high : 0.0f),
        (double)(isfinite(rv->thresh_low) ? rv->thresh_low : 0.0f),
        (double)(isfinite(rv->sample_hz) ? rv->sample_hz : 20.0f),
        (double)(isfinite(rv->pps) ? rv->pps : 0.0f),
        (unsigned long)rv->frames_c6,
        (unsigned long)rv->frames_udp,
        (int)rv->rssi);

    for (i = 0; i < FACE_RUVIEW_MAX_NODES; ++i) {
        const face_ruview_node_t *n = &rv->nodes[i];
        uint8_t np;
        if (!n->used) {
            continue;
        }
        np = n->present ? n->n_persons : 0u;
        if (!first_node) {
            RV_APPEND_JSON(",");
        }
        first_node = false;

        if (n->is_c6) {
            RV_APPEND_JSON(
                "{\"node_id\":%u,\"name\":\"C6-ONBOARD\",\"source\":\"c6\",",
                (unsigned)n->node_id);
        } else {
            RV_APPEND_JSON(
                "{\"node_id\":%u,\"name\":\"UDP-N%u\",\"source\":\"udp\",",
                (unsigned)n->node_id, (unsigned)n->node_id);
        }

        RV_APPEND_JSON(
            "\"rssi\":%d,\"n_subcarriers\":%u,\"freq_mhz\":%lu,"
            "\"seq\":%lu,\"present\":%s,\"n_persons\":%u,\"fall_alert\":%s,"
            "\"breathing_bpm\":%.2f,\"heartrate_bpm\":%.2f,"
            "\"motion_energy\":%.3f,\"presence_score\":%.3f,"
            "\"sample_hz\":%.2f,\"frames\":%lu}",
            (int)n->rssi,
            (unsigned)n->n_subcarriers,
            (unsigned long)n->freq_mhz,
            (unsigned long)n->seq,
            n->present ? "true" : "false",
            (unsigned)np,
            n->fall_alert ? "true" : "false",
            (double)(isfinite(n->breathing_bpm) ? n->breathing_bpm : 0.0f),
            (double)(isfinite(n->heartrate_bpm) ? n->heartrate_bpm : 0.0f),
            (double)(isfinite(n->motion_energy) ? n->motion_energy : 0.0f),
            (double)(isfinite(n->presence_score) ? n->presence_score : 0.0f),
            (double)(isfinite(n->sample_hz) ? n->sample_hz : 20.0f),
            (unsigned long)n->frames);
    }

    RV_APPEND_JSON("]}");
    return (int)pos;
}
