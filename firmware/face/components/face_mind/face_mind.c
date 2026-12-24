/*
 * face_mind: portable RGB565 "Glass Mind" interactive thought-graph and
 * "Swarm Terrarium" live multi-agent visualizer.
 *
 * Pure C99, zero dynamic allocation, tiny stack usage.
 */
#include "face_mind.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define MIND_DEFAULT_W       1024
#define MIND_DEFAULT_H       600
#define MIND_HEADER_H        54
#define MIND_FOOTER_H        66
#define MIND_TAP_SLOP_PX     24
#define MIND_TOUCH_PAD_PX    14
#define MIND_PI_F            3.14159265f

/* ---- Small utility helpers ---- */

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    while (*a != '\0' && *b != '\0') {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0');
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

uint16_t face_mind_rgb_to_565(uint32_t rgb)
{
    const int r = (int)((rgb >> 16) & 0xFFu);
    const int g = (int)((rgb >> 8) & 0xFFu);
    const int b = (int)(rgb & 0xFFu);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static uint32_t rgb565_to_24(uint16_t c)
{
    const uint32_t r5 = (uint32_t)((c >> 11) & 0x1Fu);
    const uint32_t g6 = (uint32_t)((c >> 5) & 0x3Fu);
    const uint32_t b5 = (uint32_t)(c & 0x1Fu);
    const uint32_t r8 = (r5 << 3) | (r5 >> 2);
    const uint32_t g8 = (g6 << 2) | (g6 >> 4);
    const uint32_t b8 = (b5 << 3) | (b5 >> 2);
    return (r8 << 16) | (g8 << 8) | b8;
}

static uint16_t blend565(uint16_t dst, uint16_t src, int alpha)
{
    if (alpha <= 0) return dst;
    if (alpha >= 255) return src;
    const int dr = (dst >> 11) & 0x1F;
    const int dg = (dst >> 5) & 0x3F;
    const int db = dst & 0x1F;
    const int sr = (src >> 11) & 0x1F;
    const int sg = (src >> 5) & 0x3F;
    const int sb = src & 0x1F;
    const int r = dr + (((sr - dr) * alpha) >> 8);
    const int g = dg + (((sg - dg) * alpha) >> 8);
    const int b = db + (((sb - db) * alpha) >> 8);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static void plot_pixel(uint16_t *fb, int sw, int sh, int px, int py, uint16_t col, int alpha)
{
    if (px < 0 || py < 0 || px >= sw || py >= sh || alpha <= 0) return;
    uint16_t *p = &fb[(size_t)py * (size_t)sw + (size_t)px];
    *p = blend565(*p, col, alpha);
}

/* ---- Enum <-> string converters ---- */

face_mind_mode_t face_mind_mode_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') return FACE_MIND_OFF;
    if (str_eq_ci(name, "mind") || str_eq_ci(name, "graph")) return FACE_MIND_MIND;
    if (str_eq_ci(name, "swarm") || str_eq_ci(name, "terrarium")) return FACE_MIND_SWARM;
    return FACE_MIND_OFF;
}

const char *face_mind_mode_name(face_mind_mode_t mode)
{
    switch (mode) {
    case FACE_MIND_MIND:  return "mind";
    case FACE_MIND_SWARM: return "swarm";
    default:              return "none";
    }
}

face_mind_node_kind_t face_mind_node_kind_from_name(const char *name)
{
    if (str_eq_ci(name, "root"))       return FACE_MIND_KIND_ROOT;
    if (str_eq_ci(name, "file"))       return FACE_MIND_KIND_FILE;
    if (str_eq_ci(name, "idea"))       return FACE_MIND_KIND_IDEA;
    if (str_eq_ci(name, "hypothesis")) return FACE_MIND_KIND_HYPOTHESIS;
    if (str_eq_ci(name, "finding"))    return FACE_MIND_KIND_FINDING;
    if (str_eq_ci(name, "deadend"))    return FACE_MIND_KIND_DEADEND;
    if (str_eq_ci(name, "agent"))      return FACE_MIND_KIND_AGENT;
    return FACE_MIND_KIND_IDEA;
}

const char *face_mind_node_kind_name(face_mind_node_kind_t kind)
{
    switch (kind) {
    case FACE_MIND_KIND_ROOT:       return "root";
    case FACE_MIND_KIND_FILE:       return "file";
    case FACE_MIND_KIND_IDEA:       return "idea";
    case FACE_MIND_KIND_HYPOTHESIS: return "hypothesis";
    case FACE_MIND_KIND_FINDING:    return "finding";
    case FACE_MIND_KIND_DEADEND:    return "deadend";
    case FACE_MIND_KIND_AGENT:      return "agent";
    default:                        return "idea";
    }
}

face_mind_node_state_t face_mind_node_state_from_name(const char *name)
{
    if (str_eq_ci(name, "active"))  return FACE_MIND_STATE_ACTIVE;
    if (str_eq_ci(name, "done"))    return FACE_MIND_STATE_DONE;
    if (str_eq_ci(name, "dim"))     return FACE_MIND_STATE_DIM;
    if (str_eq_ci(name, "pinned"))  return FACE_MIND_STATE_PINNED;
    if (str_eq_ci(name, "alert"))   return FACE_MIND_STATE_ALERT;
    if (str_eq_ci(name, "working")) return FACE_MIND_STATE_WORKING;
    if (str_eq_ci(name, "waiting")) return FACE_MIND_STATE_WAITING;
    if (str_eq_ci(name, "stalled")) return FACE_MIND_STATE_STALLED;
    if (str_eq_ci(name, "error"))   return FACE_MIND_STATE_ERROR;
    return FACE_MIND_STATE_ACTIVE;
}

const char *face_mind_node_state_name(face_mind_node_state_t state)
{
    switch (state) {
    case FACE_MIND_STATE_ACTIVE:  return "active";
    case FACE_MIND_STATE_DONE:    return "done";
    case FACE_MIND_STATE_DIM:     return "dim";
    case FACE_MIND_STATE_PINNED:  return "pinned";
    case FACE_MIND_STATE_ALERT:   return "alert";
    case FACE_MIND_STATE_WORKING: return "working";
    case FACE_MIND_STATE_WAITING: return "waiting";
    case FACE_MIND_STATE_STALLED: return "stalled";
    case FACE_MIND_STATE_ERROR:   return "error";
    default:                      return "active";
    }
}

face_mind_edge_kind_t face_mind_edge_kind_from_name(const char *name)
{
    if (str_eq_ci(name, "explore"))  return FACE_MIND_EDGE_EXPLORE;
    if (str_eq_ci(name, "link"))     return FACE_MIND_EDGE_LINK;
    if (str_eq_ci(name, "conflict")) return FACE_MIND_EDGE_CONFLICT;
    if (str_eq_ci(name, "packet"))   return FACE_MIND_EDGE_PACKET;
    return FACE_MIND_EDGE_LINK;
}

const char *face_mind_edge_kind_name(face_mind_edge_kind_t kind)
{
    switch (kind) {
    case FACE_MIND_EDGE_EXPLORE:  return "explore";
    case FACE_MIND_EDGE_LINK:     return "link";
    case FACE_MIND_EDGE_CONFLICT: return "conflict";
    case FACE_MIND_EDGE_PACKET:   return "packet";
    default:                      return "link";
    }
}

const char *face_mind_action_name(face_mind_action_kind_t kind)
{
    switch (kind) {
    case FACE_MIND_ACT_TAP:     return "tap";
    case FACE_MIND_ACT_PIN:     return "pin";
    case FACE_MIND_ACT_DISMISS: return "dismiss";
    case FACE_MIND_ACT_EXIT:    return "exit";
    default:                    return "none";
    }
}

/* ---- Default colors & node metrics ---- */

static uint16_t default_node_color(face_mind_node_kind_t kind, face_mind_node_state_t state)
{
    switch (state) {
    case FACE_MIND_STATE_DONE:    return face_mind_rgb_to_565(0x34D399u); /* emerald */
    case FACE_MIND_STATE_DIM:     return face_mind_rgb_to_565(0x64748Bu); /* slate */
    case FACE_MIND_STATE_PINNED:  return face_mind_rgb_to_565(0xFACC15u); /* gold */
    case FACE_MIND_STATE_ALERT:   return face_mind_rgb_to_565(0xF97316u); /* orange-amber */
    case FACE_MIND_STATE_WORKING: return face_mind_rgb_to_565(0x38BDF8u); /* cyan */
    case FACE_MIND_STATE_WAITING: return face_mind_rgb_to_565(0x94A3B8u); /* calm slate */
    case FACE_MIND_STATE_STALLED: return face_mind_rgb_to_565(0xF59E0Bu); /* amber */
    case FACE_MIND_STATE_ERROR:   return face_mind_rgb_to_565(0xEF4444u); /* red */
    default: break;
    }
    switch (kind) {
    case FACE_MIND_KIND_ROOT:       return face_mind_rgb_to_565(0x38BDF8u); /* sky cyan */
    case FACE_MIND_KIND_FILE:       return face_mind_rgb_to_565(0x60A5FAu); /* blue */
    case FACE_MIND_KIND_IDEA:       return face_mind_rgb_to_565(0xA78BFAu); /* violet */
    case FACE_MIND_KIND_HYPOTHESIS: return face_mind_rgb_to_565(0xFBBF24u); /* amber */
    case FACE_MIND_KIND_FINDING:    return face_mind_rgb_to_565(0x34D399u); /* emerald */
    case FACE_MIND_KIND_DEADEND:    return face_mind_rgb_to_565(0xFB7185u); /* rose */
    case FACE_MIND_KIND_AGENT:      return face_mind_rgb_to_565(0x2DD4BFu); /* teal */
    default:                        return face_mind_rgb_to_565(0x38BDF8u);
    }
}

static float default_node_radius(face_mind_mode_t mode, face_mind_node_kind_t kind)
{
    if (mode == FACE_MIND_SWARM) return 38.0f;
    switch (kind) {
    case FACE_MIND_KIND_ROOT:    return 34.0f;
    case FACE_MIND_KIND_FINDING: return 28.0f;
    case FACE_MIND_KIND_AGENT:   return 28.0f;
    case FACE_MIND_KIND_DEADEND: return 23.0f;
    default:                     return 26.0f;
    }
}

static float state_base_energy(face_mind_node_state_t st)
{
    switch (st) {
    case FACE_MIND_STATE_ACTIVE:
    case FACE_MIND_STATE_WORKING: return 0.48f;
    case FACE_MIND_STATE_ALERT:
    case FACE_MIND_STATE_STALLED:
    case FACE_MIND_STATE_ERROR:   return 0.72f;
    case FACE_MIND_STATE_PINNED:  return 0.55f;
    case FACE_MIND_STATE_DONE:    return 0.25f;
    case FACE_MIND_STATE_WAITING: return 0.18f;
    case FACE_MIND_STATE_DIM:     return 0.05f;
    default:                      return 0.30f;
    }
}

static void playfield_bounds(const face_mind_t *m, float *min_x, float *max_x,
                             float *min_y, float *max_y)
{
    const float vw = (float)((m->view_w > 0) ? m->view_w : MIND_DEFAULT_W);
    const float vh = (float)((m->view_h > 0) ? m->view_h : MIND_DEFAULT_H);
    const float mx = (m->mode == FACE_MIND_SWARM) ? 84.0f : 72.0f;
    const float top = (float)MIND_HEADER_H + ((m->mode == FACE_MIND_SWARM) ? 54.0f : 42.0f);
    const float bot = vh - (float)MIND_FOOTER_H - ((m->mode == FACE_MIND_SWARM) ? 62.0f : 46.0f);
    *min_x = (vw > mx * 2.5f) ? mx : vw * 0.15f;
    *max_x = (vw > mx * 2.5f) ? (vw - mx) : vw * 0.85f;
    *min_y = (bot > top + 20.0f) ? top : vh * 0.2f;
    *max_y = (bot > top + 20.0f) ? bot : vh * 0.8f;
}

static void swarm_anchor_for_slot(const face_mind_t *m, int rank, int total,
                                  float *ax, float *ay)
{
    float x0 = 0.0f, x1 = 0.0f, top = 0.0f, bot = 0.0f;
    playfield_bounds(m, &x0, &x1, &top, &bot);
    const float cx = 0.5f * (x0 + x1);
    const float cy = 0.5f * (top + bot);
    if (total <= 1) {
        *ax = cx;
        *ay = cy;
        return;
    }
    if (total <= 4) {
        const float span = (x1 - x0) * 0.78f;
        const float frac = (float)rank / (float)(total - 1);
        const float arc = sinf(frac * MIND_PI_F) * 28.0f;
        *ax = cx - span * 0.5f + span * frac;
        *ay = cy + 16.0f - arc;
        return;
    }
    /* Two-tier amphitheater arc (or oval for 5..12 agents) */
    const int top_n = (total + 1) / 2;
    const int bot_n = total - top_n;
    if (rank < top_n) {
        const float frac = (top_n > 1) ? ((float)rank / (float)(top_n - 1)) : 0.5f;
        const float span = (x1 - x0) * 0.86f;
        *ax = cx - span * 0.5f + span * frac;
        *ay = top + (bot - top) * 0.16f - sinf(frac * MIND_PI_F) * 12.0f;
    } else {
        const int br = rank - top_n;
        const float frac = (bot_n > 1) ? ((float)br / (float)(bot_n - 1)) : 0.5f;
        const float span = (x1 - x0) * 0.78f;
        *ax = cx - span * 0.5f + span * frac;
        *ay = top + (bot - top) * 0.80f + sinf(frac * MIND_PI_F) * 10.0f;
    }
}

/* ---- Lifecycle & mutation API ---- */

void face_mind_init(face_mind_t *m)
{
    if (m == NULL) return;
    memset(m, 0, sizeof(*m));
    m->mode = FACE_MIND_OFF;
    m->view_w = MIND_DEFAULT_W;
    m->view_h = MIND_DEFAULT_H;
    m->selected_idx = -1;
    m->touch_node_idx = -1;
}

void face_mind_clear(face_mind_t *m)
{
    if (m == NULL) return;
    const int vw = (m->view_w > 0) ? m->view_w : MIND_DEFAULT_W;
    const int vh = (m->view_h > 0) ? m->view_h : MIND_DEFAULT_H;
    memset(m, 0, sizeof(*m));
    m->mode = FACE_MIND_OFF;
    m->view_w = vw;
    m->view_h = vh;
    m->selected_idx = -1;
    m->touch_node_idx = -1;
}

void face_mind_set_viewport(face_mind_t *m, int w, int h)
{
    if (m == NULL || w <= 0 || h <= 0) return;
    if (m->view_w > 0 && m->view_h > 0 && (m->view_w != w || m->view_h != h)) {
        const float sx = (float)w / (float)m->view_w;
        const float sy = (float)h / (float)m->view_h;
        for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
            if (!m->nodes[i].used) continue;
            m->nodes[i].x *= sx;
            m->nodes[i].y *= sy;
        }
    }
    m->view_w = w;
    m->view_h = h;
}

void face_mind_set_mode(face_mind_t *m, face_mind_mode_t mode, const char *title)
{
    if (m == NULL) return;
    m->mode = mode;
    if (title != NULL) {
        copy_str(m->title, sizeof(m->title), title);
    }
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        if (m->nodes[i].used) {
            m->nodes[i].radius = default_node_radius(mode, m->nodes[i].kind);
        }
    }
    if (mode == FACE_MIND_OFF) {
        m->touch_active = false;
        m->touch_swallow = false;
        m->touch_node_idx = -1;
    }
}

int face_mind_find_node(const face_mind_t *m, const char *id)
{
    if (m == NULL || id == NULL || id[0] == '\0') return -1;
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        if (m->nodes[i].used && strcmp(m->nodes[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

int face_mind_upsert_node(face_mind_t *m, const face_mind_node_spec_t *spec)
{
    if (m == NULL || spec == NULL || spec->id == NULL || spec->id[0] == '\0') {
        return -1;
    }
    int idx = face_mind_find_node(m, spec->id);
    const bool is_new = (idx < 0);
    if (is_new) {
        for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
            if (!m->nodes[i].used) {
                idx = i;
                break;
            }
        }
        if (idx < 0) return -1; /* full */
    }

    face_mind_node_t *nd = &m->nodes[idx];
    if (is_new) {
        memset(nd, 0, sizeof(*nd));
        nd->used = true;
        copy_str(nd->id, sizeof(nd->id), spec->id);
        copy_str(nd->label, sizeof(nd->label),
                 (spec->label != NULL && spec->label[0] != '\0') ? spec->label : spec->id);
        if (spec->subtitle != NULL) {
            copy_str(nd->subtitle, sizeof(nd->subtitle), spec->subtitle);
        }
        nd->phase = (float)idx * 0.91f;
    } else {
        if (spec->label != NULL && spec->label[0] != '\0') {
            copy_str(nd->label, sizeof(nd->label), spec->label);
        }
        if (spec->subtitle != NULL) {
            copy_str(nd->subtitle, sizeof(nd->subtitle), spec->subtitle);
        }
    }

    nd->kind = spec->kind;
    nd->state = spec->state;
    nd->pinned = spec->pinned || (spec->state == FACE_MIND_STATE_PINNED);
    if (nd->pinned && nd->prev_state == FACE_MIND_STATE_PINNED) {
        nd->prev_state = FACE_MIND_STATE_ACTIVE;
    }
    if (!nd->pinned && spec->state != FACE_MIND_STATE_PINNED) {
        nd->prev_state = spec->state;
    }
    nd->dismissed = (spec->state == FACE_MIND_STATE_DIM);
    nd->color = (spec->color != 0u) ? spec->color : default_node_color(spec->kind, spec->state);
    nd->energy = (spec->energy > 0.0f) ? clampf(spec->energy, 0.0f, 1.0f)
                                       : state_base_energy(spec->state);
    nd->radius = default_node_radius(m->mode, nd->kind);

    float min_x = 0.0f, max_x = 0.0f, min_y = 0.0f, max_y = 0.0f;
    playfield_bounds(m, &min_x, &max_x, &min_y, &max_y);

    if (spec->has_pos) {
        float px = spec->x;
        float py = spec->y;
        if (px >= 0.0f && px <= 1.0f && py >= 0.0f && py <= 1.0f) {
            px = min_x + px * (max_x - min_x);
            py = min_y + py * (max_y - min_y);
        }
        nd->x = clampf(px, min_x, max_x);
        nd->y = clampf(py, min_y, max_y);
        nd->vx = 0.0f;
        nd->vy = 0.0f;
        nd->explicit_pos = true;
    } else if (is_new) {
        nd->explicit_pos = false;
        if (m->mode == FACE_MIND_SWARM) {
            int active_cnt = 0;
            for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
                if (m->nodes[i].used) active_cnt++;
            }
            const int cap_n = (active_cnt > FACE_MIND_MAX_SWARM_AGENTS)
                                  ? FACE_MIND_MAX_SWARM_AGENTS : active_cnt;
            int rank = 0;
            for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
                if (!m->nodes[i].used) continue;
                if (i == idx || !m->nodes[i].explicit_pos) {
                    swarm_anchor_for_slot(m, rank % cap_n, cap_n, &m->nodes[i].x, &m->nodes[i].y);
                    m->nodes[i].vx = 0.0f;
                    m->nodes[i].vy = 0.0f;
                }
                rank++;
            }
        } else if (nd->kind == FACE_MIND_KIND_ROOT) {
            nd->x = 0.5f * (min_x + max_x);
            nd->y = 0.5f * (min_y + max_y);
        } else {
            /* Deterministic golden-angle spiral so nodes start spread cleanly */
            const float angle = (float)idx * 2.39996323f;
            const float ring = 155.0f + 26.0f * sqrtf((float)(idx + 1));
            const float cx = 0.5f * (min_x + max_x);
            const float cy = 0.5f * (min_y + max_y);
            nd->x = clampf(cx + cosf(angle) * ring * 1.35f, min_x, max_x);
            nd->y = clampf(cy + sinf(angle) * ring * 0.85f, min_y, max_y);
        }
        nd->vx = 0.0f;
        nd->vy = 0.0f;
    }

    return idx;
}

bool face_mind_remove_node(face_mind_t *m, const char *id)
{
    const int idx = face_mind_find_node(m, id);
    if (idx < 0) return false;
    m->nodes[idx].used = false;
    if (m->selected_idx == idx) m->selected_idx = -1;
    if (m->touch_node_idx == idx) {
        m->touch_active = false;
        m->touch_node_idx = -1;
    }
    for (int i = 0; i < FACE_MIND_MAX_EDGES; i++) {
        if (m->edges[i].used && (m->edges[i].from_idx == idx || m->edges[i].to_idx == idx)) {
            m->edges[i].used = false;
        }
    }
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        if (m->packets[i].active &&
            (m->packets[i].from_idx == idx || m->packets[i].to_idx == idx)) {
            m->packets[i].active = false;
        }
    }
    return true;
}

int face_mind_add_edge(face_mind_t *m, const char *from_id, const char *to_id,
                       face_mind_edge_kind_t kind, const char *label)
{
    if (m == NULL || from_id == NULL || to_id == NULL) return -1;
    const int fi = face_mind_find_node(m, from_id);
    const int ti = face_mind_find_node(m, to_id);
    if (fi < 0 || ti < 0 || fi == ti) return -1;

    /* Update existing identical directed edge to avoid duplicates on patches */
    int free_slot = -1;
    for (int i = 0; i < FACE_MIND_MAX_EDGES; i++) {
        if (m->edges[i].used) {
            if (m->edges[i].from_idx == fi && m->edges[i].to_idx == ti) {
                m->edges[i].kind = kind;
                if (label != NULL) {
                    copy_str(m->edges[i].label, sizeof(m->edges[i].label), label);
                }
                return i;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) return -1;

    face_mind_edge_t *e = &m->edges[free_slot];
    memset(e, 0, sizeof(*e));
    e->used = true;
    e->from_idx = (int16_t)fi;
    e->to_idx = (int16_t)ti;
    copy_str(e->from_id, sizeof(e->from_id), from_id);
    copy_str(e->to_id, sizeof(e->to_id), to_id);
    e->kind = kind;
    if (label != NULL) {
        copy_str(e->label, sizeof(e->label), label);
    }
    return free_slot;
}

int face_mind_spawn_packet(face_mind_t *m, const char *from_id, const char *to_id,
                           uint16_t color, const char *label)
{
    if (m == NULL || from_id == NULL || to_id == NULL) return -1;
    const int fi = face_mind_find_node(m, from_id);
    const int ti = face_mind_find_node(m, to_id);
    if (fi < 0 || ti < 0 || fi == ti) return -1;

    int free_slot = -1;
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        if (!m->packets[i].active) {
            free_slot = i;
            break;
        }
    }
    if (free_slot < 0) return -1;

    face_mind_packet_t *pkt = &m->packets[free_slot];
    memset(pkt, 0, sizeof(*pkt));
    pkt->active = true;
    pkt->from_idx = (int16_t)fi;
    pkt->to_idx = (int16_t)ti;
    pkt->t = 0.0f;
    pkt->speed = (m->mode == FACE_MIND_SWARM) ? 0.72f : 0.85f;
    pkt->color = (color != 0u) ? color : face_mind_rgb_to_565(0x38BDF8u);
    if (label != NULL) {
        copy_str(pkt->label, sizeof(pkt->label), label);
    }
    /* Departure flash on source node */
    m->nodes[fi].energy = clampf(m->nodes[fi].energy + 0.4f, 0.0f, 1.0f);
    return free_slot;
}

/* ---- Simulation tick (spring-force layout + packets + animation) ---- */

static void tick_step(face_mind_t *m, float dt)
{
    m->anim_s += dt;

    /* Advance flying packets */
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        face_mind_packet_t *pkt = &m->packets[i];
        if (!pkt->active) continue;
        if (pkt->from_idx < 0 || pkt->from_idx >= FACE_MIND_MAX_NODES ||
            pkt->to_idx < 0 || pkt->to_idx >= FACE_MIND_MAX_NODES ||
            !m->nodes[pkt->from_idx].used || !m->nodes[pkt->to_idx].used) {
            pkt->active = false;
            continue;
        }
        pkt->t += pkt->speed * dt;
        if (pkt->t >= 1.0f) {
            m->nodes[pkt->to_idx].energy = 1.0f;
            pkt->active = false;
        }
    }

    /* Update node phase & energy decay */
    int active_nodes[FACE_MIND_MAX_NODES];
    int n_active = 0;
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        face_mind_node_t *nd = &m->nodes[i];
        if (!nd->used) continue;
        active_nodes[n_active++] = i;
        nd->phase += dt;
        const float target_e = state_base_energy(nd->state);
        nd->energy += (target_e - nd->energy) * clampf(dt * 2.2f, 0.0f, 1.0f);
    }
    if (n_active == 0) return;

    float min_x = 0.0f, max_x = 0.0f, min_y = 0.0f, max_y = 0.0f;
    playfield_bounds(m, &min_x, &max_x, &min_y, &max_y);
    const float cx = 0.5f * (min_x + max_x);
    const float cy = 0.5f * (min_y + max_y);

    float fx[FACE_MIND_MAX_NODES];
    float fy[FACE_MIND_MAX_NODES];
    memset(fx, 0, sizeof(fx));
    memset(fy, 0, sizeof(fy));

    if (m->mode == FACE_MIND_SWARM) {
        /* Gentle terrarium slot anchors + soft pairwise separation */
        const int cap_n = (n_active > FACE_MIND_MAX_SWARM_AGENTS)
                              ? FACE_MIND_MAX_SWARM_AGENTS : n_active;
        for (int k = 0; k < n_active; k++) {
            const int idx = active_nodes[k];
            const face_mind_node_t *nd = &m->nodes[idx];
            if (nd->pinned || (m->touch_active && m->touch_dragged && m->touch_node_idx == idx)) {
                continue;
            }
            float ax = cx, ay = cy;
            swarm_anchor_for_slot(m, k % cap_n, cap_n, &ax, &ay);
            fx[idx] += (ax - nd->x) * 8.0f;
            fy[idx] += (ay - nd->y) * 8.0f;
        }
        for (int a = 0; a < n_active; a++) {
            const int ia = active_nodes[a];
            for (int b = a + 1; b < n_active; b++) {
                const int ib = active_nodes[b];
                float dx = m->nodes[ib].x - m->nodes[ia].x;
                float dy = m->nodes[ib].y - m->nodes[ia].y;
                float d2 = dx * dx + dy * dy;
                if (d2 < 1.0f) {
                    dx = 1.0f;
                    dy = 0.5f;
                    d2 = 1.25f;
                }
                const float min_sep = 128.0f;
                if (d2 < min_sep * min_sep) {
                    const float d = sqrtf(d2);
                    const float push = (min_sep - d) * 6.0f;
                    const float ux = dx / d;
                    const float uy = dy / d;
                    fx[ia] -= ux * push;
                    fy[ia] -= uy * push;
                    fx[ib] += ux * push;
                    fy[ib] += uy * push;
                }
            }
        }
    } else {
        /* Glass Mind spring-force layout */
        /* 1. Softened pairwise Coulomb repulsion */
        const float k_rep = 460000.0f;
        for (int a = 0; a < n_active; a++) {
            const int ia = active_nodes[a];
            for (int b = a + 1; b < n_active; b++) {
                const int ib = active_nodes[b];
                float dx = m->nodes[ib].x - m->nodes[ia].x;
                float dy = m->nodes[ib].y - m->nodes[ia].y;
                float d2 = dx * dx + dy * dy;
                if (d2 < 4.0f) {
                    dx = (float)((ia % 3) - 1) + 0.7f;
                    dy = (float)((ib % 3) - 1) - 0.5f;
                    d2 = dx * dx + dy * dy + 1.0f;
                }
                const float d = sqrtf(d2);
                float mag = k_rep / (d2 + 1600.0f);
                if (mag > 480.0f) mag = 480.0f;
                const float ux = dx / d;
                const float uy = dy / d;
                fx[ia] -= ux * mag;
                fy[ia] -= uy * mag;
                fx[ib] += ux * mag;
                fy[ib] += uy * mag;
            }
        }

        /* 2. Hooke spring forces along directed edges */
        for (int i = 0; i < FACE_MIND_MAX_EDGES; i++) {
            const face_mind_edge_t *e = &m->edges[i];
            if (!e->used) continue;
            if (e->from_idx < 0 || e->from_idx >= FACE_MIND_MAX_NODES ||
                e->to_idx < 0 || e->to_idx >= FACE_MIND_MAX_NODES) continue;
            const face_mind_node_t *na = &m->nodes[e->from_idx];
            const face_mind_node_t *nb = &m->nodes[e->to_idx];
            if (!na->used || !nb->used) continue;

            const float dx = nb->x - na->x;
            const float dy = nb->y - na->y;
            const float d = sqrtf(dx * dx + dy * dy + 1.0f);
            const float rest = (e->kind == FACE_MIND_EDGE_CONFLICT) ? 255.0f : 220.0f;
            const float k_spr = (e->kind == FACE_MIND_EDGE_CONFLICT) ? 1.6f : 2.2f;
            float pull = clampf((d - rest) * k_spr, -350.0f, 350.0f);
            const float ux = dx / d;
            const float uy = dy / d;
            fx[e->from_idx] += ux * pull;
            fy[e->from_idx] += uy * pull;
            fx[e->to_idx]   -= ux * pull;
            fy[e->to_idx]   -= uy * pull;
        }

        /* 3. Gentle centering gravity (stronger for root) */
        for (int k = 0; k < n_active; k++) {
            const int idx = active_nodes[k];
            const face_mind_node_t *nd = &m->nodes[idx];
            const float kg = (nd->kind == FACE_MIND_KIND_ROOT) ? 2.2f : 0.24f;
            fx[idx] += (cx - nd->x) * kg;
            fy[idx] += (cy - nd->y) * kg;
        }
    }

    /* Integrate velocities & positions with strong damping */
    const float damp = clampf(1.0f - 5.2f * dt, 0.25f, 0.99f);
    for (int k = 0; k < n_active; k++) {
        const int idx = active_nodes[k];
        face_mind_node_t *nd = &m->nodes[idx];
        if (nd->pinned || (m->touch_active && m->touch_dragged && m->touch_node_idx == idx)) {
            nd->vx = 0.0f;
            nd->vy = 0.0f;
            continue;
        }
        nd->vx = (nd->vx + fx[idx] * dt) * damp;
        nd->vy = (nd->vy + fy[idx] * dt) * damp;

        const float spd2 = nd->vx * nd->vx + nd->vy * nd->vy;
        const float max_spd = 260.0f;
        if (spd2 > max_spd * max_spd) {
            const float inv = max_spd / sqrtf(spd2);
            nd->vx *= inv;
            nd->vy *= inv;
        }

        nd->x += nd->vx * dt;
        nd->y += nd->vy * dt;

        if (nd->x < min_x) { nd->x = min_x; if (nd->vx < 0.0f) nd->vx = 0.0f; }
        if (nd->x > max_x) { nd->x = max_x; if (nd->vx > 0.0f) nd->vx = 0.0f; }
        if (nd->y < min_y) { nd->y = min_y; if (nd->vy < 0.0f) nd->vy = 0.0f; }
        if (nd->y > max_y) { nd->y = max_y; if (nd->vy > 0.0f) nd->vy = 0.0f; }
    }
}

void face_mind_tick(face_mind_t *m, uint32_t dt_ms)
{
    if (m == NULL || dt_ms == 0u) return;
    m->elapsed_ms += dt_ms;
    if (m->mode == FACE_MIND_OFF) return;

    /* Substep large jumps so spring physics never diverges */
    uint32_t rem = dt_ms;
    int substeps = 0;
    while (rem > 0u && substeps < 20) {
        const uint32_t step = (rem > 25u) ? 25u : rem;
        tick_step(m, (float)step * 0.001f);
        rem -= step;
        substeps++;
    }
}

/* ---- Hit-target geometry helpers ---- */

face_rect_t face_mind_exit_rect(int sw, int sh)
{
    face_rect_t r = { 0, 0, 0, 0, false };
    if (sw <= 0 || sh <= 0) return r;
    const int bw = clampi(sw / 9, 86, 128);
    const int bh = clampi(sh / 14, 34, 46);
    r.x1 = sw - 16;
    r.y1 = sh - 12;
    r.x0 = clampi(r.x1 - bw, 0, r.x1);
    r.y0 = clampi(r.y1 - bh, 0, r.y1);
    r.valid = (r.x1 > r.x0 && r.y1 > r.y0);
    return r;
}

face_rect_t face_mind_dismiss_rect(const face_mind_t *m, int sw, int sh)
{
    face_rect_t r = { 0, 0, 0, 0, false };
    if (m == NULL || m->mode == FACE_MIND_OFF || sw <= 0 || sh <= 0) return r;
    if (m->selected_idx < 0 || m->selected_idx >= FACE_MIND_MAX_NODES) return r;
    const face_mind_node_t *nd = &m->nodes[m->selected_idx];
    if (!nd->used || nd->dismissed) return r;

    const face_rect_t er = face_mind_exit_rect(sw, sh);
    const int bw = clampi(sw / 8, 98, 138);
    r.x1 = er.x0 - 12;
    r.x0 = clampi(r.x1 - bw, 0, r.x1);
    r.y0 = er.y0;
    r.y1 = er.y1;
    r.valid = (r.x1 > r.x0 && r.y1 > r.y0);
    return r;
}

static bool rect_contains(face_rect_t r, int x, int y, int pad)
{
    if (!r.valid) return false;
    return (x >= r.x0 - pad && x < r.x1 + pad && y >= r.y0 - pad && y < r.y1 + pad);
}

static int hit_test_node(const face_mind_t *m, int x, int y)
{
    int best_idx = -1;
    float best_d2 = 1e9f;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
            const face_mind_node_t *nd = &m->nodes[i];
            if (!nd->used) continue;
            /* Prefer non-dismissed nodes on pass 0 */
            if (pass == 0 && nd->dismissed) continue;
            if (pass == 1 && !nd->dismissed) continue;
            const float r = nd->radius + (float)MIND_TOUCH_PAD_PX;
            const float dx = (float)x - nd->x;
            const float dy = (float)y - nd->y;
            const float d2 = dx * dx + dy * dy;
            if (d2 <= r * r && d2 < best_d2) {
                best_d2 = d2;
                best_idx = i;
            }
        }
        if (best_idx >= 0) break;
    }
    return best_idx;
}

static void toggle_pin_node(face_mind_t *m, int idx, face_mind_action_t *act)
{
    face_mind_node_t *nd = &m->nodes[idx];
    nd->pinned = !nd->pinned;
    if (nd->pinned) {
        if (nd->state != FACE_MIND_STATE_PINNED) {
            nd->prev_state = nd->state;
        }
        nd->state = FACE_MIND_STATE_PINNED;
        nd->explicit_pos = true;
        nd->dismissed = false;
        nd->vx = 0.0f;
        nd->vy = 0.0f;
        nd->energy = 1.0f;
    } else {
        nd->state = (nd->prev_state != FACE_MIND_STATE_PINNED)
                        ? nd->prev_state : FACE_MIND_STATE_ACTIVE;
    }
    m->selected_idx = idx;
    act->kind = FACE_MIND_ACT_PIN;
    copy_str(act->node_id, sizeof(act->node_id), nd->id);
    act->pinned = nd->pinned;
    act->consumed = true;
}

/* ---- Touch interaction ---- */

face_mind_action_t face_mind_touch_down(face_mind_t *m, int x, int y, uint32_t now_ms)
{
    face_mind_action_t act;
    memset(&act, 0, sizeof(act));
    if (m == NULL || m->mode == FACE_MIND_OFF) return act;

    const int vw = (m->view_w > 0) ? m->view_w : MIND_DEFAULT_W;
    const int vh = (m->view_h > 0) ? m->view_h : MIND_DEFAULT_H;

    /* 1. Bottom-right EXIT pill */
    if (rect_contains(face_mind_exit_rect(vw, vh), x, y, 6)) {
        m->touch_active = false;
        m->touch_swallow = true;
        m->touch_node_idx = -1;
        act.kind = FACE_MIND_ACT_EXIT;
        act.consumed = true;
        return act;
    }

    /* 2. Selected-node DISMISS pill */
    if (rect_contains(face_mind_dismiss_rect(m, vw, vh), x, y, 6)) {
        const int sidx = m->selected_idx;
        if (sidx >= 0 && sidx < FACE_MIND_MAX_NODES && m->nodes[sidx].used) {
            face_mind_node_t *nd = &m->nodes[sidx];
            nd->dismissed = true;
            nd->pinned = false;
            nd->state = FACE_MIND_STATE_DIM;
            nd->energy = 0.0f;
            copy_str(act.node_id, sizeof(act.node_id), nd->id);
            act.kind = FACE_MIND_ACT_DISMISS;
            act.consumed = true;
            m->selected_idx = -1;
        }
        m->touch_active = false;
        m->touch_swallow = true;
        m->touch_node_idx = -1;
        return act;
    }

    /* 3. Hit-test nodes */
    const int nidx = hit_test_node(m, x, y);
    m->touch_swallow = false;
    m->touch_long_fired = false;
    m->touch_dragged = false;
    m->touch_start_x = x;
    m->touch_start_y = y;
    m->touch_last_x = x;
    m->touch_last_y = y;
    m->touch_down_ms = (now_ms > 0u) ? now_ms : m->elapsed_ms;

    if (nidx >= 0) {
        m->touch_active = true;
        m->touch_node_idx = nidx;
    } else {
        m->touch_active = false;
        m->touch_node_idx = -1;
        m->selected_idx = -1;
    }
    act.consumed = true;
    return act;
}

face_mind_action_t face_mind_touch_move(face_mind_t *m, int x, int y, uint32_t now_ms)
{
    face_mind_action_t act;
    memset(&act, 0, sizeof(act));
    if (m == NULL || m->mode == FACE_MIND_OFF) return act;

    act.consumed = true;
    if (m->touch_swallow || !m->touch_active ||
        m->touch_node_idx < 0 || m->touch_node_idx >= FACE_MIND_MAX_NODES ||
        !m->nodes[m->touch_node_idx].used) {
        return act;
    }

    const int dx = x - m->touch_start_x;
    const int dy = y - m->touch_start_y;
    const int dist2 = dx * dx + dy * dy;
    const uint32_t cur_ms = (now_ms > 0u) ? now_ms : m->elapsed_ms;
    const uint32_t held_ms = cur_ms - m->touch_down_ms;

    m->touch_last_x = x;
    m->touch_last_y = y;

    if (dist2 > MIND_TAP_SLOP_PX * MIND_TAP_SLOP_PX) {
        m->touch_dragged = true;
    }

    if (!m->touch_dragged && !m->touch_long_fired && held_ms >= FACE_MIND_LONG_PRESS_MS) {
        m->touch_long_fired = true;
        toggle_pin_node(m, m->touch_node_idx, &act);
        return act;
    }

    if (m->touch_dragged && !m->touch_long_fired) {
        float min_x = 0.0f, max_x = 0.0f, min_y = 0.0f, max_y = 0.0f;
        playfield_bounds(m, &min_x, &max_x, &min_y, &max_y);
        face_mind_node_t *nd = &m->nodes[m->touch_node_idx];
        nd->x = clampf((float)x, min_x, max_x);
        nd->y = clampf((float)y, min_y, max_y);
        nd->vx = 0.0f;
        nd->vy = 0.0f;
        nd->explicit_pos = true;
    }

    return act;
}

face_mind_action_t face_mind_touch_up(face_mind_t *m, int x, int y, uint32_t now_ms)
{
    face_mind_action_t act;
    memset(&act, 0, sizeof(act));
    if (m == NULL || m->mode == FACE_MIND_OFF) return act;

    act.consumed = true;
    if (m->touch_swallow) {
        m->touch_swallow = false;
        m->touch_active = false;
        m->touch_node_idx = -1;
        return act;
    }
    if (!m->touch_active || m->touch_node_idx < 0 ||
        m->touch_node_idx >= FACE_MIND_MAX_NODES ||
        !m->nodes[m->touch_node_idx].used) {
        m->touch_active = false;
        m->touch_node_idx = -1;
        return act;
    }

    const int idx = m->touch_node_idx;
    face_mind_node_t *nd = &m->nodes[idx];
    m->touch_active = false;
    m->touch_node_idx = -1;

    if (m->touch_long_fired) {
        return act;
    }

    const int dx = x - m->touch_start_x;
    const int dy = y - m->touch_start_y;
    const int dist2 = dx * dx + dy * dy;
    const uint32_t cur_ms = (now_ms > 0u) ? now_ms : m->elapsed_ms;
    const uint32_t held_ms = cur_ms - m->touch_down_ms;

    /* Fast swipe / flick >90 px dismisses node */
    if (dist2 > FACE_MIND_FLICK_PX * FACE_MIND_FLICK_PX) {
        nd->dismissed = true;
        nd->pinned = false;
        nd->state = FACE_MIND_STATE_DIM;
        nd->energy = 0.0f;
        if (m->selected_idx == idx) {
            m->selected_idx = -1;
        }
        act.kind = FACE_MIND_ACT_DISMISS;
        copy_str(act.node_id, sizeof(act.node_id), nd->id);
        return act;
    }

    /* Long-press released without intervening move calls */
    if (!m->touch_dragged && dist2 <= MIND_TAP_SLOP_PX * MIND_TAP_SLOP_PX &&
        held_ms >= FACE_MIND_LONG_PRESS_MS) {
        toggle_pin_node(m, idx, &act);
        return act;
    }

    /* Clean tap -> select node */
    if (!m->touch_dragged && dist2 <= MIND_TAP_SLOP_PX * MIND_TAP_SLOP_PX) {
        m->selected_idx = idx;
        nd->energy = 1.0f;
        act.kind = FACE_MIND_ACT_TAP;
        copy_str(act.node_id, sizeof(act.node_id), nd->id);
        act.pinned = nd->pinned;
        return act;
    }

    return act;
}

/* ---- RGB565 vector drawing primitives ---- */

static void fill_rrect(uint16_t *fb, int sw, int sh,
                       int bx0, int by0, int bx1, int by1, int rad,
                       uint32_t fill_rgb, int fill_a,
                       uint32_t border_rgb, int border_a, int border_w)
{
    const int rx0 = clampi(bx0, 0, sw);
    const int ry0 = clampi(by0, 0, sh);
    const int rx1 = clampi(bx1, rx0, sw);
    const int ry1 = clampi(by1, ry0, sh);
    if (rx1 <= rx0 || ry1 <= ry0) return;

    const int rw = bx1 - bx0;
    const int rh = by1 - by0;
    if (rad * 2 > rw) rad = rw / 2;
    if (rad * 2 > rh) rad = rh / 2;
    if (rad < 0) rad = 0;

    const uint16_t fcol = face_mind_rgb_to_565(fill_rgb);
    const uint16_t bcol = face_mind_rgb_to_565(border_rgb);
    const float r_out = (float)rad;
    const float r_in = (float)(rad - border_w);

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const int dy_top = (by0 + rad) - py;
        const int dy_bot = py - (by1 - 1 - rad);
        const int cy_off = (dy_top > 0) ? dy_top : ((dy_bot > 0) ? dy_bot : 0);

        if (cy_off == 0) {
            const int ix0 = clampi(bx0 + border_w, rx0, rx1);
            const int ix1 = clampi(bx1 - border_w, ix0, rx1);
            const bool tb = (py < by0 + border_w || py >= by1 - border_w);
            if (tb && border_w > 0 && border_a > 0) {
                for (int px = rx0; px < rx1; px++) row[px] = blend565(row[px], bcol, border_a);
            } else {
                if (border_w > 0 && border_a > 0) {
                    for (int px = rx0; px < ix0; px++) row[px] = blend565(row[px], bcol, border_a);
                    for (int px = ix1; px < rx1; px++) row[px] = blend565(row[px], bcol, border_a);
                }
                if (fill_a > 0) {
                    for (int px = ix0; px < ix1; px++) row[px] = blend565(row[px], fcol, fill_a);
                }
            }
            continue;
        }

        for (int px = rx0; px < rx1; px++) {
            const int dx_l = (bx0 + rad) - px;
            const int dx_r = px - (bx1 - 1 - rad);
            const int cx_off = (dx_l > 0) ? dx_l : ((dx_r > 0) ? dx_r : 0);
            if (cx_off == 0) {
                const bool edge = (py < by0 + border_w || py >= by1 - border_w);
                if (edge && border_w > 0 && border_a > 0) {
                    row[px] = blend565(row[px], bcol, border_a);
                } else if (fill_a > 0) {
                    row[px] = blend565(row[px], fcol, fill_a);
                }
                continue;
            }
            const float dist = sqrtf((float)(cx_off * cx_off + cy_off * cy_off));
            if (dist > r_out + 0.5f) continue;
            float cov = r_out + 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            if (border_w > 0 && border_a > 0 && dist >= r_in) {
                const int a = (int)((float)border_a * cov);
                if (a > 0) row[px] = blend565(row[px], bcol, a);
            } else if (fill_a > 0) {
                const int a = (int)((float)fill_a * cov);
                if (a > 0) row[px] = blend565(row[px], fcol, a);
            }
        }
    }
}

static void fill_circle_aa(uint16_t *fb, int sw, int sh,
                           float cx, float cy, float rad, uint16_t col, int alpha)
{
    if (alpha <= 0 || rad <= 0.1f) return;
    const int ri = (int)ceilf(rad) + 1;
    const int rx0 = clampi((int)floorf(cx) - ri, 0, sw);
    const int rx1 = clampi((int)ceilf(cx) + ri + 1, rx0, sw);
    const int ry0 = clampi((int)floorf(cy) - ri, 0, sh);
    const int ry1 = clampi((int)ceilf(cy) + ri + 1, ry0, sh);
    const float r_hi = rad + 0.6f;
    const float r_hi2 = r_hi * r_hi;
    const float r_lo = (rad > 0.6f) ? (rad - 0.6f) : 0.0f;
    const float r_lo2 = r_lo * r_lo;

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float dy = (float)py - cy;
        const float dy2 = dy * dy;
        for (int px = rx0; px < rx1; px++) {
            const float dx = (float)px - cx;
            const float d2 = dx * dx + dy2;
            if (d2 >= r_hi2) continue;
            if (d2 <= r_lo2) {
                row[px] = blend565(row[px], col, alpha);
            } else {
                const float cov = clampf((r_hi - sqrtf(d2)) / 1.2f, 0.0f, 1.0f);
                const int a = (int)((float)alpha * cov);
                if (a > 0) row[px] = blend565(row[px], col, a);
            }
        }
    }
}

static void draw_halo(uint16_t *fb, int sw, int sh,
                      float cx, float cy, float r_inner, float r_outer,
                      uint16_t col, int max_alpha)
{
    if (max_alpha <= 0 || r_outer <= r_inner) return;
    const int ri = (int)ceilf(r_outer) + 1;
    const int rx0 = clampi((int)floorf(cx) - ri, 0, sw);
    const int rx1 = clampi((int)ceilf(cx) + ri + 1, rx0, sw);
    const int ry0 = clampi((int)floorf(cy) - ri, 0, sh);
    const int ry1 = clampi((int)ceilf(cy) + ri + 1, ry0, sh);
    const float ro2 = r_outer * r_outer;
    const float ri2 = (r_inner > 0.0f) ? (r_inner * r_inner) : 0.0f;
    const float span = r_outer - r_inner;

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float dy = (float)py - cy;
        const float dy2 = dy * dy;
        for (int px = rx0; px < rx1; px++) {
            const float dx = (float)px - cx;
            const float d2 = dx * dx + dy2;
            if (d2 >= ro2 || d2 < ri2) continue;
            const float d = sqrtf(d2);
            const float falloff = 1.0f - (d - r_inner) / span;
            const int a = (int)((float)max_alpha * falloff * falloff);
            if (a > 0) row[px] = blend565(row[px], col, a);
        }
    }
}

static void draw_ring_aa(uint16_t *fb, int sw, int sh,
                         float cx, float cy, float rad, float half_w,
                         uint16_t col, int alpha)
{
    if (alpha <= 0 || rad <= 0.5f) return;
    const float r_out = rad + half_w + 0.7f;
    const float r_in = (rad - half_w - 0.7f > 0.0f) ? (rad - half_w - 0.7f) : 0.0f;
    const float ro2 = r_out * r_out;
    const float ri2 = r_in * r_in;
    const int ri = (int)ceilf(r_out) + 1;
    const int rx0 = clampi((int)floorf(cx) - ri, 0, sw);
    const int rx1 = clampi((int)ceilf(cx) + ri + 1, rx0, sw);
    const int ry0 = clampi((int)floorf(cy) - ri, 0, sh);
    const int ry1 = clampi((int)ceilf(cy) + ri + 1, ry0, sh);

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float dy = (float)py - cy;
        const float dy2 = dy * dy;
        for (int px = rx0; px < rx1; px++) {
            const float dx = (float)px - cx;
            const float d2 = dx * dx + dy2;
            if (d2 > ro2 || d2 < ri2) continue;
            const float dist_edge = fabsf(sqrtf(d2) - rad);
            if (dist_edge > half_w + 0.7f) continue;
            const float cov = clampf((half_w + 0.7f - dist_edge) / 1.2f, 0.0f, 1.0f);
            const int a = (int)((float)alpha * cov);
            if (a > 0) row[px] = blend565(row[px], col, a);
        }
    }
}

static void draw_capsule_aa(uint16_t *fb, int sw, int sh,
                            float ax, float ay, float bx, float by,
                            float rad, uint16_t col, int alpha)
{
    if (alpha <= 0) return;
    const float vx = bx - ax;
    const float vy = by - ay;
    const float len2 = vx * vx + vy * vy;
    if (len2 < 0.01f) {
        fill_circle_aa(fb, sw, sh, ax, ay, rad, col, alpha);
        return;
    }

    const int pad = (int)ceilf(rad) + 2;
    const int rx0 = clampi((int)floorf((ax < bx ? ax : bx)) - pad, 0, sw);
    const int rx1 = clampi((int)ceilf((ax > bx ? ax : bx)) + pad + 1, rx0, sw);
    const int ry0 = clampi((int)floorf((ay < by ? ay : by)) - pad, 0, sh);
    const int ry1 = clampi((int)ceilf((ay > by ? ay : by)) + pad + 1, ry0, sh);
    const float inv_len2 = 1.0f / len2;
    const float r_hi = rad + 0.65f;
    const float r_hi2 = r_hi * r_hi;
    const float r_lo = (rad > 0.65f) ? (rad - 0.65f) : 0.0f;
    const float r_lo2 = r_lo * r_lo;

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float pyf = (float)py;
        for (int px = rx0; px < rx1; px++) {
            const float t = clampf((((float)px - ax) * vx + (pyf - ay) * vy) * inv_len2, 0.0f, 1.0f);
            const float dx = (float)px - (ax + t * vx);
            const float dy = pyf - (ay + t * vy);
            const float d2 = dx * dx + dy * dy;
            if (d2 >= r_hi2) continue;
            if (d2 <= r_lo2) {
                row[px] = blend565(row[px], col, alpha);
            } else {
                const float cov = clampf((r_hi - sqrtf(d2)) / 1.3f, 0.0f, 1.0f);
                const int a = (int)((float)alpha * cov);
                if (a > 0) row[px] = blend565(row[px], col, a);
            }
        }
    }
}

static void draw_filled_triangle(uint16_t *fb, int sw, int sh,
                                 float ax, float ay, float bx, float by,
                                 float cx, float cy, uint16_t col, int alpha)
{
    const float minx = (ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx));
    const float maxx = (ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx));
    const float miny = (ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy));
    const float maxy = (ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy));
    const int rx0 = clampi((int)floorf(minx) - 1, 0, sw);
    const int rx1 = clampi((int)ceilf(maxx) + 1, rx0, sw);
    const int ry0 = clampi((int)floorf(miny) - 1, 0, sh);
    const int ry1 = clampi((int)ceilf(maxy) + 1, ry0, sh);
    const float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (fabsf(area) < 0.01f) return;
    const float sign = (area >= 0.0f) ? 1.0f : -1.0f;

    for (int py = ry0; py < ry1; py++) {
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        const float fy = (float)py + 0.5f;
        for (int px = rx0; px < rx1; px++) {
            const float fx = (float)px + 0.5f;
            const float e0 = ((bx - ax) * (fy - ay) - (fx - ax) * (by - ay)) * sign;
            const float e1 = ((cx - bx) * (fy - by) - (fx - bx) * (cy - by)) * sign;
            const float e2 = ((ax - cx) * (fy - cy) - (fx - cx) * (ay - cy)) * sign;
            if (e0 >= -0.5f && e1 >= -0.5f && e2 >= -0.5f) {
                row[px] = blend565(row[px], col, alpha);
            }
        }
    }
}

/* UTF-8 safe truncation to fit within max_px using face_text_measure_str() */
static void truncate_utf8_fit(const char *src, int max_px, int scale, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) return;
    dst[0] = '\0';
    if (src == NULL || src[0] == '\0' || max_px <= 0) return;

    if (face_text_measure_str(src, scale) <= max_px) {
        copy_str(dst, cap, src);
        return;
    }

    const int ell_w = face_text_measure_str("\xE2\x80\xA6", scale); /* U+2026 */
    const int budget = max_px - ell_w;
    if (budget <= 0) return;

    const char *p = src;
    size_t out_len = 0;
    while (*p != '\0') {
        const char *prev = p;
        (void)face_text_next_cp(&p);
        const size_t step = (size_t)(p - prev);
        if (out_len + step + 4 >= cap) break;
        memcpy(dst + out_len, prev, step);
        dst[out_len + step] = '\0';
        if (face_text_measure_str(dst, scale) > budget) {
            dst[out_len] = '\0';
            break;
        }
        out_len += step;
    }
    if (out_len + 4 <= cap) {
        dst[out_len++] = (char)0xE2;
        dst[out_len++] = (char)0x80;
        dst[out_len++] = (char)0xA6;
        dst[out_len] = '\0';
    }
}

/* Compute quadratic Bezier control point for an edge or flying packet */
static void edge_bezier_ctrl(float ax, float ay, float bx, float by,
                             float bend_px, float *ctrl_x, float *ctrl_y)
{
    const float mx = 0.5f * (ax + bx);
    const float my = 0.5f * (ay + by);
    const float dx = bx - ax;
    const float dy = by - ay;
    const float len = sqrtf(dx * dx + dy * dy + 1.0f);
    *ctrl_x = mx - (dy / len) * bend_px;
    *ctrl_y = my + (dx / len) * bend_px;
}

static void bezier_eval(float ax, float ay, float cx, float cy, float bx, float by,
                        float t, float *ox, float *oy)
{
    const float u = 1.0f - t;
    *ox = u * u * ax + 2.0f * u * t * cx + t * t * bx;
    *oy = u * u * ay + 2.0f * u * t * cy + t * t * by;
}

/* ---- Background & chrome ---- */

static void draw_backdrop(const face_mind_t *m, uint16_t *fb, int sw, int sh)
{
    const bool swarm = (m->mode == FACE_MIND_SWARM);
    /* Uniform deep-space dark glass fill: avoids harsh RGB565 horizontal banding
     * caused by shallow undithered vertical gradients. */
    const uint16_t bg_col = face_mind_rgb_to_565(swarm ? 0x081622u : 0x09101Eu);
    const size_t total_px = (size_t)sw * (size_t)sh;
    for (size_t i = 0; i < total_px; i++) {
        fb[i] = bg_col;
    }

    /* Subtle blueprint dot grid */
    const uint16_t dot_col = face_mind_rgb_to_565(swarm ? 0x164E63u : 0x24344Du);
    for (int py = 36; py < sh - 24; py += 44) {
        for (int px = 36; px < sw - 24; px += 44) {
            plot_pixel(fb, sw, sh, px, py, dot_col, 180);
            plot_pixel(fb, sw, sh, px + 1, py, dot_col, 95);
            plot_pixel(fb, sw, sh, px, py + 1, dot_col, 95);
        }
    }

    /* Swarm Terrarium subtle bioluminescent glass bowl rim */
    if (swarm && sw >= 200 && sh >= 160) {
        fill_rrect(fb, sw, sh, 14, MIND_HEADER_H + 4, sw - 14, sh - MIND_FOOTER_H - 2,
                   26, 0x09222Cu, 45, 0x22D3EEu, 65, 2);
    }
}

/* ---- Swarm Terrarium cute miniature expressive agent orb ---- */

static void draw_swarm_orb(const face_mind_t *m, uint16_t *fb, int sw, int sh,
                           const face_mind_node_t *nd, bool selected)
{
    const float rad = nd->radius;
    const float pulse = 0.5f + 0.5f * sinf(m->anim_s * 3.4f + nd->phase);
    const bool is_stalled = (nd->state == FACE_MIND_STATE_STALLED);
    const bool is_working = (nd->state == FACE_MIND_STATE_WORKING ||
                             nd->state == FACE_MIND_STATE_ACTIVE);
    const bool is_done = (nd->state == FACE_MIND_STATE_DONE);
    const bool is_err = (nd->state == FACE_MIND_STATE_ERROR ||
                         nd->state == FACE_MIND_STATE_ALERT);
    const bool is_dim = (nd->state == FACE_MIND_STATE_DIM || nd->dismissed);

    /* Stalled amber bouncing wave */
    float bob_y = sinf(m->anim_s * 1.8f + nd->phase) * 2.5f;
    if (is_stalled) {
        bob_y = -fabsf(sinf(m->anim_s * 4.6f + nd->phase)) * 9.0f;
    } else if (is_dim) {
        bob_y = 0.0f;
    }

    const float cx = nd->x;
    const float cy = nd->y + bob_y;
    const int base_a = is_dim ? 105 : 245;

    /* Determine ring color by state */
    uint32_t ring_rgb = rgb565_to_24(nd->color);
    if (is_working)      ring_rgb = 0x38BDF8u; /* pulsing cyan */
    else if (is_done)    ring_rgb = 0x22C55Eu; /* emerald */
    else if (is_stalled) ring_rgb = 0xF59E0Bu; /* amber */
    else if (is_err)     ring_rgb = 0xEF4444u; /* red */
    else if (nd->state == FACE_MIND_STATE_WAITING) ring_rgb = 0x64748Bu; /* calm slate */
    const uint16_t ring565 = face_mind_rgb_to_565(ring_rgb);

    /* Outer glow halo */
    const float glow_r = rad + 12.0f + (is_working || is_err || is_stalled ? pulse * 8.0f : 3.0f);
    const int glow_a = is_dim ? 22 : (int)(55.0f + 75.0f * (nd->energy * 0.5f + pulse * 0.5f));
    draw_halo(fb, sw, sh, cx, cy, rad * 0.7f, glow_r, ring565, glow_a);

    /* Stalled amber wave ripple */
    if (is_stalled && !is_dim) {
        const float wave = fmodf(m->anim_s * 1.3f + nd->phase, 1.0f);
        draw_ring_aa(fb, sw, sh, cx, cy, rad + 4.0f + wave * 18.0f, 1.4f,
                     ring565, (int)((1.0f - wave) * 150.0f));
    }

    /* Dark glass orb body */
    fill_circle_aa(fb, sw, sh, cx, cy, rad, face_mind_rgb_to_565(0x0D1626u), base_a);
    /* Top glossy highlight */
    fill_circle_aa(fb, sw, sh, cx - rad * 0.24f, cy - rad * 0.34f, rad * 0.32f,
                   face_mind_rgb_to_565(0x334155u), is_dim ? 24 : 55);

    /* State ring */
    const float ring_w = is_working ? (2.2f + pulse * 1.1f) : 2.3f;
    draw_ring_aa(fb, sw, sh, cx, cy, rad, ring_w, ring565, is_dim ? 100 : 235);

    /* Working orbiting energy dot */
    if (is_working && !is_dim) {
        const float ang = m->anim_s * 2.8f + nd->phase;
        fill_circle_aa(fb, sw, sh, cx + cosf(ang) * rad, cy + sinf(ang) * rad,
                       3.5f, face_mind_rgb_to_565(0xE0F2FEu), 240);
    }

    /* Pinned golden halo */
    if (nd->pinned) {
        draw_ring_aa(fb, sw, sh, cx, cy, rad + 6.0f, 2.2f,
                     face_mind_rgb_to_565(0xFACC15u), 235);
    }

    /* Selected highlight ring */
    if (selected) {
        draw_ring_aa(fb, sw, sh, cx, cy, rad + (nd->pinned ? 10.5f : 5.5f), 1.8f,
                     face_mind_rgb_to_565(0xF8FAFCu), 220);
    }

    /* ---- Cute miniature expressive face inside orb ---- */
    const uint16_t eye_col = is_dim ? face_mind_rgb_to_565(0x64748Bu)
                                    : (is_err ? face_mind_rgb_to_565(0xFCA5A5u)
                                              : (is_done ? face_mind_rgb_to_565(0x86EFACu)
                                                         : (is_stalled ? face_mind_rgb_to_565(0xFDE68Au)
                                                                       : face_mind_rgb_to_565(0xBAE6FDu))));
    const float glance_x = is_working ? (sinf(m->anim_s * 2.1f + nd->phase) * 3.5f) : 0.0f;
    const float eye_lx = cx - rad * 0.30f + glance_x;
    const float eye_rx = cx + rad * 0.30f + glance_x;
    const float eye_y  = cy - rad * 0.08f;
    const bool blinking = (!is_err && fmodf(m->anim_s + nd->phase * 1.9f, 4.1f) < 0.14f);

    if (is_err) {
        /* X X worried eyes + small frown */
        const float s = 4.8f;
        draw_capsule_aa(fb, sw, sh, eye_lx - s, eye_y - s, eye_lx + s, eye_y + s, 1.4f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, eye_lx + s, eye_y - s, eye_lx - s, eye_y + s, 1.4f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, eye_rx - s, eye_y - s, eye_rx + s, eye_y + s, 1.4f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, eye_rx + s, eye_y - s, eye_rx - s, eye_y + s, 1.4f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx - 7.0f, cy + 12.0f, cx, cy + 8.5f, 1.3f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx, cy + 8.5f, cx + 7.0f, cy + 12.0f, 1.3f, eye_col, base_a);
    } else if (is_done) {
        /* Happy ^ ^ smiling eyes + cheerful grin */
        draw_capsule_aa(fb, sw, sh, eye_lx - 5.5f, eye_y + 2.0f, eye_lx, eye_y - 3.5f, 1.6f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, eye_lx, eye_y - 3.5f, eye_lx + 5.5f, eye_y + 2.0f, 1.6f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, eye_rx - 5.5f, eye_y + 2.0f, eye_rx, eye_y - 3.5f, 1.6f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, eye_rx, eye_y - 3.5f, eye_rx + 5.5f, eye_y + 2.0f, 1.6f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx - 8.0f, cy + 8.5f, cx, cy + 13.0f, 1.5f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx, cy + 13.0f, cx + 8.0f, cy + 8.5f, 1.5f, eye_col, base_a);
    } else if (blinking || is_dim) {
        /* Blinking / sleeping closed eyes */
        draw_capsule_aa(fb, sw, sh, eye_lx - 5.5f, eye_y, eye_lx + 5.5f, eye_y, 1.5f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, eye_rx - 5.5f, eye_y, eye_rx + 5.5f, eye_y, 1.5f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx - 5.0f, cy + 10.0f, cx + 5.0f, cy + 10.0f, 1.2f, eye_col, base_a);
    } else if (is_stalled) {
        /* Wide puzzled asymmetric eyes + wavy mouth */
        fill_circle_aa(fb, sw, sh, eye_lx, eye_y, 6.2f, eye_col, base_a);
        fill_circle_aa(fb, sw, sh, eye_rx, eye_y, 4.6f, eye_col, base_a);
        fill_circle_aa(fb, sw, sh, eye_lx + 1.5f, eye_y - 1.5f, 1.8f, face_mind_rgb_to_565(0xFFFFFFu), base_a);
        draw_capsule_aa(fb, sw, sh, cx - 7.5f, cy + 10.5f, cx - 2.0f, cy + 8.5f, 1.3f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx - 2.0f, cy + 8.5f, cx + 3.0f, cy + 11.5f, 1.3f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx + 3.0f, cy + 11.5f, cx + 7.5f, cy + 9.0f, 1.3f, eye_col, base_a);
    } else {
        /* Working / waiting bright expressive glowing eyes */
        const float er = (nd->state == FACE_MIND_STATE_WAITING) ? 4.6f : 5.6f;
        fill_circle_aa(fb, sw, sh, eye_lx, eye_y, er, eye_col, base_a);
        fill_circle_aa(fb, sw, sh, eye_rx, eye_y, er, eye_col, base_a);
        fill_circle_aa(fb, sw, sh, eye_lx - 1.5f, eye_y - 1.8f, 1.8f, face_mind_rgb_to_565(0xFFFFFFu), base_a);
        fill_circle_aa(fb, sw, sh, eye_rx - 1.5f, eye_y - 1.8f, 1.8f, face_mind_rgb_to_565(0xFFFFFFu), base_a);
        if (nd->state == FACE_MIND_STATE_WAITING) {
            /* Gentle calm half-lid */
            fill_rrect(fb, sw, sh, (int)(eye_lx - 6), (int)(eye_y - 7), (int)(eye_lx + 7), (int)(eye_y - 1),
                       2, 0x0D1626u, 220, 0u, 0, 0);
            fill_rrect(fb, sw, sh, (int)(eye_rx - 6), (int)(eye_y - 7), (int)(eye_rx + 7), (int)(eye_y - 1),
                       2, 0x0D1626u, 220, 0u, 0, 0);
        }
        draw_capsule_aa(fb, sw, sh, cx - 6.0f, cy + 9.5f, cx, cy + 12.0f, 1.3f, eye_col, base_a);
        draw_capsule_aa(fb, sw, sh, cx, cy + 12.0f, cx + 6.0f, cy + 9.5f, 1.3f, eye_col, base_a);
    }

    /* Name + task subtitle below orb */
    char lbl[FACE_MIND_LABEL_LEN];
    truncate_utf8_fit(nd->label, 140, 1, lbl, sizeof(lbl));
    const int lw = face_text_measure_str(lbl, 1);
    const int ly = (int)(cy + rad + 8.0f);
    if (lw > 0) {
        const int lx = clampi((int)cx - lw / 2, 8, sw - lw - 8);
        fill_rrect(fb, sw, sh, lx - 6, ly - 2, lx + lw + 6, ly + 17, 6,
                   0x0B1220u, is_dim ? 140 : 210, ring_rgb, is_dim ? 70 : 140, 1);
        face_text_draw_str(fb, sw, sh, lx, ly, lbl, 1,
                           is_dim ? 0x94A3B8u : 0xF8FAFCu, (uint8_t)(is_dim ? 160 : 255));
    }
    if (nd->subtitle[0] != '\0') {
        char sub[FACE_MIND_SUBTITLE_LEN];
        truncate_utf8_fit(nd->subtitle, 152, 1, sub, sizeof(sub));
        const int sw_px = face_text_measure_str(sub, 1);
        if (sw_px > 0) {
            const int sx = clampi((int)cx - sw_px / 2, 8, sw - sw_px - 8);
            face_text_draw_str(fb, sw, sh, sx, ly + 19, sub, 1,
                               is_dim ? 0x64748Bu : 0x94A3B8u, (uint8_t)(is_dim ? 130 : 230));
        }
    }
}

/* ---- Glass Mind thought node ---- */

static void draw_mind_node(const face_mind_t *m, uint16_t *fb, int sw, int sh,
                           const face_mind_node_t *nd, bool selected)
{
    const float rad = nd->radius;
    const float pulse = 0.5f + 0.5f * sinf(m->anim_s * 3.0f + nd->phase);
    const bool is_dim = (nd->state == FACE_MIND_STATE_DIM || nd->dismissed);
    const bool is_alert = (nd->state == FACE_MIND_STATE_ALERT ||
                           nd->state == FACE_MIND_STATE_ERROR);
    const uint32_t col24 = rgb565_to_24(nd->color);
    const uint16_t col565 = is_dim ? face_mind_rgb_to_565(0x475569u) : nd->color;

    /* Glowing halo */
    const float halo_r = rad + 10.0f + nd->energy * 14.0f + pulse * 4.0f;
    const int halo_a = is_dim ? 18 : (int)(45.0f + nd->energy * 85.0f);
    draw_halo(fb, sw, sh, nd->x, nd->y, rad * 0.75f, halo_r, col565, halo_a);

    /* Alert expanding beacon */
    if (is_alert && !is_dim) {
        const float wv = fmodf(m->anim_s * 1.4f + nd->phase, 1.0f);
        draw_ring_aa(fb, sw, sh, nd->x, nd->y, rad + 3.0f + wv * 18.0f, 1.5f,
                     face_mind_rgb_to_565(0xF97316u), (int)((1.0f - wv) * 165.0f));
    }

    /* Node glass core + bright border */
    fill_circle_aa(fb, sw, sh, nd->x, nd->y, rad, face_mind_rgb_to_565(0x0F172Au),
                   is_dim ? 115 : 235);
    fill_circle_aa(fb, sw, sh, nd->x, nd->y, rad * 0.72f, col565, is_dim ? 22 : 52);
    draw_ring_aa(fb, sw, sh, nd->x, nd->y, rad, (nd->kind == FACE_MIND_KIND_ROOT) ? 2.8f : 2.1f,
                 col565, is_dim ? 95 : 240);

    if (nd->kind == FACE_MIND_KIND_ROOT && !is_dim) {
        draw_ring_aa(fb, sw, sh, nd->x, nd->y, rad - 5.5f, 1.1f, col565, 140);
    }

    /* Pinned golden halo */
    if (nd->pinned) {
        draw_halo(fb, sw, sh, nd->x, nd->y, rad + 1.0f, rad + 11.0f,
                  face_mind_rgb_to_565(0xFACC15u), 90);
        draw_ring_aa(fb, sw, sh, nd->x, nd->y, rad + 5.5f, 2.2f,
                     face_mind_rgb_to_565(0xFACC15u), 245);
    }

    /* Selection ring */
    if (selected) {
        draw_ring_aa(fb, sw, sh, nd->x, nd->y, rad + (nd->pinned ? 9.5f : 5.0f), 1.8f,
                     face_mind_rgb_to_565(0xF8FAFCu), 230);
    }

    /* Subtle center glyph badge by node kind */
    const char *glyph = "\xE2\x80\xA2"; /* bullet */
    if (nd->kind == FACE_MIND_KIND_ROOT)       glyph = "\xE2\x98\x85"; /* star */
    else if (nd->kind == FACE_MIND_KIND_FINDING || nd->state == FACE_MIND_STATE_DONE) glyph = "\xE2\x9C\x93"; /* check */
    else if (nd->kind == FACE_MIND_KIND_DEADEND || nd->dismissed) glyph = "\xE2\x9C\x97"; /* x */
    else if (nd->kind == FACE_MIND_KIND_HYPOTHESIS) glyph = "?";
    else if (nd->kind == FACE_MIND_KIND_FILE)  glyph = "#";
    else if (nd->kind == FACE_MIND_KIND_AGENT) glyph = "@";

    const int gw = face_text_measure_str(glyph, 2);
    face_text_draw_str(fb, sw, sh, (int)nd->x - gw / 2, (int)nd->y - 16,
                       glyph, 2, is_dim ? 0x64748Bu : col24, (uint8_t)(is_dim ? 140 : 255));

    /* Crisp label pill below node */
    char lbl[FACE_MIND_LABEL_LEN];
    truncate_utf8_fit(nd->label, 148, 1, lbl, sizeof(lbl));
    const int lw = face_text_measure_str(lbl, 1);
    const int ly = (int)(nd->y + rad + 6.0f);
    if (lw > 0) {
        const int lx = clampi((int)nd->x - lw / 2, 6, sw - lw - 6);
        fill_rrect(fb, sw, sh, lx - 6, ly - 2, lx + lw + 6, ly + 17, 6,
                   0x0B1220u, is_dim ? 130 : 205,
                   nd->pinned ? 0xFACC15u : col24, is_dim ? 60 : 120, 1);
        face_text_draw_str(fb, sw, sh, lx, ly, lbl, 1,
                           is_dim ? 0x94A3B8u : 0xF8FAFCu, (uint8_t)(is_dim ? 150 : 255));
    }
    if (nd->subtitle[0] != '\0') {
        char sub[FACE_MIND_SUBTITLE_LEN];
        truncate_utf8_fit(nd->subtitle, 154, 1, sub, sizeof(sub));
        const int sw_px = face_text_measure_str(sub, 1);
        if (sw_px > 0) {
            const int sx = clampi((int)nd->x - sw_px / 2, 6, sw - sw_px - 6);
            face_text_draw_str(fb, sw, sh, sx, ly + 19, sub, 1,
                               is_dim ? 0x475569u : 0x94A3B8u, (uint8_t)(is_dim ? 120 : 220));
        }
    }
}

/* ---- Edges & flying packets ---- */

static void draw_edges(const face_mind_t *m, uint16_t *fb, int sw, int sh)
{
    for (int i = 0; i < FACE_MIND_MAX_EDGES; i++) {
        const face_mind_edge_t *e = &m->edges[i];
        if (!e->used) continue;
        if (e->from_idx < 0 || e->from_idx >= FACE_MIND_MAX_NODES ||
            e->to_idx < 0 || e->to_idx >= FACE_MIND_MAX_NODES) continue;
        const face_mind_node_t *na = &m->nodes[e->from_idx];
        const face_mind_node_t *nb = &m->nodes[e->to_idx];
        if (!na->used || !nb->used) continue;

        uint32_t rgb = 0x818CF8u; /* link indigo */
        float width = 1.6f;
        bool dashed = false;
        if (e->kind == FACE_MIND_EDGE_EXPLORE) {
            rgb = 0x38BDF8u;
            dashed = true;
        } else if (e->kind == FACE_MIND_EDGE_CONFLICT) {
            rgb = 0xF43F5Eu;
            width = 2.1f;
        } else if (e->kind == FACE_MIND_EDGE_PACKET) {
            rgb = 0x2DD4BFu;
        }
        const bool dim_edge = (na->dismissed || nb->dismissed);
        const int ea = dim_edge ? 65 : 185;
        const uint16_t col565 = face_mind_rgb_to_565(rgb);

        const float bend = (e->from_idx < e->to_idx) ? 24.0f : -24.0f;
        float ctrl_x = 0.0f, ctrl_y = 0.0f;
        edge_bezier_ctrl(na->x, na->y, nb->x, nb->y, bend, &ctrl_x, &ctrl_y);

        const int segs = 14;
        float px_prev = na->x;
        float py_prev = na->y;
        float tip_x = nb->x;
        float tip_y = nb->y;
        float tip_tx = nb->x - na->x;
        float tip_ty = nb->y - na->y;
        bool tip_found = false;

        for (int s = 1; s <= segs; s++) {
            const float t = (float)s / (float)segs;
            float nx = 0.0f, ny = 0.0f;
            bezier_eval(na->x, na->y, ctrl_x, ctrl_y, nb->x, nb->y, t, &nx, &ny);
            if (!dashed || (s % 2 == 1)) {
                draw_capsule_aa(fb, sw, sh, px_prev, py_prev, nx, ny, width, col565, ea);
            }
            /* Track where curve enters target node's perimeter for crisp arrow tip */
            const float dxb = nx - nb->x;
            const float dyb = ny - nb->y;
            const float dist_b = sqrtf(dxb * dxb + dyb * dyb);
            if (!tip_found && dist_b <= nb->radius + 9.0f) {
                tip_x = nx;
                tip_y = ny;
                tip_tx = nx - px_prev;
                tip_ty = ny - py_prev;
                tip_found = true;
            }
            px_prev = nx;
            py_prev = ny;
        }

        /* Arrowhead pointing cleanly into target node */
        const float tlen = sqrtf(tip_tx * tip_tx + tip_ty * tip_ty + 0.001f);
        const float ux = tip_tx / tlen;
        const float uy = tip_ty / tlen;
        const float arrow_len = 10.0f;
        const float arrow_w = 5.0f;
        const float base_x = tip_x - ux * arrow_len;
        const float base_y = tip_y - uy * arrow_len;
        draw_filled_triangle(fb, sw, sh,
                             tip_x, tip_y,
                             base_x - uy * arrow_w, base_y + ux * arrow_w,
                             base_x + uy * arrow_w, base_y - ux * arrow_w,
                             col565, dim_edge ? 85 : 225);

        /* Optional midpoint edge label */
        if (e->label[0] != '\0') {
            float mx = 0.0f, my = 0.0f;
            bezier_eval(na->x, na->y, ctrl_x, ctrl_y, nb->x, nb->y, 0.5f, &mx, &my);
            const int lw = face_text_measure_str(e->label, 1);
            if (lw > 0) {
                const int lx = clampi((int)mx - lw / 2, 4, sw - lw - 4);
                const int ly = clampi((int)my - 8, MIND_HEADER_H + 2, sh - MIND_FOOTER_H - 18);
                fill_rrect(fb, sw, sh, lx - 4, ly - 1, lx + lw + 4, ly + 16, 4,
                           0x0B1220u, 185, rgb, 100, 1);
                face_text_draw_str(fb, sw, sh, lx, ly, e->label, 1, 0xCBD5E1u, 230);
            }
        }
    }
}

static void draw_packets(const face_mind_t *m, uint16_t *fb, int sw, int sh)
{
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        const face_mind_packet_t *pkt = &m->packets[i];
        if (!pkt->active) continue;
        if (pkt->from_idx < 0 || pkt->from_idx >= FACE_MIND_MAX_NODES ||
            pkt->to_idx < 0 || pkt->to_idx >= FACE_MIND_MAX_NODES) continue;
        const face_mind_node_t *na = &m->nodes[pkt->from_idx];
        const face_mind_node_t *nb = &m->nodes[pkt->to_idx];
        if (!na->used || !nb->used) continue;

        /* Elevated arc in Swarm Terrarium so packets visually leap between agents */
        float ctrl_x = 0.5f * (na->x + nb->x);
        float ctrl_y = 0.5f * (na->y + nb->y);
        if (m->mode == FACE_MIND_SWARM) {
            ctrl_y -= 78.0f;
        } else {
            const float bend = (pkt->from_idx < pkt->to_idx) ? 24.0f : -24.0f;
            edge_bezier_ctrl(na->x, na->y, nb->x, nb->y, bend, &ctrl_x, &ctrl_y);
        }

        /* Glowing comet tail */
        for (int k = 4; k >= 1; k--) {
            const float tt = clampf(pkt->t - (float)k * 0.032f, 0.0f, 1.0f);
            float tx = 0.0f, ty = 0.0f;
            bezier_eval(na->x, na->y, ctrl_x, ctrl_y, nb->x, nb->y, tt, &tx, &ty);
            fill_circle_aa(fb, sw, sh, tx, ty, 5.2f - (float)k * 0.8f, pkt->color, 190 - k * 36);
        }

        float px = 0.0f, py = 0.0f;
        bezier_eval(na->x, na->y, ctrl_x, ctrl_y, nb->x, nb->y, clampf(pkt->t, 0.0f, 1.0f), &px, &py);
        draw_halo(fb, sw, sh, px, py, 3.0f, 16.0f, pkt->color, 150);
        fill_circle_aa(fb, sw, sh, px, py, 6.0f, pkt->color, 250);
        fill_circle_aa(fb, sw, sh, px, py, 2.8f, face_mind_rgb_to_565(0xFFFFFFu), 255);

        if (pkt->label[0] != '\0') {
            const int lw = face_text_measure_str(pkt->label, 1);
            if (lw > 0) {
                const int lx = clampi((int)px - lw / 2, 6, sw - lw - 6);
                const int ly = clampi((int)py - 24, MIND_HEADER_H + 2, sh - MIND_FOOTER_H - 18);
                fill_rrect(fb, sw, sh, lx - 4, ly - 1, lx + lw + 4, ly + 16, 5,
                           0x0B1220u, 210, rgb565_to_24(pkt->color), 180, 1);
                face_text_draw_str(fb, sw, sh, lx, ly, pkt->label, 1, 0xF8FAFCu, 255);
            }
        }
    }
}

static void draw_chrome(const face_mind_t *m, uint16_t *fb, int sw, int sh)
{
    const bool swarm = (m->mode == FACE_MIND_SWARM);
    const uint32_t accent = swarm ? 0x2DD4BFu : 0x38BDF8u;

    /* Count active nodes, edges, packets */
    int n_nodes = 0, n_edges = 0, n_pkts = 0;
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        if (m->nodes[i].used) n_nodes++;
    }
    for (int i = 0; i < FACE_MIND_MAX_EDGES; i++) {
        if (m->edges[i].used) n_edges++;
    }
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        if (m->packets[i].active) n_pkts++;
    }

    /* Top-left title pill */
    const char *raw_title = (m->title[0] != '\0')
                                ? m->title
                                : (swarm ? "Swarm Terrarium" : "Glass Mind");
    char title_fit[FACE_MIND_TITLE_LEN];
    truncate_utf8_fit(raw_title, sw / 2, 2, title_fit, sizeof(title_fit));
    const int tw = face_text_measure_str(title_fit, 2);
    fill_rrect(fb, sw, sh, 14, 10, clampi(52 + tw, 140, sw - 180), 48, 12,
               0x0F172Au, 215, accent, 150, 1);
    fill_circle_aa(fb, sw, sh, 30.0f, 29.0f, 6.0f, face_mind_rgb_to_565(accent), 245);
    face_text_draw_str(fb, sw, sh, 44, 13, title_fit, 2, 0xF8FAFCu, 255);

    /* Top-right stats pill */
    char stats[48];
    if (swarm) {
        snprintf(stats, sizeof(stats), "%d agents \xC2\xB7 %d live", n_nodes, n_pkts);
    } else {
        snprintf(stats, sizeof(stats), "%d nodes \xC2\xB7 %d links", n_nodes, n_edges);
    }
    const int stw = face_text_measure_str(stats, 1);
    if (sw > stw + 48) {
        fill_rrect(fb, sw, sh, sw - stw - 34, 14, sw - 14, 42, 10,
                   0x0F172Au, 200, 0x334155u, 150, 1);
        face_text_draw_str(fb, sw, sh, sw - stw - 24, 20, stats, 1, 0xCBD5E1u, 240);
    }

    /* Bottom-left selected node info chip */
    const face_rect_t er = face_mind_exit_rect(sw, sh);
    const face_rect_t dr = face_mind_dismiss_rect(m, sw, sh);
    if (m->selected_idx >= 0 && m->selected_idx < FACE_MIND_MAX_NODES &&
        m->nodes[m->selected_idx].used) {
        const face_mind_node_t *sel = &m->nodes[m->selected_idx];
        char info[120];
        if (sel->subtitle[0] != '\0') {
            snprintf(info, sizeof(info), "%s [%s] \xC2\xB7 %s",
                     sel->label, face_mind_node_state_name(sel->state), sel->subtitle);
        } else {
            snprintf(info, sizeof(info), "%s [%s]",
                     sel->label, face_mind_node_state_name(sel->state));
        }
        const int max_info_w = (dr.valid ? dr.x0 : er.x0) - 36;
        if (max_info_w > 60) {
            char info_fit[120];
            truncate_utf8_fit(info, max_info_w - 20, 1, info_fit, sizeof(info_fit));
            const int iw = face_text_measure_str(info_fit, 1);
            fill_rrect(fb, sw, sh, 16, er.y0, clampi(38 + iw, 120, max_info_w), er.y1, 12,
                       0x0F172Au, 220, sel->pinned ? 0xFACC15u : rgb565_to_24(sel->color), 185, 1);
            face_text_draw_str(fb, sw, sh, 28, er.y0 + (er.y1 - er.y0 - 16) / 2,
                               info_fit, 1, 0xF8FAFCu, 255);
        }
    }

    /* Selected node DISMISS pill */
    if (dr.valid) {
        fill_rrect(fb, sw, sh, dr.x0, dr.y0, dr.x1, dr.y1, 14,
                   0x3B1320u, 225, 0xFB7185u, 210, 2);
        const int dw = face_text_measure_str("DISMISS", 1);
        face_text_draw_str(fb, sw, sh,
                           dr.x0 + (dr.x1 - dr.x0 - dw) / 2,
                           dr.y0 + (dr.y1 - dr.y0 - 16) / 2,
                           "DISMISS", 1, 0xFFE4E6u, 255);
    }

    /* Bottom-right EXIT pill */
    if (er.valid) {
        fill_rrect(fb, sw, sh, er.x0, er.y0, er.x1, er.y1, 14,
                   0x1E293Bu, 230, 0x94A3B8u, 200, 2);
        const int ew = face_text_measure_str("EXIT", 2);
        const int escale = (ew + 12 <= er.x1 - er.x0) ? 2 : 1;
        const int ew2 = face_text_measure_str("EXIT", escale);
        const int eh2 = 16 * escale;
        face_text_draw_str(fb, sw, sh,
                           er.x0 + (er.x1 - er.x0 - ew2) / 2,
                           er.y0 + (er.y1 - er.y0 - eh2) / 2,
                           "EXIT", escale, 0xF8FAFCu, 255);
    }
}

void face_mind_draw(face_mind_t *m, uint16_t *fb, int w, int h)
{
    if (m == NULL || fb == NULL || w <= 0 || h <= 0 || m->mode == FACE_MIND_OFF) {
        return;
    }
    if (m->view_w != w || m->view_h != h) {
        face_mind_set_viewport(m, w, h);
    }

    draw_backdrop(m, fb, w, h);
    draw_edges(m, fb, w, h);

    /* Render nodes (in swarm mode, render up to 12 agent orbs) */
    int swarm_drawn = 0;
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        const face_mind_node_t *nd = &m->nodes[i];
        if (!nd->used) continue;
        if (m->mode == FACE_MIND_SWARM) {
            if (swarm_drawn >= FACE_MIND_MAX_SWARM_AGENTS) break;
            draw_swarm_orb(m, fb, w, h, nd, i == m->selected_idx);
            swarm_drawn++;
        } else {
            draw_mind_node(m, fb, w, h, nd, i == m->selected_idx);
        }
    }

    draw_packets(m, fb, w, h);
    draw_chrome(m, fb, w, h);
}

/* ---- Bounds-checked JSON status serializer ---- */

static bool json_append(char *buf, size_t cap, size_t *off, const char *str)
{
    const size_t len = strlen(str);
    if (*off + len >= cap) {
        buf[0] = '\0';
        return false;
    }
    memcpy(buf + *off, str, len);
    *off += len;
    buf[*off] = '\0';
    return true;
}

static bool json_append_quoted(char *buf, size_t cap, size_t *off, const char *raw)
{
    if (!json_append(buf, cap, off, "\"")) return false;
    if (raw != NULL) {
        static const char hex[] = "0123456789abcdef";
        for (const unsigned char *p = (const unsigned char *)raw; *p != '\0'; p++) {
            const unsigned char ch = *p;
            if (ch == '"' || ch == '\\') {
                if (*off + 2 >= cap) { buf[0] = '\0'; return false; }
                buf[(*off)++] = '\\';
                buf[(*off)++] = (char)ch;
            } else if (ch == '\b') {
                if (!json_append(buf, cap, off, "\\b")) return false;
            } else if (ch == '\f') {
                if (!json_append(buf, cap, off, "\\f")) return false;
            } else if (ch == '\n') {
                if (!json_append(buf, cap, off, "\\n")) return false;
            } else if (ch == '\r') {
                if (!json_append(buf, cap, off, "\\r")) return false;
            } else if (ch == '\t') {
                if (!json_append(buf, cap, off, "\\t")) return false;
            } else if (ch < 0x20u) {
                if (*off + 6 >= cap) { buf[0] = '\0'; return false; }
                buf[(*off)++] = '\\';
                buf[(*off)++] = 'u';
                buf[(*off)++] = '0';
                buf[(*off)++] = '0';
                buf[(*off)++] = hex[(ch >> 4) & 0x0Fu];
                buf[(*off)++] = hex[ch & 0x0Fu];
            } else {
                if (*off + 1 >= cap) { buf[0] = '\0'; return false; }
                buf[(*off)++] = (char)ch;
            }
            buf[*off] = '\0';
        }
    }
    return json_append(buf, cap, off, "\"");
}

int face_mind_status_json(const face_mind_t *m, char *buf, size_t cap)
{
    if (buf != NULL && cap > 0) buf[0] = '\0';
    if (m == NULL || buf == NULL || cap < 2) return -1;

    int node_cnt = 0, edge_cnt = 0, pkt_cnt = 0;
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        if (m->nodes[i].used) node_cnt++;
    }
    for (int i = 0; i < FACE_MIND_MAX_EDGES; i++) {
        if (m->edges[i].used) edge_cnt++;
    }
    for (int i = 0; i < FACE_MIND_MAX_PACKETS; i++) {
        if (m->packets[i].active) pkt_cnt++;
    }

    const char *sel_id = "";
    if (m->selected_idx >= 0 && m->selected_idx < FACE_MIND_MAX_NODES &&
        m->nodes[m->selected_idx].used) {
        sel_id = m->nodes[m->selected_idx].id;
    }

    size_t off = 0;
    char tmp[160];

    if (!json_append(buf, cap, &off, "{\"active\":")) return -1;
    if (!json_append(buf, cap, &off, (m->mode != FACE_MIND_OFF) ? "true" : "false")) return -1;
    if (!json_append(buf, cap, &off, ",\"mode\":")) return -1;
    if (!json_append_quoted(buf, cap, &off, face_mind_mode_name(m->mode))) return -1;
    if (!json_append(buf, cap, &off, ",\"title\":")) return -1;
    if (!json_append_quoted(buf, cap, &off, m->title)) return -1;
    if (!json_append(buf, cap, &off, ",\"selected\":")) return -1;
    if (!json_append_quoted(buf, cap, &off, sel_id)) return -1;

    snprintf(tmp, sizeof(tmp), ",\"node_count\":%d,\"edge_count\":%d,\"packet_count\":%d,\"nodes\":[",
             node_cnt, edge_cnt, pkt_cnt);
    if (!json_append(buf, cap, &off, tmp)) return -1;

    bool first = true;
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        const face_mind_node_t *nd = &m->nodes[i];
        if (!nd->used) continue;
        if (!first && !json_append(buf, cap, &off, ",")) return -1;
        first = false;

        if (!json_append(buf, cap, &off, "{\"id\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, nd->id)) return -1;
        if (!json_append(buf, cap, &off, ",\"label\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, nd->label)) return -1;
        if (!json_append(buf, cap, &off, ",\"subtitle\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, nd->subtitle)) return -1;
        if (!json_append(buf, cap, &off, ",\"kind\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, face_mind_node_kind_name(nd->kind))) return -1;
        if (!json_append(buf, cap, &off, ",\"state\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, face_mind_node_state_name(nd->state))) return -1;
        snprintf(tmp, sizeof(tmp), ",\"pinned\":%s,\"x\":%d,\"y\":%d}",
                 nd->pinned ? "true" : "false", (int)lroundf(nd->x), (int)lroundf(nd->y));
        if (!json_append(buf, cap, &off, tmp)) return -1;
    }

    if (!json_append(buf, cap, &off, "],\"edges\":[")) return -1;

    first = true;
    for (int i = 0; i < FACE_MIND_MAX_EDGES; i++) {
        const face_mind_edge_t *e = &m->edges[i];
        if (!e->used) continue;
        if (!first && !json_append(buf, cap, &off, ",")) return -1;
        first = false;

        if (!json_append(buf, cap, &off, "{\"from\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, e->from_id)) return -1;
        if (!json_append(buf, cap, &off, ",\"to\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, e->to_id)) return -1;
        if (!json_append(buf, cap, &off, ",\"kind\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, face_mind_edge_kind_name(e->kind))) return -1;
        if (!json_append(buf, cap, &off, ",\"label\":")) return -1;
        if (!json_append_quoted(buf, cap, &off, e->label)) return -1;
        if (!json_append(buf, cap, &off, "}")) return -1;
    }

    if (!json_append(buf, cap, &off, "]}")) return -1;
    return (int)off;
}
