/*
 * kag_dsp.h — VCVA binary voice packet codec (M-6), 128-tap NLMS AEC,
 * pre-emphasized adaptive VAD, 200 ms pre-roll UtteranceSegmenter,
 * WakeWordGate (15 s follow-up window), WAV PCM16 reader/writer,
 * and safe fork/execvp espeak-ng -- <text> | ffmpeg PCM16 streamer (M-28).
 */
#ifndef KAG_DSP_H
#define KAG_DSP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KAG_VOICE_SAMPLE_RATE      16000
#define KAG_VOICE_FRAME_SAMPLES    320
#define KAG_VOICE_FRAME_BYTES      640
#define KAG_VCVA_HDR_SIZE          12u
#define KAG_VCVA_VERSION           1u

#define KAG_VCVA_FLAG_HAS_REF      0x01u
#define KAG_VCVA_FLAG_PLAY_ACTIVE  0x02u
#define KAG_VCVA_FLAG_BARGE_IN     0x04u
#define KAG_VCVA_FLAG_UPLINK       0x08u

#define KAG_NLMS_MAX_TAPS          512

/* ---------- VCVA Binary Voice Codec (M-6) ---------- */

typedef struct {
    uint8_t        version;
    uint8_t        flags;
    uint16_t       gen;
    uint16_t       seq;
    uint32_t       ts_ms;
    bool           has_ref;
    bool           play_active;
    bool           barge_in;
    bool           uplink;
    const uint8_t *mic;
    size_t         mic_len;
    const uint8_t *ref;
    size_t         ref_len;
} kag_vcva_packet_t;

int kag_vcva_pack(const uint8_t *pcm, size_t pcm_len,
                  uint16_t gen, uint16_t seq, uint32_t ts_ms, uint8_t flags,
                  uint8_t **out_buf, size_t *out_len);

/* Exact M-6 validation: rejects len < 12, bad magic/version, truncated or
 * oversized HAS_REF frames (must be exact 1280 payload bytes), invalid uplink
 * frame sizes (must be 640 bytes), and non-frame-multiple downlink frames. */
int kag_vcva_unpack(const uint8_t *buf, size_t len,
                    kag_vcva_packet_t *out, char *err, size_t err_cap);

/* ---------- Mirrored Ring-Buffer Normalized LMS Echo Canceller ---------- */

typedef struct {
    int    taps;
    int    last_taps;
    int    pos;
    double mu;
    double eps;
    double x_energy;
    float  w[KAG_NLMS_MAX_TAPS];
    float  x[2 * KAG_NLMS_MAX_TAPS];
} kag_nlms_aec_t;

/* Pass 0 for defaults: taps=128, mu=0.35, eps=1e6.
 * Always use kag_nlms_aec_init() to change taps; mutating aec->taps in place
 * invalidates the mirrored ring layout (process() auto-resets if mismatched). */
void kag_nlms_aec_init(kag_nlms_aec_t *aec, int taps, double mu, double eps);
void kag_nlms_aec_reset(kag_nlms_aec_t *aec);
void kag_nlms_aec_process(kag_nlms_aec_t *aec,
                          const int16_t *mic, const int16_t *ref,
                          size_t n_samples, bool play_active,
                          int16_t *out);

/* ---------- Voice Activity Detector ---------- */

typedef struct {
    int    onset_frames;
    int    hangover_frames;
    double noise_floor;
    double prev_sample;
    int    speech_streak;
    int    silence_streak;
    bool   in_speech;
} kag_vad_t;

typedef struct {
    double rms;
    double threshold;
    bool   speech;
    bool   started;
    bool   ended;
} kag_vad_result_t;

/* Pass 0 for defaults: onset_frames=3, hangover_frames=18, floor_init=160.0. */
void kag_vad_init(kag_vad_t *vad, int onset_frames, int hangover_frames, double floor_init);
void kag_vad_reset_state(kag_vad_t *vad);
kag_vad_result_t kag_vad_process(kag_vad_t *vad, const int16_t *samples,
                                 size_t n_samples, bool play_active);

/* ---------- Utterance Segmenter (200 ms pre-roll) ---------- */

typedef struct {
    kag_vad_t vad;
    int       sample_rate;
    int       frame_samples;
    size_t    frame_bytes;
    int       preroll_frames;
    size_t    min_bytes;
    int       max_frames;
    uint8_t  *preroll_buf;   /* ring of preroll_frames * frame_bytes */
    int       preroll_head;
    int       preroll_count;
    uint8_t  *utt_buf;
    size_t    utt_len;
    size_t    utt_cap;
    int       utt_frames;
    bool      capturing;
} kag_segmenter_t;

typedef struct {
    kag_vad_result_t vad;
    bool             capturing;
    bool             truncated;
    uint8_t         *utterance;     /* malloc'd PCM16LE bytes when complete, caller frees */
    size_t           utterance_len;
    int              preroll_frames;
} kag_seg_result_t;

/* Pass 0 for defaults: 16000 Hz, 320 samples, 200 ms preroll, 240 ms min, 15000 ms max. */
int  kag_segmenter_init(kag_segmenter_t *seg, int sample_rate, int frame_samples,
                        int preroll_ms, int min_utterance_ms, int max_utterance_ms);
void kag_segmenter_reset(kag_segmenter_t *seg);
void kag_segmenter_free(kag_segmenter_t *seg);
int  kag_segmenter_process(kag_segmenter_t *seg, const int16_t *samples,
                           size_t n_samples, bool play_active,
                           kag_seg_result_t *out);

/* ---------- WakeWordGate (15 s follow-up window) ---------- */

typedef struct {
    char   wake_word[128];
    char   tokens[16][32];
    int    token_count;
    double followup_seconds;
    double awake_until;
} kag_wake_gate_t;

typedef struct {
    bool matched;
    bool wake_hit;
    bool in_followup;
    bool activated_only;
    char text[512];
} kag_wake_result_t;

/* Pass followup_seconds < 0 for default 15.0s; wake_word NULL/"" disables gating. */
void kag_wake_gate_init(kag_wake_gate_t *gate, const char *wake_word, double followup_seconds);
/* Pass now_s < 0.0 to read CLOCK_MONOTONIC automatically. */
bool kag_wake_gate_is_awake(const kag_wake_gate_t *gate, double now_s);
void kag_wake_gate_touch(kag_wake_gate_t *gate, double now_s);
void kag_wake_gate_reset(kag_wake_gate_t *gate);
kag_wake_result_t kag_wake_gate_check(kag_wake_gate_t *gate, const char *text, double now_s);

/* ---------- WAV 16-bit PCM Reader / Writer ---------- */

int  kag_wav_build_pcm16(const int16_t *samples, size_t n_samples,
                         uint32_t sample_rate, uint16_t channels,
                         uint8_t **out_wav, size_t *out_len);

int  kag_wav_parse_pcm16(const uint8_t *wav, size_t wav_len,
                         int16_t **out_samples, size_t *out_n_samples,
                         uint32_t *out_sample_rate, uint16_t *out_channels,
                         char *err, size_t err_cap);

bool kag_is_valid_wav(const uint8_t *data, size_t len);

/* Generate a silent mono 16-bit PCM WAV (used by face-bench). */
int  kag_make_silent_wav(int duration_ms, uint32_t sample_rate,
                         uint8_t **out_wav, size_t *out_len);

/* ---------- Safe Streaming TTS (espeak-ng -- <text> | ffmpeg) (M-28) ---------- */

typedef struct {
    pid_t p1;
    pid_t p2;
    int   out_fd;
    int   sample_rate;
    int   frame_samples;
    bool  open;
} kag_tts_stream_t;

/* Spawn espeak-ng --stdout -- <text> | ffmpeg -f s16le -ac 1 -ar <rate> pipe:1.
 * Enforces M-28 "--" flag guard, zero p1 leak on ffmpeg spawn failure, stderr -> /dev/null. */
int kag_tts_stream_open(kag_tts_stream_t *ts, const char *text,
                        int sample_rate, int frame_samples,
                        char *err, size_t err_cap);

/* Optional cancellation predicate checked between poll() slices (P2-02). */
typedef bool (*kag_cancel_fn)(void *ctx);

/* Read next PCM16 frame (zero-pads partial final frame).
 * Returns frame_samples (>0) on frame read, 0 on clean EOF, -1 on error/timeout/cancel. */
ssize_t kag_tts_stream_read_frame(kag_tts_stream_t *ts,
                                  int16_t *out_samples, size_t max_samples);

/* Timeout + cancellation-aware variant using short poll() slices (P2-02).
 * timeout_ms <= 0 defaults to 15000 ms. Returns frame_samples (>0), 0 on EOF,
 * or -1 on error, timeout, or cancel_fn(cancel_ctx) returning true. */
ssize_t kag_tts_stream_read_frame_ex(kag_tts_stream_t *ts,
                                     int16_t *out_samples, size_t max_samples,
                                     int timeout_ms,
                                     kag_cancel_fn cancel_fn, void *cancel_ctx);

/* Cleanly close pipe and reap both children (SIGTERM -> SIGKILL + waitpid). */
void kag_tts_stream_close(kag_tts_stream_t *ts);

#ifdef __cplusplus
}
#endif

#endif /* KAG_DSP_H */
