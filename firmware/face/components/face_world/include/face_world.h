/*
 * face_world: pure-C99 procedural RGB565 Living "Desk World" idle diorama.
 * Renders dynamic time-of-day skies (Bangkok skyline, Zen firefly garden,
 * Deep Space cosmos), twinkling stars/moon/clouds, an animated miniature
 * Kosmo Bot companion with 5 states, and a minimal time + room-mood overlay.
 *
 * Zero internal heap allocation; depends only on face_text.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FACE_WORLD_BANGKOK = 0,
    FACE_WORLD_GARDEN  = 1,
    FACE_WORLD_COSMOS  = 2,
    FACE_WORLD_SCENE_COUNT = 3,
} face_world_scene_t;

typedef enum {
    FACE_WORLD_COMP_CHILLING   = 0,
    FACE_WORLD_COMP_READING    = 1,
    FACE_WORLD_COMP_STARGAZING = 2,
    FACE_WORLD_COMP_STRETCHING = 3,
    FACE_WORLD_COMP_WAVING     = 4,
    FACE_WORLD_COMP_COUNT      = 5,
} face_world_companion_state_t;

typedef struct {
    face_world_scene_t scene;
    face_world_companion_state_t companion;
    bool active;
    char idle_mode[16]; /* "sleep" or "world" */

    /* Scene clock & environment inputs */
    int hour;           /* 0..23 */
    int minute;         /* 0..59 */
    float room_luma;    /* 0..1 */
    bool present;

    /* Continuous animation timers */
    float elapsed_s;
    float state_timer_s;
    float state_duration_s;
    float blink_timer_s;
    float blink_phase;  /* 0 = open, 1 = closed */
    float wave_linger_s;
    uint32_t state_cycle_idx;
} face_world_t;

void face_world_init(face_world_t *w);
void face_world_set_scene(face_world_t *w, face_world_scene_t scene);
void face_world_set_active(face_world_t *w, bool active);
void face_world_set_idle_mode(face_world_t *w, const char *idle_mode);
void face_world_set_companion_state(face_world_t *w, face_world_companion_state_t st);

face_world_scene_t face_world_scene_from_name(const char *name);
const char *face_world_scene_name(face_world_scene_t scene);
const char *face_world_companion_state_name(face_world_companion_state_t st);

/* Advance diorama animation, sky time, blinking, and automatic companion states. */
void face_world_tick(face_world_t *w, uint32_t dt_ms, int hour, int minute,
                     float room_luma, bool present);

/* Render full procedural RGB565 frame into fb (width x height, e.g. 1024x600). */
void face_world_draw(const face_world_t *w, uint16_t *fb, int width, int height);

/* Serialize current Desk World state to valid JSON. */
int face_world_status_json(const face_world_t *w, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
