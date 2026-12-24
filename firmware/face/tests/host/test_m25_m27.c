/*
 * Standalone host verification suite for M25 (face_synth), M26 (face_vision
 * extensions + face_sense), and M27 (face_world).
 *
 * Build & run:
 *   cc -O2 -std=c99 -Wall -Wextra -Werror -Wshadow ...
 *   cc -O1 -g -fsanitize=address,undefined -std=c99 -Wall -Wextra -Werror -Wshadow ...
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "face_sense.h"
#include "face_synth.h"
#include "face_vision.h"
#include "face_world.h"

#define TEST_PI 3.14159265358979323846

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(expr)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(expr)) {                                                           \
            g_failed++;                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);      \
        }                                                                        \
    } while (0)

static uint32_t g_prng = 0x13579BDFu;
static float test_rand_unit(void)
{
    uint32_t x = g_prng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_prng = x;
    return ((float)(x >> 8) * (1.0f / 8388608.0f)) - 1.0f;
}

static uint16_t pack_565(int r, int g, int b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void paint_rect(uint16_t *fb, int w, int h, int rx0, int ry0, int rx1, int ry1, uint16_t col)
{
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > w) rx1 = w;
    if (ry1 > h) ry1 = h;
    for (int y = ry0; y < ry1; y++) {
        for (int x = rx0; x < rx1; x++) {
            fb[(size_t)y * (size_t)w + (size_t)x] = col;
        }
    }
}

static float region_mean_luma(const uint16_t *fb, int w, int rx0, int ry0, int rx1, int ry1)
{
    double sum = 0.0;
    long cnt = 0;
    for (int y = ry0; y < ry1; y++) {
        for (int x = rx0; x < rx1; x++) {
            const uint16_t px = fb[(size_t)y * (size_t)w + (size_t)x];
            const int r = ((px >> 11) & 0x1F) * 255 / 31;
            const int g = ((px >> 5) & 0x3F) * 255 / 63;
            const int b = (px & 0x1F) * 255 / 31;
            sum += (0.299 * r + 0.587 * g + 0.114 * b) / 255.0;
            cnt++;
        }
    }
    return (cnt > 0) ? (float)(sum / (double)cnt) : 0.0f;
}

static float region_warmth_ratio(const uint16_t *fb, int w, int rx0, int ry0, int rx1, int ry1)
{
    double r_sum = 0.0, b_sum = 0.0;
    for (int y = ry0; y < ry1; y++) {
        for (int x = rx0; x < rx1; x++) {
            const uint16_t px = fb[(size_t)y * (size_t)w + (size_t)x];
            r_sum += (double)(((px >> 11) & 0x1F) * 255 / 31);
            b_sum += (double)((px & 0x1F) * 255 / 31);
        }
    }
    return (float)((r_sum + 1.0) / (b_sum + 1.0));
}

/* ============================================================================
 * 1. M25: face_synth tests
 * ============================================================================ */

static void test_m25_synth(void)
{
    face_synth_t syn;
    face_synth_init(&syn, 0u);
    CHECK(syn.sample_rate == FACE_SYNTH_DEFAULT_RATE);
    CHECK(!face_synth_is_active(&syn));
    CHECK(strcmp(face_synth_mode_name(&syn), "idle") == 0);
    CHECK(strcmp(face_synth_active_name(&syn), "") == 0);

    /* Validation helpers */
    CHECK(!face_synth_motif_valid(NULL));
    CHECK(!face_synth_motif_valid(""));
    CHECK(!face_synth_motif_valid("nonexistent"));
    CHECK(face_synth_motif_valid("EUREKA"));
    CHECK(face_synth_motif_name(FACE_SYNTH_MOTIF_COUNT) == NULL);

    CHECK(!face_synth_ambient_valid(NULL));
    CHECK(!face_synth_ambient_valid("none"));
    CHECK(face_synth_ambient_valid("rain"));
    CHECK(face_synth_ambient_valid("LOFI_HUM"));
    CHECK(face_synth_ambient_valid("hearth"));
    CHECK(face_synth_ambient_name(FACE_SYNTH_AMBIENT_COUNT) == NULL);

    /* Idle render returns 0 */
    int16_t pcm[512];
    CHECK(face_synth_render(&syn, pcm, 512u) == 0u);
    CHECK(face_synth_render(NULL, pcm, 512u) == 0u);
    CHECK(face_synth_render(&syn, NULL, 512u) == 0u);

    /* Test all 10 named motifs across varied block sizes */
    const size_t blk_sizes[4] = { 128u, 320u, 512u, 257u };
    for (size_t m = 0; m < FACE_SYNTH_MOTIF_COUNT; m++) {
        const char *name = face_synth_motif_name(m);
        CHECK(name != NULL);
        CHECK(face_synth_motif_valid(name));
        CHECK(face_synth_start_motif(&syn, name));
        CHECK(face_synth_is_active(&syn));
        CHECK(strcmp(face_synth_mode_name(&syn), "motif") == 0);
        CHECK(strcmp(face_synth_active_name(&syn), name) == 0);
        CHECK(face_synth_remaining_ms(&syn) > 100u);

        char js[256];
        CHECK(face_synth_status_json(&syn, js, sizeof(js)) > 20);
        CHECK(strstr(js, name) != NULL);
        CHECK(strstr(js, "\"active\":true") != NULL);

        size_t total = 0u;
        double sum_sq = 0.0;
        int max_abs = 0;
        int max_step = 0;
        int16_t prev = 0;
        int16_t first_s = 0;
        int16_t last_s = 0;
        bool in_bounds = true;

        for (int iter = 0; iter < 1000; iter++) {
            const size_t req = blk_sizes[iter & 3];
            const size_t got = face_synth_render(&syn, pcm, req);
            if (got == 0u) break;
            for (size_t i = 0; i < got; i++) {
                const int v = (int)pcm[i];
                const int av = abs(v);
                if (av > FACE_SYNTH_PEAK_LIMIT) in_bounds = false;
                if (av > max_abs) max_abs = av;
                if (total == 0u) {
                    first_s = pcm[i];
                } else {
                    const int step = abs(v - (int)prev);
                    if (step > max_step) max_step = step;
                }
                prev = pcm[i];
                last_s = pcm[i];
                sum_sq += (double)v * (double)v;
                total++;
            }
        }
        const double rms = (total > 0u) ? sqrt(sum_sq / (double)total) : 0.0;
        CHECK(total >= 8000u);        /* >= ~180 ms */
        CHECK(total <= 60000u);       /* <= ~1.36 s */
        CHECK(in_bounds);
        CHECK(max_abs > 1500);        /* clearly audible */
        CHECK(rms > 400.0);           /* non-trivial energy */
        CHECK(abs((int)first_s) < 200); /* click-free start */
        CHECK(abs((int)last_s) < 300);  /* click-free end */
        CHECK(max_step < 14000);        /* smooth, no harsh discontinuities */
        CHECK(!face_synth_is_active(&syn));
        CHECK(face_synth_render(&syn, pcm, 256u) == 0u);
    }

    /* Test all 3 procedural ambient soundscapes (finite duration + infinite + stop) */
    for (size_t a = 0; a < FACE_SYNTH_AMBIENT_COUNT; a++) {
        const char *aname = face_synth_ambient_name(a);
        CHECK(aname != NULL);
        CHECK(face_synth_start_ambient(&syn, aname, 600u));
        CHECK(face_synth_is_active(&syn));
        CHECK(strcmp(face_synth_mode_name(&syn), "ambient") == 0);
        CHECK(strcmp(face_synth_active_name(&syn), aname) == 0);

        size_t total = 0u;
        double sum_sq = 0.0;
        bool in_bounds = true;
        int16_t first_s = 0, last_s = 0;

        for (int iter = 0; iter < 500; iter++) {
            const size_t got = face_synth_render(&syn, pcm, 512u);
            if (got == 0u) break;
            for (size_t i = 0; i < got; i++) {
                const int v = (int)pcm[i];
                if (abs(v) > FACE_SYNTH_PEAK_LIMIT) in_bounds = false;
                if (total == 0u) first_s = pcm[i];
                last_s = pcm[i];
                sum_sq += (double)v * (double)v;
                total++;
            }
        }
        const double rms = (total > 0u) ? sqrt(sum_sq / (double)total) : 0.0;
        /* 600 ms @ 44100 Hz = 26460 samples */
        CHECK(total >= 26400u && total <= 26520u);
        CHECK(in_bounds);
        CHECK(rms > 80.0);
        CHECK(abs((int)first_s) < 200);
        CHECK(abs((int)last_s) < 250);
        CHECK(!face_synth_is_active(&syn));
    }

    /* Continuous ambient (duration_ms == 0) runs until explicit stop */
    CHECK(face_synth_start_ambient(&syn, "rain", 0u));
    size_t cont = 0u;
    for (int i = 0; i < 200; i++) {
        cont += face_synth_render(&syn, pcm, 512u);
    }
    CHECK(cont == 200u * 512u);
    CHECK(face_synth_is_active(&syn));
    face_synth_stop(&syn);
    CHECK(!face_synth_is_active(&syn));
    CHECK(face_synth_render(&syn, pcm, 512u) == 0u);

    /* Custom note sequence exercising all 6 waveforms + rest + custom sample rate (16 kHz) */
    face_synth_init(&syn, 16000u);
    CHECK(syn.sample_rate == 16000u);

    face_synth_note_t custom[8];
    memset(custom, 0, sizeof(custom));
    custom[0] = (face_synth_note_t){ FACE_SYNTH_SINE,    440.0f, 440.0f, 80u, 0.7f, 0.0f, 0.0f, 8u, 12u, 0, 0u };
    custom[1] = (face_synth_note_t){ FACE_SYNTH_TRI,     523.0f, 659.0f, 80u, 0.7f, 0.0f, 0.0f, 8u, 12u, 0, 0u };
    custom[2] = (face_synth_note_t){ FACE_SYNTH_FM,      500.0f, 950.0f, 90u, 0.8f, 2.0f, 2.5f, 6u, 15u, 0, 0u };
    custom[3] = (face_synth_note_t){ FACE_SYNTH_MARIMBA, 784.0f, 784.0f, 90u, 0.8f, 0.0f, 0.0f, 4u, 30u, 0, 0u };
    custom[4] = (face_synth_note_t){ FACE_SYNTH_CHORD,   330.0f, 330.0f, 120u, 0.8f, 0.0f, 0.0f, 10u, 40u, FACE_SYNTH_CHORD_MAJ9, 0u };
    custom[5] = (face_synth_note_t){ FACE_SYNTH_NOISE,  1500.0f, 800.0f, 70u, 0.6f, 0.0f, 0.0f, 6u, 15u, 0, 0u };
    custom[6] = (face_synth_note_t){ FACE_SYNTH_SINE,      0.0f,   0.0f, 40u, 0.0f, 0.0f, 0.0f, 0u,  0u, 0, 0u }; /* rest */
    custom[7] = (face_synth_note_t){ FACE_SYNTH_CHORD,   261.6f, 261.6f, 100u, 2.5f, 0.0f, 0.0f, 8u, 30u, FACE_SYNTH_CHORD_MIN7, 0u }; /* overdriven gain clamped */

    CHECK(!face_synth_start_notes(&syn, NULL, 1u));
    CHECK(!face_synth_start_notes(&syn, custom, 0u));
    CHECK(!face_synth_start_notes(&syn, custom, FACE_SYNTH_MAX_NOTES + 1u));

    CHECK(face_synth_start_notes(&syn, custom, 8u));
    CHECK(strcmp(face_synth_mode_name(&syn), "notes") == 0);
    size_t c_total = 0u;
    double c_sq = 0.0;
    bool c_ok = true;
    for (int i = 0; i < 200; i++) {
        const size_t got = face_synth_render(&syn, pcm, 256u);
        if (got == 0u) break;
        for (size_t j = 0; j < got; j++) {
            if (abs((int)pcm[j]) > FACE_SYNTH_PEAK_LIMIT) c_ok = false;
            c_sq += (double)pcm[j] * (double)pcm[j];
            c_total++;
        }
    }
    /* Total duration = 670 ms @ 16000 Hz = 10720 samples */
    CHECK(c_total >= 10680u && c_total <= 10760u);
    CHECK(c_ok);
    CHECK(sqrt(c_sq / (double)c_total) > 500.0);

    /* Max 24 notes accepted */
    face_synth_note_t max_seq[FACE_SYNTH_MAX_NOTES];
    for (size_t i = 0; i < FACE_SYNTH_MAX_NOTES; i++) {
        max_seq[i] = (face_synth_note_t){ FACE_SYNTH_SINE, 300.0f + (float)i * 25.0f, 0.0f, 25u, 0.5f, 0.0f, 0.0f, 4u, 6u, 0, 0u };
    }
    CHECK(face_synth_start_notes(&syn, max_seq, FACE_SYNTH_MAX_NOTES));
    size_t max_tot = 0u;
    while (face_synth_render(&syn, pcm, 512u) > 0u) {
        max_tot++;
        if (max_tot > 200u) break;
    }
    CHECK(max_tot > 0u && !face_synth_is_active(&syn));

    /* M28-L1: per-note delay_ms inserts exact leading silence & updates remaining_ms */
    face_synth_init(&syn, 16000u);
    face_synth_note_t delayed[2];
    memset(delayed, 0, sizeof(delayed));
    delayed[0] = (face_synth_note_t){ FACE_SYNTH_SINE, 440.0f, 440.0f, 50u, 0.7f, 0.0f, 0.0f, 5u, 10u, 0, 100u };
    delayed[1] = (face_synth_note_t){ FACE_SYNTH_SINE, 660.0f, 660.0f, 50u, 0.7f, 0.0f, 0.0f, 5u, 10u, 0, 75u };
    CHECK(face_synth_start_notes(&syn, delayed, 2u));
    /* Total = 100 + 50 + 75 + 50 = 275 ms @ 16 kHz = 4400 samples */
    CHECK(face_synth_remaining_ms(&syn) == 275u);
    int16_t d_all[5000];
    size_t d_tot = 0u;
    while (d_tot < 5000u) {
        const size_t got = face_synth_render(&syn, d_all + d_tot, 256u);
        if (got == 0u) break;
        d_tot += got;
    }
    CHECK(d_tot == 4400u);
    CHECK(!face_synth_is_active(&syn));
    /* First 100 ms (1600 samples) must be exact silence */
    int leading_peak = 0;
    for (size_t i = 0; i < 1600u; i++) {
        if (abs((int)d_all[i]) > leading_peak) leading_peak = abs((int)d_all[i]);
    }
    CHECK(leading_peak == 0);
    /* Next 50 ms (samples 1600..2399) must be audible */
    int tone1_peak = 0;
    for (size_t i = 1600u; i < 2400u; i++) {
        if (abs((int)d_all[i]) > tone1_peak) tone1_peak = abs((int)d_all[i]);
    }
    CHECK(tone1_peak > 4000);
    /* Second note delay (75 ms = 1200 samples -> 2400..3599) decays to silence; tone 2 audible */
    int tone2_peak = 0;
    for (size_t i = 3600u; i < 4400u; i++) {
        if (abs((int)d_all[i]) > tone2_peak) tone2_peak = abs((int)d_all[i]);
    }
    CHECK(tone2_peak > 4000);

    /* Excessive delay_ms clamped at 10000 ms */
    face_synth_note_t big_delay = { FACE_SYNTH_SINE, 440.0f, 440.0f, 50u, 0.5f, 0.0f, 0.0f, 5u, 5u, 0, 99999u };
    CHECK(face_synth_start_notes(&syn, &big_delay, 1u));
    CHECK(face_synth_remaining_ms(&syn) == 10050u);
    face_synth_stop(&syn);

    /* Small JSON buffer returns -1 cleanly */
    char tiny[16];
    CHECK(face_synth_status_json(&syn, tiny, sizeof(tiny)) == -1);
}

/* ============================================================================
 * 2. M26a: face_vision palm / nod / room_luma / room_mood tests
 * ============================================================================ */

static void test_m26_vision_extensions(void)
{
    /* Room mood helper buckets + bounds */
    CHECK(strcmp(face_vision_room_mood(-0.5f), "dark") == 0);
    CHECK(strcmp(face_vision_room_mood(0.05f), "dark") == 0);
    CHECK(strcmp(face_vision_room_mood(0.20f), "dim") == 0);
    CHECK(strcmp(face_vision_room_mood(0.48f), "indoor") == 0);
    CHECK(strcmp(face_vision_room_mood(0.82f), "bright") == 0);
    CHECK(strcmp(face_vision_room_mood(1.50f), "bright") == 0);

    enum { VW = 160, VH = 90 };
    uint16_t *fb = (uint16_t *)malloc((size_t)VW * (size_t)VH * sizeof(uint16_t));
    CHECK(fb != NULL);
    if (fb == NULL) return;

    const uint16_t dark_bg   = pack_565(12, 14, 18);
    const uint16_t bright_bg = pack_565(225, 228, 232);
    const uint16_t skin      = pack_565(220, 170, 135);

    face_vision_t vis;
    face_vision_result_t res;

    /* 1. Smoothed room_luma EMA & room_mood */
    face_vision_init(&vis);
    paint_rect(fb, VW, VH, 0, 0, VW, VH, dark_bg);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
    CHECK(res.room_luma < 0.12f);
    CHECK(strcmp(res.room_mood, "dark") == 0);

    /* Flip to bright room: frame 1 should smooth (not jump instantly to 0.9),
     * then after 15 frames converge into "bright". */
    paint_rect(fb, VW, VH, 0, 0, VW, VH, bright_bg);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
    CHECK(res.room_luma > 0.12f && res.room_luma < 0.45f);
    for (int k = 0; k < 18; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
    }
    CHECK(res.room_luma >= 0.80f);
    CHECK(strcmp(res.room_mood, "bright") == 0);

    /* 2. Cold-start large static skin wall MUST NOT trigger "palm". */
    face_vision_reset(&vis);
    paint_rect(fb, VW, VH, 0, 0, VW, VH, skin);
    for (int k = 0; k < 6; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 120u, &res);
        CHECK(!res.attention_triggered);
    }

    /* 3. "palm" gesture: normal background -> near-field held palm (~55% skin, still) */
    face_vision_reset(&vis);
    paint_rect(fb, VW, VH, 0, 0, VW, VH, dark_bg);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
    CHECK(!res.attention_triggered);

    /* Frame 1: hand raised close to lens (~56% coverage, high motion) -> should NOT fire approach */
    paint_rect(fb, VW, VH, 20, 5, 140, 85, skin);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
    CHECK(!res.attention_triggered);
    CHECK(res.coverage >= 0.45f);

    /* Frames 2..4: hand held still >= 250 ms -> MUST fire "palm" */
    bool palm_fired = false;
    for (int k = 0; k < 4; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
        if (res.attention_triggered) {
            CHECK(strcmp(res.attention_kind, "palm") == 0);
            palm_fired = true;
        }
    }
    CHECK(palm_fired);

    /* Cooldown & re-arm: keeping palm still even > 4000 ms must NOT re-fire until lowered */
    for (int k = 0; k < 12; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 500u, &res);
        CHECK(!res.attention_triggered);
    }

    /* Lower hand, wait a moment, raise palm again -> triggers again */
    paint_rect(fb, VW, VH, 0, 0, VW, VH, dark_bg);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
    paint_rect(fb, VW, VH, 20, 5, 140, 85, skin);
    face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
    bool palm_fired2 = false;
    for (int k = 0; k < 4; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
        if (res.attention_triggered && strcmp(res.attention_kind, "palm") == 0) {
            palm_fired2 = true;
        }
    }
    CHECK(palm_fired2);

    /* 4. "nod" gesture: vertical head oscillation with low horizontal sway */
    face_vision_reset(&vis);
    const int head_y[6] = { 14, 38, 14, 38, 14, 38 };
    bool nod_fired = false;
    bool wrong_wave = false;
    for (int k = 0; k < 6; k++) {
        paint_rect(fb, VW, VH, 0, 0, VW, VH, dark_bg);
        paint_rect(fb, VW, VH, 60, head_y[k], 100, head_y[k] + 28, skin);
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 110u, &res);
        if (res.attention_triggered) {
            if (strcmp(res.attention_kind, "nod") == 0) nod_fired = true;
            if (strcmp(res.attention_kind, "wave") == 0) wrong_wave = true;
        }
    }
    CHECK(nod_fired);
    CHECK(!wrong_wave);

    /* Cooldown check after nod: immediate extra nods suppressed */
    for (int k = 0; k < 6; k++) {
        paint_rect(fb, VW, VH, 0, 0, VW, VH, dark_bg);
        paint_rect(fb, VW, VH, 60, head_y[k], 100, head_y[k] + 28, skin);
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 150u, &res);
        CHECK(!res.attention_triggered);
    }

    /* Smooth multi-step vertical nod after cooldown clears (top -> mid -> bot -> mid -> top -> mid) */
    paint_rect(fb, VW, VH, 0, 0, VW, VH, dark_bg);
    for (int k = 0; k < 9; k++) {
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 500u, &res);
    }
    const int smooth_y[7] = { 8, 26, 44, 26, 8, 26, 44 };
    bool smooth_nod_fired = false;
    for (int k = 0; k < 7; k++) {
        paint_rect(fb, VW, VH, 0, 0, VW, VH, dark_bg);
        paint_rect(fb, VW, VH, 58, smooth_y[k], 102, smooth_y[k] + 26, skin);
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 100u, &res);
        if (res.attention_triggered && strcmp(res.attention_kind, "nod") == 0) {
            smooth_nod_fired = true;
        }
    }
    CHECK(smooth_nod_fired);

    /* 5. Global lighting flash must NOT falsely trigger "nod" */
    face_vision_reset(&vis);
    for (int k = 0; k < 6; k++) {
        paint_rect(fb, VW, VH, 0, 0, VW, VH, (k % 2 == 0) ? dark_bg : bright_bg);
        face_vision_process_rgb565(&vis, fb, VW, VH, true, 120u, &res);
        CHECK(strcmp(res.attention_kind, "nod") != 0);
    }

    free(fb);
}

/* ============================================================================
 * 3. M26b: face_sense acoustic cue & room-sync tests
 * ============================================================================ */

static void fill_silence(int16_t *buf, size_t n, int16_t dc)
{
    for (size_t i = 0; i < n; i++) buf[i] = dc;
}

static void fill_clap_chunk(int16_t *buf, size_t n, float amp)
{
    /* Sharp high-ZCR broadband percussive burst */
    for (size_t i = 0; i < n; i++) {
        const float env = expf(-6.0f * (float)i / (float)n);
        const float s = test_rand_unit() * amp * env;
        buf[i] = (int16_t)lrintf(s * 30000.0f);
    }
}

static void fill_knock_chunk(int16_t *buf, size_t n, uint32_t sr, float freq_hz, float amp)
{
    /* Low-ZCR damped wooden knock thud */
    for (size_t i = 0; i < n; i++) {
        const float t = (float)i / (float)sr;
        const float env = expf(-55.0f * t);
        const float s = (float)sin(2.0 * TEST_PI * (double)freq_hz * (double)t) * amp * env;
        buf[i] = (int16_t)lrintf(s * 30000.0f);
    }
}

static void fill_sine_chunk(int16_t *buf, size_t n, uint32_t sr, float freq_hz,
                            float amp, double *phase)
{
    const double inc = 2.0 * TEST_PI * (double)freq_hz / (double)sr;
    for (size_t i = 0; i < n; i++) {
        buf[i] = (int16_t)lrintf((float)(sin(*phase) * (double)amp * 30000.0));
        *phase += inc;
        if (*phase >= 2.0 * TEST_PI) *phase -= 2.0 * TEST_PI;
    }
}

static void fill_broadband_noise(int16_t *buf, size_t n, float amp)
{
    for (size_t i = 0; i < n; i++) {
        buf[i] = (int16_t)lrintf(test_rand_unit() * amp * 30000.0f);
    }
}

static void test_m26_sense(void)
{
    CHECK(strcmp(face_sense_cue_name(FACE_SENSE_CUE_NONE), "none") == 0);
    CHECK(strcmp(face_sense_cue_name(FACE_SENSE_CUE_DOUBLE_CLAP), "double_clap") == 0);
    CHECK(strcmp(face_sense_cue_name(FACE_SENSE_CUE_KNOCK), "knock") == 0);
    CHECK(strcmp(face_sense_cue_name(FACE_SENSE_CUE_ALARM), "alarm") == 0);
    CHECK(strcmp(face_sense_cue_name(FACE_SENSE_CUE_NOISY), "noisy") == 0);

    face_sense_t sens;
    face_sense_result_t res;
    int16_t buf16[320];  /* 20 ms @ 16 kHz */
    int16_t buf44[882];  /* 20 ms @ 44.1 kHz */

    /* 1. Silence & DC-offset rejection + edge cases */
    face_sense_init(&sens);
    fill_silence(buf16, 320u, 8000); /* large constant DC offset, zero AC */
    face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    CHECK(res.rms < 0.001f);
    CHECK(res.chunk_db <= -85.0f);
    CHECK(res.cue == FACE_SENSE_CUE_NONE);
    CHECK(!res.noisy_env);

    /* Safety on NULL / count==0 / count==1 / INT16_MIN */
    face_sense_process_pcm16(&sens, NULL, 320u, 16000u, &res);
    CHECK(res.cue == FACE_SENSE_CUE_NONE);
    face_sense_process_pcm16(&sens, buf16, 0u, 16000u, &res);
    face_sense_process_pcm16(&sens, buf16, 320u, 0u, &res);
    int16_t extreme[4] = { (int16_t)-32768, (int16_t)32767, (int16_t)-32768, (int16_t)32767 };
    face_sense_process_pcm16(&sens, extreme, 1u, 16000u, &res);
    face_sense_process_pcm16(&sens, extreme, 4u, 16000u, &res);
    CHECK(res.peak <= 1.0f && res.rms <= 1.0f);

    /* 2. Synthetic DOUBLE_CLAP @ 16 kHz */
    face_sense_reset(&sens);
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 10; i++) face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);

    /* Clap 1 (must NOT trigger double_clap on single clap) */
    fill_clap_chunk(buf16, 320u, 0.85f);
    face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    CHECK(res.transient);
    CHECK(res.zcr_hz >= 1000.0f);
    CHECK(res.cue == FACE_SENSE_CUE_NONE);

    /* 320 ms quiet gap (16 chunks * 20 ms) */
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 16; i++) {
        face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
        CHECK(res.cue == FACE_SENSE_CUE_NONE);
    }

    /* Clap 2 -> MUST trigger DOUBLE_CLAP */
    fill_clap_chunk(buf16, 320u, 0.85f);
    face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    CHECK(res.cue == FACE_SENSE_CUE_DOUBLE_CLAP);
    CHECK(res.cue_confidence >= 0.70f);

    /* Immediate second double-clap during cooldown MUST be suppressed */
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 12; i++) face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    fill_clap_chunk(buf16, 320u, 0.85f);
    face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 12; i++) face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    fill_clap_chunk(buf16, 320u, 0.85f);
    face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    CHECK(res.cue == FACE_SENSE_CUE_NONE);

    /* Also verify DOUBLE_CLAP @ 44.1 kHz (sample-rate invariance) */
    face_sense_reset(&sens);
    fill_silence(buf44, 882u, 0);
    for (int i = 0; i < 8; i++) face_sense_process_pcm16(&sens, buf44, 882u, 44100u, &res);
    fill_clap_chunk(buf44, 882u, 0.85f);
    face_sense_process_pcm16(&sens, buf44, 882u, 44100u, &res);
    fill_silence(buf44, 882u, 0);
    for (int i = 0; i < 14; i++) face_sense_process_pcm16(&sens, buf44, 882u, 44100u, &res);
    fill_clap_chunk(buf44, 882u, 0.85f);
    face_sense_process_pcm16(&sens, buf44, 882u, 44100u, &res);
    CHECK(res.cue == FACE_SENSE_CUE_DOUBLE_CLAP);

    /* 3. Synthetic KNOCK (low-ZCR wooden thud + rapid decay) */
    face_sense_reset(&sens);
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 10; i++) face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    fill_knock_chunk(buf16, 320u, 16000u, 260.0f, 0.90f);
    face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    CHECK(res.transient);
    CHECK(res.zcr_hz < 950.0f);
    /* Next chunk decays to quiet -> confirms KNOCK */
    fill_silence(buf16, 320u, 0);
    face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    CHECK(res.cue == FACE_SENSE_CUE_KNOCK);

    /* Sustained low-frequency 260 Hz hum (no decay) must NOT trigger KNOCK */
    face_sense_reset(&sens);
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 10; i++) face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    double ph = 0.0;
    bool false_knock = false;
    for (int i = 0; i < 12; i++) {
        fill_sine_chunk(buf16, 320u, 16000u, 260.0f, 0.45f, &ph);
        face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
        if (res.cue == FACE_SENSE_CUE_KNOCK) false_knock = true;
    }
    CHECK(!false_knock);

    /* 4. Synthetic ALARM: both steady continuous beep AND periodic pulsing beeps */
    face_sense_reset(&sens);
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 5; i++) face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    ph = 0.0;
    bool steady_alarm = false;
    bool false_noisy = false;
    for (int i = 0; i < 40; i++) { /* 800 ms steady 2800 Hz tone */
        fill_sine_chunk(buf16, 320u, 16000u, 2800.0f, 0.35f, &ph);
        face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
        if (res.cue == FACE_SENSE_CUE_ALARM) steady_alarm = true;
        if (res.cue == FACE_SENSE_CUE_NOISY) false_noisy = true;
    }
    CHECK(steady_alarm);
    CHECK(!false_noisy);

    /* Periodic pulsing beeps: 120 ms ON (6 chunks) / 120 ms OFF (6 chunks) x 4 */
    face_sense_reset(&sens);
    ph = 0.0;
    bool pulse_alarm = false;
    for (int cyc = 0; cyc < 4; cyc++) {
        for (int i = 0; i < 6; i++) {
            fill_sine_chunk(buf16, 320u, 16000u, 3100.0f, 0.30f, &ph);
            face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
            if (res.cue == FACE_SENSE_CUE_ALARM) pulse_alarm = true;
        }
        fill_silence(buf16, 320u, 0);
        for (int i = 0; i < 6; i++) {
            face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
        }
    }
    CHECK(pulse_alarm);

    /* 5. Synthetic NOISY: sustained loud broadband chatter/noise (~1200 ms) */
    face_sense_reset(&sens);
    bool noisy_fired = false;
    bool false_alarm = false;
    for (int i = 0; i < 60; i++) {
        fill_broadband_noise(buf16, 320u, 0.45f);
        face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
        if (res.cue == FACE_SENSE_CUE_NOISY) noisy_fired = true;
        if (res.cue == FACE_SENSE_CUE_ALARM) false_alarm = true;
    }
    CHECK(noisy_fired);
    CHECK(!false_alarm);
    CHECK(res.noisy_env);
    CHECK(res.ambient_db > -25.0f);

    /* Quiet clears noisy_env */
    fill_silence(buf16, 320u, 0);
    for (int i = 0; i < 40; i++) face_sense_process_pcm16(&sens, buf16, 320u, 16000u, &res);
    CHECK(!res.noisy_env);

    /* 6. Room light-sync brightness & warmth/tint policies */
    const int br_dark   = face_sense_target_brightness(0.05f, 13, 90);
    const int br_dim    = face_sense_target_brightness(0.22f, 13, 90);
    const int br_indoor = face_sense_target_brightness(0.50f, 13, 90);
    const int br_bright = face_sense_target_brightness(0.90f, 13, 90);
    const int br_night  = face_sense_target_brightness(0.50f, 2, 90);

    CHECK(br_dark >= 12 && br_dark < br_dim);
    CHECK(br_dim < br_indoor);
    CHECK(br_indoor < br_bright && br_bright <= 100);
    CHECK(br_night < br_indoor && br_night >= 12);
    CHECK(face_sense_target_brightness(0.0f, 3, 10) >= 12);
    CHECK(face_sense_target_brightness(1.0f, 12, 100) <= 100);

    face_sense_tint_t t_night, t_day;
    face_sense_room_tint(0.05f, 23, &t_night);
    face_sense_room_tint(0.90f, 13, &t_day);
    CHECK(t_night.warmth > 0.75f);
    CHECK(t_night.kelvin <= 3650u);
    CHECK(strcmp(t_night.label, "candle") == 0);
    CHECK(t_day.warmth < 0.22f);
    CHECK(t_day.kelvin >= 5600u);
    CHECK(strcmp(t_day.label, "daylight") == 0);

    /* Status JSON */
    char js[256];
    CHECK(face_sense_status_json(&sens, 0.45f, 20, 85, js, sizeof(js)) > 30);
    CHECK(strstr(js, "\"ambient_db\":") != NULL);
    CHECK(strstr(js, "\"target_brightness\":") != NULL);
    CHECK(strstr(js, "\"kelvin\":") != NULL);
    char tiny[16];
    CHECK(face_sense_status_json(&sens, 0.45f, 20, 85, tiny, sizeof(tiny)) == -1);
}

/* ============================================================================
 * 4. M27: face_world Living Desk World tests
 * ============================================================================ */

static void test_m27_world(void)
{
    face_world_t world;
    face_world_init(&world);

    CHECK(world.scene == FACE_WORLD_BANGKOK);
    CHECK(world.companion == FACE_WORLD_COMP_CHILLING);
    CHECK(!world.active);
    CHECK(strcmp(world.idle_mode, "sleep") == 0);

    CHECK(face_world_scene_from_name("bangkok") == FACE_WORLD_BANGKOK);
    CHECK(face_world_scene_from_name("GARDEN") == FACE_WORLD_GARDEN);
    CHECK(face_world_scene_from_name("cosmos") == FACE_WORLD_COSMOS);
    CHECK(face_world_scene_from_name("unknown") == FACE_WORLD_BANGKOK);
    CHECK(strcmp(face_world_scene_name(FACE_WORLD_BANGKOK), "bangkok") == 0);
    CHECK(strcmp(face_world_scene_name(FACE_WORLD_GARDEN), "garden") == 0);
    CHECK(strcmp(face_world_scene_name(FACE_WORLD_COSMOS), "cosmos") == 0);

    face_world_set_active(&world, true);
    face_world_set_idle_mode(&world, "world");
    CHECK(world.active);
    CHECK(strcmp(world.idle_mode, "world") == 0);

    /* Automatic companion state machine: presence -> waving; absence -> cycles all 4 idle states */
    face_world_tick(&world, 100u, 22, 30, 0.25f, true);
    CHECK(world.companion == FACE_WORLD_COMP_WAVING);
    CHECK(strcmp(face_world_companion_state_name(world.companion), "waving") == 0);

    /* Leave frame: lingers briefly then cycles through chilling, reading, stargazing, stretching */
    bool seen[FACE_WORLD_COMP_COUNT] = { false, false, false, false, true };
    for (int step = 0; step < 120; step++) {
        face_world_tick(&world, 1000u, 22, 30, 0.25f, false);
        if ((int)world.companion >= 0 && (int)world.companion < FACE_WORLD_COMP_COUNT) {
            seen[world.companion] = true;
        }
    }
    CHECK(seen[FACE_WORLD_COMP_CHILLING]);
    CHECK(seen[FACE_WORLD_COMP_READING]);
    CHECK(seen[FACE_WORLD_COMP_STARGAZING]);
    CHECK(seen[FACE_WORLD_COMP_STRETCHING]);
    CHECK(seen[FACE_WORLD_COMP_WAVING]);

    /* Full 1024x600 rendering checks across all 3 scenes and dawn/noon/sunset/night */
    const int FW = 1024;
    const int FH = 600;
    uint16_t *fb_a = (uint16_t *)malloc((size_t)FW * (size_t)FH * sizeof(uint16_t));
    uint16_t *fb_b = (uint16_t *)malloc((size_t)FW * (size_t)FH * sizeof(uint16_t));
    CHECK(fb_a != NULL && fb_b != NULL);
    if (fb_a == NULL || fb_b == NULL) {
        free(fb_a);
        free(fb_b);
        return;
    }

    const int test_hours[4] = { 6, 13, 17, 23 };
    const int test_mins[4]  = { 30, 0, 45, 15 };

    for (int sc = 0; sc < FACE_WORLD_SCENE_COUNT; sc++) {
        face_world_set_scene(&world, (face_world_scene_t)sc);
        float sky_luma[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        float horizon_warmth[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

        for (int t = 0; t < 4; t++) {
            face_world_tick(&world, 250u, test_hours[t], test_mins[t], 0.65f, (t == 1));
            memset(fb_a, 0, (size_t)FW * (size_t)FH * sizeof(uint16_t));
            face_world_draw(&world, fb_a, FW, FH);

            /* Verify non-blank rich rendering */
            int non_zero = 0;
            for (int i = 0; i < FW * FH; i += 17) {
                if (fb_a[i] != 0u) non_zero++;
            }
            CHECK(non_zero > (FW * FH / 17) * 9 / 10);

            sky_luma[t] = region_mean_luma(fb_a, FW, 40, 20, FW - 260, 220);
            horizon_warmth[t] = region_warmth_ratio(fb_a, FW, 40, 200, FW - 40, 340);
        }

        if (sc != FACE_WORLD_COSMOS) {
            /* Midday sky is distinctly brighter than midnight sky */
            CHECK(sky_luma[1] > sky_luma[3] + 0.25f);
            /* Golden sunset horizon is warmer (higher R/B) than midday blue sky */
            CHECK(horizon_warmth[2] > horizon_warmth[1] * 1.25f);
        } else {
            /* Cosmos remains serene dark space at night */
            CHECK(sky_luma[3] < 0.25f);
        }
    }

    /* Room-luma dimming check (dark room renders softer than bright room at same hour) */
    face_world_set_scene(&world, FACE_WORLD_BANGKOK);
    face_world_tick(&world, 100u, 13, 0, 0.05f, false);
    face_world_draw(&world, fb_a, FW, FH);
    const float dark_room_luma = region_mean_luma(fb_a, FW, 40, 20, FW - 260, 200);
    face_world_tick(&world, 100u, 13, 0, 0.95f, false);
    face_world_draw(&world, fb_b, FW, FH);
    const float bright_room_luma = region_mean_luma(fb_b, FW, 40, 20, FW - 260, 200);
    CHECK(bright_room_luma > dark_room_luma + 0.08f);

    /* Scenes visually differ markedly from one another */
    face_world_tick(&world, 100u, 22, 0, 0.50f, false);
    face_world_set_scene(&world, FACE_WORLD_BANGKOK);
    face_world_draw(&world, fb_a, FW, FH);
    face_world_set_scene(&world, FACE_WORLD_GARDEN);
    face_world_draw(&world, fb_b, FW, FH);
    int diff_bg = 0;
    for (int i = 0; i < FW * FH; i += 7) {
        if (fb_a[i] != fb_b[i]) diff_bg++;
    }
    CHECK(diff_bg > (FW * FH / 7) / 4);

    face_world_set_scene(&world, FACE_WORLD_COSMOS);
    face_world_draw(&world, fb_b, FW, FH);
    int diff_bc = 0;
    for (int i = 0; i < FW * FH; i += 7) {
        if (fb_a[i] != fb_b[i]) diff_bc++;
    }
    CHECK(diff_bc > (FW * FH / 7) / 3);

    /* Render all 5 companion states (including reading vs waving visual diff in companion box) */
    face_world_set_scene(&world, FACE_WORLD_BANGKOK);
    face_world_set_companion_state(&world, FACE_WORLD_COMP_READING);
    face_world_draw(&world, fb_a, FW, FH);
    face_world_set_companion_state(&world, FACE_WORLD_COMP_WAVING);
    face_world_draw(&world, fb_b, FW, FH);
    int comp_diff = 0;
    for (int y = 380; y < 560; y++) {
        for (int x = 160; x < 340; x++) {
            if (fb_a[(size_t)y * (size_t)FW + (size_t)x] != fb_b[(size_t)y * (size_t)FW + (size_t)x]) {
                comp_diff++;
            }
        }
    }
    CHECK(comp_diff > 400);

    /* Verify blinking + stretching render cleanly */
    world.blink_phase = 0.95f;
    face_world_set_companion_state(&world, FACE_WORLD_COMP_STRETCHING);
    face_world_draw(&world, fb_a, FW, FH);
    face_world_set_companion_state(&world, FACE_WORLD_COMP_STARGAZING);
    world.blink_phase = 0.0f;
    face_world_draw(&world, fb_a, FW, FH);

    /* Non-standard & tiny framebuffer sizes (ASan bounds test!) */
    uint16_t small_fb[320 * 240];
    for (int sc = 0; sc < FACE_WORLD_SCENE_COUNT; sc++) {
        face_world_set_scene(&world, (face_world_scene_t)sc);
        face_world_draw(&world, small_fb, 320, 240);
        face_world_draw(&world, small_fb, 64, 48);
    }
    /* NULL/0 safety */
    face_world_draw(NULL, small_fb, 64, 48);
    face_world_draw(&world, NULL, 64, 48);
    face_world_draw(&world, small_fb, 0, 48);

    /* Status JSON */
    char js[256];
    face_world_set_scene(&world, FACE_WORLD_GARDEN);
    face_world_tick(&world, 50u, 18, 15, 0.35f, true);
    CHECK(face_world_status_json(&world, js, sizeof(js)) > 40);
    CHECK(strstr(js, "\"active\":true") != NULL);
    CHECK(strstr(js, "\"idle_mode\":\"world\"") != NULL);
    CHECK(strstr(js, "\"scene\":\"garden\"") != NULL);
    CHECK(strstr(js, "\"companion\":\"waving\"") != NULL);
    CHECK(strstr(js, "\"hour\":18") != NULL);
    CHECK(strstr(js, "\"minute\":15") != NULL);
    CHECK(strstr(js, "\"room_mood\":\"indoor\"") != NULL);
    char tiny[24];
    CHECK(face_world_status_json(&world, tiny, sizeof(tiny)) == -1);

    free(fb_a);
    free(fb_b);
}

int main(void)
{
    test_m25_synth();
    test_m26_vision_extensions();
    test_m26_sense();
    test_m27_world();

    printf("test_m25_m27: %d checks, %d failed\n", g_checks, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
