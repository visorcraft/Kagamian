/*
 * face_text: portable RGB565 on-screen speech bubble, caption banner, and
 * status toast renderer using an embedded 8x16 ASCII bitmap font.
 *
 * Pure C99 with no ESP-IDF or board dependencies, tested on the host.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FACE_TEXT_BUBBLE = 0, /* rounded dark translucent card at bottom with pointer */
    FACE_TEXT_BANNER = 1, /* full-width translucent lower-third caption bar */
    FACE_TEXT_TOAST  = 2, /* compact top-center status pill */
} face_text_style_t;

typedef struct {
    int x0;
    int y0;
    int x1;
    int y1;
    bool valid;
} face_rect_t;

/* Compute the pixel rectangle that drawing `text` with `style` and `scale`
 * (1..3, or 0 for default) will cover on a screen of (screen_w, screen_h). */
face_rect_t face_text_measure(int screen_w, int screen_h, const char *text,
                              face_text_style_t style, int scale);

/* Draw `text` onto an RGB565 frame buffer with opacity `alpha` (0..255).
 * Returns the exact bounding rectangle modified (for restoring double buffers). */
face_rect_t face_text_draw(uint16_t *fb, int screen_w, int screen_h, const char *text,
                           face_text_style_t style, uint8_t alpha);

/* Same as face_text_draw(), with custom 24-bit RGB card background, border, and foreground. */
face_rect_t face_text_draw_themed(uint16_t *fb, int screen_w, int screen_h, const char *text,
                                  face_text_style_t style, uint8_t alpha,
                                  uint32_t bg_rgb, uint32_t border_rgb, uint32_t fg_rgb);

/* Parse style name ("bubble", "banner", "toast"). Defaults to FACE_TEXT_BUBBLE. */
face_text_style_t face_text_style_from_name(const char *name);

/* Decode the next UTF-8 codepoint from *p and advance *p.
 * Returns 0 at end-of-string, or 0xFFFD on malformed UTF-8 bytes. */
uint32_t face_text_next_cp(const char **p);

/* Return the pixel width that face_text_draw_str() will advance for a UTF-8
 * string (including smart punctuation and 16x16 inline icons) at `scale`. */
int face_text_measure_str(const char *str, int scale);

/* Draw a single UTF-8 line using the embedded 8x16 font (+ smart punctuation,
 * inline 16x16 colored icons, and corner-rounded AA at scale >= 2) at (x, y). */
void face_text_draw_str(uint16_t *fb, int screen_w, int screen_h,
                        int x, int y, const char *str, int scale,
                        uint32_t fg_rgb, uint8_t alpha);

/* Cached translucent speech-bubble sprite so per-frame overlays avoid
 * re-rasterizing rounded borders, shadows, and glyph bitmaps. */
typedef struct {
    int x0;
    int y0;
    int w;
    int h;
    uint16_t *rgb;
    uint8_t *alpha;
    char text[220];
    face_text_style_t style;
    uint32_t bg_rgb;
    uint32_t border_rgb;
    uint32_t fg_rgb;
    int screen_w;
    int screen_h;
    bool valid;
    void (*free_fn)(void *);
} face_text_sprite_t;

void face_text_sprite_init(face_text_sprite_t *sp);
void face_text_sprite_free(face_text_sprite_t *sp);

/* Prepare (or reuse cached) sprite for the given text/style/theme colors.
 * Returns true if the sprite is valid and ready to blit. */
bool face_text_sprite_prepare(face_text_sprite_t *sp, int screen_w, int screen_h,
                              const char *text, face_text_style_t style,
                              uint32_t bg_rgb, uint32_t border_rgb, uint32_t fg_rgb,
                              void *(*alloc_fn)(size_t), void (*free_fn)(void *));

/* Blit a prepared sprite onto an RGB565 frame buffer scaled by global_alpha (0..255). */
face_rect_t face_text_sprite_blit(uint16_t *fb, int screen_w, int screen_h,
                                  const face_text_sprite_t *sp, uint8_t global_alpha);

#ifdef __cplusplus
}
#endif
