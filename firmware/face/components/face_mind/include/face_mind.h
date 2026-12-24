/*
 * face_mind: portable RGB565 "Glass Mind" interactive thought-graph and
 * "Swarm Terrarium" live multi-agent visualizer.
 *
 * Pure C99, zero dynamic allocation inside face_mind_t, tiny stack usage.
 * Depends only on face_text (UTF-8 + AA + inline icons) and standard C math.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "face_text.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_MIND_MAX_NODES        24
#define FACE_MIND_MAX_SWARM_AGENTS 12
#define FACE_MIND_MAX_EDGES        40
#define FACE_MIND_MAX_PACKETS      12

#define FACE_MIND_ID_LEN           32
#define FACE_MIND_LABEL_LEN        48
#define FACE_MIND_SUBTITLE_LEN     48
#define FACE_MIND_TITLE_LEN        64
#define FACE_MIND_EDGE_LABEL_LEN   24
#define FACE_MIND_PKT_LABEL_LEN    20

#define FACE_MIND_LONG_PRESS_MS    600u
#define FACE_MIND_FLICK_PX         90

typedef enum {
    FACE_MIND_OFF   = 0, /* "none" */
    FACE_MIND_MIND  = 1, /* "mind"  - Glass Mind thought-graph */
    FACE_MIND_SWARM = 2, /* "swarm" - Swarm Terrarium multi-agent orbs */
} face_mind_mode_t;

typedef enum {
    FACE_MIND_KIND_ROOT       = 0, /* "root" */
    FACE_MIND_KIND_FILE       = 1, /* "file" */
    FACE_MIND_KIND_IDEA       = 2, /* "idea" */
    FACE_MIND_KIND_HYPOTHESIS = 3, /* "hypothesis" */
    FACE_MIND_KIND_FINDING    = 4, /* "finding" */
    FACE_MIND_KIND_DEADEND    = 5, /* "deadend" */
    FACE_MIND_KIND_AGENT      = 6, /* "agent" */
} face_mind_node_kind_t;

typedef enum {
    FACE_MIND_STATE_ACTIVE  = 0, /* "active"  - glowing cyan */
    FACE_MIND_STATE_DONE    = 1, /* "done"    - emerald */
    FACE_MIND_STATE_DIM     = 2, /* "dim"     - muted/dismissed */
    FACE_MIND_STATE_PINNED  = 3, /* "pinned"  - golden halo, fixed position */
    FACE_MIND_STATE_ALERT   = 4, /* "alert"   - pulsing amber/coral */
    FACE_MIND_STATE_WORKING = 5, /* "working" - swarm pulsing cyan */
    FACE_MIND_STATE_WAITING = 6, /* "waiting" - swarm calm slate */
    FACE_MIND_STATE_STALLED = 7, /* "stalled" - swarm amber bouncing wave */
    FACE_MIND_STATE_ERROR   = 8, /* "error"   - swarm red */
} face_mind_node_state_t;

typedef enum {
    FACE_MIND_EDGE_EXPLORE  = 0, /* "explore" */
    FACE_MIND_EDGE_LINK     = 1, /* "link" */
    FACE_MIND_EDGE_CONFLICT = 2, /* "conflict" */
    FACE_MIND_EDGE_PACKET   = 3, /* "packet" */
} face_mind_edge_kind_t;

typedef enum {
    FACE_MIND_ACT_NONE    = 0, /* "none" */
    FACE_MIND_ACT_TAP     = 1, /* "tap" */
    FACE_MIND_ACT_PIN     = 2, /* "pin" */
    FACE_MIND_ACT_DISMISS = 3, /* "dismiss" */
    FACE_MIND_ACT_EXIT    = 4, /* "exit" */
} face_mind_action_kind_t;

typedef struct {
    face_mind_action_kind_t kind;
    char node_id[FACE_MIND_ID_LEN];
    bool pinned;   /* true when newly pinned (valid for FACE_MIND_ACT_PIN) */
    bool consumed; /* true if touch was handled by the overlay */
} face_mind_action_t;

typedef struct {
    const char *id;       /* required unique node id */
    const char *label;    /* display label (NULL preserves existing / defaults to id) */
    const char *subtitle; /* optional subtitle (NULL preserves existing / empty) */
    face_mind_node_kind_t kind;
    face_mind_node_state_t state;
    uint16_t color; /* RGB565; 0 selects palette default by kind/state */
    bool has_pos;   /* true if x/y were explicitly supplied */
    bool pinned;    /* true to lock node position with golden halo */
    float x;        /* normalized [0..1] or pixel coords (>1.0) when has_pos=true */
    float y;        /* normalized [0..1] or pixel coords (>1.0) when has_pos=true */
    float energy;   /* 0..1 glow pulse intensity (<=0 uses state default) */
} face_mind_node_spec_t;

typedef struct {
    bool used;
    char id[FACE_MIND_ID_LEN];
    char label[FACE_MIND_LABEL_LEN];
    char subtitle[FACE_MIND_SUBTITLE_LEN];
    face_mind_node_kind_t kind;
    face_mind_node_state_t state;
    face_mind_node_state_t prev_state;
    bool pinned;
    bool explicit_pos;
    bool dismissed;
    float x;
    float y;
    float vx;
    float vy;
    uint16_t color;
    float energy;
    float phase;
    float radius;
} face_mind_node_t;

typedef struct {
    bool used;
    int16_t from_idx;
    int16_t to_idx;
    char from_id[FACE_MIND_ID_LEN];
    char to_id[FACE_MIND_ID_LEN];
    face_mind_edge_kind_t kind;
    char label[FACE_MIND_EDGE_LABEL_LEN];
} face_mind_edge_t;

typedef struct {
    bool active;
    int16_t from_idx;
    int16_t to_idx;
    float t;       /* 0.0 .. 1.0 */
    float speed;   /* progress per second */
    uint16_t color;
    char label[FACE_MIND_PKT_LABEL_LEN];
} face_mind_packet_t;

typedef struct {
    face_mind_mode_t mode;
    char title[FACE_MIND_TITLE_LEN];
    int view_w;
    int view_h;
    int selected_idx;
    uint32_t elapsed_ms;
    float anim_s;

    face_mind_node_t nodes[FACE_MIND_MAX_NODES];
    face_mind_edge_t edges[FACE_MIND_MAX_EDGES];
    face_mind_packet_t packets[FACE_MIND_MAX_PACKETS];

    /* Touch tracking state */
    bool touch_active;
    bool touch_swallow;
    bool touch_long_fired;
    bool touch_dragged;
    int touch_node_idx;
    int touch_start_x;
    int touch_start_y;
    int touch_last_x;
    int touch_last_y;
    uint32_t touch_down_ms;
} face_mind_t;

/* RGB24 <-> RGB565 helper */
uint16_t face_mind_rgb_to_565(uint32_t rgb);

/* Name/enum converters */
face_mind_mode_t face_mind_mode_from_name(const char *name);
const char *face_mind_mode_name(face_mind_mode_t mode);

face_mind_node_kind_t face_mind_node_kind_from_name(const char *name);
const char *face_mind_node_kind_name(face_mind_node_kind_t kind);

face_mind_node_state_t face_mind_node_state_from_name(const char *name);
const char *face_mind_node_state_name(face_mind_node_state_t state);

face_mind_edge_kind_t face_mind_edge_kind_from_name(const char *name);
const char *face_mind_edge_kind_name(face_mind_edge_kind_t kind);

const char *face_mind_action_name(face_mind_action_kind_t kind);

/* Lifecycle & configuration */
void face_mind_init(face_mind_t *m);
void face_mind_clear(face_mind_t *m);
void face_mind_set_viewport(face_mind_t *m, int w, int h);
void face_mind_set_mode(face_mind_t *m, face_mind_mode_t mode, const char *title);

/* Graph patch/mutation API */
int face_mind_find_node(const face_mind_t *m, const char *id);
int face_mind_upsert_node(face_mind_t *m, const face_mind_node_spec_t *spec);
bool face_mind_remove_node(face_mind_t *m, const char *id);
int face_mind_add_edge(face_mind_t *m, const char *from_id, const char *to_id,
                       face_mind_edge_kind_t kind, const char *label);
int face_mind_spawn_packet(face_mind_t *m, const char *from_id, const char *to_id,
                           uint16_t color, const char *label);

/* Simulation & rendering */
void face_mind_tick(face_mind_t *m, uint32_t dt_ms);
void face_mind_draw(face_mind_t *m, uint16_t *fb, int w, int h);

/* UI hit-target geometry helpers */
face_rect_t face_mind_exit_rect(int sw, int sh);
face_rect_t face_mind_dismiss_rect(const face_mind_t *m, int sw, int sh);

/* Touch interaction */
face_mind_action_t face_mind_touch_down(face_mind_t *m, int x, int y, uint32_t now_ms);
face_mind_action_t face_mind_touch_move(face_mind_t *m, int x, int y, uint32_t now_ms);
face_mind_action_t face_mind_touch_up(face_mind_t *m, int x, int y, uint32_t now_ms);

/* JSON status serialization (bounds-checked, valid escaped JSON).
 * Returns byte length written (excluding NUL), or -1 on error / truncation. */
int face_mind_status_json(const face_mind_t *m, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
