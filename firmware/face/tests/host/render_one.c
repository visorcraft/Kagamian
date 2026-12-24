/*
 * Render one face to a PNG, for looking closely at it.
 * Usage: render_one NAME WIDTH HEIGHT OUTPUT.png
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "face_core.h"
#include "face_render.h"
#include "png_writer.h"

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s NAME WIDTH HEIGHT OUTPUT.png\n", argv[0]);
        return 2;
    }
    const face_expression_t *expression = face_expression_find(argv[1]);
    if (expression == NULL) {
        fprintf(stderr, "no expression named %s\n", argv[1]);
        return 2;
    }
    const int width = atoi(argv[2]), height = atoi(argv[3]);
    face_renderer_t *renderer = fr_create(width, height);
    uint16_t *image = malloc((size_t)width * height * sizeof(uint16_t));
    if (renderer == NULL || image == NULL) {
        return 1;
    }
    face_params_t face = expression->pose;
    fr_draw_full(renderer, &face, image);
    if (png_write_rgb565(argv[4], image, width, height) != 0) {
        fprintf(stderr, "could not write %s\n", argv[4]);
        return 1;
    }
    printf("wrote %s (%ld pixels blended)\n", argv[4], fr_get_stats(renderer).pixels);
    free(image);
    fr_destroy(renderer);
    return 0;
}
