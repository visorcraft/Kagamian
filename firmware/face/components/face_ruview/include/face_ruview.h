/*
 * face_ruview: portable C99 RuView Wi-Fi CSI human sensing engine and
 * 1024x600 RGB565 dark-glass visualizer for Kagamian (ESP32-P4).
 *
 * Supports ADR-018 Raw CSI, ADR-039 Vitals, ADR-069 Features, and
 * ADR-063 Fused Vitals little-endian wire formats with zero heap
 * allocation and zero ESP-IDF dependencies.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "face_text.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_RUVIEW_MAX_NODES         8
#define FACE_RUVIEW_MAX_SUBCARRIERS   256
#define FACE_RUVIEW_TOPK              8
#define FACE_RUVIEW_MAX_PERSONS       4
#define FACE_RUVIEW_DSP_BUF_LEN       256
#define FACE_RUVIEW_HR_MED_LEN        13
#define FACE_RUVIEW_DISP_WAVE_LEN     128
#define FACE_RUVIEW_WATERFALL_COLS    64
#define FACE_RUVIEW_WATERFALL_ROWS    36

#define FACE_RUVIEW_STALE_MS          10000u
#define FACE_RUVIEW_FALL_COOLDOWN_MS  5000u
#define FACE_RUVIEW_CALIB_MIN_FRAMES  120u
#define FACE_RUVIEW_CALIB_MIN_MS      4500u

/* Wire format magic numbers (little-endian uint32_t) */
#define FACE_RUVIEW_MAGIC_CSI         0xC5110001u /* ADR-018 Raw CSI */
#define FACE_RUVIEW_MAGIC_VITALS      0xC5110002u /* ADR-039 Vitals */
#define FACE_RUVIEW_MAGIC_FEATURES    0xC5110003u /* ADR-069 Features */
#define FACE_RUVIEW_MAGIC_FUSED       0xC5110004u /* ADR-063 Fused Vitals */
#define FACE_RUVIEW_MAGIC_POSE3D      0xC5110006u /* Host-fed COCO-17 3D Pose Skeletons */

#define FACE_RUVIEW_POSE_JOINTS       17
#define FACE_RUVIEW_POSE_STALE_MS     5000u

/* ADR-018 flags */
#define FACE_RUVIEW_CSI_FLAG_FIRST_WORD_SANITIZED (1u << 5)

/* ADR-039 / ADR-063 vitals flags */
#define FACE_RUVIEW_VITAL_FLAG_PRESENCE       (1u << 0)
#define FACE_RUVIEW_VITAL_FLAG_FALL           (1u << 1)
#define FACE_RUVIEW_VITAL_FLAG_MOTION         (1u << 2)
#define FACE_RUVIEW_VITAL_FLAG_MMWAVE_PRESENT (1u << 3)

typedef enum {
    FACE_RUVIEW_ACT_NONE    = 0,
    FACE_RUVIEW_ACT_SENSING = 1,
    FACE_RUVIEW_ACT_RECAL   = 2,
    FACE_RUVIEW_ACT_REACT   = 3,
    FACE_RUVIEW_ACT_EXIT    = 4,
    FACE_RUVIEW_ACT_VIEW3D  = 5,
} face_ruview_action_t;

typedef struct {
    bool active;
    uint8_t person_id;
    uint8_t confidence;  /* 0..100 */
    uint8_t posture;     /* 0=stand, 1=sit, 2=fallen, 3=walk */
    float jx[FACE_RUVIEW_POSE_JOINTS]; /* room coords [-1..1] */
    float jy[FACE_RUVIEW_POSE_JOINTS]; /* height [0..1.45] */
    float jz[FACE_RUVIEW_POSE_JOINTS]; /* room coords [-1..1] */
} face_ruview_pose_t;

typedef struct {
    double b0;
    double b1;
    double b2;
    double a1;
    double a2;
    double z1;
    double z2;
} face_ruview_biquad_t;

typedef struct {
    bool active;
    float norm_x;     /* [-1..1] radar position */
    float norm_y;     /* [-1..1] radar position */
    float energy;     /* 0..1 glow intensity */
    float phase;      /* animation phase */
    uint8_t ttl;      /* persistence frames */
} face_ruview_person_t;

typedef struct {
    bool used;
    bool is_c6;
    bool has_external_vitals;
    uint8_t node_id;
    uint8_t flags;
    uint8_t n_antennas;
    uint8_t ppdu_type;
    int8_t rssi;
    int8_t noise_floor;
    uint16_t n_subcarriers;
    uint32_t freq_mhz;
    uint32_t seq;
    uint32_t last_seen_ms;
    uint32_t prev_csi_ms;
    uint32_t frames;

    /* Sample-rate EMA & rate estimation window */
    float sample_hz;
    float tuned_hz;
    uint32_t rate_win_start_ms;
    uint32_t rate_win_frames;

    /* Per-subcarrier Welford/EMA stats & phase unwrapping */
    uint32_t welford_n;
    uint32_t sc_init_bits[FACE_RUVIEW_MAX_SUBCARRIERS / 32];
    float prev_phase[FACE_RUVIEW_MAX_SUBCARRIERS];
    float unwrapped_phase[FACE_RUVIEW_MAX_SUBCARRIERS];
    float mean_amp[FACE_RUVIEW_MAX_SUBCARRIERS];
    float m2_amp[FACE_RUVIEW_MAX_SUBCARRIERS];      /* short-term normalized amp variance */
    float mean_phase[FACE_RUVIEW_MAX_SUBCARRIERS];  /* fast EMA of sanitized phase */
    float m2_phase[FACE_RUVIEW_MAX_SUBCARRIERS];    /* short-term sanitized phase variance */
    float fast_namp[FACE_RUVIEW_MAX_SUBCARRIERS];   /* fast EMA of AGC-normalized amp */
    float base_namp[FACE_RUVIEW_MAX_SUBCARRIERS];   /* empty-room baseline normalized amp */
    uint16_t locked_n_sc;
    uint8_t sc_mismatch_streak;
    float quiet_score_ema;
    float dyn_energy;
    float static_shift;

    /* Top-K highest-variance subcarriers */
    uint16_t topk_idx[FACE_RUVIEW_TOPK];
    uint8_t topk_count;
    float topk_var[FACE_RUVIEW_TOPK];
    float topk_energy[FACE_RUVIEW_TOPK];

    /* 2nd-order Butterworth bandpass cascades (HPF + LPF per band) */
    face_ruview_biquad_t breath_hpf;
    face_ruview_biquad_t breath_lpf;
    face_ruview_biquad_t hr_hpf;
    face_ruview_biquad_t hr_lpf;

    /* Filtered circular/sliding signal buffers */
    float breath_buf[FACE_RUVIEW_DSP_BUF_LEN];
    uint16_t breath_head;
    uint16_t breath_count;
    uint8_t breath_decim;
    float breath_eff_hz;

    float hr_buf[FACE_RUVIEW_DSP_BUF_LEN];
    uint16_t hr_head;
    uint16_t hr_count;

    float hr_med_buf[FACE_RUVIEW_HR_MED_LEN];
    uint8_t hr_med_head;
    uint8_t hr_med_count;

    /* Adaptive presence calibration & hysteresis */
    bool calibrating;
    uint32_t calib_start_ms;
    uint32_t calib_frames;
    double calib_mean;
    double calib_m2;
    float thresh_high;
    float thresh_low;
    uint8_t clear_debounce;

    /* Fall detection state */
    float prev_topk_phase;
    float prev_phase_vel;
    bool has_prev_phase_vel;
    uint8_t fall_debounce;
    uint32_t fall_cooldown_until_ms;

    /* Derived per-node metrics */
    bool present;
    bool fall_alert;
    bool mmwave_present;
    uint8_t mmwave_type;
    uint8_t fusion_confidence;
    uint8_t n_persons;
    uint8_t person_hold_frames;
    float motion_energy;
    float presence_score;
    float breathing_bpm;
    float heartrate_bpm;
    float features[8];
} face_ruview_node_t;

typedef struct {
    bool active;
    bool sensing;
    bool react_face;
    bool view_3d;

    /* Host-fed 17-keypoint COCO 3D skeleton stream */
    bool pose_stream_active;
    uint32_t pose_last_ms;
    uint32_t frames_pose;
    face_ruview_pose_t poses[FACE_RUVIEW_MAX_PERSONS];

    /* Aggregated global state */
    bool calibrating;
    uint8_t calib_pct;
    bool present;
    uint8_t n_persons;
    bool fall_alert;
    float breathing_bpm;
    float heartrate_bpm;
    float motion_energy;
    float presence_score;
    float thresh_high;
    float thresh_low;
    float sample_hz;
    float pps;
    int8_t rssi;
    uint32_t frames_c6;
    uint32_t frames_udp;

    /* PPS measurement bucket */
    uint32_t pps_win_start_ms;
    uint32_t pps_win_frames;

    /* Render animation & waveform history */
    uint32_t anim_ms;
    float disp_breath[FACE_RUVIEW_DISP_WAVE_LEN];
    float disp_hr[FACE_RUVIEW_DISP_WAVE_LEN];
    uint16_t disp_head;
    uint8_t waterfall[FACE_RUVIEW_WATERFALL_ROWS][FACE_RUVIEW_WATERFALL_COLS];
    uint8_t waterfall_head;
    face_ruview_person_t persons[FACE_RUVIEW_MAX_PERSONS];

    /* Touch tracking state */
    int8_t touch_down_btn;
    bool touch_active;

    /* Scratch buffers for per-frame AGC/CFO sanitization (keeps task stacks tiny) */
    float work_amp[FACE_RUVIEW_MAX_SUBCARRIERS];
    float work_sph[FACE_RUVIEW_MAX_SUBCARRIERS];

    /* Node table (index 0 = C6 onboard, 1..7 = external UDP nodes) */
    face_ruview_node_t nodes[FACE_RUVIEW_MAX_NODES];
} face_ruview_t;

/* Lifecycle & configuration */
void face_ruview_init(face_ruview_t *rv);
void face_ruview_reset(face_ruview_t *rv);
void face_ruview_set_active(face_ruview_t *rv, bool active);
void face_ruview_set_sensing(face_ruview_t *rv, bool sensing);
void face_ruview_set_react_face(face_ruview_t *rv, bool react_face);
void face_ruview_set_view_3d(face_ruview_t *rv, bool view_3d);
void face_ruview_recalibrate(face_ruview_t *rv);

/* Wire packet ingestion (ADR-018, ADR-039, ADR-069, ADR-063) */
bool face_ruview_ingest_packet(face_ruview_t *rv, const uint8_t *data, size_t len,
                               uint32_t now_ms, bool is_c6_onboard,
                               bool sanitize_first_word);

/* Periodic tick for stale-node expiry, animation, and aggregate refresh */
void face_ruview_tick(face_ruview_t *rv, uint32_t now_ms, uint32_t dt_ms);

/* 1024x600 RGB565 dark-glass renderer */
void face_ruview_draw(const face_ruview_t *rv, uint16_t *fb, int w, int h);

/* Touch hit-testing for bottom toolbar & header EXIT button */
face_ruview_action_t face_ruview_touch_down(face_ruview_t *rv, int x, int y, uint32_t now_ms);
face_ruview_action_t face_ruview_touch_up(face_ruview_t *rv, int x, int y, uint32_t now_ms);

/* Hit-target geometry helpers */
face_rect_t face_ruview_exit_rect(int w, int h);
face_rect_t face_ruview_toolbar_rect(int idx, int w, int h);

/* JSON status serialization (returns bytes written excluding NUL, or -1 on error/truncation) */
int face_ruview_status_json(const face_ruview_t *rv, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
