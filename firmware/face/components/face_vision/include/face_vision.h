/*
 * face_vision: lightweight anonymous presence & eye-contact target detector
 * running on RGB565 camera frames. Pure C99, zero identity storage.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_VISION_GRID_W 80
#define FACE_VISION_GRID_H 45
#define FACE_VISION_ATTENTION_COOLDOWN_MS 4000

typedef struct {
    bool present;
    float confidence;
    float target_x;  /* -0.85 .. 0.85 (mirrored viewer space) */
    float target_y;  /* -0.85 .. 0.85 */
    float motion;    /* 0 .. 1 */
    float luma;      /* 0 .. 1 */
    float coverage;  /* 0 .. 1 skin-tone fraction */
    bool attention_triggered;
    char attention_kind[16]; /* "", "wave", "approach", "palm", "nod" */
    float motion_peak;       /* peak motion during current/recent spike */
    /* M26 Living Room Sense extensions (appended for 100% backward compat) */
    float room_luma;         /* smoothed EMA room luminance 0 .. 1 */
    char room_mood[12];      /* "dark", "dim", "indoor", "bright" */
} face_vision_result_t;

typedef struct {
    uint8_t prev_luma[FACE_VISION_GRID_W * FACE_VISION_GRID_H];
    bool has_prev;
    bool present;
    int32_t present_hold_ms;
    int onset_streak;
    float smooth_x;
    float smooth_y;
    /* Proactive attention trigger state (wave / approach / palm / nod + 4000 ms cooldown) */
    float prev_coverage;
    float baseline_coverage;
    float prev_motion_x;
    bool has_prev_motion_x;
    int last_osc_dir;
    int osc_reversals;
    int wave_spike_frames;
    float motion_peak;
    int32_t attention_cooldown_ms;
    /* M26 extensions: smoothed room luminance, palm hold, vertical nod tracking */
    float room_luma;
    bool has_room_luma;
    bool palm_armed;
    int palm_still_frames;
    int32_t palm_hold_ms;
    int last_nod_dir;
    int nod_reversals;
    int nod_still_frames;
} face_vision_t;

void face_vision_init(face_vision_t *v);
void face_vision_reset(face_vision_t *v);
const char *face_vision_room_mood(float luma);
void face_vision_process_rgb565(face_vision_t *v, const uint16_t *fb,
                                int width, int height, bool mirror_x,
                                uint32_t dt_ms, face_vision_result_t *out);

#ifdef __cplusplus
}
#endif
