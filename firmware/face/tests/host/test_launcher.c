/*
 * Host unit tests for face_launcher (Kagamian OS 1024x600 app launcher)
 * and the closed HUD launcher pill. Compiled with -std=c99 -Wall -Wextra -Werror.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "face_hud.h"
#include "face_launcher.h"

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond, msg) do {                                   \
    g_checks++;                                                 \
    if (!(cond)) {                                              \
        g_failed++;                                             \
        fprintf(stderr, "FAIL [%d]: %s\n", __LINE__, (msg));    \
    }                                                           \
} while (0)

static int tile_cx(int slot, int w, int h)
{
    int x0, y0, x1, y1;
    if (!face_launcher_tile_rect(slot, w, h, &x0, &y0, &x1, &y1)) return -1;
    return (x0 + x1) / 2;
}

static int tile_cy(int slot, int w, int h)
{
    int x0, y0, x1, y1;
    if (!face_launcher_tile_rect(slot, w, h, &x0, &y0, &x1, &y1)) return -1;
    return (y0 + y1) / 2;
}

static void test_init_and_size(void)
{
    CHECK(sizeof(face_launcher_t) <= 32768u, "sizeof(face_launcher_t) <= 32768");

    face_launcher_t fl;
    face_launcher_init(&fl);
    CHECK(!fl.open, "init closed");
    CHECK(fl.page == 0, "init page 0");
    CHECK(fl.count == 12, "init 12 builtins");
    CHECK(face_launcher_page_count(&fl) == 1, "12 apps fit on one page");

    static const char *const ids[12] = {
        "ruview", "world", "canvas", "desk_look",
        "mirror", "mind", "scrapbook", "synth",
        "voice_chat", "screen_stream", "vision", "controls"
    };
    static const char *const labels[12] = {
        "RuView 3D", "Desk World", "Canvas", "Desk Look",
        "Mirror", "Glass Mind", "Scrapbook", "Ambient",
        "Voice Chat", "Live Stream", "Vision AI", "Controls"
    };
    static const face_launcher_kind_t kinds[12] = {
        FL_KIND_LOCAL, FL_KIND_LOCAL, FL_KIND_LOCAL, FL_KIND_HYBRID,
        FL_KIND_LOCAL, FL_KIND_HYBRID, FL_KIND_LOCAL, FL_KIND_LOCAL,
        FL_KIND_HOST, FL_KIND_HOST, FL_KIND_LOCAL, FL_KIND_LOCAL
    };
    static const face_launcher_icon_t icons[12] = {
        FL_ICON_RADAR, FL_ICON_WORLD, FL_ICON_CANVAS, FL_ICON_CAMERA,
        FL_ICON_MIRROR, FL_ICON_MIND, FL_ICON_PHOTO, FL_ICON_SYNTH,
        FL_ICON_MIC, FL_ICON_STREAM, FL_ICON_FACE, FL_ICON_SLIDERS
    };
    static const uint32_t colors[12] = {
        0x06B6D4u, 0x10B981u, 0xF59E0Bu, 0xEC4899u,
        0x38BDF8u, 0x8B5CF6u, 0xF97316u, 0x14B8A6u,
        0xEF4444u, 0x6366F1u, 0x22C55Eu, 0x64748Bu
    };
    for (int i = 0; i < 12; i++) {
        CHECK(fl.apps[i].used && fl.apps[i].builtin, "builtin slot used");
        CHECK(strcmp(fl.apps[i].id, ids[i]) == 0, "builtin id order");
        CHECK(strcmp(fl.apps[i].label, labels[i]) == 0, "builtin label");
        CHECK(fl.apps[i].kind == kinds[i], "builtin kind");
        CHECK(fl.apps[i].icon == icons[i], "builtin icon");
        CHECK(fl.apps[i].color_rgb == colors[i], "builtin color");
        CHECK(!fl.apps[i].running, "builtin not running");
        CHECK(face_launcher_find_app(&fl, ids[i]) == &fl.apps[i], "find builtin");
    }
}

static void test_upsert_remove(void)
{
    face_launcher_t fl;
    face_launcher_init(&fl);

    CHECK(!face_launcher_upsert_app(&fl, NULL, "X", NULL, FL_KIND_LOCAL,
                                    FL_ICON_BOLT, 0xFFFFFFu, false, false, false),
          "reject NULL id");
    CHECK(!face_launcher_upsert_app(&fl, "", "X", NULL, FL_KIND_LOCAL,
                                    FL_ICON_BOLT, 0xFFFFFFu, false, false, false),
          "reject empty id");
    CHECK(!face_launcher_upsert_app(&fl, "ruview", "Nope", NULL, FL_KIND_HOST,
                                    FL_ICON_BOLT, 0x111111u, true, true, false),
          "builtin update refused without flag");
    CHECK(strcmp(face_launcher_find_app(&fl, "ruview")->label, "RuView 3D") == 0,
          "builtin label unchanged");

    CHECK(face_launcher_upsert_app(&fl, "ruview", "Radar", "LIVE", FL_KIND_HYBRID,
                                   FL_ICON_RADAR, 0x06B6D4u, true, true, true),
          "builtin update allowed");
    CHECK(strcmp(fl.apps[0].label, "Radar") == 0, "builtin label updated");
    CHECK(strcmp(fl.apps[0].badge, "LIVE") == 0, "builtin badge updated");
    CHECK(fl.apps[0].running, "builtin running updated");
    CHECK(fl.apps[0].builtin, "builtin flag preserved");

    CHECK(face_launcher_upsert_app(&fl, "notes", "Notes", "NEW", FL_KIND_LOCAL,
                                   FL_ICON_TERMINAL, 0xA78BFAu, false, false, false),
          "add dynamic app 13");
    CHECK(fl.count == 13, "count 13");
    CHECK(!fl.apps[12].builtin, "dynamic not builtin");
    CHECK(face_launcher_page_count(&fl) == 2, "13 apps need 2 pages");

    CHECK(face_launcher_upsert_app(&fl, "notes", NULL, "OK", FL_KIND_HOST,
                                   FL_ICON_BELL, 0xF472B6u, true, true, false),
          "update dynamic keeps NULL label");
    CHECK(strcmp(fl.apps[12].label, "Notes") == 0, "NULL label leaves previous");
    CHECK(strcmp(fl.apps[12].badge, "OK") == 0, "badge updated");
    CHECK(fl.apps[12].kind == FL_KIND_HOST, "kind updated");
    CHECK(fl.apps[12].icon == FL_ICON_BELL, "icon updated");
    CHECK(fl.apps[12].running, "running updated");

    CHECK(face_launcher_upsert_app(&fl, "a14", "A14", NULL, FL_KIND_LOCAL,
                                   FL_ICON_SPARKLE, 0x22D3EEu, false, false, false),
          "add 14");
    CHECK(face_launcher_upsert_app(&fl, "a15", "A15", NULL, FL_KIND_LOCAL,
                                   FL_ICON_SPARKLE, 0x22D3EEu, false, false, false),
          "add 15");
    CHECK(face_launcher_upsert_app(&fl, "a16", "A16", NULL, FL_KIND_LOCAL,
                                   FL_ICON_SPARKLE, 0x22D3EEu, false, false, false),
          "add 16");
    CHECK(fl.count == 16, "count max 16");
    CHECK(!face_launcher_upsert_app(&fl, "a17", "A17", NULL, FL_KIND_LOCAL,
                                    FL_ICON_SPARKLE, 0x22D3EEu, false, false, false),
          "17th app rejected");
    CHECK(fl.count == 16, "count stays 16");

    CHECK(!face_launcher_remove_app(&fl, "world"), "refuse remove builtin");
    CHECK(fl.count == 16, "builtin still present");
    CHECK(face_launcher_remove_app(&fl, "notes"), "remove dynamic");
    CHECK(fl.count == 15, "count after remove");
    CHECK(face_launcher_find_app(&fl, "notes") == NULL, "removed id gone");
    CHECK(strcmp(fl.apps[12].id, "a14") == 0, "array compacted");
    CHECK(!face_launcher_remove_app(&fl, "missing"), "remove missing fails");

    face_launcher_set_running(&fl, "canvas", true, "REC");
    CHECK(fl.apps[2].running, "set_running true");
    CHECK(strcmp(fl.apps[2].badge, "REC") == 0, "set_running badge");
    face_launcher_set_running(&fl, "canvas", false, NULL);
    CHECK(!fl.apps[2].running, "set_running false");
    CHECK(strcmp(fl.apps[2].badge, "REC") == 0, "NULL badge leaves previous");
}

static void test_host_tick_parse(void)
{
    face_launcher_t fl;
    face_launcher_init(&fl);

    face_launcher_set_host_heartbeat(&fl, "desk-host", 1000u);
    CHECK(fl.host_connected, "heartbeat connects");
    CHECK(strcmp(fl.host_name, "desk-host") == 0, "host name stored");
    face_launcher_tick(&fl, 16u, 1000u + 25000u);
    CHECK(fl.host_connected, "still live at 25000 ms");
    face_launcher_tick(&fl, 16u, 1000u + 25001u);
    CHECK(!fl.host_connected, "expires after 25 s");
    CHECK(fl.anim_ms == 32u, "anim_ms advanced twice");

    /* Wraparound-safe expiry: last near UINT32_MAX. */
    face_launcher_set_host_heartbeat(&fl, "wrap", 0xFFFFFF00u);
    CHECK(fl.host_connected, "wrap heartbeat");
    face_launcher_tick(&fl, 1u, 0xFFFFFF00u + 25000u);
    CHECK(fl.host_connected, "wrap still live at 25000");
    face_launcher_tick(&fl, 1u, 0xFFFFFF00u + 25001u);
    CHECK(!fl.host_connected, "wrap expires after 25 s");

    face_launcher_set_status(&fl, "Hello", 5000u, 1000u);
    CHECK(strcmp(fl.status_msg, "Hello") == 0, "status set");
    face_launcher_tick(&fl, 1u, 5999u);
    CHECK(strcmp(fl.status_msg, "Hello") == 0, "status still live");
    face_launcher_tick(&fl, 1u, 6000u);
    CHECK(fl.status_msg[0] == '\0', "status expired");

    CHECK(face_launcher_parse_icon("radar") == FL_ICON_RADAR, "parse radar");
    CHECK(face_launcher_parse_icon("WORLD") == FL_ICON_WORLD, "parse WORLD");
    CHECK(face_launcher_parse_icon("bolt") == FL_ICON_BOLT, "parse bolt");
    CHECK(face_launcher_parse_icon("nope") == FL_ICON_SPARKLE, "unknown icon -> sparkle");
    CHECK(strcmp(face_launcher_icon_name(FL_ICON_CAMERA), "camera") == 0, "icon name camera");
    CHECK(strcmp(face_launcher_icon_name(FL_ICON_TERMINAL), "terminal") == 0, "icon name terminal");
    for (int i = 0; i <= (int)FL_ICON_BOLT; i++) {
        const char *nm = face_launcher_icon_name((face_launcher_icon_t)i);
        CHECK(face_launcher_parse_icon(nm) == (face_launcher_icon_t)i, "icon roundtrip");
    }
    CHECK(face_launcher_parse_kind("host") == FL_KIND_HOST, "parse host");
    CHECK(face_launcher_parse_kind("HYBRID") == FL_KIND_HYBRID, "parse HYBRID");
    CHECK(face_launcher_parse_kind("local") == FL_KIND_LOCAL, "parse local");
    CHECK(strcmp(face_launcher_kind_name(FL_KIND_HOST), "host") == 0, "kind name host");
    CHECK(strcmp(face_launcher_kind_name(FL_KIND_HYBRID), "hybrid") == 0, "kind name hybrid");
}

static void test_paging_touch_json_draw(void)
{
    const int w = 1024, h = 600;
    face_launcher_t fl;
    face_launcher_init(&fl);

    int x0, y0, x1, y1;
    CHECK(face_launcher_tile_rect(0, w, h, &x0, &y0, &x1, &y1), "tile 0 rect");
    CHECK(x1 > x0 && y1 > y0, "tile 0 non-empty");
    CHECK(y0 >= 68 && y1 <= 516, "tile 0 in grid band");
    CHECK(face_launcher_tile_rect(11, w, h, &x0, &y0, &x1, &y1), "tile 11 rect");
    CHECK(!face_launcher_tile_rect(12, w, h, &x0, &y0, &x1, &y1), "slot 12 invalid");
    CHECK(!face_launcher_tile_rect(-1, w, h, &x0, &y0, &x1, &y1), "slot -1 invalid");

    /* Closed launcher ignores taps. */
    face_launcher_touch_t t = face_launcher_touch(&fl, w, h, 100, 100, true);
    CHECK(!t.consumed && t.act == FL_ACT_NONE, "closed touch not consumed");

    face_launcher_set_open(&fl, true);
    t = face_launcher_touch(&fl, w, h, 100, 100, false);
    CHECK(t.consumed && t.act == FL_ACT_NONE, "open drag consumed without action");

    t = face_launcher_touch(&fl, w, h, tile_cx(0, w, h), tile_cy(0, w, h), true);
    CHECK(t.consumed && t.act == FL_ACT_LAUNCH, "tile 0 launches");
    CHECK(strcmp(t.app_id, "ruview") == 0, "tile 0 id");
    CHECK(strcmp(t.label, "RuView 3D") == 0, "tile 0 label");
    CHECK(t.kind == FL_KIND_LOCAL, "tile 0 kind");

    t = face_launcher_touch(&fl, w, h, tile_cx(8, w, h), tile_cy(8, w, h), true);
    CHECK(t.act == FL_ACT_LAUNCH && strcmp(t.app_id, "voice_chat") == 0, "tile 8 voice_chat");
    CHECK(t.kind == FL_KIND_HOST, "voice_chat is HOST");

    t = face_launcher_touch(&fl, w, h, 960, 30, true);
    CHECK(t.consumed && t.act == FL_ACT_CLOSE, "CLOSE button");
    t = face_launcher_touch(&fl, w, h, 70, 558, true);
    CHECK(t.consumed && t.act == FL_ACT_CLOSE, "FACE button closes");
    t = face_launcher_touch(&fl, w, h, 960, 558, true);
    CHECK(t.consumed && t.act == FL_ACT_SLEEP, "SLEEP button");
    t = face_launcher_touch(&fl, w, h, 170, 558, true);
    CHECK(t.consumed && t.act == FL_ACT_NONE, "no page buttons on single page");

    CHECK(face_launcher_upsert_app(&fl, "notes", "Notes", NULL, FL_KIND_LOCAL,
                                   FL_ICON_TERMINAL, 0xA78BFAu, false, false, false),
          "add 13th app for paging");
    CHECK(face_launcher_page_count(&fl) == 2, "page_count 2");
    face_launcher_set_page(&fl, 9);
    CHECK(fl.page == 1, "set_page clamps to last page");
    face_launcher_set_page(&fl, 0);
    CHECK(fl.page == 0, "set_page 0");

    t = face_launcher_touch(&fl, w, h, 230, 558, true);
    CHECK(t.act == FL_ACT_NEXT_PAGE, "NEXT page");
    CHECK(fl.page == 1, "page advanced");
    t = face_launcher_touch(&fl, w, h, tile_cx(0, w, h), tile_cy(0, w, h), true);
    CHECK(t.act == FL_ACT_LAUNCH && strcmp(t.app_id, "notes") == 0, "page 2 tile 0 is notes");
    t = face_launcher_touch(&fl, w, h, tile_cx(1, w, h), tile_cy(1, w, h), true);
    CHECK(t.act == FL_ACT_NONE && t.consumed, "empty slot consumed");

    t = face_launcher_touch(&fl, w, h, 170, 558, true);
    CHECK(t.act == FL_ACT_PREV_PAGE, "PREV page");
    CHECK(fl.page == 0, "page back to 0");

    /* JSON */
    snprintf(fl.time_str, sizeof(fl.time_str), "13:27");
    face_launcher_set_host_heartbeat(&fl, "host\"one", 10u);
    face_launcher_set_status(&fl, "say \"hi\"", 10u, 5000u);
    char json[8192];
    const int jn = face_launcher_status_json(&fl, json, sizeof(json));
    CHECK(jn > 40, "json length");
    CHECK(json[0] == '{' && json[jn - 1] == '}', "json object braces");
    CHECK(strstr(json, "\"apps\":[") != NULL, "json apps array");
    CHECK(strstr(json, "\"id\":\"ruview\"") != NULL, "json contains ruview");
    CHECK(strstr(json, "host\\\"one") != NULL, "json escaped host quote");
    CHECK(strstr(json, "say \\\"hi\\\"") != NULL, "json escaped status quote");
    CHECK(strstr(json, "\"kind\":\"hybrid\"") != NULL, "json hybrid kind");
    char tiny[8];
    CHECK(face_launcher_status_json(&fl, tiny, sizeof(tiny)) < 0, "tiny json buffer fails");
    CHECK(face_launcher_status_json(NULL, json, sizeof(json)) < 0, "NULL fl json fails");

    /* Full 1024x600 draw with canaries. */
    const size_t px = (size_t)w * (size_t)h;
    uint16_t *raw = (uint16_t *)malloc((px + 64u) * sizeof(uint16_t));
    CHECK(raw != NULL, "alloc framebuffer");
    if (raw == NULL) return;
    for (size_t i = 0; i < px + 64u; i++) raw[i] = 0xA5A5u;
    uint16_t *fb = raw + 32;
    fl.wifi_connected = true;
    fl.wifi_bars = 3;
    face_launcher_set_running(&fl, "canvas", true, "REC");
    face_launcher_draw(&fl, fb, w, h);

    int canary_ok = 1;
    for (int i = 0; i < 32; i++) {
        if (raw[i] != 0xA5A5u || raw[32 + px + (size_t)i] != 0xA5A5u) canary_ok = 0;
    }
    CHECK(canary_ok, "draw wrote no OOB canaries");

    uint8_t seen[8192];
    memset(seen, 0, sizeof(seen));
    int uniq = 0;
    int nonzero = 0;
    const uint16_t bg565 = (uint16_t)(((0x08 & 0xF8) << 8) | ((0x0D & 0xFC) << 3) | (0x1A >> 3));
    int bg_count = 0;
    for (size_t i = 0; i < px; i++) {
        const uint16_t c = fb[i];
        if (c != 0) nonzero++;
        if (c == bg565) bg_count++;
        const unsigned idx = (unsigned)c >> 3;
        const unsigned bit = 1u << (c & 7u);
        if ((seen[idx] & bit) == 0) {
            seen[idx] |= (uint8_t)bit;
            uniq++;
        }
    }
    CHECK(nonzero > 1000, "draw is non-blank");
    CHECK(uniq >= 12, "draw uses distinct colors");
    CHECK(bg_count > 1000, "midnight background present");

    /* Closed draw must not paint. */
    face_launcher_set_open(&fl, false);
    memset(fb, 0, px * sizeof(uint16_t));
    face_launcher_draw(&fl, fb, w, h);
    int still_zero = 1;
    for (size_t i = 0; i < px; i++) {
        if (fb[i] != 0) still_zero = 0;
    }
    CHECK(still_zero, "closed draw leaves framebuffer");

    /* Tiny / NULL surfaces must not crash. */
    uint16_t tiny_fb[4] = { 0, 0, 0, 0 };
    face_launcher_set_open(&fl, true);
    face_launcher_draw(&fl, tiny_fb, 2, 2);
    face_launcher_draw(&fl, NULL, w, h);
    face_launcher_draw(NULL, fb, w, h);

    free(raw);
}

static void test_hud_launcher_pill(void)
{
    const int w = 1024, h = 600;
    face_hud_state_t st;
    memset(&st, 0, sizeof(st));
    st.open = false;
    st.bg_rgb = 0x0F172Au;
    st.border_rgb = 0x38BDF8u;
    st.fg_rgb = 0xF8FAFCu;
    st.accent_rgb = 0x38BDF8u;

    /* Layout: ax 838..894, wifi 902..944, gear 952..1010, y 14..56. */
    const int ax0 = 838, ax1 = 894, ay0 = 14, ay1 = 56;
    face_hud_result_t r = face_hud_touch(w, h, &st, (ax0 + ax1) / 2, (ay0 + ay1) / 2, true,
                                         (ax0 + ax1) / 2, (ay0 + ay1) / 2);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_LAUNCHER, "launcher pill hit");

    r = face_hud_touch(w, h, &st, 920, 35, true, 920, 35);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_OPEN, "wifi pill still opens HUD");
    r = face_hud_touch(w, h, &st, 985, 35, true, 985, 35);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_OPEN, "gear pill still opens HUD");
    r = face_hud_touch(w, h, &st, 512, 300, true, 512, 300);
    CHECK(!r.consumed && r.kind == FACE_HUD_ACT_NONE, "center tap still ignored");

    const size_t px = (size_t)w * (size_t)h;
    uint16_t *fb_a = (uint16_t *)calloc(px, sizeof(uint16_t));
    uint16_t *fb_b = (uint16_t *)calloc(px, sizeof(uint16_t));
    CHECK(fb_a && fb_b, "alloc hud framebuffers");
    if (!fb_a || !fb_b) {
        free(fb_a);
        free(fb_b);
        return;
    }

    face_rect_t d0 = face_hud_draw(fb_a, w, h, &st);
    CHECK(d0.valid && d0.x0 <= ax0 - 2, "dirty rect covers launcher pill");
    CHECK(d0.x1 >= 1010 && d0.y0 <= 14 && d0.y1 >= 56, "dirty rect covers gear pill");

    int painted = 0;
    for (int y = ay0; y < ay1; y++) {
        for (int x = ax0; x < ax1; x++) {
            if (fb_a[(size_t)y * (size_t)w + (size_t)x] != 0) painted++;
        }
    }
    CHECK(painted > 40, "launcher pill draws pixels");

    st.host_connected = true;
    face_hud_draw(fb_b, w, h, &st);
    CHECK(memcmp(fb_a, fb_b, px * sizeof(uint16_t)) != 0, "host_connected changes pill pixels");

    /* Open HUD card layout remains hittable. */
    st.open = true;
    r = face_hud_touch(w, h, &st, 40, 300, true, 40, 300);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_CLOSE, "open HUD outside tap still closes");

    free(fb_a);
    free(fb_b);
}

static void test_controls_page(void)
{
    const int w = 1024;
    const int h = 600;
    const size_t px = (size_t)w * (size_t)h;
    uint16_t *fb_a = calloc(px, sizeof(uint16_t));
    uint16_t *fb_b = calloc(px, sizeof(uint16_t));
    CHECK(fb_a != NULL && fb_b != NULL, "alloc controls page fbs");

    face_hud_state_t st;
    memset(&st, 0, sizeof(st));
    st.open = true;
    st.brightness = 50;
    st.volume = 60;
    st.timeout_s = 300u;
    st.net_wifi_connected = true;
    st.net_wifi_bars = 3;
    st.net_rssi = -52;
    snprintf(st.net_ssid, sizeof(st.net_ssid), "TestNet");
    snprintf(st.time_str, sizeof(st.time_str), "18:30");
    snprintf(st.status_str, sizeof(st.status_str), "Neon Fox");
    snprintf(st.fw_version, sizeof(st.fw_version), "1.4.0");
    st.free_psram_kb = 25250u;
    st.free_internal_kb = 148u;
    st.c6_csi_ready = true;

    /* NULL / tiny guards must not crash or write. */
    face_hud_page_draw(NULL, w, h, &st);
    face_hud_page_draw(fb_a, w, h, NULL);
    face_hud_page_draw(fb_a, 100, 80, &st);
    CHECK(fb_a[0] == 0, "tiny controls draw no-op");

    face_hud_page_draw(fb_a, w, h, &st);
    CHECK(fb_a[0] != 0, "controls page paints opaque header");
    CHECK(fb_a[(size_t)400 * (size_t)w + 584] != 0, "controls page paints opaque backdrop gap");

    st.clock_overlay = true;
    st.vision_enabled = true;
    st.idle_world = true;
    st.synth_active = true;
    st.from_launcher = true;
    face_hud_page_draw(fb_b, w, h, &st);
    CHECK(memcmp(fb_a, fb_b, px * sizeof(uint16_t)) != 0, "controls toggles change framebuffer");

    /* Closed state must not consume touches. */
    st.open = false;
    face_hud_result_t r = face_hud_page_touch(w, h, &st, 500, 300, true, 500, 300);
    CHECK(!r.consumed && r.kind == FACE_HUD_ACT_NONE, "closed controls page ignores touch");

    st.open = true;
    st.brightness = 50;
    st.volume = 60;

    /* Empty space tap must stay open (consumed, NONE). */
    r = face_hud_page_touch(w, h, &st, 584, 300, true, 584, 300);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_NONE, "empty gap does not dismiss controls page");

    /* Top-right close and bottom DONE return CLOSE. */
    r = face_hud_page_touch(w, h, &st, 938, 32, true, 938, 32);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_CLOSE, "header close button closes controls");
    r = face_hud_page_touch(w, h, &st, 916, 563, true, 916, 563);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_CLOSE, "dock DONE button closes controls");

    /* Brightness / volume +/- buttons & drag clamping. */
    r = face_hud_page_touch(w, h, &st, 75, 179, true, 75, 179);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value == 40, "brightness minus -10");
    r = face_hud_page_touch(w, h, &st, 523, 179, true, 523, 179);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value == 60, "brightness plus +10");
    r = face_hud_page_touch(w, h, &st, 299, 179, false, 200, 179);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value >= 50 && r.value <= 55, "brightness drag mid");
    r = face_hud_page_touch(w, h, &st, 0, 179, false, 200, 179);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value == 5, "brightness drag clamps min 5");
    r = face_hud_page_touch(w, h, &st, 900, 179, false, 200, 179);
    CHECK(r.kind == FACE_HUD_ACT_BRIGHTNESS && r.value == 100, "brightness drag clamps max 100");

    r = face_hud_page_touch(w, h, &st, 75, 289, true, 75, 289);
    CHECK(r.kind == FACE_HUD_ACT_VOLUME && r.value == 50, "volume minus -10");
    r = face_hud_page_touch(w, h, &st, 523, 289, true, 523, 289);
    CHECK(r.kind == FACE_HUD_ACT_VOLUME && r.value == 70, "volume plus +10");
    r = face_hud_page_touch(w, h, &st, 0, 289, false, 250, 289);
    CHECK(r.kind == FACE_HUD_ACT_VOLUME && r.value == 0, "volume drag clamps min 0");
    r = face_hud_page_touch(w, h, &st, 900, 289, false, 250, 289);
    CHECK(r.kind == FACE_HUD_ACT_VOLUME && r.value == 100, "volume drag clamps max 100");

    /* Idle mode pill + all 5 timeout pills. */
    r = face_hud_page_touch(w, h, &st, 465, 376, true, 465, 376);
    CHECK(r.kind == FACE_HUD_ACT_IDLE_MODE_TOGGLE, "idle mode pill toggles");
    static const int k_exp_to[5] = { 60, 300, 900, 1800, 0 };
    for (int i = 0; i < 5; i++) {
        const int tx = 46 + i * 103 + 46;
        r = face_hud_page_touch(w, h, &st, tx, 437, true, tx, 437);
        CHECK(r.kind == FACE_HUD_ACT_TIMEOUT && r.value == k_exp_to[i], "timeout pill value");
    }

    /* 2x2 quick toggles. */
    r = face_hud_page_touch(w, h, &st, 703, 169, true, 703, 169);
    CHECK(r.kind == FACE_HUD_ACT_SOUND_TOGGLE, "toggle auto sound");
    r = face_hud_page_touch(w, h, &st, 890, 169, true, 890, 169);
    CHECK(r.kind == FACE_HUD_ACT_CLOCK_TOGGLE, "toggle clock bar");
    r = face_hud_page_touch(w, h, &st, 703, 275, true, 703, 275);
    CHECK(r.kind == FACE_HUD_ACT_NIGHT_TOGGLE, "toggle night dim");
    r = face_hud_page_touch(w, h, &st, 890, 275, true, 890, 275);
    CHECK(r.kind == FACE_HUD_ACT_VISION_TOGGLE, "toggle vision ai");

    /* Bottom dock buttons. */
    r = face_hud_page_touch(w, h, &st, 124, 563, true, 124, 563);
    CHECK(r.kind == FACE_HUD_ACT_LAUNCHER, "dock app launcher");
    r = face_hud_page_touch(w, h, &st, 328, 563, true, 328, 563);
    CHECK(r.kind == FACE_HUD_ACT_MIRROR, "dock mirror");
    r = face_hud_page_touch(w, h, &st, 530, 563, true, 530, 563);
    CHECK(r.kind == FACE_HUD_ACT_SYNTH_TOGGLE, "dock ambient toggle");
    r = face_hud_page_touch(w, h, &st, 730, 563, true, 730, 563);
    CHECK(r.kind == FACE_HUD_ACT_SLEEP_NOW, "dock sleep now");

    free(fb_a);
    free(fb_b);
}

static void test_battery_ui(void)
{
    const int w = 1024;
    const int h = 600;
    const size_t px = (size_t)w * (size_t)h;
    uint16_t *fb_a = calloc(px, sizeof(uint16_t));
    uint16_t *fb_b = calloc(px, sizeof(uint16_t));
    CHECK(fb_a != NULL && fb_b != NULL, "alloc battery ui fbs");

    /* Closed HUD pill stays unchanged when battery_present == false, expands when true. */
    face_hud_state_t st;
    memset(&st, 0, sizeof(st));
    st.open = false;
    st.net_wifi_connected = true;
    st.net_wifi_bars = 3;
    face_rect_t d0 = face_hud_draw(fb_a, w, h, &st);
    CHECK(d0.valid, "hud closed dirty rect valid");

    st.battery_present = true;
    st.battery_pct = 84;
    st.battery_mv = 4020;
    face_rect_t d1 = face_hud_draw(fb_b, w, h, &st);
    CHECK(d1.valid && d1.x0 < d0.x0, "battery pill expands hud dirty rect leftward");
    CHECK(memcmp(fb_a, fb_b, px * sizeof(uint16_t)) != 0, "battery pill changes hud pixels");

    face_hud_result_t r = face_hud_touch(w, h, &st, d1.x0 + 20, 35, true, d1.x0 + 20, 35);
    CHECK(r.consumed && r.kind == FACE_HUD_ACT_OPEN, "tapping battery pill opens controls");

    /* Controls page header battery pill renders cleanly. */
    st.open = true;
    st.battery_present = false;
    memset(fb_a, 0, px * sizeof(uint16_t));
    memset(fb_b, 0, px * sizeof(uint16_t));
    face_hud_page_draw(fb_a, w, h, &st);
    st.battery_present = true;
    st.battery_charging = true;
    face_hud_page_draw(fb_b, w, h, &st);
    CHECK(memcmp(fb_a, fb_b, px * sizeof(uint16_t)) != 0, "controls header shows battery pill");

    /* Launcher header battery indicator renders cleanly. */
    face_launcher_t fl;
    face_launcher_init(&fl);
    fl.open = true;
    fl.wifi_connected = true;
    fl.wifi_bars = 3;
    memset(fb_a, 0, px * sizeof(uint16_t));
    memset(fb_b, 0, px * sizeof(uint16_t));
    face_launcher_draw(&fl, fb_a, w, h);
    fl.battery_present = true;
    fl.battery_pct = 72;
    fl.battery_mv = 3920;
    face_launcher_draw(&fl, fb_b, w, h);
    CHECK(memcmp(fb_a, fb_b, px * sizeof(uint16_t)) != 0, "launcher header shows battery");

    free(fb_a);
    free(fb_b);
}

int main(void)
{
    printf("sizeof(face_launcher_t) = %zu bytes\n", sizeof(face_launcher_t));
    test_init_and_size();
    test_upsert_remove();
    test_host_tick_parse();
    test_paging_touch_json_draw();
    test_hud_launcher_pill();
    test_controls_page();
    test_battery_ui();
    printf("test_launcher: %d checks, %d failed\n", g_checks, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
