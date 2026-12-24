/*
 * face_gif: compact, bounds-checked portable GIF87a/GIF89a decoder producing
 * RGB565 frames. Zero ESP-IDF dependencies so it runs in host tests as well.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t frames_start;
    size_t pos;

    int width;
    int height;
    uint16_t gct[256];
    int gct_size;
    uint16_t bg_color;

    uint16_t *canvas;
    uint16_t *prev_canvas;
    int last_disposal;
    int last_x, last_y, last_w, last_h;
    bool has_prev_frame;

    int frame_index;
    uint16_t delay_ms;
    int loop_count;

    void *(*alloc_fn)(size_t);
    void (*free_fn)(void *);
} face_gif_t;

/* Open a GIF buffer (does NOT copy `data`; caller keeps it valid until close).
 * Returns 0 on success, -1 on invalid header or allocation failure. */
int face_gif_open(face_gif_t *gif, const uint8_t *data, size_t size,
                  void *(*alloc_fn)(size_t), void (*free_fn)(void *));

/* Decode the next frame onto gif->canvas (RGB565).
 * Returns 1 when a frame was produced, 0 at end-of-GIF, -1 on corrupt data. */
int face_gif_next_frame(face_gif_t *gif, uint16_t *delay_ms_out);

/* Rewind to frame 0 so the animation can loop. */
void face_gif_rewind(face_gif_t *gif);

/* Release allocated canvas buffers. Safe to call on zero-initialized struct. */
void face_gif_close(face_gif_t *gif);

#ifdef __cplusplus
}
#endif
