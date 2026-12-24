/* The camera on the board: a shared multi-consumer V4L2 hub serving still
 * snapshots, live MJPEG streaming, on-device Camera Mirror Mode, and
 * low-rate anonymous vision/presence tracking simultaneously.
 *
 * The sensor is an OV02C10 on the MIPI-CSI connector; the driver for it lives
 * in components/esp_cam_sensor_ov02c10, because Espressif's sensor package
 * has none.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "face_vision.h"

typedef struct {
    int mirror;
    int mjpeg;
    int snapshot;
    int vision;
    bool hub_running;
} camera_consumers_t;

typedef void (*camera_vision_cb_t)(const face_vision_result_t *res);

/* Start the camera driver. Safe to call more than once. */
esp_err_t camera_init(void);

/* List the video devices and the picture sizes and formats they offer. */
void camera_report(void);

/* True when the shared camera hub is actively capturing frames. */
bool camera_is_active(void);

/* Force-stop all active camera hub consumers (used on sleep for privacy). */
void camera_abort_all(void);

/* Inspect active consumer counts (snapshot/mjpeg/mirror/vision). */
void camera_get_consumers(camera_consumers_t *out);

/* Take one warm full-resolution picture (1288 x 728) and hand back a JPEG.
 * The caller frees *jpeg with free(). Coexists simultaneously with Mirror,
 * MJPEG, and Vision. */
esp_err_t camera_take_jpeg(uint8_t **jpeg, size_t *jpeg_bytes, int *width, int *height);

/* Stream live JPEG frames from the shared hub (PPA hardware-downscaled to
 * 640 x 360 with automatic full-res fallback). Invokes on_frame() outside all
 * internal locks until it returns false or max_frames (>0) frames are sent. */
typedef bool (*camera_frame_cb_t)(const uint8_t *jpeg, size_t len, void *ctx);
esp_err_t camera_stream_mjpeg(camera_frame_cb_t on_frame, void *ctx, int max_frames);

typedef enum {
    CAMERA_PREVIEW_MIRROR = 0,
    CAMERA_PREVIEW_DESK_LOOK = 1,
} camera_preview_mode_t;

typedef enum {
    CAMERA_PREVIEW_ACT_NONE = 0,
    CAMERA_PREVIEW_ACT_EXIT = 1,
    CAMERA_PREVIEW_ACT_SNAP = 2,
} camera_preview_action_t;

/* Live on-device camera preview (1024 x 600 RGB565, letterboxed,
 * hardware-accelerated via PPA SRM with CPU fallback). */
esp_err_t camera_preview_start(camera_preview_mode_t mode);
camera_preview_mode_t camera_preview_mode(void);
camera_preview_action_t camera_preview_hit_test(int x, int y);
esp_err_t camera_mirror_start(void);
void camera_mirror_stop(void);
bool camera_mirror_is_active(void);
bool camera_mirror_copy_frame(uint16_t *dst_fb, int w, int h);

/* Low-rate anonymous presence & eye-contact detector on the shared hub. */
esp_err_t camera_vision_start(void);
void camera_vision_stop(void);
bool camera_vision_is_active(void);
void camera_vision_get_result(face_vision_result_t *out);
void camera_vision_set_callback(camera_vision_cb_t cb);

/* Consume a latched proactive attention event ("wave" / "approach") if pending.
 * Returns true if a new event was popped; prevents 10 Hz polls from missing
 * 1-frame triggers produced by face_vision. */
bool camera_vision_pop_attention(char *kind_out, size_t cap,
                                 float *x, float *y, float *motion, float *conf);
void camera_vision_get_attention_stats(uint32_t *count_out,
                                       char *last_kind_out, size_t cap);
