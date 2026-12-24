/*
 * face_vision: anonymous presence & eye-contact centroid estimator.
 */
#include "face_vision.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static float clampf(float v, float lo, float hi)
{
    if (!(v == v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

const char *face_vision_room_mood(float luma)
{
    const float l = clampf(luma, 0.0f, 1.0f);
    if (l < 0.12f) return "dark";
    if (l < 0.30f) return "dim";
    if (l < 0.65f) return "indoor";
    return "bright";
}

void face_vision_init(face_vision_t *v)
{
    if (v == NULL) return;
    memset(v, 0, sizeof(*v));
}

void face_vision_reset(face_vision_t *v)
{
    face_vision_init(v);
}

void face_vision_process_rgb565(face_vision_t *v, const uint16_t *fb,
                                int width, int height, bool mirror_x,
                                uint32_t dt_ms, face_vision_result_t *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (v == NULL || fb == NULL || width <= 0 || height <= 0) {
        return;
    }

    const bool had_prev = v->has_prev;
    const int total = FACE_VISION_GRID_W * FACE_VISION_GRID_H;
    int skin_count = 0;
    int motion_count = 0;
    int pos_motion_count = 0;
    int neg_motion_count = 0;
    long luma_sum = 0;
    float weight_sum = 0.0f;
    float wx_sum = 0.0f;
    float wy_sum = 0.0f;
    float skin_weight_sum = 0.0f;
    float sx_sum = 0.0f;
    float sy_sum = 0.0f;
    float motion_x_sum = 0.0f;
    float pos_mx_sum = 0.0f;
    float pos_my_sum = 0.0f;
    float neg_mx_sum = 0.0f;
    float neg_my_sum = 0.0f;

    for (int gy = 0; gy < FACE_VISION_GRID_H; gy++) {
        const int sy = (gy * height) / FACE_VISION_GRID_H;
        const uint16_t *row = fb + (size_t)sy * (size_t)width;
        const float ny = ((float)gy + 0.5f) * (2.0f / (float)FACE_VISION_GRID_H) - 1.0f;
        /* Gentle upper-central face prior (favors typical seated viewer). */
        const float dy_prior = (ny + 0.15f);
        const float y_prior = 1.0f + 0.35f * (1.0f - clampf(dy_prior * dy_prior, 0.0f, 1.0f));

        for (int gx = 0; gx < FACE_VISION_GRID_W; gx++) {
            const int sx = mirror_x
                               ? ((width - 1) - (gx * width) / FACE_VISION_GRID_W)
                               : ((gx * width) / FACE_VISION_GRID_W);
            const uint16_t px = row[sx];
            const int r = ((px >> 11) & 0x1F) * 255 / 31;
            const int g = ((px >> 5) & 0x3F) * 255 / 63;
            const int b = (px & 0x1F) * 255 / 31;

            /* Integer BT.601 YCbCr */
            const int y = (77 * r + 150 * g + 29 * b) >> 8;
            const int cb = 128 + ((-43 * r - 85 * g + 128 * b) >> 8);
            const int cr = 128 + ((128 * r - 107 * g - 21 * b) >> 8);

            const int idx = gy * FACE_VISION_GRID_W + gx;
            const int prev_y = v->prev_luma[idx];
            v->prev_luma[idx] = (uint8_t)y;
            luma_sum += y;

            const int diff_y = y - prev_y;
            const bool is_skin = (y >= 45 && cb >= 77 && cb <= 127 && cr >= 133 && cr <= 173);
            const bool is_motion = had_prev && (abs(diff_y) > 14);
            if (is_skin) skin_count++;
            if (is_motion) motion_count++;

            const float nx = ((float)gx + 0.5f) * (2.0f / (float)FACE_VISION_GRID_W) - 1.0f;
            if (is_motion) {
                motion_x_sum += nx;
                if (diff_y > 14) {
                    pos_motion_count++;
                    pos_mx_sum += nx;
                    pos_my_sum += ny;
                } else if (diff_y < -14) {
                    neg_motion_count++;
                    neg_mx_sum += nx;
                    neg_my_sum += ny;
                }
            }
            float w = 0.0f;
            if (is_skin) w += 1.0f;
            if (is_motion) w += 1.2f;
            if (is_skin && is_motion) w += 0.8f;
            if (w > 0.0f) {
                w *= y_prior;
                weight_sum += w;
                wx_sum += nx * w;
                wy_sum += ny * w;
                if (is_skin) {
                    skin_weight_sum += y_prior;
                    sx_sum += nx * y_prior;
                    sy_sum += ny * y_prior;
                }
            }
        }
    }
    v->has_prev = true;

    const float coverage = (float)skin_count / (float)total;
    const float motion = clampf((float)motion_count / ((float)total * 0.20f), 0.0f, 1.0f);
    const float luma = clampf((float)luma_sum / ((float)total * 255.0f), 0.0f, 1.0f);

    /* Smoothed EMA room luminance (0..1). */
    if (!v->has_room_luma) {
        v->room_luma = luma;
        v->has_room_luma = true;
    } else {
        v->room_luma = clampf(v->room_luma * 0.80f + luma * 0.20f, 0.0f, 1.0f);
    }

    /* Combine skin cluster and motion cues into a presence confidence score. */
    float conf = 0.0f;
    if (coverage > 0.015f) {
        conf += clampf(coverage / 0.10f, 0.0f, 0.70f);
    }
    if (motion > 0.05f) {
        conf += clampf(motion * 0.75f, 0.0f, 0.65f);
    }
    if (coverage > 0.02f && motion > 0.05f) {
        conf += 0.25f;
    }
    conf = clampf(conf, 0.0f, 1.0f);

    const bool strong_hit = (coverage >= 0.06f) || (coverage >= 0.02f && motion >= 0.12f) || (motion >= 0.25f);
    const bool frame_hit = (conf >= 0.35f) || strong_hit;

    if (frame_hit) {
        v->onset_streak++;
        if (strong_hit || v->onset_streak >= 2) {
            v->present = true;
            v->present_hold_ms = 2500;
        }
    } else {
        v->onset_streak = 0;
        if (v->present) {
            v->present_hold_ms -= (int32_t)((dt_ms > 1000u) ? 1000u : dt_ms);
            if (v->present_hold_ms <= 0) {
                v->present = false;
                v->present_hold_ms = 0;
            }
        }
    }

    if (weight_sum > 1.0f && frame_hit) {
        float cx, cy;
        if (skin_weight_sum >= 6.0f && (motion_count < skin_count * 2)) {
            cx = sx_sum / skin_weight_sum;
            cy = sy_sum / skin_weight_sum;
        } else {
            cx = wx_sum / weight_sum;
            cy = wy_sum / weight_sum;
        }
        cx = clampf(cx, -0.85f, 0.85f);
        cy = clampf(cy, -0.85f, 0.85f);
        const float dx = cx - v->smooth_x;
        const float dy = cy - v->smooth_y;
        if (fabsf(dx) > 0.04f) {
            v->smooth_x += dx * 0.32f;
        }
        if (fabsf(dy) > 0.04f) {
            v->smooth_y += dy * 0.32f;
        }
    } else if (!v->present) {
        /* Decay smoothly back to center while absent. */
        v->smooth_x *= 0.85f;
        v->smooth_y *= 0.85f;
    }

    /* Proactive attention triggers: nod, wave, palm, or approach (4000 ms cooldown). */
    bool triggered = false;
    const char *kind = "";
    const int32_t step_ms = (int32_t)((dt_ms > 60000u) ? 60000u : dt_ms);

    if (v->attention_cooldown_ms > 0) {
        v->attention_cooldown_ms -= step_ms;
        if (v->attention_cooldown_ms < 0) v->attention_cooldown_ms = 0;
    }

    /* Arm palm detection once frame shows normal non-occluded coverage (< 0.25). */
    if (coverage < 0.25f) {
        v->palm_armed = true;
    }

    if (!had_prev) {
        v->prev_coverage = coverage;
        v->baseline_coverage = coverage;
        v->motion_peak = 0.0f;
    } else {
        /* Track peak motion (holds high peak during spikes, decays gently when still). */
        const float decayed_peak = v->motion_peak * 0.88f;
        v->motion_peak = (motion > decayed_peak) ? motion : decayed_peak;

        /* 0. Vertical motion flow oscillation ("nod") with low horizontal sway. */
        bool pure_vertical_motion = false;
        if (motion >= 0.06f && pos_motion_count >= 6 && neg_motion_count >= 6) {
            const float flow_x = (pos_mx_sum / (float)pos_motion_count) -
                                 (neg_mx_sum / (float)neg_motion_count);
            const float flow_y = (pos_my_sum / (float)pos_motion_count) -
                                 (neg_my_sum / (float)neg_motion_count);
            if (fabsf(flow_y) >= 0.10f && fabsf(flow_x) <= 0.22f &&
                fabsf(flow_y) >= fabsf(flow_x) * 1.6f) {
                pure_vertical_motion = true;
                v->nod_still_frames = 0;
                const int dir_y = (flow_y > 0.0f) ? 1 : -1;
                if (v->last_nod_dir != 0 && dir_y != v->last_nod_dir) {
                    v->nod_reversals++;
                }
                v->last_nod_dir = dir_y;
            } else if (fabsf(flow_x) > 0.25f && fabsf(flow_x) > fabsf(flow_y)) {
                v->nod_reversals = 0;
                v->last_nod_dir = 0;
                v->nod_still_frames = 0;
            }
        } else if (motion < 0.04f) {
            v->nod_still_frames++;
            if (v->nod_still_frames >= 3) {
                v->nod_reversals = 0;
                v->last_nod_dir = 0;
                v->nod_still_frames = 0;
            }
        }

        /* 1. Sustained motion spike > 0.35 across >= 3 frames (non-pure-vertical). */
        if (motion > 0.35f && !pure_vertical_motion) {
            v->wave_spike_frames++;
        } else if (!pure_vertical_motion || motion <= 0.35f) {
            v->wave_spike_frames = 0;
        }

        /* 2. Oscillating horizontal motion centroid ("wave"). */
        if (motion >= 0.15f && motion_count > 0) {
            const float mx = motion_x_sum / (float)motion_count;
            if (v->has_prev_motion_x) {
                const float mdx = mx - v->prev_motion_x;
                if (fabsf(mdx) >= 0.12f) {
                    const int dir = (mdx > 0.0f) ? 1 : -1;
                    if (v->last_osc_dir != 0 && dir != v->last_osc_dir) {
                        v->osc_reversals++;
                    }
                    v->last_osc_dir = dir;
                }
            }
            v->prev_motion_x = mx;
            v->has_prev_motion_x = true;
        } else if (motion < 0.08f) {
            v->osc_reversals = 0;
            v->last_osc_dir = 0;
            v->has_prev_motion_x = false;
        }

        /* 3. Near-field high-coverage stillness / held hand ("palm"). */
        if ((coverage - v->prev_coverage) >= 0.12f && coverage >= 0.35f) {
            v->palm_armed = true;
        }
        if (v->palm_armed && coverage >= 0.35f && motion <= 0.10f) {
            v->palm_still_frames++;
            v->palm_hold_ms += (step_ms > 500) ? 500 : step_ms;
        } else if (coverage < 0.30f || motion > 0.18f) {
            v->palm_still_frames = 0;
            v->palm_hold_ms = 0;
        }

        const bool nod_hit = (v->nod_reversals >= 2);
        const bool wave_hit = (v->wave_spike_frames >= 3) || (v->osc_reversals >= 2);
        const bool palm_hit = v->palm_armed && (v->palm_still_frames >= 3) && (v->palm_hold_ms >= 250);
        const bool approach_hit = (coverage < 0.35f) &&
                                  (((coverage - v->prev_coverage) >= 0.08f) ||
                                   ((coverage - v->baseline_coverage) >= 0.08f));

        if (v->attention_cooldown_ms == 0) {
            if (nod_hit) {
                triggered = true;
                kind = "nod";
            } else if (wave_hit) {
                triggered = true;
                kind = "wave";
            } else if (palm_hit) {
                triggered = true;
                kind = "palm";
                v->palm_armed = false;
            } else if (approach_hit) {
                triggered = true;
                kind = "approach";
            }
            if (triggered) {
                v->attention_cooldown_ms = FACE_VISION_ATTENTION_COOLDOWN_MS;
                v->wave_spike_frames = 0;
                v->osc_reversals = 0;
                v->last_osc_dir = 0;
                v->nod_reversals = 0;
                v->last_nod_dir = 0;
                v->nod_still_frames = 0;
                v->palm_still_frames = 0;
                v->palm_hold_ms = 0;
                v->baseline_coverage = coverage;
            }
        }

        /* Maintain baseline coverage (snaps down when user steps away, tracks steady state). */
        if (coverage < v->baseline_coverage) {
            v->baseline_coverage = coverage;
        } else if (!triggered) {
            v->baseline_coverage = v->baseline_coverage * 0.75f + coverage * 0.25f;
        }
        v->prev_coverage = coverage;
    }

    if (out != NULL) {
        out->present = v->present;
        out->confidence = conf;
        out->target_x = clampf(v->smooth_x, -0.85f, 0.85f);
        out->target_y = clampf(v->smooth_y, -0.85f, 0.85f);
        out->motion = motion;
        out->luma = luma;
        out->coverage = coverage;
        out->attention_triggered = triggered;
        snprintf(out->attention_kind, sizeof(out->attention_kind), "%s", kind);
        out->motion_peak = v->motion_peak;
        out->room_luma = v->room_luma;
        snprintf(out->room_mood, sizeof(out->room_mood), "%s", face_vision_room_mood(v->room_luma));
    }
}
