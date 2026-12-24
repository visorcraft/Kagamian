/*
 * Render every expression the engine knows into one picture, to look at them
 * all at once. Also reports how long a frame took on this computer.
 *
 * Build and run with "make sheet" (see Makefile), then view the PNG.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "face_core.h"
#include "face_render.h"
#include "png_writer.h"

#define TILE_W 512
#define TILE_H 300
#define COLUMNS 5
#define GAP 6

static double seconds_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
    const char *output = (argc > 1) ? argv[1] : "face-sheet.png";
    const int count = face_expression_count();
    const int rows = (count + COLUMNS - 1) / COLUMNS;
    const int sheet_w = COLUMNS * TILE_W + (COLUMNS + 1) * GAP;
    const int sheet_h = rows * TILE_H + (rows + 1) * GAP;
    uint16_t *sheet = malloc((size_t)sheet_w * sheet_h * sizeof(uint16_t));
    face_renderer_t *renderer = fr_create(TILE_W, TILE_H);
    uint16_t *tile = malloc((size_t)TILE_W * TILE_H * sizeof(uint16_t));
    if (sheet == NULL || renderer == NULL || tile == NULL) {
        fprintf(stderr, "not enough memory\n");
        return 1;
    }
    /* The sheet's own background: black. */
    for (size_t i = 0; i < (size_t)sheet_w * sheet_h; i++) {
        sheet[i] = 0;
    }

    for (int index = 0; index < count; index++) {
        const face_expression_t *expression = face_expression_get(index);
        const double started = seconds_now();
        fr_draw_full(renderer, &expression->pose, tile);
        const double full_seconds = seconds_now() - started;

        /* An update from the previous tile is the path the firmware uses for animation. */
        face_params_t moved = expression->pose;
        moved.v[FACE_LOOK_X] = 0.3f;
        moved.v[FACE_EYE_OPEN_L] *= 0.7f;
        const double update_started = seconds_now();
        fr_draw_update(renderer, &moved, tile);
        const double update_seconds = seconds_now() - update_started;

        const int ox = GAP + (index % COLUMNS) * (TILE_W + GAP);
        const int oy = GAP + (index / COLUMNS) * (TILE_H + GAP);
        for (int y = 0; y < TILE_H; y++) {
            memcpy(sheet + (size_t)(oy + y) * sheet_w + ox, tile + (size_t)y * TILE_W,
                   TILE_W * sizeof(uint16_t));
        }
        printf("%-13s full %6.2f ms, update %6.2f ms, %ld pixels blended\n", expression->name,
               full_seconds * 1e3, update_seconds * 1e3, fr_get_stats(renderer).pixels);
    }
    if (png_write_rgb565(output, sheet, sheet_w, sheet_h) != 0) {
        fprintf(stderr, "could not write %s\n", output);
        return 1;
    }
    printf("wrote %s (%d x %d)\n", output, sheet_w, sheet_h);
    free(tile);
    fr_destroy(renderer);
    free(sheet);
    return 0;
}
