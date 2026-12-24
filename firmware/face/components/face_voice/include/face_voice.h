/*
 * face_voice: portable C99 framing, jitter buffer, continuous resamplers,
 * playback reference ring, and RMS lip-sync meter for full-duplex voice.
 *
 * Wire format (little-endian, 12-byte header):
 *   [0]    'V'
 *   [1]    'A'
 *   [2]    version (1)
 *   [3]    flags   (FACE_VOICE_FLAG_*)
 *   [4..5] gen     (uint16_t)
 *   [6..7] seq     (uint16_t)
 *   [8..11] ts_ms  (uint32_t)
 *
 * Uplink payload:   320 int16_t mic samples (20 ms @ 16 kHz)
 *                   [+ 320 int16_t ref samples if FACE_VOICE_FLAG_HAS_REF]
 * Downlink payload: N * 320 int16_t playback samples (N in 1..4)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_VOICE_SAMPLE_RATE    16000
#define FACE_VOICE_HW_RATE        44100
#define FACE_VOICE_FRAME_SAMPLES  320
#define FACE_VOICE_HDR_SIZE       12
#define FACE_VOICE_JITTER_SLOTS   32
#define FACE_VOICE_REF_SLOTS      16
#define FACE_VOICE_PLAY_TAIL      6   /* 120 ms tail for room echo AEC */

#define FACE_VOICE_FLAG_HAS_REF     0x01u
#define FACE_VOICE_FLAG_PLAY_ACTIVE 0x02u
#define FACE_VOICE_FLAG_BARGE_IN    0x04u
#define FACE_VOICE_FLAG_UPLINK      0x08u

typedef struct {
    uint8_t version;
    uint8_t flags;
    uint16_t gen;
    uint16_t seq;
    uint32_t ts_ms;
} face_voice_hdr_t;

int face_voice_hdr_pack(uint8_t out[FACE_VOICE_HDR_SIZE], const face_voice_hdr_t *h);
int face_voice_hdr_unpack(const uint8_t *buf, size_t len, face_voice_hdr_t *out);

typedef struct {
    int16_t slots[FACE_VOICE_JITTER_SLOTS][FACE_VOICE_FRAME_SAMPLES];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint16_t active_gen;
    uint32_t prebuf_frames;
    bool primed;
    uint32_t play_tail_frames;
    int16_t last_sample;
    uint32_t rx_frames;
    uint32_t tx_frames;
    uint32_t stale_dropped;
    uint32_t underruns;
    uint32_t overruns;
} face_voice_jitter_t;

void face_voice_jitter_init(face_voice_jitter_t *jb, uint16_t initial_gen);
int face_voice_jitter_push(face_voice_jitter_t *jb, uint16_t gen,
                           const int16_t *pcm, size_t sample_count);
int face_voice_jitter_pop(face_voice_jitter_t *jb,
                          int16_t out[FACE_VOICE_FRAME_SAMPLES],
                          bool *play_active_out);
uint32_t face_voice_jitter_barge_in(face_voice_jitter_t *jb, uint16_t new_gen);

/* Continuous 16000 -> 44100 Hz linear upsampler. */
typedef struct {
    int16_t prev_sample;
    double phase;
    bool has_prev;
} face_voice_up_t;

void face_voice_up_init(face_voice_up_t *up);
size_t face_voice_up_process(face_voice_up_t *up,
                             const int16_t *in, size_t in_n,
                             int16_t *out, size_t out_cap);

/* Continuous 44100 -> 16000 Hz boxcar-averaged linear downsampler
 * producing exact multiples of FACE_VOICE_FRAME_SAMPLES (when out_cap allows). */
typedef struct {
    double pos;
    double acc;
    int acc_n;
    int16_t frame_buf[FACE_VOICE_FRAME_SAMPLES];
    size_t frame_len;
} face_voice_down_t;

void face_voice_down_init(face_voice_down_t *dn);
size_t face_voice_down_push(face_voice_down_t *dn,
                            const int16_t *in44k, size_t in_n,
                            int16_t *out16k, size_t out_cap);

/* Playback reference FIFO for host-side AEC alignment. */
typedef struct {
    int16_t slots[FACE_VOICE_REF_SLOTS][FACE_VOICE_FRAME_SAMPLES];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} face_voice_ref_ring_t;

void face_voice_ref_init(face_voice_ref_ring_t *r);
void face_voice_ref_push(face_voice_ref_ring_t *r, const int16_t pcm[FACE_VOICE_FRAME_SAMPLES]);
bool face_voice_ref_pop(face_voice_ref_ring_t *r, int16_t out[FACE_VOICE_FRAME_SAMPLES]);
void face_voice_ref_clear(face_voice_ref_ring_t *r);

/* Normalized RMS level in 0..1 for lip-sync animation. */
float face_voice_rms_level(const int16_t *pcm, size_t count);

#ifdef __cplusplus
}
#endif
