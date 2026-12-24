/*
 * face_core: the face model and the expression engine.
 *
 * Portable C99. No dependency on the board, so the same code runs in tests on
 * a computer and in the firmware.
 *
 * A face at one moment is described by a fixed set of numbers (face_params_t).
 * An expression is a named set of target numbers. The engine moves smoothly
 * from the numbers shown now to the numbers wanted, and adds blinking,
 * glancing, breathing and mouth movement on top.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The numbers that describe a face. Indices into face_params_t.v. */
enum {
    FACE_EYE_OPEN_L,    /* 0 closed .. 1 wide open (left eye, as seen by the viewer) */
    FACE_EYE_OPEN_R,
    FACE_EYE_SQUINT,    /* 0 round eyes .. 1 happy crescents */
    FACE_LOOK_X,        /* -1 .. 1, where the eyes look */
    FACE_LOOK_Y,
    FACE_EYE_SCALE,     /* around 1.0 */
    FACE_BROW_LIFT_L,   /* -1 lowered .. 1 raised */
    FACE_BROW_LIFT_R,
    FACE_BROW_TILT_L,   /* -1 inner end down (angry) .. 1 inner end up (worried) */
    FACE_BROW_TILT_R,
    FACE_MOUTH_SMILE,   /* -1 strong frown .. 1 broad smile */
    FACE_MOUTH_OPEN,    /* 0 closed .. 1 wide open */
    FACE_MOUTH_WIDE,    /* -1 small .. 1 wide */
    FACE_BLUSH,         /* 0 .. 1 */
    FACE_OFFSET_X,      /* whole-face shift, in units of the face radius */
    FACE_OFFSET_Y,
    FACE_TILT,          /* whole-face rotation in radians */
    FACE_MARK,          /* one of FACE_MARK_* below */
    FACE_MARK_ALPHA,    /* 0 .. 1, how strongly the mark is drawn */
    FACE_GLOW,          /* 0 .. 1, colour accent behind the face */
    FACE_PARAM_COUNT
};

typedef struct {
    float v[FACE_PARAM_COUNT];
} face_params_t;

/* Symbols drawn next to or instead of the face. */
enum {
    FACE_MARK_NONE = 0,
    FACE_MARK_SWEAT,    /* a drop at the top right: relief or effort */
    FACE_MARK_ANGER,    /* the cross of lines at the top left */
    FACE_MARK_QUESTION, /* a question mark at the top right */
    FACE_MARK_ZZZ,      /* three letters growing in size at the top right */
    FACE_MARK_TEAR,     /* a drop below the left eye */
    FACE_MARK_HEARTS,   /* hearts instead of the eyes */
    FACE_MARK_STARS,    /* stars instead of the eyes */
    FACE_MARK_COUNT
};

typedef struct {
    const char *name;
    face_params_t pose;
    float settle_ms; /* how long a move into this expression takes */
    float spring;    /* 0 plain .. 1 springy, with a slight overshoot */
} face_expression_t;

typedef struct {
    int param;
    float value;
} face_set_t;

#define FACE_SET_END \
    { -1, 0.0f }

/* Interpolate between two faces: t = 0 gives a, t = 1 gives b. */
void face_params_lerp(const face_params_t *a, const face_params_t *b, float t, face_params_t *out);

/* Build a face from a base (usually face_expression_pose("neutral")) plus changes. */
void face_params_build(const face_params_t *base, const face_set_t *changes, face_params_t *out);

/* The expressions the engine knows. */
int face_expression_count(void);
const char *face_expression_name(int index);
const face_expression_t *face_expression_get(int index);
const face_expression_t *face_expression_find(const char *name);

/* Resolve a parameter name (e.g. "eye_open_l", "smile") to its FACE_* index, or -1. */
int face_param_index_from_name(const char *name);

/* Resolve a mark name ("none", "sweat", "anger", "question", "zzz", "tear", "hearts", "stars")
 * to its FACE_MARK_* value, or -1. */
int face_mark_from_name(const char *name);

/* ---- the engine ---- */

typedef struct {
    face_params_t pose;     /* the face shown now, before blinking and the other overlays */
    face_params_t from;     /* start of the current move */
    face_params_t target;   /* end of the current move */
    float progress;         /* 0 .. 1 through the current move */
    float duration_ms;
    float spring;

    char mood[24];          /* the expression returned to when a reaction ends */
    face_params_t mood_pose;
    float mood_settle_ms;
    float mood_spring;
    int has_mood_pose;
    char reaction[24];      /* the current reaction, or "" */
    int32_t reaction_left_ms;
    float intensity;        /* 0 .. 1 how strongly the reaction is shown */

    float blink;            /* 0 eyes open .. 1 eyes closed */
    int32_t blink_phase_ms; /* -1 when not blinking, else time since the blink began */
    int32_t blink_next_ms;  /* time until the next blink */

    float glance_x, glance_y;       /* small random eye movements, smoothed */
    float glance_target_x, glance_target_y;
    int32_t glance_next_ms;
    float look_override;            /* 0 = expression+glance, 1 = explicit face_look target */
    int32_t look_hold_ms;           /* time remaining before releasing explicit look */

    float talk;            /* 0 .. 1, smoothed, set with face_set_talk */
    float talk_target;
    float talk_phase;      /* for the mouth movement, radians */

    float breath_phase;    /* radians */

    uint32_t random;       /* state of the random generator; set before face_engine_init for a fixed sequence */
} face_engine_t;

/* Start with a neutral face. The random generator is seeded with the given value. */
void face_engine_init(face_engine_t *engine, uint32_t random_seed);

/* Show an expression on top of the mood. intensity 0..1 blends it with the
 * mood. hold_ms is how long it stays; 0 means until something else is asked.
 * Returns 0, or -1 if there is no expression of that name. */
int face_express(face_engine_t *engine, const char *name, float intensity, uint32_t hold_ms);

/* Show an arbitrary pose on top of the mood (used for custom packs and animations). */
int face_express_pose(face_engine_t *engine, const char *name, const face_params_t *pose,
                      float settle_ms, float spring, float intensity, uint32_t hold_ms);

/* Change the mood: the face a reaction ends in. */
int face_set_mood(face_engine_t *engine, const char *name);

/* Change the mood to an arbitrary pose (used for custom packs). */
int face_set_mood_pose(face_engine_t *engine, const char *name, const face_params_t *pose,
                       float settle_ms, float spring);

/* Let the mouth move as if speaking. level 0 .. 1. */
void face_set_talk(face_engine_t *engine, float level);

/* Look somewhere without changing expression. x and y in -1 .. 1. */
void face_look(face_engine_t *engine, float x, float y);

/* Release an active face_look() target so eyes glide smoothly back to center/mood. */
void face_look_release(face_engine_t *engine);

/* Blink at the next tick. */
void face_blink_now(face_engine_t *engine);

/* Advance the engine by dt_ms and write the face to show into out. */
void face_tick(face_engine_t *engine, uint32_t dt_ms, face_params_t *out);

/* What the engine is showing: 0 = mood only, otherwise the reaction's name. */
const char *face_state(const face_engine_t *engine);

#ifdef __cplusplus
}
#endif
