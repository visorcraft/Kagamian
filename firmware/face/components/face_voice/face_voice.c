/*
 * face_voice: portable C99 full-duplex voice framing, jitter buffer,
 * resamplers, reference FIFO, and RMS lip-sync level estimator.
 */
#include "face_voice.h"

#include <math.h>
#include <string.h>

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int face_voice_hdr_pack(uint8_t out[FACE_VOICE_HDR_SIZE], const face_voice_hdr_t *h)
{
    if (out == NULL || h == NULL) {
        return -1;
    }
    out[0] = 'V';
    out[1] = 'A';
    out[2] = h->version ? h->version : 1u;
    out[3] = h->flags;
    put_le16(out + 4, h->gen);
    put_le16(out + 6, h->seq);
    put_le32(out + 8, h->ts_ms);
    return 0;
}

int face_voice_hdr_unpack(const uint8_t *buf, size_t len, face_voice_hdr_t *out)
{
    if (buf == NULL || out == NULL || len < FACE_VOICE_HDR_SIZE) {
        return -1;
    }
    if (buf[0] != 'V' || buf[1] != 'A' || buf[2] != 1u) {
        return -1;
    }
    out->version = buf[2];
    out->flags = buf[3];
    out->gen = get_le16(buf + 4);
    out->seq = get_le16(buf + 6);
    out->ts_ms = get_le32(buf + 8);
    return 0;
}

void face_voice_jitter_init(face_voice_jitter_t *jb, uint16_t initial_gen)
{
    if (jb == NULL) return;
    memset(jb, 0, sizeof(*jb));
    jb->active_gen = initial_gen;
    jb->prebuf_frames = 2u;
}

int face_voice_jitter_push(face_voice_jitter_t *jb, uint16_t gen,
                           const int16_t *pcm, size_t sample_count)
{
    if (jb == NULL || pcm == NULL || sample_count == 0) {
        return -1;
    }
    if (gen != jb->active_gen) {
        const uint32_t frames = (uint32_t)(sample_count / FACE_VOICE_FRAME_SAMPLES);
        jb->stale_dropped += (frames > 0) ? frames : 1u;
        return -1;
    }
    if ((sample_count % FACE_VOICE_FRAME_SAMPLES) != 0 ||
        sample_count > (FACE_VOICE_FRAME_SAMPLES * 4u)) {
        return -1;
    }
    const size_t n_frames = sample_count / FACE_VOICE_FRAME_SAMPLES;
    for (size_t f = 0; f < n_frames; f++) {
        if (jb->count >= FACE_VOICE_JITTER_SLOTS) {
            /* Drop oldest frame to keep latency bounded. */
            jb->head = (jb->head + 1u) % FACE_VOICE_JITTER_SLOTS;
            jb->count--;
            jb->overruns++;
        }
        memcpy(jb->slots[jb->tail], pcm + f * FACE_VOICE_FRAME_SAMPLES,
               FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
        jb->tail = (jb->tail + 1u) % FACE_VOICE_JITTER_SLOTS;
        jb->count++;
        jb->rx_frames++;
    }
    return (int)n_frames;
}

int face_voice_jitter_pop(face_voice_jitter_t *jb,
                          int16_t out[FACE_VOICE_FRAME_SAMPLES],
                          bool *play_active_out)
{
    if (jb == NULL || out == NULL) {
        if (play_active_out) *play_active_out = false;
        return 0;
    }
    if (!jb->primed) {
        if (jb->count >= jb->prebuf_frames) {
            jb->primed = true;
        } else {
            memset(out, 0, FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
            if (jb->play_tail_frames > 0) {
                jb->play_tail_frames--;
                if (play_active_out) *play_active_out = true;
            } else {
                if (play_active_out) *play_active_out = false;
            }
            return 0;
        }
    }

    if (jb->count == 0) {
        /* Underrun: gently ramp last_sample -> 0 over 32 samples to avoid click. */
        memset(out, 0, FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
        if (jb->last_sample != 0) {
            for (int i = 0; i < 32; i++) {
                out[i] = (int16_t)((int32_t)jb->last_sample * (31 - i) / 32);
            }
            jb->last_sample = 0;
        }
        jb->primed = false;
        jb->underruns++;
        if (jb->play_tail_frames > 0) {
            jb->play_tail_frames--;
            if (play_active_out) *play_active_out = true;
        } else {
            if (play_active_out) *play_active_out = false;
        }
        return 0;
    }

    memcpy(out, jb->slots[jb->head], FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
    jb->head = (jb->head + 1u) % FACE_VOICE_JITTER_SLOTS;
    jb->count--;
    jb->tx_frames++;
    jb->last_sample = out[FACE_VOICE_FRAME_SAMPLES - 1];
    jb->play_tail_frames = FACE_VOICE_PLAY_TAIL;
    if (play_active_out) *play_active_out = true;
    return 1;
}

uint32_t face_voice_jitter_barge_in(face_voice_jitter_t *jb, uint16_t new_gen)
{
    if (jb == NULL) return 0;
    const uint32_t flushed = jb->count;
    jb->active_gen = new_gen;
    jb->head = 0;
    jb->tail = 0;
    jb->count = 0;
    jb->primed = false;
    jb->last_sample = 0;
    if (jb->play_tail_frames > 2u) {
        jb->play_tail_frames = 2u;
    }
    return flushed;
}

void face_voice_up_init(face_voice_up_t *up)
{
    if (up == NULL) return;
    up->prev_sample = 0;
    up->phase = 0.0;
    up->has_prev = false;
}

size_t face_voice_up_process(face_voice_up_t *up,
                             const int16_t *in, size_t in_n,
                             int16_t *out, size_t out_cap)
{
    if (up == NULL || in == NULL || out == NULL || in_n == 0 || out_cap == 0) {
        return 0;
    }
    const double step = (double)FACE_VOICE_SAMPLE_RATE / (double)FACE_VOICE_HW_RATE;
    size_t produced = 0;
    double pos = up->phase;

    while (produced < out_cap) {
        const long idx = (long)floor(pos);
        if (idx >= (long)in_n - 1) {
            break;
        }
        const float frac = (float)(pos - (double)idx);
        int16_t s0, s1;
        if (idx < 0) {
            s0 = up->has_prev ? up->prev_sample : in[0];
            s1 = in[0];
        } else {
            s0 = in[idx];
            s1 = in[idx + 1];
        }
        int32_t v = (int32_t)lrintf((float)s0 + ((float)s1 - (float)s0) * frac);
        if (v > 32767) v = 32767;
        else if (v < -32768) v = -32768;
        out[produced++] = (int16_t)v;
        pos += step;
    }

    up->phase = pos - (double)in_n;
    up->prev_sample = in[in_n - 1];
    up->has_prev = true;
    return produced;
}

void face_voice_down_init(face_voice_down_t *dn)
{
    if (dn == NULL) return;
    memset(dn, 0, sizeof(*dn));
}

size_t face_voice_down_push(face_voice_down_t *dn,
                            const int16_t *in44k, size_t in_n,
                            int16_t *out16k, size_t out_cap)
{
    if (dn == NULL || in44k == NULL || out16k == NULL || in_n == 0 || out_cap == 0) {
        return 0;
    }
    /* Ratio of 44100 Hz input samples per 16000 Hz output sample (~2.75625). */
    const double ratio = (double)FACE_VOICE_HW_RATE / (double)FACE_VOICE_SAMPLE_RATE;
    size_t written = 0;

    for (size_t i = 0; i < in_n; i++) {
        dn->acc += (double)in44k[i];
        dn->acc_n++;
        dn->pos += 1.0;
        if (dn->pos >= ratio) {
            dn->pos -= ratio;
            const double avg = (dn->acc_n > 0) ? (dn->acc / (double)dn->acc_n) : 0.0;
            dn->acc = 0.0;
            dn->acc_n = 0;
            int32_t v = (int32_t)lrint(avg);
            if (v > 32767) v = 32767;
            else if (v < -32768) v = -32768;
            dn->frame_buf[dn->frame_len++] = (int16_t)v;
            if (dn->frame_len >= FACE_VOICE_FRAME_SAMPLES) {
                if (written + FACE_VOICE_FRAME_SAMPLES <= out_cap) {
                    memcpy(out16k + written, dn->frame_buf,
                           FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
                    written += FACE_VOICE_FRAME_SAMPLES;
                }
                dn->frame_len = 0;
            }
        }
    }
    return written;
}

void face_voice_ref_init(face_voice_ref_ring_t *r)
{
    if (r == NULL) return;
    memset(r, 0, sizeof(*r));
}

void face_voice_ref_push(face_voice_ref_ring_t *r, const int16_t pcm[FACE_VOICE_FRAME_SAMPLES])
{
    if (r == NULL || pcm == NULL) return;
    if (r->count >= FACE_VOICE_REF_SLOTS) {
        r->head = (r->head + 1u) % FACE_VOICE_REF_SLOTS;
        r->count--;
    }
    memcpy(r->slots[r->tail], pcm, FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
    r->tail = (r->tail + 1u) % FACE_VOICE_REF_SLOTS;
    r->count++;
}

bool face_voice_ref_pop(face_voice_ref_ring_t *r, int16_t out[FACE_VOICE_FRAME_SAMPLES])
{
    if (r == NULL || out == NULL || r->count == 0) {
        return false;
    }
    memcpy(out, r->slots[r->head], FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
    r->head = (r->head + 1u) % FACE_VOICE_REF_SLOTS;
    r->count--;
    return true;
}

void face_voice_ref_clear(face_voice_ref_ring_t *r)
{
    if (r == NULL) return;
    r->head = 0;
    r->tail = 0;
    r->count = 0;
}

float face_voice_rms_level(const int16_t *pcm, size_t count)
{
    if (pcm == NULL || count == 0) {
        return 0.0f;
    }
    double sum_sq = 0.0;
    for (size_t i = 0; i < count; i++) {
        const double s = (double)pcm[i];
        sum_sq += s * s;
    }
    const float rms = (float)sqrt(sum_sq / (double)count);
    if (rms < 120.0f) return 0.0f;
    float lvl = rms / 9000.0f;
    if (lvl > 1.0f) lvl = 1.0f;
    return lvl;
}
