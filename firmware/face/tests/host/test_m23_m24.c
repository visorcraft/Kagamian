/*
 * Standalone host test suite for M23 (face_mind) and M24 (face_canvas).
 *
 * Build & run:
 *   cc -O2 -std=c99 -Wall -Wextra -Werror -Wshadow \
 *      -I../../components/face_text/include \
 *      -I../../components/face_mind/include \
 *      -I../../components/face_canvas/include \
 *      test_m23_m24.c \
 *      ../../components/face_text/face_text.c \
 *      ../../components/face_mind/face_mind.c \
 *      ../../components/face_canvas/face_canvas.c -lm -o /tmp/test_m23_m24
 *
 * Also verified under -fsanitize=address,undefined!
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "face_canvas.h"
#include "face_mind.h"
#include "face_text.h"

static int s_checks;
static int s_failures;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (cond) {                                                                      \
            s_checks++;                                                                  \
        } else {                                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            s_failures++;                                                                \
        }                                                                                \
    } while (0)

/* Minimal strict recursive-descent JSON syntax validator (RFC 8259 subset) */
typedef struct {
    const char *p;
} json_cur_t;

static void json_skip_ws(json_cur_t *cur)
{
    while (*cur->p == ' ' || *cur->p == '\t' || *cur->p == '\r' || *cur->p == '\n') {
        cur->p++;
    }
}

static bool json_parse_value(json_cur_t *cur);

static bool json_parse_string(json_cur_t *cur)
{
    if (*cur->p != '"') return false;
    cur->p++;
    while (*cur->p != '\0') {
        const unsigned char c = (unsigned char)*cur->p++;
        if (c == '"') return true;
        if (c < 0x20u) return false; /* unescaped control char forbidden */
        if (c == '\\') {
            const char esc = *cur->p++;
            if (esc == '"' || esc == '\\' || esc == '/' || esc == 'b' ||
                esc == 'f' || esc == 'n' || esc == 'r' || esc == 't') {
                continue;
            }
            if (esc == 'u') {
                for (int i = 0; i < 4; i++) {
                    const char h = *cur->p++;
                    const bool is_hex = (h >= '0' && h <= '9') ||
                                        (h >= 'a' && h <= 'f') ||
                                        (h >= 'A' && h <= 'F');
                    if (!is_hex) return false;
                }
                continue;
            }
            return false;
        }
    }
    return false;
}

static bool json_parse_number(json_cur_t *cur)
{
    if (*cur->p == '-') cur->p++;
    if (*cur->p < '0' || *cur->p > '9') return false;
    while (*cur->p >= '0' && *cur->p <= '9') cur->p++;
    if (*cur->p == '.') {
        cur->p++;
        if (*cur->p < '0' || *cur->p > '9') return false;
        while (*cur->p >= '0' && *cur->p <= '9') cur->p++;
    }
    return true;
}

static bool json_parse_array(json_cur_t *cur)
{
    if (*cur->p != '[') return false;
    cur->p++;
    json_skip_ws(cur);
    if (*cur->p == ']') {
        cur->p++;
        return true;
    }
    for (;;) {
        json_skip_ws(cur);
        if (!json_parse_value(cur)) return false;
        json_skip_ws(cur);
        if (*cur->p == ',') {
            cur->p++;
            continue;
        }
        if (*cur->p == ']') {
            cur->p++;
            return true;
        }
        return false;
    }
}

static bool json_parse_object(json_cur_t *cur)
{
    if (*cur->p != '{') return false;
    cur->p++;
    json_skip_ws(cur);
    if (*cur->p == '}') {
        cur->p++;
        return true;
    }
    for (;;) {
        json_skip_ws(cur);
        if (!json_parse_string(cur)) return false;
        json_skip_ws(cur);
        if (*cur->p != ':') return false;
        cur->p++;
        json_skip_ws(cur);
        if (!json_parse_value(cur)) return false;
        json_skip_ws(cur);
        if (*cur->p == ',') {
            cur->p++;
            continue;
        }
        if (*cur->p == '}') {
            cur->p++;
            return true;
        }
        return false;
    }
}

static bool json_parse_value(json_cur_t *cur)
{
    json_skip_ws(cur);
    if (*cur->p == '{') return json_parse_object(cur);
    if (*cur->p == '[') return json_parse_array(cur);
    if (*cur->p == '"') return json_parse_string(cur);
    if (*cur->p == '-' || (*cur->p >= '0' && *cur->p <= '9')) return json_parse_number(cur);
    if (strncmp(cur->p, "true", 4) == 0) { cur->p += 4; return true; }
    if (strncmp(cur->p, "false", 5) == 0) { cur->p += 5; return true; }
    if (strncmp(cur->p, "null", 4) == 0) { cur->p += 4; return true; }
    return false;
}

static bool json_is_valid(const char *str)
{
    if (str == NULL) return false;
    json_cur_t cur = { str };
    if (!json_parse_value(&cur)) return false;
    json_skip_ws(&cur);
    return *cur.p == '\0';
}

static size_t count_diff_pixels(const uint16_t *a, const uint16_t *b, size_t n)
{
    size_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) diff++;
    }
    return diff;
}

static size_t count_non_value_pixels(const uint16_t *fb, size_t n, uint16_t val)
{
    size_t cnt = 0;
    for (size_t i = 0; i < n; i++) {
        if (fb[i] != val) cnt++;
    }
    return cnt;
}

/* =========================================================================
 * M23: face_mind tests
 * ========================================================================= */

static void test_mind_converters_and_init(void)
{
    CHECK(face_mind_mode_from_name("none") == FACE_MIND_OFF);
    CHECK(face_mind_mode_from_name("MIND") == FACE_MIND_MIND);
    CHECK(face_mind_mode_from_name("swarm") == FACE_MIND_SWARM);
    CHECK(face_mind_mode_from_name(NULL) == FACE_MIND_OFF);
    CHECK(strcmp(face_mind_mode_name(FACE_MIND_OFF), "none") == 0);
    CHECK(strcmp(face_mind_mode_name(FACE_MIND_MIND), "mind") == 0);
    CHECK(strcmp(face_mind_mode_name(FACE_MIND_SWARM), "swarm") == 0);

    CHECK(face_mind_node_kind_from_name("root") == FACE_MIND_KIND_ROOT);
    CHECK(face_mind_node_kind_from_name("file") == FACE_MIND_KIND_FILE);
    CHECK(face_mind_node_kind_from_name("idea") == FACE_MIND_KIND_IDEA);
    CHECK(face_mind_node_kind_from_name("hypothesis") == FACE_MIND_KIND_HYPOTHESIS);
    CHECK(face_mind_node_kind_from_name("finding") == FACE_MIND_KIND_FINDING);
    CHECK(face_mind_node_kind_from_name("deadend") == FACE_MIND_KIND_DEADEND);
    CHECK(face_mind_node_kind_from_name("agent") == FACE_MIND_KIND_AGENT);
    CHECK(strcmp(face_mind_node_kind_name(FACE_MIND_KIND_HYPOTHESIS), "hypothesis") == 0);

    CHECK(face_mind_node_state_from_name("active") == FACE_MIND_STATE_ACTIVE);
    CHECK(face_mind_node_state_from_name("done") == FACE_MIND_STATE_DONE);
    CHECK(face_mind_node_state_from_name("dim") == FACE_MIND_STATE_DIM);
    CHECK(face_mind_node_state_from_name("pinned") == FACE_MIND_STATE_PINNED);
    CHECK(face_mind_node_state_from_name("alert") == FACE_MIND_STATE_ALERT);
    CHECK(face_mind_node_state_from_name("working") == FACE_MIND_STATE_WORKING);
    CHECK(face_mind_node_state_from_name("waiting") == FACE_MIND_STATE_WAITING);
    CHECK(face_mind_node_state_from_name("stalled") == FACE_MIND_STATE_STALLED);
    CHECK(face_mind_node_state_from_name("error") == FACE_MIND_STATE_ERROR);
    CHECK(strcmp(face_mind_node_state_name(FACE_MIND_STATE_STALLED), "stalled") == 0);

    CHECK(face_mind_edge_kind_from_name("explore") == FACE_MIND_EDGE_EXPLORE);
    CHECK(face_mind_edge_kind_from_name("link") == FACE_MIND_EDGE_LINK);
    CHECK(face_mind_edge_kind_from_name("conflict") == FACE_MIND_EDGE_CONFLICT);
    CHECK(face_mind_edge_kind_from_name("packet") == FACE_MIND_EDGE_PACKET);
    CHECK(strcmp(face_mind_edge_kind_name(FACE_MIND_EDGE_CONFLICT), "conflict") == 0);

    CHECK(strcmp(face_mind_action_name(FACE_MIND_ACT_TAP), "tap") == 0);
    CHECK(strcmp(face_mind_action_name(FACE_MIND_ACT_PIN), "pin") == 0);
    CHECK(strcmp(face_mind_action_name(FACE_MIND_ACT_DISMISS), "dismiss") == 0);
    CHECK(strcmp(face_mind_action_name(FACE_MIND_ACT_EXIT), "exit") == 0);
    CHECK(strcmp(face_mind_action_name(FACE_MIND_ACT_NONE), "none") == 0);

    face_mind_t *m = calloc(1, sizeof(*m));
    CHECK(m != NULL);
    face_mind_init(m);
    CHECK(m->mode == FACE_MIND_OFF);
    CHECK(m->view_w == 1024 && m->view_h == 600);
    CHECK(m->selected_idx == -1);
    CHECK(sizeof(face_mind_t) < 16384); /* compact, PSRAM/heap friendly */
    free(m);
}

static void test_mind_graph_capacity_and_patch(void)
{
    face_mind_t *m = calloc(1, sizeof(*m));
    face_mind_init(m);
    face_mind_set_mode(m, FACE_MIND_MIND, "Bug Hunt");

    /* Invalid node specs rejected */
    CHECK(face_mind_upsert_node(NULL, NULL) == -1);
    face_mind_node_spec_t bad = { 0 };
    CHECK(face_mind_upsert_node(m, &bad) == -1);

    /* Fill all 24 node slots */
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        char id[16], lbl[32];
        snprintf(id, sizeof(id), "n%02d", i);
        snprintf(lbl, sizeof(lbl), "Node %d", i);
        face_mind_node_spec_t sp = {
            .id = id,
            .label = lbl,
            .subtitle = "sub",
            .kind = (face_mind_node_kind_t)(i % 7),
            .state = FACE_MIND_STATE_ACTIVE,
        };
        const int idx = face_mind_upsert_node(m, &sp);
        CHECK(idx == i);
    }

    /* 25th unique node fails cleanly */
    face_mind_node_spec_t extra = { .id = "n24", .label = "Overflow" };
    CHECK(face_mind_upsert_node(m, &extra) == -1);

    /* Patching an existing node succeeds even when full and preserves pos */
    const float orig_x = m->nodes[3].x;
    const float orig_y = m->nodes[3].y;
    face_mind_node_spec_t patch = {
        .id = "n03",
        .label = "Updated Node 3",
        .subtitle = NULL, /* preserve existing subtitle */
        .kind = FACE_MIND_KIND_FINDING,
        .state = FACE_MIND_STATE_DONE,
    };
    CHECK(face_mind_upsert_node(m, &patch) == 3);
    CHECK(strcmp(m->nodes[3].label, "Updated Node 3") == 0);
    CHECK(strcmp(m->nodes[3].subtitle, "sub") == 0);
    CHECK(m->nodes[3].state == FACE_MIND_STATE_DONE);
    CHECK(fabsf(m->nodes[3].x - orig_x) < 1e-4f);
    CHECK(fabsf(m->nodes[3].y - orig_y) < 1e-4f);

    /* Self-loop & unknown edges rejected */
    CHECK(face_mind_add_edge(m, "n00", "n00", FACE_MIND_EDGE_LINK, "self") == -1);
    CHECK(face_mind_add_edge(m, "n00", "missing", FACE_MIND_EDGE_LINK, "bad") == -1);

    /* Fill all 40 edges */
    int edges_added = 0;
    for (int a = 0; a < FACE_MIND_MAX_NODES && edges_added < FACE_MIND_MAX_EDGES; a++) {
        for (int b = a + 1; b < FACE_MIND_MAX_NODES && edges_added < FACE_MIND_MAX_EDGES; b++) {
            char fa[16], fb[16];
            snprintf(fa, sizeof(fa), "n%02d", a);
            snprintf(fb, sizeof(fb), "n%02d", b);
            const int eidx = face_mind_add_edge(m, fa, fb,
                                                (face_mind_edge_kind_t)(edges_added % 4), "e");
            CHECK(eidx == edges_added);
            edges_added++;
        }
    }
    CHECK(edges_added == FACE_MIND_MAX_EDGES);

    /* Duplicate directed edge updates in-place instead of failing */
    CHECK(face_mind_add_edge(m, "n00", "n01", FACE_MIND_EDGE_CONFLICT, "clash") == 0);
    CHECK(m->edges[0].kind == FACE_MIND_EDGE_CONFLICT);
    CHECK(strcmp(m->edges[0].label, "clash") == 0);

    /* 41st distinct edge fails cleanly */
    CHECK(face_mind_add_edge(m, "n22", "n23", FACE_MIND_EDGE_LINK, "over") == -1);

    /* Fill all 12 packets, 13th fails until tick retires them */
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        char to[16];
        snprintf(to, sizeof(to), "n%02d", i + 1);
        CHECK(face_mind_spawn_packet(m, "n00", to, 0, "msg") == i);
    }
    CHECK(face_mind_spawn_packet(m, "n00", "n15", 0, "over") == -1);

    /* Tick 2 seconds so packets arrive and deliver energy burst */
    for (int step = 0; step < 80; step++) {
        face_mind_tick(m, 25);
    }
    int active_pkts = 0;
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        if (m->packets[i].active) active_pkts++;
    }
    CHECK(active_pkts == 0);
    /* Slot freed -> new packet succeeds */
    CHECK(face_mind_spawn_packet(m, "n00", "n01", face_mind_rgb_to_565(0xFACC15u), "hi") == 0);

    /* Removing a node cleans up its edges & packets */
    CHECK(face_mind_remove_node(m, "n00") == true);
    CHECK(face_mind_find_node(m, "n00") == -1);
    CHECK(m->packets[0].active == false);
    CHECK(m->edges[0].used == false);

    free(m);
}

static void test_mind_layout_physics_and_pinning(void)
{
    face_mind_t *m = calloc(1, sizeof(*m));
    face_mind_init(m);
    face_mind_set_mode(m, FACE_MIND_MIND, "Physics Test");

    /* Normalized coords (0.5, 0.5) for pinned root, colliding nearby nodes */
    face_mind_node_spec_t root = {
        .id = "root", .label = "Root", .kind = FACE_MIND_KIND_ROOT,
        .state = FACE_MIND_STATE_PINNED, .has_pos = true, .pinned = true,
        .x = 0.5f, .y = 0.5f,
    };
    face_mind_node_spec_t a = {
        .id = "a", .label = "A", .kind = FACE_MIND_KIND_IDEA,
        .state = FACE_MIND_STATE_ACTIVE, .has_pos = true,
        .x = 514.0f, .y = 300.0f,
    };
    face_mind_node_spec_t b = {
        .id = "b", .label = "B", .kind = FACE_MIND_KIND_FILE,
        .state = FACE_MIND_STATE_ACTIVE, .has_pos = true,
        .x = 516.0f, .y = 301.0f,
    };
    CHECK(face_mind_upsert_node(m, &root) == 0);
    CHECK(face_mind_upsert_node(m, &a) == 1);
    CHECK(face_mind_upsert_node(m, &b) == 2);
    CHECK(face_mind_add_edge(m, "root", "a", FACE_MIND_EDGE_EXPLORE, "1") >= 0);
    CHECK(face_mind_add_edge(m, "root", "b", FACE_MIND_EDGE_LINK, "2") >= 0);

    const float rx0 = m->nodes[0].x;
    const float ry0 = m->nodes[0].y;
    CHECK(rx0 > 400.0f && rx0 < 624.0f);

    /* Run 120 normal frames plus an extreme 5000ms jump to test stability */
    for (int i = 0; i < 120; i++) {
        face_mind_tick(m, 16);
    }
    face_mind_tick(m, 5000);

    /* Pinned root never budged */
    CHECK(fabsf(m->nodes[0].x - rx0) < 1e-5f);
    CHECK(fabsf(m->nodes[0].y - ry0) < 1e-5f);

    /* Colliding nodes separated cleanly and stayed finite & in-bounds */
    const float dx = m->nodes[2].x - m->nodes[1].x;
    const float dy = m->nodes[2].y - m->nodes[1].y;
    const float sep = sqrtf(dx * dx + dy * dy);
    CHECK(isfinite(sep) && sep > 60.0f);
    for (int i = 0; i < 3; i++) {
        CHECK(isfinite(m->nodes[i].x) && isfinite(m->nodes[i].y));
        CHECK(m->nodes[i].x >= 60.0f && m->nodes[i].x <= 964.0f);
        CHECK(m->nodes[i].y >= 80.0f && m->nodes[i].y <= 540.0f);
    }

    free(m);
}

static void test_mind_touch_interactions(void)
{
    face_mind_t *m = calloc(1, sizeof(*m));
    face_mind_init(m);

    /* OFF mode does not consume touches */
    face_mind_action_t off_act = face_mind_touch_down(m, 500, 300, 100);
    CHECK(off_act.kind == FACE_MIND_ACT_NONE && !off_act.consumed);

    face_mind_set_mode(m, FACE_MIND_MIND, "Touch Test");
    face_mind_node_spec_t n1 = {
        .id = "alpha", .label = "Alpha", .kind = FACE_MIND_KIND_IDEA,
        .state = FACE_MIND_STATE_ACTIVE, .has_pos = true, .x = 300.0f, .y = 260.0f,
    };
    face_mind_node_spec_t n2 = {
        .id = "beta", .label = "Beta", .kind = FACE_MIND_KIND_HYPOTHESIS,
        .state = FACE_MIND_STATE_ACTIVE, .has_pos = true, .x = 650.0f, .y = 260.0f,
    };
    CHECK(face_mind_upsert_node(m, &n1) == 0);
    CHECK(face_mind_upsert_node(m, &n2) == 1);

    /* 1. Tap alpha -> selects alpha */
    face_mind_action_t a = face_mind_touch_down(m, 302, 258, 1000);
    CHECK(a.kind == FACE_MIND_ACT_NONE && a.consumed);
    a = face_mind_touch_up(m, 304, 260, 1120);
    CHECK(a.kind == FACE_MIND_ACT_TAP);
    CHECK(strcmp(a.node_id, "alpha") == 0);
    CHECK(m->selected_idx == 0);

    /* 2. Long-press alpha (>=600ms via touch_move) -> pins alpha */
    a = face_mind_touch_down(m, 300, 260, 2000);
    CHECK(a.kind == FACE_MIND_ACT_NONE);
    a = face_mind_touch_move(m, 301, 261, 2400);
    CHECK(a.kind == FACE_MIND_ACT_NONE);
    a = face_mind_touch_move(m, 302, 261, 2650);
    CHECK(a.kind == FACE_MIND_ACT_PIN && a.pinned == true);
    CHECK(strcmp(a.node_id, "alpha") == 0);
    CHECK(m->nodes[0].pinned == true);
    CHECK(m->nodes[0].state == FACE_MIND_STATE_PINNED);
    /* Subsequent touch_up must NOT double-fire */
    a = face_mind_touch_up(m, 302, 261, 2700);
    CHECK(a.kind == FACE_MIND_ACT_NONE);

    /* 3. Long-press alpha (>=600ms directly via touch_up without move) -> unpins */
    a = face_mind_touch_down(m, 300, 260, 3000);
    a = face_mind_touch_up(m, 300, 260, 3700);
    CHECK(a.kind == FACE_MIND_ACT_PIN && a.pinned == false);
    CHECK(m->nodes[0].pinned == false);
    CHECK(m->nodes[0].state == FACE_MIND_STATE_ACTIVE);

    /* 4. Tap DISMISS pill for selected node alpha */
    face_rect_t dr = face_mind_dismiss_rect(m, 1024, 600);
    CHECK(dr.valid);
    a = face_mind_touch_down(m, (dr.x0 + dr.x1) / 2, (dr.y0 + dr.y1) / 2, 4000);
    CHECK(a.kind == FACE_MIND_ACT_DISMISS);
    CHECK(strcmp(a.node_id, "alpha") == 0);
    CHECK(m->nodes[0].dismissed == true && m->nodes[0].state == FACE_MIND_STATE_DIM);
    CHECK(m->selected_idx == -1);
    /* touch_up after pill tap does not double-fire */
    a = face_mind_touch_up(m, (dr.x0 + dr.x1) / 2, (dr.y0 + dr.y1) / 2, 4050);
    CHECK(a.kind == FACE_MIND_ACT_NONE);

    /* 5. Fast flick/swipe (>90 px) on beta -> dismisses beta */
    a = face_mind_touch_down(m, 650, 260, 5000);
    a = face_mind_touch_move(m, 710, 260, 5050);
    CHECK(a.kind == FACE_MIND_ACT_NONE);
    a = face_mind_touch_up(m, 790, 270, 5120); /* 140 px swipe */
    CHECK(a.kind == FACE_MIND_ACT_DISMISS);
    CHECK(strcmp(a.node_id, "beta") == 0);
    CHECK(m->nodes[1].dismissed == true && m->nodes[1].state == FACE_MIND_STATE_DIM);

    /* 6. Bottom-right EXIT pill -> FACE_MIND_ACT_EXIT */
    face_rect_t er = face_mind_exit_rect(1024, 600);
    CHECK(er.valid);
    a = face_mind_touch_down(m, (er.x0 + er.x1) / 2, (er.y0 + er.y1) / 2, 6000);
    CHECK(a.kind == FACE_MIND_ACT_EXIT && a.consumed);
    a = face_mind_touch_up(m, (er.x0 + er.x1) / 2, (er.y0 + er.y1) / 2, 6050);
    CHECK(a.kind == FACE_MIND_ACT_NONE);

    free(m);
}

static void test_mind_render_and_swarm_and_json(void)
{
    const int W = 1024, H = 600;
    const size_t N = (size_t)W * (size_t)H;
    uint16_t *fb1 = malloc(N * sizeof(uint16_t));
    uint16_t *fb2 = malloc(N * sizeof(uint16_t));
    CHECK(fb1 != NULL && fb2 != NULL);
    memset(fb1, 0xAA, N * sizeof(uint16_t));

    face_mind_t *m = calloc(1, sizeof(*m));
    face_mind_init(m);

    /* OFF mode must leave framebuffer untouched */
    face_mind_draw(m, fb1, W, H);
    CHECK(count_non_value_pixels(fb1, N, 0xAAAAu) == 0);

    /* Glass Mind mode full render */
    face_mind_set_mode(m, FACE_MIND_MIND, "Glass \"Mind\" \nCore\\1\x01");
    const face_mind_node_kind_t kinds[7] = {
        FACE_MIND_KIND_ROOT, FACE_MIND_KIND_FILE, FACE_MIND_KIND_IDEA,
        FACE_MIND_KIND_HYPOTHESIS, FACE_MIND_KIND_FINDING, FACE_MIND_KIND_DEADEND,
        FACE_MIND_KIND_AGENT
    };
    const face_mind_node_state_t states[7] = {
        FACE_MIND_STATE_PINNED, FACE_MIND_STATE_ACTIVE, FACE_MIND_STATE_ALERT,
        FACE_MIND_STATE_ACTIVE, FACE_MIND_STATE_DONE, FACE_MIND_STATE_DIM,
        FACE_MIND_STATE_WORKING
    };
    for (int i = 0; i < 7; i++) {
        char id[16], lbl[40];
        snprintf(id, sizeof(id), "k%d", i);
        snprintf(lbl, sizeof(lbl), "Kind \"%d\" \xE2\x80\xA2 node", i);
        face_mind_node_spec_t sp = {
            .id = id, .label = lbl, .subtitle = "sub\\line",
            .kind = kinds[i], .state = states[i], .pinned = (i == 0),
        };
        CHECK(face_mind_upsert_node(m, &sp) == i);
    }
    CHECK(face_mind_add_edge(m, "k0", "k1", FACE_MIND_EDGE_EXPLORE, "scan") >= 0);
    CHECK(face_mind_add_edge(m, "k0", "k2", FACE_MIND_EDGE_LINK, "ref") >= 0);
    CHECK(face_mind_add_edge(m, "k2", "k3", FACE_MIND_EDGE_CONFLICT, "clash") >= 0);
    CHECK(face_mind_add_edge(m, "k3", "k4", FACE_MIND_EDGE_PACKET, "sync") >= 0);
    CHECK(face_mind_spawn_packet(m, "k0", "k4", 0, "pkt") >= 0);
    m->selected_idx = 2;

    face_mind_tick(m, 250);
    face_mind_draw(m, fb1, W, H);
    CHECK(count_non_value_pixels(fb1, N, 0xAAAAu) == N);

    /* JSON status verification + strict syntax + escaping + bounds */
    char json[4096];
    const int jlen = face_mind_status_json(m, json, sizeof(json));
    CHECK(jlen > 100 && jlen < (int)sizeof(json));
    CHECK(json_is_valid(json));
    CHECK(strstr(json, "\"active\":true") != NULL);
    CHECK(strstr(json, "\"mode\":\"mind\"") != NULL);
    CHECK(strstr(json, "\"selected\":\"k2\"") != NULL);
    CHECK(strstr(json, "\"node_count\":7") != NULL);
    CHECK(strstr(json, "\"edge_count\":4") != NULL);
    CHECK(strstr(json, "\"packet_count\":1") != NULL);
    CHECK(strstr(json, "\\\"Mind\\\"") != NULL);
    CHECK(strstr(json, "\\u0001") != NULL);
    CHECK(strstr(json, "\"nodes\":[") != NULL);
    CHECK(strstr(json, "\"edges\":[") != NULL);

    /* Exact buffer boundary checks */
    char small_buf[32];
    CHECK(face_mind_status_json(m, small_buf, 0) == -1);
    CHECK(face_mind_status_json(m, small_buf, 1) == -1);
    CHECK(face_mind_status_json(m, small_buf, sizeof(small_buf)) == -1);
    CHECK(small_buf[0] == '\0');
    CHECK(face_mind_status_json(m, json, (size_t)jlen) == -1);     /* off-by-1 fails */
    CHECK(face_mind_status_json(m, json, (size_t)jlen + 1) == jlen); /* exact fit passes */

    /* Swarm Terrarium mode with 14 nodes (caps drawn orbs at 12) + all swarm states */
    face_mind_clear(m);
    face_mind_set_mode(m, FACE_MIND_SWARM, "Swarm Terrarium");
    const face_mind_node_state_t sw_states[6] = {
        FACE_MIND_STATE_WORKING, FACE_MIND_STATE_WAITING, FACE_MIND_STATE_DONE,
        FACE_MIND_STATE_STALLED, FACE_MIND_STATE_ERROR, FACE_MIND_STATE_PINNED
    };
    for (int i = 0; i < 14; i++) {
        char id[16], lbl[32], sub[32];
        snprintf(id, sizeof(id), "ag%d", i);
        snprintf(lbl, sizeof(lbl), "worker-%d", i);
        snprintf(sub, sizeof(sub), "task %d", i);
        face_mind_node_spec_t sp = {
            .id = id, .label = lbl, .subtitle = sub,
            .kind = FACE_MIND_KIND_AGENT, .state = sw_states[i % 6],
        };
        CHECK(face_mind_upsert_node(m, &sp) == i);
    }
    /* Frame-0 symmetric placement separates swarm agents AND places pinned nodes in-bounds */
    CHECK(fabsf(m->nodes[0].x - m->nodes[1].x) > 50.0f);
    for (int i = 0; i < 12; i++) {
        CHECK(m->nodes[i].x >= 60.0f && m->nodes[i].x <= 964.0f);
        CHECK(m->nodes[i].y >= 80.0f && m->nodes[i].y <= 540.0f);
    }
    CHECK(face_mind_spawn_packet(m, "ag0", "ag3", face_mind_rgb_to_565(0x2DD4BFu), "rpc") >= 0);
    CHECK(face_mind_spawn_packet(m, "ag1", "ag4", face_mind_rgb_to_565(0xFACC15u), "ack") >= 0);

    face_mind_tick(m, 100);
    face_mind_draw(m, fb1, W, H);
    face_mind_tick(m, 350);
    face_mind_draw(m, fb2, W, H);
    /* Animation (packet arc + working orbit + stalled bounce) visibly updates pixels */
    CHECK(count_diff_pixels(fb1, fb2, N) > 500);

    /* Viewport rescale adjusts existing node positions proportionally */
    const float x_before = m->nodes[0].x;
    face_mind_set_viewport(m, 512, 300);
    CHECK(fabsf(m->nodes[0].x - x_before * 0.5f) < 1.0f);
    face_mind_set_viewport(m, W, H);

    /* Swarm JSON check */
    CHECK(face_mind_status_json(m, json, sizeof(json)) > 0);
    CHECK(json_is_valid(json));
    CHECK(strstr(json, "\"mode\":\"swarm\"") != NULL);
    CHECK(strstr(json, "\"stalled\"") != NULL);

    /* Tiny & degenerate viewport safety (ASan/UBSan check) */
    uint16_t tiny_fb[120 * 80];
    face_mind_draw(m, tiny_fb, 120, 80);
    face_mind_draw(m, tiny_fb, 1, 1);
    face_mind_draw(m, tiny_fb, 0, 0);
    face_mind_draw(m, NULL, 100, 100);

    /* Worst-case full 24-node / 40-edge escaped JSON fits cleanly within 32 KB (M28-M3) */
    face_mind_clear(m);
    face_mind_set_mode(m, FACE_MIND_MIND, "Max \"Escaped\" \\ Graph \x01 Title");
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        char id[FACE_MIND_ID_LEN];
        char lbl[FACE_MIND_LABEL_LEN];
        char sub[FACE_MIND_SUBTITLE_LEN];
        snprintf(id, sizeof(id), "node_%02d_max", i);
        snprintf(lbl, sizeof(lbl), "\"Q%02d\"\\long\\label\\with\\quotes\"\"\"\"", i);
        snprintf(sub, sizeof(sub), "\"Sub%02d\"\\detail\\with\\many\\escapes\"\"\"\"", i);
        face_mind_node_spec_t sp = {
            .id = id, .label = lbl, .subtitle = sub,
            .kind = (face_mind_node_kind_t)(i % 7),
            .state = (face_mind_node_state_t)(i % 6),
            .pinned = (i == 0),
        };
        CHECK(face_mind_upsert_node(m, &sp) == i);
    }
    int added_edges = 0;
    for (int i = 0; i < FACE_MIND_MAX_NODES && added_edges < FACE_MIND_MAX_EDGES; i++) {
        for (int j = i + 1; j < FACE_MIND_MAX_NODES && added_edges < FACE_MIND_MAX_EDGES; j++) {
            char fid[FACE_MIND_ID_LEN], tid[FACE_MIND_ID_LEN], elbl[FACE_MIND_EDGE_LABEL_LEN];
            snprintf(fid, sizeof(fid), "node_%02d_max", i);
            snprintf(tid, sizeof(tid), "node_%02d_max", j);
            snprintf(elbl, sizeof(elbl), "\"e%02d\"\\x", added_edges);
            CHECK(face_mind_add_edge(m, fid, tid, (face_mind_edge_kind_t)(added_edges % 4), elbl) >= 0);
            added_edges++;
        }
    }
    CHECK(added_edges == FACE_MIND_MAX_EDGES);
    char *big_json = malloc(32768);
    CHECK(big_json != NULL);
    if (big_json != NULL) {
        const int big_len = face_mind_status_json(m, big_json, 32768);
        CHECK(big_len > 2000 && big_len < 32768);
        CHECK(json_is_valid(big_json));
        CHECK(strstr(big_json, "\"active\":true") != NULL);
        CHECK(strstr(big_json, "\"node_count\":24") != NULL);
        CHECK(strstr(big_json, "\"edge_count\":40") != NULL);
        free(big_json);
    }

    free(m);
    free(fb1);
    free(fb2);
}

/* =========================================================================
 * M24: face_canvas tests
 * ========================================================================= */

static void test_canvas_converters_and_toolbar(void)
{
    CHECK(face_canvas_mode_from_name("draw") == FACE_CANVAS_DRAW);
    CHECK(face_canvas_mode_from_name("ANNOTATE") == FACE_CANVAS_ANNOTATE);
    CHECK(face_canvas_mode_from_name("none") == FACE_CANVAS_OFF);
    CHECK(strcmp(face_canvas_mode_name(FACE_CANVAS_DRAW), "draw") == 0);
    CHECK(strcmp(face_canvas_mode_name(FACE_CANVAS_ANNOTATE), "annotate") == 0);

    CHECK(face_canvas_callout_kind_from_name("arrow") == FACE_CANVAS_CALLOUT_ARROW);
    CHECK(face_canvas_callout_kind_from_name("box") == FACE_CANVAS_CALLOUT_BOX);
    CHECK(face_canvas_callout_kind_from_name("circle") == FACE_CANVAS_CALLOUT_CIRCLE);
    CHECK(face_canvas_callout_kind_from_name("pin") == FACE_CANVAS_CALLOUT_PIN);
    CHECK(strcmp(face_canvas_callout_kind_name(FACE_CANVAS_CALLOUT_ARROW), "arrow") == 0);

    CHECK(strcmp(face_canvas_palette_name(0), "cyan") == 0);
    CHECK(strcmp(face_canvas_palette_name(1), "amber") == 0);
    CHECK(strcmp(face_canvas_palette_name(2), "rose") == 0);
    CHECK(strcmp(face_canvas_palette_name(3), "emerald") == 0);
    CHECK(strcmp(face_canvas_palette_name(4), "white") == 0);
    CHECK(strcmp(face_canvas_palette_name(-1), "white") == 0);

    face_canvas_t *c = calloc(1, sizeof(*c));
    face_canvas_init(c);
    CHECK(sizeof(face_canvas_t) < 16384); /* compact, zero-malloc */
    CHECK(c->mode == FACE_CANVAS_OFF);

    /* OFF mode ignores touches */
    CHECK(face_canvas_touch_down(c, 200, 200) == FACE_CANVAS_ACT_NONE);

    face_canvas_set_mode(c, FACE_CANVAS_DRAW, "Sketch");

    /* Draw stroke 1 with jitter decimation */
    CHECK(face_canvas_touch_down(c, 100, 120) == FACE_CANVAS_ACT_REDRAW);
    CHECK(face_canvas_touch_move(c, 101, 121) == FACE_CANVAS_ACT_NONE); /* < 3px decimated */
    CHECK(face_canvas_touch_move(c, 120, 140) == FACE_CANVAS_ACT_REDRAW);
    CHECK(face_canvas_touch_move(c, 160, 180) == FACE_CANVAS_ACT_REDRAW);
    /* Dragging into bottom toolbar clamps Y above toolbar */
    CHECK(face_canvas_touch_move(c, 180, 595) == FACE_CANVAS_ACT_REDRAW);
    CHECK(face_canvas_touch_up(c, 180, 595) == FACE_CANVAS_ACT_REDRAW);
    CHECK(c->user_stroke_count == 1);
    CHECK(c->user_pt_count == 4);
    const face_rect_t bar = face_canvas_toolbar_rect(1024, 600);
    CHECK(c->user_pts[3].y < bar.y0);

    /* Tap COLOR button -> cycles ink without adding stroke */
    const face_rect_t b_col = face_canvas_button_rect(1024, 600, FACE_CANVAS_BTN_COLOR);
    CHECK(b_col.valid);
    CHECK(face_canvas_touch_down(c, (b_col.x0 + b_col.x1) / 2, (b_col.y0 + b_col.y1) / 2) == FACE_CANVAS_ACT_REDRAW);
    CHECK(c->ink_index == 1);
    CHECK(c->user_stroke_count == 1);

    /* Draw stroke 2 in amber */
    CHECK(face_canvas_touch_down(c, 300, 200) == FACE_CANVAS_ACT_REDRAW);
    CHECK(face_canvas_touch_move(c, 350, 210) == FACE_CANVAS_ACT_REDRAW);
    CHECK(face_canvas_touch_up(c, 350, 210) == FACE_CANVAS_ACT_REDRAW);
    CHECK(c->user_stroke_count == 2);
    CHECK(c->user_strokes[1].color == face_canvas_palette_color(1));
    CHECK(c->user_pt_count == 6);

    /* Tap UNDO -> removes stroke 2 and reclaims its 2 points */
    const face_rect_t b_undo = face_canvas_button_rect(1024, 600, FACE_CANVAS_BTN_UNDO);
    CHECK(face_canvas_touch_down(c, (b_undo.x0 + b_undo.x1) / 2, (b_undo.y0 + b_undo.y1) / 2) == FACE_CANVAS_ACT_REDRAW);
    CHECK(c->user_stroke_count == 1);
    CHECK(c->user_pt_count == 4);

    /* Tap CLEAR -> wipes remaining user strokes */
    const face_rect_t b_clr = face_canvas_button_rect(1024, 600, FACE_CANVAS_BTN_CLEAR);
    CHECK(face_canvas_touch_down(c, (b_clr.x0 + b_clr.x1) / 2, (b_clr.y0 + b_clr.y1) / 2) == FACE_CANVAS_ACT_REDRAW);
    CHECK(c->user_stroke_count == 0 && c->user_pt_count == 0);
    /* UNDO on empty returns NONE */
    CHECK(face_canvas_touch_down(c, (b_undo.x0 + b_undo.x1) / 2, (b_undo.y0 + b_undo.y1) / 2) == FACE_CANVAS_ACT_NONE);

    /* Tap SEND and EXIT */
    const face_rect_t b_send = face_canvas_button_rect(1024, 600, FACE_CANVAS_BTN_SEND);
    const face_rect_t b_exit = face_canvas_button_rect(1024, 600, FACE_CANVAS_BTN_EXIT);
    CHECK(face_canvas_touch_down(c, (b_send.x0 + b_send.x1) / 2, (b_send.y0 + b_send.y1) / 2) == FACE_CANVAS_ACT_SEND);
    CHECK(face_canvas_touch_down(c, (b_exit.x0 + b_exit.x1) / 2, (b_exit.y0 + b_exit.y1) / 2) == FACE_CANVAS_ACT_EXIT);

    /* Stress-test user stroke & point pool limits (48 strokes / 1024 points) */
    for (int s = 0; s < FACE_CANVAS_MAX_USER_STROKES + 5; s++) {
        const face_canvas_action_t act = face_canvas_touch_down(c, 50 + (s * 11) % 800, 100);
        if (s < FACE_CANVAS_MAX_USER_STROKES) {
            CHECK(act == FACE_CANVAS_ACT_REDRAW);
        } else {
            CHECK(act == FACE_CANVAS_ACT_NONE);
        }
        face_canvas_touch_up(c, 50 + (s * 11) % 800, 100);
    }
    CHECK(c->user_stroke_count == FACE_CANVAS_MAX_USER_STROKES);

    face_canvas_clear_user(c);
    CHECK(face_canvas_touch_down(c, 20, 100) == FACE_CANVAS_ACT_REDRAW);
    for (int p = 1; p < FACE_CANVAS_MAX_USER_POINTS + 100; p++) {
        face_canvas_touch_move(c, 20 + (p * 7) % 900, 100 + (p * 5) % 300);
    }
    face_canvas_touch_up(c, 200, 200);
    CHECK(c->user_pt_count == FACE_CANVAS_MAX_USER_POINTS);

    free(c);
}

static void test_canvas_ai_pen_animation_and_callouts_and_annotate(void)
{
    const int W = 1024, H = 600;
    const size_t N = (size_t)W * (size_t)H;
    uint16_t *bg = malloc(N * sizeof(uint16_t));
    uint16_t *fb1 = malloc(N * sizeof(uint16_t));
    uint16_t *fb2 = malloc(N * sizeof(uint16_t));
    CHECK(bg != NULL && fb1 != NULL && fb2 != NULL);

    /* Distinct photo backdrop sentinel color */
    const uint16_t photo_col = face_canvas_rgb_to_565(0x284058u);
    for (size_t i = 0; i < N; i++) bg[i] = photo_col;

    face_canvas_t *c = calloc(1, sizeof(*c));
    face_canvas_init(c);
    face_canvas_set_mode(c, FACE_CANVAS_ANNOTATE, "Desk \"Check\" \tPCB");
    face_canvas_set_backdrop(c, bg, W, H);
    CHECK(c->has_photo == true);

    /* Add 2 animated AI strokes + 1 instant AI stroke */
    face_canvas_pt_t s1[12];
    face_canvas_pt_t s2[10];
    for (int i = 0; i < 12; i++) {
        s1[i].x = (int16_t)(180 + i * 25);
        s1[i].y = (int16_t)(180 + (int)(sinf((float)i * 0.6f) * 35.0f));
    }
    for (int i = 0; i < 10; i++) {
        s2[i].x = (int16_t)(520 + i * 22);
        s2[i].y = (int16_t)(260 + i * 10);
    }
    CHECK(face_canvas_add_ai_stroke(c, s1, 12, face_canvas_rgb_to_565(0x34D399u), 5, true) == 0);
    CHECK(face_canvas_add_ai_stroke(c, s2, 10, face_canvas_rgb_to_565(0xFBBF24u), 4, true) == 1);
    CHECK(face_canvas_add_ai_stroke(c, s2, 4, face_canvas_rgb_to_565(0xFB7185u), 3, false) == 2);
    CHECK(c->ai_strokes[0].drawn_pts == 0);
    CHECK(c->ai_strokes[1].drawn_pts == 0);
    CHECK(c->ai_strokes[2].drawn_pts == 4);
    CHECK(face_canvas_is_animating(c) == true);

    /* Tick 150ms -> stroke 0 advancing, stroke 1 still 0, pen active */
    face_canvas_tick(c, 150);
    CHECK(c->ai_strokes[0].drawn_pts >= 3 && c->ai_strokes[0].drawn_pts < 12);
    CHECK(c->ai_strokes[1].drawn_pts == 0);
    CHECK(c->pen_active == true);
    face_canvas_draw(c, fb1, W, H, NULL);

    /* Verify backdrop photo shows through in untouched pixel (e.g. far right margin) */
    CHECK(fb1[100 * W + 980] == photo_col);

    /* Tick another 350ms -> stroke 0 finishes, stroke 1 advancing */
    face_canvas_tick(c, 350);
    CHECK(c->ai_strokes[0].drawn_pts == 12);
    CHECK(c->ai_strokes[1].drawn_pts >= 1 && c->ai_strokes[1].drawn_pts < 10);
    CHECK(c->pen_active == true);
    face_canvas_draw(c, fb2, W, H, NULL);
    CHECK(count_diff_pixels(fb1, fb2, N) > 400);

    /* Finish remaining animation */
    face_canvas_tick(c, 1000);
    CHECK(c->ai_strokes[1].drawn_pts == 10);
    CHECK(face_canvas_is_animating(c) == false);
    CHECK(c->pen_active == false);

    /* Add all 4 spatial callout types up to max 16 */
    const face_canvas_callout_spec_t c_arrow = {
        .kind = FACE_CANVAS_CALLOUT_ARROW, .x = 220, .y = 140, .tx = 320, .ty = 230,
        .color = face_canvas_rgb_to_565(0x38BDF8u), .label = "Check R4 \"10k\""
    };
    const face_canvas_callout_spec_t c_box = {
        .kind = FACE_CANVAS_CALLOUT_BOX, .x = 400, .y = 160, .w = 140, .h = 90,
        .color = face_canvas_rgb_to_565(0xFBBF24u), .label = "ESP32-P4"
    };
    const face_canvas_callout_spec_t c_circle = {
        .kind = FACE_CANVAS_CALLOUT_CIRCLE, .x = 720, .y = 240, .w = 48, .h = 0,
        .color = face_canvas_rgb_to_565(0x34D399u), .label = "GPIO23"
    };
    const face_canvas_callout_spec_t c_pin = {
        .kind = FACE_CANVAS_CALLOUT_PIN, .x = 840, .y = 320,
        .color = face_canvas_rgb_to_565(0xFB7185u), .label = "USB-C\x02"
    };
    CHECK(face_canvas_add_callout(c, &c_arrow) == 0);
    CHECK(face_canvas_add_callout(c, &c_box) == 1);
    CHECK(face_canvas_add_callout(c, &c_circle) == 2);
    CHECK(face_canvas_add_callout(c, &c_pin) == 3);
    for (int i = 4; i < FACE_CANVAS_MAX_CALLOUTS; i++) {
        CHECK(face_canvas_add_callout(c, &c_pin) == i);
    }
    CHECK(face_canvas_add_callout(c, &c_pin) == -1); /* capacity enforced */

    /* Draw a user stroke on top of the annotated photo */
    face_canvas_touch_down(c, 120, 340);
    face_canvas_touch_move(c, 160, 360);
    face_canvas_touch_up(c, 200, 350);

    face_canvas_draw(c, fb1, W, H, bg);
    CHECK(count_diff_pixels(bg, fb1, N) > 15000);

    /* JSON status & export checks */
    char sjson[512];
    const int slen = face_canvas_status_json(c, sjson, sizeof(sjson));
    CHECK(slen > 50 && slen < (int)sizeof(sjson));
    CHECK(json_is_valid(sjson));
    CHECK(strstr(sjson, "\"active\":true") != NULL);
    CHECK(strstr(sjson, "\"mode\":\"annotate\"") != NULL);
    CHECK(strstr(sjson, "\"has_photo\":true") != NULL);
    CHECK(strstr(sjson, "\"user_strokes\":1") != NULL);
    CHECK(strstr(sjson, "\"ai_strokes\":3") != NULL);
    CHECK(strstr(sjson, "\"callout_count\":16") != NULL);

    char ejson[8192];
    const int elen = face_canvas_export_json(c, ejson, sizeof(ejson));
    CHECK(elen > 200 && elen < (int)sizeof(ejson));
    CHECK(json_is_valid(ejson));
    CHECK(strstr(ejson, "\"user_strokes\":[{\"color\":") != NULL);
    CHECK(strstr(ejson, "[120,340],[160,360],[200,350]") != NULL);
    CHECK(strstr(ejson, "\"callouts\":[{\"kind\":\"arrow\"") != NULL);
    CHECK(strstr(ejson, "\\\"10k\\\"") != NULL);
    CHECK(strstr(ejson, "\\u0002") != NULL);

    /* Bounds-check truncation on status & export JSON */
    char tiny[24];
    CHECK(face_canvas_status_json(c, tiny, 0) == -1);
    CHECK(face_canvas_status_json(c, tiny, sizeof(tiny)) == -1);
    CHECK(tiny[0] == '\0');
    CHECK(face_canvas_export_json(c, ejson, (size_t)elen) == -1);
    CHECK(ejson[0] == '\0');
    CHECK(face_canvas_export_json(c, ejson, (size_t)elen + 1) == elen);

    /* AI capacity overflow tests (32 strokes, 1024 points) */
    face_canvas_clear_ai(c);
    for (int i = 0; i < FACE_CANVAS_MAX_AI_STROKES; i++) {
        CHECK(face_canvas_add_ai_stroke(c, s1, 4, 0, 3, false) == i);
    }
    CHECK(face_canvas_add_ai_stroke(c, s1, 4, 0, 3, false) == -1);

    /* Second CLEAR tap when user strokes empty clears AI strokes & callouts */
    face_canvas_clear_user(c);
    const face_rect_t b_clr2 = face_canvas_button_rect(W, H, FACE_CANVAS_BTN_CLEAR);
    CHECK(face_canvas_touch_down(c, (b_clr2.x0 + b_clr2.x1) / 2, (b_clr2.y0 + b_clr2.y1) / 2) == FACE_CANVAS_ACT_REDRAW);
    CHECK(c->ai_stroke_count == 0 && c->callout_count == 0);
    CHECK(face_canvas_touch_down(c, (b_clr2.x0 + b_clr2.x1) / 2, (b_clr2.y0 + b_clr2.y1) / 2) == FACE_CANVAS_ACT_NONE);

    /* Mismatched backdrop size scaling & tiny viewport edge cases */
    uint16_t small_bg[80 * 50];
    memset(small_bg, 0x33, sizeof(small_bg));
    face_canvas_set_backdrop(c, small_bg, 80, 50);
    uint16_t tiny_fb[160 * 90];
    face_canvas_draw(c, tiny_fb, 160, 90, NULL);
    face_canvas_draw(c, tiny_fb, 1, 1, NULL);
    face_canvas_draw(c, tiny_fb, 0, 0, NULL);
    face_canvas_draw(c, NULL, 100, 100, NULL);

    free(c);
    free(bg);
    free(fb1);
    free(fb2);
}

int main(void)
{
    test_mind_converters_and_init();
    test_mind_graph_capacity_and_patch();
    test_mind_layout_physics_and_pinning();
    test_mind_touch_interactions();
    test_mind_render_and_swarm_and_json();

    test_canvas_converters_and_toolbar();
    test_canvas_ai_pen_animation_and_callouts_and_annotate();

    if (s_failures == 0) {
        printf("M23/M24 HOST TESTS: PASSED (%d checks, 0 failed)\n", s_checks);
        return 0;
    }
    fprintf(stderr, "M23/M24 HOST TESTS: FAILED (%d/%d failed)\n", s_failures, s_checks + s_failures);
    return 1;
}
