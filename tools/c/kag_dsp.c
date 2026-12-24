/*
 * kag_dsp.c — VCVA codec, 128-tap NLMS AEC, VAD, UtteranceSegmenter,
 * WakeWordGate, WAV PCM16 reader/writer, and espeak-ng | ffmpeg TTS streamer.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_dsp.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void set_dsp_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static inline void put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t get_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t get_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static double monotonic_seconds(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---------- VCVA Binary Voice Packet Codec (M-6 / F-09) ---------- */

static int vcva_validate_payload_len(uint8_t flags, size_t plen,
                                     char *err, size_t err_cap) {
    bool has_ref = (flags & KAG_VCVA_FLAG_HAS_REF) != 0;
    bool uplink  = (flags & KAG_VCVA_FLAG_UPLINK) != 0;
    if (has_ref) {
        size_t expected = (size_t)KAG_VOICE_FRAME_BYTES * 2u;
        if (plen != expected) {
            set_dsp_err(err, err_cap,
                        "invalid HAS_REF voice payload size: got %zu, expected %zu",
                        plen, expected);
            return -1;
        }
        return 0;
    }
    if (plen == 0 || (plen % 2u) != 0) {
        set_dsp_err(err, err_cap, "invalid voice payload size: %zu", plen);
        return -1;
    }
    if (uplink && plen != KAG_VOICE_FRAME_BYTES) {
        set_dsp_err(err, err_cap,
                    "invalid uplink voice payload size: got %zu, expected %u",
                    plen, KAG_VOICE_FRAME_BYTES);
        return -1;
    }
    if (!uplink && (plen % KAG_VOICE_FRAME_BYTES) != 0) {
        set_dsp_err(err, err_cap,
                    "invalid voice payload size: %zu is not a multiple of %u",
                    plen, KAG_VOICE_FRAME_BYTES);
        return -1;
    }
    return 0;
}

int kag_vcva_pack(const uint8_t *pcm, size_t pcm_len,
                  uint16_t gen, uint16_t seq, uint32_t ts_ms, uint8_t flags,
                  uint8_t **out_buf, size_t *out_len) {
    if ((!pcm && pcm_len > 0) || !out_buf || !out_len) return -1;
    *out_buf = NULL;
    *out_len = 0;

    if (vcva_validate_payload_len(flags, pcm_len, NULL, 0) != 0) return -1;
    if (pcm_len > SIZE_MAX - KAG_VCVA_HDR_SIZE) return -1;

    uint8_t *buf = (uint8_t *)malloc(KAG_VCVA_HDR_SIZE + pcm_len);
    if (!buf) return -1;

    buf[0] = 'V';
    buf[1] = 'A';
    buf[2] = KAG_VCVA_VERSION;
    buf[3] = flags;
    put_u16_le(buf + 4, gen);
    put_u16_le(buf + 6, seq);
    put_u32_le(buf + 8, ts_ms);
    if (pcm_len > 0) memcpy(buf + KAG_VCVA_HDR_SIZE, pcm, pcm_len);

    *out_buf = buf;
    *out_len = KAG_VCVA_HDR_SIZE + pcm_len;
    return 0;
}

int kag_vcva_unpack(const uint8_t *buf, size_t len,
                    kag_vcva_packet_t *out, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!buf || !out) {
        set_dsp_err(err, err_cap, "NULL VCVA argument");
        return -1;
    }
    if (len < KAG_VCVA_HDR_SIZE) {
        set_dsp_err(err, err_cap, "voice packet too short (%zu < %u)", len, KAG_VCVA_HDR_SIZE);
        return -1;
    }
    if (buf[0] != 'V' || buf[1] != 'A' || buf[2] != KAG_VCVA_VERSION) {
        set_dsp_err(err, err_cap, "bad voice header: magic=%02x%02x version=%u",
                    buf[0], buf[1], (unsigned int)buf[2]);
        return -1;
    }

    uint8_t flags = buf[3];
    uint16_t gen = get_u16_le(buf + 4);
    uint16_t seq = get_u16_le(buf + 6);
    uint32_t ts_ms = get_u32_le(buf + 8);
    const uint8_t *payload = buf + KAG_VCVA_HDR_SIZE;
    size_t plen = len - KAG_VCVA_HDR_SIZE;

    bool has_ref = (flags & KAG_VCVA_FLAG_HAS_REF) != 0;
    bool uplink  = (flags & KAG_VCVA_FLAG_UPLINK) != 0;

    if (vcva_validate_payload_len(flags, plen, err, err_cap) != 0) {
        return -1;
    }

    const uint8_t *mic = payload;
    size_t mic_len = has_ref ? KAG_VOICE_FRAME_BYTES : plen;
    const uint8_t *ref = has_ref ? (payload + KAG_VOICE_FRAME_BYTES) : NULL;
    size_t ref_len = has_ref ? KAG_VOICE_FRAME_BYTES : 0;

    out->version = buf[2];
    out->flags = flags;
    out->gen = gen;
    out->seq = seq;
    out->ts_ms = ts_ms;
    out->has_ref = has_ref;
    out->play_active = (flags & KAG_VCVA_FLAG_PLAY_ACTIVE) != 0;
    out->barge_in = (flags & KAG_VCVA_FLAG_BARGE_IN) != 0;
    out->uplink = uplink;
    out->mic = mic;
    out->mic_len = mic_len;
    out->ref = ref;
    out->ref_len = ref_len;
    return 0;
}

/* ---------- Mirrored Ring-Buffer Normalized LMS Echo Canceller ---------- */

void kag_nlms_aec_init(kag_nlms_aec_t *aec, int taps, double mu, double eps) {
    if (!aec) return;
    if (taps <= 0) taps = 128;
    if (taps > KAG_NLMS_MAX_TAPS) taps = KAG_NLMS_MAX_TAPS;
    if (mu <= 0.0) mu = 0.35;
    if (eps <= 0.0) eps = 1e6;
    aec->taps = taps;
    aec->mu = mu;
    aec->eps = eps;
    kag_nlms_aec_reset(aec);
}

void kag_nlms_aec_reset(kag_nlms_aec_t *aec) {
    if (!aec) return;
    memset(aec->w, 0, sizeof(aec->w));
    memset(aec->x, 0, sizeof(aec->x));
    aec->pos = 0;
    aec->x_energy = 0.0;
    aec->last_taps = aec->taps;
}

static inline float nlms_dot_f(const float *restrict w, const float *restrict xp, int taps) {
    float acc0[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float acc1[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    int k = 0;
    for (; k + 7 < taps; k += 8) {
        for (int m = 0; m < 4; m++) acc0[m] += w[k + m] * xp[k + m];
        for (int m = 0; m < 4; m++) acc1[m] += w[k + 4 + m] * xp[k + 4 + m];
    }
    float y = ((acc0[0] + acc1[0]) + (acc0[1] + acc1[1])) +
              ((acc0[2] + acc1[2]) + (acc0[3] + acc1[3]));
    for (; k < taps; k++) y += w[k] * xp[k];
    return y;
}

static inline void nlms_update_f(float *restrict w, const float *restrict xp,
                                 int taps, float step) {
    for (int k = 0; k < taps; k++) {
        w[k] += step * xp[k];
    }
}

static inline double nlms_energy_f(const float *xp, int taps) {
    double acc = 0.0;
    for (int k = 0; k < taps; k++) {
        double v = (double)xp[k];
        acc += v * v;
    }
    return acc;
}

void kag_nlms_aec_process(kag_nlms_aec_t *aec,
                          const int16_t *mic, const int16_t *ref,
                          size_t n_samples, bool play_active,
                          int16_t *out) {
    if (!aec || !mic || !out || n_samples == 0) return;
    if (!ref || !play_active) {
        if (out != mic) memcpy(out, mic, n_samples * sizeof(int16_t));
        return;
    }

    int taps = aec->taps;
    if (taps < 1 || taps > KAG_NLMS_MAX_TAPS) {
        if (out != mic) memcpy(out, mic, n_samples * sizeof(int16_t));
        return;
    }
    /* Guard against direct in-place mutation of aec->taps without re-init. */
    if (aec->last_taps != taps) {
        kag_nlms_aec_reset(aec);
    }
    int pos = aec->pos;
    if (pos < 0 || pos >= taps) pos = 0;

    double r_sum = 0.0;
    double m_sum = 0.0;
    for (size_t i = 0; i < n_samples; i++) {
        double rv = (double)ref[i];
        double mv = (double)mic[i];
        r_sum += rv * rv;
        m_sum += mv * mv;
    }
    double r_energy = r_sum / (double)n_samples;
    double m_energy = m_sum / (double)n_samples;
    bool adapt = (r_energy > 1e4) && (m_energy < r_energy * 6.0);

    float stack_tmp[KAG_VOICE_FRAME_SAMPLES];
    float *tmp = (n_samples <= KAG_VOICE_FRAME_SAMPLES)
                 ? stack_tmp
                 : (float *)malloc(n_samples * sizeof(float));
    if (!tmp) {
        if (out != mic) memcpy(out, mic, n_samples * sizeof(int16_t));
        return;
    }

    float *w = aec->w;
    float *x = aec->x;
    double mu = aec->mu;
    double eps = (aec->eps > 0.0) ? aec->eps : 1e6;

    /* Recompute reference energy once per call to prevent cumulative FP drift,
     * then maintain O(1) incrementally per sample (and re-sync every 4096 samples
     * on oversized buffers). */
    double x_energy = nlms_energy_f(x + pos, taps);
    double out_sum = 0.0;

    for (size_t i = 0; i < n_samples; i++) {
        pos = (pos == 0) ? (taps - 1) : (pos - 1);
        float x_old = x[pos];
        float x_new = (float)ref[i];
        x[pos] = x_new;
        x[pos + taps] = x_new;

        if (((i + 1u) & 4095u) == 0u) {
            x_energy = nlms_energy_f(x + pos, taps);
        } else {
            x_energy += (double)x_new * (double)x_new - (double)x_old * (double)x_old;
            if (x_energy < 0.0) x_energy = 0.0;
        }

        const float *xp = x + pos;
        float y = nlms_dot_f(w, xp, taps);
        float e = (float)mic[i] - y;
        if (adapt) {
            float step = (float)((mu / (eps + x_energy)) * (double)e);
            nlms_update_f(w, xp, taps, step);
        }
        tmp[i] = e;
        out_sum += (double)e * (double)e;
    }
    aec->pos = pos;
    aec->x_energy = x_energy;

    /* Gentle residual suppression during active far-end playback only when error < ref. */
    if (adapt && out_sum < 0.08 * r_energy * (double)n_samples) {
        for (size_t i = 0; i < n_samples; i++) {
            tmp[i] *= 0.5f;
        }
    }

    for (size_t i = 0; i < n_samples; i++) {
        double v = (double)tmp[i];
        if (v > 32767.0) v = 32767.0;
        else if (v < -32768.0) v = -32768.0;
        out[i] = (int16_t)llround(v);
    }

    if (tmp != stack_tmp) free(tmp);
}

/* ---------- Voice Activity Detector ---------- */

void kag_vad_init(kag_vad_t *vad, int onset_frames, int hangover_frames, double floor_init) {
    if (!vad) return;
    vad->onset_frames = onset_frames > 0 ? onset_frames : 3;
    vad->hangover_frames = hangover_frames > 0 ? hangover_frames : 18;
    vad->noise_floor = floor_init > 0.0 ? floor_init : 160.0;
    vad->prev_sample = 0.0;
    vad->speech_streak = 0;
    vad->silence_streak = 0;
    vad->in_speech = false;
}

void kag_vad_reset_state(kag_vad_t *vad) {
    if (!vad) return;
    vad->speech_streak = 0;
    vad->silence_streak = 0;
    vad->in_speech = false;
}

kag_vad_result_t kag_vad_process(kag_vad_t *vad, const int16_t *samples,
                                 size_t n_samples, bool play_active) {
    kag_vad_result_t res;
    memset(&res, 0, sizeof(res));
    if (!vad) return res;

    double rms = 0.0;
    if (samples && n_samples > 0) {
        double prev = vad->prev_sample;
        double acc = 0.0;
        for (size_t i = 0; i < n_samples; i++) {
            double s = (double)samples[i];
            double hp = s - 0.85 * prev;
            prev = s;
            acc += hp * hp;
        }
        vad->prev_sample = prev;
        rms = sqrt(acc / (double)n_samples);
    }

    double mult = play_active ? 4.2 : 2.8;
    double min_thr = play_active ? 420.0 : 240.0;
    double thresh = vad->noise_floor * mult;
    if (thresh < min_thr) thresh = min_thr;
    bool is_hit = rms > thresh;

    if (!vad->in_speech && !is_hit) {
        double clamped = rms;
        if (clamped < 60.0) clamped = 60.0;
        if (clamped > 1500.0) clamped = 1500.0;
        vad->noise_floor = 0.96 * vad->noise_floor + 0.04 * clamped;
    }

    bool started = false;
    bool ended = false;
    if (is_hit) {
        vad->speech_streak++;
        vad->silence_streak = 0;
        if (!vad->in_speech && vad->speech_streak >= vad->onset_frames) {
            vad->in_speech = true;
            started = true;
        }
    } else {
        vad->speech_streak = 0;
        if (vad->in_speech) {
            vad->silence_streak++;
            if (vad->silence_streak >= vad->hangover_frames) {
                vad->in_speech = false;
                ended = true;
            }
        }
    }

    res.rms = rms;
    res.threshold = thresh;
    res.speech = vad->in_speech;
    res.started = started;
    res.ended = ended;
    return res;
}

/* ---------- Utterance Segmenter (200 ms pre-roll) ---------- */

int kag_segmenter_init(kag_segmenter_t *seg, int sample_rate, int frame_samples,
                       int preroll_ms, int min_utterance_ms, int max_utterance_ms) {
    if (!seg) return -1;
    memset(seg, 0, sizeof(*seg));
    kag_vad_init(&seg->vad, 0, 0, 0.0);

    if (sample_rate <= 0) sample_rate = KAG_VOICE_SAMPLE_RATE;
    if (frame_samples <= 0) frame_samples = KAG_VOICE_FRAME_SAMPLES;
    if (preroll_ms <= 0) preroll_ms = 200;
    if (min_utterance_ms <= 0) min_utterance_ms = 240;
    if (max_utterance_ms <= 0) max_utterance_ms = 15000;

    double frame_ms = (1000.0 * (double)frame_samples) / (double)sample_rate;
    int pre_frames = (int)llround((double)preroll_ms / frame_ms);
    if (pre_frames < 1) pre_frames = 1;

    size_t min_samples = (size_t)llround(((double)min_utterance_ms / 1000.0) * (double)sample_rate);
    size_t min_bytes = min_samples * 2u;
    size_t fbytes = (size_t)frame_samples * 2u;
    if (min_bytes < fbytes) min_bytes = fbytes;

    int max_frames = (int)llround((double)max_utterance_ms / frame_ms);
    if (max_frames < 10) max_frames = 10;

    seg->sample_rate = sample_rate;
    seg->frame_samples = frame_samples;
    seg->frame_bytes = fbytes;
    seg->preroll_frames = pre_frames;
    seg->min_bytes = min_bytes;
    seg->max_frames = max_frames;

    seg->preroll_buf = (uint8_t *)calloc((size_t)pre_frames, fbytes);
    if (!seg->preroll_buf) return -1;
    return 0;
}

void kag_segmenter_reset(kag_segmenter_t *seg) {
    if (!seg) return;
    seg->preroll_head = 0;
    seg->preroll_count = 0;
    seg->utt_len = 0;
    seg->utt_frames = 0;
    seg->capturing = false;
    kag_vad_reset_state(&seg->vad);
}

void kag_segmenter_free(kag_segmenter_t *seg) {
    if (!seg) return;
    free(seg->preroll_buf);
    free(seg->utt_buf);
    memset(seg, 0, sizeof(*seg));
}

static int seg_append_bytes(kag_segmenter_t *seg, const void *data, size_t n) {
    if (seg->utt_len + n > seg->utt_cap) {
        size_t ncap = seg->utt_cap ? seg->utt_cap * 2u : (seg->frame_bytes * 32u);
        while (ncap < seg->utt_len + n) ncap *= 2u;
        uint8_t *nb = (uint8_t *)realloc(seg->utt_buf, ncap);
        if (!nb) return -1;
        seg->utt_buf = nb;
        seg->utt_cap = ncap;
    }
    memcpy(seg->utt_buf + seg->utt_len, data, n);
    seg->utt_len += n;
    return 0;
}

int kag_segmenter_process(kag_segmenter_t *seg, const int16_t *samples,
                          size_t n_samples, bool play_active,
                          kag_seg_result_t *out) {
    if (!seg || !samples || !out) return -1;
    memset(out, 0, sizeof(*out));
    out->preroll_frames = seg->preroll_frames;

    size_t nbytes = n_samples * 2u;
    kag_vad_result_t v = kag_vad_process(&seg->vad, samples, n_samples, play_active);
    out->vad = v;

    if (!seg->capturing) {
        if (v.started) {
            seg->capturing = true;
            seg->utt_len = 0;
            seg->utt_frames = 0;
            /* Flush pre-roll ring oldest -> newest. */
            int start = (seg->preroll_count == seg->preroll_frames)
                        ? seg->preroll_head : 0;
            for (int i = 0; i < seg->preroll_count; i++) {
                int slot = (start + i) % seg->preroll_frames;
                if (seg_append_bytes(seg, seg->preroll_buf + (size_t)slot * seg->frame_bytes,
                                     seg->frame_bytes) != 0) {
                    return -1;
                }
                seg->utt_frames++;
            }
            seg->preroll_head = 0;
            seg->preroll_count = 0;
            if (seg_append_bytes(seg, samples, nbytes) != 0) return -1;
            seg->utt_frames++;
        } else if (nbytes == seg->frame_bytes) {
            memcpy(seg->preroll_buf + (size_t)seg->preroll_head * seg->frame_bytes,
                   samples, seg->frame_bytes);
            seg->preroll_head = (seg->preroll_head + 1) % seg->preroll_frames;
            if (seg->preroll_count < seg->preroll_frames) seg->preroll_count++;
        }
    } else {
        if (seg_append_bytes(seg, samples, nbytes) != 0) return -1;
        seg->utt_frames++;
        if (v.ended || seg->utt_frames >= seg->max_frames) {
            bool truncated = !v.ended;
            out->truncated = truncated;
            seg->capturing = false;
            if (truncated) kag_vad_reset_state(&seg->vad);
            if (seg->utt_len >= seg->min_bytes) {
                uint8_t *copy = (uint8_t *)malloc(seg->utt_len);
                if (!copy) return -1;
                memcpy(copy, seg->utt_buf, seg->utt_len);
                out->utterance = copy;
                out->utterance_len = seg->utt_len;
            }
            seg->utt_len = 0;
            seg->utt_frames = 0;
        }
    }

    out->capturing = seg->capturing;
    return 0;
}

/* ---------- WakeWordGate (15 s follow-up window) ---------- */

static bool is_word_alnum(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static bool is_light_sep(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == ',' || c == '.' || c == ':' || c == ';' ||
           c == '!' || c == '?' || c == '-';
}

void kag_wake_gate_init(kag_wake_gate_t *gate, const char *wake_word, double followup_seconds) {
    if (!gate) return;
    memset(gate, 0, sizeof(*gate));
    gate->followup_seconds = followup_seconds < 0.0 ? 15.0 : followup_seconds;
    gate->awake_until = 0.0;
    if (!wake_word) return;

    /* Trim wake_word. */
    while (*wake_word && isspace((unsigned char)*wake_word)) wake_word++;
    size_t len = strlen(wake_word);
    while (len > 0 && isspace((unsigned char)wake_word[len - 1])) len--;
    if (len >= sizeof(gate->wake_word)) len = sizeof(gate->wake_word) - 1;
    memcpy(gate->wake_word, wake_word, len);
    gate->wake_word[len] = '\0';

    /* Extract lowercase alphanumeric tokens. */
    const char *p = gate->wake_word;
    while (*p && gate->token_count < 16) {
        while (*p && !is_word_alnum((unsigned char)*p)) p++;
        if (!*p) break;
        size_t ti = 0;
        while (*p && is_word_alnum((unsigned char)*p)) {
            if (ti + 1 < sizeof(gate->tokens[0])) {
                gate->tokens[gate->token_count][ti++] = (char)tolower((unsigned char)*p);
            }
            p++;
        }
        gate->tokens[gate->token_count][ti] = '\0';
        if (ti > 0) gate->token_count++;
    }
}

bool kag_wake_gate_is_awake(const kag_wake_gate_t *gate, double now_s) {
    if (!gate || gate->token_count == 0) return true;
    double t = (now_s < 0.0) ? monotonic_seconds() : now_s;
    return t < gate->awake_until;
}

void kag_wake_gate_touch(kag_wake_gate_t *gate, double now_s) {
    if (!gate || gate->token_count == 0) return;
    double t = (now_s < 0.0) ? monotonic_seconds() : now_s;
    gate->awake_until = t + gate->followup_seconds;
}

void kag_wake_gate_reset(kag_wake_gate_t *gate) {
    if (!gate) return;
    gate->awake_until = 0.0;
}

static bool match_wake_tokens(const kag_wake_gate_t *gate, const char *raw, size_t *end_pos_out) {
    size_t rlen = strlen(raw);
    for (size_t start = 0; start < rlen; start++) {
        /* Word boundary before first token. */
        if (start > 0 && is_word_alnum((unsigned char)raw[start - 1])) continue;
        size_t pos = start;
        bool ok = true;
        for (int ti = 0; ti < gate->token_count; ti++) {
            if (ti > 0) {
                size_t sep_start = pos;
                while (pos < rlen && is_light_sep((unsigned char)raw[pos])) pos++;
                if (pos == sep_start) {
                    ok = false;
                    break;
                }
            }
            const char *tok = gate->tokens[ti];
            size_t tlen = strlen(tok);
            if (pos + tlen > rlen) {
                ok = false;
                break;
            }
            for (size_t k = 0; k < tlen; k++) {
                if (tolower((unsigned char)raw[pos + k]) != (unsigned char)tok[k]) {
                    ok = false;
                    break;
                }
            }
            if (!ok) break;
            pos += tlen;
        }
        if (ok) {
            /* Word boundary after last token. */
            if (pos < rlen && is_word_alnum((unsigned char)raw[pos])) continue;
            *end_pos_out = pos;
            return true;
        }
    }
    return false;
}

static void copy_trimmed(const char *src, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (*src && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) len--;
    if (len >= dst_cap) len = dst_cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

kag_wake_result_t kag_wake_gate_check(kag_wake_gate_t *gate, const char *text, double now_s) {
    kag_wake_result_t res;
    memset(&res, 0, sizeof(res));
    if (!gate) return res;

    char raw[512];
    copy_trimmed(text ? text : "", raw, sizeof(raw));
    double t = (now_s < 0.0) ? monotonic_seconds() : now_s;

    if (gate->token_count == 0) {
        res.matched = (raw[0] != '\0');
        copy_trimmed(raw, res.text, sizeof(res.text));
        return res;
    }
    if (raw[0] == '\0') {
        res.in_followup = (t < gate->awake_until);
        return res;
    }

    size_t match_end = 0;
    if (match_wake_tokens(gate, raw, &match_end)) {
        gate->awake_until = t + gate->followup_seconds;
        const char *rem = raw + match_end;
        while (*rem && is_light_sep((unsigned char)*rem)) rem++;
        copy_trimmed(rem, res.text, sizeof(res.text));
        res.matched = true;
        res.wake_hit = true;
        res.in_followup = false;
        res.activated_only = (res.text[0] == '\0');
        return res;
    }

    if (t < gate->awake_until) {
        gate->awake_until = t + gate->followup_seconds;
        res.matched = true;
        res.wake_hit = false;
        res.in_followup = true;
        res.activated_only = false;
        copy_trimmed(raw, res.text, sizeof(res.text));
        return res;
    }

    return res;
}

/* ---------- WAV 16-bit PCM Reader / Writer ---------- */

int kag_wav_build_pcm16(const int16_t *samples, size_t n_samples,
                        uint32_t sample_rate, uint16_t channels,
                        uint8_t **out_wav, size_t *out_len) {
    if ((!samples && n_samples > 0) || sample_rate == 0 || channels == 0 ||
        !out_wav || !out_len) {
        return -1;
    }
    *out_wav = NULL;
    *out_len = 0;

    /* P2-17: Checked block_align/byte_rate arithmetic and multi-channel frame alignment. */
    if ((uint32_t)channels > UINT16_MAX / 2u) return -1;
    uint16_t block_align = (uint16_t)(channels * 2u);
    if (sample_rate > UINT32_MAX / (uint32_t)block_align) return -1;
    uint32_t byte_rate = sample_rate * (uint32_t)block_align;
    if ((n_samples % (size_t)channels) != 0) return -1;
    if (n_samples > (UINT32_MAX - 44u) / 2u) return -1;

    uint32_t pcm_bytes = (uint32_t)(n_samples * 2u);
    uint32_t total = 44u + pcm_bytes;
    uint8_t *wav = (uint8_t *)malloc(total);
    if (!wav) return -1;

    memcpy(wav + 0,  "RIFF", 4);
    put_u32_le(wav + 4, 36u + pcm_bytes);
    memcpy(wav + 8,  "WAVE", 4);
    memcpy(wav + 12, "fmt ", 4);
    put_u32_le(wav + 16, 16u);
    put_u16_le(wav + 20, 1u); /* PCM */
    put_u16_le(wav + 22, channels);
    put_u32_le(wav + 24, sample_rate);
    put_u32_le(wav + 28, byte_rate);
    put_u16_le(wav + 32, block_align);
    put_u16_le(wav + 34, 16u); /* bits per sample */
    memcpy(wav + 36, "data", 4);
    put_u32_le(wav + 40, pcm_bytes);

    for (size_t i = 0; i < n_samples; i++) {
        put_u16_le(wav + 44u + i * 2u, (uint16_t)samples[i]);
    }

    *out_wav = wav;
    *out_len = total;
    return 0;
}

int kag_wav_parse_pcm16(const uint8_t *wav, size_t wav_len,
                        int16_t **out_samples, size_t *out_n_samples,
                        uint32_t *out_sample_rate, uint16_t *out_channels,
                        char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!wav || !out_samples || !out_n_samples) {
        set_dsp_err(err, err_cap, "NULL WAV argument");
        return -1;
    }
    *out_samples = NULL;
    *out_n_samples = 0;
    if (out_sample_rate) *out_sample_rate = 0;
    if (out_channels) *out_channels = 0;

    if (wav_len < 44 || memcmp(wav, "RIFF", 4) != 0 || memcmp(wav + 8, "WAVE", 4) != 0) {
        set_dsp_err(err, err_cap, "invalid RIFF/WAVE header");
        return -1;
    }

    bool got_fmt = false;
    bool got_data = false;
    uint16_t audio_fmt = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint32_t byte_rate = 0;
    uint16_t block_align = 0;
    uint16_t bits = 0;
    const uint8_t *data_ptr = NULL;
    size_t data_len = 0;

    size_t pos = 12;
    while (pos + 8 <= wav_len) {
        const uint8_t *cid = wav + pos;
        uint32_t csize = get_u32_le(wav + pos + 4);
        pos += 8;
        if ((size_t)csize > wav_len - pos) {
            set_dsp_err(err, err_cap, "truncated WAV chunk");
            return -1;
        }
        if (memcmp(cid, "fmt ", 4) == 0) {
            if (csize < 16) {
                set_dsp_err(err, err_cap, "WAV fmt chunk too small");
                return -1;
            }
            audio_fmt = get_u16_le(wav + pos + 0);
            channels = get_u16_le(wav + pos + 2);
            sample_rate = get_u32_le(wav + pos + 4);
            byte_rate = get_u32_le(wav + pos + 8);
            block_align = get_u16_le(wav + pos + 12);
            bits = get_u16_le(wav + pos + 14);
            got_fmt = true;
        } else if (memcmp(cid, "data", 4) == 0) {
            data_ptr = wav + pos;
            data_len = (size_t)csize;
            got_data = true;
        }
        pos += (size_t)csize;
        if ((csize & 1u) != 0 && pos < wav_len) pos++; /* RIFF word alignment pad */
    }

    if (!got_fmt || !got_data) {
        set_dsp_err(err, err_cap, "WAV missing fmt or data chunk");
        return -1;
    }
    if (audio_fmt != 1 || bits != 16 || channels == 0 || sample_rate == 0) {
        set_dsp_err(err, err_cap,
                    "unsupported WAV format (fmt=%u bits=%u ch=%u rate=%u)",
                    audio_fmt, bits, channels, sample_rate);
        return -1;
    }
    /* P2-17: Validate block_align, byte_rate, and whole-frame data alignment. */
    if ((uint32_t)channels > UINT16_MAX / 2u ||
        block_align != (uint16_t)(channels * 2u) ||
        sample_rate > UINT32_MAX / (uint32_t)block_align ||
        byte_rate != sample_rate * (uint32_t)block_align) {
        set_dsp_err(err, err_cap,
                    "inconsistent WAV fmt fields (ch=%u rate=%u align=%u byterate=%u)",
                    channels, sample_rate, block_align, byte_rate);
        return -1;
    }
    if ((data_len % (size_t)block_align) != 0) {
        set_dsp_err(err, err_cap, "unaligned 16-bit PCM WAV data (%zu not divisible by %u)",
                    data_len, (unsigned int)block_align);
        return -1;
    }

    size_t n_samples = data_len / 2u;
    int16_t *samples = (int16_t *)malloc((n_samples > 0 ? n_samples : 1) * sizeof(int16_t));
    if (!samples) {
        set_dsp_err(err, err_cap, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < n_samples; i++) {
        samples[i] = (int16_t)get_u16_le(data_ptr + i * 2u);
    }

    *out_samples = samples;
    *out_n_samples = n_samples;
    if (out_sample_rate) *out_sample_rate = sample_rate;
    if (out_channels) *out_channels = channels;
    return 0;
}

bool kag_is_valid_wav(const uint8_t *data, size_t len) {
    return data && len >= 44 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WAVE", 4) == 0;
}

int kag_make_silent_wav(int duration_ms, uint32_t sample_rate,
                        uint8_t **out_wav, size_t *out_len) {
    if (duration_ms <= 0) duration_ms = 600;
    if (sample_rate == 0) sample_rate = 44100;
    size_t n_samples = (size_t)(((uint64_t)sample_rate * (uint64_t)duration_ms) / 1000u);
    if (n_samples == 0) n_samples = 1;
    int16_t *zeros = (int16_t *)calloc(n_samples, sizeof(int16_t));
    if (!zeros) return -1;
    int rc = kag_wav_build_pcm16(zeros, n_samples, sample_rate, 1, out_wav, out_len);
    free(zeros);
    return rc;
}

/* ---------- Safe Streaming TTS (espeak-ng -- <text> | ffmpeg) (M-28) ---------- */

static bool find_in_path(const char *bin, char *out_path, size_t cap) {
    if (!bin || !bin[0]) return false;
    if (strchr(bin, '/')) {
        if (access(bin, X_OK) == 0) {
            snprintf(out_path, cap, "%s", bin);
            return true;
        }
        return false;
    }
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/usr/bin:/bin";
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        char cand[512];
        int n;
        if (dlen == 0) {
            n = snprintf(cand, sizeof(cand), "./%s", bin);
        } else {
            n = snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, bin);
        }
        if (n > 0 && (size_t)n < sizeof(cand) && access(cand, X_OK) == 0) {
            struct stat st;
            if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
                snprintf(out_path, cap, "%s", cand);
                return true;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static pid_t waitpid_eintr_dsp(pid_t pid, int *status, int options) {
    pid_t w;
    do {
        w = waitpid(pid, status, options);
    } while (w < 0 && errno == EINTR);
    return w;
}

static void reap_child_clean(pid_t pid) {
    if (pid <= 0) return;
    int status = 0;
    pid_t w = waitpid_eintr_dsp(pid, &status, WNOHANG);
    if (w == pid || (w < 0 && errno == ECHILD)) return;
    (void)kill(pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
        w = waitpid_eintr_dsp(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) return;
        struct timespec req = { 0, 10000000L }; /* 10 ms */
        nanosleep(&req, NULL);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid_eintr_dsp(pid, &status, 0);
}

static int make_cloexec_pipe_dsp(int pfd[2]) {
    if (pipe(pfd) != 0) return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

int kag_tts_stream_open(kag_tts_stream_t *ts, const char *text,
                        int sample_rate, int frame_samples,
                        char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!ts || !text || !text[0]) {
        set_dsp_err(err, err_cap, "empty TTS text");
        return -1;
    }
    memset(ts, 0, sizeof(*ts));
    ts->p1 = -1;
    ts->p2 = -1;
    ts->out_fd = -1;
    ts->sample_rate = sample_rate > 0 ? sample_rate : KAG_VOICE_SAMPLE_RATE;
    ts->frame_samples = frame_samples > 0 ? frame_samples : KAG_VOICE_FRAME_SAMPLES;

    char espeak_bin[512];
    char ffmpeg_bin[512];
    if (!find_in_path("espeak-ng", espeak_bin, sizeof(espeak_bin)) &&
        !find_in_path("espeak", espeak_bin, sizeof(espeak_bin))) {
        set_dsp_err(err, err_cap, "espeak-ng/espeak not found in PATH");
        return -1;
    }
    if (!find_in_path("ffmpeg", ffmpeg_bin, sizeof(ffmpeg_bin))) {
        set_dsp_err(err, err_cap, "ffmpeg not found in PATH");
        return -1;
    }

    int p1_to_p2[2] = { -1, -1 };
    int p2_to_parent[2] = { -1, -1 };
    if (make_cloexec_pipe_dsp(p1_to_p2) != 0) {
        set_dsp_err(err, err_cap, "pipe(p1) failed: %s", strerror(errno));
        return -1;
    }
    if (make_cloexec_pipe_dsp(p2_to_parent) != 0) {
        close(p1_to_p2[0]);
        close(p1_to_p2[1]);
        set_dsp_err(err, err_cap, "pipe(p2) failed: %s", strerror(errno));
        return -1;
    }

    pid_t p1 = fork();
    if (p1 < 0) {
        close(p1_to_p2[0]); close(p1_to_p2[1]);
        close(p2_to_parent[0]); close(p2_to_parent[1]);
        set_dsp_err(err, err_cap, "fork(espeak-ng) failed: %s", strerror(errno));
        return -1;
    }
    if (p1 == 0) {
        close(p1_to_p2[0]);
        close(p2_to_parent[0]);
        close(p2_to_parent[1]);
        dup2(p1_to_p2[1], STDOUT_FILENO);
        close(p1_to_p2[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        /* M-28: mandatory "--" flag guard before text argument! */
        char *const argv1[] = {
            espeak_bin, (char *)"--stdout", (char *)"--", (char *)text, NULL
        };
        execv(espeak_bin, argv1);
        _exit(127);
    }

    /* Parent no longer needs write end of p1_to_p2. */
    close(p1_to_p2[1]);
    p1_to_p2[1] = -1;

    char rate_str[16];
    snprintf(rate_str, sizeof(rate_str), "%d", ts->sample_rate);

    pid_t p2 = fork();
    if (p2 < 0) {
        /* Zero p1 leak on ffmpeg spawn failure! */
        close(p1_to_p2[0]);
        close(p2_to_parent[0]);
        close(p2_to_parent[1]);
        (void)kill(p1, SIGKILL);
        (void)waitpid_eintr_dsp(p1, NULL, 0);
        set_dsp_err(err, err_cap, "fork(ffmpeg) failed: %s", strerror(errno));
        return -1;
    }
    if (p2 == 0) {
        close(p2_to_parent[0]);
        dup2(p1_to_p2[0], STDIN_FILENO);
        close(p1_to_p2[0]);
        dup2(p2_to_parent[1], STDOUT_FILENO);
        close(p2_to_parent[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *const argv2[] = {
            ffmpeg_bin, (char *)"-loglevel", (char *)"error",
            (char *)"-i", (char *)"pipe:0",
            (char *)"-f", (char *)"s16le",
            (char *)"-ac", (char *)"1",
            (char *)"-ar", rate_str,
            (char *)"pipe:1", NULL
        };
        execv(ffmpeg_bin, argv2);
        _exit(127);
    }

    close(p1_to_p2[0]);
    close(p2_to_parent[1]);

    ts->p1 = p1;
    ts->p2 = p2;
    ts->out_fd = p2_to_parent[0];
    ts->open = true;
    return 0;
}

ssize_t kag_tts_stream_read_frame_ex(kag_tts_stream_t *ts,
                                     int16_t *out_samples, size_t max_samples,
                                     int timeout_ms,
                                     kag_cancel_fn cancel_fn, void *cancel_ctx) {
    if (!ts || !ts->open || ts->out_fd < 0 || !out_samples) return -1;
    size_t want_samples = (size_t)ts->frame_samples;
    if (max_samples < want_samples) return -1;
    size_t want_bytes = want_samples * 2u;

    int eff_timeout_ms = (timeout_ms > 0) ? timeout_ms : 15000;
    double deadline = monotonic_seconds() + (double)eff_timeout_ms / 1000.0;

    uint8_t *dst = (uint8_t *)out_samples;
    size_t got = 0;
    while (got < want_bytes) {
        if (cancel_fn && cancel_fn(cancel_ctx)) {
            return -1;
        }
        double rem_s = deadline - monotonic_seconds();
        if (rem_s <= 0.0) {
            return -1;
        }
        int slice_ms = (int)(rem_s * 1000.0);
        if (slice_ms < 1) slice_ms = 1;
        if (slice_ms > 50) slice_ms = 50;

        struct pollfd pf;
        pf.fd = ts->out_fd;
        pf.events = POLLIN;
        pf.revents = 0;
        int pr = poll(&pf, 1, slice_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;

        ssize_t r = read(ts->out_fd, dst + got, want_bytes - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) break;
        got += (size_t)r;
    }

    if (got == 0) return 0; /* clean EOF */
    if (got < want_bytes) {
        memset(dst + got, 0, want_bytes - got);
    }
    return (ssize_t)want_samples;
}

ssize_t kag_tts_stream_read_frame(kag_tts_stream_t *ts,
                                  int16_t *out_samples, size_t max_samples) {
    return kag_tts_stream_read_frame_ex(ts, out_samples, max_samples, 15000, NULL, NULL);
}

void kag_tts_stream_close(kag_tts_stream_t *ts) {
    if (!ts) return;
    if (ts->out_fd >= 0) {
        close(ts->out_fd);
        ts->out_fd = -1;
    }
    if (ts->p2 > 0) {
        reap_child_clean(ts->p2);
        ts->p2 = -1;
    }
    if (ts->p1 > 0) {
        reap_child_clean(ts->p1);
        ts->p1 = -1;
    }
    ts->open = false;
}
