/*
 * kag_media.h — VCSD 12-byte display frame codec (M-6), libjpeg RGB24 <-> baseline
 * 4:2:0 JPEG encoder/decoder, embedded KAG_MINIMAL_JPEG fallback, ffmpeg subprocess
 * VCAF/JPEG packer with exact L-5 GIF delay accumulation, and RGB24/JPEG frame-diff.
 */
#ifndef KAG_MEDIA_H
#define KAG_MEDIA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KAG_VCSD_HDR_SIZE            12u
#define KAG_VCSD_VERSION             1u
#define KAG_VCSD_FLAG_PIP            0x01u
#define KAG_VCSD_FLAG_DISMISS_TOUCH  0x02u
#define KAG_VCSD_MAX_JPEG_BYTES      262144u

#define KAG_VCAF_HDR_SIZE            12u
#define KAG_VCAF_ENTRY_SIZE          12u

/* Minimal valid 16x16 baseline 4:2:0 JPEG fallback (286 bytes). */
extern const uint8_t KAG_MINIMAL_JPEG[];
extern const size_t  KAG_MINIMAL_JPEG_LEN;

/* ---------- VCSD 12-byte LE Codec (M-6) ---------- */

typedef struct {
    uint8_t        version;
    uint8_t        flags;
    bool           pip;
    bool           dismiss_on_touch;
    uint16_t       seq;
    uint32_t       jpeg_len;
    const uint8_t *jpeg; /* points into input buffer */
} kag_vcsd_frame_t;

int kag_vcsd_pack(const uint8_t *jpeg, size_t jpeg_len,
                  bool pip, bool dismiss_on_touch, uint16_t seq,
                  uint8_t **out_buf, size_t *out_len);

/* Exact M-6 validation: rejects len < 12, bad magic/version, jpeg_len == 0,
 * and jpeg_len != len - 12 (truncated OR trailing bytes). */
int kag_vcsd_unpack(const uint8_t *buf, size_t len,
                    kag_vcsd_frame_t *out, char *err, size_t err_cap);

/* ---------- libjpeg Baseline 4:2:0 Encode / Decode ---------- */

int kag_jpeg_encode_rgb24(const uint8_t *rgb, int width, int height, int quality,
                          uint8_t **out, size_t *out_len);

int kag_jpeg_decode_rgb24(const uint8_t *jpeg, size_t jpeg_len,
                          uint8_t **out_rgb, int *out_w, int *out_h);

/* Aspect-preserving fixed-point bilinear letterbox resize of RGB24 src (sw x sh)
 * into RGB24 dst (tw x th) over #10141E backdrop (no upscaling above 1:1). */
void kag_fit_rgb24_letterbox(const uint8_t *src, int sw, int sh,
                             uint8_t *dst, int tw, int th);

bool kag_is_valid_jpeg(const uint8_t *data, size_t len);

/* Synthetic JPEG / VCAF generators (for tests & face-bench). */
int kag_make_synthetic_jpeg(int width, int height, int frame_idx, int quality,
                            uint8_t **out, size_t *out_len);

int kag_make_synthetic_vcaf(int num_frames, int width, int height,
                            int delay_ms, int quality,
                            uint8_t **out, size_t *out_len);

/* ---------- VCAF Container & Media Packer (L-5) ---------- */

typedef struct {
    uint32_t offset;
    uint32_t jpeg_len;
    uint16_t delay_ms;
} kag_vcaf_entry_t;

/* Pack an array of JPEG frames + per-frame delays into a VCAF binary container. */
int kag_vcaf_build(uint16_t width, uint16_t height,
                   const uint8_t *const *jpegs, const size_t *jpeg_lens,
                   const uint16_t *delays_ms, size_t n_frames,
                   uint8_t **out_buf, size_t *out_len);

/* Parse GIF87a/GIF89a frame delays (in ms, >= 30 ms, default 90 ms) directly
 * from raw GIF bytes. Caller frees *out_delays_ms. Returns 0 on success. */
int kag_gif_read_delays(const uint8_t *gif, size_t gif_len,
                        uint16_t **out_delays_ms, size_t *out_count,
                        int *out_w, int *out_h);

/* Convert any local file or http(s) URL (PNG, JPEG, GIF, WebP, MP4, WebM, etc.)
 * into a single baseline JPEG (1 frame) or VCAF container (>1 frames) using
 * clean fork/execvp ffmpeg + libjpeg with exact L-5 GIF frame delay accumulation. */
int kag_pack_media_to_vcaf(const char *source, int max_w, int max_h,
                           int max_frames, int target_fps, int quality,
                           uint8_t **out_buf, size_t *out_len,
                           char *err, size_t err_cap);

/* ---------- Frame-Diff Scorer (face-desk --watch) ---------- */

/* Compute normalized visual change score in [0.0, 1.0] between two same-size
 * RGB24 frames using a downsampled 64x36 luma grid. */
double kag_frame_diff_score(const uint8_t *rgb_a, const uint8_t *rgb_b,
                            int width, int height);

/* Decode two JPEGs and compute frame-diff score in [0.0, 1.0] (supports
 * differing dimensions and falls back to scan-byte scoring if decode fails). */
double kag_jpeg_diff_score(const uint8_t *jpeg_a, size_t len_a,
                           const uint8_t *jpeg_b, size_t len_b);

#ifdef __cplusplus
}
#endif

#endif /* KAG_MEDIA_H */
