/*
 * face_core: the face model and the expression engine. See face_core.h.
 */
#include "face_core.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* ---- small helpers ---- */

static float clampf(float value, float low, float high)
{
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

static float ease_out_cubic(float t)
{
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

/* 0 .. 1 with a smooth start and end. */
static float ease_in_out(float t)
{
    return t * t * (3.0f - 2.0f * t);
}

/* 0 .. 1 with a smooth end and, for spring > 0, a slight overshoot past 1. */
static float ease_spring(float t, float spring)
{
    const float u = t - 1.0f;
    const float s = 1.70158f * 3.0f * spring;
    return 1.0f + (s + 1.0f) * u * u * u + s * u * u;
}

static uint32_t random_next(face_engine_t *engine)
{
    /* xorshift32: small, fast, good enough for blinks and glances. */
    uint32_t x = engine->random;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    engine->random = x;
    return x;
}

static float random_between(face_engine_t *engine, float low, float high)
{
    return low + (high - low) * ((float)(random_next(engine) >> 8) / (float)0xFFFFFF);
}

/* ---- faces ---- */

void face_params_lerp(const face_params_t *a, const face_params_t *b, float t, face_params_t *out)
{
    for (int i = 0; i < FACE_PARAM_COUNT; i++) {
        float value = a->v[i] + (b->v[i] - a->v[i]) * t;
        if (i == FACE_MARK) {
            /* The mark is a choice, not a quantity: switch over halfway. */
            value = (t < 0.5f) ? a->v[i] : b->v[i];
        }
        out->v[i] = value;
    }
}

void face_params_build(const face_params_t *base, const face_set_t *changes, face_params_t *out)
{
    *out = *base;
    for (int i = 0; changes[i].param >= 0; i++) {
        if (changes[i].param < FACE_PARAM_COUNT) {
            out->v[changes[i].param] = changes[i].value;
        }
    }
    out->v[FACE_MARK] = floorf(out->v[FACE_MARK]);
}

/* ---- the expressions ---- */

static const face_set_t NEUTRAL[] = {
    { FACE_EYE_OPEN_L, 0.85f }, { FACE_EYE_OPEN_R, 0.85f }, { FACE_EYE_SCALE, 1.0f },
    { FACE_MOUTH_SMILE, 0.12f },
    FACE_SET_END,
};
static const face_set_t HAPPY[] = {
    { FACE_EYE_SQUINT, 0.55f }, { FACE_MOUTH_SMILE, 0.85f },
    { FACE_BROW_LIFT_L, 0.25f }, { FACE_BROW_LIFT_R, 0.25f }, { FACE_BLUSH, 0.25f },
    FACE_SET_END,
};
static const face_set_t JOY[] = {
    { FACE_EYE_SQUINT, 1.0f }, { FACE_MOUTH_SMILE, 1.0f }, { FACE_MOUTH_OPEN, 0.4f },
    { FACE_MOUTH_WIDE, 0.45f }, { FACE_BROW_LIFT_L, 0.45f }, { FACE_BROW_LIFT_R, 0.45f },
    { FACE_BLUSH, 0.5f }, { FACE_GLOW, 0.6f }, { FACE_OFFSET_Y, -0.02f },
    FACE_SET_END,
};
static const face_set_t SURPRISED[] = {
    { FACE_EYE_OPEN_L, 1.0f }, { FACE_EYE_OPEN_R, 1.0f }, { FACE_EYE_SCALE, 1.14f },
    { FACE_BROW_LIFT_L, 0.9f }, { FACE_BROW_LIFT_R, 0.9f }, { FACE_MOUTH_OPEN, 0.7f },
    { FACE_MOUTH_WIDE, -0.6f }, { FACE_MOUTH_SMILE, -0.25f }, { FACE_OFFSET_Y, -0.04f },
    { FACE_BLUSH, 0.1f }, { FACE_GLOW, 0.45f },
    FACE_SET_END,
};
static const face_set_t THINKING[] = {
    { FACE_LOOK_X, 0.65f }, { FACE_LOOK_Y, -0.75f }, { FACE_EYE_OPEN_L, 0.7f },
    { FACE_EYE_OPEN_R, 0.95f }, { FACE_BROW_TILT_R, 0.5f }, { FACE_BROW_LIFT_R, 0.55f },
    { FACE_BROW_LIFT_L, -0.1f }, { FACE_MOUTH_WIDE, -0.55f }, { FACE_MOUTH_SMILE, -0.15f },
    { FACE_MOUTH_OPEN, 0.05f }, { FACE_TILT, 0.06f }, { FACE_OFFSET_X, 0.03f },
    FACE_SET_END,
};
static const face_set_t CURIOUS[] = {
    { FACE_LOOK_X, 0.7f }, { FACE_LOOK_Y, -0.25f }, { FACE_BROW_TILT_L, 0.5f },
    { FACE_BROW_LIFT_L, 0.6f }, { FACE_BROW_LIFT_R, -0.15f }, { FACE_MOUTH_SMILE, 0.25f },
    { FACE_MOUTH_WIDE, -0.25f }, { FACE_TILT, 0.1f }, { FACE_EYE_OPEN_L, 0.95f },
    FACE_SET_END,
};
static const face_set_t CONFUSED[] = {
    { FACE_LOOK_X, -0.45f }, { FACE_LOOK_Y, 0.2f }, { FACE_BROW_TILT_L, 0.6f },
    { FACE_BROW_TILT_R, -0.45f }, { FACE_BROW_LIFT_L, 0.5f }, { FACE_BROW_LIFT_R, -0.35f },
    { FACE_MOUTH_SMILE, -0.1f }, { FACE_MOUTH_WIDE, -0.2f }, { FACE_TILT, -0.1f },
    { FACE_MARK, FACE_MARK_QUESTION }, { FACE_MARK_ALPHA, 0.85f },
    FACE_SET_END,
};
static const face_set_t SAD[] = {
    { FACE_BROW_TILT_L, 0.9f }, { FACE_BROW_TILT_R, 0.9f }, { FACE_BROW_LIFT_L, 0.3f },
    { FACE_BROW_LIFT_R, 0.3f }, { FACE_EYE_OPEN_L, 0.6f }, { FACE_EYE_OPEN_R, 0.6f },
    { FACE_MOUTH_SMILE, -0.75f }, { FACE_LOOK_Y, 0.3f }, { FACE_MOUTH_WIDE, -0.2f },
    FACE_SET_END,
};
static const face_set_t CRYING[] = {
    { FACE_BROW_TILT_L, 1.0f }, { FACE_BROW_TILT_R, 1.0f }, { FACE_BROW_LIFT_L, 0.4f },
    { FACE_BROW_LIFT_R, 0.4f }, { FACE_EYE_OPEN_L, 0.45f }, { FACE_EYE_OPEN_R, 0.45f },
    { FACE_MOUTH_SMILE, -0.7f }, { FACE_MOUTH_OPEN, 0.3f }, { FACE_LOOK_Y, 0.35f },
    { FACE_MARK, FACE_MARK_TEAR }, { FACE_MARK_ALPHA, 1.0f }, { FACE_BLUSH, 0.3f },
    FACE_SET_END,
};
static const face_set_t ANGRY[] = {
    { FACE_BROW_TILT_L, -0.95f }, { FACE_BROW_TILT_R, -0.95f }, { FACE_BROW_LIFT_L, -0.6f },
    { FACE_BROW_LIFT_R, -0.6f }, { FACE_EYE_OPEN_L, 0.6f }, { FACE_EYE_OPEN_R, 0.6f },
    { FACE_MOUTH_SMILE, -0.85f }, { FACE_LOOK_Y, -0.1f }, { FACE_MARK, FACE_MARK_ANGER },
    { FACE_MARK_ALPHA, 0.9f }, { FACE_OFFSET_Y, 0.015f }, { FACE_BLUSH, 0.15f },
    FACE_SET_END,
};
static const face_set_t SLEEPY[] = {
    { FACE_EYE_OPEN_L, 0.22f }, { FACE_EYE_OPEN_R, 0.22f }, { FACE_BROW_LIFT_L, -0.3f },
    { FACE_BROW_LIFT_R, -0.3f }, { FACE_MOUTH_SMILE, 0.05f }, { FACE_LOOK_Y, 0.35f },
    { FACE_TILT, 0.14f }, { FACE_MARK, FACE_MARK_ZZZ }, { FACE_MARK_ALPHA, 0.8f },
    { FACE_OFFSET_Y, 0.03f },
    FACE_SET_END,
};
static const face_set_t LOVE[] = {
    { FACE_EYE_SQUINT, 0.2f }, { FACE_MOUTH_SMILE, 0.9f }, { FACE_BLUSH, 0.8f },
    { FACE_BROW_LIFT_L, 0.4f }, { FACE_BROW_LIFT_R, 0.4f }, { FACE_MARK, FACE_MARK_HEARTS },
    { FACE_MARK_ALPHA, 1.0f }, { FACE_GLOW, 0.8f },
    FACE_SET_END,
};
static const face_set_t MISCHIEVOUS[] = {
    { FACE_EYE_OPEN_R, 0.12f }, { FACE_EYE_SQUINT, 0.15f }, { FACE_MOUTH_SMILE, 0.7f },
    { FACE_BROW_LIFT_R, 0.5f }, { FACE_LOOK_X, 0.25f }, { FACE_BLUSH, 0.2f },
    { FACE_OFFSET_X, -0.02f },
    FACE_SET_END,
};
static const face_set_t UNAMUSED[] = {
    { FACE_EYE_OPEN_L, 0.45f }, { FACE_EYE_OPEN_R, 0.45f }, { FACE_MOUTH_SMILE, -0.25f },
    { FACE_BROW_LIFT_L, -0.35f }, { FACE_BROW_LIFT_R, -0.35f }, { FACE_BROW_TILT_L, -0.1f },
    { FACE_BROW_TILT_R, -0.1f }, { FACE_LOOK_X, -0.55f },
    FACE_SET_END,
};
static const face_set_t STARSTRUCK[] = {
    { FACE_EYE_OPEN_L, 1.0f }, { FACE_EYE_OPEN_R, 1.0f }, { FACE_EYE_SCALE, 1.15f },
    { FACE_BROW_LIFT_L, 0.8f }, { FACE_BROW_LIFT_R, 0.8f }, { FACE_MOUTH_SMILE, 0.8f },
    { FACE_MOUTH_OPEN, 0.5f }, { FACE_MARK, FACE_MARK_STARS }, { FACE_MARK_ALPHA, 1.0f },
    { FACE_GLOW, 1.0f }, { FACE_BLUSH, 0.4f },
    FACE_SET_END,
};

typedef struct {
    const char *name;
    const face_set_t *changes;
    float settle_ms;
    float spring;
} face_definition_t;

static const face_definition_t DEFINITIONS[] = {
    { "neutral", NEUTRAL, 400.0f, 0.0f },
    { "happy", HAPPY, 350.0f, 0.15f },
    { "joy", JOY, 450.0f, 0.5f },
    { "surprised", SURPRISED, 140.0f, 0.9f },
    { "thinking", THINKING, 500.0f, 0.0f },
    { "curious", CURIOUS, 400.0f, 0.3f },
    { "confused", CONFUSED, 400.0f, 0.2f },
    { "sad", SAD, 600.0f, 0.0f },
    { "crying", CRYING, 600.0f, 0.0f },
    { "angry", ANGRY, 220.0f, 0.6f },
    { "sleepy", SLEEPY, 900.0f, 0.0f },
    { "love", LOVE, 400.0f, 0.4f },
    { "mischievous", MISCHIEVOUS, 300.0f, 0.35f },
    { "unamused", UNAMUSED, 500.0f, 0.0f },
    { "starstruck", STARSTRUCK, 300.0f, 0.7f },
};

#define DEFINITION_COUNT ((int)(sizeof(DEFINITIONS) / sizeof(DEFINITIONS[0])))

/* The finished expressions, built once from the definitions. */
static face_expression_t s_expressions[DEFINITION_COUNT];
static int s_built = 0;

static void build_expressions(void)
{
    if (s_built) {
        return;
    }
    face_params_t neutral = { 0 };
    face_params_build(&neutral, NEUTRAL, &neutral);
    for (int i = 0; i < DEFINITION_COUNT; i++) {
        s_expressions[i].name = DEFINITIONS[i].name;
        face_params_build(&neutral, DEFINITIONS[i].changes, &s_expressions[i].pose);
        s_expressions[i].settle_ms = DEFINITIONS[i].settle_ms;
        s_expressions[i].spring = DEFINITIONS[i].spring;
    }
    s_built = 1;
}

int face_expression_count(void)
{
    build_expressions();
    return DEFINITION_COUNT;
}

const char *face_expression_name(int index)
{
    build_expressions();
    return (index >= 0 && index < DEFINITION_COUNT) ? DEFINITIONS[index].name : "";
}

const face_expression_t *face_expression_get(int index)
{
    build_expressions();
    return (index >= 0 && index < DEFINITION_COUNT) ? &s_expressions[index] : NULL;
}

static int str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static const char *find_expression_alias(const char *name)
{
    static const struct {
        const char *alias;
        const char *target;
    } ALIASES[] = {
        { "excited", "joy" },
        { "annoyed", "unamused" },
        { "shy", "happy" },
        { "proud", "joy" },
        { "worried", "sad" },
        { "wink", "mischievous" },
        { "shocked", "surprised" },
        { "bored", "unamused" },
    };
    for (size_t i = 0; i < sizeof(ALIASES) / sizeof(ALIASES[0]); i++) {
        if (str_eq_ci(name, ALIASES[i].alias)) {
            return ALIASES[i].target;
        }
    }
    return NULL;
}

int face_param_index_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return -1;
    }
    static const struct {
        const char *name;
        int idx;
    } PARAMS[] = {
        { "eye_open_l", FACE_EYE_OPEN_L },
        { "eye_open_r", FACE_EYE_OPEN_R },
        { "eye_squint", FACE_EYE_SQUINT },
        { "squint", FACE_EYE_SQUINT },
        { "look_x", FACE_LOOK_X },
        { "look_y", FACE_LOOK_Y },
        { "eye_scale", FACE_EYE_SCALE },
        { "brow_lift_l", FACE_BROW_LIFT_L },
        { "brow_lift_r", FACE_BROW_LIFT_R },
        { "brow_tilt_l", FACE_BROW_TILT_L },
        { "brow_tilt_r", FACE_BROW_TILT_R },
        { "mouth_smile", FACE_MOUTH_SMILE },
        { "smile", FACE_MOUTH_SMILE },
        { "mouth_open", FACE_MOUTH_OPEN },
        { "mouth_wide", FACE_MOUTH_WIDE },
        { "blush", FACE_BLUSH },
        { "offset_x", FACE_OFFSET_X },
        { "offset_y", FACE_OFFSET_Y },
        { "tilt", FACE_TILT },
        { "mark", FACE_MARK },
        { "mark_alpha", FACE_MARK_ALPHA },
        { "glow", FACE_GLOW },
    };
    for (size_t i = 0; i < sizeof(PARAMS) / sizeof(PARAMS[0]); i++) {
        if (str_eq_ci(name, PARAMS[i].name)) {
            return PARAMS[i].idx;
        }
    }
    return -1;
}

int face_mark_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return FACE_MARK_NONE;
    }
    static const struct {
        const char *name;
        int mark;
    } MARKS[] = {
        { "none", FACE_MARK_NONE },
        { "sweat", FACE_MARK_SWEAT },
        { "anger", FACE_MARK_ANGER },
        { "question", FACE_MARK_QUESTION },
        { "zzz", FACE_MARK_ZZZ },
        { "tear", FACE_MARK_TEAR },
        { "hearts", FACE_MARK_HEARTS },
        { "stars", FACE_MARK_STARS },
    };
    for (size_t i = 0; i < sizeof(MARKS) / sizeof(MARKS[0]); i++) {
        if (str_eq_ci(name, MARKS[i].name)) {
            return MARKS[i].mark;
        }
    }
    return -1;
}

const face_expression_t *face_expression_find(const char *name)
{
    build_expressions();
    if (name == NULL) {
        return NULL;
    }
    for (int i = 0; i < DEFINITION_COUNT; i++) {
        if (str_eq_ci(DEFINITIONS[i].name, name)) {
            return &s_expressions[i];
        }
    }
    const char *alias = find_expression_alias(name);
    if (alias != NULL) {
        for (int i = 0; i < DEFINITION_COUNT; i++) {
            if (strcmp(DEFINITIONS[i].name, alias) == 0) {
                return &s_expressions[i];
            }
        }
    }
    return NULL;
}

/* ---- the engine ---- */

static void copy_name(char *destination, const char *source)
{
    snprintf(destination, sizeof(((face_engine_t *)0)->mood), "%s", source ? source : "");
}

static void start_move_to(face_engine_t *engine, const face_params_t *target, float settle_ms,
                          float spring);

static void current_mood_target(const face_engine_t *engine, face_params_t *out, float *settle_ms,
                                float *spring)
{
    if (engine->has_mood_pose) {
        *out = engine->mood_pose;
        if (settle_ms) *settle_ms = engine->mood_settle_ms;
        if (spring) *spring = engine->mood_spring;
        return;
    }
    const face_expression_t *mood = face_expression_find(engine->mood);
    if (mood != NULL) {
        *out = mood->pose;
        if (settle_ms) *settle_ms = mood->settle_ms;
        if (spring) *spring = mood->spring;
    } else {
        *out = engine->pose;
        if (settle_ms) *settle_ms = 350.0f;
        if (spring) *spring = 0.0f;
    }
}

/* Blend a pose with the mood, as the intensity asks. */
static void blended_pose_target(const face_engine_t *engine, const face_params_t *pose,
                                float intensity, face_params_t *out)
{
    if (intensity >= 1.0f) {
        *out = *pose;
    } else {
        face_params_t mood_pose;
        current_mood_target(engine, &mood_pose, NULL, NULL);
        face_params_lerp(&mood_pose, pose, intensity, out);
    }
}

static void start_move_to(face_engine_t *engine, const face_params_t *target, float settle_ms,
                          float spring)
{
    engine->from = engine->pose;
    engine->target = *target;
    engine->progress = 0.0f;
    engine->duration_ms = (settle_ms > 1.0f) ? settle_ms : 1.0f;
    engine->spring = spring;
}

void face_engine_init(face_engine_t *engine, uint32_t random_seed)
{
    memset(engine, 0, sizeof(*engine));
    engine->random = random_seed ? random_seed : 0x9E3779B9u;
    copy_name(engine->mood, "neutral");
    engine->reaction[0] = '\0';
    const face_expression_t *neutral = face_expression_find("neutral");
    engine->pose = neutral->pose;
    engine->from = neutral->pose;
    engine->target = neutral->pose;
    engine->mood_pose = neutral->pose;
    engine->mood_settle_ms = neutral->settle_ms;
    engine->mood_spring = neutral->spring;
    engine->has_mood_pose = 1;
    engine->progress = 1.0f;
    engine->duration_ms = 1.0f;
    engine->blink_phase_ms = -1;
    engine->blink_next_ms = 2500;
    engine->glance_next_ms = 1500;
}

int face_express_pose(face_engine_t *engine, const char *name, const face_params_t *pose,
                      float settle_ms, float spring, float intensity, uint32_t hold_ms)
{
    if (engine == NULL || pose == NULL) {
        return -1;
    }
    intensity = clampf(intensity, 0.0f, 1.0f);
    face_params_t target;
    blended_pose_target(engine, pose, intensity, &target);
    start_move_to(engine, &target, settle_ms, spring);
    copy_name(engine->reaction, (name && name[0]) ? name : "custom");
    engine->reaction_left_ms = (hold_ms > 86400000u) ? 86400000 : (int32_t)hold_ms;
    engine->intensity = intensity;
    return 0;
}

int face_express(face_engine_t *engine, const char *name, float intensity, uint32_t hold_ms)
{
    const face_expression_t *expression = face_expression_find(name);
    if (expression == NULL) {
        return -1;
    }
    return face_express_pose(engine, expression->name, &expression->pose, expression->settle_ms,
                             expression->spring, intensity, hold_ms);
}

int face_set_mood_pose(face_engine_t *engine, const char *name, const face_params_t *pose,
                       float settle_ms, float spring)
{
    if (engine == NULL || pose == NULL) {
        return -1;
    }
    copy_name(engine->mood, (name && name[0]) ? name : "neutral");
    engine->mood_pose = *pose;
    engine->mood_settle_ms = (settle_ms > 1.0f) ? settle_ms : 350.0f;
    engine->mood_spring = spring;
    engine->has_mood_pose = 1;
    if (engine->reaction[0] == '\0') {
        start_move_to(engine, &engine->mood_pose, engine->mood_settle_ms, engine->mood_spring);
    }
    return 0;
}

int face_set_mood(face_engine_t *engine, const char *name)
{
    const face_expression_t *expression = face_expression_find(name);
    if (expression == NULL) {
        return -1;
    }
    return face_set_mood_pose(engine, expression->name, &expression->pose, expression->settle_ms,
                              expression->spring);
}

void face_set_talk(face_engine_t *engine, float level)
{
    engine->talk_target = clampf(level, 0.0f, 1.0f);
}

void face_look(face_engine_t *engine, float x, float y)
{
    engine->glance_target_x = clampf(x, -1.0f, 1.0f);
    engine->glance_target_y = clampf(y, -1.0f, 1.0f);
    engine->look_hold_ms = 2500;
    engine->glance_next_ms = 2500; /* keep looking there for a while */
}

void face_look_release(face_engine_t *engine)
{
    if (engine == NULL) {
        return;
    }
    engine->look_hold_ms = 0;
    engine->glance_target_x = 0.0f;
    engine->glance_target_y = 0.0f;
    engine->glance_next_ms = 2000;
}

const char *face_state(const face_engine_t *engine)
{
    return engine->reaction;
}

void face_blink_now(face_engine_t *engine)
{
    if (engine->blink_phase_ms < 0) {
        engine->blink_next_ms = 0;
    }
}

/* One smoothing factor per call: how much of the difference to close. */
static float smooth_factor(uint32_t dt_ms, float time_constant_ms)
{
    if (time_constant_ms <= 0.0f) {
        return 1.0f;
    }
    return 1.0f - expf(-(float)dt_ms / time_constant_ms);
}

void face_tick(face_engine_t *engine, uint32_t dt_ms, face_params_t *out)
{
    const float dt = (float)dt_ms;

    /* 1. A reaction that has run its course gives way to the mood. */
    if (engine->reaction[0] != '\0' && engine->reaction_left_ms > 0) {
        engine->reaction_left_ms -= (int32_t)dt_ms;
        if (engine->reaction_left_ms <= 0) {
            face_params_t mood_pose;
            float mood_settle = 350.0f;
            float mood_spring = 0.0f;
            current_mood_target(engine, &mood_pose, &mood_settle, &mood_spring);
            engine->reaction[0] = '\0';
            start_move_to(engine, &mood_pose, mood_settle, mood_spring);
        }
    }

    /* 2. Move towards the target. */
    if (engine->progress < 1.0f && engine->duration_ms > 0.0f) {
        engine->progress += dt / engine->duration_ms;
        if (engine->progress > 1.0f) {
            engine->progress = 1.0f;
        }
        const float t = (engine->spring > 0.0f) ? ease_spring(engine->progress, engine->spring)
                                                : ease_in_out(engine->progress);
        face_params_lerp(&engine->from, &engine->target, t, &engine->pose);
        if (engine->progress >= 1.0f) {
            engine->pose = engine->target;
        }
    }

    *out = engine->pose;

    /* 3. Blink now and then. */
    if (engine->blink_phase_ms >= 0) {
        engine->blink_phase_ms += (int32_t)dt_ms;
        const float t = (float)engine->blink_phase_ms / 150.0f; /* a blink lasts 150 ms */
        if (t >= 1.0f) {
            engine->blink = 0.0f;
            engine->blink_phase_ms = -1;
            engine->blink_next_ms = (int32_t)random_between(engine, 2500.0f, 6000.0f);
        } else if (t < 0.4f) {
            engine->blink = ease_out_cubic(t / 0.4f);
        } else {
            engine->blink = 1.0f - ease_out_cubic((t - 0.4f) / 0.6f);
        }
    } else {
        engine->blink_next_ms -= (int32_t)dt_ms;
        if (engine->blink_next_ms <= 0) {
            engine->blink_phase_ms = 0;
        }
    }
    const float eyes_open = 1.0f - engine->blink;
    out->v[FACE_EYE_OPEN_L] = clampf(out->v[FACE_EYE_OPEN_L] * eyes_open, 0.0f, 1.0f);
    out->v[FACE_EYE_OPEN_R] = clampf(out->v[FACE_EYE_OPEN_R] * eyes_open, 0.0f, 1.0f);

    /* 4. Glance around a little, or lock onto an explicit face_look() target. */
    float glance_step;
    if (engine->look_hold_ms > 0) {
        engine->look_hold_ms -= (int32_t)dt_ms;
        if (engine->look_hold_ms <= 0) {
            engine->look_hold_ms = 0;
            engine->glance_target_x = 0.0f;
            engine->glance_target_y = 0.0f;
            engine->glance_next_ms = (int32_t)random_between(engine, 1200.0f, 3000.0f);
        }
        engine->look_override += (1.0f - engine->look_override) * smooth_factor(dt_ms, 28.0f);
        glance_step = smooth_factor(dt_ms, 28.0f);
    } else {
        engine->look_override += (0.0f - engine->look_override) * smooth_factor(dt_ms, 130.0f);
        engine->glance_next_ms -= (int32_t)dt_ms;
        if (engine->glance_next_ms <= 0) {
            engine->glance_target_x = random_between(engine, -0.16f, 0.16f);
            engine->glance_target_y = random_between(engine, -0.1f, 0.12f);
            engine->glance_next_ms = (int32_t)random_between(engine, 1200.0f, 4500.0f);
        }
        glance_step = smooth_factor(dt_ms, 90.0f);
    }
    engine->glance_x += (engine->glance_target_x - engine->glance_x) * glance_step;
    engine->glance_y += (engine->glance_target_y - engine->glance_y) * glance_step;
    const float ov = engine->look_override;
    const float idle_x = clampf(out->v[FACE_LOOK_X] + engine->glance_x * (1.0f - ov), -1.0f, 1.0f);
    const float idle_y = clampf(out->v[FACE_LOOK_Y] + engine->glance_y * (1.0f - ov), -1.0f, 1.0f);
    out->v[FACE_LOOK_X] = clampf(idle_x + (engine->glance_x - idle_x) * ov, -1.0f, 1.0f);
    out->v[FACE_LOOK_Y] = clampf(idle_y + (engine->glance_y - idle_y) * ov, -1.0f, 1.0f);

    /* 5. Speak: the mouth opens and closes in an uneven rhythm. */
    const float talk_step = smooth_factor(dt_ms, 60.0f);
    engine->talk += (engine->talk_target - engine->talk) * talk_step;
    engine->talk_phase += dt * 0.001f * 2.0f * 3.14159265f * 7.5f;
    if (engine->talk > 0.01f) {
        const float fast = 0.5f + 0.5f * sinf(engine->talk_phase);
        const float slow = 0.6f + 0.4f * sinf(engine->talk_phase * 0.31f + 1.0f);
        const float mouth = engine->talk * (0.2f + 0.8f * fast) * slow;
        if (mouth > out->v[FACE_MOUTH_OPEN]) {
            out->v[FACE_MOUTH_OPEN] = mouth;
        }
    }

    /* 6. Breathe: a slow, small movement of the whole face. */
    engine->breath_phase += dt * 0.001f * 2.0f * 3.14159265f / 4200.0f;
    out->v[FACE_OFFSET_Y] += 0.004f * sinf(engine->breath_phase);
}
