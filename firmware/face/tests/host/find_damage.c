/*
 * Diagnostic: replay the board's frame-by-frame drawing and compare each frame
 * with a complete redraw of the same face. Any differing pixel is damage.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "face_core.h"
#include "face_render.h"
#include "png_writer.h"

#define W 1024
#define H 600

int main(int argc, char **argv)
{
    const char *expression = (argc > 1) ? argv[1] : "surprised";
    const int frames = (argc > 2) ? atoi(argv[2]) : 60;
    face_renderer_t *renderer = fr_create(W, H);
    face_renderer_t *reference = fr_create(W, H);
    fr_set_buffer_count(renderer, 2); /* as on the board */
    uint16_t *buffers[2] = { malloc(W * H * 2), malloc(W * H * 2) };
    uint16_t *truth = malloc(W * H * 2);
    face_engine_t engine;
    face_params_t pose;
    int damaged_frames = 0;

    face_engine_init(&engine, 1u);
    face_tick(&engine, 0, &pose);
    fr_draw_full(renderer, &pose, buffers[0]);
    fr_draw_full(renderer, &pose, buffers[1]);
    int front = 0;
    face_express(&engine, expression, 1.0f, 0);
    for (int frame = 0; frame < frames; frame++) {
        face_tick(&engine, 16, &pose);
        const int changed_before = memcmp(&pose, &pose, sizeof(pose));
        (void)changed_before;
        fr_draw_update(renderer, &pose, buffers[1 - front]);
        if (fr_get_stats(renderer).changed) {
            front = 1 - front;
        }
        fr_draw_full(reference, &pose, truth);
        int count = 0, minx = W, maxx = 0, miny = H, maxy = 0;
        uint32_t first_colour = 0;
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                if (buffers[front][y * W + x] != truth[y * W + x]) {
                    if (count == 0) first_colour = fr_unpack_rgb565(buffers[front][y * W + x]);
                    count++;
                    if (x < minx) minx = x;
                    if (x > maxx) maxx = x;
                    if (y < miny) miny = y;
                    if (y > maxy) maxy = y;
                }
            }
        }
        if (count != 0) {
            damaged_frames++;
            if (damaged_frames <= 4) {
                printf("frame %d: %d pixels differ from a full redraw, from (%d,%d) to (%d,%d); "
                       "drawn colour #%06X, should be #%06X\n",
                       frame, count, minx, miny, maxx, maxy, (unsigned)first_colour,
                       (unsigned)fr_unpack_rgb565(truth[miny * W + minx]));
            }
        }
    }
    printf("%s: %d of %d frames damaged\n", expression, damaged_frames, frames);
    char name[256];
    snprintf(name, sizeof(name), "/tmp/opencode/esp/face-host/replay-%s.png", expression);
    png_write_rgb565(name, buffers[front], W, H);
    free(buffers[0]);
    free(buffers[1]);
    free(truth);
    fr_destroy(renderer);
    fr_destroy(reference);
    return damaged_frames != 0;
}
