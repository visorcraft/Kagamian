/*
 * test_bench.c — Exhaustive offline & mock-server regression test suite for
 * tools/c/face_bench.c (real repo baselines, all 10 Round-2 Codex hardenings,
 * scrub_secrets(), mock HTTP 500 capture/restore, silent voice safety gate,
 * mock suite execution, NLMS AEC ERLE, atomic saves, and real face-bench CLI).
 *
 * Compiles cleanly with 0 warnings under:
 *   cc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -Wshadow \
 *      -Itools/c tools/c/test_bench.c tools/c/kag_*.c -lpthread -lm -lcurl -ljpeg
 * AND 0 leaks/errors under ASan + UBSan + LSan.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#define FACE_BENCH_NO_MAIN
#include "face_bench.c"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, fmt, ...) do {                                              \
    if (cond) {                                                                 \
        g_passed++;                                                             \
    } else {                                                                    \
        g_failed++;                                                             \
        fprintf(stderr, "FAIL [%s:%d] " fmt "\n", __FILE__, __LINE__,           \
                ##__VA_ARGS__);                                                 \
    }                                                                           \
} while (0)

#define CHECK_EQ_INT(a, b, msg) do {                                            \
    long long _va = (long long)(a), _vb = (long long)(b);                       \
    CHECK(_va == _vb, "%s (got %lld, expected %lld)", msg, _va, _vb);           \
} while (0)

#define CHECK_STREQ(a, b, msg) do {                                             \
    const char *_sa = (a), *_sb = (b);                                          \
    CHECK(_sa && _sb && strcmp(_sa, _sb) == 0,                                  \
          "%s (got '%s', expected '%s')", msg, _sa ? _sa : "(null)",             \
          _sb ? _sb : "(null)");                                                \
} while (0)

static bool find_repo_file(const char *rel, char *out, size_t cap) {
    struct stat st;
    if (stat(rel, &st) == 0 && S_ISREG(st.st_mode)) {
        snprintf(out, cap, "%s", rel);
        return true;
    }
    char up[PATH_MAX];
    int n = snprintf(up, sizeof(up), "../%s", rel);
    if (n > 0 && (size_t)n < sizeof(up) && stat(up, &st) == 0 && S_ISREG(st.st_mode)) {
        snprintf(out, cap, "%s", up);
        return true;
    }
    return false;
}

static kag_json_t *load_repo_json(const char *rel) {
    char path[PATH_MAX];
    if (!find_repo_file(rel, path, sizeof(path))) {
        fprintf(stderr, "cannot locate repo file: %s\n", rel);
        return NULL;
    }
    char errbuf[256] = { 0 };
    kag_json_t *j = bench_load_json_file(path, errbuf, sizeof(errbuf));
    if (!j) {
        fprintf(stderr, "failed loading %s: %s\n", path, errbuf);
    }
    return j;
}

static const bench_cmp_row_t *find_cmp_row(const bench_cmp_result_t *cmp, const char *metric) {
    for (size_t i = 0; i < cmp->count; i++) {
        if (strcmp(cmp->rows[i].metric, metric) == 0) return &cmp->rows[i];
    }
    return NULL;
}

/* ============================================================================
 * 1. Real Repository Baseline Comparisons (exact Python parity)
 * ============================================================================ */

static void test_real_baselines(void) {
    printf("[test] real repository baselines (baseline.json, baseline-m18.json, m28-verification.json)...\n");

    kag_json_t *b_m22 = load_repo_json("benchmarks/baseline.json");
    kag_json_t *b_m18 = load_repo_json("benchmarks/baseline-m18.json");
    kag_json_t *b_m28 = load_repo_json("benchmarks/m28-verification.json");
    CHECK(b_m22 != NULL, "loaded benchmarks/baseline.json");
    CHECK(b_m18 != NULL, "loaded benchmarks/baseline-m18.json");
    CHECK(b_m28 != NULL, "loaded benchmarks/m28-verification.json");
    if (!b_m22 || !b_m18 || !b_m28) {
        kag_json_free(b_m22); kag_json_free(b_m18); kag_json_free(b_m28);
        return;
    }

    /* 1a. baseline.json vs baseline-m18.json: PASS=66, WARN=1, FAIL=0, NEW=4, SKIP=0, rows=71 */
    {
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m18, b_m22, NULL, false, &cmp);
        CHECK(cmp.summary.passed, "baseline vs baseline-m18 passed");
        CHECK_EQ_INT(cmp.count, 71, "baseline vs baseline-m18 row count");
        CHECK_EQ_INT(cmp.summary.pass_cnt, 66, "baseline vs baseline-m18 PASS count");
        CHECK_EQ_INT(cmp.summary.warn_cnt, 1, "baseline vs baseline-m18 WARN count");
        CHECK_EQ_INT(cmp.summary.fail_cnt, 0, "baseline vs baseline-m18 FAIL count");
        CHECK_EQ_INT(cmp.summary.new_cnt, 4, "baseline vs baseline-m18 NEW count");
        CHECK_EQ_INT(cmp.summary.skip_cnt, 0, "baseline vs baseline-m18 SKIP count");

        const bench_cmp_row_t *r_fp = find_cmp_row(&cmp, "render.face_prompt.fps");
        const bench_cmp_row_t *r_fw = find_cmp_row(&cmp, "render.face_widget.fps");
        const bench_cmp_row_t *r_mp = find_cmp_row(&cmp, "media.pip.upload_ms");
        const bench_cmp_row_t *r_ds = find_cmp_row(&cmp, "display");
        const bench_cmp_row_t *r_pt = find_cmp_row(&cmp, "voice.ptt_stop_ms");
        CHECK(r_fp && strcmp(r_fp->status, "NEW") == 0, "render.face_prompt.fps is NEW vs M18");
        CHECK(r_fw && strcmp(r_fw->status, "NEW") == 0, "render.face_widget.fps is NEW vs M18");
        CHECK(r_mp && strcmp(r_mp->status, "NEW") == 0, "media.pip.upload_ms is NEW vs M18");
        CHECK(r_ds && strcmp(r_ds->status, "NEW") == 0, "display suite is NEW vs M18");
        CHECK(r_pt && strcmp(r_pt->status, "WARN") == 0, "voice.ptt_stop_ms is WARN vs M18");

        char *tbl = bench_format_compare_table(&cmp);
        CHECK(tbl && strstr(tbl, "COMPARE RESULT: PASS (PASS=66, WARN=1, FAIL=0, NEW=4, SKIP=0)") != NULL,
              "compare table matches exact Python summary line");
        free(tbl);

        char *md = bench_render_markdown_report(b_m22, &cmp);
        CHECK(md != NULL, "markdown report generated");
        CHECK(md && strstr(md, "# Kagamian Hardware Benchmark Report") != NULL, "markdown title");
        CHECK(md && strstr(md, "## Global Memory Accounting") != NULL, "markdown memory section");
        CHECK(md && strstr(md, "## Suite: `display`") != NULL, "markdown display section");
        CHECK(md && strstr(md, "## Regression Comparison") != NULL, "markdown comparison table");
        free(md);
        bench_cmp_free(&cmp);
    }

    /* 1b. baseline.json vs itself: PASS=74, WARN=0, FAIL=0, NEW=0, SKIP=0 */
    {
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, b_m22, NULL, false, &cmp);
        CHECK(cmp.summary.passed, "baseline vs self passed");
        CHECK_EQ_INT(cmp.count, 74, "baseline vs self row count");
        CHECK_EQ_INT(cmp.summary.pass_cnt, 74, "baseline vs self PASS=74");
        CHECK_EQ_INT(cmp.summary.warn_cnt, 0, "baseline vs self WARN=0");
        CHECK_EQ_INT(cmp.summary.fail_cnt, 0, "baseline vs self FAIL=0");
        CHECK_EQ_INT(cmp.summary.new_cnt, 0, "baseline vs self NEW=0");
        CHECK_EQ_INT(cmp.summary.skip_cnt, 0, "baseline vs self SKIP=0");
        bench_cmp_free(&cmp);
    }

    /* 1c. m28-verification.json vs baseline.json: PASS=62, WARN=9, FAIL=3, NEW=0 */
    {
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, b_m28, NULL, false, &cmp);
        CHECK(!cmp.summary.passed, "m28 vs baseline detects 3 agent Wi-Fi FAILs");
        CHECK_EQ_INT(cmp.count, 74, "m28 vs baseline row count");
        CHECK_EQ_INT(cmp.summary.pass_cnt, 62, "m28 vs baseline PASS=62");
        CHECK_EQ_INT(cmp.summary.warn_cnt, 9, "m28 vs baseline WARN=9");
        CHECK_EQ_INT(cmp.summary.fail_cnt, 3, "m28 vs baseline FAIL=3");
        CHECK_EQ_INT(cmp.summary.new_cnt, 0, "m28 vs baseline NEW=0");

        const bench_cmp_row_t *r_a1 = find_cmp_row(&cmp, "agent.activity.p50");
        const bench_cmp_row_t *r_a2 = find_cmp_row(&cmp, "agent.perform.p50");
        const bench_cmp_row_t *r_a3 = find_cmp_row(&cmp, "agent.get_agent.p50");
        CHECK(r_a1 && strcmp(r_a1->status, "FAIL") == 0, "m28 agent.activity.p50 FAIL");
        CHECK(r_a2 && strcmp(r_a2->status, "FAIL") == 0, "m28 agent.perform.p50 FAIL");
        CHECK(r_a3 && strcmp(r_a3->status, "FAIL") == 0, "m28 agent.get_agent.p50 FAIL");
        bench_cmp_free(&cmp);
    }

    /* 1d. m28-verification.json vs baseline-m18.json: PASS=62, WARN=3, FAIL=2, NEW=4 */
    {
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m18, b_m28, NULL, false, &cmp);
        CHECK(!cmp.summary.passed, "m28 vs m18 detects 2 FAILs");
        CHECK_EQ_INT(cmp.count, 71, "m28 vs m18 row count");
        CHECK_EQ_INT(cmp.summary.pass_cnt, 62, "m28 vs m18 PASS=62");
        CHECK_EQ_INT(cmp.summary.warn_cnt, 3, "m28 vs m18 WARN=3");
        CHECK_EQ_INT(cmp.summary.fail_cnt, 2, "m28 vs m18 FAIL=2");
        CHECK_EQ_INT(cmp.summary.new_cnt, 4, "m28 vs m18 NEW=4");
        bench_cmp_free(&cmp);
    }

    /* 1e. m28-verification.json vs baseline.json (--strict-net): PASS=61, WARN=2, FAIL=11 */
    {
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, b_m28, NULL, true, &cmp);
        CHECK(!cmp.summary.passed, "m28 vs baseline strict-net fails");
        CHECK_EQ_INT(cmp.count, 74, "m28 vs baseline strict-net row count");
        CHECK_EQ_INT(cmp.summary.pass_cnt, 61, "m28 vs baseline strict-net PASS=61");
        CHECK_EQ_INT(cmp.summary.warn_cnt, 2, "m28 vs baseline strict-net WARN=2");
        CHECK_EQ_INT(cmp.summary.fail_cnt, 11, "m28 vs baseline strict-net FAIL=11");
        bench_cmp_free(&cmp);
    }

    kag_json_free(b_m22);
    kag_json_free(b_m18);
    kag_json_free(b_m28);
}

/* ============================================================================
 * 2. All Round-2 Codex Hardening Regression Tests (Cases 1..7 + Extras)
 * ============================================================================ */

static void test_round2_regressions(void) {
    printf("[test] Round-2 Codex regression gates (internal leak, NEW PSRAM leak, pack_swap, failed MD, display health)...\n");

    kag_json_t *b_m22 = load_repo_json("benchmarks/baseline.json");
    kag_json_t *b_m18 = load_repo_json("benchmarks/baseline-m18.json");
    if (!b_m22 || !b_m18) {
        kag_json_free(b_m22); kag_json_free(b_m18);
        return;
    }

    /* R2 Case 1: -500 KB internal RAM leak -> FAIL; -64 KB -> WARN; -10 KB -> PASS */
    {
        kag_json_t *cur = kag_json_clone(b_m22);
        kag_json_obj_set_int(kag_json_get(cur, "memory"), "total_internal_delta_kb", -500);
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        const bench_cmp_row_t *r = find_cmp_row(&cmp, "memory.total_internal_delta_kb");
        CHECK(!cmp.summary.passed, "R2-1: -500 KB internal RAM leak causes FAIL");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-1: memory.total_internal_delta_kb == FAIL");
        bench_cmp_free(&cmp);

        kag_json_obj_set_int(kag_json_get(cur, "memory"), "total_internal_delta_kb", -64);
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "memory.total_internal_delta_kb");
        CHECK(cmp.summary.passed, "R2-1: -64 KB internal RAM delta is WARN (not FAIL)");
        CHECK(r && strcmp(r->status, "WARN") == 0, "R2-1: memory.total_internal_delta_kb == WARN");
        bench_cmp_free(&cmp);

        kag_json_obj_set_int(kag_json_get(cur, "memory"), "total_internal_delta_kb", -10);
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "memory.total_internal_delta_kb");
        CHECK(cmp.summary.passed, "R2-1: -10 KB internal RAM delta is PASS");
        CHECK(r && strcmp(r->status, "PASS") == 0, "R2-1: memory.total_internal_delta_kb == PASS");
        bench_cmp_free(&cmp);
        kag_json_free(cur);
    }

    /* R2 Case 2: NEW-suite PSRAM leak -> FAIL */
    {
        /* display is skipped in b_m18 (so NEW in cur); leak -64 KB -> FAIL */
        kag_json_t *cur = kag_json_clone(b_m22);
        kag_json_obj_set_int(kag_json_get(kag_json_get(cur, "suites"), "display"),
                             "psram_delta_kb", -64);
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m18, cur, NULL, false, &cmp);
        const bench_cmp_row_t *r = find_cmp_row(&cmp, "display.psram_delta_kb");
        CHECK(!cmp.summary.passed, "R2-2a: NEW display suite -64 KB PSRAM leak causes FAIL");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-2a: display.psram_delta_kb == FAIL");
        bench_cmp_free(&cmp);
        kag_json_free(cur);

        /* media.pip is skipped in b_m18; leak -48 KB -> FAIL */
        cur = kag_json_clone(b_m22);
        kag_json_t *mpip = kag_json_get(kag_json_get(kag_json_get(cur, "suites"), "media"), "pip");
        kag_json_obj_set_int(mpip, "psram_delta_kb", -48);
        bench_compare_reports(b_m18, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "media.pip.psram_delta_kb");
        CHECK(!cmp.summary.passed, "R2-2b: NEW media.pip -48 KB PSRAM leak causes FAIL");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-2b: media.pip.psram_delta_kb == FAIL");
        bench_cmp_free(&cmp);
        kag_json_free(cur);

        /* brand-new voice suite absent from baseline with duplex PSRAM leak -> FAIL */
        kag_json_t *base_no_voice = kag_json_clone(b_m22);
        kag_json_obj_del(kag_json_get(base_no_voice, "suites"), "voice");
        cur = kag_json_clone(b_m22);
        kag_json_t *vdup = kag_json_get(kag_json_get(kag_json_get(cur, "suites"), "voice"), "duplex");
        kag_json_obj_set_int(vdup, "psram_delta_kb", -64);
        bench_compare_reports(base_no_voice, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "voice.duplex.psram_delta_kb");
        CHECK(!cmp.summary.passed, "R2-2c: NEW voice suite duplex -64 KB PSRAM leak causes FAIL");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-2c: voice.duplex.psram_delta_kb == FAIL");
        bench_cmp_free(&cmp);
        kag_json_free(cur);
        kag_json_free(base_no_voice);
    }

    /* R2 Case 3: pack_swap.skipped == true handling (R2-M8) */
    {
        kag_json_t *cur = kag_json_clone(b_m22);
        kag_json_t *media = kag_json_get(kag_json_get(cur, "suites"), "media");
        kag_json_t *ps_skip = kag_json_object();
        kag_json_obj_set_bool(ps_skip, "skipped", true);
        kag_json_obj_set_str(ps_skip, "reason", "preset JSON not found in presets/ for orig=custom-pack");
        kag_json_obj_set(media, "pack_swap", ps_skip);

        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        const bench_cmp_row_t *r = find_cmp_row(&cmp, "media.pack_swap");
        CHECK(cmp.summary.passed, "R2-3a: pack_swap.skipped == true passes (0 FAIL)");
        CHECK(r && strcmp(r->status, "SKIP") == 0, "R2-3a: media.pack_swap status is SKIP");

        char *md = bench_render_markdown_report(cur, &cmp);
        CHECK(md && strstr(md, "Non-persisted pack hot-swap: `skipped (preset JSON not found in presets/ for orig=custom-pack)`") != NULL,
              "R2-3b: Markdown formats skipped pack_swap cleanly");
        free(md);
        bench_cmp_free(&cmp);

        /* Baseline had skipped pack_swap, current has active pack_swap -> NEW + PSRAM check */
        bench_compare_reports(cur, b_m22, NULL, false, &cmp);
        const bench_cmp_row_t *r_new = find_cmp_row(&cmp, "media.pack_swap.swap_to_ms");
        CHECK(cmp.summary.passed, "R2-3c: newly active pack_swap passes");
        CHECK(r_new && strcmp(r_new->status, "NEW") == 0, "R2-3c: media.pack_swap.swap_to_ms is NEW");
        bench_cmp_free(&cmp);
        kag_json_free(cur);
    }

    /* R2 Case 4: Failed-suite Markdown formatting (all 7 suites failed + restore failed) */
    {
        kag_json_t *bad = kag_json_object();
        kag_json_obj_set_str(bad, "timestamp", "2026-12-22T08:00:00Z");
        kag_json_obj_set_str(bad, "git_rev", "deadbeef");
        kag_json_obj_set_str(bad, "mode", "quick");
        kag_json_obj_set_num(bad, "duration_s", 1.23);
        kag_json_obj_set_str(bad, "host", "kagamian.local");
        kag_json_obj_set_str(bad, "resolved_ip", "redacted");
        kag_json_obj_set_str(bad, "version", "0.1.0");
        kag_json_obj_set_str(bad, "partition", "ota_1");
        kag_json_obj_set_str(bad, "pack", "kosmo-bot");
        kag_json_obj_set_bool(bad, "boot_healthy", true);
        kag_json_obj_set(bad, "capabilities", kag_json_object());
        kag_json_t *mem = kag_json_object();
        kag_json_obj_set_int(mem, "start_psram_kb", 25000);
        kag_json_obj_set_int(mem, "end_psram_kb", 25000);
        kag_json_obj_set_int(mem, "total_psram_delta_kb", 0);
        kag_json_obj_set_int(mem, "start_internal_kb", 130);
        kag_json_obj_set_int(mem, "end_internal_kb", 130);
        kag_json_obj_set_int(mem, "total_internal_delta_kb", 0);
        kag_json_obj_set(bad, "memory", mem);

        kag_json_t *suites = kag_json_object();
        for (size_t i = 0; i < BENCH_NUM_SUITES; i++) {
            kag_json_t *fs = kag_json_object();
            kag_json_obj_set_bool(fs, "ok", false);
            char emsg[64];
            snprintf(emsg, sizeof(emsg), "%s simulated boom", BENCH_SUITE_DEFS[i].name);
            kag_json_obj_set_str(fs, "error", emsg);
            kag_json_obj_set(suites, BENCH_SUITE_DEFS[i].name, fs);
        }
        kag_json_obj_set(bad, "suites", suites);

        kag_json_t *ro = kag_json_object();
        kag_json_obj_set_bool(ro, "ok", false);
        kag_json_t *rerrs = kag_json_array();
        kag_json_arr_push(rerrs, kag_json_string("settings: HTTP 500"));
        kag_json_obj_set(ro, "errors", rerrs);
        kag_json_obj_set(bad, "restore", ro);

        char *md = bench_render_markdown_report(bad, NULL);
        CHECK(md != NULL, "R2-4: failed-suite Markdown generated without crash");
        CHECK(md && strstr(md, "## Board Restoration Warning") != NULL, "R2-4: restore warning present");
        CHECK(md && strstr(md, "settings: HTTP 500") != NULL, "R2-4: restore error text present");
        for (size_t i = 0; i < BENCH_NUM_SUITES; i++) {
            char needle[96];
            snprintf(needle, sizeof(needle), "- **FAILED:** `%s simulated boom`", BENCH_SUITE_DEFS[i].name);
            CHECK(md && strstr(md, needle) != NULL, "R2-4: failed markdown contains %s", needle);
        }
        free(md);

        /* Also verify compare_reports marks all 7 failed suites as FAIL */
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, bad, NULL, false, &cmp);
        CHECK(!cmp.summary.passed, "R2-4: compare on failed suites fails");
        CHECK(cmp.summary.fail_cnt >= 7, "R2-4: at least 7 FAIL rows for 7 failed suites");
        bench_cmp_free(&cmp);
        kag_json_free(bad);
    }

    /* R2 Case 5: display.pip.ok == false -> FAIL (both M22 and NEW M18 baselines!) */
    {
        kag_json_t *cur = kag_json_clone(b_m22);
        kag_json_t *dpip = kag_json_get(kag_json_get(kag_json_get(cur, "suites"), "display"), "pip");
        kag_json_obj_set_bool(dpip, "ok", false);
        kag_json_obj_set_str(dpip, "error", "PiP stream rejected");

        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        const bench_cmp_row_t *r = find_cmp_row(&cmp, "display.pip.ok");
        CHECK(!cmp.summary.passed, "R2-5a: display.pip.ok == false causes FAIL vs M22");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-5a: display.pip.ok == FAIL");
        bench_cmp_free(&cmp);

        bench_compare_reports(b_m18, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "display.pip.ok");
        CHECK(!cmp.summary.passed, "R2-5b: display.pip.ok == false causes FAIL vs M18 (NEW)");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-5b: display.pip.ok == FAIL vs M18");
        bench_cmp_free(&cmp);
        kag_json_free(cur);
    }

    /* R2 Case 6: display.delta_frames == 0 -> FAIL (direct & cumulative fallback) */
    {
        kag_json_t *cur = kag_json_clone(b_m22);
        kag_json_t *dfs = kag_json_get(kag_json_get(kag_json_get(cur, "suites"), "display"), "fullscreen");
        kag_json_obj_set_int(dfs, "delta_frames", 0);
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        const bench_cmp_row_t *r = find_cmp_row(&cmp, "display.fullscreen.delta_frames");
        CHECK(!cmp.summary.passed, "R2-6a: display.fullscreen.delta_frames == 0 causes FAIL");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-6a: display.fullscreen.delta_frames == FAIL");
        bench_cmp_free(&cmp);
        kag_json_free(cur);

        /* Also test pip delta_frames == 0 against M18 (NEW display suite) */
        cur = kag_json_clone(b_m22);
        kag_json_t *dpip = kag_json_get(kag_json_get(kag_json_get(cur, "suites"), "display"), "pip");
        kag_json_obj_set_int(dpip, "delta_frames", 0);
        bench_compare_reports(b_m18, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "display.pip.delta_frames");
        CHECK(!cmp.summary.passed, "R2-6b: display.pip.delta_frames == 0 causes FAIL vs M18");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-6b: display.pip.delta_frames == FAIL");
        bench_cmp_free(&cmp);

        /* Legacy cumulative fallback: delete delta_frames and set pip.device_frames == fs.device_frames */
        kag_json_obj_del(dpip, "delta_frames");
        kag_json_obj_set_int(dpip, "device_frames", 20);
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "display.pip.delta_frames");
        CHECK(!cmp.summary.passed, "R2-6c: legacy cumulative pip delta_frames == 0 causes FAIL");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-6c: cumulative display.pip.delta_frames == FAIL");
        bench_cmp_free(&cmp);
        kag_json_free(cur);
    }

    /* R2 Case 7: display.delta_dropped > 0 -> FAIL */
    {
        kag_json_t *cur = kag_json_clone(b_m22);
        kag_json_t *dpip = kag_json_get(kag_json_get(kag_json_get(cur, "suites"), "display"), "pip");
        kag_json_obj_set_int(dpip, "delta_dropped", 2);
        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        const bench_cmp_row_t *r = find_cmp_row(&cmp, "display.pip.delta_dropped");
        CHECK(!cmp.summary.passed, "R2-7a: display.pip.delta_dropped > 0 causes FAIL");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-7a: display.pip.delta_dropped == FAIL");
        bench_cmp_free(&cmp);

        bench_compare_reports(b_m18, cur, NULL, false, &cmp);
        r = find_cmp_row(&cmp, "display.pip.delta_dropped");
        CHECK(!cmp.summary.passed, "R2-7b: display.pip.delta_dropped > 0 causes FAIL vs M18 (NEW)");
        CHECK(r && strcmp(r->status, "FAIL") == 0, "R2-7b: display.pip.delta_dropped == FAIL vs M18");
        bench_cmp_free(&cmp);
        kag_json_free(cur);
    }

    /* Additional R2 invariants: invalid MJPEG, media.pip fail, voice disconnects/stale, agent preempt, render sleep, vsync rule */
    {
        kag_json_t *cur = kag_json_clone(b_m22);
        kag_json_t *suites = kag_json_get(cur, "suites");
        kag_json_obj_set_bool(kag_json_get(kag_json_get(suites, "camera"), "mjpeg"), "all_valid_jpeg", false);
        kag_json_obj_set_bool(kag_json_get(kag_json_get(suites, "media"), "pip"), "pip_reported", false);
        kag_json_obj_set_int(kag_json_get(kag_json_get(suites, "voice"), "duplex"), "disconnects", 1);
        kag_json_obj_set_int(kag_json_get(kag_json_get(suites, "voice"), "duplex"), "stale_dropped", 3);
        kag_json_obj_set_bool(kag_json_get(suites, "agent"), "preemption_verified", false);
        kag_json_obj_set_int(kag_json_get(kag_json_get(kag_json_get(suites, "render"), "scenes"), "sleep"), "fps", 1);

        bench_cmp_result_t cmp;
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        CHECK(!cmp.summary.passed, "extra invariants fail comparison");
        const bench_cmp_row_t *r1 = find_cmp_row(&cmp, "camera.mjpeg.all_valid_jpeg");
        const bench_cmp_row_t *r2 = find_cmp_row(&cmp, "media.pip.pip_reported");
        const bench_cmp_row_t *r3 = find_cmp_row(&cmp, "voice.duplex.disconnects");
        const bench_cmp_row_t *r4 = find_cmp_row(&cmp, "voice.duplex.stale_dropped");
        const bench_cmp_row_t *r5 = find_cmp_row(&cmp, "agent.preemption_verified");
        const bench_cmp_row_t *r6 = find_cmp_row(&cmp, "render.sleep.zero_render");
        CHECK(r1 && strcmp(r1->status, "FAIL") == 0, "camera.mjpeg.all_valid_jpeg == FAIL");
        CHECK(r2 && strcmp(r2->status, "FAIL") == 0, "media.pip.pip_reported == FAIL");
        CHECK(r3 && strcmp(r3->status, "FAIL") == 0, "voice.duplex.disconnects == FAIL");
        CHECK(r4 && strcmp(r4->status, "FAIL") == 0, "voice.duplex.stale_dropped == FAIL");
        CHECK(r5 && strcmp(r5->status, "FAIL") == 0, "agent.preemption_verified == FAIL");
        CHECK(r6 && strcmp(r6->status, "FAIL") == 0, "render.sleep.zero_render == FAIL");
        bench_cmp_free(&cmp);
        kag_json_free(cur);

        /* Render vsync boundary rule: 20% FPS drop with flat draw_us -> WARN; with regressed draw_us -> FAIL */
        cur = kag_json_clone(b_m22);
        kag_json_t *neu = kag_json_get(kag_json_get(kag_json_get(cur, "suites"), "render"), "scenes");
        kag_json_t *nsc = kag_json_get(neu, "neutral");
        kag_json_obj_set_num(nsc, "fps", 45.0); /* ~21% drop from 57.0 */
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        const bench_cmp_row_t *rf = find_cmp_row(&cmp, "render.neutral.fps");
        CHECK(rf && strcmp(rf->status, "WARN") == 0, "21%% FPS drop with flat draw_us -> WARN (vsync jitter)");
        bench_cmp_free(&cmp);

        kag_json_obj_set_int(nsc, "draw_us", 16500); /* +14.7% > 10% */
        bench_compare_reports(b_m22, cur, NULL, false, &cmp);
        rf = find_cmp_row(&cmp, "render.neutral.fps");
        CHECK(rf && strcmp(rf->status, "FAIL") == 0, "21%% FPS drop with +14.7%% draw_us -> FAIL");
        bench_cmp_free(&cmp);
        kag_json_free(cur);
    }

    kag_json_free(b_m22);
    kag_json_free(b_m18);
}

/* ============================================================================
 * 3. scrub_secrets() Exhaustive Test (Case 8)
 * ============================================================================ */

static void test_scrub_secrets(void) {
    printf("[test] scrub_secrets() (SSID, saved_ssid, tokens, resolved_ip, RFC-1918 host)...\n");

    const char *raw_json =
        "{"
        "  \"host\": \"192.168.55.42\","
        "  \"resolved_ip\": \"192.168.55.42\","
        "  \"token\": \"super-secret-bearer\","
        "  \"Authorization\": \"Bearer abc123\","
        "  \"wifi\": {"
        "    \"ssid\": \"MyHomeWiFi\","
        "    \"saved_ssid\": \"BackupOfficeWiFi\","
        "    \"SSID\": \"UpperCaseSSID\","
        "    \"password\": \"hunter2\","
        "    \"psk\": \"wpa-key\","
        "    \"rssi\": -52"
        "  },"
        "  \"nested_arr\": ["
        "    {\"host\": \"10.0.0.1\", \"api_key\": \"k1\", \"keep\": 1},"
        "    {\"host\": \"172.20.1.5\", \"secret\": \"s1\", \"auth_token\": \"t1\"},"
        "    {\"host\": \"172.16.0.1\", \"access_token\": \"t2\", \"pass\": \"p2\"},"
        "    {\"host\": \"172.31.255.254\"},"
        "    {\"host\": \" 192.168.42.7 \"},"
        "    {\"host\": \"kagamian.local\"},"
        "    {\"host\": \"172.15.0.1\"},"
        "    {\"host\": \"172.32.0.1\"},"
        "    {\"host\": \"8.8.8.8\"},"
        "    {\"host\": \"127.0.0.1\"}"
        "  ]"
        "}";

    char *perr = NULL;
    kag_json_t *in = kag_json_parse_str(raw_json, &perr);
    CHECK(in != NULL && perr == NULL, "parsed test scrub JSON: %s", perr ? perr : "");
    free(perr);
    if (!in) return;

    kag_json_t *out = bench_scrub_secrets(in);
    CHECK(out != NULL, "scrub_secrets returned object");
    CHECK_STREQ(kag_json_get_str(out, "host", ""), "redacted", "192.168.55.42 host redacted");
    CHECK_STREQ(kag_json_get_str(out, "resolved_ip", ""), "redacted", "resolved_ip redacted");
    CHECK(!kag_json_has(out, "token"), "token stripped");
    CHECK(!kag_json_has(out, "Authorization"), "Authorization stripped");

    kag_json_t *wifi = kag_json_get(out, "wifi");
    CHECK(wifi != NULL, "wifi object preserved");
    CHECK(!kag_json_has(wifi, "ssid"), "wifi.ssid stripped");
    CHECK(!kag_json_has(wifi, "saved_ssid"), "wifi.saved_ssid stripped");
    CHECK(!kag_json_has(wifi, "SSID"), "wifi.SSID stripped (case-insensitive)");
    CHECK(!kag_json_has(wifi, "password"), "wifi.password stripped");
    CHECK(!kag_json_has(wifi, "psk"), "wifi.psk stripped");
    CHECK_EQ_INT(kag_json_get_int(wifi, "rssi", 0), -52, "wifi.rssi preserved");

    kag_json_t *arr = kag_json_get(out, "nested_arr");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 0), "host", ""), "redacted", "10.0.0.1 redacted");
    CHECK(!kag_json_has(kag_json_arr_get(arr, 0), "api_key"), "api_key stripped");
    CHECK_EQ_INT(kag_json_get_int(kag_json_arr_get(arr, 0), "keep", 0), 1, "keep preserved");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 1), "host", ""), "redacted", "172.20.1.5 redacted");
    CHECK(!kag_json_has(kag_json_arr_get(arr, 1), "secret"), "secret stripped");
    CHECK(!kag_json_has(kag_json_arr_get(arr, 1), "auth_token"), "auth_token stripped");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 2), "host", ""), "redacted", "172.16.0.1 redacted");
    CHECK(!kag_json_has(kag_json_arr_get(arr, 2), "access_token"), "access_token stripped");
    CHECK(!kag_json_has(kag_json_arr_get(arr, 2), "pass"), "pass stripped");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 3), "host", ""), "redacted", "172.31.255.254 redacted");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 4), "host", ""), "redacted", "trimmed RFC-1918 redacted");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 5), "host", ""), "kagamian.local", "kagamian.local preserved");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 6), "host", ""), "172.15.0.1", "172.15.0.1 preserved");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 7), "host", ""), "172.32.0.1", "172.32.0.1 preserved");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 8), "host", ""), "8.8.8.8", "8.8.8.8 preserved");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(arr, 9), "host", ""), "127.0.0.1", "127.0.0.1 preserved");

    /* Verify serialized output contains ZERO leaked secrets */
    char *ser = kag_json_stringify(out);
    CHECK(ser != NULL, "scrubbed JSON serialized");
    CHECK(ser && strstr(ser, "MyHomeWiFi") == NULL, "no SSID in serialized output");
    CHECK(ser && strstr(ser, "BackupOfficeWiFi") == NULL, "no saved_ssid in serialized output");
    CHECK(ser && strstr(ser, "hunter2") == NULL, "no password in serialized output");
    CHECK(ser && strstr(ser, "super-secret-bearer") == NULL, "no token in serialized output");
    CHECK(ser && strstr(ser, "192.168.55.42") == NULL, "no LAN IP in serialized output");
    free(ser);

    kag_json_free(out);
    kag_json_free(in);
}

/* ============================================================================
 * 4. Mock HTTP Server Tests (Case 9: HTTP 500 capture/restore, happy restore,
 *    strict silent voice safety gate, mock agent & media suites)
 * ============================================================================ */

typedef struct {
    int             listen_fd;
    uint16_t        port;
    pthread_t       tid;
    pthread_mutex_t mu;
    volatile bool   stop;

    bool            force_500;
    bool            refuse_mute;
    bool            bad_settings_type;
    bool            refuse_mood_set;
    bool            refuse_profile_set;
    int             mic_calls;
    int             speak_calls;

    /* Simulated mutable board state */
    int             brightness;
    int             volume;
    bool            sound;
    int             timeout_s;
    bool            sleeping;
    bool            hud_open;
    char            pack[64];
    char            mood[64];
    char            profile[64];
    bool            vision_enabled;
    bool            vision_eye_contact;
    bool            mirror;
    bool            media_pip;
    int             lease_count;
    char            hi_source[64];
    int             hi_priority;
} mock_board_t;

static void mock_send_http(int fd, int status, const char *status_text,
                           const char *ctype, const char *body, size_t body_len,
                           bool close_conn) {
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: %s\r\n\r\n",
                     status, status_text, ctype, body_len,
                     close_conn ? "close" : "keep-alive");
    if (n > 0) (void)kag_tcp_send_all(fd, hdr, (size_t)n);
    if (body && body_len > 0) (void)kag_tcp_send_all(fd, body, body_len);
}

static void mock_handle_request(mock_board_t *mb, int cfd, const char *method,
                                const char *path, const char *body, size_t body_len,
                                bool close_conn) {
    pthread_mutex_lock(&mb->mu);
    bool f500 = mb->force_500;
    pthread_mutex_unlock(&mb->mu);

    if (f500) {
        const char *msg = "{\"ok\":false,\"error\":\"internal error\"}";
        mock_send_http(cfd, 500, "Internal Server Error", "application/json",
                       msg, strlen(msg), close_conn);
        return;
    }

    kag_json_t *req_j = (body && body_len > 0) ? kag_json_parse(body, body_len, NULL) : NULL;
    kag_json_t *resp = kag_json_object();
    int st = 200;
    const char *st_txt = "OK";

    pthread_mutex_lock(&mb->mu);
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/info") == 0) {
        kag_json_obj_set_bool(resp, "ok", true);
        kag_json_obj_set_str(resp, "mood", mb->mood);
        kag_json_obj_set_bool(resp, "mirror", mb->mirror);
        kag_json_obj_set_str(resp, "pack", mb->pack);
        kag_json_obj_set_int(resp, "free_psram_kb", 25200);
        kag_json_obj_set_int(resp, "free_internal_kb", 132);
        kag_json_obj_set_str(resp, "version", "0.1.0");
        kag_json_obj_set_str(resp, "partition", "ota_1");
        kag_json_obj_set_bool(resp, "boot_healthy", true);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/settings") == 0) {
        kag_json_obj_set_bool(resp, "ok", true);
        if (mb->bad_settings_type) {
            kag_json_obj_set_str(resp, "brightness", "high");
        } else {
            kag_json_obj_set_int(resp, "brightness", mb->brightness);
        }
        kag_json_obj_set_int(resp, "volume", mb->volume);
        kag_json_obj_set_bool(resp, "sound", mb->sound);
        kag_json_obj_set_int(resp, "timeout_s", mb->timeout_s);
        kag_json_obj_set_bool(resp, "sleeping", mb->sleeping);
        kag_json_obj_set_bool(resp, "hud_open", mb->hud_open);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/settings") == 0) {
        if (req_j) {
            if (kag_json_has(req_j, "brightness")) mb->brightness = (int)kag_json_get_int(req_j, "brightness", mb->brightness);
            if (kag_json_has(req_j, "volume") && !mb->refuse_mute) mb->volume = (int)kag_json_get_int(req_j, "volume", mb->volume);
            if (kag_json_has(req_j, "sound") && !mb->refuse_mute) mb->sound = kag_json_get_bool(req_j, "sound", mb->sound);
            if (kag_json_has(req_j, "timeout_s")) mb->timeout_s = (int)kag_json_get_int(req_j, "timeout_s", mb->timeout_s);
            if (kag_json_has(req_j, "hud")) mb->hud_open = kag_json_get_bool(req_j, "hud", mb->hud_open);
            if (kag_json_get_bool(req_j, "sleep", false)) { mb->sleeping = true; mb->hud_open = false; }
            if (kag_json_get_bool(req_j, "wake", false)) { mb->sleeping = false; }
        }
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/vision") == 0) {
        kag_json_obj_set_bool(resp, "ok", true);
        kag_json_obj_set_bool(resp, "enabled", mb->vision_enabled);
        kag_json_obj_set_bool(resp, "eye_contact", mb->vision_eye_contact);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/vision") == 0) {
        if (req_j) {
            if (kag_json_has(req_j, "enabled")) mb->vision_enabled = kag_json_get_bool(req_j, "enabled", mb->vision_enabled);
            if (kag_json_has(req_j, "eye_contact")) mb->vision_eye_contact = kag_json_get_bool(req_j, "eye_contact", mb->vision_eye_contact);
        }
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/mirror") == 0) {
        if (req_j && kag_json_has(req_j, "enabled")) mb->mirror = kag_json_get_bool(req_j, "enabled", mb->mirror);
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/agent") == 0) {
        kag_json_obj_set_bool(resp, "ok", true);
        kag_json_t *ag = kag_json_object();
        kag_json_obj_set_str(ag, "profile", mb->profile);
        kag_json_obj_set_int(ag, "lease_count", mb->lease_count);
        kag_json_obj_set(resp, "agent", ag);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/agent") == 0) {
        const char *cmd = req_j ? kag_json_get_str(req_j, "cmd", "") : "";
        kag_json_obj_set_bool(resp, "ok", true);
        if (strcmp(cmd, "personality") == 0) {
            if (!mb->refuse_profile_set) {
                snprintf(mb->profile, sizeof(mb->profile), "%s", kag_json_get_str(req_j, "profile", "default"));
            }
        } else if (strcmp(cmd, "agents") == 0 && strcmp(kag_json_get_str(req_j, "action", ""), "clear") == 0) {
            mb->lease_count = 0;
            mb->hi_priority = 0;
            mb->hi_source[0] = '\0';
        } else if (strcmp(cmd, "activity") == 0 || strcmp(cmd, "perform") == 0) {
            int prio = (int)kag_json_get_int(req_j, "priority", 50);
            const char *src = kag_json_get_str(req_j, "source", "");
            if (prio < mb->hi_priority) {
                kag_json_obj_set_bool(resp, "applied", false);
                kag_json_obj_set_str(resp, "preempted_by", mb->hi_source);
            } else {
                mb->hi_priority = prio;
                snprintf(mb->hi_source, sizeof(mb->hi_source), "%s", src);
                mb->lease_count++;
                kag_json_obj_set_bool(resp, "applied", true);
            }
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/pack") == 0) {
        kag_json_obj_set_bool(resp, "ok", true);
        kag_json_t *pk = kag_json_object();
        kag_json_obj_set_str(pk, "id", mb->pack);
        kag_json_obj_set(resp, "pack", pk);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/pack", 9) == 0) {
        if (req_j && kag_json_has(req_j, "id")) {
            snprintf(mb->pack, sizeof(mb->pack), "%s", kag_json_get_str(req_j, "id", mb->pack));
        }
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/cmd") == 0) {
        const char *cmd = req_j ? kag_json_get_str(req_j, "cmd", "") : "";
        kag_json_obj_set_bool(resp, "ok", true);
        if (strcmp(cmd, "mood") == 0) {
            if (!mb->refuse_mood_set) {
                snprintf(mb->mood, sizeof(mb->mood), "%s", kag_json_get_str(req_j, "face", "neutral"));
            }
        } else if (strcmp(cmd, "media_state") == 0) {
            kag_json_obj_set_bool(resp, "pip", mb->media_pip);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/media/clear") == 0) {
        mb->media_pip = false;
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/media", 10) == 0) {
        bool is_pip = (strstr(path, "pip=1") != NULL);
        mb->media_pip = is_pip;
        kag_json_obj_set_bool(resp, "ok", true);
        kag_json_obj_set_bool(resp, "pip", is_pip);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/mic/stop") == 0) {
        st = 409;
        st_txt = "Conflict";
        kag_json_obj_set_bool(resp, "ok", false);
    } else if (strncmp(path, "/api/mic", 8) == 0) {
        mb->mic_calls++;
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/speak/stop") == 0) {
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strncmp(path, "/api/speak", 10) == 0) {
        mb->speak_calls++;
        kag_json_obj_set_bool(resp, "ok", true);
    } else if (strcmp(path, "/api/prompt") == 0 || strcmp(path, "/api/prompt/clear") == 0 ||
               strcmp(path, "/api/widget") == 0 || strcmp(path, "/api/widget/clear") == 0 ||
               strcmp(path, "/api/display") == 0) {
        kag_json_obj_set_bool(resp, "ok", true);
    } else {
        st = 404;
        st_txt = "Not Found";
        kag_json_obj_set_bool(resp, "ok", false);
    }
    pthread_mutex_unlock(&mb->mu);

    char *out = kag_json_stringify(resp);
    mock_send_http(cfd, st, st_txt, "application/json", out ? out : "{}", out ? strlen(out) : 2, close_conn);
    free(out);
    kag_json_free(resp);
    kag_json_free(req_j);
}

static void *mock_server_thread(void *arg) {
    mock_board_t *mb = (mock_board_t *)arg;
    while (!mb->stop) {
        struct pollfd pf;
        pf.fd = mb->listen_fd;
        pf.events = POLLIN;
        int pr = poll(&pf, 1, 50);
        if (pr <= 0) continue;

        int cfd = accept(mb->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        {
            int nodelay = 1;
            (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        }

        kag_buf_t rx;
        kag_buf_init(&rx);
        bool keep_going = true;
        while (keep_going && !mb->stop) {
            uint8_t *hdr_end = NULL;
            while ((hdr_end = bench_find_crlf2(rx.data, rx.len)) == NULL) {
                struct pollfd cpf;
                cpf.fd = cfd;
                cpf.events = POLLIN;
                int cpr = poll(&cpf, 1, 150);
                if (cpr <= 0) { keep_going = false; break; }
                uint8_t tmp[4096];
                ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
                if (r <= 0) { keep_going = false; break; }
                if (kag_buf_append(&rx, tmp, (size_t)r) != 0) { keep_going = false; break; }
            }
            if (!keep_going || !hdr_end) break;

            size_t hlen = (size_t)(hdr_end - rx.data);
            char *hstr = (char *)malloc(hlen + 1);
            if (!hstr) break;
            memcpy(hstr, rx.data, hlen);
            hstr[hlen] = '\0';
            kag_buf_consume(&rx, hlen + 4);

            char method[16] = { 0 }, path[256] = { 0 };
            size_t clen = 0;
            bool req_close = true;
            char *savep = NULL;
            char *line = strtok_r(hstr, "\r\n", &savep);
            if (line) {
                (void)sscanf(line, "%15s %255s", method, path);
            }
            while ((line = strtok_r(NULL, "\r\n", &savep)) != NULL) {
                if (bench_str_starts_ci(line, "content-length:")) {
                    clen = (size_t)strtoull(line + 15, NULL, 10);
                } else if (bench_str_starts_ci(line, "connection:")) {
                    if (strstr(line, "keep-alive") || strstr(line, "Keep-Alive")) req_close = false;
                    if (strstr(line, "close") || strstr(line, "Close")) req_close = true;
                }
            }
            free(hstr);

            while (rx.len < clen) {
                struct pollfd cpf;
                cpf.fd = cfd;
                cpf.events = POLLIN;
                if (poll(&cpf, 1, 500) <= 0) { keep_going = false; break; }
                uint8_t tmp[8192];
                ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
                if (r <= 0) { keep_going = false; break; }
                if (kag_buf_append(&rx, tmp, (size_t)r) != 0) { keep_going = false; break; }
            }
            if (!keep_going) break;

            char *body = NULL;
            if (clen > 0) {
                body = (char *)malloc(clen + 1);
                if (!body) break;
                memcpy(body, rx.data, clen);
                body[clen] = '\0';
                kag_buf_consume(&rx, clen);
            }
            mock_handle_request(mb, cfd, method, path, body, clen, req_close);
            free(body);
            if (req_close) break;
        }
        kag_buf_free(&rx);
        close(cfd);
    }
    return NULL;
}

static bool mock_board_start(mock_board_t *mb) {
    memset(mb, 0, sizeof(*mb));
    mb->brightness = 80;
    mb->volume = 55;
    mb->sound = true;
    mb->timeout_s = 180;
    mb->sleeping = false;
    mb->hud_open = false;
    snprintf(mb->pack, sizeof(mb->pack), "kosmo-bot");
    snprintf(mb->mood, sizeof(mb->mood), "happy");
    snprintf(mb->profile, sizeof(mb->profile), "friendly");
    mb->vision_enabled = false;
    mb->vision_eye_contact = true;
    mb->mirror = false;

    mb->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (mb->listen_fd < 0) return false;
    int one = 1;
    (void)setsockopt(mb->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    if (bind(mb->listen_fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
        listen(mb->listen_fd, 16) != 0) {
        close(mb->listen_fd);
        return false;
    }
    socklen_t slen = sizeof(sin);
    if (getsockname(mb->listen_fd, (struct sockaddr *)&sin, &slen) != 0) {
        close(mb->listen_fd);
        return false;
    }
    mb->port = ntohs(sin.sin_port);
    pthread_mutex_init(&mb->mu, NULL);
    if (pthread_create(&mb->tid, NULL, mock_server_thread, mb) != 0) {
        pthread_mutex_destroy(&mb->mu);
        close(mb->listen_fd);
        return false;
    }
    return true;
}

static void mock_board_stop(mock_board_t *mb) {
    mb->stop = true;
    pthread_join(mb->tid, NULL);
    pthread_mutex_destroy(&mb->mu);
    close(mb->listen_fd);
}

static void test_mock_http_board(void) {
    printf("[test] mock HTTP server (HTTP 500 capture/restore, happy restore, silent safety gate, agent & media suites)...\n");

    mock_board_t mb;
    CHECK(mock_board_start(&mb), "started local mock HTTP board on 127.0.0.1");
    if (mb.port == 0) return;

    bench_tx_t tx;
    bench_tx_init(&tx, "127.0.0.1", 5555, mb.port, 81, 82, 83, "", 3000);
    bench_caps_t caps = { .prompt = true, .widget = true, .display = true, .pip = true };

    /* 9a. HTTP 500 during capture_board_state -> fails loudly, no crash, no leak */
    {
        pthread_mutex_lock(&mb.mu);
        mb.force_500 = true;
        pthread_mutex_unlock(&mb.mu);

        bench_board_state_t st;
        char errbuf[256] = { 0 };
        int rc = bench_capture_board_state(&tx, &st, errbuf, sizeof(errbuf));
        CHECK(rc != 0, "HTTP 500 capture_board_state returns error");
        CHECK(strstr(errbuf, "500") != NULL, "HTTP 500 capture error mentions status 500: %s", errbuf);
    }

    /* 9b. Capture succeeds, then HTTP 500 during restore -> restore_ok == false, no crash, no leak */
    {
        pthread_mutex_lock(&mb.mu);
        mb.force_500 = false;
        pthread_mutex_unlock(&mb.mu);

        bench_board_state_t orig;
        char errbuf[256] = { 0 };
        int rc = bench_capture_board_state(&tx, &orig, errbuf, sizeof(errbuf));
        CHECK(rc == 0, "capture_board_state succeeded on healthy mock: %s", errbuf);
        CHECK_EQ_INT(orig.brightness, 80, "captured brightness=80");
        CHECK_EQ_INT(orig.volume, 55, "captured volume=55");
        CHECK(orig.sound == true, "captured sound=true");
        CHECK_STREQ(orig.pack, "kosmo-bot", "captured pack=kosmo-bot");
        CHECK_STREQ(orig.mood, "happy", "captured mood=happy");
        CHECK_STREQ(orig.profile, "friendly", "captured profile=friendly");

        /* Flip mock server to HTTP 500 for restore! */
        pthread_mutex_lock(&mb.mu);
        mb.force_500 = true;
        pthread_mutex_unlock(&mb.mu);

        kag_json_t *rerrs = NULL;
        bool restore_ok = bench_restore_board_state(&tx, &orig, &caps, BENCH_SUITE_ALL, &rerrs, true);
        CHECK(restore_ok == false, "HTTP 500 restore returns restore_ok == false");
        CHECK(rerrs != NULL && kag_json_len(rerrs) > 0, "HTTP 500 restore records error entries");
        kag_json_free(rerrs);

        /* Now restore healthy mock, mutate board state, and verify full restore + readback! */
        pthread_mutex_lock(&mb.mu);
        mb.force_500 = false;
        mb.brightness = 10;
        mb.volume = 0;
        mb.sound = false;
        mb.hud_open = true;
        mb.mirror = true;
        mb.vision_enabled = true;
        snprintf(mb.mood, sizeof(mb.mood), "angry");
        snprintf(mb.profile, sizeof(mb.profile), "chaotic");
        pthread_mutex_unlock(&mb.mu);

        rerrs = NULL;
        restore_ok = bench_restore_board_state(&tx, &orig, &caps, BENCH_SUITE_ALL, &rerrs, true);
        CHECK(restore_ok == true, "healthy restore_board_state succeeds and verifies readback");
        CHECK(rerrs != NULL && kag_json_len(rerrs) == 0, "healthy restore has 0 errors");
        kag_json_free(rerrs);

        pthread_mutex_lock(&mb.mu);
        CHECK_EQ_INT(mb.brightness, 80, "brightness restored to 80");
        CHECK_EQ_INT(mb.volume, 55, "volume restored to 55");
        CHECK(mb.sound == true, "sound restored to true");
        CHECK(mb.hud_open == false, "hud_open restored to false");
        CHECK(mb.mirror == false, "mirror restored to false");
        CHECK(mb.vision_enabled == false, "vision_enabled restored to false");
        CHECK_STREQ(mb.mood, "happy", "mood restored to happy");
        CHECK_STREQ(mb.profile, "friendly", "profile restored to friendly");
        pthread_mutex_unlock(&mb.mu);
    }

    /* 9c. Strict silent safety gate: if board refuses volume=0, bench_voice aborts BEFORE any mic/speak! */
    {
        pthread_mutex_lock(&mb.mu);
        mb.refuse_mute = true;
        mb.volume = 55;
        mb.sound = true;
        mb.mic_calls = 0;
        mb.speak_calls = 0;
        pthread_mutex_unlock(&mb.mu);

        kag_json_t *vres = bench_voice(&tx, 2, true);
        CHECK(vres != NULL && !kag_json_get_bool(vres, "ok", true),
              "bench_voice aborts when board does not confirm muted state");
        CHECK(strstr(kag_json_get_str(vres, "error", ""), "SAFETY ABORT") != NULL,
              "bench_voice error states SAFETY ABORT");
        pthread_mutex_lock(&mb.mu);
        CHECK_EQ_INT(mb.mic_calls, 0, "ZERO /api/mic calls before mute verified");
        CHECK_EQ_INT(mb.speak_calls, 0, "ZERO /api/speak calls before mute verified");
        mb.refuse_mute = false;
        pthread_mutex_unlock(&mb.mu);
        kag_json_free(vres);
    }

    /* 9d. Mock bench_agent end-to-end (keep-alive HTTP + preemption + clear) */
    {
        kag_json_t *ares = bench_agent(&tx, true, true);
        CHECK(ares != NULL && kag_json_get_bool(ares, "ok", false),
              "mock bench_agent passes (err=%s)", ares ? kag_json_get_str(ares, "error", "") : "null");
        CHECK(kag_json_get_bool(ares, "preemption_verified", false), "mock bench_agent verified preemption");
        CHECK(kag_json_get_bool(ares, "cleared_ok", false), "mock bench_agent verified clear");
        CHECK_EQ_INT(kag_json_get_int(kag_json_get(ares, "activity"), "count", 0), 5, "quick agent activity x5");
        kag_json_free(ares);
    }

    /* 9e. Mock bench_media end-to-end (JPEG, VCAF, PiP, pack_swap with real presets/) */
    {
        kag_json_t *mres = bench_media(&tx, &caps, "kosmo-bot", true, true);
        CHECK(mres != NULL && kag_json_get_bool(mres, "ok", false),
              "mock bench_media passes (err=%s)", mres ? kag_json_get_str(mres, "error", "") : "null");
        CHECK(kag_json_get_bool(kag_json_get(mres, "pip"), "ok", false), "mock bench_media PiP ok");
        CHECK(kag_json_get_bool(kag_json_get(mres, "pip"), "pip_reported", false), "mock bench_media pip_reported");
        CHECK_STREQ(kag_json_get_str(kag_json_get(mres, "pack_swap"), "target", ""), "cyberbot",
                    "mock bench_media swapped to cyberbot");
        CHECK_STREQ(kag_json_get_str(kag_json_get(mres, "pack_swap"), "restored", ""), "kosmo-bot",
                    "mock bench_media restored kosmo-bot");
        kag_json_free(mres);

        /* Also verify R2-M8 pack_swap.skipped == true when orig_pack is not in presets/ */
        mres = bench_media(&tx, &caps, "custom-nonexistent-pack", true, true);
        CHECK(mres != NULL && kag_json_get_bool(mres, "ok", false),
              "mock bench_media with unknown pack still passes");
        CHECK(kag_json_get_bool(kag_json_get(mres, "pack_swap"), "skipped", false),
              "mock bench_media emits pack_swap.skipped == true for missing preset");
        kag_json_free(mres);
    }

    /* 9f. End-to-end face_bench_main() against mock server (--suites agent --quick --save --markdown) */
    {
        char port_str[16];
        snprintf(port_str, sizeof(port_str), "%u", (unsigned int)mb.port);
        char json_out[128], md_out[128];
        snprintf(json_out, sizeof(json_out), "/tmp/kag-bench-e2e-%lu.json", (unsigned long)getpid());
        snprintf(md_out, sizeof(md_out), "/tmp/kag-bench-e2e-%lu.md", (unsigned long)getpid());
        char *fake_argv[] = {
            (char *)"face-bench",
            (char *)"--host", (char *)"127.0.0.1",
            (char *)"--http-port", port_str,
            (char *)"--suites", (char *)"agent",
            (char *)"--quick",
            (char *)"--timeout", (char *)"3.0",
            (char *)"--save", json_out,
            (char *)"--markdown", md_out,
            NULL
        };
        int e2e_argc = (int)(sizeof(fake_argv) / sizeof(fake_argv[0]) - 1);
        int e2e_rc = face_bench_main(e2e_argc, fake_argv);
        CHECK_EQ_INT(e2e_rc, 0, "end-to-end face_bench_main(--suites agent --quick) exits 0");

        char errbuf[256] = { 0 };
        kag_json_t *saved = bench_load_json_file(json_out, errbuf, sizeof(errbuf));
        CHECK(saved != NULL, "loaded atomically saved e2e JSON report: %s", errbuf);
        if (saved) {
            CHECK_EQ_INT(kag_json_get_int(saved, "schema_version", 0), 1, "e2e schema_version == 1");
            CHECK_STREQ(kag_json_get_str(saved, "resolved_ip", ""), "redacted", "e2e resolved_ip scrubbed");
            CHECK(kag_json_get_bool(kag_json_get(saved, "summary"), "ok", false), "e2e summary.ok == true");
            CHECK(kag_json_get_bool(kag_json_get(saved, "summary"), "restore_ok", false), "e2e summary.restore_ok == true");
            CHECK(kag_json_get_bool(kag_json_get(saved, "restore"), "ok", false), "e2e restore.ok == true");
            kag_json_free(saved);
        }

        uint8_t *md_raw = NULL;
        size_t md_len = 0;
        CHECK(kag_read_file(md_out, &md_raw, &md_len, 1024u * 1024u, NULL, 0) == 0, "loaded e2e Markdown report");
        CHECK(md_raw && strstr((const char *)md_raw, "## Suite: `agent`") != NULL, "e2e Markdown has agent suite");
        free(md_raw);

        (void)unlink(json_out);
        (void)unlink(md_out);
    }

    /* 9g. F-02: Capture rejects mistyped settings JSON before mutating board */
    {
        pthread_mutex_lock(&mb.mu);
        mb.bad_settings_type = true;
        pthread_mutex_unlock(&mb.mu);
        bench_board_state_t bad_st;
        char errbuf[256] = {0};
        CHECK(bench_capture_board_state(&tx, &bad_st, errbuf, sizeof(errbuf)) != 0,
              "F-02 bench_capture_board_state rejects non-integer brightness");
        pthread_mutex_lock(&mb.mu);
        mb.bad_settings_type = false;
        pthread_mutex_unlock(&mb.mu);
    }

    /* 9h. F-05: Restore readback verifies mood and agent.profile */
    {
        bench_board_state_t orig_st;
        char errbuf[256] = {0};
        CHECK(bench_capture_board_state(&tx, &orig_st, errbuf, sizeof(errbuf)) == 0,
              "F-05 captured baseline state");
        pthread_mutex_lock(&mb.mu);
        snprintf(mb.mood, sizeof(mb.mood), "angry");
        mb.refuse_mood_set = true;
        pthread_mutex_unlock(&mb.mu);
        kag_json_t *rerrs = NULL;
        bool rok = bench_restore_board_state(&tx, &orig_st, &caps, BENCH_SUITE_RENDER, &rerrs, true);
        char *rstr = rerrs ? kag_json_stringify(rerrs) : NULL;
        CHECK(!rok && rstr && strstr(rstr, "mood") != NULL,
              "F-05 restore readback catches mood mismatch (%s)", rstr ? rstr : "");
        free(rstr);
        kag_json_free(rerrs);

        pthread_mutex_lock(&mb.mu);
        mb.refuse_mood_set = false;
        snprintf(mb.mood, sizeof(mb.mood), "%s", orig_st.mood);
        snprintf(mb.profile, sizeof(mb.profile), "zen");
        mb.refuse_profile_set = true;
        pthread_mutex_unlock(&mb.mu);
        rerrs = NULL;
        rok = bench_restore_board_state(&tx, &orig_st, &caps, BENCH_SUITE_AGENT, &rerrs, true);
        rstr = rerrs ? kag_json_stringify(rerrs) : NULL;
        CHECK(!rok && rstr && strstr(rstr, "agent.profile") != NULL,
              "F-05 restore readback catches agent.profile mismatch (%s)", rstr ? rstr : "");
        free(rstr);
        kag_json_free(rerrs);

        pthread_mutex_lock(&mb.mu);
        mb.refuse_profile_set = false;
        snprintf(mb.profile, sizeof(mb.profile), "%s", orig_st.profile);
        pthread_mutex_unlock(&mb.mu);
    }

    /* 9i. F-04: --no-restore emits restore.skipped=true, attempted=false, ok=false and still exits 0 */
    {
        char port_str[16];
        snprintf(port_str, sizeof(port_str), "%u", (unsigned int)mb.port);
        char json_out[128];
        snprintf(json_out, sizeof(json_out), "/tmp/kag-bench-norestore-%lu.json", (unsigned long)getpid());
        char *fake_argv[] = {
            (char *)"face-bench",
            (char *)"--host", (char *)"127.0.0.1",
            (char *)"--http-port", port_str,
            (char *)"--suites", (char *)"agent",
            (char *)"--quick",
            (char *)"--no-restore",
            (char *)"--timeout", (char *)"3.0",
            (char *)"--save", json_out,
            NULL
        };
        int e2e_argc = (int)(sizeof(fake_argv) / sizeof(fake_argv[0]) - 1);
        int e2e_rc = face_bench_main(e2e_argc, fake_argv);
        CHECK_EQ_INT(e2e_rc, 0, "F-04 --no-restore still exits 0 when suites pass");
        char errbuf[256] = {0};
        kag_json_t *saved = bench_load_json_file(json_out, errbuf, sizeof(errbuf));
        CHECK(saved != NULL, "F-04 loaded --no-restore JSON report");
        if (saved) {
            kag_json_t *ro = kag_json_get(saved, "restore");
            kag_json_t *sj = kag_json_get(saved, "summary");
            CHECK(kag_json_get_bool(ro, "skipped", false) &&
                  !kag_json_get_bool(ro, "attempted", true) &&
                  !kag_json_get_bool(ro, "ok", true) &&
                  !kag_json_get_bool(sj, "restore_ok", true) &&
                  kag_json_get_bool(sj, "restore_skipped", false),
                  "F-04 --no-restore reports skipped=true, attempted=false, ok=false");
            kag_json_free(saved);
        }
        (void)unlink(json_out);
    }

    /* 9j. F-10: Zero baseline in latency & draw_us reports NEW instead of PASS */
    {
        bench_thresholds_t th = BENCH_DEFAULT_THRESHOLDS;
        bench_cmp_result_t cr;
        memset(&cr, 0, sizeof(cr));
        kag_json_t *b0 = kag_json_parse_str("{\"p50_ms\":0.0,\"draw_us\":0}", NULL);
        kag_json_t *c1 = kag_json_parse_str("{\"p50_ms\":50.0,\"draw_us\":15000}", NULL);
        cmp_check_latency_j(&cr, &th, true, "net.test", b0, c1, "p50_ms", "rpc");
        cmp_check_draw_us_j(&cr, &th, "render.test", b0, c1, "draw_us");
        CHECK(cr.count == 2 &&
              strcmp(cr.rows[0].status, "NEW") == 0 &&
              strcmp(cr.rows[1].status, "NEW") == 0,
              "F-10 zero baseline latency & draw_us reported as NEW (got %s, %s)",
              cr.count > 0 ? cr.rows[0].status : "",
              cr.count > 1 ? cr.rows[1].status : "");
        bench_cmp_free(&cr);
        kag_json_free(b0);
        kag_json_free(c1);
    }

    mock_board_stop(&mb);
}

/* ============================================================================
 * 5. NLMS AEC ERLE, Percentile/Stats, and Atomic Save Helpers
 * ============================================================================ */

static void test_dsp_and_atomic_save(void) {
    printf("[test] NLMS AEC ERLE self-check, percentile/stats & kag_fs atomic save...\n");

    double erle_db = bench_nlms_aec_self_test_erle_db();
    CHECK(erle_db > 10.0, "NLMS AEC converges with ERLE > 10 dB (got %.2f dB)", erle_db);

    double samples[] = { 10.0, 20.0, 30.0, 40.0, 50.0 };
    kag_json_t *sum = bench_summarize_samples_ms(samples, 5);
    CHECK_EQ_INT(kag_json_get_int(sum, "count", 0), 5, "summary count=5");
    CHECK(fabs(kag_json_get_num(sum, "min_ms", 0.0) - 10.0) < 1e-6, "min_ms=10.0");
    CHECK(fabs(kag_json_get_num(sum, "p50_ms", 0.0) - 30.0) < 1e-6, "p50_ms=30.0");
    CHECK(fabs(kag_json_get_num(sum, "mean_ms", 0.0) - 30.0) < 1e-6, "mean_ms=30.0");
    CHECK(fabs(kag_json_get_num(sum, "max_ms", 0.0) - 50.0) < 1e-6, "max_ms=50.0");
    kag_json_free(sum);

    /* Atomic save into temp subdirectory */
    char dir_tmpl[128];
    snprintf(dir_tmpl, sizeof(dir_tmpl), "/tmp/kag-test-bench-%lu", (unsigned long)getpid());
    char out_path[256];
    snprintf(out_path, sizeof(out_path), "%s/sub/report.json", dir_tmpl);
    const char *payload = "{\"ok\":true}\n";
    char errbuf[256] = { 0 };
    int rc = bench_save_atomic(out_path, (const uint8_t *)payload, strlen(payload), errbuf, sizeof(errbuf));
    CHECK(rc == 0, "bench_save_atomic succeeded: %s", errbuf);

    uint8_t *rd = NULL;
    size_t rlen = 0;
    CHECK(kag_read_file(out_path, &rd, &rlen, 4096, NULL, 0) == 0, "read back saved file");
    CHECK(rd && rlen == strlen(payload) && memcmp(rd, payload, rlen) == 0, "saved content exact match");
    free(rd);

    /* Cleanup temp files */
    (void)unlink(out_path);
    char sub_dir[256];
    snprintf(sub_dir, sizeof(sub_dir), "%s/sub", dir_tmpl);
    (void)rmdir(sub_dir);
    (void)rmdir(dir_tmpl);
}

/* ============================================================================
 * 6. Real Compiled face-bench Binary CLI Tests (Case 10)
 * ============================================================================ */

static bool is_exec_file(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

static bool locate_face_bench_bin(int argc, char **argv, char *out, size_t cap) {
    if (argc >= 2 && is_exec_file(argv[1])) {
        snprintf(out, cap, "%s", argv[1]);
        return true;
    }
    const char *env_bin = getenv("FACE_BENCH_BIN");
    if (env_bin && is_exec_file(env_bin)) {
        snprintf(out, cap, "%s", env_bin);
        return true;
    }
    const char *kag_bin_dir = getenv("KAG_BIN_DIR");
    if (kag_bin_dir && kag_bin_dir[0]) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/face-bench", kag_bin_dir);
        if (is_exec_file(cand)) {
            snprintf(out, cap, "%s", cand);
            return true;
        }
    }
    /* Sibling of test_bench binary (works for /tmp, tools/bin, tools/bin/asan!) */
    if (argc >= 1 && argv[0]) {
        const char *sl = strrchr(argv[0], '/');
        if (sl) {
            size_t dlen = (size_t)(sl - argv[0]);
            char cand[PATH_MAX];
            if (dlen + 12 < sizeof(cand)) {
                snprintf(cand, sizeof(cand), "%.*s/face-bench", (int)dlen, argv[0]);
                if (is_exec_file(cand)) {
                    snprintf(out, cap, "%s", cand);
                    return true;
                }
            }
        }
    }
    static const char *const fallbacks[] = {
        "tools/bin/face-bench",
        "bin/face-bench",
        "tools/bin/asan/face-bench",
        "bin/asan/face-bench",
        "/tmp/face-bench",
    };
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
        if (is_exec_file(fallbacks[i])) {
            snprintf(out, cap, "%s", fallbacks[i]);
            return true;
        }
    }
    return false;
}

static int run_cli_capture(const char *const argv[], char **stdout_out, int *exit_code_out) {
    *stdout_out = NULL;
    *exit_code_out = -1;

    int pfd[2];
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        (void)dup2(pfd[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            (void)dup2(dn, STDERR_FILENO);
            if (dn > 2) close(dn);
        }
        close(pfd[0]);
        close(pfd[1]);
        execvp(argv[0], (char *const *)(uintptr_t)argv);
        _exit(127);
    }
    close(pfd[1]);

    bench_sb_t sb;
    bench_sb_init(&sb);
    char tmp[4096];
    while (true) {
        ssize_t r = read(pfd[0], tmp, sizeof(tmp));
        if (r > 0) {
            if (bench_sb_reserve(&sb, (size_t)r)) {
                memcpy(sb.data + sb.len, tmp, (size_t)r);
                sb.len += (size_t)r;
                sb.data[sb.len] = '\0';
            }
        } else if (r == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);

    int wstatus = 0;
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(wstatus)) *exit_code_out = WEXITSTATUS(wstatus);
    *stdout_out = bench_sb_detach(&sb);
    return 0;
}

static void test_cli_binary(int argc, char **argv) {
    printf("[test] real compiled face-bench binary CLI tests...\n");

    char bin_path[PATH_MAX];
    bool found = locate_face_bench_bin(argc, argv, bin_path, sizeof(bin_path));
    CHECK(found, "located compiled face-bench binary");
    if (!found) return;

    char m18_path[PATH_MAX];
    CHECK(find_repo_file("benchmarks/baseline-m18.json", m18_path, sizeof(m18_path)),
          "found benchmarks/baseline-m18.json for CLI test");

    /* 10a. --help */
    {
        const char *const av[] = { bin_path, "--help", NULL };
        char *out = NULL;
        int ec = -1;
        CHECK(run_cli_capture(av, &out, &ec) == 0, "exec face-bench --help");
        CHECK_EQ_INT(ec, 0, "face-bench --help exits 0");
        CHECK(out && strstr(out, "--host") != NULL, "--help lists --host");
        CHECK(out && strstr(out, "--port") != NULL, "--help lists --port");
        CHECK(out && strstr(out, "--suites") != NULL, "--help lists --suites");
        CHECK(out && strstr(out, "--strict-net") != NULL, "--help lists --strict-net");
        CHECK(out && strstr(out, "--markdown") != NULL, "--help lists --markdown");
        CHECK(out && strstr(out, "--no-restore") != NULL, "--help lists --no-restore");
        CHECK(out && strstr(out, "--timeout") != NULL, "--help lists --timeout");
        free(out);
    }

    /* 10b. --dry-run --compare benchmarks/baseline-m18.json --markdown */
    {
        const char *const av[] = {
            bin_path, "--dry-run", "--compare", m18_path, "--markdown", NULL
        };
        char *out = NULL;
        int ec = -1;
        CHECK(run_cli_capture(av, &out, &ec) == 0, "exec face-bench --dry-run --compare --markdown");
        CHECK_EQ_INT(ec, 0, "face-bench --dry-run --compare --markdown exits 0");
        char *perr = NULL;
        kag_json_t *j = out ? kag_json_parse_str(out, &perr) : NULL;
        CHECK(j != NULL && perr == NULL, "dry-run stdout is valid JSON: %s", perr ? perr : "");
        free(perr);
        if (j) {
            CHECK(kag_json_get_bool(j, "ok", false), "dry-run ok == true");
            CHECK(kag_json_get_bool(j, "dry_run", false), "dry-run dry_run == true");
            kag_json_t *sc = kag_json_get(j, "self_checks");
            CHECK(kag_json_get_bool(sc, "synthetic_jpeg_valid", false), "dry-run synthetic JPEG valid");
            CHECK_STREQ(kag_json_get_str(sc, "synthetic_vcaf_magic", ""), "VCAF", "dry-run VCAF magic");
            CHECK(kag_json_get_bool(sc, "silent_wav_valid", false), "dry-run silent WAV valid");
            CHECK_EQ_INT(kag_json_get_int(sc, "vcva_roundtrip_seq", 0), 1, "dry-run VCVA seq == 1");
            CHECK(kag_json_get_num(sc, "nlms_aec_erle_db", 0.0) > 10.0, "dry-run NLMS AEC ERLE > 10 dB");
            kag_json_t *cb = kag_json_get(j, "compare_baseline");
            CHECK_EQ_INT(kag_json_get_int(cb, "schema_version", 0), 1, "dry-run baseline schema_version == 1");
            CHECK_EQ_INT(kag_json_len(kag_json_get(cb, "suites_present")), 7, "dry-run baseline has 7 suites");
            kag_json_free(j);
        }
        free(out);
    }

    /* 10c. --dry-run with --quick --suites render,media --port 8080 --timeout 5 --no-restore */
    {
        const char *const av[] = {
            bin_path, "--dry-run", "--quick", "--suites", "render,media",
            "--host", "192.168.1.50", "--port", "8080", "--timeout", "5.0",
            "--no-restore", NULL
        };
        char *out = NULL;
        int ec = -1;
        CHECK(run_cli_capture(av, &out, &ec) == 0, "exec face-bench --dry-run --quick --suites");
        CHECK_EQ_INT(ec, 0, "face-bench --quick --suites exits 0");
        kag_json_t *j = out ? kag_json_parse_str(out, NULL) : NULL;
        CHECK(j != NULL, "parsed --quick dry-run JSON");
        if (j) {
            /* P2-20: RFC-1918 host in dry-run plan must be redacted. */
            CHECK_STREQ(kag_json_get_str(j, "host", ""), "redacted",
                        "P2-20 dry-run RFC-1918 host redacted");
            CHECK(strstr(out, "192.168.1.50") == NULL,
                  "P2-20 raw RFC-1918 host absent from dry-run stdout");
            CHECK_STREQ(kag_json_get_str(j, "mode", ""), "quick", "mode == quick");
            CHECK_EQ_INT(kag_json_get_int(kag_json_get(j, "ports"), "http", 0), 8080, "--port sets http=8080");
            CHECK_EQ_INT(kag_json_get_int(j, "voice_seconds", 0), 4, "quick voice_seconds == 4");
            kag_json_t *mx = kag_json_get(j, "planned_matrix");
            CHECK(kag_json_get_bool(kag_json_get(mx, "render"), "enabled", false), "render enabled");
            CHECK(kag_json_get_bool(kag_json_get(mx, "media"), "enabled", false), "media enabled");
            CHECK(!kag_json_get_bool(kag_json_get(mx, "net"), "enabled", true), "net disabled");
            kag_json_free(j);
        }
        free(out);
    }

    /* 10d. CLI errors return exit code 2 */
    {
        const char *const av1[] = { bin_path, "--suites", "invalid_suite", NULL };
        char *out = NULL;
        int ec = -1;
        CHECK(run_cli_capture(av1, &out, &ec) == 0, "exec invalid --suites");
        CHECK_EQ_INT(ec, 2, "invalid --suites exits 2");
        free(out);

        const char *const av2[] = { bin_path, "--totally-unknown-flag", NULL };
        out = NULL;
        ec = -1;
        CHECK(run_cli_capture(av2, &out, &ec) == 0, "exec unknown flag");
        CHECK_EQ_INT(ec, 2, "unknown flag exits 2");
        free(out);

        const char *const av3[] = { bin_path, "--dry-run", "--compare", "/nonexistent/baseline-xyz.json", NULL };
        out = NULL;
        ec = -1;
        CHECK(run_cli_capture(av3, &out, &ec) == 0, "exec nonexistent --compare");
        CHECK_EQ_INT(ec, 2, "nonexistent --compare exits 2");
        free(out);

        const char *const av4[] = { bin_path, "--dry-run", "--timeout", "1e30", NULL };
        out = NULL;
        ec = -1;
        CHECK(run_cli_capture(av4, &out, &ec) == 0, "exec overflow --timeout");
        CHECK_EQ_INT(ec, 2, "P2-04 overflow --timeout exits 2");
        free(out);
    }
}

int main(int argc, char **argv) {
    (void)signal(SIGPIPE, SIG_IGN);

    test_real_baselines();
    test_round2_regressions();
    test_scrub_secrets();
    test_mock_http_board();
    test_dsp_and_atomic_save();
    test_cli_binary(argc, argv);

    printf("\n=== test_bench summary: %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
