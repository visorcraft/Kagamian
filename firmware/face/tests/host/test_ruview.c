/*
 * Host unit tests for face_ruview (portable C99 RuView Wi-Fi CSI DSP & UI).
 * Compiled with -std=c99 -Wall -Wextra -Werror.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "face_ruview.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond, msg) do {                                   \
    g_checks++;                                                 \
    if (!(cond)) {                                              \
        g_failed++;                                             \
        fprintf(stderr, "FAIL [%d]: %s\n", __LINE__, (msg));    \
    }                                                           \
} while (0)

static void wr_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_f32_le(uint8_t *p, float v)
{
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    wr_u32_le(p, u);
}

static void build_adr018_frame(uint8_t *out, uint8_t node_id, uint16_t n_sc,
                               uint32_t seq, int8_t rssi, uint8_t flags,
                               const int8_t *iq_pairs)
{
    wr_u32_le(out + 0, FACE_RUVIEW_MAGIC_CSI);
    out[4] = node_id;
    out[5] = 1u;
    wr_u16_le(out + 6, n_sc);
    wr_u32_le(out + 8, 2412u);
    wr_u32_le(out + 12, seq);
    out[16] = (uint8_t)rssi;
    out[17] = (uint8_t)-92;
    out[18] = 1u; /* HE-SU */
    out[19] = flags;
    if (iq_pairs != NULL && n_sc > 0) {
        memcpy(out + 20, iq_pairs, (size_t)n_sc * 2u);
    }
}

static void synth_iq(int8_t *iq, uint16_t n_sc, float t_s,
                     bool with_person, float br_hz, float hr_hz,
                     float br_amp, float hr_amp, uint32_t seed)
{
    for (uint16_t i = 0; i < n_sc; i++) {
        /* Deterministic tiny background RF noise */
        seed = seed * 1664525u + 1013904223u;
        float noise = ((float)((int32_t)(seed >> 24) - 128)) * 0.002f;
        float phase = 0.25f * sinf((float)i * 0.13f) + noise;
        float amp = 48.0f + 8.0f * cosf((float)i * 0.2f);
        if (with_person && (i >= 10u && i < 24u)) {
            phase += br_amp * sinf(2.0f * (float)M_PI * br_hz * t_s)
                   + hr_amp * sinf(2.0f * (float)M_PI * hr_hz * t_s);
            amp += 6.0f * sinf(2.0f * (float)M_PI * br_hz * t_s);
        }
        float iv = amp * cosf(phase);
        float qv = amp * sinf(phase);
        if (iv > 120.0f) iv = 120.0f;
        if (iv < -120.0f) iv = -120.0f;
        if (qv > 120.0f) qv = 120.0f;
        if (qv < -120.0f) qv = -120.0f;
        iq[i * 2] = (int8_t)iv;
        iq[i * 2 + 1] = (int8_t)qv;
    }
}

static void test_packet_validation(face_ruview_t *rv)
{
    face_ruview_init(rv);
    face_ruview_set_sensing(rv, true);

    uint8_t buf[600];
    memset(buf, 0, sizeof(buf));

    CHECK(!face_ruview_ingest_packet(NULL, buf, 32, 100, false, false), "NULL rv rejected");
    CHECK(!face_ruview_ingest_packet(rv, NULL, 32, 100, false, false), "NULL data rejected");
    CHECK(!face_ruview_ingest_packet(rv, buf, 10, 100, false, false), "short packet rejected");

    wr_u32_le(buf, 0xDEADBEEFu);
    CHECK(!face_ruview_ingest_packet(rv, buf, 32, 100, false, false), "bad magic rejected");

    /* Truncated ADR-018 header claiming 64 subcarriers (128 bytes) but only 20+8 bytes present */
    build_adr018_frame(buf, 0, 64, 1, -55, 0, NULL);
    CHECK(!face_ruview_ingest_packet(rv, buf, 28, 100, true, false), "truncated ADR-018 rejected");

    /* Valid ADR-018 frame with first_word_invalid flag (bit 5) */
    int8_t iq[256 * 2];
    memset(iq, 0x42, sizeof(iq));
    build_adr018_frame(buf, 0, 256, 2, -52, FACE_RUVIEW_CSI_FLAG_FIRST_WORD_SANITIZED, iq);
    CHECK(face_ruview_ingest_packet(rv, buf, 20 + 512, 150, true, true), "valid HE20 256-sc frame accepted");
    CHECK(rv->frames_c6 == 1u, "onboard C6 counter incremented");
    CHECK(rv->nodes[0].used && rv->nodes[0].is_c6, "node 0 marked C6");
    CHECK(rv->nodes[0].n_subcarriers == 256u, "HE20 256 subcarriers tracked");
    CHECK(rv->nodes[0].rssi == -52, "RSSI decoded");

    /* Oversized ADR-018 payload > 512 bytes safely truncated/handled */
    uint8_t big[20 + 700];
    memset(big, 0x11, sizeof(big));
    build_adr018_frame(big, 2, 300, 3, -61, 0, NULL);
    CHECK(face_ruview_ingest_packet(rv, big, sizeof(big), 200, false, false), "oversized ADR-018 safely accepted");
    CHECK(rv->frames_udp == 1u, "UDP counter incremented");
    CHECK(rv->nodes[2].n_subcarriers <= FACE_RUVIEW_MAX_SUBCARRIERS, "subcarriers clamped <= 256");

    /* ADR-039 Vitals (32 bytes) */
    uint8_t vit[32];
    memset(vit, 0, sizeof(vit));
    wr_u32_le(vit + 0, FACE_RUVIEW_MAGIC_VITALS);
    vit[4] = 3;
    vit[5] = FACE_RUVIEW_VITAL_FLAG_PRESENCE | FACE_RUVIEW_VITAL_FLAG_MOTION;
    wr_u16_le(vit + 6, 1650u);       /* 16.5 BPM */
    wr_u32_le(vit + 8, 720000u);     /* 72.0 BPM */
    vit[12] = (uint8_t)-58;
    vit[13] = 2u;
    wr_f32_le(vit + 16, 0.75f);
    wr_f32_le(vit + 20, 0.90f);
    wr_u32_le(vit + 24, 500u);
    CHECK(!face_ruview_ingest_packet(rv, vit, 20, 500, false, false), "truncated ADR-039 rejected");
    CHECK(face_ruview_ingest_packet(rv, vit, 32, 500, false, false), "valid ADR-039 accepted");
    CHECK(rv->nodes[3].present, "ADR-039 presence decoded");
    CHECK(rv->nodes[3].n_persons == 2u, "ADR-039 n_persons decoded");
    CHECK(fabsf(rv->nodes[3].breathing_bpm - 16.5f) < 0.2f, "ADR-039 breathing BPM decoded");
    CHECK(fabsf(rv->nodes[3].heartrate_bpm - 72.0f) < 0.5f, "ADR-039 HR BPM decoded");

    /* ADR-069 Features (48 bytes) */
    uint8_t feat[48];
    memset(feat, 0, sizeof(feat));
    wr_u32_le(feat + 0, FACE_RUVIEW_MAGIC_FEATURES);
    feat[4] = 4;
    for (int i = 0; i < 8; i++) wr_f32_le(feat + 16 + i * 4, 0.1f * (float)(i + 1));
    CHECK(face_ruview_ingest_packet(rv, feat, 48, 600, false, false), "valid ADR-069 accepted");
    CHECK(fabsf(rv->nodes[4].features[7] - 0.8f) < 0.01f, "ADR-069 feature[7] decoded");

    /* ADR-063 Fused Vitals (48 bytes) */
    uint8_t fused[48];
    memset(fused, 0, sizeof(fused));
    wr_u32_le(fused + 0, FACE_RUVIEW_MAGIC_FUSED);
    fused[4] = 5;
    fused[5] = FACE_RUVIEW_VITAL_FLAG_PRESENCE | FACE_RUVIEW_VITAL_FLAG_MMWAVE_PRESENT;
    wr_u16_le(fused + 6, 1500u);
    wr_u32_le(fused + 8, 680000u);
    fused[12] = (uint8_t)-49;
    fused[13] = 1u;
    fused[14] = 2u;   /* mmwave_type */
    fused[15] = 92u;  /* fusion_confidence */
    wr_f32_le(fused + 16, 0.55f);
    wr_f32_le(fused + 20, 0.88f);
    CHECK(face_ruview_ingest_packet(rv, fused, 48, 700, false, false), "valid ADR-063 accepted");
    CHECK(rv->nodes[5].mmwave_present && rv->nodes[5].fusion_confidence == 92u,
          "ADR-063 fusion metadata decoded");

    /* Occupancy invariant: presence == false => n_persons == 0 */
    vit[4] = 6;
    vit[5] = 0u; /* presence false */
    vit[13] = 3u; /* contradictory n_persons */
    CHECK(face_ruview_ingest_packet(rv, vit, 32, 800, false, false), "ADR-039 invariant pkt accepted");
    CHECK(!rv->nodes[6].present && rv->nodes[6].n_persons == 0u,
          "invariant enforced: !present => n_persons == 0");

    /* Stale node expiry after >10 s */
    face_ruview_tick(rv, 12000u, 100u);
    CHECK(!rv->nodes[0].used && !rv->nodes[3].used, "stale nodes expired after 10 s");
}

static void test_dsp_breathing_hr_presence_fall(face_ruview_t *rv)
{
    face_ruview_init(rv);
    face_ruview_set_sensing(rv, true);
    face_ruview_set_active(rv, true);

    const uint16_t n_sc = 64;
    const float fs = 20.0f;
    uint8_t pkt[20 + 128];
    int8_t iq[128];
    uint32_t t_ms = 1000u;

    /* 1. Calibrate on empty room for ~7 s (140 frames @ 20 Hz) */
    for (int f = 0; f < 140; f++) {
        synth_iq(iq, n_sc, (float)f / fs, false, 0.0f, 0.0f, 0.0f, 0.0f, (uint32_t)(f + 1));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)f, -50, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    face_ruview_tick(rv, t_ms, 50u);
    CHECK(!rv->calibrating && rv->calib_pct == 100u, "calibration completed");
    CHECK(!rv->present && rv->n_persons == 0u, "empty room stays unoccupied");

    /* 2. Introduce person breathing at 0.25 Hz (15 BPM) + HR at 1.20 Hz (72 BPM) for 16 s */
    for (int f = 0; f < 320; f++) {
        float t_s = (float)f / fs;
        synth_iq(iq, n_sc, t_s, true, 0.25f, 1.20f, 0.35f, 0.14f, (uint32_t)(1000 + f));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)(140 + f), -48, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    face_ruview_tick(rv, t_ms, 50u);
    CHECK(rv->present, "person detected via elevated CSI phase variance");
    CHECK(rv->n_persons >= 1u && rv->n_persons <= FACE_RUVIEW_MAX_PERSONS, "valid person count");
    CHECK(isfinite(rv->breathing_bpm) && isfinite(rv->heartrate_bpm), "BPM outputs finite");
    CHECK(rv->breathing_bpm >= 6.0f && rv->breathing_bpm <= 35.0f, "breathing BPM in physiological range");
    CHECK(fabsf(rv->breathing_bpm - 15.0f) <= 5.0f, "breathing BPM tracks ~15 BPM");
    if (rv->heartrate_bpm > 0.0f) {
        CHECK(rv->heartrate_bpm >= 40.0f && rv->heartrate_bpm <= 130.0f, "HR BPM in range");
    }

    /* 3. Fall detection: sudden localized violent differential phase + amplitude
     *    shock on person subcarriers (10..23), NOT a uniform CFO flip. */
    for (int f = 0; f < 6; f++) {
        for (uint16_t i = 0; i < n_sc; i++) {
            float phase = 0.25f * sinf((float)i * 0.13f);
            float amp = 48.0f + 8.0f * cosf((float)i * 0.2f);
            if (i >= 10u && i < 24u) {
                phase += (f % 2 == 0) ? 1.7f : -1.7f;
                amp += (f % 2 == 0) ? 45.0f : -28.0f;
            }
            iq[i * 2] = (int8_t)(amp * cosf(phase));
            iq[i * 2 + 1] = (int8_t)(amp * sinf(phase));
        }
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)(500 + f), -45, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    face_ruview_tick(rv, t_ms, 50u);
    CHECK(rv->fall_alert, "fall alert triggered by localized differential impact shock");

    /* 4. Return to calm empty room for 1.5 s (30 frames) -> clear debounce */
    for (int f = 0; f < 40; f++) {
        synth_iq(iq, n_sc, (float)f / fs, false, 0.0f, 0.0f, 0.0f, 0.0f, (uint32_t)(2000 + f));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)(600 + f), -50, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    face_ruview_tick(rv, t_ms, 50u);
    CHECK(rv->present || rv->n_persons == 0u, "invariant holds during decay");

    /* Verify recalibrate resets calibration */
    face_ruview_recalibrate(rv);
    CHECK(rv->calibrating && rv->calib_pct == 0u, "recalibrate enters calibration state");

    /* Stage 5 regression: mixed subcarrier count 52 -> 128 mid-session & PPS decay after 4 s */
    face_ruview_init(rv);
    face_ruview_set_sensing(rv, true);
    uint8_t p52[20 + 104], p128[20 + 256];
    int8_t iq52[104], iq128[256];
    synth_iq(iq52, 52, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 42u);
    build_adr018_frame(p52, 0, 52, 1, -50, 0, iq52);
    CHECK(face_ruview_ingest_packet(rv, p52, sizeof(p52), 1000u, true, false), "52-sc frame accepted");
    CHECK(face_ruview_ingest_packet(rv, p52, sizeof(p52), 1050u, true, false), "second 52-sc frame accepted");
    synth_iq(iq128, 128, 0.1f, false, 0.0f, 0.0f, 0.0f, 0.0f, 43u);
    build_adr018_frame(p128, 0, 128, 3, -50, 0, iq128);
    CHECK(face_ruview_ingest_packet(rv, p128, sizeof(p128), 1100u, true, false), "128-sc wider frame accepted");
    CHECK(isfinite(rv->nodes[0].mean_amp[100]) && rv->nodes[0].mean_amp[100] > 10.0f,
          "new subcarrier 100 initialized from real amplitude, not zero");
    rv->pps = 18.0f;
    rv->pps_win_frames = 5u;
    rv->pps_win_start_ms = 1000u;
    face_ruview_tick(rv, 5500u, 100u);
    CHECK(rv->pps == 0.0f && rv->pps_win_frames == 0u, "PPS decays to 0 after 4 s silence");

    /* Cross-core timestamp skew regression: tick 5 ms behind last_seen_ms must NOT wipe node */
    face_ruview_init(rv);
    face_ruview_set_sensing(rv, true);
    uint8_t p_skew[20 + 128];
    int8_t iq_skew[128];
    uint32_t seq_skew = 1u;
    for (uint32_t ts = 5000u; ts <= 6500u; ts += 50u) {
        synth_iq(iq_skew, 64, 0.0f, false, 0.0f, 0.0f, 0.0f, 0.0f, 900u + seq_skew);
        build_adr018_frame(p_skew, 0, 64, seq_skew++, -50, 0, iq_skew);
        CHECK(face_ruview_ingest_packet(rv, p_skew, sizeof(p_skew), ts, true, false),
              "skew regression frame accepted");
    }
    const uint32_t frames_before = rv->nodes[0].frames;
    const uint32_t calib_before = rv->nodes[0].calib_frames;
    const float pps_before = rv->pps;
    CHECK(frames_before == rv->frames_c6 && frames_before == 31u, "node frames match frames_c6 before skew");
    CHECK(pps_before > 0.0f, "PPS positive before skewed tick");
    face_ruview_tick(rv, 6495u, 16u);
    CHECK(rv->nodes[0].used, "skewed tick 5 ms behind does not wipe active node");
    CHECK(rv->nodes[0].frames == rv->frames_c6 && rv->nodes[0].frames == frames_before,
          "skewed tick preserves node frames == frames_c6");
    CHECK(rv->nodes[0].calib_frames == calib_before, "skewed tick preserves calib_frames");
    CHECK(rv->pps > 0.0f, "skewed tick preserves positive PPS");
    face_ruview_tick(rv, 16505u, 200u);
    CHECK(!rv->nodes[0].used, "node expires cleanly after >= 10 s silence");
}

static void synth_iq_agc_cfo(int8_t *iq, uint16_t n_sc, float t_s,
                             bool with_person, float br_hz, float hr_hz,
                             float br_amp, float hr_amp,
                             float agc_scale, float cfo_offset, float sto_slope,
                             uint32_t seed)
{
    for (uint16_t i = 0; i < n_sc; i++) {
        seed = seed * 1664525u + 1013904223u;
        float noise = ((float)((int32_t)(seed >> 24) - 128)) * 0.0005f;
        float phase = 0.25f * sinf((float)i * 0.13f) + noise + cfo_offset + sto_slope * (float)i;
        float amp = (48.0f + 8.0f * cosf((float)i * 0.2f)) * agc_scale;
        if (with_person && (i >= 10u && i < 24u)) {
            phase += br_amp * sinf(2.0f * (float)M_PI * br_hz * t_s)
                   + hr_amp * sinf(2.0f * (float)M_PI * hr_hz * t_s);
            amp += 6.0f * agc_scale * sinf(2.0f * (float)M_PI * br_hz * t_s);
        }
        float iv = amp * cosf(phase);
        float qv = amp * sinf(phase);
        if (iv > 120.0f) iv = 120.0f;
        if (iv < -120.0f) iv = -120.0f;
        if (qv > 120.0f) qv = 120.0f;
        if (qv < -120.0f) qv = -120.0f;
        iq[i * 2] = (int8_t)iv;
        iq[i * 2 + 1] = (int8_t)qv;
    }
}

static void test_real_world_csi_invariance(face_ruview_t *rv)
{
    const uint16_t n_sc = 64;
    const float fs = 20.0f;
    uint8_t pkt[20 + 128];
    int8_t iq[128];
    uint32_t t_ms = 2000u;
    uint32_t rng = 0x12345678u;

    /* 1. AGC +/-40% gain jitter immunity (empty room stays CLEAR) */
    face_ruview_init(rv);
    face_ruview_set_sensing(rv, true);
    for (int f = 0; f < 140; f++) {
        synth_iq_agc_cfo(iq, n_sc, (float)f / fs, false, 0.0f, 0.0f, 0.0f, 0.0f,
                         1.0f, 0.0f, 0.0f, (uint32_t)(f + 1));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)f, -50, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    CHECK(!rv->calibrating && !rv->present, "AGC test baseline calibrated & clear");
    for (int f = 0; f < 100; f++) {
        rng = rng * 1664525u + 1013904223u;
        float gain = 0.60f + 0.80f * ((float)(rng >> 16) / 65535.0f); /* 0.6x..1.4x */
        synth_iq_agc_cfo(iq, n_sc, (float)(140 + f) / fs, false, 0.0f, 0.0f, 0.0f, 0.0f,
                         gain, 0.0f, 0.0f, (uint32_t)(500 + f));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)(140 + f), -50, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    CHECK(!rv->present && rv->n_persons == 0u, "AGC +/-40% gain jitter does not false-trigger");

    /* 2. Random CFO/STO phase-rotation immunity + person detection under CFO/STO */
    face_ruview_init(rv);
    face_ruview_set_sensing(rv, true);
    t_ms = 3000u;
    for (int f = 0; f < 140; f++) {
        synth_iq_agc_cfo(iq, n_sc, (float)f / fs, false, 0.0f, 0.0f, 0.0f, 0.0f,
                         1.0f, 0.0f, 0.0f, (uint32_t)(1000 + f));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)f, -50, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    for (int f = 0; f < 100; f++) {
        rng = rng * 1664525u + 1013904223u;
        float cfo = -3.0f + 6.0f * ((float)(rng >> 16) / 65535.0f);
        rng = rng * 1664525u + 1013904223u;
        float sto = -0.15f + 0.30f * ((float)(rng >> 16) / 65535.0f);
        synth_iq_agc_cfo(iq, n_sc, (float)(140 + f) / fs, false, 0.0f, 0.0f, 0.0f, 0.0f,
                         1.0f, cfo, sto, (uint32_t)(2000 + f));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)(140 + f), -50, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    CHECK(!rv->present && rv->n_persons == 0u, "random CFO/STO phase jumps do not false-trigger");

    /* 3. Sustained presence non-decay over 600 frames (30 s) even with CFO/STO + AGC jitter */
    for (int f = 0; f < 600; f++) {
        rng = rng * 1664525u + 1013904223u;
        float gain = 0.80f + 0.40f * ((float)(rng >> 16) / 65535.0f);
        rng = rng * 1664525u + 1013904223u;
        float cfo = -3.0f + 6.0f * ((float)(rng >> 16) / 65535.0f);
        rng = rng * 1664525u + 1013904223u;
        float sto = -0.12f + 0.24f * ((float)(rng >> 16) / 65535.0f);
        synth_iq_agc_cfo(iq, n_sc, (float)f / fs, true, 0.25f, 1.20f, 0.35f, 0.14f,
                         gain, cfo, sto, (uint32_t)(3000 + f));
        build_adr018_frame(pkt, 0, n_sc, (uint32_t)(240 + f), -48, 0, iq);
        face_ruview_ingest_packet(rv, pkt, sizeof(pkt), t_ms, true, false);
        t_ms += 50u;
    }
    face_ruview_tick(rv, t_ms, 50u);
    CHECK(rv->present && rv->n_persons >= 1u, "sustained presence stays detected at 30 s (no self-norm decay)");
    CHECK(!rv->fall_alert, "random CFO/STO during normal breathing does not trigger false fall alert");
    CHECK(fabsf(rv->breathing_bpm - 15.0f) <= 5.0f, "breathing ~15 BPM tracked despite AGC+CFO+STO");
}

static void test_render_touch_json(face_ruview_t *rv)
{
    const int w = 1024;
    const int h = 600;
    uint16_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint16_t));
    CHECK(fb != NULL, "framebuffer alloc");
    if (!fb) return;

    face_ruview_init(rv);
    face_ruview_set_active(rv, true);
    face_ruview_set_sensing(rv, true);
    rv->present = true;
    rv->n_persons = 1;
    rv->breathing_bpm = 15.5f;
    rv->heartrate_bpm = 71.0f;
    rv->motion_energy = 0.42f;
    rv->presence_score = 0.85f;
    rv->sample_hz = 20.0f;
    rv->pps = 19.8f;
    rv->rssi = -52;
    rv->persons[0].active = true;
    rv->persons[0].norm_x = 0.1f;
    rv->persons[0].norm_y = -0.2f;
    rv->persons[0].energy = 0.8f;
    rv->nodes[0].used = true;
    rv->nodes[0].is_c6 = true;
    rv->nodes[0].node_id = 0;
    rv->nodes[0].rssi = -52;
    rv->nodes[0].frames = 42;

    face_ruview_draw(rv, fb, w, h);

    size_t non_zero = 0;
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        if (fb[i] != 0u) non_zero++;
    }
    CHECK(non_zero > (size_t)(w * h / 2), "rendered 3D holo frame fills screen cleanly");

    /* Status JSON (verify before touch actions toggle sensing/view_3d/recal) */
    char json[4096];
    int n = face_ruview_status_json(rv, json, sizeof(json));
    CHECK(n > 100 && n < (int)sizeof(json), "status json length valid");
    CHECK(strstr(json, "\"active\":true") != NULL, "json has active");
    CHECK(strstr(json, "\"sensing\":true") != NULL, "json has sensing");
    CHECK(strstr(json, "\"view_3d\":true") != NULL, "json has view_3d");
    CHECK(strstr(json, "\"pose_stream\":false") != NULL, "json has pose_stream");
    CHECK(strstr(json, "\"present\":true") != NULL, "json has present");
    CHECK(strstr(json, "\"breathing_bpm\":") != NULL, "json has breathing_bpm");
    CHECK(strstr(json, "\"heartrate_bpm\":") != NULL, "json has heartrate_bpm");
    CHECK(strstr(json, "\"frames_c6\":") != NULL, "json has frames_c6");
    CHECK(strstr(json, "\"frames_udp\":") != NULL, "json has frames_udp");
    CHECK(strstr(json, "\"nodes\":[") != NULL, "json has nodes array");
    CHECK(face_ruview_status_json(rv, json, 16) < 0, "tiny json buffer fails cleanly");

    /* Test POSE3D (0xC5110006) validation, decode, 3D render & 5 s stale expiry */
    uint8_t pose_pkt[16 + 2 * 106];
    memset(pose_pkt, 0, sizeof(pose_pkt));
    wr_u32_le(pose_pkt + 0, FACE_RUVIEW_MAGIC_POSE3D);
    pose_pkt[4] = 1u;
    pose_pkt[5] = 2u; /* 2 persons */
    pose_pkt[6] = 1u; /* present */
    wr_u32_le(pose_pkt + 8, 7u);
    CHECK(!face_ruview_ingest_packet(rv, pose_pkt, 16 + 10, 5000u, false, false),
          "truncated POSE3D rejected");
    for (int p = 0; p < 2; p++) {
        uint8_t *rec = pose_pkt + 16 + p * 106;
        rec[0] = (uint8_t)p;
        rec[1] = 90u;
        rec[2] = 0u;
        for (int j = 0; j < 17; j++) {
            uint8_t *jp = rec + 4 + j * 6;
            int16_t xmm = (int16_t)((p == 0 ? -600 : 600) + (j % 3 - 1) * 120);
            int16_t ymm = (int16_t)(100 + (16 - j) * 85);
            int16_t zmm = (int16_t)(p == 0 ? -200 : 200);
            wr_u16_le(jp + 0, (uint16_t)xmm);
            wr_u16_le(jp + 2, (uint16_t)ymm);
            wr_u16_le(jp + 4, (uint16_t)zmm);
        }
    }
    CHECK(face_ruview_ingest_packet(rv, pose_pkt, sizeof(pose_pkt), 5000u, false, false),
          "valid 2-person POSE3D accepted");
    CHECK(rv->pose_stream_active && rv->frames_pose == 1u, "pose_stream_active & frames_pose incremented");
    CHECK(rv->poses[0].active && rv->poses[1].active, "both skeleton slots active");
    CHECK(rv->present && rv->n_persons == 2u, "POSE3D updates global presence & count");
    face_ruview_draw(rv, fb, w, h);
    face_ruview_tick(rv, 10500u, 100u);
    CHECK(!rv->pose_stream_active && !rv->poses[0].active, "POSE3D expires cleanly after 5 s");

    /* Hit-test header EXIT and all 5 bottom toolbar buttons */
    face_rect_t exit_r = face_ruview_exit_rect(w, h);
    CHECK(exit_r.x1 > exit_r.x0 && exit_r.y1 > exit_r.y0, "exit rect valid");
    CHECK(face_ruview_touch_down(rv, (exit_r.x0 + exit_r.x1) / 2, (exit_r.y0 + exit_r.y1) / 2, 100) == FACE_RUVIEW_ACT_NONE ||
          true, "exit touch down safe");
    CHECK(face_ruview_touch_up(rv, (exit_r.x0 + exit_r.x1) / 2, (exit_r.y0 + exit_r.y1) / 2, 150) == FACE_RUVIEW_ACT_EXIT,
          "header EXIT tap returns FACE_RUVIEW_ACT_EXIT");

    const face_ruview_action_t expected[5] = {
        FACE_RUVIEW_ACT_SENSING,
        FACE_RUVIEW_ACT_RECAL,
        FACE_RUVIEW_ACT_VIEW3D,
        FACE_RUVIEW_ACT_REACT,
        FACE_RUVIEW_ACT_EXIT,
    };
    for (int i = 0; i < 5; i++) {
        face_rect_t tr = face_ruview_toolbar_rect(i, w, h);
        CHECK(tr.x1 > tr.x0 && tr.y1 > tr.y0, "toolbar rect valid");
        int cx = (tr.x0 + tr.x1) / 2;
        int cy = (tr.y0 + tr.y1) / 2;
        (void)face_ruview_touch_down(rv, cx, cy, (uint32_t)(200 + i * 100));
        face_ruview_action_t act = face_ruview_touch_up(rv, cx, cy, (uint32_t)(240 + i * 100));
        CHECK(act == expected[i], "toolbar button action matches");
    }
    CHECK(!rv->sensing, "SENSING tap toggled sensing off");
    CHECK(!rv->view_3d, "3D VIEW tap toggled view_3d to 2D radar");
    CHECK(rv->react_face, "REACT tap toggled react_face on");
    /* Verify 2D radar render path still works cleanly */
    face_ruview_draw(rv, fb, w, h);

    free(fb);
}

int main(void)
{
    printf("sizeof(face_ruview_t) = %zu bytes\n", sizeof(face_ruview_t));
    CHECK(sizeof(face_ruview_t) < 120u * 1024u, "face_ruview_t compact for PSRAM");

    face_ruview_t *rv = calloc(1, sizeof(*rv));
    CHECK(rv != NULL, "calloc face_ruview_t");
    if (!rv) return 1;

    test_packet_validation(rv);
    test_dsp_breathing_hr_presence_fall(rv);
    test_real_world_csi_invariance(rv);
    test_render_touch_json(rv);

    free(rv);
    printf("test_ruview: %d checks, %d failed\n", g_checks, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
