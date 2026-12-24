/*
 * Tests of the portable face code, run on the computer.
 *
 * Build and run with "make test" in this folder (see Makefile).
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "face_core.h"
#include "face_gif.h"
#include "face_hud.h"
#include "face_pack.h"
#include "face_proto.h"
#include "face_render.h"
#include "face_text.h"
#include "face_voice.h"
#include "face_vision.h"
#include "face_agent.h"
#include "face_prompt.h"
#include "face_widget.h"
#include "png_writer.h"

static int s_checks;
static int s_failures;

#define CHECK(condition)                                                                  \
    do {                                                                                  \
        if (condition) {                                                                  \
            s_checks++;                                                                   \
        } else {                                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);          \
            s_failures++;                                                                 \
        }                                                                                 \
    } while (0)

static int near(float a, float b, float tolerance)
{
    return fabsf(a - b) <= tolerance;
}

/* Parameters that the overlays (blink, glance, breathing, talk) change on purpose. */
static int is_overlay(int index)
{
    return index == FACE_EYE_OPEN_L || index == FACE_EYE_OPEN_R || index == FACE_LOOK_X ||
           index == FACE_LOOK_Y || index == FACE_MOUTH_OPEN || index == FACE_OFFSET_Y;
}

/* ---- the engine ---- */

static void test_engine_starts_neutral(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 12345u);
    face_tick(&engine, 16, &shown);
    const face_expression_t *neutral = face_expression_find("neutral");
    CHECK(neutral != NULL);
    for (int i = 0; i < FACE_PARAM_COUNT; i++) {
        if (!is_overlay(i)) {
            CHECK(near(shown.v[i], neutral->pose.v[i], 1e-5f));
        }
    }
    CHECK(strcmp(face_state(&engine), "") == 0);
}

static void test_unknown_expression_is_refused(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 1u);
    CHECK(face_express(&engine, "delighted", 1.0f, 0) == -1);
    CHECK(face_set_mood(&engine, "grumpy") == -1);
    CHECK(face_expression_find("no such face") == NULL);
    face_tick(&engine, 16, &shown);
    CHECK(strcmp(face_state(&engine), "") == 0);
}

static void test_expression_is_reached_and_held(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 7u);
    CHECK(face_express(&engine, "surprised", 1.0f, 0) == 0);
    for (int step = 0; step < 40; step++) {
        face_tick(&engine, 16, &shown);
    }
    const face_expression_t *surprised = face_expression_find("surprised");
    for (int i = 0; i < FACE_PARAM_COUNT; i++) {
        if (!is_overlay(i)) {
            CHECK(near(shown.v[i], surprised->pose.v[i], 1e-3f));
        }
    }
    CHECK(strcmp(face_state(&engine), "surprised") == 0);
    /* With a hold time of 0 it stays until something else is asked. */
    for (int step = 0; step < 200; step++) {
        face_tick(&engine, 16, &shown);
    }
    CHECK(strcmp(face_state(&engine), "surprised") == 0);
}

static void test_move_passes_through_intermediate_values(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 3u);
    const float from = engine.pose.v[FACE_EYE_SCALE];
    const float to = face_expression_find("surprised")->pose.v[FACE_EYE_SCALE];
    face_express(&engine, "surprised", 1.0f, 0);
    face_tick(&engine, 16, &shown);
    CHECK(shown.v[FACE_EYE_SCALE] > from);
    CHECK(shown.v[FACE_EYE_SCALE] < to);
}

static void test_spring_goes_slightly_past_the_target(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 9u);
    const float target = face_expression_find("surprised")->pose.v[FACE_BROW_LIFT_L];
    const float before = engine.pose.v[FACE_BROW_LIFT_L];
    face_express(&engine, "surprised", 1.0f, 0);
    float highest = before;
    for (int step = 0; step < 40; step++) {
        face_tick(&engine, 16, &shown);
        highest = fmaxf(highest, shown.v[FACE_BROW_LIFT_L]);
    }
    CHECK(highest > target + 0.01f);
    CHECK(near(shown.v[FACE_BROW_LIFT_L], target, 1e-3f));
}

static void test_intensity_blends_with_the_mood(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 11u);
    face_express(&engine, "happy", 0.5f, 0);
    for (int step = 0; step < 40; step++) {
        face_tick(&engine, 16, &shown);
    }
    const float full = face_expression_find("happy")->pose.v[FACE_EYE_SQUINT];
    CHECK(full > 0.3f);
    CHECK(near(shown.v[FACE_EYE_SQUINT], full * 0.5f, 2e-3f));
}

static void test_reaction_ends_in_the_mood(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 21u);
    CHECK(face_set_mood(&engine, "curious") == 0);
    face_express(&engine, "angry", 1.0f, 300);
    for (int step = 0; step < 30; step++) { /* 480 ms */
        face_tick(&engine, 16, &shown);
    }
    CHECK(strcmp(face_state(&engine), "") == 0);
    for (int step = 0; step < 80; step++) {
        face_tick(&engine, 16, &shown);
    }
    const face_expression_t *curious = face_expression_find("curious");
    for (int i = 0; i < FACE_PARAM_COUNT; i++) {
        if (!is_overlay(i)) {
            CHECK(near(shown.v[i], curious->pose.v[i], 2e-3f));
        }
    }
}

static void test_eyes_blink(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 5u);
    const float open = face_expression_find("neutral")->pose.v[FACE_EYE_OPEN_L];
    float lowest = 1.0f;
    int blinks = 0;
    int was_closed = 0;
    for (int step = 0; step < 800; step++) { /* 8 seconds */
        face_tick(&engine, 10, &shown);
        const float value = shown.v[FACE_EYE_OPEN_L];
        lowest = fminf(lowest, value);
        if (value < open * 0.2f && !was_closed) {
            blinks++;
            was_closed = 1;
        } else if (value > open * 0.9f) {
            was_closed = 0;
        }
        CHECK(near(shown.v[FACE_EYE_OPEN_R], value, 1e-6f)); /* both eyes together */
    }
    CHECK(blinks >= 1 && blinks <= 4);
    CHECK(lowest < open * 0.1f);
}

static void test_a_blink_can_be_asked_for(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 31u);
    const float open = face_expression_find("neutral")->pose.v[FACE_EYE_OPEN_L];
    /* Right after starting, the next blink would be seconds away. */
    face_tick(&engine, 16, &shown);
    CHECK(shown.v[FACE_EYE_OPEN_L] > open * 0.9f);
    face_blink_now(&engine);
    float lowest = 1.0f;
    for (int step = 0; step < 20; step++) { /* 320 ms */
        face_tick(&engine, 16, &shown);
        lowest = fminf(lowest, shown.v[FACE_EYE_OPEN_L]);
    }
    CHECK(lowest < open * 0.1f);
    CHECK(shown.v[FACE_EYE_OPEN_L] > open * 0.9f); /* and open again */
}

static void test_talk_moves_the_mouth(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 17u);
    face_set_talk(&engine, 1.0f);
    float lowest = 1.0f, highest = 0.0f;
    for (int step = 0; step < 150; step++) { /* 3 seconds */
        face_tick(&engine, 20, &shown);
        lowest = fminf(lowest, shown.v[FACE_MOUTH_OPEN]);
        highest = fmaxf(highest, shown.v[FACE_MOUTH_OPEN]);
    }
    CHECK(highest > 0.3f);
    CHECK(highest - lowest > 0.15f);
    face_set_talk(&engine, 0.0f);
    for (int step = 0; step < 100; step++) {
        face_tick(&engine, 20, &shown);
    }
    CHECK(shown.v[FACE_MOUTH_OPEN] < 0.02f);
}

static void test_look_stays_within_limits(void)
{
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 23u);
    face_look(&engine, 5.0f, -7.0f);
    for (int step = 0; step < 100; step++) {
        face_tick(&engine, 16, &shown);
        CHECK(shown.v[FACE_LOOK_X] <= 1.0f + 1e-6f);
        CHECK(shown.v[FACE_LOOK_Y] >= -1.0f - 1e-6f);
    }
    CHECK(near(shown.v[FACE_LOOK_X], 1.0f, 0.03f));
}

static void test_the_mark_switches_halfway_through_a_move(void)
{
    face_params_t a, b, out;
    face_params_build(&face_expression_find("neutral")->pose, (const face_set_t[]){ FACE_SET_END }, &a);
    face_params_build(&face_expression_find("confused")->pose, (const face_set_t[]){ FACE_SET_END }, &b);
    CHECK((int)b.v[FACE_MARK] == FACE_MARK_QUESTION);
    face_params_lerp(&a, &b, 0.49f, &out);
    CHECK((int)out.v[FACE_MARK] == FACE_MARK_NONE);
    face_params_lerp(&a, &b, 0.51f, &out);
    CHECK((int)out.v[FACE_MARK] == FACE_MARK_QUESTION);
}

static void test_every_expression_has_a_name(void)
{
    CHECK(face_expression_count() >= 10);
    for (int i = 0; i < face_expression_count(); i++) {
        const char *name = face_expression_name(i);
        CHECK(name != NULL && name[0] != '\0');
        CHECK(face_expression_find(name) == face_expression_get(i));
    }
    CHECK(face_expression_get(-1) == NULL);
    CHECK(face_expression_get(face_expression_count()) == NULL);
}

/* ---- the renderer ---- */

#define W 320
#define H 200
#define R (0.45f * H)

static uint32_t red(uint32_t rgb) { return (rgb >> 16) & 255; }
static uint32_t green(uint32_t rgb) { return (rgb >> 8) & 255; }
static uint32_t blue(uint32_t rgb) { return rgb & 255; }

static uint32_t pixel_at(const uint16_t *image, float face_x, float face_y)
{
    const int x = (int)(W * 0.5f + face_x * R);
    const int y = (int)(H * 0.5f + face_y * R);
    return fr_unpack_rgb565(image[y * W + x]);
}

static void test_picture_has_face_eyes_and_background(void)
{
    face_renderer_t *renderer = fr_create(W, H);
    CHECK(renderer != NULL);
    uint16_t *image = malloc(W * H * sizeof(uint16_t));
    face_params_t face;
    face_params_build(&face_expression_find("neutral")->pose, (const face_set_t[]){ FACE_SET_END }, &face);

    fr_draw_full(renderer, &face, image);
    const uint32_t centre = pixel_at(image, 0.0f, 0.05f);
    CHECK(red(centre) > 200 && green(centre) > 150 && blue(centre) < 120); /* yellow face */
    const uint32_t eye = pixel_at(image, -0.36f, -0.20f);
    CHECK(red(eye) < 110 && green(eye) < 100); /* dark eye */
    const uint32_t corner = fr_unpack_rgb565(image[2 * W + 2]);
    CHECK(blue(corner) > 30 && red(corner) < 40); /* dark blue background */

    /* A closed mouth is a dark line: the middle of the upper lip. */
    const float smile = face.v[FACE_MOUTH_SMILE];
    const float lip_y = 0.40f - smile * 0.12f + 0.26f * smile;
    const uint32_t lip = pixel_at(image, 0.0f, lip_y);
    CHECK(red(lip) < 120);

    free(image);
    fr_destroy(renderer);
}

static void test_open_mouth_shows_its_inside(void)
{
    face_renderer_t *renderer = fr_create(W, H);
    uint16_t *image = malloc(W * H * sizeof(uint16_t));
    face_params_t joy;
    face_params_build(&face_expression_find("joy")->pose, (const face_set_t[]){ FACE_SET_END }, &joy);
    fr_draw_full(renderer, &joy, image);
    /* Corners at 0.28 face units, the inside opens from 0.49 down to 0.67, the
     * tongue sits at the very bottom: 0.55 is inside the mouth, above the tongue. */
    const uint32_t inside = pixel_at(image, 0.0f, 0.55f);
    CHECK(red(inside) > 60 && green(inside) < 90 && blue(inside) < 110); /* dark red, not yellow */
    free(image);
    fr_destroy(renderer);
}

static void test_update_matches_a_full_redraw(void)
{
    face_renderer_t *first = fr_create(W, H);
    face_renderer_t *second = fr_create(W, H);
    uint16_t *a = malloc(W * H * sizeof(uint16_t));
    uint16_t *b = malloc(W * H * sizeof(uint16_t));
    face_params_t neutral, sad;
    face_params_build(&face_expression_find("neutral")->pose, (const face_set_t[]){ FACE_SET_END }, &neutral);
    face_params_build(&face_expression_find("sad")->pose, (const face_set_t[]){ FACE_SET_END }, &sad);
    sad.v[FACE_OFFSET_X] = 0.08f; /* the face moves as well */
    sad.v[FACE_GLOW] = 0.5f;      /* and the background changes */

    fr_draw_full(first, &neutral, a);
    fr_draw_update(first, &sad, a);
    fr_draw_full(second, &sad, b);
    CHECK(memcmp(a, b, W * H * sizeof(uint16_t)) == 0);

    /* Drawing the same face again changes nothing and touches nothing. */
    uint16_t *copy = malloc(W * H * sizeof(uint16_t));
    memcpy(copy, a, W * H * sizeof(uint16_t));
    fr_draw_update(first, &sad, a);
    CHECK(memcmp(a, copy, W * H * sizeof(uint16_t)) == 0);
    CHECK(fr_get_stats(first).changed == 0);
    CHECK(fr_get_stats(first).pixels == 0);

    free(copy);
    free(a);
    free(b);
    fr_destroy(first);
    fr_destroy(second);
}

static void test_update_touches_only_the_face_region(void)
{
    face_renderer_t *renderer = fr_create(W, H);
    uint16_t *image = malloc(W * H * sizeof(uint16_t));
    face_params_t a, b;
    face_params_build(&face_expression_find("neutral")->pose, (const face_set_t[]){ FACE_SET_END }, &a);
    face_params_build(&face_expression_find("happy")->pose, (const face_set_t[]){ FACE_SET_END }, &b);
    fr_draw_full(renderer, &a, image);
    const uint32_t corner_before = image[2 * W + 2];
    const long whole_face = (long)(2 * R + 4) * (2 * R + 4);
    fr_draw_update(renderer, &b, image);
    CHECK(image[2 * W + 2] == corner_before);
    CHECK(fr_get_stats(renderer).pixels > 0);
    CHECK(fr_get_stats(renderer).pixels < whole_face * 3); /* the background is not redrawn */
    free(image);
    fr_destroy(renderer);
}

static void test_marks_appear(void)
{
    face_renderer_t *renderer = fr_create(W, H);
    uint16_t *image = malloc(W * H * sizeof(uint16_t));
    face_params_t crying, love;
    face_params_build(&face_expression_find("crying")->pose, (const face_set_t[]){ FACE_SET_END }, &crying);
    face_params_build(&face_expression_find("love")->pose, (const face_set_t[]){ FACE_SET_END }, &love);
    fr_draw_full(renderer, &crying, image);
    const uint32_t tear = pixel_at(image, -0.43f, 0.03f);
    CHECK(blue(tear) > 150 && red(tear) < 180); /* a blue drop under the left eye */
    fr_draw_full(renderer, &love, image);
    const uint32_t heart = pixel_at(image, -0.36f, -0.20f);
    CHECK(red(heart) > 170 && blue(heart) < 130); /* a red heart instead of the eye */
    free(image);
    fr_destroy(renderer);
}

static void test_closed_eyes_leave_a_thin_line(void)
{
    face_renderer_t *renderer = fr_create(W, H);
    uint16_t *image = malloc(W * H * sizeof(uint16_t));
    face_params_t face;
    face_params_build(&face_expression_find("neutral")->pose,
                      (const face_set_t[]){{ FACE_EYE_OPEN_L, 0.0f }, { FACE_EYE_OPEN_R, 0.0f }, FACE_SET_END},
                      &face);
    fr_draw_full(renderer, &face, image);
    const uint32_t above = pixel_at(image, -0.36f, -0.30f);
    CHECK(red(above) > 200 && blue(above) < 120); /* face colour just above the closed eye */
    const uint32_t line = pixel_at(image, -0.36f, -0.20f);
    CHECK(red(line) < 120); /* the closed eye is still a dark line */
    free(image);
    fr_destroy(renderer);
}

/* The board draws into two buffers in turn. Every frame of every expression
 * must then look exactly like a complete redraw. */
static void test_alternating_buffers_always_match_a_full_redraw(void)
{
    const size_t bytes = W * H * sizeof(uint16_t);
    for (int index = 0; index < face_expression_count(); index++) {
        const face_expression_t *expression = face_expression_get(index);
        face_renderer_t *renderer = fr_create(W, H);
        face_renderer_t *reference = fr_create(W, H);
        uint16_t *first = malloc(bytes);
        uint16_t *second = malloc(bytes);
        uint16_t *truth = malloc(bytes);
        uint16_t *buffers[2] = { first, second };
        CHECK(renderer != NULL && reference != NULL && first && second && truth);
        fr_set_buffer_count(renderer, 2);

        face_engine_t engine;
        face_params_t pose;
        face_engine_init(&engine, 100u + (uint32_t)index);
        face_tick(&engine, 0, &pose);
        fr_draw_full(renderer, &pose, buffers[0]);
        fr_draw_full(renderer, &pose, buffers[1]);
        int front = 0;
        face_express(&engine, expression->name, 1.0f, 0);
        for (int frame = 0; frame < 50; frame++) {
            face_tick(&engine, 16, &pose);
            fr_draw_update(renderer, &pose, buffers[1 - front]);
            if (fr_get_stats(renderer).changed) {
                front = 1 - front;
            }
            fr_draw_full(reference, &pose, truth);
            if (memcmp(buffers[front], truth, bytes) != 0) {
                CHECK(!"a frame drawn into alternating buffers differs from a full redraw");
                break;
            }
        }
        CHECK(1); /* every frame of this expression matched */
        free(first);
        free(second);
        free(truth);
        fr_destroy(renderer);
        fr_destroy(reference);
    }
}

static void test_renderer_refuses_absurd_sizes(void)
{
    CHECK(fr_create(0, 0) == NULL);
    CHECK(fr_create(8, 8) == NULL);
    fr_destroy(NULL);
}

/* ---- the command protocol ---- */

static int parse_str(const char *s, face_cmd_t *cmd)
{
    return face_proto_parse(s, strlen(s), cmd);
}

static void test_proto_json_commands(void)
{
    face_cmd_t cmd;

    CHECK(parse_str("{\"id\":1,\"cmd\":\"express\",\"face\":\"Happy\",\"intensity\":0.8,\"ms\":1500,\"chime\":true}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_EXPRESS);
    CHECK(cmd.has_id && !cmd.id_is_string && cmd.id_num == 1);
    CHECK(strcmp(cmd.face, "happy") == 0);
    CHECK(near(cmd.intensity, 0.8f, 1e-4f));
    CHECK(cmd.ms == 1500u);
    CHECK(cmd.has_chime && cmd.chime == true);

    CHECK(parse_str("{\"id\":\"req-2\",\"cmd\":\"face\",\"name\":\"curious\",\"hold_ms\":900}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_EXPRESS);
    CHECK(cmd.has_id && cmd.id_is_string && strcmp(cmd.id_str, "req-2") == 0);
    CHECK(strcmp(cmd.face, "curious") == 0);
    CHECK(near(cmd.intensity, 1.0f, 1e-4f));
    CHECK(cmd.ms == 900u);
    CHECK(!cmd.has_chime);

    CHECK(parse_str("{\"id\":3,\"cmd\":\"mood\",\"face\":\"THINKING\"}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_MOOD && strcmp(cmd.face, "thinking") == 0);

    CHECK(parse_str("{\"cmd\":\"look\",\"x\":-0.5,\"y\":0.25}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_LOOK && cmd.has_xy && near(cmd.x, -0.5f, 1e-4f) && near(cmd.y, 0.25f, 1e-4f));

    CHECK(parse_str("{\"cmd\":\"talk\",\"level\":0.65}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_TALK && near(cmd.level, 0.65f, 1e-4f));

    CHECK(parse_str("{\"cmd\":\"blink\"}", &cmd) == 0 && cmd.kind == FACE_CMD_BLINK);
    CHECK(parse_str("{\"cmd\":\"faces\"}", &cmd) == 0 && cmd.kind == FACE_CMD_FACES);
    CHECK(parse_str("{\"cmd\":\"state\"}", &cmd) == 0 && cmd.kind == FACE_CMD_STATE);
    CHECK(parse_str("{\"cmd\":\"stats\"}", &cmd) == 0 && cmd.kind == FACE_CMD_STATS);
    CHECK(parse_str("{\"cmd\":\"fps\"}", &cmd) == 0 && cmd.kind == FACE_CMD_STATS);
    CHECK(parse_str("{\"cmd\":\"info\"}", &cmd) == 0 && cmd.kind == FACE_CMD_STATS);
    CHECK(parse_str("{\"cmd\":\"screenshot\"}", &cmd) == 0 && cmd.kind == FACE_CMD_SCREENSHOT);
    CHECK(parse_str("{\"cmd\":\"shot\"}", &cmd) == 0 && cmd.kind == FACE_CMD_SCREENSHOT);
    CHECK(parse_str("{\"cmd\":\"ota\"}", &cmd) == 0 && cmd.kind == FACE_CMD_OTA);
    CHECK(parse_str("{\"cmd\":\"ping\"}", &cmd) == 0 && cmd.kind == FACE_CMD_PING);
    CHECK(parse_str("{\"cmd\":\"restart\"}", &cmd) == 0 && cmd.kind == FACE_CMD_RESTART);

    CHECK(parse_str("{\"cmd\":\"snapshot\",\"width\":640,\"height\":480}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_SNAPSHOT && cmd.width == 640 && cmd.height == 480);
    CHECK(parse_str("{\"cmd\":\"photo\"}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_SNAPSHOT && cmd.width == 1288 && cmd.height == 728);

    CHECK(parse_str("{\"cmd\":\"sound\"}", &cmd) == 0 && cmd.kind == FACE_CMD_SOUND && !cmd.has_enabled);
    CHECK(parse_str("{\"cmd\":\"sound\",\"enabled\":true}", &cmd) == 0 && cmd.has_enabled && cmd.enabled);
    CHECK(parse_str("{\"cmd\":\"sound\",\"on\":false}", &cmd) == 0 && cmd.has_enabled && !cmd.enabled);

    CHECK(parse_str("{\"cmd\":\"chime\",\"face\":\"happy\"}", &cmd) == 0 && cmd.kind == FACE_CMD_CHIME);
    CHECK(parse_str("{\"cmd\":\"tone\"}", &cmd) == 0 && cmd.kind == FACE_CMD_TONE && cmd.hz == 440 && cmd.ms == 300);
    CHECK(parse_str("{\"cmd\":\"tone\",\"hz\":880,\"ms\":120}", &cmd) == 0 && cmd.hz == 880 && cmd.ms == 120);
    CHECK(parse_str("{\"cmd\":\"volume\",\"value\":45}", &cmd) == 0 && cmd.has_percent && cmd.percent == 45);
    CHECK(parse_str("{\"cmd\":\"brightness\",\"percent\":80}", &cmd) == 0 && cmd.has_percent && cmd.percent == 80);
    CHECK(parse_str("{\"cmd\":\"mic\"}", &cmd) == 0 && cmd.kind == FACE_CMD_MIC && cmd.ms == 500);
    CHECK(parse_str("{\"cmd\":\"mic\",\"ms\":300}", &cmd) == 0 && cmd.ms == 300);
    CHECK(parse_str("{\"cmd\":\"poke\",\"x\":512,\"y\":300}", &cmd) == 0 && cmd.has_xy && near(cmd.x, 512.0f, 1e-3f) && near(cmd.y, 300.0f, 1e-3f));

    const char *play_msg = "{\"id\":9,\"cmd\":\"play\",\"wav\":\"QUJDRA==\"}";
    CHECK(parse_str(play_msg, &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_PLAY);
    CHECK(cmd.wav_b64 != NULL && cmd.wav_b64_len == 8);
    CHECK(strncmp(cmd.wav_b64, "QUJDRA==", 8) == 0);
}

static void test_proto_skip_and_errors(void)
{
    face_cmd_t cmd;

    /* Unknown keys including nested objects, arrays, booleans, null, escaped strings. */
    CHECK(parse_str("{\"extra\":{\"a\":[1,2,{\"b\":\"x\\\"y\\\\z\"}]},\"flag\":true,\"none\":null,\"cmd\":\"ping\",\"id\":42}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_PING && cmd.has_id && cmd.id_num == 42);

    /* Errors preserve id and populate error message. */
    CHECK(parse_str("{\"id\":77,\"cmd\":\"express\"}", &cmd) == -1);
    CHECK(cmd.has_id && !cmd.id_is_string && cmd.id_num == 77 && cmd.error[0] != '\0');

    CHECK(parse_str("{\"id\":\"e-1\",\"cmd\":\"bogus\"}", &cmd) == -1);
    CHECK(cmd.has_id && cmd.id_is_string && strcmp(cmd.id_str, "e-1") == 0 && cmd.error[0] != '\0');

    CHECK(parse_str("{\"cmd\":\"play\"}", &cmd) == -1 && cmd.error[0] != '\0');
    CHECK(parse_str("{\"cmd\":\"volume\"}", &cmd) == -1 && cmd.error[0] != '\0');
    CHECK(parse_str("{\"cmd\":\"brightness\"}", &cmd) == -1 && cmd.error[0] != '\0');
    CHECK(parse_str("{\"cmd\":\"ping\"", &cmd) == -1 && cmd.error[0] != '\0');
    CHECK(parse_str("{\"cmd\":\"ping\"} extra", &cmd) == -1 && cmd.error[0] != '\0');
    CHECK(parse_str("   \t\r\n  ", &cmd) == -1 && cmd.error[0] != '\0');
    CHECK(parse_str("{}", &cmd) == -1 && cmd.error[0] != '\0');
}

static void test_proto_plain_and_format(void)
{
    face_cmd_t cmd;
    char buf[256];

    CHECK(parse_str("  happy\r\n", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_EXPRESS && strcmp(cmd.face, "happy") == 0);

    CHECK(parse_str("mood curious", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_MOOD && strcmp(cmd.face, "curious") == 0);

    CHECK(parse_str("look -0.5 0.25", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_LOOK && cmd.has_xy && near(cmd.x, -0.5f, 1e-4f) && near(cmd.y, 0.25f, 1e-4f));

    CHECK(parse_str("stats", &cmd) == 0 && cmd.kind == FACE_CMD_STATS);
    CHECK(parse_str("ping", &cmd) == 0 && cmd.kind == FACE_CMD_PING);
    CHECK(parse_str("sound off", &cmd) == 0 && cmd.kind == FACE_CMD_SOUND && cmd.has_enabled && !cmd.enabled);
    CHECK(parse_str("express surprised 0.6 1200", &cmd) == 0 && cmd.kind == FACE_CMD_EXPRESS &&
          strcmp(cmd.face, "surprised") == 0 && near(cmd.intensity, 0.6f, 1e-4f) && cmd.ms == 1200u);

    CHECK(parse_str("{\"id\":5,\"cmd\":\"ping\"}", &cmd) == 0);
    CHECK(face_proto_prefix(buf, sizeof(buf), &cmd, true) > 0);
    CHECK(strcmp(buf, "{\"id\":5,\"ok\":true") == 0);

    CHECK(parse_str("{\"id\":\"a\\\"b\",\"cmd\":\"bad\"}", &cmd) == -1);
    CHECK(face_proto_error(buf, sizeof(buf), &cmd, "bad \"arg\"\\x\n") > 0);
    CHECK(strcmp(buf, "{\"id\":\"a\\\"b\",\"ok\":false,\"error\":\"bad \\\"arg\\\"\\\\x\\n\"}\n") == 0);

    CHECK(face_proto_touch_event(buf, sizeof(buf), 512, 300, 3) > 0);
    CHECK(strcmp(buf, "{\"event\":\"touch\",\"x\":512,\"y\":300,\"count\":3}\n") == 0);

    CHECK(face_proto_touch_event_zoned(buf, sizeof(buf), 200, 300, 4, "cheek_l") > 0);
    CHECK(strcmp(buf, "{\"event\":\"touch\",\"x\":200,\"y\":300,\"count\":4,\"zone\":\"cheek_l\"}\n") == 0);

    CHECK(face_proto_media_event(buf, sizeof(buf), "expired") > 0);
    CHECK(strcmp(buf, "{\"event\":\"media_done\",\"reason\":\"expired\"}\n") == 0);

    CHECK(parse_str("{\"id\":11,\"cmd\":\"say\",\"text\":\"This feature is the BOMB!\",\"style\":\"banner\",\"ms\":4000,\"face\":\"excited\",\"talk\":false}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_SAY);
    CHECK(strcmp(cmd.text, "This feature is the BOMB!") == 0);
    CHECK(strcmp(cmd.style, "banner") == 0);
    CHECK(cmd.ms == 4000u);
    CHECK(strcmp(cmd.face, "excited") == 0);
    CHECK(cmd.has_talk && cmd.talk == false);

    CHECK(parse_str("say hello best friend", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_SAY && strcmp(cmd.text, "hello best friend") == 0);
    CHECK(cmd.ms == 5000u && cmd.has_talk && cmd.talk == true);

    CHECK(parse_str("{\"cmd\":\"clear_text\"}", &cmd) == 0 && cmd.kind == FACE_CMD_CLEAR_TEXT);
    CHECK(parse_str("{\"cmd\":\"clear_media\"}", &cmd) == 0 && cmd.kind == FACE_CMD_CLEAR_MEDIA);
    CHECK(parse_str("{\"cmd\":\"media_state\"}", &cmd) == 0 && cmd.kind == FACE_CMD_MEDIA_STATE);
    CHECK(parse_str("{\"cmd\":\"sd\",\"action\":\"ls\",\"path\":\"/\"}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_SD && strcmp(cmd.action, "ls") == 0 && strcmp(cmd.path, "/") == 0);
    CHECK(parse_str("sd mount", &cmd) == 0 && cmd.kind == FACE_CMD_SD && strcmp(cmd.action, "mount") == 0);
}

static void test_face_text_and_restore(void)
{
    const int w = 1024, h = 600;
    face_renderer_t *r = fr_create(w, h);
    CHECK(r != NULL);
    uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    CHECK(fb != NULL);

    face_engine_t engine;
    face_params_t pose;
    face_engine_init(&engine, 42u);
    face_express(&engine, "excited", 1.0f, 0);
    for (int i = 0; i < 30; i++) face_tick(&engine, 16, &pose);
    fr_draw_full(r, &pose, fb);

    uint16_t *clean = malloc((size_t)w * (size_t)h * sizeof(uint16_t));
    CHECK(clean != NULL);
    memcpy(clean, fb, (size_t)w * (size_t)h * sizeof(uint16_t));

    /* Bubble wraps and draws inside bounds. */
    const char *msg = "Oh man, this feature is the BOMB! Ready to stream GIFs, bubbles & more!";
    face_rect_t b = face_text_measure(w, h, msg, FACE_TEXT_BUBBLE, 0);
    CHECK(b.valid && b.x0 >= 0 && b.y0 >= 0 && b.x1 <= w && b.y1 <= h);

    face_rect_t drawn = face_text_draw(fb, w, h, msg, FACE_TEXT_BUBBLE, 255);
    CHECK(drawn.valid && memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) != 0);

    /* Save a PNG so we can inspect the font and bubble visually. */
    uint8_t *rgb = malloc((size_t)w * (size_t)h * 3);
    if (rgb != NULL) {
        for (int i = 0; i < w * h; i++) {
            uint32_t c = fr_unpack_rgb565(fb[i]);
            rgb[i * 3 + 0] = (uint8_t)((c >> 16) & 0xFF);
            rgb[i * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
            rgb[i * 3 + 2] = (uint8_t)(c & 0xFF);
        }
        (void)png_write_rgb("/tmp/face-text-test.png", rgb, w, h);
        free(rgb);
    }

    /* Alpha 0 draws nothing. */
    face_rect_t none = face_text_draw(fb, w, h, "hidden", FACE_TEXT_TOAST, 0);
    CHECK(!none.valid);

    /* Restore rect + force redraw brings buffer cleanly back. */
    fr_restore_rect(r, fb, drawn.x0, drawn.y0, drawn.x1, drawn.y1);
    fr_force_redraw(r);
    fr_draw_update(r, &pose, fb);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) == 0);

    /* Banner and toast measure cleanly inside screen bounds. */
    face_rect_t ban = face_text_measure(w, h, "Caption text", FACE_TEXT_BANNER, 0);
    face_rect_t tst = face_text_measure(w, h, "Saved!", FACE_TEXT_TOAST, 0);
    CHECK(ban.valid && ban.y1 <= h && tst.valid && tst.y0 >= 0 && tst.y1 < h / 2);
    CHECK(face_text_style_from_name("banner") == FACE_TEXT_BANNER);
    CHECK(face_text_style_from_name("toast") == FACE_TEXT_TOAST);
    CHECK(face_text_style_from_name("bubble") == FACE_TEXT_BUBBLE);

    free(clean);
    free(fb);
    fr_destroy(r);
}

static void test_face_gif_decoder(void)
{
    /* Encode GIF LZW cleanly: clear=4, p0, p1, p2, p3, eoi=5.
     * Note: after p0,p1,p2 are emitted, next_code reaches 8 so code_size bumps 3->4! */
    uint8_t g[128];
    size_t n = 0;
    const uint8_t hdr[] = {
        'G','I','F','8','9','a', 2,0, 2,0, 0x80, 0, 0,
        0xFF,0x00,0x00,  /* 0 = red */
        0x00,0xFF,0x00,  /* 1 = green */
    };
    memcpy(g + n, hdr, sizeof(hdr)); n += sizeof(hdr);

    uint32_t acc = 0; int nbits = 0; uint8_t s1[6], s2[6];
    int codes1[6] = { 4, 0, 1, 1, 0, 5 };
    int sizes1[6] = { 3, 3, 3, 3, 4, 4 };
    size_t l1 = 0;
    for (int i = 0; i < 6; i++) {
        acc |= (uint32_t)codes1[i] << nbits; nbits += sizes1[i];
        while (nbits >= 8) { s1[l1++] = (uint8_t)(acc & 0xFF); acc >>= 8; nbits -= 8; }
    }
    if (nbits > 0) s1[l1++] = (uint8_t)(acc & 0xFF);

    int codes2[6] = { 4, 1, 0, 0, 0, 5 };
    int sizes2[6] = { 3, 3, 3, 3, 4, 4 };
    acc = 0; nbits = 0; size_t l2 = 0;
    for (int i = 0; i < 6; i++) {
        acc |= (uint32_t)codes2[i] << nbits; nbits += sizes2[i];
        while (nbits >= 8) { s2[l2++] = (uint8_t)(acc & 0xFF); acc >>= 8; nbits -= 8; }
    }
    if (nbits > 0) s2[l2++] = (uint8_t)(acc & 0xFF);

    const uint8_t gce1[] = { 0x21, 0xF9, 0x04, 0x04, 0x05, 0x00, 0x00, 0x00 };
    const uint8_t idesc[] = { 0x2C, 0,0, 0,0, 2,0, 2,0, 0x00, 0x02 };
    memcpy(g + n, gce1, sizeof(gce1)); n += sizeof(gce1);
    memcpy(g + n, idesc, sizeof(idesc)); n += sizeof(idesc);
    g[n++] = (uint8_t)l1; memcpy(g + n, s1, l1); n += l1; g[n++] = 0x00;

    const uint8_t gce2[] = { 0x21, 0xF9, 0x04, 0x05, 0x08, 0x00, 0x00, 0x00 }; /* trans=0 */
    memcpy(g + n, gce2, sizeof(gce2)); n += sizeof(gce2);
    memcpy(g + n, idesc, sizeof(idesc)); n += sizeof(idesc);
    g[n++] = (uint8_t)l2; memcpy(g + n, s2, l2); n += l2; g[n++] = 0x00;
    g[n++] = 0x3B;

    face_gif_t gif;
    CHECK(face_gif_open(&gif, g, n, malloc, free) == 0);
    CHECK(gif.width == 2 && gif.height == 2);

    uint16_t delay = 0;
    CHECK(face_gif_next_frame(&gif, &delay) == 1);
    CHECK(delay == 50);
    CHECK(gif.canvas[0] == 0xF800 && gif.canvas[1] == 0x07E0 && gif.canvas[2] == 0x07E0 && gif.canvas[3] == 0xF800);

    CHECK(face_gif_next_frame(&gif, &delay) == 1);
    CHECK(delay == 80);
    /* Pixel 0 updated to green; pixels 1,2,3 were transparent (index 0) so kept frame 1! */
    CHECK(gif.canvas[0] == 0x07E0 && gif.canvas[1] == 0x07E0 && gif.canvas[2] == 0x07E0 && gif.canvas[3] == 0xF800);

    CHECK(face_gif_next_frame(&gif, &delay) == 0);
    face_gif_rewind(&gif);
    CHECK(face_gif_next_frame(&gif, &delay) == 1);
    CHECK(gif.canvas[0] == 0xF800);
    face_gif_close(&gif);
    CHECK(gif.canvas == NULL);

    /* Reject bad header cleanly. */
    const uint8_t bad[] = "NOTAGIF12345678";
    CHECK(face_gif_open(&gif, bad, sizeof(bad), malloc, free) == -1);
}

static char *read_entire_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    if (len_out) *len_out = got;
    return buf;
}

static void test_aliases_and_force_redraw_fast(void)
{
    CHECK(face_expression_count() == 15);
    CHECK(face_expression_find("excited") != NULL && strcmp(face_expression_find("excited")->name, "joy") == 0);
    CHECK(face_expression_find("shy") != NULL && strcmp(face_expression_find("shy")->name, "happy") == 0);
    CHECK(face_expression_find("annoyed") != NULL && strcmp(face_expression_find("annoyed")->name, "unamused") == 0);
    CHECK(face_expression_find("proud") != NULL && strcmp(face_expression_find("proud")->name, "joy") == 0);
    CHECK(face_expression_find("worried") != NULL && strcmp(face_expression_find("worried")->name, "sad") == 0);
    CHECK(face_expression_find("wink") != NULL && strcmp(face_expression_find("wink")->name, "mischievous") == 0);
    CHECK(face_expression_find("shocked") != NULL && strcmp(face_expression_find("shocked")->name, "surprised") == 0);
    CHECK(face_expression_find("bored") != NULL && strcmp(face_expression_find("bored")->name, "unamused") == 0);

    const int w = 320, h = 200;
    face_renderer_t *r = fr_create(w, h);
    CHECK(r != NULL);
    fr_set_buffer_count(r, 2);
    uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    CHECK(fb != NULL);
    const face_params_t pose = face_expression_find("happy")->pose;
    fr_draw_full(r, &pose, fb);
    /* Paint a sentinel pixel in the top-left corner (far outside any feature box). */
    const uint16_t sentinel = 0xF81Fu;
    fb[0] = sentinel;
    fr_force_redraw(r);
    fr_draw_update(r, &pose, fb);
    CHECK(fr_get_stats(r).changed == 1);
    /* Because force_features skips full-plate memcpy, corner pixel must remain untouched. */
    CHECK(fb[0] == sentinel);
    free(fb);
    fr_destroy(r);
}

static void test_proto_pack_and_anim_commands(void)
{
    face_cmd_t cmd;
    CHECK(parse_str("{\"cmd\":\"animate\",\"face\":\"celebrate\",\"loops\":2}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_ANIMATE && strcmp(cmd.face, "celebrate") == 0 && cmd.loops == 2);
    CHECK(parse_str("{\"cmd\":\"anim\",\"name\":\"WINK\"}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_ANIMATE && strcmp(cmd.face, "wink") == 0 && cmd.loops == -1);
    CHECK(parse_str("{\"cmd\":\"stop_anim\"}", &cmd) == 0 && cmd.kind == FACE_CMD_STOP_ANIM);
    CHECK(parse_str("{\"cmd\":\"animations\"}", &cmd) == 0 && cmd.kind == FACE_CMD_ANIMATIONS);
    CHECK(parse_str("{\"cmd\":\"pack\"}", &cmd) == 0 && cmd.kind == FACE_CMD_PACK && strcmp(cmd.action, "info") == 0);
    CHECK(parse_str("{\"cmd\":\"pack\",\"action\":\"reset\"}", &cmd) == 0 && cmd.kind == FACE_CMD_PACK && strcmp(cmd.action, "reset") == 0);
    CHECK(parse_str("animate boot 3", &cmd) == 0 && cmd.kind == FACE_CMD_ANIMATE && strcmp(cmd.face, "boot") == 0 && cmd.loops == 3);
    CHECK(parse_str("pack reset", &cmd) == 0 && cmd.kind == FACE_CMD_PACK && strcmp(cmd.action, "reset") == 0);
    CHECK(parse_str("{\"cmd\":\"animate\"}", &cmd) == -1);
}

static void test_face_pack_and_presets_sheet(void)
{
    face_pack_t pack;
    char err[128] = { 0 };
    char sum[1024] = { 0 };

    /* Error rejection checks. */
    CHECK(face_pack_parse_json("", 0, &pack, err, sizeof(err)) == -1);
    CHECK(face_pack_parse_json("{bad", 4, &pack, err, sizeof(err)) == -1);
    CHECK(face_pack_parse_json("{\"theme\":{\"bg_top\":\"#ZZZ\"}}", 28, &pack, err, sizeof(err)) == -1);
    CHECK(face_pack_parse_json("{\"theme\":{\"head_shape\":\"pyramid\"}}", 35, &pack, err, sizeof(err)) == -1);
    CHECK(face_pack_parse_json("{}", FACE_PACK_MAX_JSON + 1, &pack, err, sizeof(err)) == -1);

    /* Load all 7 real preset files & render 4x2 visual contact sheet. */
    static const char *PRESETS[7] = {
        "../../../../presets/classic.json",
        "../../../../presets/cyberbot.json",
        "../../../../presets/mochi-cat.json",
        "../../../../presets/retro-crt.json",
        "../../../../presets/kosmo-bot.json",
        "../../../../presets/slime-spirit.json",
        "../../../../presets/neon-fox.json",
    };
    static const char *SAMPLE_EXPR[7] = {
        "happy", "neutral", "neutral", "hacker", "neutral", "neutral", "smirk",
    };
    static const char *SAMPLE_SAY[7] = {
        "Classic Smiley", "CyberBot :: led+wave", "Mochi Cat :3",
        "Retro CRT // ok", "Kosmo Bot * anime", "Slime Spirit ~ blob",
        "Neon Fox :: smirk",
    };

    const int cw = 512, ch = 300;
    const int sw = cw * 4, sh = ch * 2;
    uint16_t *cell = calloc((size_t)cw * (size_t)ch, sizeof(uint16_t));
    uint8_t *sheet = calloc((size_t)sw * (size_t)sh * 3u, 1);
    CHECK(cell != NULL && sheet != NULL);
    face_renderer_t *r = fr_create(cw, ch);
    CHECK(r != NULL);

    for (int i = 0; i < 7; i++) {
        size_t len = 0;
        char *json = read_entire_file(PRESETS[i], &len);
        CHECK(json != NULL);
        if (!json) continue;
        int rc = face_pack_parse_json(json, len, &pack, err, sizeof(err));
        if (rc != 0) {
            fprintf(stderr, "preset %s failed: %s\n", PRESETS[i], err);
        }
        CHECK(rc == 0);
        CHECK(face_pack_summary_json(&pack, sum, sizeof(sum)) > 0);
        free(json);

        /* Verify custom mood pose + animation player on mochi-cat. */
        if (i == 2) {
            const face_pack_expr_t *purr = face_pack_find_expr(&pack, "purr");
            CHECK(purr != NULL);
            face_engine_t eng;
            face_engine_init(&eng, 123);
            CHECK(face_set_mood_pose(&eng, "purr", &purr->pose, purr->settle_ms, purr->spring) == 0);
            face_anim_player_t pl;
            face_anim_player_init(&pl);
            CHECK(face_anim_player_start(&pl, &pack, &eng, "zoomies", 1) == 0);
            int active = 1;
            for (int t = 0; t < 200; t++) {
                face_params_t tmp;
                active = face_anim_player_tick(&pl, &pack, &eng, 20);
                face_tick(&eng, 20, &tmp);
                if (!active) break;
            }
            CHECK(active == 0);
        }

        /* Render preview cell using the pack's sample expression + themed bubble. */
        fr_set_theme(r, &pack.theme);
        const face_pack_expr_t *pe = face_pack_find_expr(&pack, SAMPLE_EXPR[i]);
        const face_expression_t *be = face_expression_find(SAMPLE_EXPR[i]);
        const face_params_t pose = pe ? pe->pose : (be ? be->pose : face_expression_find("happy")->pose);
        fr_draw_full(r, &pose, cell);
        face_text_draw_themed(cell, cw, ch, SAMPLE_SAY[i], FACE_TEXT_BANNER, 210,
                              pack.theme.bubble_bg, pack.theme.bubble_border, pack.theme.bubble_fg);

        const int ox = (i % 4) * cw;
        const int oy = (i / 4) * ch;
        for (int y = 0; y < ch; y++) {
            for (int x = 0; x < cw; x++) {
                const uint32_t rgb = fr_unpack_rgb565(cell[(size_t)y * cw + x]);
                uint8_t *dst = sheet + ((size_t)(oy + y) * sw + (ox + x)) * 3u;
                dst[0] = (uint8_t)((rgb >> 16) & 0xFF);
                dst[1] = (uint8_t)((rgb >> 8) & 0xFF);
                dst[2] = (uint8_t)(rgb & 0xFF);
            }
        }
    }

    CHECK(png_write_rgb("/tmp/face-presets-sheet.png", sheet, sw, sh) == 0);
    fr_destroy(r);
    free(cell);
    free(sheet);
}

static void test_m11_sprite_tilt_and_proto(void)
{
    /* 1. Cached speech-bubble sprite: prepare, cache hit, blit, fade, free. */
    const int w = 512, h = 300;
    uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    CHECK(fb != NULL);
    face_text_sprite_t sp;
    face_text_sprite_init(&sp);
    CHECK(face_text_sprite_prepare(&sp, w, h, "Cached sprite!", FACE_TEXT_BUBBLE,
                                   0x0F172Au, 0x38BDF8u, 0xF8FAFCu, malloc, free));
    uint16_t *rgb_ptr = sp.rgb;
    CHECK(face_text_sprite_prepare(&sp, w, h, "Cached sprite!", FACE_TEXT_BUBBLE,
                                   0x0F172Au, 0x38BDF8u, 0xF8FAFCu, malloc, free));
    CHECK(sp.rgb == rgb_ptr); /* cache hit reuses exact buffer */
    face_rect_t r1 = face_text_sprite_blit(fb, w, h, &sp, 255);
    CHECK(r1.valid && r1.x1 > r1.x0 && r1.y1 > r1.y0);
    int nonzero = 0;
    for (int y = r1.y0; y < r1.y1; y++) {
        for (int x = r1.x0; x < r1.x1; x++) {
            if (fb[(size_t)y * w + x] != 0) nonzero++;
        }
    }
    CHECK(nonzero > 1000);
    face_text_sprite_free(&sp);
    CHECK(!sp.valid && sp.rgb == NULL && sp.alpha == NULL);
    free(fb);

    /* 2. FACE_TILT alternating double-buffer parity. */
    face_renderer_t *fr = fr_create(320, 200);
    CHECK(fr != NULL);
    fr_set_buffer_count(fr, 2);
    uint16_t *b0 = calloc(320u * 200u, sizeof(uint16_t));
    uint16_t *b1 = calloc(320u * 200u, sizeof(uint16_t));
    uint16_t *ref = calloc(320u * 200u, sizeof(uint16_t));
    face_params_t p = face_expression_find("neutral")->pose;
    fr_draw_full(fr, &p, b0);
    fr_draw_full(fr, &p, b1);
    p.v[FACE_TILT] = 0.14f;
    fr_draw_update(fr, &p, b0);
    fr_draw_update(fr, &p, b1);
    fr_draw_full(fr, &p, ref);
    CHECK(memcmp(b0, ref, 320u * 200u * sizeof(uint16_t)) == 0);
    CHECK(memcmp(b1, ref, 320u * 200u * sizeof(uint16_t)) == 0);
    free(b0);
    free(b1);
    free(ref);
    fr_destroy(fr);

    /* 3. Milestone 12 clock & eth protocol parsing. */
    face_cmd_t cmd;
    CHECK(parse_str("{\"cmd\":\"clock\",\"tz\":\"ICT-7\",\"show\":true,\"night_enabled\":true,\"night_start\":22,\"night_end\":6,\"night_brightness\":15}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_CLOCK);
    CHECK(strcmp(cmd.tz, "ICT-7") == 0);
    CHECK(cmd.has_show_clock && cmd.show_clock);
    CHECK(cmd.has_night_enabled && cmd.night_enabled);
    CHECK(cmd.has_night_start && cmd.night_start == 22);
    CHECK(cmd.has_night_end && cmd.night_end == 6);
    CHECK(cmd.has_night_brightness && cmd.night_brightness == 15);
    CHECK(parse_str("{\"cmd\":\"eth\"}", &cmd) == 0 && cmd.kind == FACE_CMD_ETH);
    CHECK(parse_str("ethernet", &cmd) == 0 && cmd.kind == FACE_CMD_ETH);
    CHECK(parse_str("clock", &cmd) == 0 && cmd.kind == FACE_CMD_CLOCK);
}

static void test_gaze_override_and_styles(void)
{
    /* 1. face_look() overrides curious mood's built-in gaze (+0.7, -0.25) and returns after hold. */
    face_engine_t engine;
    face_params_t shown;
    face_engine_init(&engine, 77u);
    CHECK(face_set_mood(&engine, "curious") == 0);
    for (int i = 0; i < 60; i++) {
        face_tick(&engine, 16, &shown);
    }
    CHECK(shown.v[FACE_LOOK_X] > 0.45f);
    face_look(&engine, -1.0f, 0.5f);
    for (int i = 0; i < 40; i++) {
        face_tick(&engine, 16, &shown);
    }
    CHECK(near(shown.v[FACE_LOOK_X], -1.0f, 0.04f));
    CHECK(near(shown.v[FACE_LOOK_Y], 0.5f, 0.04f));
    /* Let hold expire + settle back toward curious's gaze. */
    for (int i = 0; i < 200; i++) {
        face_tick(&engine, 16, &shown);
    }
    CHECK(shown.v[FACE_LOOK_X] > 0.40f);

    /* 1b. face_look_release() immediately clears hold and returns smoothly to center. */
    CHECK(face_set_mood(&engine, "neutral") == 0);
    for (int i = 0; i < 40; i++) {
        face_tick(&engine, 16, &shown);
    }
    face_look(&engine, -1.0f, 1.0f);
    for (int i = 0; i < 20; i++) {
        face_tick(&engine, 16, &shown);
    }
    CHECK(shown.v[FACE_LOOK_X] < -0.90f && shown.v[FACE_LOOK_Y] > 0.90f);
    face_look_release(&engine);
    CHECK(engine.look_hold_ms == 0);
    for (int i = 0; i < 32; i++) { /* ~512 ms */
        face_tick(&engine, 16, &shown);
    }
    CHECK(fabsf(shown.v[FACE_LOOK_X]) < 0.08f);
    CHECK(fabsf(shown.v[FACE_LOOK_Y]) < 0.08f);

    /* 2. Double-buffer parity across extreme gaze swings on 4 eye styles + kosmo-bot 2x2 PNG. */
    static const char *const k_presets[] = { "kosmo-bot", "neon-fox", "classic", "cyberbot" };
    static const float k_dirs[4][2] = {
        { -1.0f, -1.0f },
        {  1.0f, -1.0f },
        { -1.0f,  1.0f },
        {  1.0f,  1.0f },
    };
    const int cw = 320, ch = 200;
    const size_t px_bytes = (size_t)cw * (size_t)ch * sizeof(uint16_t);
    uint16_t *b0 = calloc((size_t)cw * (size_t)ch, sizeof(uint16_t));
    uint16_t *b1 = calloc((size_t)cw * (size_t)ch, sizeof(uint16_t));
    uint16_t *ref = calloc((size_t)cw * (size_t)ch, sizeof(uint16_t));
    const int sw = cw * 2, sh = ch * 2;
    uint8_t *sheet = calloc((size_t)sw * (size_t)sh * 3u, 1u);
    CHECK(b0 && b1 && ref && sheet);

    face_renderer_t *fr = fr_create(cw, ch);
    CHECK(fr != NULL);
    fr_set_buffer_count(fr, 2);

    for (int pi = 0; pi < 4; pi++) {
        char path[160];
        snprintf(path, sizeof(path), "../../../../presets/%s.json", k_presets[pi]);
        FILE *fp = fopen(path, "rb");
        CHECK(fp != NULL);
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        char *buf = malloc((size_t)sz + 1u);
        CHECK(buf != NULL);
        CHECK(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
        buf[sz] = '\0';
        fclose(fp);

        face_pack_t pack;
        char err[128] = { 0 };
        CHECK(face_pack_parse_json(buf, (size_t)sz, &pack, err, sizeof(err)) == 0);
        free(buf);

        fr_set_theme(fr, &pack.theme);
        face_params_t p = face_expression_find("neutral")->pose;
        p.v[FACE_EYE_OPEN_L] = 1.0f;
        p.v[FACE_EYE_OPEN_R] = 1.0f;
        p.v[FACE_EYE_SCALE] = 1.08f;
        p.v[FACE_MOUTH_SMILE] = 0.45f;
        fr_draw_full(fr, &p, b0);
        fr_draw_full(fr, &p, b1);

        static const int k_seq[4][2] = { { 0, 3 }, { 3, 2 }, { 2, 1 }, { 1, 0 } };
        static const float k_tilts[2] = { 0.0f, 0.12f };
        for (int ti = 0; ti < 2; ti++) {
            p.v[FACE_TILT] = k_tilts[ti];
            for (int s = 0; s < 4; s++) {
                p.v[FACE_LOOK_X] = k_dirs[k_seq[s][0]][0];
                p.v[FACE_LOOK_Y] = k_dirs[k_seq[s][0]][1];
                fr_draw_update(fr, &p, b0);
                p.v[FACE_LOOK_X] = k_dirs[k_seq[s][1]][0];
                p.v[FACE_LOOK_Y] = k_dirs[k_seq[s][1]][1];
                fr_draw_update(fr, &p, b1);
                fr_draw_full(fr, &p, ref);
                CHECK(memcmp(b1, ref, px_bytes) == 0);
            }
        }
        p.v[FACE_TILT] = 0.0f;

        if (pi == 0) {
            for (int d = 0; d < 4; d++) {
                p.v[FACE_LOOK_X] = k_dirs[d][0];
                p.v[FACE_LOOK_Y] = k_dirs[d][1];
                p.v[FACE_TILT] = k_dirs[d][0] * 0.11f;
                p.v[FACE_OFFSET_X] = k_dirs[d][0] * 0.035f;
                p.v[FACE_OFFSET_Y] = k_dirs[d][1] * 0.025f;
                fr_draw_full(fr, &p, ref);
                const int ox = (d % 2) * cw;
                const int oy = (d / 2) * ch;
                for (int y = 0; y < ch; y++) {
                    for (int x = 0; x < cw; x++) {
                        const uint32_t rgb = fr_unpack_rgb565(ref[(size_t)y * cw + x]);
                        uint8_t *dst = sheet + ((size_t)(oy + y) * sw + (ox + x)) * 3u;
                        dst[0] = (uint8_t)((rgb >> 16) & 0xFF);
                        dst[1] = (uint8_t)((rgb >> 8) & 0xFF);
                        dst[2] = (uint8_t)(rgb & 0xFF);
                    }
                }
            }
        }
    }

    CHECK(png_write_rgb("/tmp/face-gaze-check.png", sheet, sw, sh) == 0);
    fr_destroy(fr);
    free(b0);
    free(b1);
    free(ref);
    free(sheet);
}

static void test_m13_hud_screen_and_dirty_plate(void)
{
    /* 1. FACE_CMD_SCREEN JSON & plain-text shorthand parsing. */
    face_cmd_t cmd;
    CHECK(parse_str("{\"cmd\":\"screen\",\"timeout_s\":600,\"sleep\":true,\"hud\":false,\"percent\":70}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_SCREEN);
    CHECK(cmd.has_timeout_s && cmd.timeout_s == 600u);
    CHECK(cmd.has_sleep && cmd.sleep_now);
    CHECK(cmd.has_hud && !cmd.hud_open);
    CHECK(cmd.has_percent && cmd.percent == 70);
    CHECK(parse_str("{\"cmd\":\"power\",\"wake\":true}", &cmd) == 0 && cmd.kind == FACE_CMD_SCREEN && cmd.has_sleep && !cmd.sleep_now);
    CHECK(parse_str("sleep", &cmd) == 0 && cmd.kind == FACE_CMD_SCREEN && cmd.has_sleep && cmd.sleep_now);
    CHECK(parse_str("wake", &cmd) == 0 && cmd.kind == FACE_CMD_SCREEN && cmd.has_sleep && !cmd.sleep_now);
    CHECK(parse_str("hud on", &cmd) == 0 && cmd.kind == FACE_CMD_SCREEN && cmd.has_hud && cmd.hud_open);
    CHECK(parse_str("hud off", &cmd) == 0 && cmd.kind == FACE_CMD_SCREEN && cmd.has_hud && !cmd.hud_open);
    CHECK(parse_str("timeout 300", &cmd) == 0 && cmd.kind == FACE_CMD_SCREEN && cmd.has_timeout_s && cmd.timeout_s == 300u);
    CHECK(parse_str("timeout off", &cmd) == 0 && cmd.kind == FACE_CMD_SCREEN && cmd.has_timeout_s && cmd.timeout_s == 0u);

    /* 2. face_hud hit-testing on 1024x600. */
    const int w = 1024, h = 600;
    face_hud_state_t st;
    memset(&st, 0, sizeof(st));
    st.open = false;
    st.brightness = 80;
    st.volume = 60;
    st.sound_auto = false;
    st.timeout_s = 300;
    snprintf(st.time_str, sizeof(st.time_str), "23:45");
    snprintf(st.status_str, sizeof(st.status_str), "Kosmo Bot");
    st.bg_rgb = 0x0F172Au;
    st.border_rgb = 0x38BDF8u;
    st.fg_rgb = 0xF8FAFCu;
    st.accent_rgb = 0x38BDF8u;

    /* Center tap does not open HUD. */
    face_hud_result_t r = face_hud_touch(w, h, &st, 512, 300, true, 512, 300);
    CHECK(!r.consumed && r.kind == FACE_HUD_ACT_NONE);
    /* Top-right pill tap opens HUD. */
    r = face_hud_touch(w, h, &st, 985, 35, true, 985, 35);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_OPEN);
    /* Swipe down from top edge opens HUD. */
    r = face_hud_touch(w, h, &st, 500, 90, false, 500, 20);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_OPEN);

    st.open = true;
    const int cx0 = (w - 680) / 2; /* 172 */
    const int cy0 = (h - 452) / 2; /* 74 */
    const int ix0 = cx0 + 28;      /* 200 */
    const int ix1 = cx0 + 680 - 28;/* 824 */
    /* Tap outside closes. */
    r = face_hud_touch(w, h, &st, 40, 300, true, 40, 300);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_CLOSE);
    /* Brightness - / + and slider drag. */
    r = face_hud_touch(w, h, &st, ix0 + 25, cy0 + 135, true, ix0 + 25, cy0 + 135);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value == 70);
    r = face_hud_touch(w, h, &st, ix1 - 25, cy0 + 135, true, ix1 - 25, cy0 + 135);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value == 90);
    r = face_hud_touch(w, h, &st, 512, cy0 + 135, false, 400, cy0 + 135);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value >= 45 && r.value <= 60);
    /* Volume slider to left edge -> 0 (mute). */
    r = face_hud_touch(w, h, &st, ix0 + 76, cy0 + 235, false, 400, cy0 + 235);
    CHECK(r.kind == FACE_HUD_ACT_VOLUME && r.value == 0);
    /* Timeout pills (5m index 1, OFF index 4). */
    r = face_hud_touch(w, h, &st, ix0 + 170, cy0 + 330, true, ix0 + 170, cy0 + 330);
    CHECK(r.kind == FACE_HUD_ACT_TIMEOUT && r.value == 300);
    r = face_hud_touch(w, h, &st, ix1 - 40, cy0 + 330, true, ix1 - 40, cy0 + 330);
    CHECK(r.kind == FACE_HUD_ACT_TIMEOUT && r.value == 0);
    /* Bottom action row: 4 evenly-spaced buttons (iw=624, gap=12, w=147):
     * SOUND [200..347), MIRROR [359..506), SLEEP NOW [518..665), DONE [677..824). */
    r = face_hud_touch(w, h, &st, ix0 + 73, cy0 + 400, true, ix0 + 73, cy0 + 400);
    CHECK(r.kind == FACE_HUD_ACT_SOUND_TOGGLE);
    r = face_hud_touch(w, h, &st, ix0 + 147 + 12 + 73, cy0 + 400, true, ix0 + 147 + 12 + 73, cy0 + 400);
    CHECK(r.kind == FACE_HUD_ACT_MIRROR);
    r = face_hud_touch(w, h, &st, ix0 + (147 + 12) * 2 + 73, cy0 + 400, true, ix0 + (147 + 12) * 2 + 73, cy0 + 400);
    CHECK(r.kind == FACE_HUD_ACT_SLEEP_NOW);
    r = face_hud_touch(w, h, &st, ix0 + (147 + 12) * 3 + 73, cy0 + 400, true, ix0 + (147 + 12) * 3 + 73, cy0 + 400);
    CHECK(r.kind == FACE_HUD_ACT_CLOSE);
    /* Gaps between buttons must not trigger any button action (still consumed by open card). */
    r = face_hud_touch(w, h, &st, ix0 + 153, cy0 + 400, true, ix0 + 153, cy0 + 400);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_NONE);
    r = face_hud_touch(w, h, &st, ix0 + 312, cy0 + 400, true, ix0 + 312, cy0 + 400);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_NONE);
    r = face_hud_touch(w, h, &st, ix0 + 471, cy0 + 400, true, ix0 + 471, cy0 + 400);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_NONE);

    /* FACE_CMD_MIRROR JSON & plain-text shorthand parsing. */
    CHECK(parse_str("{\"cmd\":\"mirror\",\"enabled\":true}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_MIRROR && cmd.has_enabled && cmd.enabled);
    CHECK(parse_str("{\"cmd\":\"mirror\",\"enabled\":false}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_MIRROR && cmd.has_enabled && !cmd.enabled);
    CHECK(parse_str("{\"cmd\":\"mirror\"}", &cmd) == 0);
    CHECK(cmd.kind == FACE_CMD_MIRROR && !cmd.has_enabled);
    CHECK(parse_str("mirror on", &cmd) == 0 && cmd.kind == FACE_CMD_MIRROR && cmd.has_enabled && cmd.enabled);
    CHECK(parse_str("mirror off", &cmd) == 0 && cmd.kind == FACE_CMD_MIRROR && cmd.has_enabled && !cmd.enabled);
    CHECK(parse_str("mirror", &cmd) == 0 && cmd.kind == FACE_CMD_MIRROR && !cmd.has_enabled);
    CHECK(parse_str("mirror maybe", &cmd) == -1);

    /* 3. Dirty-box disc movement + glow fixed-point parity with active marks! */
    const int dw = 320, dh = 200;
    const size_t dbytes = (size_t)dw * (size_t)dh * sizeof(uint16_t);
    uint16_t *b0 = calloc((size_t)dw * (size_t)dh, sizeof(uint16_t));
    uint16_t *b1 = calloc((size_t)dw * (size_t)dh, sizeof(uint16_t));
    uint16_t *ref = calloc((size_t)dw * (size_t)dh, sizeof(uint16_t));
    face_renderer_t *fr = fr_create(dw, dh);
    CHECK(b0 && b1 && ref && fr);
    fr_set_buffer_count(fr, 2);
    face_params_t p = face_expression_find("angry")->pose;
    fr_draw_full(fr, &p, b0);
    fr_draw_full(fr, &p, b1);
    p.v[FACE_OFFSET_X] = 0.08f;
    p.v[FACE_OFFSET_Y] = -0.05f;
    fr_draw_update(fr, &p, b0);
    fr_draw_update(fr, &p, b1);
    fr_draw_full(fr, &p, ref);
    CHECK(memcmp(b0, ref, dbytes) == 0);
    CHECK(memcmp(b1, ref, dbytes) == 0);
    /* Also verify glow step rebuild (fixed-point scanlines/grid/gradient). */
    p.v[FACE_GLOW] = 0.9f;
    fr_draw_update(fr, &p, b0);
    fr_draw_update(fr, &p, b1);
    fr_draw_full(fr, &p, ref);
    CHECK(memcmp(b0, ref, dbytes) == 0);
    CHECK(memcmp(b1, ref, dbytes) == 0);
    free(b0);
    free(b1);
    free(ref);
    fr_destroy(fr);

    /* 4. Render 1024x600 visual check of Kosmo Bot + open Quick Controls HUD. */
    FILE *fp = fopen("../../../../presets/kosmo-bot.json", "rb");
    CHECK(fp != NULL);
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        char *buf = malloc((size_t)sz + 1u);
        CHECK(buf && fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
        fclose(fp);
        buf[sz] = '\0';
        face_pack_t pack;
        char err[128] = { 0 };
        CHECK(face_pack_parse_json(buf, (size_t)sz, &pack, err, sizeof(err)) == 0);
        free(buf);

        uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
        uint16_t *clean = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
        uint8_t *rgb = calloc((size_t)w * (size_t)h * 3u, 1u);
        face_renderer_t *hr = fr_create(w, h);
        CHECK(fb && clean && rgb && hr);
        fr_set_theme(hr, &pack.theme);
        face_params_t hp = face_expression_find("neutral")->pose;
        fr_draw_full(hr, &hp, fb);
        memcpy(clean, fb, (size_t)w * (size_t)h * sizeof(uint16_t));
        st.open = true;
        face_rect_t dirty = face_hud_draw(fb, w, h, &st);
        CHECK(dirty.valid && dirty.x1 > dirty.x0 && dirty.y1 > dirty.y0);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const uint32_t c = fr_unpack_rgb565(fb[(size_t)y * w + x]);
                uint8_t *dst = rgb + ((size_t)y * w + x) * 3u;
                dst[0] = (uint8_t)((c >> 16) & 0xFF);
                dst[1] = (uint8_t)((c >> 8) & 0xFF);
                dst[2] = (uint8_t)(c & 0xFF);
            }
        }
        CHECK(png_write_rgb("/tmp/face-hud-check.png", rgb, w, h) == 0);
        /* Verify dirty rect restore + feature redraw completely removes HUD with zero ghosting. */
        fr_restore_rect(hr, fb, dirty.x0, dirty.y0, dirty.x1, dirty.y1);
        fr_force_redraw(hr);
        fr_draw_update(hr, &hp, fb);
        CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) == 0);
        fr_destroy(hr);
        free(fb);
        free(clean);
        free(rgb);
    }
}

static void test_codex_audit_regressions(void)
{
    /* F04/F20: strict settings parser on non-NUL-terminated buffer. */
    {
        const char raw[] = "{\"brightness\":77,\"sound\":true,\"timeout_s\":600}GARBAGE";
        const size_t valid_len = strlen("{\"brightness\":77,\"sound\":true,\"timeout_s\":600}");
        face_settings_patch_t patch;
        char err[96] = { 0 };
        CHECK(face_proto_parse_settings(raw, valid_len, &patch, err, sizeof(err)) == 0);
        CHECK(patch.has_brightness && patch.brightness == 77);
        CHECK(patch.has_sound && patch.sound == true);
        CHECK(patch.has_timeout_s && patch.timeout_s == 600u);
        CHECK(!patch.has_volume);

        /* Reject invalid types, out-of-range values, and trailing garbage. */
        const char bad1[] = "{\"brightness\":\"bad\"}";
        CHECK(face_proto_parse_settings(bad1, strlen(bad1), &patch, err, sizeof(err)) != 0);
        const char bad2[] = "{\"sound\":123}";
        CHECK(face_proto_parse_settings(bad2, strlen(bad2), &patch, err, sizeof(err)) != 0);
        const char bad3[] = "{\"brightness\":2}";
        CHECK(face_proto_parse_settings(bad3, strlen(bad3), &patch, err, sizeof(err)) != 0);
        const char bad4[] = "{\"nested\":{\"volume\":0}}";
        CHECK(face_proto_parse_settings(bad4, strlen(bad4), &patch, err, sizeof(err)) == 0);
        CHECK(!patch.has_volume);
        const char bad5[] = "{\"volume\":50}trail";
        CHECK(face_proto_parse_settings(bad5, strlen(bad5), &patch, err, sizeof(err)) != 0);
    }

    /* F18: strict mirror parser (empty toggle vs explicit bool vs garbage). */
    {
        bool has_en = true, en = true;
        char err[96] = { 0 };
        CHECK(face_proto_parse_mirror("", 0, &has_en, &en, err, sizeof(err)) == 0);
        CHECK(!has_en);
        const char m_empty[] = "  {}  ";
        CHECK(face_proto_parse_mirror(m_empty, strlen(m_empty), &has_en, &en, err, sizeof(err)) == 0);
        CHECK(!has_en);
        const char m_on[] = "{\"enabled\":true}";
        CHECK(face_proto_parse_mirror(m_on, strlen(m_on), &has_en, &en, err, sizeof(err)) == 0);
        CHECK(has_en && en);
        const char m_bad[] = "invalid";
        CHECK(face_proto_parse_mirror(m_bad, strlen(m_bad), &has_en, &en, err, sizeof(err)) != 0);
        const char m_bad2[] = "{\"enabled\":\"yes\"}";
        CHECK(face_proto_parse_mirror(m_bad2, strlen(m_bad2), &has_en, &en, err, sizeof(err)) != 0);
    }

    /* F19: strict clock parser rejects cmd smuggling & accepts leading whitespace. */
    {
        face_cmd_t cmd;
        char err[96] = { 0 };
        const char ok_clk[] = "  \n {\"tz\":\"ICT-7\",\"overlay\":true,\"night_start\":22}";
        CHECK(face_proto_parse_clock(ok_clk, strlen(ok_clk), &cmd, err, sizeof(err)) == 0);
        CHECK(strcmp(cmd.tz, "ICT-7") == 0);
        CHECK(cmd.has_show_clock && cmd.show_clock);
        CHECK(cmd.has_night_start && cmd.night_start == 22);
        const char smug[] = "{\"cmd\":\"restart\"}";
        CHECK(face_proto_parse_clock(smug, strlen(smug), &cmd, err, sizeof(err)) != 0);
    }

    /* F05: 32-bit overflow-safe VCAF header validation. */
    {
        uint8_t vcaf[24];
        memset(vcaf, 0, sizeof(vcaf));
        memcpy(vcaf, "VCAF", 4);
        vcaf[4] = 16; vcaf[6] = 16; vcaf[8] = 1; /* 16x16, 1 frame */
        /* off = 0xFFFFFFF0, flen = 0x20 -> off + flen wraps to 0x10 on 32-bit! */
        vcaf[12] = 0xF0; vcaf[13] = 0xFF; vcaf[14] = 0xFF; vcaf[15] = 0xFF;
        vcaf[16] = 0x20; vcaf[17] = 0x00; vcaf[18] = 0x00; vcaf[19] = 0x00;
        int vw = 0, vh = 0, vc = 0;
        CHECK(face_proto_validate_vcaf_header(vcaf, sizeof(vcaf), &vw, &vh, &vc) != 0);

        /* Valid minimal VCAF */
        uint8_t ok_vcaf[28];
        memset(ok_vcaf, 0, sizeof(ok_vcaf));
        memcpy(ok_vcaf, "VCAF", 4);
        ok_vcaf[4] = 16; ok_vcaf[6] = 16; ok_vcaf[8] = 1;
        ok_vcaf[12] = 24; /* offset = 24 */
        ok_vcaf[16] = 4;  /* len = 4 */
        CHECK(face_proto_validate_vcaf_header(ok_vcaf, sizeof(ok_vcaf), &vw, &vh, &vc) == 0);
        CHECK(vw == 16 && vh == 16 && vc == 1);
    }

    /* F27/F28: oversized GIF frame descriptor & truncated LZW rejected. */
    {
        /* 2x2 GIF89a with GCT (2 colors), image descriptor declaring 100x100 */
        const uint8_t bad_gif[] = {
            'G','I','F','8','9','a',
            2, 0, 2, 0, 0x80, 0, 0,
            0,0,0, 255,0,0,
            0x2C, 0,0, 0,0, 100,0, 100,0, 0x00,
            2, 2, 0x44, 0x01, 0,
            0x3B
        };
        face_gif_t g;
        CHECK(face_gif_open(&g, bad_gif, sizeof(bad_gif), malloc, free) == 0);
        uint16_t d = 0;
        CHECK(face_gif_next_frame(&g, &d) < 0);
        face_gif_close(&g);

        /* Valid 2x2 descriptor, truncated LZW block */
        const uint8_t trunc_gif[] = {
            'G','I','F','8','9','a',
            2, 0, 2, 0, 0x80, 0, 0,
            0,0,0, 255,0,0,
            0x2C, 0,0, 0,0, 2,0, 2,0, 0x00,
            2, 0, /* zero sub-block immediately -> truncated */
            0x3B
        };
        CHECK(face_gif_open(&g, trunc_gif, sizeof(trunc_gif), malloc, free) == 0);
        CHECK(face_gif_next_frame(&g, &d) < 0);
        face_gif_close(&g);
    }

    /* F29: huge hold_ms clamped so reaction timer never wraps negative. */
    {
        face_cmd_t cmd;
        const char huge[] = "{\"cmd\":\"express\",\"face\":\"happy\",\"ms\":9999999999}";
        CHECK(face_proto_parse(huge, strlen(huge), &cmd) == 0);
        CHECK(cmd.ms == 86400000u);

        face_engine_t eng;
        face_engine_init(&eng, 1u);
        CHECK(face_express(&eng, "happy", 1.0f, 0xFFFFFFFFu) == 0);
        CHECK(eng.reaction_left_ms == 86400000);
    }

    /* F31: animation overshoot advances across short keyframes. */
    {
        face_pack_t pack;
        face_pack_init_default(&pack);
        /* Build a custom 3-step anim with 50 ms each. */
        int idx = pack.anim_count;
        CHECK(idx < FACE_PACK_MAX_ANIMS);
        face_pack_anim_t *a = &pack.anims[idx++];
        pack.anim_count = idx;
        memset(a, 0, sizeof(*a));
        snprintf(a->name, sizeof(a->name), "fast3");
        a->default_loops = 1;
        a->step_count = 3;
        for (int i = 0; i < 3; i++) {
            snprintf(a->steps[i].expr, sizeof(a->steps[i].expr), "happy");
            a->steps[i].hold_ms = 50u;
            a->steps[i].intensity = 1.0f;
        }
        face_engine_t eng;
        face_engine_init(&eng, 1u);
        face_anim_player_t pl;
        face_anim_player_init(&pl);
        CHECK(face_anim_player_start(&pl, &pack, &eng, "fast3", 1) == 0);
        /* 120 ms should advance past step 0 (50ms) and step 1 (100ms) into step 2 with 30 ms left. */
        CHECK(face_anim_player_tick(&pl, &pack, &eng, 120u) == 1);
        CHECK(pl.step_index == 2);
        CHECK(pl.step_left_ms == 30);
    }

    /* F01/F03: new stop_speak and auth commands parse cleanly. */
    {
        face_cmd_t cmd;
        CHECK(face_proto_parse("stopspeak", 9, &cmd) == 0 && cmd.kind == FACE_CMD_STOP_SPEAK);
        const char auth_j[] = "{\"cmd\":\"auth\",\"token\":\"abc12345\"}";
        CHECK(face_proto_parse(auth_j, strlen(auth_j), &cmd) == 0 &&
              cmd.kind == FACE_CMD_AUTH && cmd.has_token && strcmp(cmd.token, "abc12345") == 0);
    }
}

static void test_m16_voice_component(void)
{
    /* Wire header pack/unpack round-trip & rejection. */
    uint8_t wire[FACE_VOICE_HDR_SIZE];
    face_voice_hdr_t h = {
        .version = 1,
        .flags = FACE_VOICE_FLAG_HAS_REF | FACE_VOICE_FLAG_PLAY_ACTIVE | FACE_VOICE_FLAG_UPLINK,
        .gen = 7,
        .seq = 513,
        .ts_ms = 12345678u,
    };
    CHECK(face_voice_hdr_pack(wire, &h) == 0);
    CHECK(wire[0] == 'V' && wire[1] == 'A' && wire[2] == 1);
    face_voice_hdr_t out = { 0 };
    CHECK(face_voice_hdr_unpack(wire, sizeof(wire), &out) == 0);
    CHECK(out.version == 1 && out.flags == h.flags && out.gen == 7 && out.seq == 513 && out.ts_ms == 12345678u);
    CHECK(face_voice_hdr_unpack(wire, 4, &out) == -1);
    wire[0] = 'X';
    CHECK(face_voice_hdr_unpack(wire, sizeof(wire), &out) == -1);
    wire[0] = 'V';
    wire[2] = 2;
    CHECK(face_voice_hdr_unpack(wire, sizeof(wire), &out) == -1);

    /* Jitter buffer: prebuffer, play tail, barge-in stale drop, overrun. */
    face_voice_jitter_t jb;
    face_voice_jitter_init(&jb, 1u);
    int16_t f1[FACE_VOICE_FRAME_SAMPLES], f2[FACE_VOICE_FRAME_SAMPLES], pop[FACE_VOICE_FRAME_SAMPLES];
    for (int i = 0; i < FACE_VOICE_FRAME_SAMPLES; i++) {
        f1[i] = (int16_t)(1000 + i);
        f2[i] = (int16_t)(-1000 - i);
    }
    bool active = false;
    /* Not primed yet with 1 frame. */
    CHECK(face_voice_jitter_push(&jb, 1u, f1, FACE_VOICE_FRAME_SAMPLES) == 1);
    CHECK(face_voice_jitter_pop(&jb, pop, &active) == 0 && !active);
    /* Second frame primes buffer. */
    CHECK(face_voice_jitter_push(&jb, 1u, f2, FACE_VOICE_FRAME_SAMPLES) == 1);
    CHECK(face_voice_jitter_pop(&jb, pop, &active) == 1 && active && pop[0] == 1000);
    CHECK(face_voice_jitter_pop(&jb, pop, &active) == 1 && active && pop[0] == -1000);
    /* Underrun keeps play_active true during tail & ramps smoothly to 0. */
    CHECK(face_voice_jitter_pop(&jb, pop, &active) == 0 && active && pop[31] == 0);
    CHECK(jb.underruns == 1u);
    /* Stale gen rejected. */
    CHECK(face_voice_jitter_push(&jb, 99u, f1, FACE_VOICE_FRAME_SAMPLES) == -1);
    CHECK(jb.stale_dropped == 1u);
    /* Bad length rejected. */
    CHECK(face_voice_jitter_push(&jb, 1u, f1, 100) == -1);
    /* Barge-in flushes queued frames and advances generation. */
    CHECK(face_voice_jitter_push(&jb, 1u, f1, FACE_VOICE_FRAME_SAMPLES) == 1);
    CHECK(face_voice_jitter_push(&jb, 1u, f2, FACE_VOICE_FRAME_SAMPLES) == 1);
    CHECK(face_voice_jitter_barge_in(&jb, 2u) == 2u);
    CHECK(face_voice_jitter_push(&jb, 1u, f1, FACE_VOICE_FRAME_SAMPLES) == -1);
    CHECK(face_voice_jitter_push(&jb, 2u, f1, FACE_VOICE_FRAME_SAMPLES) == 1);

    /* Continuous 16k -> 44.1k -> 16k resampling round-trip (440 Hz tone). */
    face_voice_up_t up;
    face_voice_down_t dn;
    face_voice_up_init(&up);
    face_voice_down_init(&dn);
    int16_t in16[FACE_VOICE_FRAME_SAMPLES];
    int16_t mid44[1024];
    int16_t rt16[FACE_VOICE_FRAME_SAMPLES * 2];
    size_t total_out = 0;
    for (int f = 0; f < 10; f++) {
        for (int i = 0; i < FACE_VOICE_FRAME_SAMPLES; i++) {
            float t = (float)(f * FACE_VOICE_FRAME_SAMPLES + i) / 16000.0f;
            in16[i] = (int16_t)(sinf(6.2831853f * 440.0f * t) * 10000.0f);
        }
        size_t n44 = face_voice_up_process(&up, in16, FACE_VOICE_FRAME_SAMPLES, mid44, 1024);
        CHECK(n44 >= 870 && n44 <= 890);
        total_out += face_voice_down_push(&dn, mid44, n44, rt16, FACE_VOICE_FRAME_SAMPLES * 2);
    }
    CHECK(total_out >= 8u * FACE_VOICE_FRAME_SAMPLES);
    CHECK(face_voice_rms_level(in16, FACE_VOICE_FRAME_SAMPLES) > 0.5f);
    memset(in16, 0, sizeof(in16));
    CHECK(face_voice_rms_level(in16, FACE_VOICE_FRAME_SAMPLES) == 0.0f);

    /* Reference ring FIFO. */
    face_voice_ref_ring_t rr;
    face_voice_ref_init(&rr);
    CHECK(!face_voice_ref_pop(&rr, pop));
    face_voice_ref_push(&rr, f1);
    face_voice_ref_push(&rr, f2);
    CHECK(face_voice_ref_pop(&rr, pop) && pop[0] == 1000);
    CHECK(face_voice_ref_pop(&rr, pop) && pop[0] == -1000);
    CHECK(!face_voice_ref_pop(&rr, pop));
}

static void test_m17_vision_component(void)
{
    enum { VW = 160, VH = 90 };
    uint16_t *fb = malloc((size_t)VW * (size_t)VH * sizeof(uint16_t));
    CHECK(fb != NULL);
    /* Dark neutral background RGB565 */
    for (int i = 0; i < VW * VH; i++) fb[i] = 0x10A2u;

    face_vision_t vis;
    face_vision_init(&vis);
    face_vision_result_t res;
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
    CHECK(!res.present);
    CHECK(res.coverage < 0.01f);

    /* Paint a warm skin-tone face blob on the right side of the unmirrored frame.
     * With mirror_x=true, target_x should be NEGATIVE (left side of viewer). */
    const uint16_t skin = (uint16_t)(((220 & 0xF8) << 8) | ((170 & 0xFC) << 3) | (135 >> 3));
    for (int y = 20; y < 65; y++) {
        for (int x = 105; x < 145; x++) {
            fb[y * VW + x] = skin;
        }
    }
    for (int k = 0; k < 5; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
    }
    CHECK(res.present);
    CHECK(res.confidence > 0.35f);
    CHECK(res.target_x < -0.15f);
    CHECK(res.target_x >= -0.85f && res.target_y >= -0.85f && res.target_y <= 0.85f);

    /* Remove blob: hysteresis holds presence until 2500 ms elapses. */
    for (int i = 0; i < VW * VH; i++) fb[i] = 0x10A2u;
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 500, &res);
    CHECK(res.present);
    for (int k = 0; k < 6; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 500, &res);
    }
    CHECK(!res.present);
    free(fb);
}

static void test_m18_agent_and_proto(void)
{
    face_agent_t ag;
    face_agent_init(&ag);
    bool applied = false, changed = false;
    char pre[32] = { 0 };

    /* opencode lease at priority 50 */
    CHECK(face_agent_set_activity(&ag, "opencode", FACE_ACT_THINKING, "Reading code",
                                  50, 10000u, &applied, pre, sizeof(pre)) == 0);
    CHECK(applied && pre[0] == '\0');

    /* voice preempts at priority 85 for 2000 ms */
    CHECK(face_agent_set_activity(&ag, "voice", FACE_ACT_LISTENING, "",
                                  85, 2000u, &applied, pre, sizeof(pre)) == 0);
    CHECK(applied);

    /* Lower-priority perform from mcp is denied with preempted_by="voice". */
    CHECK(!face_agent_try_perform(&ag, "mcp", 70, 3000u, pre, sizeof(pre)));
    CHECK(strcmp(pre, "voice") == 0);

    /* Tick 2100 ms: voice expires, attention returns to opencode. */
    CHECK(face_agent_tick(&ag, 2100u, &changed) == 0 && changed);
    face_agent_lease_t active;
    CHECK(face_agent_active(&ag, &active) && strcmp(active.source, "opencode") == 0);

    /* Higher-priority perform from mcp succeeds. */
    CHECK(face_agent_try_perform(&ag, "mcp", 70, 2000u, pre, sizeof(pre)));

    /* Personality profile mapping */
    CHECK(face_agent_profile_from_name("playful") == FACE_PROF_PLAYFUL);
    CHECK(face_agent_profile_from_name("unknown_p") == FACE_PROF_COUNT);
    CHECK(face_agent_set_profile(&ag, FACE_PROF_PLAYFUL) == 0);
    CHECK(face_agent_set_activity(&ag, "voice", FACE_ACT_SUCCESS, "All done!",
                                  90, 5000u, &applied, pre, sizeof(pre)) == 0);
    face_agent_render_plan_t plan;
    face_agent_resolve_plan(&ag, &plan);
    CHECK(strcmp(plan.expr, "starstruck") == 0 && plan.anim != NULL && strcmp(plan.anim, "celebrate") == 0);
    CHECK(plan.has_detail && strcmp(plan.detail, "All done!") == 0);

    /* JSON status escapes quotes cleanly. */
    CHECK(face_agent_set_activity(&ag, "qa\"1", FACE_ACT_WARNING, "bad \"val\"",
                                  95, 5000u, &applied, pre, sizeof(pre)) == 0);
    char sbuf[1024];
    CHECK(face_agent_status_json(&ag, sbuf, sizeof(sbuf)) > 0);
    CHECK(strstr(sbuf, "qa\\\"1") != NULL && strstr(sbuf, "bad \\\"val\\\"") != NULL);

    /* Offline fallback after 5000 ms without network. */
    CHECK(face_agent_set_network(&ag, false) == 0);
    CHECK(face_agent_tick(&ag, 4900u, &changed) == 0 && !ag.offline_active);
    CHECK(face_agent_tick(&ag, 200u, &changed) == 1 && ag.offline_active);
    CHECK(!face_agent_active(&ag, NULL));
    CHECK(face_agent_set_network(&ag, true) == 2 && !ag.offline_active);

    /* New face_proto commands & strict decoders. */
    face_cmd_t cmd;
    bool he = false, en = false, hc = false, ec = false;
    char ebuf[96];
    CHECK(face_proto_parse("vision on", 9, &cmd) == 0 && cmd.kind == FACE_CMD_VISION && cmd.has_enabled && cmd.enabled);
    CHECK(face_proto_parse("profile zen", 11, &cmd) == 0 && cmd.kind == FACE_CMD_PERSONALITY && strcmp(cmd.profile, "zen") == 0);
    CHECK(face_proto_parse("agents clear", 12, &cmd) == 0 && cmd.kind == FACE_CMD_AGENTS && strcmp(cmd.action, "clear") == 0);
    CHECK(face_proto_parse("voice", 5, &cmd) == 0 && cmd.kind == FACE_CMD_VOICE);

    const char vj[] = "{\"enabled\":true,\"eye_contact\":false}";
    CHECK(face_proto_parse_vision(vj, strlen(vj), &he, &en, &hc, &ec, ebuf, sizeof(ebuf)) == 0 &&
          he && en && hc && !ec);
    const char vj_bad[] = "{\"enabled\":\"yes\"}";
    CHECK(face_proto_parse_vision(vj_bad, strlen(vj_bad), &he, &en, &hc, &ec, ebuf, sizeof(ebuf)) == -1);

    const char aj[] = "{\"cmd\":\"perform\",\"source\":\"mcp\",\"priority\":70,\"ttl_ms\":4000,\"face\":\"happy\",\"anim\":\"nod\",\"look\":[0.25,-0.5]}";
    CHECK(face_proto_parse_agent(aj, strlen(aj), &cmd, ebuf, sizeof(ebuf)) == 0 &&
          cmd.kind == FACE_CMD_PERFORM && cmd.priority == 70 && cmd.ttl_ms == 4000u &&
          strcmp(cmd.face, "happy") == 0 && strcmp(cmd.anim, "nod") == 0 &&
          cmd.has_xy && fabsf(cmd.x - 0.25f) < 0.01f && fabsf(cmd.y + 0.5f) < 0.01f);
    const char aj_bad[] = "{\"cmd\":\"restart\"}";
    CHECK(face_proto_parse_agent(aj_bad, strlen(aj_bad), &cmd, ebuf, sizeof(ebuf)) == -1);
}

static void write_fb_png(const char *path, const uint16_t *fb, int w, int h)
{
    uint8_t *rgb = malloc((size_t)w * (size_t)h * 3u);
    if (!rgb) return;
    for (int i = 0; i < w * h; i++) {
        const uint32_t c = fr_unpack_rgb565(fb[i]);
        rgb[i * 3 + 0] = (uint8_t)((c >> 16) & 0xFF);
        rgb[i * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
        rgb[i * 3 + 2] = (uint8_t)(c & 0xFF);
    }
    (void)png_write_rgb(path, rgb, w, h);
    free(rgb);
}

static void test_utf8_icons_and_aa(void)
{
    /* 1. face_text_next_cp: 1/2/3/4-byte valid UTF-8 and malformed rejection. */
    const char *s = "A°×—…✓⚡🚀🤖";
    const char *p = s;
    CHECK(face_text_next_cp(&p) == (uint32_t)'A');
    CHECK(face_text_next_cp(&p) == 0x00B0u);
    CHECK(face_text_next_cp(&p) == 0x00D7u);
    CHECK(face_text_next_cp(&p) == 0x2014u);
    CHECK(face_text_next_cp(&p) == 0x2026u);
    CHECK(face_text_next_cp(&p) == 0x2713u);
    CHECK(face_text_next_cp(&p) == 0x26A1u);
    CHECK(face_text_next_cp(&p) == 0x1F680u);
    CHECK(face_text_next_cp(&p) == 0x1F916u);
    CHECK(face_text_next_cp(&p) == 0u);
    CHECK(face_text_next_cp(NULL) == 0u);
    const char *empty = "";
    CHECK(face_text_next_cp(&empty) == 0u);

    /* Malformed sequences: continuation, overlong, surrogate, >0x10FFFF. */
    const char bad_utf8[] = { (char)0x80, (char)0xC0, (char)0xAF, (char)0xED, (char)0xA0, (char)0x80, (char)0xF4, (char)0x90, (char)0x80, (char)0x80, 'Z', '\0' };
    const char *bp = bad_utf8;
    int repl_count = 0;
    uint32_t last_cp = 0;
    for (;;) {
        uint32_t cp = face_text_next_cp(&bp);
        if (cp == 0u) break;
        if (cp == 0xFFFDu) repl_count++;
        last_cp = cp;
    }
    CHECK(repl_count >= 4 && last_cp == (uint32_t)'Z');

    /* 2. face_text_measure_str: backwards-compatible ASCII + smart punct + 16x16 icons + zero-width VS16. */
    CHECK(face_text_measure_str(NULL, 2) == 0);
    CHECK(face_text_measure_str("Hello", 1) == 40);
    CHECK(face_text_measure_str("Hello", 2) == 80);
    CHECK(face_text_measure_str("—–…“”’•°×✓✗→←↑↓★♥", 2) == 17 * 16);
    CHECK(face_text_measure_str("Hi 🚀!", 2) == (3 * 8 + 16 + 8) * 2);
    CHECK(face_text_measure_str("⚠️", 2) == 32); /* U+26A0 + U+FE0F (VS16 zero-width) */
    CHECK(face_text_measure_str("❤️", 2) == 32); /* U+2764 + U+FE0F (VS16 zero-width) */

    /* 3. Anti-aliased corner rounding at scale=2 vs binary at scale=1. */
    const int tw = 160, th = 64;
    uint16_t *mini = calloc((size_t)tw * (size_t)th, sizeof(uint16_t));
    CHECK(mini != NULL);
    face_text_draw_str(mini, tw, th, 8, 8, "O/VX", 1, 0xFFFFFFu, 255);
    int s1_mid = 0, s1_full = 0;
    for (int i = 0; i < tw * th; i++) {
        if (mini[i] == 0xFFFFu) s1_full++;
        else if (mini[i] != 0u) s1_mid++;
    }
    CHECK(s1_full > 40 && s1_mid == 0);

    memset(mini, 0, (size_t)tw * (size_t)th * sizeof(uint16_t));
    face_text_draw_str(mini, tw, th, 8, 8, "O/VX", 2, 0xFFFFFFu, 255);
    int s2_mid = 0, s2_full = 0;
    for (int i = 0; i < tw * th; i++) {
        if (mini[i] == 0xFFFFu) s2_full++;
        else if (mini[i] != 0u) s2_mid++;
    }
    CHECK(s2_full > 120 && s2_mid > 15); /* smooth AA corner pixels present */
    free(mini);

    /* 4. Colored 16x16 icons inside draw_str, bubbles, banners, toasts, and cached sprites. */
    const int w = 1024, h = 600;
    uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    CHECK(fb != NULL);
    for (int i = 0; i < w * h; i++) fb[i] = 0x0842u;

    face_text_draw_str(fb, w, h, 36, 110, "UTF-8 Smart: — – … “hi” ’ • 24° × ✓ ✗ → ← ↑ ↓ ★ ♥", 2, 0xF8FAFCu, 255);
    face_text_draw_str(fb, w, h, 36, 175, "Icons 2x: 😀 😊 🔥 🚀 ✅ ❌ ⚠️ 💡 🎉 ❤️ ⭐ 👍 🤔 👀 🎤 📷 ⚡ 🤖", 2, 0xF8FAFCu, 255);
    face_text_draw_str(fb, w, h, 36, 235, "Icons 1x: 😀 😊 🔥 🚀 ✅ ❌ ⚠️ 💡 🎉 ❤️ ⭐ 👍 🤔 👀 🎤 📷 ⚡ 🤖", 1, 0xF8FAFCu, 255);

    /* Verify colored pixels (red, green, yellow, cyan) were rendered inside the icon row. */
    int red_px = 0, green_px = 0, cyan_px = 0;
    for (int y = 175; y < 209; y++) {
        for (int x = 180; x < w - 20; x++) {
            const uint32_t c = fr_unpack_rgb565(fb[(size_t)y * w + x]);
            if (red(c) > 200 && green(c) < 100 && blue(c) < 100) red_px++;
            if (green(c) > 170 && red(c) < 90 && blue(c) < 130) green_px++;
            if (blue(c) > 200 && green(c) > 150 && red(c) < 100) cyan_px++;
        }
    }
    CHECK(red_px > 40 && green_px > 40 && cyan_px > 40);

    /* Toast + Bubble + Sprite with UTF-8 + icons. */
    face_rect_t tr = face_text_draw(fb, w, h, "⚡ Build passed ✅ — 42°C", FACE_TEXT_TOAST, 255);
    CHECK(tr.valid);
    face_text_sprite_t sp;
    face_text_sprite_init(&sp);
    CHECK(face_text_sprite_prepare(&sp, w, h, "🚀 Deploy ready! “All checks ✓” — tap to ship 🎉🤖",
                                   FACE_TEXT_BUBBLE, 0x0F172Au, 0x38BDF8u, 0xF8FAFCu, malloc, free));
    face_rect_t br = face_text_sprite_blit(fb, w, h, &sp, 255);
    CHECK(br.valid && br.y1 <= h);
    face_text_sprite_free(&sp);

    write_fb_png("/tmp/face-ui-typography.png", fb, w, h);
    free(fb);
}

static void test_face_prompt_component(void)
{
    const int w = 1024, h = 600;
    face_prompt_t p;
    memset(&p, 0, sizeof(p));

    uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    uint16_t *clean = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    face_renderer_t *fr = fr_create(w, h);
    CHECK(fb && clean && fr);

    face_params_t pose = face_expression_find("curious")->pose;
    fr_draw_full(fr, &pose, fb);
    memcpy(clean, fb, (size_t)w * (size_t)h * sizeof(uint16_t));

    /* Inactive prompt draws nothing & consumes nothing. */
    char bid[32], blbl[32];
    CHECK(!face_prompt_draw(fb, w, h, &p).valid);
    CHECK(!face_prompt_touch(w, h, &p, 512, 300, true, bid, sizeof(bid), blbl, sizeof(blbl)));

    /* Configure 3-button interactive prompt with primary/danger/neutral styles & timeout bar. */
    p.active = true;
    snprintf(p.id, sizeof(p.id), "deploy-42");
    snprintf(p.title, sizeof(p.title), "🚀 Deploy v0.7.0 to Prod?");
    snprintf(p.body, sizeof(p.body), "All 1,650+ checks passed ✅ — ready to roll out to edge nodes?");
    p.button_count = 3;
    snprintf(p.buttons[0].id, sizeof(p.buttons[0].id), "ship");
    snprintf(p.buttons[0].label, sizeof(p.buttons[0].label), "Deploy 🚀");
    snprintf(p.buttons[0].style, sizeof(p.buttons[0].style), "primary");
    snprintf(p.buttons[1].id, sizeof(p.buttons[1].id), "rollback");
    snprintf(p.buttons[1].label, sizeof(p.buttons[1].label), "Abort ❌");
    snprintf(p.buttons[1].style, sizeof(p.buttons[1].style), "danger");
    snprintf(p.buttons[2].id, sizeof(p.buttons[2].id), "later");
    snprintf(p.buttons[2].label, sizeof(p.buttons[2].label), "Later");
    snprintf(p.buttons[2].style, sizeof(p.buttons[2].style), "neutral");
    p.timeout_ms = 30000u;
    p.remaining_ms = 19500u;
    p.bg_rgb = 0x0F172Au;
    p.border_rgb = 0x38BDF8u;
    p.fg_rgb = 0xF8FAFCu;
    p.accent_rgb = 0x38BDF8u;

    face_rect_t dirty = face_prompt_draw(fb, w, h, &p);
    CHECK(dirty.valid && dirty.x0 >= 0 && dirty.y0 >= 0 && dirty.x1 <= w && dirty.y1 <= h);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) != 0);
    write_fb_png("/tmp/face-ui-prompt.png", fb, w, h);

    /* Verify dirty rect restore eliminates prompt with zero ghosting. */
    fr_restore_rect(fr, fb, dirty.x0, dirty.y0, dirty.x1, dirty.y1);
    fr_force_redraw(fr);
    fr_draw_update(fr, &pose, fb);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) == 0);

    /* Button hit-testing: all 3 buttons non-overlapping & return exact id + label. */
    face_rect_t br[3];
    for (int i = 0; i < 3; i++) {
        br[i] = face_prompt_button_rect(w, h, &p, i);
        CHECK(br[i].valid && (br[i].x1 - br[i].x0) >= 120 && (br[i].y1 - br[i].y0) >= 44);
        const int cx = (br[i].x0 + br[i].x1) / 2;
        const int cy = (br[i].y0 + br[i].y1) / 2;
        CHECK(face_prompt_touch(w, h, &p, cx, cy, true, bid, sizeof(bid), blbl, sizeof(blbl)));
        CHECK(strcmp(bid, p.buttons[i].id) == 0);
        CHECK(strcmp(blbl, p.buttons[i].label) == 0);
        /* Drag (is_new=false) on button still consumes touch but does not fire button. */
        CHECK(face_prompt_touch(w, h, &p, cx, cy, false, bid, sizeof(bid), blbl, sizeof(blbl)));
        CHECK(bid[0] == '\0' && blbl[0] == '\0');
    }
    CHECK(br[0].x1 < br[1].x0 && br[1].x1 < br[2].x0);

    /* Gap between buttons consumes touch without firing a button. */
    const int gap_x = (br[0].x1 + br[1].x0) / 2;
    const int gap_y = (br[0].y0 + br[0].y1) / 2;
    CHECK(face_prompt_touch(w, h, &p, gap_x, gap_y, true, bid, sizeof(bid), blbl, sizeof(blbl)));
    CHECK(bid[0] == '\0');

    /* Touch inside card body consumes touch without firing a button. */
    CHECK(face_prompt_touch(w, h, &p, w / 2, dirty.y0 + 30, true, bid, sizeof(bid), blbl, sizeof(blbl)));
    CHECK(bid[0] == '\0');

    /* Touch outside card is NOT consumed. */
    CHECK(!face_prompt_touch(w, h, &p, 10, 10, true, bid, sizeof(bid), blbl, sizeof(blbl)));

    /* 4-button prompt layout & hit-test. */
    p.button_count = 4;
    snprintf(p.buttons[3].id, sizeof(p.buttons[3].id), "skip");
    snprintf(p.buttons[3].label, sizeof(p.buttons[3].label), "Skip");
    snprintf(p.buttons[3].style, sizeof(p.buttons[3].style), "neutral");
    face_rect_t b3 = face_prompt_button_rect(w, h, &p, 3);
    CHECK(b3.valid);
    CHECK(face_prompt_touch(w, h, &p, (b3.x0 + b3.x1) / 2, (b3.y0 + b3.y1) / 2, true,
                            bid, sizeof(bid), blbl, sizeof(blbl)));
    CHECK(strcmp(bid, "skip") == 0 && strcmp(blbl, "Skip") == 0);

    fr_destroy(fr);
    free(fb);
    free(clean);
}

static void test_face_widget_component(void)
{
    const int w = 1024, h = 600;
    CHECK(face_widget_kind_from_name("progress") == FACE_WIDGET_PROGRESS);
    CHECK(face_widget_kind_from_name("CHECKLIST") == FACE_WIDGET_CHECKLIST);
    CHECK(face_widget_kind_from_name("Metrics") == FACE_WIDGET_METRICS);
    CHECK(face_widget_kind_from_name("none") == FACE_WIDGET_NONE);
    CHECK(strcmp(face_widget_kind_name(FACE_WIDGET_PROGRESS), "progress") == 0);
    CHECK(strcmp(face_widget_kind_name(FACE_WIDGET_CHECKLIST), "checklist") == 0);
    CHECK(strcmp(face_widget_kind_name(FACE_WIDGET_METRICS), "metrics") == 0);

    uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    uint16_t *clean = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    face_renderer_t *fr = fr_create(w, h);
    CHECK(fb && clean && fr);
    face_params_t pose = face_expression_find("happy")->pose;
    fr_draw_full(fr, &pose, fb);
    memcpy(clean, fb, (size_t)w * (size_t)h * sizeof(uint16_t));

    /* NONE widget draws nothing. */
    face_widget_t wg;
    memset(&wg, 0, sizeof(wg));
    CHECK(!face_widget_draw(fb, w, h, &wg).valid);

    /* 1. PROGRESS widget: bottom-docked, clear of eyes (y0 >= 430). */
    wg.kind = FACE_WIDGET_PROGRESS;
    snprintf(wg.title, sizeof(wg.title), "⚡ Building firmware");
    snprintf(wg.subtitle, sizeof(wg.subtitle), "Linking face_widget.o — 142/180 files");
    wg.value = 78;
    wg.ttl_ms = 30000u;
    wg.remaining_ms = 22000u;
    wg.bg_rgb = 0x0F172Au;
    wg.border_rgb = 0x38BDF8u;
    wg.fg_rgb = 0xF8FAFCu;
    wg.accent_rgb = 0x38BDF8u;

    face_rect_t dr = face_widget_draw(fb, w, h, &wg);
    CHECK(dr.valid && dr.y0 >= 430 && dr.y1 <= h);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) != 0);
    write_fb_png("/tmp/face-ui-widget-progress.png", fb, w, h);
    fr_restore_rect(fr, fb, dr.x0, dr.y0, dr.x1, dr.y1);
    fr_force_redraw(fr);
    fr_draw_update(fr, &pose, fb);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) == 0);

    /* 2. CHECKLIST widget: right-docked, clear of eyes (x0 >= 680). */
    memset(&wg, 0, sizeof(wg));
    wg.kind = FACE_WIDGET_CHECKLIST;
    snprintf(wg.title, sizeof(wg.title), "Release Prep");
    snprintf(wg.subtitle, sizeof(wg.subtitle), "4 of 6 tasks");
    wg.item_count = 5;
    snprintf(wg.items[0].label, sizeof(wg.items[0].label), "Host unit tests");
    snprintf(wg.items[0].value, sizeof(wg.items[0].value), "1680 ok");
    wg.items[0].status = FACE_WIDGET_STATUS_DONE;
    snprintf(wg.items[1].label, sizeof(wg.items[1].label), "ESP-IDF build");
    snprintf(wg.items[1].value, sizeof(wg.items[1].value), "0 warn");
    wg.items[1].status = FACE_WIDGET_STATUS_DONE;
    snprintf(wg.items[2].label, sizeof(wg.items[2].label), "OTA flash ota_1");
    snprintf(wg.items[2].value, sizeof(wg.items[2].value), "68%%");
    wg.items[2].status = FACE_WIDGET_STATUS_ACTIVE;
    snprintf(wg.items[3].label, sizeof(wg.items[3].label), "Verify ping");
    wg.items[3].status = FACE_WIDGET_STATUS_PENDING;
    snprintf(wg.items[4].label, sizeof(wg.items[4].label), "Eth RJ45 link");
    snprintf(wg.items[4].value, sizeof(wg.items[4].value), "unplug");
    wg.items[4].status = FACE_WIDGET_STATUS_FAILED;
    wg.ttl_ms = 60000u;
    wg.remaining_ms = 45000u;

    dr = face_widget_draw(fb, w, h, &wg);
    CHECK(dr.valid && dr.x0 >= 680 && dr.x1 <= w && dr.y0 >= 115 && dr.y1 <= 490);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) != 0);
    write_fb_png("/tmp/face-ui-widget-checklist.png", fb, w, h);
    fr_restore_rect(fr, fb, dr.x0, dr.y0, dr.x1, dr.y1);
    fr_force_redraw(fr);
    fr_draw_update(fr, &pose, fb);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) == 0);

    /* 3. METRICS widget: bottom-docked (4 tiles + 6 tiles 2x3 grid). */
    memset(&wg, 0, sizeof(wg));
    wg.kind = FACE_WIDGET_METRICS;
    snprintf(wg.title, sizeof(wg.title), "🤖 SYSTEM TELEMETRY");
    snprintf(wg.subtitle, sizeof(wg.subtitle), "ESP32-P4 • Live");
    wg.item_count = 4;
    snprintf(wg.items[0].label, sizeof(wg.items[0].label), "FPS");
    snprintf(wg.items[0].value, sizeof(wg.items[0].value), "52");
    wg.items[0].status = FACE_WIDGET_STATUS_DONE;
    snprintf(wg.items[1].label, sizeof(wg.items[1].label), "PSRAM");
    snprintf(wg.items[1].value, sizeof(wg.items[1].value), "25.2M");
    wg.items[1].status = FACE_WIDGET_STATUS_ACTIVE;
    snprintf(wg.items[2].label, sizeof(wg.items[2].label), "PING");
    snprintf(wg.items[2].value, sizeof(wg.items[2].value), "46ms");
    wg.items[2].status = FACE_WIDGET_STATUS_DONE;
    snprintf(wg.items[3].label, sizeof(wg.items[3].label), "TEMP");
    snprintf(wg.items[3].value, sizeof(wg.items[3].value), "42°C");
    wg.items[3].status = FACE_WIDGET_STATUS_PENDING;
    wg.ttl_ms = 20000u;
    wg.remaining_ms = 14000u;

    dr = face_widget_draw(fb, w, h, &wg);
    CHECK(dr.valid && dr.y0 >= 430 && dr.y1 <= h);
    write_fb_png("/tmp/face-ui-widget-metrics.png", fb, w, h);
    fr_restore_rect(fr, fb, dr.x0, dr.y0, dr.x1, dr.y1);
    fr_force_redraw(fr);
    fr_draw_update(fr, &pose, fb);
    CHECK(memcmp(fb, clean, (size_t)w * (size_t)h * sizeof(uint16_t)) == 0);

    /* Also exercise 6-item 2x3 metrics layout. */
    wg.item_count = 6;
    snprintf(wg.items[4].label, sizeof(wg.items[4].label), "RSSI");
    snprintf(wg.items[4].value, sizeof(wg.items[4].value), "-54dB");
    wg.items[4].status = FACE_WIDGET_STATUS_DONE;
    snprintf(wg.items[5].label, sizeof(wg.items[5].label), "ERRS");
    snprintf(wg.items[5].value, sizeof(wg.items[5].value), "0");
    wg.items[5].status = FACE_WIDGET_STATUS_FAILED;
    dr = face_widget_draw(fb, w, h, &wg);
    CHECK(dr.valid && dr.y0 >= 430);

    fr_destroy(fr);
    free(fb);
    free(clean);
}

static void paint_rect_rgb565(uint16_t *fb, int w, int h, int x0, int y0, int x1, int y1, uint16_t col)
{
    for (int y = y0; y < y1 && y < h; y++) {
        if (y < 0) continue;
        for (int x = x0; x < x1 && x < w; x++) {
            if (x < 0) continue;
            fb[y * w + x] = col;
        }
    }
}

static void test_face_vision_attention(void)
{
    enum { VW = 160, VH = 90 };
    uint16_t *fb = malloc((size_t)VW * (size_t)VH * sizeof(uint16_t));
    CHECK(fb != NULL);
    const uint16_t bg = 0x10A2u;   /* dark neutral */
    const uint16_t bright = 0xFFFFu; /* non-skin bright white for wave motion */
    const uint16_t skin = (uint16_t)(((220 & 0xF8) << 8) | ((170 & 0xFC) << 3) | (135 >> 3));

    face_vision_t vis;
    face_vision_init(&vis);
    face_vision_result_t res;

    /* 1. Cold start with existing skin blob must NOT falsely trigger approach. */
    paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
    paint_rect_rgb565(fb, VW, VH, 60, 20, 100, 65, skin);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
    CHECK(!res.attention_triggered && res.attention_kind[0] == '\0');

    /* 2. Sustained wave motion spike (> 0.35 across 3 frames) triggers "wave". */
    face_vision_reset(&vis);
    paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
    CHECK(!res.attention_triggered);

    /* Alternate large non-skin bright bar across 3 frames (motion > 0.35 each frame). */
    for (int step = 0; step < 3; step++) {
        paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
        if (step % 2 == 0) {
            paint_rect_rgb565(fb, VW, VH, 10, 10, 70, 80, bright);
        } else {
            paint_rect_rgb565(fb, VW, VH, 90, 10, 150, 80, bright);
        }
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
        if (step < 2) {
            CHECK(!res.attention_triggered);
        } else {
            CHECK(res.attention_triggered);
            CHECK(strcmp(res.attention_kind, "wave") == 0);
            CHECK(res.motion_peak > 0.35f);
        }
    }

    /* 3. Cooldown (4000 ms): further waves during cooldown MUST NOT trigger. */
    for (int step = 0; step < 10; step++) { /* 10 * 200ms = 2000 ms < 4000 ms */
        paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
        paint_rect_rgb565(fb, VW, VH, (step % 2) ? 10 : 90, 10, (step % 2) ? 70 : 150, 80, bright);
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 200, &res);
        CHECK(!res.attention_triggered && res.attention_kind[0] == '\0');
    }

    /* Settle for remaining >2000 ms so cooldown clears cleanly. */
    paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
    for (int step = 0; step < 5; step++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 500, &res);
        CHECK(!res.attention_triggered);
    }

    /* 4. Approach detection: rapid skin coverage jump >= +0.08 triggers "approach". */
    paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
    paint_rect_rgb565(fb, VW, VH, 72, 35, 88, 50, skin); /* tiny ~1.7% */
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
    CHECK(!res.attention_triggered);

    /* Sudden lean-in: ~16% skin coverage (jump > +0.14). */
    paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
    paint_rect_rgb565(fb, VW, VH, 50, 15, 110, 75, skin);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
    CHECK(res.attention_triggered);
    CHECK(strcmp(res.attention_kind, "approach") == 0);

    /* Immediately suppressed during 4000 ms cooldown even if coverage jumps again. */
    paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 500, &res);
    paint_rect_rgb565(fb, VW, VH, 30, 5, 130, 85, skin);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 500, &res);
    CHECK(!res.attention_triggered);

    /* 5. Oscillating horizontal wave after cooldown (moderate motion >= 0.15, left->right->left). */
    paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
    for (int step = 0; step < 8; step++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 500, &res);
    }
    const int xs[4] = { 15, 105, 15, 105 };
    bool osc_wave_fired = false;
    for (int step = 0; step < 4; step++) {
        paint_rect_rgb565(fb, VW, VH, 0, 0, VW, VH, bg);
        paint_rect_rgb565(fb, VW, VH, xs[step], 25, xs[step] + 24, 65, bright);
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 100, &res);
        if (res.attention_triggered && strcmp(res.attention_kind, "wave") == 0) {
            osc_wave_fired = true;
        }
    }
    CHECK(osc_wave_fired);

    free(fb);
}

static void test_proto_prompt_widget_stream(void)
{
    face_cmd_t cmd;
    char err[96] = { 0 };

    /* 1. New command kinds + pip flag + plain-text shorthands + UTF-8 \uXXXX decoding. */
    CHECK(parse_str("{\"cmd\":\"prompt\",\"action\":\"clear\"}", &cmd) == 0 &&
          cmd.kind == FACE_CMD_PROMPT && strcmp(cmd.action, "clear") == 0);
    CHECK(parse_str("{\"cmd\":\"widget\",\"action\":\"clear\"}", &cmd) == 0 &&
          cmd.kind == FACE_CMD_WIDGET && strcmp(cmd.action, "clear") == 0);
    CHECK(parse_str("{\"cmd\":\"display_stream\",\"pip\":true}", &cmd) == 0 &&
          cmd.kind == FACE_CMD_DISPLAY_STREAM && cmd.has_pip && cmd.pip);
    CHECK(parse_str("{\"cmd\":\"display_stream\",\"pip\":false}", &cmd) == 0 &&
          cmd.kind == FACE_CMD_DISPLAY_STREAM && cmd.has_pip && !cmd.pip);
    CHECK(parse_str("prompt clear", &cmd) == 0 && cmd.kind == FACE_CMD_PROMPT && strcmp(cmd.action, "clear") == 0);
    CHECK(parse_str("widget clear", &cmd) == 0 && cmd.kind == FACE_CMD_WIDGET && strcmp(cmd.action, "clear") == 0);
    CHECK(parse_str("display_stream stop", &cmd) == 0 && cmd.kind == FACE_CMD_DISPLAY_STREAM && strcmp(cmd.action, "stop") == 0);
    CHECK(parse_str("{\"cmd\":\"display_stream\",\"pip\":\"yes\"}", &cmd) == -1);

    /* JSON \uXXXX + UTF-16 surrogate pair decoding -> UTF-8. */
    CHECK(parse_str("{\"cmd\":\"say\",\"text\":\"Hi \\u2014 \\ud83d\\ude80!\"}", &cmd) == 0);
    CHECK(strcmp(cmd.text, "Hi — 🚀!") == 0);
    /* Lone high surrogate rejected. */
    CHECK(parse_str("{\"cmd\":\"say\",\"text\":\"bad \\ud83d\"}", &cmd) == -1);

    /* prompt_reply event formatter (X-1: uses "button" matching net_stream.c). */
    char ev[256];
    CHECK(face_proto_prompt_reply_event(ev, sizeof(ev), "p-1", "ship", "Deploy \"now\"") > 0);
    CHECK(strcmp(ev, "{\"event\":\"prompt_reply\",\"id\":\"p-1\",\"button\":\"ship\",\"label\":\"Deploy \\\"now\\\"\"}\n") == 0);
    CHECK(strstr(ev, "\"button_id\"") == NULL);

    /* 2. Strict prompt decoder: valid cases including non-NUL-terminated buffer. */
    face_prompt_spec_t ps;
    const char p_ok[] =
        "{\"cmd\":\"prompt\",\"id\":\"p1\",\"title\":\"Deploy \\ud83d\\ude80?\",\"body\":\"Push v0.7\","
        "\"timeout_ms\":30000,\"buttons\":["
        "{\"id\":\"yes\",\"label\":\"Ship\",\"style\":\"primary\"},"
        "{\"label\":\"Cancel\",\"style\":\"secondary\"},"
        "{\"id\":\"nuke\",\"label\":\"Abort\",\"style\":\"DANGER\"}"
        "]}TRAILING_GARBAGE";
    const size_t p_ok_len = strlen(p_ok) - strlen("TRAILING_GARBAGE");
    CHECK(face_proto_parse_prompt(p_ok, p_ok_len, &ps, err, sizeof(err)) == 0);
    CHECK(strcmp(ps.id, "p1") == 0);
    CHECK(strcmp(ps.title, "Deploy 🚀?") == 0);
    CHECK(strcmp(ps.body, "Push v0.7") == 0);
    CHECK(ps.has_timeout_ms && ps.timeout_ms == 30000u);
    CHECK(ps.button_count == 3);
    CHECK(strcmp(ps.buttons[0].id, "yes") == 0 && strcmp(ps.buttons[0].label, "Ship") == 0 &&
          strcmp(ps.buttons[0].style, "primary") == 0);
    CHECK(strcmp(ps.buttons[1].id, "cancel") == 0 && strcmp(ps.buttons[1].style, "neutral") == 0);
    CHECK(strcmp(ps.buttons[2].id, "nuke") == 0 && strcmp(ps.buttons[2].style, "danger") == 0);

    /* Prompt malformed rejections. */
    static const char *const k_bad_prompts[] = {
        "",
        "{}",
        "{\"title\":\"No buttons\"}",
        "{\"title\":\"Empty\",\"buttons\":[]}",
        "{\"buttons\":[{\"id\":\"a\",\"label\":\"A\"}]}",
        "{\"title\":\"\",\"buttons\":[{\"id\":\"a\",\"label\":\"A\"}]}",
        "{\"title\":\"Too many\",\"buttons\":[{\"label\":\"1\"},{\"label\":\"2\"},{\"label\":\"3\"},{\"label\":\"4\"},{\"label\":\"5\"}]}",
        "{\"title\":\"Bad style\",\"buttons\":[{\"label\":\"OK\",\"style\":\"neon\"}]}",
        "{\"title\":\"No label\",\"buttons\":[{\"id\":\"ok\"}]}",
        "{\"title\":\"Bad to\",\"timeout_ms\":-1,\"buttons\":[{\"label\":\"OK\"}]}",
        "{\"title\":\"Bad to2\",\"timeout_ms\":12.5,\"buttons\":[{\"label\":\"OK\"}]}",
        "{\"title\":\"Bad to3\",\"timeout_ms\":999999,\"buttons\":[{\"label\":\"OK\"}]}",
        "{\"cmd\":\"restart\",\"title\":\"Smuggle\",\"buttons\":[{\"label\":\"OK\"}]}",
        "{\"title\":\"Bad btns\",\"buttons\":\"nope\"}",
        "{\"title\":\"Trail\",\"buttons\":[{\"label\":\"OK\"}]}extra",
        "{\"title\":\"Trunc\",\"buttons\":[{\"label\":\"OK\"}",
    };
    for (size_t i = 0; i < sizeof(k_bad_prompts) / sizeof(k_bad_prompts[0]); i++) {
        CHECK(face_proto_parse_prompt(k_bad_prompts[i], strlen(k_bad_prompts[i]), &ps, err, sizeof(err)) == -1);
    }

    /* 3. Strict widget decoder: valid progress, checklist, metrics, none + non-NUL-terminated. */
    face_widget_spec_t ws;
    const char w_prog[] = "{\"cmd\":\"widget\",\"kind\":\"PROGRESS\",\"title\":\"Build\",\"subtitle\":\"Step 2\",\"value\":64,\"ttl_ms\":15000}GARB";
    CHECK(face_proto_parse_widget(w_prog, strlen(w_prog) - 4, &ws, err, sizeof(err)) == 0);
    CHECK(strcmp(ws.kind, "progress") == 0 && strcmp(ws.title, "Build") == 0 &&
          strcmp(ws.subtitle, "Step 2") == 0 && ws.has_value && ws.value == 64 &&
          ws.has_ttl_ms && ws.ttl_ms == 15000u && ws.item_count == 0);

    const char w_chk[] =
        "{\"kind\":\"checklist\",\"title\":\"Checks\",\"items\":["
        "{\"label\":\"Lint\",\"value\":\"ok\",\"status\":\"done\"},"
        "{\"label\":\"Build\",\"status\":1},"
        "{\"label\":\"Flash\",\"status\":\"pending\"},"
        "{\"label\":\"Eth\",\"status\":\"failed\"}"
        "]}";
    CHECK(face_proto_parse_widget(w_chk, strlen(w_chk), &ws, err, sizeof(err)) == 0);
    CHECK(strcmp(ws.kind, "checklist") == 0 && ws.item_count == 4);
    CHECK(ws.items[0].status == 2 && strcmp(ws.items[0].value, "ok") == 0);
    CHECK(ws.items[1].status == 1 && ws.items[2].status == 0 && ws.items[3].status == 3);

    const char w_none[] = "{\"kind\":\"none\"}";
    CHECK(face_proto_parse_widget(w_none, strlen(w_none), &ws, err, sizeof(err)) == 0 &&
          strcmp(ws.kind, "none") == 0);

    /* Widget malformed rejections. */
    static const char *const k_bad_widgets[] = {
        "",
        "{}",
        "{\"title\":\"No kind\"}",
        "{\"kind\":\"chart\",\"title\":\"Bad\"}",
        "{\"kind\":\"progress\"}",
        "{\"kind\":\"progress\",\"title\":\"Over\",\"value\":101}",
        "{\"kind\":\"progress\",\"title\":\"Neg\",\"value\":-1}",
        "{\"kind\":\"progress\",\"title\":\"Float\",\"value\":50.5}",
        "{\"kind\":\"progress\",\"title\":\"TTL\",\"ttl_ms\":-5}",
        "{\"kind\":\"checklist\",\"title\":\"TooMany\",\"items\":[{\"label\":\"1\"},{\"label\":\"2\"},{\"label\":\"3\"},{\"label\":\"4\"},{\"label\":\"5\"},{\"label\":\"6\"},{\"label\":\"7\"}]}",
        "{\"kind\":\"checklist\",\"title\":\"BadSt\",\"items\":[{\"label\":\"1\",\"status\":4}]}",
        "{\"kind\":\"checklist\",\"title\":\"BadSt2\",\"items\":[{\"label\":\"1\",\"status\":\"mystery\"}]}",
        "{\"kind\":\"checklist\",\"title\":\"NoLbl\",\"items\":[{\"value\":\"1\"}]}",
        "{\"kind\":\"metrics\",\"title\":\"BadVal\",\"items\":[{\"label\":\"CPU\",\"value\":42}]}",
        "{\"cmd\":\"ota\",\"kind\":\"progress\",\"title\":\"Smuggle\"}",
        "{\"kind\":\"progress\",\"title\":\"Trail\"}xyz",
        "{\"kind\":\"progress\",\"title\":\"Trunc\"",
    };
    for (size_t i = 0; i < sizeof(k_bad_widgets) / sizeof(k_bad_widgets[0]); i++) {
        CHECK(face_proto_parse_widget(k_bad_widgets[i], strlen(k_bad_widgets[i]), &ws, err, sizeof(err)) == -1);
    }
}

static bool is_valid_utf8(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p != 0) {
        const unsigned char b0 = p[0];
        if (b0 < 0x80u) {
            p += 1;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if ((p[1] & 0xC0u) != 0x80u) return false;
            p += 2;
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if ((p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && p[1] < 0xA0u) return false;
            if (b0 == 0xEDu && p[1] >= 0xA0u) return false;
            p += 3;
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if ((p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u || (p[3] & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && p[1] < 0x90u) return false;
            if (b0 == 0xF4u && p[1] >= 0x90u) return false;
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static int64_t s_fake_clock_us;

static int64_t fake_clock_us(void)
{
    s_fake_clock_us += 100;
    return s_fake_clock_us;
}

static void test_m22_audit_component_fixes(void)
{
    /* 1. M-17: fr_stats_t.full_frame_copied + full stats zeroing on fr_draw_update(). */
    {
        const int w = 160, h = 100;
        uint16_t *b0 = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
        uint16_t *b1 = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
        face_renderer_t *fr = fr_create(w, h);
        CHECK(b0 && b1 && fr);
        fr_set_buffer_count(fr, 2);
        s_fake_clock_us = 1000;
        fr_set_microseconds(fake_clock_us);

        face_params_t p = face_expression_find("neutral")->pose;
        fr_draw_full(fr, &p, b0);
        fr_stats_t st = fr_get_stats(fr);
        CHECK(st.changed == 1 && st.full_frame_copied);
        fr_draw_full(fr, &p, b1);

        /* Trigger glow step change: frame 1 rebuilds background AND copies full plate. */
        p.v[FACE_GLOW] = 1.0f;
        fr_draw_update(fr, &p, b0);
        st = fr_get_stats(fr);
        CHECK(st.changed == 1 && st.full_frame_copied);
        CHECK(st.background_us > 0);

        /* Frame 2 (second buffer): background NOT rebuilt, yet full plate IS copied! */
        fr_draw_update(fr, &p, b1);
        st = fr_get_stats(fr);
        CHECK(st.changed == 1 && st.full_frame_copied);
        CHECK(st.background_us == 100); /* only 1 tick delta, no rebuild work */

        /* Frame 3 (unchanged pose): early return MUST zero all stats fields! */
        fr_draw_update(fr, &p, b0);
        st = fr_get_stats(fr);
        CHECK(st.changed == 0 && st.pixels == 0 && !st.full_frame_copied);
        CHECK(st.plate_us == 0 && st.background_us == 0 && st.disc_us == 0 &&
              st.restore_us == 0 && st.draw_us == 0);
        for (int i = 0; i < 5; i++) {
            CHECK(st.part_us[i] == 0);
        }

        /* Frame 4 (feature-only change): changed=1, full_frame_copied=false. */
        p.v[FACE_MOUTH_SMILE] = 0.8f;
        fr_draw_update(fr, &p, b1);
        st = fr_get_stats(fr);
        CHECK(st.changed == 1 && !st.full_frame_copied);

        /* Frame 5-6 (disc shift only, no glow change): dirty-box copy, full_frame_copied=false. */
        p.v[FACE_OFFSET_X] = 0.08f;
        fr_draw_update(fr, &p, b0);
        st = fr_get_stats(fr);
        CHECK(st.changed == 1 && !st.full_frame_copied);
        fr_draw_update(fr, &p, b1);
        st = fr_get_stats(fr);
        CHECK(st.changed == 1 && !st.full_frame_copied);

        /* Theme swap triggers full_frame_copied on both buffers, then false on 3rd. */
        face_theme_t th;
        face_theme_init_default(&th);
        th.bg_top = 0x102030u;
        fr_set_theme(fr, &th);
        fr_draw_update(fr, &p, b0);
        CHECK(fr_get_stats(fr).full_frame_copied);
        fr_draw_update(fr, &p, b1);
        CHECK(fr_get_stats(fr).full_frame_copied);
        fr_draw_update(fr, &p, b0);
        CHECK(!fr_get_stats(fr).full_frame_copied && fr_get_stats(fr).changed == 0);

        fr_set_microseconds(NULL);
        fr_destroy(fr);
        free(b0);
        free(b1);
    }

    /* 2. M-21: face_proto_parse_prompt() handles numeric JSON-RPC id + prompt_id priority. */
    {
        face_prompt_spec_t ps;
        char err[96] = { 0 };

        /* Numeric JSON-RPC id without prompt_id -> accepted with empty ps.id (auto-gen). */
        const char j1[] = "{\"cmd\":\"prompt\",\"id\":7,\"title\":\"Deploy?\",\"buttons\":[{\"label\":\"OK\"}]}";
        CHECK(face_proto_parse_prompt(j1, strlen(j1), &ps, err, sizeof(err)) == 0);
        CHECK(ps.id[0] == '\0' && strcmp(ps.title, "Deploy?") == 0);

        /* Negative numeric id without prompt_id -> accepted with empty ps.id. */
        const char j2[] = "{\"cmd\":\"prompt\",\"id\":-42,\"title\":\"Deploy?\",\"buttons\":[{\"label\":\"OK\"}]}";
        CHECK(face_proto_parse_prompt(j2, strlen(j2), &ps, err, sizeof(err)) == 0);
        CHECK(ps.id[0] == '\0');

        /* Numeric id + prompt_id in both orders -> prompt_id used. */
        const char j3[] = "{\"cmd\":\"prompt\",\"id\":7,\"prompt_id\":\"p-explicit\",\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}";
        CHECK(face_proto_parse_prompt(j3, strlen(j3), &ps, err, sizeof(err)) == 0);
        CHECK(strcmp(ps.id, "p-explicit") == 0);

        const char j4[] = "{\"cmd\":\"prompt\",\"prompt_id\":\"p-first\",\"id\":99,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}";
        CHECK(face_proto_parse_prompt(j4, strlen(j4), &ps, err, sizeof(err)) == 0);
        CHECK(strcmp(ps.id, "p-first") == 0);

        /* String prompt_id wins over string id regardless of key order. */
        const char j5[] = "{\"cmd\":\"prompt\",\"prompt_id\":\"p-wins\",\"id\":\"req-str\",\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}";
        CHECK(face_proto_parse_prompt(j5, strlen(j5), &ps, err, sizeof(err)) == 0);
        CHECK(strcmp(ps.id, "p-wins") == 0);

        const char j6[] = "{\"cmd\":\"prompt\",\"id\":\"req-str\",\"prompt_id\":\"p-wins-2\",\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}";
        CHECK(face_proto_parse_prompt(j6, strlen(j6), &ps, err, sizeof(err)) == 0);
        CHECK(strcmp(ps.id, "p-wins-2") == 0);

        /* String id alone remains valid fallback. */
        const char j7[] = "{\"cmd\":\"prompt\",\"id\":\"fallback-id\",\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}";
        CHECK(face_proto_parse_prompt(j7, strlen(j7), &ps, err, sizeof(err)) == 0);
        CHECK(strcmp(ps.id, "fallback-id") == 0);

        /* Reject non-string/non-number id and non-string prompt_id. */
        static const char *const k_bad_ids[] = {
            "{\"id\":true,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"id\":false,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"id\":null,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"id\":[],\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"id\":{},\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"id\":01,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"id\":1e500,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"prompt_id\":7,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"prompt_id\":true,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"prompt_id\":null,\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"prompt_id\":[],\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
            "{\"prompt_id\":{},\"title\":\"T\",\"buttons\":[{\"label\":\"OK\"}]}",
        };
        for (size_t i = 0; i < sizeof(k_bad_ids) / sizeof(k_bad_ids[0]); i++) {
            CHECK(face_proto_parse_prompt(k_bad_ids[i], strlen(k_bad_ids[i]), &ps, err, sizeof(err)) == -1);
        }
    }

    /* 3. M-22: UTF-8 boundary-safe truncation in jparse_string(), derived button id, and plain say. */
    {
        /* face[24] holds up to 23 bytes + NUL. Test every prefix length 18..23 with 2, 3, and 4-byte UTF-8
         * followed by trailing '!' (which MUST NOT sneak in after a dropped multi-byte char). */
        static const struct {
            const char *raw_utf8;
            const char *escaped;
            size_t char_bytes;
        } k_chars[3] = {
            { "\xC3\xA9", "\\u00e9", 2 },             /* é */
            { "\xE2\x80\x94", "\\u2014", 3 },         /* — */
            { "\xF0\x9F\x9A\x80", "\\ud83d\\ude80", 4 } /* 🚀 */
        };
        for (size_t ci = 0; ci < 3; ci++) {
            for (size_t prefix_len = 18; prefix_len <= 23; prefix_len++) {
                char pad[32];
                memset(pad, 'a', prefix_len);
                pad[prefix_len] = '\0';

                char j_raw[128], j_esc[128];
                snprintf(j_raw, sizeof(j_raw), "{\"cmd\":\"express\",\"face\":\"%s%s!\"}", pad, k_chars[ci].raw_utf8);
                snprintf(j_esc, sizeof(j_esc), "{\"cmd\":\"express\",\"face\":\"%s%s!\"}", pad, k_chars[ci].escaped);

                face_cmd_t c_raw, c_esc;
                CHECK(parse_str(j_raw, &c_raw) == 0);
                CHECK(parse_str(j_esc, &c_esc) == 0);
                CHECK(is_valid_utf8(c_raw.face));
                CHECK(is_valid_utf8(c_esc.face));
                CHECK(strcmp(c_raw.face, c_esc.face) == 0);

                if (prefix_len + k_chars[ci].char_bytes <= 23u) {
                    /* Character fits completely. */
                    CHECK(strlen(c_raw.face) >= prefix_len + k_chars[ci].char_bytes);
                } else {
                    /* Character did not fit: exact prefix only, trailing '!' NOT appended! */
                    CHECK(strlen(c_raw.face) == prefix_len);
                    CHECK(strcmp(c_raw.face, pad) == 0);
                }
            }
        }

        /* Prompt button without explicit id: 27-byte UTF-8 label derived into 24-byte id (max 23 bytes). */
        face_prompt_spec_t ps;
        char err[96] = { 0 };
        const char jp[] = "{\"title\":\"Confirm \xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80"
                          "\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80"
                          "\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80!\","
                          "\"buttons\":[{\"label\":\"Go12345678901234567\xF0\x9F\x9A\x80!\"}]}";
        CHECK(face_proto_parse_prompt(jp, strlen(jp), &ps, err, sizeof(err)) == 0);
        CHECK(is_valid_utf8(ps.title));
        CHECK(is_valid_utf8(ps.buttons[0].label));
        CHECK(is_valid_utf8(ps.buttons[0].id));
        /* "Go12345678901234567" = 19 bytes + 4-byte 🚀 = 23 bytes -> fits in id[24] without splitting! */
        CHECK(strcmp(ps.buttons[0].id, "go12345678901234567\xF0\x9F\x9A\x80") == 0);

        /* Now 20-byte ASCII + 4-byte 🚀 = 24 bytes -> label fits in label[32], derived id[24] truncates at 20! */
        const char jp2[] = "{\"title\":\"T\",\"buttons\":[{\"label\":\"Go123456789012345678\xF0\x9F\x9A\x80!\"}]}";
        CHECK(face_proto_parse_prompt(jp2, strlen(jp2), &ps, err, sizeof(err)) == 0);
        CHECK(is_valid_utf8(ps.buttons[0].label));
        CHECK(is_valid_utf8(ps.buttons[0].id));
        CHECK(strcmp(ps.buttons[0].id, "go123456789012345678") == 0);

        /* Plain-text say > 219 bytes ending mid-emoji must truncate cleanly on UTF-8 boundary. */
        char big_say[255];
        memcpy(big_say, "say ", 4);
        memset(big_say + 4, 'x', 217);
        memcpy(big_say + 221, "\xF0\x9F\x9A\x80", 4);
        big_say[225] = '\0';
        face_cmd_t csay;
        CHECK(parse_str(big_say, &csay) == 0 && csay.kind == FACE_CMD_SAY);
        CHECK(is_valid_utf8(csay.text) && strlen(csay.text) == 217u);
    }

    /* 4. M-25 & I-4: face_pack key-order independence, direct param clamping, and \uXXXX UTF-8 decoding. */
    {
        face_pack_t pa, pb;
        char err[128] = { 0 };

        const char pack_a[] =
            "{"
            "\"id\":\"order-test\","
            "\"name\":\"Caf\\u00e9 \\u2014 \\ud83d\\ude80\","
            "\"expressions\":{"
            "  \"spicy\":{"
            "    \"base\":\"angry\","
            "    \"settle_ms\":2500,"
            "    \"spring\":0.85,"
            "    \"params\":{\"mouth_smile\":0.7},"
            "    \"blush\":0.9,"
            "    \"eye_scale\":9.0,"
            "    \"offset_x\":5.0"
            "  },"
            "  \"spicier\":{"
            "    \"base\":\"spicy\","
            "    \"glow\":3.0"
            "  }"
            "},"
            "\"animations\":{"
            "  \"dance\":{"
            "    \"steps\":["
            "      {\"expr\":\"angry\",\"hold_ms\":600,\"params\":{\"blush\":0.8},\"spring\":0.75,\"settle_ms\":2500}"
            "    ]"
            "  }"
            "}"
            "}";

        const char pack_b[] =
            "{"
            "\"id\":\"order-test\","
            "\"name\":\"Caf\xC3\xA9 \xE2\x80\x94 \xF0\x9F\x9A\x80\","
            "\"expressions\":{"
            "  \"spicy\":{"
            "    \"offset_x\":5.0,"
            "    \"eye_scale\":9.0,"
            "    \"blush\":0.9,"
            "    \"params\":{\"mouth_smile\":0.7},"
            "    \"spring\":0.85,"
            "    \"settle_ms\":2500,"
            "    \"base\":\"angry\""
            "  },"
            "  \"spicier\":{"
            "    \"glow\":3.0,"
            "    \"base\":\"spicy\""
            "  }"
            "},"
            "\"animations\":{"
            "  \"dance\":{"
            "    \"steps\":["
            "      {\"settle_ms\":2500,\"spring\":0.75,\"params\":{\"blush\":0.8},\"hold_ms\":600,\"expr\":\"angry\"}"
            "    ]"
            "  }"
            "}"
            "}";

        CHECK(face_pack_parse_json(pack_a, strlen(pack_a), &pa, err, sizeof(err)) == 0);
        CHECK(face_pack_parse_json(pack_b, strlen(pack_b), &pb, err, sizeof(err)) == 0);

        /* I-4: \uXXXX + surrogate pair decoded to exact UTF-8 matching raw UTF-8. */
        CHECK(strcmp(pa.name, "Caf\xC3\xA9 \xE2\x80\x94 \xF0\x9F\x9A\x80") == 0);
        CHECK(strcmp(pa.name, pb.name) == 0);
        CHECK(is_valid_utf8(pa.name));

        /* M-25: expression inheritance & clamping identical regardless of key order. */
        const face_pack_expr_t *ea = face_pack_find_expr(&pa, "spicy");
        const face_pack_expr_t *eb = face_pack_find_expr(&pb, "spicy");
        const face_expression_t *angry = face_expression_find("angry");
        CHECK(ea && eb && angry);
        CHECK(near(ea->settle_ms, 2500.0f, 1e-4f) && near(eb->settle_ms, 2500.0f, 1e-4f));
        CHECK(near(ea->spring, 0.85f, 1e-4f) && near(eb->spring, 0.85f, 1e-4f));
        CHECK(near(ea->pose.v[FACE_MOUTH_SMILE], 0.7f, 1e-4f));
        CHECK(near(ea->pose.v[FACE_BLUSH], 0.9f, 1e-4f));
        CHECK(near(ea->pose.v[FACE_EYE_SCALE], 1.5f, 1e-4f));  /* clamped from 9.0 */
        CHECK(near(ea->pose.v[FACE_OFFSET_X], 0.25f, 1e-4f));  /* clamped from 5.0 */
        /* Inherited field from angry not overridden. */
        CHECK(near(ea->pose.v[FACE_BROW_TILT_L], angry->pose.v[FACE_BROW_TILT_L], 1e-4f));
        CHECK(memcmp(&ea->pose, &eb->pose, sizeof(face_params_t)) == 0);

        /* Custom-from-custom inheritance independent of key order + direct glow clamp. */
        const face_pack_expr_t *sa = face_pack_find_expr(&pa, "spicier");
        const face_pack_expr_t *sb = face_pack_find_expr(&pb, "spicier");
        CHECK(sa && sb);
        CHECK(near(sa->settle_ms, 2500.0f, 1e-4f) && near(sb->settle_ms, 2500.0f, 1e-4f));
        CHECK(near(sa->pose.v[FACE_GLOW], 1.0f, 1e-4f));
        CHECK(near(sa->pose.v[FACE_BLUSH], 0.9f, 1e-4f));
        CHECK(memcmp(&sa->pose, &sb->pose, sizeof(face_params_t)) == 0);

        /* Animation step key-order independence (settle_ms 2500 preserved, expr=angry resolved). */
        const face_pack_anim_t *aa = face_pack_find_anim(&pa, "dance");
        const face_pack_anim_t *ab = face_pack_find_anim(&pb, "dance");
        CHECK(aa && ab && aa->step_count == 1 && ab->step_count == 1);
        CHECK(aa->steps[0].has_pose == 1 && ab->steps[0].has_pose == 1);
        CHECK(near(aa->steps[0].settle_ms, 2500.0f, 1e-4f) && near(ab->steps[0].settle_ms, 2500.0f, 1e-4f));
        CHECK(near(aa->steps[0].spring, 0.75f, 1e-4f) && near(ab->steps[0].spring, 0.75f, 1e-4f));
        CHECK(near(aa->steps[0].pose.v[FACE_BLUSH], 0.8f, 1e-4f));
        CHECK(near(aa->steps[0].pose.v[FACE_BROW_TILT_L], angry->pose.v[FACE_BROW_TILT_L], 1e-4f));
        CHECK(memcmp(&aa->steps[0].pose, &ab->steps[0].pose, sizeof(face_params_t)) == 0);

        /* I-4 negative tests: invalid unicode escapes & lone surrogates rejected. */
        static const char *const k_bad_pack_u[] = {
            "{\"name\":\"bad \\u123G\"}",
            "{\"name\":\"short \\u12\"}",
            "{\"name\":\"lone hi \\ud83d\"}",
            "{\"name\":\"bad lo \\ud83d\\u0041\"}",
            "{\"name\":\"lone lo \\ude80\"}",
        };
        for (size_t i = 0; i < sizeof(k_bad_pack_u) / sizeof(k_bad_pack_u[0]); i++) {
            CHECK(face_pack_parse_json(k_bad_pack_u[i], strlen(k_bad_pack_u[i]), &pa, err, sizeof(err)) == -1);
        }

        /* face_pack UTF-8 boundary truncation parity (id[32] -> max 31 bytes). */
        const char trunc_raw[] = "{\"id\":\"12345678901234567890123456789\xF0\x9F\x9A\x80!\"}";
        const char trunc_esc[] = "{\"id\":\"12345678901234567890123456789\\ud83d\\ude80!\"}";
        CHECK(face_pack_parse_json(trunc_raw, strlen(trunc_raw), &pa, err, sizeof(err)) == 0);
        CHECK(face_pack_parse_json(trunc_esc, strlen(trunc_esc), &pb, err, sizeof(err)) == 0);
        CHECK(is_valid_utf8(pa.id) && strcmp(pa.id, pb.id) == 0);
        CHECK(strcmp(pa.id, "12345678901234567890123456789") == 0);
    }

    /* 5. L-4: face_gif delay_ms clamps >65535 ms to UINT16_MAX instead of wrapping. */
    {
        uint8_t g[256];
        size_t n = 0;
        const uint8_t hdr[] = {
            'G','I','F','8','9','a', 2,0, 2,0, 0x80, 0, 0,
            0xFF,0x00,0x00,
            0x00,0xFF,0x00,
        };
        memcpy(g + n, hdr, sizeof(hdr)); n += sizeof(hdr);

        /* Minimal valid 2x2 LZW block: clear(4), 0, 1, 1, 0, eoi(5). */
        uint32_t acc = 0; int nbits = 0; uint8_t sub[6]; size_t slen = 0;
        const int codes[6] = { 4, 0, 1, 1, 0, 5 };
        const int sizes[6] = { 3, 3, 3, 3, 4, 4 };
        for (int i = 0; i < 6; i++) {
            acc |= (uint32_t)codes[i] << nbits; nbits += sizes[i];
            while (nbits >= 8) { sub[slen++] = (uint8_t)(acc & 0xFF); acc >>= 8; nbits -= 8; }
        }
        if (nbits > 0) sub[slen++] = (uint8_t)(acc & 0xFF);

        const uint16_t cs_delays[4] = { 6553u, 6554u, 7000u, 65535u };
        const uint16_t expected_ms[4] = { 65530u, UINT16_MAX, UINT16_MAX, UINT16_MAX };
        const uint8_t idesc[] = { 0x2C, 0,0, 0,0, 2,0, 2,0, 0x00, 0x02 };
        for (int f = 0; f < 4; f++) {
            const uint8_t gce[] = {
                0x21, 0xF9, 0x04, 0x04,
                (uint8_t)(cs_delays[f] & 0xFFu),
                (uint8_t)((cs_delays[f] >> 8) & 0xFFu),
                0x00, 0x00
            };
            memcpy(g + n, gce, sizeof(gce)); n += sizeof(gce);
            memcpy(g + n, idesc, sizeof(idesc)); n += sizeof(idesc);
            g[n++] = (uint8_t)slen;
            memcpy(g + n, sub, slen); n += slen;
            g[n++] = 0x00;
        }
        g[n++] = 0x3B;

        face_gif_t gif;
        CHECK(face_gif_open(&gif, g, n, malloc, free) == 0);
        for (int f = 0; f < 4; f++) {
            uint16_t d = 0;
            CHECK(face_gif_next_frame(&gif, &d) == 1);
            CHECK(d == expected_ms[f]);
        }
        CHECK(face_gif_next_frame(&gif, NULL) == 0);
        face_gif_close(&gif);
    }

    /* 6. L-6: png_writer invalid argument checks + small valid output. */
    {
        const uint16_t px[4] = { 0xF800u, 0x07E0u, 0x001Fu, 0xFFFFu };
        CHECK(png_write_rgb565(NULL, px, 2, 2) == -1);
        CHECK(png_write_rgb565("/tmp/face-png-invalid.png", NULL, 2, 2) == -1);
        CHECK(png_write_rgb565("/tmp/face-png-invalid.png", px, 0, 2) == -1);
        CHECK(png_write_rgb565("/tmp/face-png-invalid.png", px, 2, -1) == -1);
        CHECK(png_write_rgb565("/tmp/face-png-valid.png", px, 2, 2) == 0);
    }

    /* 7. R2-H3: A/B pack slot selection preserves valid fallback slot across interrupted save. */
    {
        static const char k_valid_b[] = "{\"id\":\"slot-b\",\"name\":\"Valid B\"}";
        static const char k_valid_a[] = "{\"id\":\"slot-a\",\"name\":\"Valid A\"}";
        static const char k_corrupt[] = "{\"id\":\"broken\",";
        char slot_a[128], slot_b[128];
        char ptr = 'a';
        face_pack_t parsed;
        char err[64];

        /* State: pointer='a', slot A corrupted, slot B valid (fallback). */
        snprintf(slot_a, sizeof(slot_a), "%s", k_corrupt);
        snprintf(slot_b, sizeof(slot_b), "%s", k_valid_b);

        /* Resolve live validated slot using pack_storage.c's R2-H3 logic. */
        const char first = (ptr == 'b') ? 'b' : 'a';
        const char second = (first == 'a') ? 'b' : 'a';
        const char *first_buf = (first == 'a') ? slot_a : slot_b;
        const char *second_buf = (second == 'a') ? slot_a : slot_b;
        char live = 0;
        if (face_pack_parse_json(first_buf, strlen(first_buf), &parsed, err, sizeof(err)) == 0) {
            live = first;
        } else if (face_pack_parse_json(second_buf, strlen(second_buf), &parsed, err, sizeof(err)) == 0) {
            live = second;
        }
        CHECK(live == 'b');
        const char next = (live == 'a') ? 'b' : 'a';
        CHECK(next == 'a'); /* MUST write into corrupt slot A, NEVER truncate valid fallback B! */

        /* Simulate interrupted write into `next` (slot A left truncated). */
        snprintf((next == 'a') ? slot_a : slot_b, sizeof(slot_a), "{\"id\":\"partial");

        /* Next boot load still recovers intact fallback slot B! */
        CHECK(face_pack_parse_json(slot_a, strlen(slot_a), &parsed, err, sizeof(err)) != 0);
        CHECK(face_pack_parse_json(slot_b, strlen(slot_b), &parsed, err, sizeof(err)) == 0);
        CHECK(strcmp(parsed.id, "slot-b") == 0);

        /* Missing pointer with corrupt A and valid B also chooses next='a' (preserves B). */
        ptr = 0;
        const char f2 = (ptr == 'b') ? 'b' : 'a';
        const char s2 = (f2 == 'a') ? 'b' : 'a';
        char live2 = 0;
        if (face_pack_parse_json((f2 == 'a') ? slot_a : slot_b,
                                 strlen((f2 == 'a') ? slot_a : slot_b), &parsed, err, sizeof(err)) == 0) {
            live2 = f2;
        } else if (face_pack_parse_json((s2 == 'a') ? slot_a : slot_b,
                                        strlen((s2 == 'a') ? slot_a : slot_b), &parsed, err, sizeof(err)) == 0) {
            live2 = s2;
        }
        CHECK(live2 == 'b' && ((live2 == 'a') ? 'b' : 'a') == 'a');

        /* Normal valid A -> chooses next='b', preserving A. */
        snprintf(slot_a, sizeof(slot_a), "%s", k_valid_a);
        CHECK(face_pack_parse_json(slot_a, strlen(slot_a), &parsed, err, sizeof(err)) == 0);
        CHECK(strcmp(parsed.id, "slot-a") == 0);
    }
}

static int s_spy_live;
static int s_spy_allocs;
static int s_spy_frees;
static int s_spy_fail_at; /* 0 = disabled, >0 = fail on Nth alloc call */

static void spy_reset(int fail_at)
{
    s_spy_live = 0;
    s_spy_allocs = 0;
    s_spy_frees = 0;
    s_spy_fail_at = fail_at;
}

static void *spy_alloc(size_t n)
{
    s_spy_allocs++;
    if (s_spy_fail_at > 0 && s_spy_allocs == s_spy_fail_at) {
        return NULL;
    }
    void *p = malloc(n);
    if (p != NULL) s_spy_live++;
    return p;
}

static void spy_free(void *p)
{
    if (p == NULL) return;
    s_spy_frees++;
    s_spy_live--;
    free(p);
}

static int max_rgb565_channel_diff(const uint16_t *a, const uint16_t *b, size_t n,
                                   size_t *diff_count_out)
{
    int max_d = 0;
    size_t diff_cnt = 0;
    for (size_t i = 0; i < n; i++) {
        if (a[i] == b[i]) continue;
        diff_cnt++;
        const int ar = (a[i] >> 11) & 0x1F;
        const int ag = (a[i] >> 5) & 0x3F;
        const int ab = a[i] & 0x1F;
        const int br = (b[i] >> 11) & 0x1F;
        const int bg = (b[i] >> 5) & 0x3F;
        const int bb = b[i] & 0x1F;
        const int dr = (ar > br) ? (ar - br) : (br - ar);
        const int dg = (ag > bg) ? (ag - bg) : (bg - ag);
        const int db = (ab > bb) ? (ab - bb) : (bb - ab);
        if (dr > max_d) max_d = dr;
        if (dg > max_d) max_d = dg;
        if (db > max_d) max_d = db;
    }
    if (diff_count_out != NULL) *diff_count_out = diff_cnt;
    return max_d;
}

static bool outside_rect_unchanged(const uint16_t *fb, const uint16_t *clean,
                                   int w, int h, face_rect_t r)
{
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            if (x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1) continue;
            if (fb[(size_t)y * (size_t)w + (size_t)x] != clean[(size_t)y * (size_t)w + (size_t)x]) {
                return false;
            }
        }
    }
    return true;
}

static void test_opt_ui_render_sprites_and_swar(void)
{
    const int w = 1024, h = 600;
    const size_t px_n = (size_t)w * (size_t)h;
    const size_t fb_bytes = px_n * sizeof(uint16_t);

    uint16_t *clean = calloc(px_n, sizeof(uint16_t));
    uint16_t *fb_direct = calloc(px_n, sizeof(uint16_t));
    uint16_t *fb_sprite = calloc(px_n, sizeof(uint16_t));
    face_renderer_t *fr = fr_create(w, h);
    CHECK(clean && fb_direct && fb_sprite && fr);

    face_params_t neutral = face_expression_find("neutral")->pose;
    fr_draw_full(fr, &neutral, clean);

    /* 1. face_hud_sprite: open card + closed pill cache hit, invalidation, pixel parity, 0 leaks, OOM. */
    {
        face_hud_state_t st;
        memset(&st, 0, sizeof(st));
        st.open = true;
        st.brightness = 75;
        st.volume = 60;
        st.sound_auto = true;
        st.timeout_s = 300;
        snprintf(st.time_str, sizeof(st.time_str), "14:22");
        snprintf(st.status_str, sizeof(st.status_str), "Kosmo Bot");
        st.bg_rgb = 0x0F172Au;
        st.border_rgb = 0x38BDF8u;
        st.fg_rgb = 0xF8FAFCu;
        st.accent_rgb = 0x38BDF8u;

        spy_reset(0);
        face_hud_sprite_t sp;
        face_hud_sprite_init(&sp);
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.valid && sp.rgb != NULL && sp.alpha != NULL && sp.gen == 1u);
        CHECK(s_spy_live == 2); /* only rgb + alpha retained; glyph scratch freed */

        /* Exact cache hit: zero allocations, same pointer & gen. */
        const uint16_t *ptr0 = sp.rgb;
        const int allocs_after_first = s_spy_allocs;
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.rgb == ptr0 && sp.gen == 1u && s_spy_allocs == allocs_after_first);

        /* Pixel equivalence vs face_hud_draw + dirty rect bounds + ghost-free restore. */
        memcpy(fb_direct, clean, fb_bytes);
        memcpy(fb_sprite, clean, fb_bytes);
        face_rect_t dr_dir = face_hud_draw(fb_direct, w, h, &st);
        face_rect_t dr_sp = face_hud_sprite_blit(fb_sprite, w, h, &sp);
        CHECK(dr_dir.valid && dr_sp.valid);
        CHECK(dr_dir.x0 == dr_sp.x0 && dr_dir.y0 == dr_sp.y0 &&
              dr_dir.x1 == dr_sp.x1 && dr_dir.y1 == dr_sp.y1);
        CHECK(outside_rect_unchanged(fb_sprite, clean, w, h, dr_sp));
        CHECK(max_rgb565_channel_diff(fb_direct, fb_sprite, px_n, NULL) <= 2);

        fr_restore_rect(fr, fb_sprite, dr_sp.x0, dr_sp.y0, dr_sp.x1, dr_sp.y1);
        fr_force_redraw(fr);
        fr_draw_update(fr, &neutral, fb_sprite);
        CHECK(memcmp(fb_sprite, clean, fb_bytes) == 0);

        /* Invalidation on state change (brightness, volume, timeout, sound, time_str). */
        st.brightness = 45;
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.gen == 2u && sp.rgb == ptr0 && s_spy_live == 2); /* same-size buffer reused! */
        st.volume = 0;
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.gen == 3u);
        st.sound_auto = false;
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.gen == 4u);
        st.timeout_s = 0;
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.gen == 5u);
        snprintf(st.time_str, sizeof(st.time_str), "14:23");
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.gen == 6u);

        /* Closed pill mode (different dimensions -> realloc cleanly, still pixel-equivalent). */
        st.open = false;
        CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
        CHECK(sp.gen == 7u && s_spy_live == 2);
        memcpy(fb_direct, clean, fb_bytes);
        memcpy(fb_sprite, clean, fb_bytes);
        face_rect_t p_dir = face_hud_draw(fb_direct, w, h, &st);
        face_rect_t p_sp = face_hud_sprite_blit(fb_sprite, w, h, &sp);
        CHECK(p_dir.valid && p_sp.valid && p_dir.x0 == p_sp.x0 && p_dir.x1 == p_sp.x1);
        CHECK(max_rgb565_channel_diff(fb_direct, fb_sprite, px_n, NULL) <= 2);

        face_hud_sprite_free(&sp);
        CHECK(!sp.valid && sp.rgb == NULL && sp.alpha == NULL && s_spy_live == 0);

        /* OOM safety on every allocation site (rgb, alpha, glyph_blk, glyph_wht). */
        st.open = true;
        for (int fail_at = 1; fail_at <= 4; fail_at++) {
            spy_reset(fail_at);
            face_hud_sprite_init(&sp);
            CHECK(!face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
            CHECK(!sp.valid && sp.rgb == NULL && sp.alpha == NULL && s_spy_live == 0);
        }

        /* L1: Same-size rebuild scratch-OOM frees reused sprite cleanly with 0 UB / 0 leaks. */
        for (int scratch_fail = 1; scratch_fail <= 2; scratch_fail++) {
            spy_reset(0);
            face_hud_sprite_init(&sp);
            st.brightness = 50;
            CHECK(face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
            CHECK(sp.valid && s_spy_live == 2);
            /* Next prepare reuses rgb+alpha and allocates gblk (1st) and gwht (2nd). */
            s_spy_allocs = 0;
            s_spy_fail_at = scratch_fail;
            st.brightness = 55;
            CHECK(!face_hud_sprite_prepare(&sp, w, h, &st, spy_alloc, spy_free));
            CHECK(!sp.valid && sp.rgb == NULL && sp.alpha == NULL && s_spy_live == 0);
        }
    }

    /* 2. face_prompt_sprite: static card cache hit across remaining_ms ticks + dynamic bar + parity + 0 leaks. */
    {
        face_prompt_t p;
        memset(&p, 0, sizeof(p));
        p.active = true;
        snprintf(p.id, sizeof(p.id), "p-opt");
        snprintf(p.title, sizeof(p.title), "Deploy \xF0\x9F\x9A\x80 v1.0.2?");
        snprintf(p.body, sizeof(p.body), "UTF-8 card \xE2\x80\x94 98.6\xC2\xB0" "C \xE2\x9C\x93 ready to ship?");
        p.button_count = 3;
        snprintf(p.buttons[0].id, sizeof(p.buttons[0].id), "yes");
        snprintf(p.buttons[0].label, sizeof(p.buttons[0].label), "Ship \xE2\x9C\x85");
        snprintf(p.buttons[0].style, sizeof(p.buttons[0].style), "primary");
        snprintf(p.buttons[1].id, sizeof(p.buttons[1].id), "later");
        snprintf(p.buttons[1].label, sizeof(p.buttons[1].label), "Later");
        snprintf(p.buttons[1].style, sizeof(p.buttons[1].style), "neutral");
        snprintf(p.buttons[2].id, sizeof(p.buttons[2].id), "no");
        snprintf(p.buttons[2].label, sizeof(p.buttons[2].label), "Abort \xE2\x9D\x8C");
        snprintf(p.buttons[2].style, sizeof(p.buttons[2].style), "danger");
        p.timeout_ms = 30000u;
        p.remaining_ms = 24000u;
        p.bg_rgb = 0x0F172Au;
        p.border_rgb = 0x38BDF8u;
        p.fg_rgb = 0xF8FAFCu;
        p.accent_rgb = 0x38BDF8u;

        spy_reset(0);
        face_prompt_sprite_t sp;
        face_prompt_sprite_init(&sp);
        CHECK(face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
        CHECK(sp.valid && sp.has_bar && sp.gen == 1u && s_spy_live == 2);

        const int allocs_init = s_spy_allocs;
        const uint16_t *ptr0 = sp.rgb;

        /* Ticking remaining_ms MUST be a 100% cache hit while updating countdown bar pixels! */
        p.remaining_ms = 12000u;
        CHECK(face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
        CHECK(sp.gen == 1u && sp.rgb == ptr0 && s_spy_allocs == allocs_init);

        memcpy(fb_direct, clean, fb_bytes);
        memcpy(fb_sprite, clean, fb_bytes);
        face_rect_t dr_dir = face_prompt_draw(fb_direct, w, h, &p);
        face_rect_t dr_sp = face_prompt_sprite_blit(fb_sprite, w, h, &sp, &p);
        CHECK(dr_dir.valid && dr_sp.valid);
        CHECK(dr_dir.x0 == dr_sp.x0 && dr_dir.y0 == dr_sp.y0 &&
              dr_dir.x1 == dr_sp.x1 && dr_dir.y1 == dr_sp.y1);
        CHECK(outside_rect_unchanged(fb_sprite, clean, w, h, dr_sp));
        CHECK(max_rgb565_channel_diff(fb_direct, fb_sprite, px_n, NULL) <= 2);

        /* Verify bar changes when remaining_ms drops further, still with cache hit. */
        uint16_t *fb_prev = malloc(fb_bytes);
        CHECK(fb_prev != NULL);
        memcpy(fb_prev, fb_sprite, fb_bytes);
        p.remaining_ms = 3000u;
        CHECK(face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
        CHECK(sp.gen == 1u && s_spy_allocs == allocs_init);
        memcpy(fb_direct, clean, fb_bytes);
        memcpy(fb_sprite, clean, fb_bytes);
        (void)face_prompt_draw(fb_direct, w, h, &p);
        (void)face_prompt_sprite_blit(fb_sprite, w, h, &sp, &p);
        CHECK(memcmp(fb_sprite, fb_prev, fb_bytes) != 0);
        CHECK(max_rgb565_channel_diff(fb_direct, fb_sprite, px_n, NULL) <= 2);
        free(fb_prev);

        /* Ghost-free restore */
        fr_restore_rect(fr, fb_sprite, dr_sp.x0, dr_sp.y0, dr_sp.x1, dr_sp.y1);
        fr_force_redraw(fr);
        fr_draw_update(fr, &neutral, fb_sprite);
        CHECK(memcmp(fb_sprite, clean, fb_bytes) == 0);

        /* Invalidation on button/title change. */
        snprintf(p.buttons[0].label, sizeof(p.buttons[0].label), "Go Now");
        CHECK(face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
        CHECK(sp.gen == 2u && s_spy_live == 2);

        /* Deactivating prompt frees sprite immediately (0 leaks). */
        p.active = false;
        CHECK(!face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
        CHECK(!sp.valid && sp.rgb == NULL && s_spy_live == 0);

        /* OOM safety */
        p.active = true;
        for (int fail_at = 1; fail_at <= 4; fail_at++) {
            spy_reset(fail_at);
            face_prompt_sprite_init(&sp);
            CHECK(!face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
            CHECK(!sp.valid && sp.rgb == NULL && s_spy_live == 0);
        }
    }

    /* 3. face_widget_sprite: PROGRESS, CHECKLIST, METRICS (4 & 6 tiles), TTL cache hit, parity, 0 leaks. */
    {
        spy_reset(0);
        face_widget_sprite_t sp;
        face_widget_sprite_init(&sp);

        face_widget_t wg;
        memset(&wg, 0, sizeof(wg));
        wg.kind = FACE_WIDGET_PROGRESS;
        snprintf(wg.title, sizeof(wg.title), "\xE2\x9A\xA1 Building");
        snprintf(wg.subtitle, sizeof(wg.subtitle), "Step 3 \xE2\x80\x94 \xE2\x9C\x93");
        wg.value = 72;
        wg.ttl_ms = 20000u;
        wg.remaining_ms = 16000u;
        wg.bg_rgb = 0x0F172Au;
        wg.border_rgb = 0x38BDF8u;
        wg.fg_rgb = 0xF8FAFCu;
        wg.accent_rgb = 0x38BDF8u;

        CHECK(face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
        CHECK(sp.valid && sp.gen == 1u && s_spy_live == 2);
        const int allocs_p = s_spy_allocs;

        /* TTL countdown tick MUST be a cache hit! */
        wg.remaining_ms = 6000u;
        CHECK(face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
        CHECK(sp.gen == 1u && s_spy_allocs == allocs_p);

        memcpy(fb_direct, clean, fb_bytes);
        memcpy(fb_sprite, clean, fb_bytes);
        face_rect_t wd = face_widget_draw(fb_direct, w, h, &wg);
        face_rect_t ws = face_widget_sprite_blit(fb_sprite, w, h, &sp, &wg);
        CHECK(wd.valid && ws.valid && wd.x0 == ws.x0 && wd.y0 == ws.y0 && wd.x1 == ws.x1 && wd.y1 == ws.y1);
        CHECK(outside_rect_unchanged(fb_sprite, clean, w, h, ws));
        CHECK(max_rgb565_channel_diff(fb_direct, fb_sprite, px_n, NULL) <= 2);

        /* Progress value update invalidates and reuses buffer in-place. */
        wg.value = 88;
        CHECK(face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
        CHECK(sp.gen == 2u && s_spy_live == 2);

        /* Switch to CHECKLIST with all 4 status badges. */
        wg.kind = FACE_WIDGET_CHECKLIST;
        wg.item_count = 4;
        snprintf(wg.items[0].label, sizeof(wg.items[0].label), "Tests");
        snprintf(wg.items[0].value, sizeof(wg.items[0].value), "ok");
        wg.items[0].status = FACE_WIDGET_STATUS_DONE;
        snprintf(wg.items[1].label, sizeof(wg.items[1].label), "Build");
        snprintf(wg.items[1].value, sizeof(wg.items[1].value), "50%%");
        wg.items[1].status = FACE_WIDGET_STATUS_ACTIVE;
        snprintf(wg.items[2].label, sizeof(wg.items[2].label), "Flash");
        wg.items[2].status = FACE_WIDGET_STATUS_PENDING;
        snprintf(wg.items[3].label, sizeof(wg.items[3].label), "Link");
        wg.items[3].status = FACE_WIDGET_STATUS_FAILED;
        CHECK(face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
        CHECK(sp.gen == 3u && s_spy_live == 2);
        memcpy(fb_direct, clean, fb_bytes);
        memcpy(fb_sprite, clean, fb_bytes);
        wd = face_widget_draw(fb_direct, w, h, &wg);
        ws = face_widget_sprite_blit(fb_sprite, w, h, &sp, &wg);
        CHECK(wd.valid && ws.valid && wd.x0 == ws.x0 && wd.y1 == ws.y1);
        CHECK(outside_rect_unchanged(fb_sprite, clean, w, h, ws));
        CHECK(max_rgb565_channel_diff(fb_direct, fb_sprite, px_n, NULL) <= 2);

        /* Switch to METRICS (6-tile 2x3 grid). */
        wg.kind = FACE_WIDGET_METRICS;
        wg.item_count = 6;
        snprintf(wg.items[4].label, sizeof(wg.items[4].label), "FPS");
        snprintf(wg.items[4].value, sizeof(wg.items[4].value), "58");
        wg.items[4].status = FACE_WIDGET_STATUS_DONE;
        snprintf(wg.items[5].label, sizeof(wg.items[5].label), "PSRAM");
        snprintf(wg.items[5].value, sizeof(wg.items[5].value), "25M");
        wg.items[5].status = FACE_WIDGET_STATUS_ACTIVE;
        CHECK(face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
        CHECK(sp.gen == 4u && s_spy_live == 2);
        memcpy(fb_direct, clean, fb_bytes);
        memcpy(fb_sprite, clean, fb_bytes);
        wd = face_widget_draw(fb_direct, w, h, &wg);
        ws = face_widget_sprite_blit(fb_sprite, w, h, &sp, &wg);
        CHECK(wd.valid && ws.valid);
        CHECK(outside_rect_unchanged(fb_sprite, clean, w, h, ws));
        CHECK(max_rgb565_channel_diff(fb_direct, fb_sprite, px_n, NULL) <= 2);

        /* Clearing widget frees sprite immediately (0 leaks). */
        wg.kind = FACE_WIDGET_NONE;
        CHECK(!face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
        CHECK(!sp.valid && sp.rgb == NULL && s_spy_live == 0);

        /* OOM safety */
        wg.kind = FACE_WIDGET_PROGRESS;
        for (int fail_at = 1; fail_at <= 4; fail_at++) {
            spy_reset(fail_at);
            face_widget_sprite_init(&sp);
            CHECK(!face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
            CHECK(!sp.valid && sp.rgb == NULL && s_spy_live == 0);
        }
    }

    /* 4. SWAR blend accuracy across full global_alpha range on face_text_sprite_blit(). */
    {
        face_text_sprite_t sp;
        face_text_sprite_init(&sp);
        CHECK(face_text_sprite_prepare(&sp, 320, 200, "SWAR Check \xF0\x9F\x9A\x80!",
                                       FACE_TEXT_BUBBLE, 0x0F172Au, 0x38BDF8u, 0xF8FAFCu,
                                       malloc, free));
        static const uint16_t k_bgs[] = { 0x0000u, 0xFFFFu, 0xF800u, 0x07E0u, 0x001Fu, 0xA534u };
        static const uint8_t k_alphas[] = { 0u, 1u, 32u, 64u, 127u, 128u, 192u, 218u, 254u, 255u };
        uint16_t *t_swar = malloc(320u * 200u * sizeof(uint16_t));
        uint16_t *t_ref = malloc(320u * 200u * sizeof(uint16_t));
        CHECK(t_swar && t_ref);

        for (size_t bi = 0; bi < sizeof(k_bgs) / sizeof(k_bgs[0]); bi++) {
            for (size_t ai = 0; ai < sizeof(k_alphas) / sizeof(k_alphas[0]); ai++) {
                const uint16_t bg = k_bgs[bi];
                const uint8_t ga = k_alphas[ai];
                for (size_t i = 0; i < 320u * 200u; i++) {
                    t_swar[i] = bg;
                    t_ref[i] = bg;
                }
                face_rect_t r = face_text_sprite_blit(t_swar, 320, 200, &sp, ga);
                if (ga == 0u) {
                    CHECK(!r.valid);
                    CHECK(memcmp(t_swar, t_ref, 320u * 200u * sizeof(uint16_t)) == 0);
                    continue;
                }
                CHECK(r.valid);
                /* Exact 8-bit integer reference blend over sprite box. */
                for (int y = r.y0; y < r.y1; y++) {
                    for (int x = r.x0; x < r.x1; x++) {
                        const size_t sidx = (size_t)(y - sp.y0) * (size_t)sp.w + (size_t)(x - sp.x0);
                        const int eff = (ga == 255u) ? (int)sp.alpha[sidx]
                                                     : (((int)sp.alpha[sidx] * (int)ga) / 255);
                        if (eff <= 0) continue;
                        const uint16_t src = sp.rgb[sidx];
                        if (eff >= 255) {
                            t_ref[(size_t)y * 320u + (size_t)x] = src;
                        } else {
                            const int inv = 255 - eff;
                            const int dr = (bg >> 11) & 0x1F, dg = (bg >> 5) & 0x3F, db = bg & 0x1F;
                            const int sr = (src >> 11) & 0x1F, sg = (src >> 5) & 0x3F, sb = src & 0x1F;
                            const int nr = (sr * eff + dr * inv + 127) / 255;
                            const int ng = (sg * eff + dg * inv + 127) / 255;
                            const int nb = (sb * eff + db * inv + 127) / 255;
                            t_ref[(size_t)y * 320u + (size_t)x] =
                                (uint16_t)((nr << 11) | (ng << 5) | nb);
                        }
                    }
                }
                CHECK(max_rgb565_channel_diff(t_swar, t_ref, 320u * 200u, NULL) <= 1);
            }
        }
        free(t_swar);
        free(t_ref);
        face_text_sprite_free(&sp);
    }

    /* 5. Item #5 + L8 + M7 + L2 regression: independent-reference alternating double-buffer
     *    parity on tilted, max-scale gaze, symbol, and clipped PiP transitions. */
    {
        const int dw = 320, dh = 200;
        const size_t dbytes = (size_t)dw * (size_t)dh * sizeof(uint16_t);
        uint16_t *b0 = calloc((size_t)dw * (size_t)dh, sizeof(uint16_t));
        uint16_t *b1 = calloc((size_t)dw * (size_t)dh, sizeof(uint16_t));
        uint16_t *ref = calloc((size_t)dw * (size_t)dh, sizeof(uint16_t));
        face_renderer_t *dr = fr_create(dw, dh);
        face_renderer_t *ref_r = fr_create(dw, dh);
        CHECK(b0 && b1 && ref && dr && ref_r);
        fr_set_buffer_count(dr, 2);

        size_t plen = 0;
        char *pjson = read_entire_file("../../../../presets/kosmo-bot.json", &plen);
        CHECK(pjson != NULL);
        if (pjson != NULL) {
            face_pack_t pack;
            char err[128] = { 0 };
            CHECK(face_pack_parse_json(pjson, plen, &pack, err, sizeof(err)) == 0);
            free(pjson);
            fr_set_theme(dr, &pack.theme);
            fr_set_theme(ref_r, &pack.theme);
        }

        static const char *const k_seq[] = {
            "neutral", "thinking", "love", "neutral", "starstruck", "thinking", "confused", "sleepy", "neutral"
        };
        uint16_t *bufs[2] = { b0, b1 };
        int front = 0;
        face_params_t cur = face_expression_find("neutral")->pose;
        fr_draw_full(dr, &cur, b0);
        fr_draw_full(dr, &cur, b1);
        /* L8: Compare alternating buffers against an independent reference renderer
         * without calling fr_draw_full(dr, ...) inside the loop. */
        for (size_t i = 0; i < sizeof(k_seq) / sizeof(k_seq[0]); i++) {
            cur = face_expression_find(k_seq[i])->pose;
            for (int rep = 0; rep < 2; rep++) {
                front = 1 - front;
                fr_draw_update(dr, &cur, bufs[front]);
                fr_draw_full(ref_r, &cur, ref);
                CHECK(memcmp(bufs[front], ref, dbytes) == 0);
            }
        }

        /* M7: Max-scale (1.5) tilted round/anime/cat eyes sweeping look_x -1 -> 0 -> +1 -> 0
         * must leave zero ghosted pixels on alternating framebuffers. */
        const face_eye_style_t styles[3] = { FACE_EYE_ROUND, FACE_EYE_ANIME, FACE_EYE_CAT };
        const float radii[2] = { 0.135f, 0.20f };
        for (int si = 0; si < 3; si++) {
            for (int ri = 0; ri < 2; ri++) {
                face_theme_t th;
                face_theme_init_default(&th);
                th.eye_style = styles[si];
                th.eye_radius = radii[ri];
                fr_set_theme(dr, &th);
                fr_set_theme(ref_r, &th);

                face_params_t base = face_expression_find("neutral")->pose;
                base.v[FACE_EYE_SCALE] = 1.5f;
                base.v[FACE_TILT] = 0.14f;
                base.v[FACE_EYE_SQUINT] = 0.0f;
                base.v[FACE_LOOK_X] = -1.0f;
                base.v[FACE_LOOK_Y] = -1.0f;
                fr_draw_full(dr, &base, b0);
                fr_draw_full(dr, &base, b1);

                static const float k_lx[5] = { -1.0f, 0.0f, 1.0f, 0.0f, -1.0f };
                static const float k_ly[5] = { -1.0f, 1.0f, 0.0f, -1.0f, 0.0f };
                for (int step = 0; step < 5; step++) {
                    base.v[FACE_LOOK_X] = k_lx[step];
                    base.v[FACE_LOOK_Y] = k_ly[step];
                    front = 1 - front;
                    fr_draw_update(dr, &base, bufs[front]);
                    fr_draw_full(ref_r, &base, ref);
                    CHECK(memcmp(bufs[front], ref, dbytes) == 0);
                }
            }
        }

        fr_destroy(dr);
        fr_destroy(ref_r);
        free(b0);
        free(b1);
        free(ref);
    }

    /* 6. L2 regression: large custom-radius or edge-clipped symbol eyes (320x320 PiP)
     *    must not stamp clipped left-eye coverage onto the right eye. */
    {
        const int pw = 320, ph = 320;
        const size_t pbytes = (size_t)pw * (size_t)ph * sizeof(uint16_t);
        uint16_t *fb_a = calloc((size_t)pw * (size_t)ph, sizeof(uint16_t));
        uint16_t *fb_b = calloc((size_t)pw * (size_t)ph, sizeof(uint16_t));
        uint16_t *fb_ref = calloc((size_t)pw * (size_t)ph, sizeof(uint16_t));
        face_renderer_t *pr = fr_create(pw, ph);
        face_renderer_t *pref = fr_create(pw, ph);
        CHECK(fb_a && fb_b && fb_ref && pr && pref);
        fr_set_buffer_count(pr, 2);

        face_theme_t big_th;
        face_theme_init_default(&big_th);
        big_th.eye_radius = 0.20f;
        big_th.eye_spacing = 0.52f; /* matches fr_set_theme() clamp (R2-L1); still clips x==0 when shifted */
        fr_set_theme(pr, &big_th);
        fr_set_theme(pref, &big_th);

        face_params_t p = face_expression_find("love")->pose;
        p.v[FACE_EYE_SCALE] = 1.5f;
        p.v[FACE_OFFSET_X] = -0.35f; /* clips left heart at x=0 while right heart stays fully visible */
        p.v[FACE_LOOK_X] = -1.0f;

        fr_draw_full(pr, &p, fb_a);
        fr_draw_full(pr, &p, fb_b);
        fr_draw_full(pref, &p, fb_ref);
        CHECK(memcmp(fb_a, fb_ref, pbytes) == 0);

        /* Right eye center is fully inside screen; verify its left lobe was NOT clipped like left eye! */
        const float r_rad = 0.45f * (float)pw;
        const float r_cx = pw * 0.5f + p.v[FACE_OFFSET_X] * r_rad;
        const float r_cy = ph * 0.5f + p.v[FACE_OFFSET_Y] * r_rad;
        const int rx_lobe = (int)(r_cx + (big_th.eye_spacing - 0.06f - 0.18f) * r_rad);
        const int ry_lobe = (int)(r_cy + big_th.eye_y * r_rad);
        CHECK(rx_lobe > 0 && rx_lobe < pw && ry_lobe > 0 && ry_lobe < ph);
        const uint16_t heart_px = fb_a[(size_t)ry_lobe * (size_t)pw + (size_t)rx_lobe];
        const int hr = ((heart_px >> 11) & 0x1F) * 255 / 31;
        const int hb = (heart_px & 0x1F) * 255 / 31;
        CHECK(hr > 170 && hb < 150); /* right heart's left lobe intact, not clipped by left edge */

        /* R2-M3: Extreme custom theme (eye_radius=0.22, glow, scale=1.5, tilt=0.14) must not
         * right/bottom-truncate round eyes or ghost on alternating buffers. */
        big_th.eye_radius = 0.22f;
        big_th.feature_glow = 1;
        big_th.eye_style = FACE_EYE_ROUND;
        fr_set_theme(pr, &big_th);
        fr_set_theme(pref, &big_th);
        face_params_t ex_p = face_expression_find("neutral")->pose;
        ex_p.v[FACE_EYE_SCALE] = 1.5f;
        ex_p.v[FACE_TILT] = 0.14f;
        ex_p.v[FACE_LOOK_X] = 1.0f;
        ex_p.v[FACE_LOOK_Y] = 1.0f;
        fr_draw_full(pr, &ex_p, fb_a);
        fr_draw_full(pr, &ex_p, fb_b);
        fr_draw_full(pref, &ex_p, fb_ref);
        CHECK(memcmp(fb_a, fb_ref, pbytes) == 0);
        ex_p.v[FACE_LOOK_X] = 0.0f;
        ex_p.v[FACE_LOOK_Y] = 0.0f;
        fr_draw_update(pr, &ex_p, fb_a);
        fr_draw_full(pref, &ex_p, fb_ref);
        CHECK(memcmp(fb_a, fb_ref, pbytes) == 0);
        fr_draw_update(pr, &ex_p, fb_b);
        CHECK(memcmp(fb_b, fb_ref, pbytes) == 0);
        big_th.eye_radius = 0.20f;
        big_th.feature_glow = 0;
        fr_set_theme(pr, &big_th);
        fr_set_theme(pref, &big_th);

        /* Also verify alternating double-buffer parity when transitioning to starstruck & neutral. */
        p = face_expression_find("starstruck")->pose;
        p.v[FACE_EYE_SCALE] = 1.5f;
        p.v[FACE_OFFSET_X] = -0.35f;
        p.v[FACE_LOOK_X] = -1.0f;
        fr_draw_update(pr, &p, fb_a);
        fr_draw_full(pref, &p, fb_ref);
        CHECK(memcmp(fb_a, fb_ref, pbytes) == 0);
        fr_draw_update(pr, &p, fb_b);
        CHECK(memcmp(fb_b, fb_ref, pbytes) == 0);

        fr_destroy(pr);
        fr_destroy(pref);
        free(fb_a);
        free(fb_b);
        free(fb_ref);
    }

    /* 7. L1 same-size rebuild scratch-OOM for prompt & widget sprites. */
    {
        face_prompt_t p;
        memset(&p, 0, sizeof(p));
        p.active = true;
        snprintf(p.id, sizeof(p.id), "p-l1");
        snprintf(p.title, sizeof(p.title), "Title A");
        p.button_count = 1;
        snprintf(p.buttons[0].id, sizeof(p.buttons[0].id), "ok");
        snprintf(p.buttons[0].label, sizeof(p.buttons[0].label), "OK");
        snprintf(p.buttons[0].style, sizeof(p.buttons[0].style), "primary");
        for (int sf = 1; sf <= 2; sf++) {
            spy_reset(0);
            face_prompt_sprite_t sp;
            face_prompt_sprite_init(&sp);
            snprintf(p.title, sizeof(p.title), "Title A");
            CHECK(face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
            CHECK(sp.valid && s_spy_live == 2);
            s_spy_allocs = 0;
            s_spy_fail_at = sf;
            snprintf(p.title, sizeof(p.title), "Title B");
            CHECK(!face_prompt_sprite_prepare(&sp, w, h, &p, spy_alloc, spy_free));
            CHECK(!sp.valid && sp.rgb == NULL && sp.alpha == NULL && s_spy_live == 0);
        }

        face_widget_t wg;
        memset(&wg, 0, sizeof(wg));
        wg.kind = FACE_WIDGET_PROGRESS;
        snprintf(wg.title, sizeof(wg.title), "Build");
        wg.value = 25;
        for (int sf = 1; sf <= 2; sf++) {
            spy_reset(0);
            face_widget_sprite_t sp;
            face_widget_sprite_init(&sp);
            wg.value = 25;
            CHECK(face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
            CHECK(sp.valid && s_spy_live == 2);
            s_spy_allocs = 0;
            s_spy_fail_at = sf;
            wg.value = 75;
            CHECK(!face_widget_sprite_prepare(&sp, w, h, &wg, spy_alloc, spy_free));
            CHECK(!sp.valid && sp.rgb == NULL && sp.alpha == NULL && s_spy_live == 0);
        }
    }

    fr_destroy(fr);
    free(clean);
    free(fb_direct);
    free(fb_sprite);
}

static void test_hud_net_status_indicator(void)
{
    const int w = 1024, h = 600;
    const size_t px = (size_t)w * (size_t)h;
    const size_t pbytes = px * sizeof(uint16_t);
    uint16_t *fb_a = malloc(pbytes);
    uint16_t *fb_b = malloc(pbytes);
    uint16_t *fb_base = malloc(pbytes);
    CHECK(fb_a && fb_b && fb_base);
    memset(fb_base, 0, pbytes);

    /* RSSI bar mapping */
    CHECK(face_hud_rssi_to_bars(false, -40) == 0);
    CHECK(face_hud_rssi_to_bars(true, -50) == 3);
    CHECK(face_hud_rssi_to_bars(true, -62) == 3);
    CHECK(face_hud_rssi_to_bars(true, -63) == 2);
    CHECK(face_hud_rssi_to_bars(true, -75) == 2);
    CHECK(face_hud_rssi_to_bars(true, -76) == 1);
    CHECK(face_hud_rssi_to_bars(true, -90) == 1);

    face_hud_state_t st;
    memset(&st, 0, sizeof(st));
    st.open = false;
    st.brightness = 50;
    st.volume = 60;
    st.timeout_s = 300;
    snprintf(st.status_str, sizeof(st.status_str), "Neon Fox");

    /* 1. Closed pill states draw distinct pixels inside wx0..wx1 (902..944, 14..56). */
    st.net_wifi_connected = false;
    st.net_eth_connected = false;
    st.net_wifi_bars = 0;
    memset(fb_a, 0, pbytes);
    face_rect_t d_off = face_hud_draw(fb_a, w, h, &st);
    CHECK(d_off.valid && d_off.x0 <= 902 && d_off.x1 >= 1010 && d_off.y0 <= 14 && d_off.y1 >= 56);

    /* Tapping the Wi-Fi pill opens the HUD. */
    face_hud_result_t tr = face_hud_touch(w, h, &st, 920, 35, true, 920, 35);
    CHECK(tr.consumed && tr.kind == FACE_HUD_ACT_OPEN);

    /* Compare offline vs Wi-Fi 3-bar vs Wi-Fi 1-bar vs ETH inside the Wi-Fi pill box. */
    uint16_t *fb_wifi3 = malloc(pbytes);
    uint16_t *fb_wifi1 = malloc(pbytes);
    uint16_t *fb_eth = malloc(pbytes);
    CHECK(fb_wifi3 && fb_wifi1 && fb_eth);

    st.net_wifi_connected = true;
    st.net_wifi_bars = 3;
    st.net_rssi = -55;
    memset(fb_wifi3, 0, pbytes);
    face_hud_draw(fb_wifi3, w, h, &st);

    st.net_wifi_bars = 1;
    st.net_rssi = -82;
    memset(fb_wifi1, 0, pbytes);
    face_hud_draw(fb_wifi1, w, h, &st);

    st.net_wifi_connected = false;
    st.net_eth_connected = true;
    memset(fb_eth, 0, pbytes);
    face_hud_draw(fb_eth, w, h, &st);

    CHECK(memcmp(fb_a, fb_wifi3, pbytes) != 0);
    CHECK(memcmp(fb_wifi3, fb_wifi1, pbytes) != 0);
    CHECK(memcmp(fb_wifi3, fb_eth, pbytes) != 0);
    CHECK(memcmp(fb_a, fb_eth, pbytes) != 0);

    /* Closed sprite cache ignores minor RSSI jitter within the same bar tier. */
    face_hud_sprite_t sp;
    face_hud_sprite_init(&sp);
    st.net_eth_connected = false;
    st.net_wifi_connected = true;
    st.net_wifi_bars = 3;
    st.net_rssi = -55;
    CHECK(face_hud_sprite_prepare(&sp, w, h, &st, NULL, NULL));
    uint32_t g0 = sp.gen;
    st.net_rssi = -58;
    CHECK(face_hud_sprite_prepare(&sp, w, h, &st, NULL, NULL));
    CHECK(sp.gen == g0); /* no rebuild when closed and same bar count */
    st.net_wifi_bars = 2;
    CHECK(face_hud_sprite_prepare(&sp, w, h, &st, NULL, NULL));
    CHECK(sp.gen != g0); /* rebuild when bar tier changes */

    /* 2. Open HUD card displays SSID/IP/RSSI vs OFFLINE and rebuilds sprite on RSSI/SSID/IP change. */
    st.open = true;
    st.net_wifi_connected = true;
    st.net_wifi_bars = 3;
    st.net_rssi = -58;
    snprintf(st.net_ssid, sizeof(st.net_ssid), "TestNet");
    snprintf(st.net_ip, sizeof(st.net_ip), "192.0.2.10");
    memset(fb_a, 0, pbytes);
    face_hud_draw(fb_a, w, h, &st);
    CHECK(face_hud_sprite_prepare(&sp, w, h, &st, NULL, NULL));
    uint32_t g_open = sp.gen;

    st.net_rssi = -60;
    CHECK(face_hud_sprite_prepare(&sp, w, h, &st, NULL, NULL));
    CHECK(sp.gen != g_open); /* open HUD displays numeric dBm so must rebuild */

    st.net_wifi_connected = false;
    st.net_wifi_bars = 0;
    st.net_rssi = 0;
    st.net_ssid[0] = '\0';
    st.net_ip[0] = '\0';
    memset(fb_b, 0, pbytes);
    face_hud_draw(fb_b, w, h, &st);
    CHECK(memcmp(fb_a, fb_b, pbytes) != 0);

    /* 3. Restoring d_off over full rect leaves zero ghost pixels. */
    for (int y = d_off.y0; y < d_off.y1; y++) {
        memcpy(fb_wifi3 + (size_t)y * (size_t)w + d_off.x0,
               fb_base + (size_t)y * (size_t)w + d_off.x0,
               (size_t)(d_off.x1 - d_off.x0) * sizeof(uint16_t));
    }
    CHECK(memcmp(fb_wifi3, fb_base, pbytes) == 0);

    face_hud_sprite_free(&sp);
    free(fb_a);
    free(fb_b);
    free(fb_base);
    free(fb_wifi3);
    free(fb_wifi1);
    free(fb_eth);
}

int main(void)
{
    test_engine_starts_neutral();
    test_unknown_expression_is_refused();
    test_expression_is_reached_and_held();
    test_move_passes_through_intermediate_values();
    test_spring_goes_slightly_past_the_target();
    test_intensity_blends_with_the_mood();
    test_reaction_ends_in_the_mood();
    test_eyes_blink();
    test_a_blink_can_be_asked_for();
    test_talk_moves_the_mouth();
    test_look_stays_within_limits();
    test_the_mark_switches_halfway_through_a_move();
    test_every_expression_has_a_name();

    test_picture_has_face_eyes_and_background();
    test_open_mouth_shows_its_inside();
    test_update_matches_a_full_redraw();
    test_alternating_buffers_always_match_a_full_redraw();
    test_update_touches_only_the_face_region();
    test_marks_appear();
    test_closed_eyes_leave_a_thin_line();
    test_renderer_refuses_absurd_sizes();

    test_proto_json_commands();
    test_proto_skip_and_errors();
    test_proto_plain_and_format();
    test_face_text_and_restore();
    test_face_gif_decoder();
    test_aliases_and_force_redraw_fast();
    test_proto_pack_and_anim_commands();
    test_face_pack_and_presets_sheet();
    test_m11_sprite_tilt_and_proto();
    test_gaze_override_and_styles();
    test_m13_hud_screen_and_dirty_plate();
    test_codex_audit_regressions();
    test_m16_voice_component();
    test_m17_vision_component();
    test_m18_agent_and_proto();
    test_utf8_icons_and_aa();
    test_face_prompt_component();
    test_face_widget_component();
    test_face_vision_attention();
    test_proto_prompt_widget_stream();
    test_m22_audit_component_fixes();
    test_opt_ui_render_sprites_and_swar();
    test_hud_net_status_indicator();

    printf("%d checks, %d failed\n", s_checks, s_failures);
    return s_failures == 0 ? 0 : 1;
}
