/*
 * Diagnostic: replay on the computer what the board does: draw into two
 * buffers in turn, frame by frame, and look for damage at the lower corners
 * of the mouth's box, where the board showed dark notches.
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

static uint32_t pixel(const uint16_t *image, int x, int y)
{
    return fr_unpack_rgb565(image[y * W + x]);
}

int main(int argc, char **argv)
{
    face_renderer_t *renderer = fr_create(W, H);
    uint16_t *buffers[2] = { malloc(W * H * 2), malloc(W * H * 2) };
    face_engine_t engine;
    face_params_t pose;
    const char *expression = (argc > 1) ? argv[1] : "surprised";
    const int frames = (argc > 2) ? atoi(argv[2]) : 40;

    face_engine_init(&engine, 1u);
    face_tick(&engine, 0, &pose);
    fr_draw_full(renderer, &pose, buffers[0]);
    fr_draw_full(renderer, &pose, buffers[1]);
    int front = 0;
    face_express(&engine, expression, 1.0f, 0);
    for (int frame = 0; frame < frames; frame++) {
        face_tick(&engine, 16, &pose);
        fr_draw_update(renderer, &pose, buffers[1 - front]);
        if (fr_get_stats(renderer).changed) {
            front = 1 - front;
        }
    }
    const float radius = 0.45f * H;
    const float cx = W * 0.5f, cy = H * 0.5f;
    printf("expression %s after %d frames; looking along the lower corners of the mouth's box:\n",
           expression, frames);
    int dark = 0;
    for (int side = -1; side <= 1; side += 2) {
        for (int step = 0; step <= 12; step++) {
            /* from just inside the disc to just outside, at x = +-0.45 radius */
            const int x = (int)(cx + side * 0.45f * radius) + (step % 3) - 1;
            const int y = (int)(cy + radius * (0.975f + 0.004f * (step / 3)));
            const uint32_t rgb = pixel(buffers[front], x, y);
            const int is_dark = ((rgb >> 16) & 255) < 90;
            dark += is_dark;
            printf("  (%4d,%4d) #%06X%s\n", x, y, (unsigned)rgb, is_dark ? "  dark" : "");
        }
    }
    printf("dark samples: %d\n", dark);
    char name[256];
    snprintf(name, sizeof(name), "/tmp/opencode/esp/face-host/replay-%s.png", expression);
    png_write_rgb565(name, buffers[front], W, H);
    printf("wrote %s\n", name);
    free(buffers[0]);
    free(buffers[1]);
    fr_destroy(renderer);
    return 0;
}
