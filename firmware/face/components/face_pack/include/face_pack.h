/*
 * face_pack: portable JSON face-pack loader, custom expression registry, and
 * keyframe animation player.
 *
 * Pure C99. Depends only on face_core and face_render so the exact same parser
 * and animation player run in host unit tests and on the ESP32-P4.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "face_core.h"
#include "face_render.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_PACK_MAX_EXPRS 24
#define FACE_PACK_MAX_ANIMS 16
#define FACE_PACK_MAX_STEPS 12
#define FACE_PACK_MAX_JSON  (48 * 1024)

typedef struct {
    char name[24];
    face_params_t pose;
    float settle_ms;
    float spring;
} face_pack_expr_t;

typedef struct {
    char expr[24];
    int has_pose;
    face_params_t pose;
    float settle_ms;
    float spring;
    float intensity;
    uint32_t hold_ms;
    float talk;
    int has_talk;
    float look_x;
    float look_y;
    int has_look;
    int blink;
} face_anim_step_t;

typedef struct {
    char name[24];
    int step_count;
    face_anim_step_t steps[FACE_PACK_MAX_STEPS];
    int default_loops;
} face_pack_anim_t;

typedef struct {
    int version;
    char id[32];
    char name[48];
    char author[32];
    char description[96];
    char default_mood[24];
    face_theme_t theme;
    int expr_count;
    face_pack_expr_t exprs[FACE_PACK_MAX_EXPRS];
    int anim_count;
    face_pack_anim_t anims[FACE_PACK_MAX_ANIMS];
} face_pack_t;

typedef struct {
    int active;
    char anim_name[24];
    int step_index;
    int loops_left; /* 0 = infinite loop */
    int infinite;
    int32_t step_left_ms;
} face_anim_player_t;

/* Initialize a pack with the classic yellow smiley theme and 8 built-in animations. */
void face_pack_init_default(face_pack_t *pack);

/* Parse a JSON face pack (starting from classic defaults, overriding only supplied fields).
 * Returns 0 on success, -1 on error (with a human-readable message in err_buf). */
int face_pack_parse_json(const char *json, size_t len, face_pack_t *out,
                         char *err_buf, size_t err_len);

/* Find a custom expression override by name (case-insensitive), or NULL. */
const face_pack_expr_t *face_pack_find_expr(const face_pack_t *pack, const char *name);

/* Find an animation by name (case-insensitive), or NULL. */
const face_pack_anim_t *face_pack_find_anim(const face_pack_t *pack, const char *name);

/* Serialize a concise JSON summary of the pack into out. Returns byte length or -1. */
int face_pack_summary_json(const face_pack_t *pack, char *out, size_t out_len);

/* Name helpers for theme enums. */
const char *face_head_shape_name(face_head_shape_t v);
const char *face_eye_style_name(face_eye_style_t v);
const char *face_mouth_style_name(face_mouth_style_t v);
const char *face_brow_style_name(face_brow_style_t v);
const char *face_bg_fx_name(face_bg_fx_t v);

/* Keyframe animation player helpers. */
void face_anim_player_init(face_anim_player_t *player);
int face_anim_player_start(face_anim_player_t *player, const face_pack_t *pack,
                           face_engine_t *engine, const char *name, int loops);
void face_anim_player_stop(face_anim_player_t *player, face_engine_t *engine);
/* Advance the active animation by dt_ms. Returns 1 if active, 0 if idle/finished. */
int face_anim_player_tick(face_anim_player_t *player, const face_pack_t *pack,
                          face_engine_t *engine, uint32_t dt_ms);

#ifdef __cplusplus
}
#endif
