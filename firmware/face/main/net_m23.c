/*
 * net_m23.c: HTTP REST route handlers for Milestones 23–28:
 *   - M23: Glass Mind & Swarm Terrarium (/api/mind, /api/mind/clear)
 *   - M24: Shared Tactile Canvas & Desk Vision Look (/api/canvas, /api/canvas/clear,
 *          /api/canvas/export, /api/desk/look)
 *   - M25: Procedural Expressive Audio Synth (/api/synth, /api/synth/stop)
 *   - M26: Living Room Sense (/api/sense)
 *   - M27: Living Desk World (/api/world) & Physical Scrapbook (/api/scrapbook*)
 *   - M28: Opt-In Hardware Expansion (/api/hw, /api/hw/config, /api/hw/servo,
 *          /api/hw/aura, /api/hw/env)
 *
 * Security & memory invariants:
 *   - Every route enforces net_http_check_auth(req) before touching state.
 *   - All request parsing is strictly length-aware with zero recursion overflow.
 *   - Large JSON/scratch buffers are PSRAM/heap allocated so httpd task stack
 *     frames stay small (< 1024 B).
 */
#include "net_internal.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "audio.h"
#include "camera.h"
#include "display.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_app.h"
#include "face_canvas.h"
#include "face_mind.h"
#include "face_proto.h"
#include "face_synth.h"
#include "hw_expand.h"
#include "ruview_bridge.h"
#include "scrapbook.h"

#define TAG "net_m23"

/* =========================================================================
 * Strict length-aware JSON cursor (zero heap, bounded depth, UTF-8 escapes)
 * ========================================================================= */

typedef struct {
    const char *p;
    const char *end;
} jc_t;

static void jc_ws(jc_t *c)
{
    while (c->p < c->end &&
           (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static int hex_val(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static bool jc_read_u4(jc_t *c, uint32_t *out)
{
    if (c->end - c->p < 4) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        const int h = hex_val(c->p[i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    c->p += 4;
    *out = v;
    return true;
}

static void append_utf8(char *dst, size_t cap, size_t *w, uint32_t cp)
{
    if (dst == NULL || cap == 0) return;
    char tmp[4];
    size_t n = 0;
    if (cp <= 0x7Fu) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FFu) {
        tmp[0] = (char)(0xC0u | (cp >> 6));
        tmp[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp <= 0xFFFFu) {
        tmp[0] = (char)(0xE0u | (cp >> 12));
        tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (char)(0xF0u | (cp >> 18));
        tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    }
    if (n > 0 && *w + n < cap) {
        memcpy(dst + *w, tmp, n);
        *w += n;
    }
}

static bool jc_str(jc_t *c, char *dst, size_t cap)
{
    jc_ws(c);
    if (c->p >= c->end || *c->p != '"') return false;
    c->p++;
    size_t w = 0;
    if (dst != NULL && cap > 0) dst[0] = '\0';

    while (c->p < c->end) {
        const unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') {
            if (dst != NULL && cap > 0) dst[w] = '\0';
            return true;
        }
        if (ch < 0x20u) return false;
        if (ch == '\\') {
            if (c->p >= c->end) return false;
            const char e = *c->p++;
            switch (e) {
            case '"':  append_utf8(dst, cap, &w, '"'); break;
            case '\\': append_utf8(dst, cap, &w, '\\'); break;
            case '/':  append_utf8(dst, cap, &w, '/'); break;
            case 'b':  append_utf8(dst, cap, &w, '\b'); break;
            case 'f':  append_utf8(dst, cap, &w, '\f'); break;
            case 'n':  append_utf8(dst, cap, &w, '\n'); break;
            case 'r':  append_utf8(dst, cap, &w, '\r'); break;
            case 't':  append_utf8(dst, cap, &w, '\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (!jc_read_u4(c, &cp)) return false;
                if (cp >= 0xD800u && cp <= 0xDBFFu &&
                    c->end - c->p >= 6 && c->p[0] == '\\' && c->p[1] == 'u') {
                    c->p += 2;
                    uint32_t low = 0;
                    if (!jc_read_u4(c, &low) || low < 0xDC00u || low > 0xDFFFu) return false;
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                }
                append_utf8(dst, cap, &w, cp);
                break;
            }
            default:
                return false;
            }
        } else {
            /* Copy raw UTF-8 sequence safely without splitting multibyte chars on cap. */
            const char *seq_start = c->p - 1;
            size_t seq_len = 1;
            if ((ch & 0xE0u) == 0xC0u) seq_len = 2;
            else if ((ch & 0xF0u) == 0xE0u) seq_len = 3;
            else if ((ch & 0xF8u) == 0xF0u) seq_len = 4;
            if (seq_len > 1) {
                if ((size_t)(c->end - seq_start) < seq_len) return false;
                c->p += (seq_len - 1);
            }
            if (dst != NULL && cap > 0 && w + seq_len < cap) {
                memcpy(dst + w, seq_start, seq_len);
                w += seq_len;
            }
        }
    }
    return false;
}

static bool jc_bool(jc_t *c, bool *out)
{
    jc_ws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        if (out) *out = true;
        return true;
    }
    if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        if (out) *out = false;
        return true;
    }
    return false;
}

static bool jc_null(jc_t *c)
{
    jc_ws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return true;
    }
    return false;
}

static bool jc_num(jc_t *c, double *dbl_out, int64_t *i64_out)
{
    jc_ws(c);
    if (c->p >= c->end) return false;
    const char *start = c->p;
    if (*c->p == '-') c->p++;
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
    if (*c->p == '0') {
        c->p++;
    } else {
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }
    if (c->p < c->end && *c->p == '.') {
        c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }
    const size_t nlen = (size_t)(c->p - start);
    if (nlen == 0 || nlen >= 48u) return false;
    char tmp[48];
    memcpy(tmp, start, nlen);
    tmp[nlen] = '\0';
    char *ep = NULL;
    const double d = strtod(tmp, &ep);
    if (ep != tmp + nlen || !isfinite(d)) return false;
    if (dbl_out) *dbl_out = d;
    if (i64_out) *i64_out = (int64_t)llround(d);
    return true;
}

static bool jc_skip(jc_t *c, int depth)
{
    if (depth > 16) return false;
    jc_ws(c);
    if (c->p >= c->end) return false;
    const char ch = *c->p;
    if (ch == '"') return jc_str(c, NULL, 0);
    if (ch == 't' || ch == 'f') return jc_bool(c, NULL);
    if (ch == 'n') return jc_null(c);
    if (ch == '-' || isdigit((unsigned char)ch)) return jc_num(c, NULL, NULL);
    if (ch == '[') {
        c->p++;
        jc_ws(c);
        if (c->p < c->end && *c->p == ']') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!jc_skip(c, depth + 1)) return false;
            jc_ws(c);
            if (c->p >= c->end) return false;
            if (*c->p == ']') { c->p++; return true; }
            if (*c->p != ',') return false;
            c->p++;
        }
    }
    if (ch == '{') {
        c->p++;
        jc_ws(c);
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!jc_str(c, NULL, 0)) return false;
            jc_ws(c);
            if (c->p >= c->end || *c->p != ':') return false;
            c->p++;
            if (!jc_skip(c, depth + 1)) return false;
            jc_ws(c);
            if (c->p >= c->end) return false;
            if (*c->p == '}') { c->p++; return true; }
            if (*c->p != ',') return false;
            c->p++;
        }
    }
    return false;
}

static bool parse_rgb24_str(const char *s, uint32_t *rgb_out)
{
    if (s == NULL || s[0] == '\0') return false;
    if (strcasecmp(s, "cyan") == 0 || strcasecmp(s, "sky") == 0)     { *rgb_out = 0x38BDF8u; return true; }
    if (strcasecmp(s, "amber") == 0 || strcasecmp(s, "orange") == 0) { *rgb_out = 0xF59E0Bu; return true; }
    if (strcasecmp(s, "yellow") == 0)                                { *rgb_out = 0xFACC15u; return true; }
    if (strcasecmp(s, "rose") == 0 || strcasecmp(s, "pink") == 0)    { *rgb_out = 0xF43F5Eu; return true; }
    if (strcasecmp(s, "red") == 0)                                   { *rgb_out = 0xEF4444u; return true; }
    if (strcasecmp(s, "emerald") == 0 || strcasecmp(s, "green") == 0){ *rgb_out = 0x10B981u; return true; }
    if (strcasecmp(s, "violet") == 0 || strcasecmp(s, "purple") == 0){ *rgb_out = 0xA78BFAu; return true; }
    if (strcasecmp(s, "blue") == 0)                                  { *rgb_out = 0x60A5FAu; return true; }
    if (strcasecmp(s, "white") == 0)                                 { *rgb_out = 0xFFFFFFu; return true; }

    const char *p = (*s == '#') ? (s + 1) : s;
    const size_t len = strlen(p);
    if (len == 6) {
        uint32_t v = 0;
        for (int i = 0; i < 6; i++) {
            const int h = hex_val(p[i]);
            if (h < 0) return false;
            v = (v << 4) | (uint32_t)h;
        }
        *rgb_out = v;
        return true;
    }
    if (len == 3) {
        const int r = hex_val(p[0]), g = hex_val(p[1]), b = hex_val(p[2]);
        if (r < 0 || g < 0 || b < 0) return false;
        *rgb_out = ((uint32_t)(r * 17) << 16) | ((uint32_t)(g * 17) << 8) | (uint32_t)(b * 17);
        return true;
    }
    return false;
}

static bool jc_color565(jc_t *c, uint16_t *out)
{
    jc_ws(c);
    if (c->p >= c->end) return false;
    if (*c->p == '"') {
        char buf[24];
        if (!jc_str(c, buf, sizeof(buf))) return false;
        uint32_t rgb = 0;
        if (parse_rgb24_str(buf, &rgb)) {
            if (out) *out = face_mind_rgb_to_565(rgb);
        } else {
            if (out) *out = 0;
        }
        return true;
    }
    int64_t n = 0;
    if (!jc_num(c, NULL, &n)) return false;
    if (out) *out = (n > 0) ? face_mind_rgb_to_565((uint32_t)n & 0xFFFFFFu) : 0;
    return true;
}

static void *psram_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

static esp_err_t send_ok_wrapped(httpd_req_t *req, const char *inner_json, size_t resp_cap)
{
    char *resp = psram_alloc(resp_cap);
    if (resp == NULL) {
        return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    }
    if (inner_json == NULL || inner_json[0] != '{') {
        snprintf(resp, resp_cap, "{\"ok\":true}\n");
    } else {
        const int n = snprintf(resp, resp_cap, "{\"ok\":true,%s\n", inner_json + 1);
        if (n <= 0 || (size_t)n >= resp_cap) {
            free(resp);
            return net_http_send_json_err(req, "500 Internal Server Error", "json overflow");
        }
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, resp);
    free(resp);
    return err;
}

/* =========================================================================
 * M23: Glass Mind & Swarm Terrarium (/api/mind, /api/mind/clear)
 * ========================================================================= */

static esp_err_t mind_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    enum { MIND_JSON_CAP = 32768 };
    char *mj = psram_alloc(MIND_JSON_CAP);
    if (mj == NULL) return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    if (face_app_mind_status_json(mj, MIND_JSON_CAP) < 0) {
        free(mj);
        return net_http_send_json_err(req, "500 Internal Server Error", "mind status json overflow");
    }
    const esp_err_t err = send_ok_wrapped(req, mj, MIND_JSON_CAP + 256);
    free(mj);
    return err;
}

typedef struct {
    const char *json;
    size_t len;
    bool mode_off;
    bool ok;
} mind_parse_ctx_t;

static bool parse_mind_node_obj(jc_t *c, face_mind_t *m, bool apply)
{
    jc_ws(c);
    if (c->p >= c->end || *c->p != '{') return false;
    c->p++;
    jc_ws(c);
    if (c->p < c->end && *c->p == '}') {
        c->p++;
        return true;
    }
    char id[FACE_MIND_ID_LEN] = { 0 };
    char label[FACE_MIND_LABEL_LEN] = { 0 };
    char subtitle[FACE_MIND_SUBTITLE_LEN] = { 0 };
    char kind_s[20] = { 0 };
    char state_s[20] = { 0 };
    bool has_label = false, has_sub = false, has_x = false, has_y = false;
    bool pinned = false, remove = false;
    uint16_t color = 0;
    float nx = 0.0f, ny = 0.0f, energy = 0.0f;

    for (;;) {
        char k[24];
        if (!jc_str(c, k, sizeof(k))) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ':') return false;
        c->p++;
        jc_ws(c);

        if (strcmp(k, "id") == 0) {
            if (!jc_str(c, id, sizeof(id))) return false;
        } else if (strcmp(k, "label") == 0) {
            if (!jc_str(c, label, sizeof(label))) return false;
            has_label = true;
        } else if (strcmp(k, "subtitle") == 0) {
            if (!jc_str(c, subtitle, sizeof(subtitle))) return false;
            has_sub = true;
        } else if (strcmp(k, "kind") == 0) {
            if (!jc_str(c, kind_s, sizeof(kind_s))) return false;
        } else if (strcmp(k, "state") == 0) {
            if (!jc_str(c, state_s, sizeof(state_s))) return false;
        } else if (strcmp(k, "color") == 0) {
            if (!jc_color565(c, &color)) return false;
        } else if (strcmp(k, "x") == 0) {
            double d = 0.0;
            if (!jc_num(c, &d, NULL)) return false;
            nx = (float)d;
            has_x = true;
        } else if (strcmp(k, "y") == 0) {
            double d = 0.0;
            if (!jc_num(c, &d, NULL)) return false;
            ny = (float)d;
            has_y = true;
        } else if (strcmp(k, "energy") == 0) {
            double d = 0.0;
            if (!jc_num(c, &d, NULL)) return false;
            energy = (float)d;
        } else if (strcmp(k, "pinned") == 0) {
            if (!jc_bool(c, &pinned)) return false;
        } else if (strcmp(k, "remove") == 0) {
            if (!jc_bool(c, &remove)) return false;
        } else {
            if (!jc_skip(c, 1)) return false;
        }

        jc_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == '}') { c->p++; break; }
        if (*c->p != ',') return false;
        c->p++;
    }

    if (apply && m != NULL && id[0] != '\0') {
        if (remove) {
            (void)face_mind_remove_node(m, id);
        } else {
            face_mind_node_spec_t sp;
            memset(&sp, 0, sizeof(sp));
            sp.id = id;
            sp.label = has_label ? label : NULL;
            sp.subtitle = has_sub ? subtitle : NULL;
            sp.kind = kind_s[0] ? face_mind_node_kind_from_name(kind_s) : FACE_MIND_KIND_IDEA;
            sp.state = state_s[0] ? face_mind_node_state_from_name(state_s) : FACE_MIND_STATE_ACTIVE;
            sp.color = color;
            sp.has_pos = (has_x && has_y);
            sp.pinned = pinned;
            sp.x = nx;
            sp.y = ny;
            sp.energy = energy;
            (void)face_mind_upsert_node(m, &sp);
        }
    }
    return true;
}

static bool resolve_mind_ref(const face_mind_t *m, const char *id_str, int idx,
                             char *out, size_t cap)
{
    if (id_str != NULL && id_str[0] != '\0') {
        snprintf(out, cap, "%s", id_str);
        return true;
    }
    if (m != NULL && idx >= 0 && idx < FACE_MIND_MAX_NODES && m->nodes[idx].used) {
        snprintf(out, cap, "%s", m->nodes[idx].id);
        return true;
    }
    return false;
}

static bool parse_mind_edge_or_pkt(jc_t *c, face_mind_t *m, bool is_packet, bool apply)
{
    jc_ws(c);
    if (c->p >= c->end || *c->p != '{') return false;
    c->p++;
    jc_ws(c);
    if (c->p < c->end && *c->p == '}') {
        c->p++;
        return true;
    }
    char from_id[FACE_MIND_ID_LEN] = { 0 };
    char to_id[FACE_MIND_ID_LEN] = { 0 };
    int from_idx = -1, to_idx = -1;
    char kind_s[20] = { 0 };
    char label[FACE_MIND_EDGE_LABEL_LEN] = { 0 };
    uint16_t color = 0;

    for (;;) {
        char k[24];
        if (!jc_str(c, k, sizeof(k))) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ':') return false;
        c->p++;
        jc_ws(c);

        if (strcmp(k, "from") == 0 || strcmp(k, "from_id") == 0) {
            if (c->p < c->end && *c->p == '"') {
                if (!jc_str(c, from_id, sizeof(from_id))) return false;
            } else {
                int64_t n = -1;
                if (!jc_num(c, NULL, &n)) return false;
                from_idx = (int)n;
            }
        } else if (strcmp(k, "to") == 0 || strcmp(k, "to_id") == 0) {
            if (c->p < c->end && *c->p == '"') {
                if (!jc_str(c, to_id, sizeof(to_id))) return false;
            } else {
                int64_t n = -1;
                if (!jc_num(c, NULL, &n)) return false;
                to_idx = (int)n;
            }
        } else if (strcmp(k, "from_idx") == 0) {
            int64_t n = -1;
            if (!jc_num(c, NULL, &n)) return false;
            from_idx = (int)n;
        } else if (strcmp(k, "to_idx") == 0) {
            int64_t n = -1;
            if (!jc_num(c, NULL, &n)) return false;
            to_idx = (int)n;
        } else if (strcmp(k, "kind") == 0) {
            if (!jc_str(c, kind_s, sizeof(kind_s))) return false;
        } else if (strcmp(k, "label") == 0) {
            if (!jc_str(c, label, sizeof(label))) return false;
        } else if (strcmp(k, "color") == 0) {
            if (!jc_color565(c, &color)) return false;
        } else {
            if (!jc_skip(c, 1)) return false;
        }

        jc_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == '}') { c->p++; break; }
        if (*c->p != ',') return false;
        c->p++;
    }

    if (apply && m != NULL) {
        char rf[FACE_MIND_ID_LEN] = { 0 };
        char rt[FACE_MIND_ID_LEN] = { 0 };
        if (resolve_mind_ref(m, from_id, from_idx, rf, sizeof(rf)) &&
            resolve_mind_ref(m, to_id, to_idx, rt, sizeof(rt))) {
            if (is_packet) {
                (void)face_mind_spawn_packet(m, rf, rt, color, label);
            } else {
                const face_mind_edge_kind_t ek = kind_s[0]
                    ? face_mind_edge_kind_from_name(kind_s)
                    : FACE_MIND_EDGE_EXPLORE;
                (void)face_mind_add_edge(m, rf, rt, ek, label);
            }
        }
    }
    return true;
}

static bool mind_parse_run(const char *json, size_t len, face_mind_t *m,
                           bool apply, bool *mode_off_out)
{
    jc_t c = { json, json + len };
    jc_ws(&c);
    if (c.p >= c.end || *c.p != '{') return false;
    c.p++;
    jc_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        jc_ws(&c);
        return c.p == c.end;
    }

    bool has_mode = false, has_title = false, patch = false;
    char mode_s[20] = { 0 };
    char title[FACE_MIND_TITLE_LEN] = { 0 };
    const char *nodes_p = NULL, *edges_p = NULL, *pkts_p = NULL;

    for (;;) {
        char k[24];
        if (!jc_str(&c, k, sizeof(k))) return false;
        jc_ws(&c);
        if (c.p >= c.end || *c.p != ':') return false;
        c.p++;
        jc_ws(&c);

        if (strcmp(k, "mode") == 0) {
            if (!jc_str(&c, mode_s, sizeof(mode_s))) return false;
            has_mode = true;
        } else if (strcmp(k, "title") == 0) {
            if (!jc_str(&c, title, sizeof(title))) return false;
            has_title = true;
        } else if (strcmp(k, "patch") == 0) {
            if (!jc_bool(&c, &patch)) return false;
        } else if (strcmp(k, "nodes") == 0) {
            if (c.p >= c.end || *c.p != '[') return false;
            nodes_p = c.p;
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == ']') {
                c.p++;
            } else {
                for (;;) {
                    if (!parse_mind_node_obj(&c, NULL, false)) return false;
                    jc_ws(&c);
                    if (c.p >= c.end) return false;
                    if (*c.p == ']') { c.p++; break; }
                    if (*c.p != ',') return false;
                    c.p++;
                }
            }
        } else if (strcmp(k, "edges") == 0) {
            if (c.p >= c.end || *c.p != '[') return false;
            edges_p = c.p;
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == ']') {
                c.p++;
            } else {
                for (;;) {
                    if (!parse_mind_edge_or_pkt(&c, NULL, false, false)) return false;
                    jc_ws(&c);
                    if (c.p >= c.end) return false;
                    if (*c.p == ']') { c.p++; break; }
                    if (*c.p != ',') return false;
                    c.p++;
                }
            }
        } else if (strcmp(k, "packets") == 0) {
            if (c.p >= c.end || *c.p != '[') return false;
            pkts_p = c.p;
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == ']') {
                c.p++;
            } else {
                for (;;) {
                    if (!parse_mind_edge_or_pkt(&c, NULL, true, false)) return false;
                    jc_ws(&c);
                    if (c.p >= c.end) return false;
                    if (*c.p == ']') { c.p++; break; }
                    if (*c.p != ',') return false;
                    c.p++;
                }
            }
        } else {
            if (!jc_skip(&c, 1)) return false;
        }

        jc_ws(&c);
        if (c.p >= c.end) return false;
        if (*c.p == '}') { c.p++; break; }
        if (*c.p != ',') return false;
        c.p++;
    }
    jc_ws(&c);
    if (c.p != c.end) return false;

    face_mind_mode_t target_mode = FACE_MIND_MIND;
    if (has_mode) {
        if (strcasecmp(mode_s, "none") == 0 || strcasecmp(mode_s, "off") == 0) {
            target_mode = FACE_MIND_OFF;
        } else if (strcasecmp(mode_s, "mind") == 0) {
            target_mode = FACE_MIND_MIND;
        } else if (strcasecmp(mode_s, "swarm") == 0) {
            target_mode = FACE_MIND_SWARM;
        } else {
            return false;
        }
    }
    if (mode_off_out) *mode_off_out = (has_mode && target_mode == FACE_MIND_OFF);

    if (!apply || m == NULL) return true;

    if (has_mode && target_mode == FACE_MIND_OFF) {
        face_mind_clear(m);
        m->mode = FACE_MIND_OFF;
        return true;
    }

    if (!patch) {
        face_mind_clear(m);
    }
    if (!has_mode) {
        target_mode = (m->mode != FACE_MIND_OFF) ? m->mode : FACE_MIND_MIND;
    }
    face_mind_set_mode(m, target_mode, has_title ? title : NULL);

    /* Apply nodes BEFORE edges & packets so edge endpoint lookup always resolves! */
    if (nodes_p != NULL) {
        jc_t nc = { nodes_p + 1, json + len };
        jc_ws(&nc);
        if (nc.p < nc.end && *nc.p != ']') {
            for (;;) {
                (void)parse_mind_node_obj(&nc, m, true);
                jc_ws(&nc);
                if (nc.p >= nc.end || *nc.p == ']') break;
                if (*nc.p == ',') nc.p++;
            }
        }
    }
    if (edges_p != NULL) {
        jc_t ec = { edges_p + 1, json + len };
        jc_ws(&ec);
        if (ec.p < ec.end && *ec.p != ']') {
            for (;;) {
                (void)parse_mind_edge_or_pkt(&ec, m, false, true);
                jc_ws(&ec);
                if (ec.p >= ec.end || *ec.p == ']') break;
                if (*ec.p == ',') ec.p++;
            }
        }
    }
    if (pkts_p != NULL) {
        jc_t pc = { pkts_p + 1, json + len };
        jc_ws(&pc);
        if (pc.p < pc.end && *pc.p != ']') {
            for (;;) {
                (void)parse_mind_edge_or_pkt(&pc, m, true, true);
                jc_ws(&pc);
                if (pc.p >= pc.end || *pc.p == ']') break;
                if (*pc.p == ',') pc.p++;
            }
        }
    }
    return true;
}

static void mind_mutate_cb(face_mind_t *m, void *ctx)
{
    mind_parse_ctx_t *mc = (mind_parse_ctx_t *)ctx;
    mc->ok = mind_parse_run(mc->json, mc->len, m, true, &mc->mode_off);
}

static esp_err_t mind_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 32768, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }
    mind_parse_ctx_t ctx = {
        .json = (const char *)body,
        .len = len,
        .mode_off = false,
        .ok = false,
    };
    if (!mind_parse_run(ctx.json, ctx.len, NULL, false, &ctx.mode_off)) {
        free(body);
        return net_http_send_json_err(req, "400 Bad Request", "invalid mind json");
    }
    const esp_err_t err = face_app_mind_mutate(!ctx.mode_off, mind_mutate_cb, &ctx);
    free(body);
    if (err != ESP_OK || !ctx.ok) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return mind_get_handler(req);
}

static esp_err_t mind_clear_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    net_http_drain_small_body(req);
    face_app_mind_clear();
    return mind_get_handler(req);
}

/* =========================================================================
 * M24: Shared Tactile Canvas & Desk Vision Look
 * ========================================================================= */

static esp_err_t canvas_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *cj = psram_alloc(1024);
    if (cj == NULL) return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    if (face_app_canvas_status_json(cj, 1024) < 0) {
        snprintf(cj, 1024, "{\"active\":false,\"mode\":\"none\"}");
    }
    const esp_err_t err = send_ok_wrapped(req, cj, 1280);
    free(cj);
    return err;
}

static esp_err_t canvas_export_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *ej = psram_alloc(24576);
    if (ej == NULL) return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    if (face_app_canvas_export_json(ej, 24576) < 0) {
        free(ej);
        return net_http_send_json_err(req, "500 Internal Server Error", "canvas export overflow");
    }
    const esp_err_t err = send_ok_wrapped(req, ej, 25088);
    free(ej);
    return err;
}

static bool parse_canvas_point(jc_t *c, face_canvas_pt_t *pt)
{
    jc_ws(c);
    if (c->p >= c->end) return false;
    if (*c->p == '[') {
        c->p++;
        double x = 0.0, y = 0.0;
        if (!jc_num(c, &x, NULL)) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ',') return false;
        c->p++;
        if (!jc_num(c, &y, NULL)) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ']') return false;
        c->p++;
        if (pt) {
            pt->x = (int16_t)lround(x);
            pt->y = (int16_t)lround(y);
        }
        return true;
    }
    if (*c->p == '{') {
        c->p++;
        double x = 0.0, y = 0.0;
        bool hx = false, hy = false;
        jc_ws(c);
        if (c->p < c->end && *c->p == '}') return false;
        for (;;) {
            char k[16];
            if (!jc_str(c, k, sizeof(k))) return false;
            jc_ws(c);
            if (c->p >= c->end || *c->p != ':') return false;
            c->p++;
            if (strcmp(k, "x") == 0) {
                if (!jc_num(c, &x, NULL)) return false;
                hx = true;
            } else if (strcmp(k, "y") == 0) {
                if (!jc_num(c, &y, NULL)) return false;
                hy = true;
            } else {
                if (!jc_skip(c, 2)) return false;
            }
            jc_ws(c);
            if (c->p >= c->end) return false;
            if (*c->p == '}') { c->p++; break; }
            if (*c->p != ',') return false;
            c->p++;
        }
        if (!hx || !hy) return false;
        if (pt) {
            pt->x = (int16_t)lround(x);
            pt->y = (int16_t)lround(y);
        }
        return true;
    }
    return false;
}

static bool parse_canvas_stroke_obj(jc_t *c, face_canvas_t *cv,
                                    face_canvas_pt_t *pts_scratch, bool apply)
{
    jc_ws(c);
    if (c->p >= c->end || *c->p != '{') return false;
    c->p++;
    jc_ws(c);
    if (c->p < c->end && *c->p == '}') { c->p++; return true; }

    uint16_t color = face_canvas_palette_color(0);
    uint8_t width = 4;
    bool animate = true;
    int pt_count = 0;

    for (;;) {
        char k[20];
        if (!jc_str(c, k, sizeof(k))) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ':') return false;
        c->p++;
        jc_ws(c);

        if (strcmp(k, "color") == 0) {
            uint16_t col = 0;
            if (!jc_color565(c, &col)) return false;
            if (col != 0) color = col;
        } else if (strcmp(k, "width") == 0) {
            int64_t w = 4;
            if (!jc_num(c, NULL, &w)) return false;
            if (w < 1) w = 1;
            if (w > 32) w = 32;
            width = (uint8_t)w;
        } else if (strcmp(k, "animate") == 0) {
            if (!jc_bool(c, &animate)) return false;
        } else if (strcmp(k, "points") == 0) {
            if (c->p >= c->end || *c->p != '[') return false;
            c->p++;
            jc_ws(c);
            if (c->p < c->end && *c->p == ']') {
                c->p++;
            } else {
                for (;;) {
                    face_canvas_pt_t pt = { 0, 0 };
                    if (!parse_canvas_point(c, &pt)) return false;
                    if (apply && pts_scratch != NULL && pt_count < FACE_CANVAS_MAX_AI_POINTS) {
                        pts_scratch[pt_count++] = pt;
                    }
                    jc_ws(c);
                    if (c->p >= c->end) return false;
                    if (*c->p == ']') { c->p++; break; }
                    if (*c->p != ',') return false;
                    c->p++;
                }
            }
        } else {
            if (!jc_skip(c, 1)) return false;
        }

        jc_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == '}') { c->p++; break; }
        if (*c->p != ',') return false;
        c->p++;
    }

    if (apply && cv != NULL && pts_scratch != NULL && pt_count > 0) {
        (void)face_canvas_add_ai_stroke(cv, pts_scratch, pt_count, color, width, animate);
    }
    return true;
}

static bool parse_canvas_callout_obj(jc_t *c, face_canvas_t *cv, bool apply)
{
    jc_ws(c);
    if (c->p >= c->end || *c->p != '{') return false;
    c->p++;
    jc_ws(c);
    if (c->p < c->end && *c->p == '}') { c->p++; return true; }

    char kind_s[16] = "arrow";
    char label[FACE_CANVAS_LABEL_LEN] = { 0 };
    int16_t x = 0, y = 0, tx = 0, ty = 0, w = 0, h = 0, r = 0;
    bool has_r = false, has_w = false;
    uint16_t color = 0;

    for (;;) {
        char k[20];
        if (!jc_str(c, k, sizeof(k))) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ':') return false;
        c->p++;
        jc_ws(c);

        if (strcmp(k, "kind") == 0 || strcmp(k, "type") == 0) {
            if (!jc_str(c, kind_s, sizeof(kind_s))) return false;
        } else if (strcmp(k, "label") == 0) {
            if (!jc_str(c, label, sizeof(label))) return false;
        } else if (strcmp(k, "color") == 0) {
            if (!jc_color565(c, &color)) return false;
        } else if (strcmp(k, "x") == 0) {
            int64_t n = 0; if (!jc_num(c, NULL, &n)) return false; x = (int16_t)n;
        } else if (strcmp(k, "y") == 0) {
            int64_t n = 0; if (!jc_num(c, NULL, &n)) return false; y = (int16_t)n;
        } else if (strcmp(k, "tx") == 0) {
            int64_t n = 0; if (!jc_num(c, NULL, &n)) return false; tx = (int16_t)n;
        } else if (strcmp(k, "ty") == 0) {
            int64_t n = 0; if (!jc_num(c, NULL, &n)) return false; ty = (int16_t)n;
        } else if (strcmp(k, "w") == 0) {
            int64_t n = 0; if (!jc_num(c, NULL, &n)) return false; w = (int16_t)n; has_w = true;
        } else if (strcmp(k, "h") == 0) {
            int64_t n = 0; if (!jc_num(c, NULL, &n)) return false; h = (int16_t)n;
        } else if (strcmp(k, "r") == 0) {
            int64_t n = 0; if (!jc_num(c, NULL, &n)) return false; r = (int16_t)n; has_r = true;
        } else {
            if (!jc_skip(c, 1)) return false;
        }

        jc_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == '}') { c->p++; break; }
        if (*c->p != ',') return false;
        c->p++;
    }

    if (apply && cv != NULL) {
        face_canvas_callout_spec_t sp;
        memset(&sp, 0, sizeof(sp));
        sp.kind = face_canvas_callout_kind_from_name(kind_s);
        sp.x = x;
        sp.y = y;
        sp.tx = tx;
        sp.ty = ty;
        /* face_canvas stores circle radius in sp.w; host tools send "r". */
        sp.w = (sp.kind == FACE_CANVAS_CALLOUT_CIRCLE && has_r && !has_w) ? r : w;
        sp.h = h;
        sp.color = color;
        sp.label = label;
        (void)face_canvas_add_callout(cv, &sp);
    }
    return true;
}

typedef struct {
    const char *json;
    size_t len;
    face_canvas_pt_t *pts_scratch;
    bool mode_off;
    bool release_bg;
    bool ok;
} canvas_parse_ctx_t;

static bool canvas_parse_run(const char *json, size_t len, face_canvas_t *cv,
                             face_canvas_pt_t *pts_scratch, bool apply,
                             bool *mode_off_out, bool *release_bg_out)
{
    jc_t c = { json, json + len };
    jc_ws(&c);
    if (c.p >= c.end || *c.p != '{') return false;
    c.p++;
    jc_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        jc_ws(&c);
        return c.p == c.end;
    }

    bool has_mode = false, has_title = false;
    bool clear_user = false, clear_ai = false, clear_callouts = false;
    bool has_ink = false;
    int ink_idx = 0;
    char mode_s[20] = { 0 };
    char title[FACE_CANVAS_TITLE_LEN] = { 0 };
    const char *strokes_p = NULL, *callouts_p = NULL;

    for (;;) {
        char k[24];
        if (!jc_str(&c, k, sizeof(k))) return false;
        jc_ws(&c);
        if (c.p >= c.end || *c.p != ':') return false;
        c.p++;
        jc_ws(&c);

        if (strcmp(k, "mode") == 0) {
            if (!jc_str(&c, mode_s, sizeof(mode_s))) return false;
            has_mode = true;
        } else if (strcmp(k, "title") == 0) {
            if (!jc_str(&c, title, sizeof(title))) return false;
            has_title = true;
        } else if (strcmp(k, "clear_user") == 0) {
            if (!jc_bool(&c, &clear_user)) return false;
        } else if (strcmp(k, "clear_ai") == 0) {
            if (!jc_bool(&c, &clear_ai)) return false;
        } else if (strcmp(k, "clear_callouts") == 0) {
            if (!jc_bool(&c, &clear_callouts)) return false;
        } else if (strcmp(k, "ink") == 0) {
            int64_t n = 0;
            if (!jc_num(&c, NULL, &n)) return false;
            ink_idx = (int)n;
            has_ink = true;
        } else if (strcmp(k, "ai_strokes") == 0) {
            if (c.p >= c.end || *c.p != '[') return false;
            strokes_p = c.p;
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == ']') {
                c.p++;
            } else {
                for (;;) {
                    if (!parse_canvas_stroke_obj(&c, NULL, NULL, false)) return false;
                    jc_ws(&c);
                    if (c.p >= c.end) return false;
                    if (*c.p == ']') { c.p++; break; }
                    if (*c.p != ',') return false;
                    c.p++;
                }
            }
        } else if (strcmp(k, "callouts") == 0) {
            if (c.p >= c.end || *c.p != '[') return false;
            callouts_p = c.p;
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == ']') {
                c.p++;
            } else {
                for (;;) {
                    if (!parse_canvas_callout_obj(&c, NULL, false)) return false;
                    jc_ws(&c);
                    if (c.p >= c.end) return false;
                    if (*c.p == ']') { c.p++; break; }
                    if (*c.p != ',') return false;
                    c.p++;
                }
            }
        } else {
            if (!jc_skip(&c, 1)) return false;
        }

        jc_ws(&c);
        if (c.p >= c.end) return false;
        if (*c.p == '}') { c.p++; break; }
        if (*c.p != ',') return false;
        c.p++;
    }
    jc_ws(&c);
    if (c.p != c.end) return false;

    face_canvas_mode_t target_mode = FACE_CANVAS_DRAW;
    if (has_mode) {
        if (strcasecmp(mode_s, "none") == 0 || strcasecmp(mode_s, "off") == 0) {
            target_mode = FACE_CANVAS_OFF;
        } else if (strcasecmp(mode_s, "draw") == 0) {
            target_mode = FACE_CANVAS_DRAW;
        } else if (strcasecmp(mode_s, "annotate") == 0) {
            target_mode = FACE_CANVAS_ANNOTATE;
        } else {
            return false;
        }
    }
    if (mode_off_out) *mode_off_out = (has_mode && target_mode == FACE_CANVAS_OFF);
    if (release_bg_out) *release_bg_out = (has_mode && target_mode != FACE_CANVAS_ANNOTATE);

    if (!apply || cv == NULL) return true;

    if (has_mode && target_mode == FACE_CANVAS_OFF) {
        face_canvas_clear_all(cv);
        cv->mode = FACE_CANVAS_OFF;
        return true;
    }

    if (!has_mode) {
        target_mode = (cv->mode != FACE_CANVAS_OFF) ? cv->mode : FACE_CANVAS_DRAW;
    }
    face_canvas_set_mode(cv, target_mode, has_title ? title : NULL);
    if (has_ink) face_canvas_set_ink(cv, ink_idx);
    if (clear_user) face_canvas_clear_user(cv);
    if (clear_ai) {
        face_canvas_clear_ai(cv);
        face_canvas_clear_callouts(cv);
    } else if (clear_callouts) {
        face_canvas_clear_callouts(cv);
    }

    if (strokes_p != NULL) {
        jc_t sc = { strokes_p + 1, json + len };
        jc_ws(&sc);
        if (sc.p < sc.end && *sc.p != ']') {
            for (;;) {
                (void)parse_canvas_stroke_obj(&sc, cv, pts_scratch, true);
                jc_ws(&sc);
                if (sc.p >= sc.end || *sc.p == ']') break;
                if (*sc.p == ',') sc.p++;
            }
        }
    }
    if (callouts_p != NULL) {
        jc_t cc = { callouts_p + 1, json + len };
        jc_ws(&cc);
        if (cc.p < cc.end && *cc.p != ']') {
            for (;;) {
                (void)parse_canvas_callout_obj(&cc, cv, true);
                jc_ws(&cc);
                if (cc.p >= cc.end || *cc.p == ']') break;
                if (*cc.p == ',') cc.p++;
            }
        }
    }
    return true;
}

static void canvas_mutate_cb(face_canvas_t *cv, void *ctx)
{
    canvas_parse_ctx_t *cc = (canvas_parse_ctx_t *)ctx;
    cc->ok = canvas_parse_run(cc->json, cc->len, cv, cc->pts_scratch, true,
                              &cc->mode_off, &cc->release_bg);
}

static esp_err_t canvas_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 49152, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }
    canvas_parse_ctx_t ctx = {
        .json = (const char *)body,
        .len = len,
        .pts_scratch = NULL,
        .mode_off = false,
        .release_bg = false,
        .ok = false,
    };
    if (!canvas_parse_run(ctx.json, ctx.len, NULL, NULL, false,
                          &ctx.mode_off, &ctx.release_bg)) {
        free(body);
        return net_http_send_json_err(req, "400 Bad Request", "invalid canvas json");
    }
    ctx.pts_scratch = psram_alloc(FACE_CANVAS_MAX_AI_POINTS * sizeof(face_canvas_pt_t));
    if (ctx.pts_scratch == NULL) {
        free(body);
        return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    }
    const esp_err_t err = face_app_canvas_mutate(!ctx.mode_off, ctx.release_bg,
                                                 canvas_mutate_cb, &ctx);
    free(ctx.pts_scratch);
    free(body);
    if (err != ESP_OK || !ctx.ok) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return canvas_get_handler(req);
}

static esp_err_t canvas_clear_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    net_http_drain_small_body(req);
    face_app_canvas_clear();
    return canvas_get_handler(req);
}

static esp_err_t desk_look_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char title[FACE_CANVAS_TITLE_LEN] = { 0 };
    char prompt[220] = { 0 };

    if (req->content_len > 0) {
        size_t len = 0;
        uint8_t *body = net_http_recv_body_psram(req, 2048, &len, 10000);
        if (body == NULL) {
            return net_http_send_json_err(req, "400 Bad Request", "invalid body");
        }
        jc_t c = { (const char *)body, (const char *)body + len };
        jc_ws(&c);
        bool ok = false;
        if (c.p < c.end && *c.p == '{') {
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
                jc_ws(&c);
                ok = (c.p == c.end);
            } else {
                ok = true;
                for (;;) {
                    char k[24];
                    if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                    jc_ws(&c);
                    if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                    c.p++;
                    if (strcmp(k, "title") == 0) {
                        if (!jc_str(&c, title, sizeof(title))) { ok = false; break; }
                    } else if (strcmp(k, "prompt") == 0) {
                        if (!jc_str(&c, prompt, sizeof(prompt))) { ok = false; break; }
                    } else {
                        if (!jc_skip(&c, 1)) { ok = false; break; }
                    }
                    jc_ws(&c);
                    if (c.p >= c.end) { ok = false; break; }
                    if (*c.p == '}') { c.p++; break; }
                    if (*c.p != ',') { ok = false; break; }
                    c.p++;
                }
                if (ok) {
                    jc_ws(&c);
                    ok = (c.p == c.end);
                }
            }
        }
        free(body);
        if (!ok) {
            return net_http_send_json_err(req, "400 Bad Request", "invalid desk/look json");
        }
    }

    const char *use_title = title[0] ? title : (prompt[0] ? prompt : "Desk Look");
    int pw = 0, ph = 0;
    size_t pbytes = 0;
    const esp_err_t err = face_app_desk_look(use_title, &pw, &ph, &pbytes);
    if (err != ESP_OK) {
        const char *st = "500 Internal Server Error";
        if (err == ESP_ERR_INVALID_STATE) {
            st = "409 Conflict";
        } else if (err == ESP_ERR_TIMEOUT) {
            st = "504 Gateway Timeout";
        }
        return net_http_send_json_err(req, st, esp_err_to_name(err));
    }

    char *cj = psram_alloc(1024);
    char *resp = psram_alloc(1536);
    if (cj == NULL || resp == NULL) {
        free(cj);
        free(resp);
        return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    }
    if (face_app_canvas_status_json(cj, 1024) < 0 || cj[0] != '{') {
        snprintf(cj, 1024, "{\"active\":true,\"mode\":\"annotate\",\"has_photo\":true}");
    }
    char esc_prompt[320];
    face_proto_json_escape(esc_prompt, sizeof(esc_prompt), prompt);
    const int n = snprintf(resp, 1536,
                           "{\"ok\":true,\"photo_width\":%d,\"photo_height\":%d,"
                           "\"photo_bytes\":%u,\"prompt\":\"%s\",%s\n",
                           pw, ph, (unsigned)pbytes, esc_prompt, cj + 1);
    free(cj);
    if (n <= 0 || n >= 1536) {
        free(resp);
        return net_http_send_json_err(req, "500 Internal Server Error", "json overflow");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_sendstr(req, resp);
    free(resp);
    return sret;
}

/* =========================================================================
 * M25: Procedural Expressive Audio Synth (/api/synth, /api/synth/stop)
 * ========================================================================= */

static esp_err_t synth_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char sj[256];
    if (audio_synth_status_json(sj, sizeof(sj)) < 0) {
        snprintf(sj, sizeof(sj), "{\"active\":false,\"mode\":\"idle\"}");
    }
    return send_ok_wrapped(req, sj, 320);
}

static face_synth_wave_t parse_wave_name(const char *s)
{
    if (s == NULL) return FACE_SYNTH_SINE;
    if (strcasecmp(s, "tri") == 0 || strcasecmp(s, "triangle") == 0) return FACE_SYNTH_TRI;
    if (strcasecmp(s, "fm") == 0)      return FACE_SYNTH_FM;
    if (strcasecmp(s, "marimba") == 0) return FACE_SYNTH_MARIMBA;
    if (strcasecmp(s, "chord") == 0)   return FACE_SYNTH_CHORD;
    if (strcasecmp(s, "noise") == 0)   return FACE_SYNTH_NOISE;
    return FACE_SYNTH_SINE;
}

static bool parse_synth_note_obj(jc_t *c, face_synth_note_t *out)
{
    jc_ws(c);
    if (c->p >= c->end || *c->p != '{') return false;
    c->p++;
    jc_ws(c);
    if (c->p < c->end && *c->p == '}') { c->p++; return false; }

    face_synth_note_t n;
    memset(&n, 0, sizeof(n));
    n.wave = FACE_SYNTH_SINE;
    n.duration_ms = 150u;
    n.gain = 0.65f;

    for (;;) {
        char k[24];
        if (!jc_str(c, k, sizeof(k))) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ':') return false;
        c->p++;
        jc_ws(c);

        if (strcmp(k, "wave") == 0 || strcmp(k, "waveform") == 0) {
            char ws[20];
            if (!jc_str(c, ws, sizeof(ws))) return false;
            n.wave = parse_wave_name(ws);
        } else if (strcmp(k, "freq") == 0 || strcmp(k, "freq_hz") == 0 ||
                   strcmp(k, "freq_start_hz") == 0) {
            double d = 0.0; if (!jc_num(c, &d, NULL)) return false; n.freq_start_hz = (float)d;
        } else if (strcmp(k, "freq_end") == 0 || strcmp(k, "freq_end_hz") == 0) {
            double d = 0.0; if (!jc_num(c, &d, NULL)) return false; n.freq_end_hz = (float)d;
        } else if (strcmp(k, "ms") == 0 || strcmp(k, "duration_ms") == 0) {
            int64_t v = 150; if (!jc_num(c, NULL, &v)) return false;
            if (v < 10) v = 10;
            if (v > 10000) v = 10000;
            n.duration_ms = (uint32_t)v;
        } else if (strcmp(k, "amp") == 0 || strcmp(k, "gain") == 0) {
            double d = 0.65; if (!jc_num(c, &d, NULL)) return false; n.gain = (float)d;
        } else if (strcmp(k, "fm_ratio") == 0) {
            double d = 2.0; if (!jc_num(c, &d, NULL)) return false; n.fm_ratio = (float)d;
        } else if (strcmp(k, "fm_index") == 0) {
            double d = 2.0; if (!jc_num(c, &d, NULL)) return false; n.fm_index = (float)d;
        } else if (strcmp(k, "attack_ms") == 0) {
            int64_t v = 0; if (!jc_num(c, NULL, &v)) return false;
            if (v < 0) v = 0;
            if (v > 5000) v = 5000;
            n.attack_ms = (uint16_t)v;
        } else if (strcmp(k, "release_ms") == 0) {
            int64_t v = 0; if (!jc_num(c, NULL, &v)) return false;
            if (v < 0) v = 0;
            if (v > 5000) v = 5000;
            n.release_ms = (uint16_t)v;
        } else if (strcmp(k, "delay_ms") == 0) {
            int64_t v = 0; if (!jc_num(c, NULL, &v)) return false;
            if (v < 0) v = 0;
            if (v > 10000) v = 10000;
            n.delay_ms = (uint32_t)v;
        } else if (strcmp(k, "chord_mode") == 0) {
            if (c->p < c->end && *c->p == '"') {
                char cs[16];
                if (!jc_str(c, cs, sizeof(cs))) return false;
                if (strcasecmp(cs, "maj") == 0) n.chord_mode = FACE_SYNTH_CHORD_MAJ;
                else if (strcasecmp(cs, "min7") == 0) n.chord_mode = FACE_SYNTH_CHORD_MIN7;
                else if (strcasecmp(cs, "sus2") == 0) n.chord_mode = FACE_SYNTH_CHORD_SUS2;
                else n.chord_mode = FACE_SYNTH_CHORD_MAJ9;
            } else {
                int64_t v = 0; if (!jc_num(c, NULL, &v)) return false;
                n.chord_mode = (int8_t)v;
            }
        } else {
            if (!jc_skip(c, 1)) return false;
        }

        jc_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == '}') { c->p++; break; }
        if (*c->p != ',') return false;
        c->p++;
    }
    if (out) *out = n;
    return true;
}

static esp_err_t synth_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 8192, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }

    char motif[24] = { 0 };
    char ambient[24] = { 0 };
    uint32_t duration_ms = 0;
    face_synth_note_t *notes = NULL;
    size_t note_count = 0;
    bool has_notes = false;
    bool too_many_notes = false;
    bool oom = false;

    jc_t c = { (const char *)body, (const char *)body + len };
    jc_ws(&c);
    bool ok = (c.p < c.end && *c.p == '{');
    if (ok) {
        c.p++;
        jc_ws(&c);
        if (c.p < c.end && *c.p == '}') {
            c.p++;
            jc_ws(&c);
            ok = (c.p == c.end);
        } else {
            for (;;) {
                char k[24];
                if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                c.p++;
                jc_ws(&c);
                if (strcmp(k, "motif") == 0) {
                    if (!jc_str(&c, motif, sizeof(motif))) { ok = false; break; }
                } else if (strcmp(k, "ambient") == 0) {
                    if (!jc_str(&c, ambient, sizeof(ambient))) { ok = false; break; }
                } else if (strcmp(k, "duration_ms") == 0) {
                    int64_t v = 0;
                    if (!jc_num(&c, NULL, &v) || v < 0) { ok = false; break; }
                    duration_ms = (v > 3600000LL) ? 3600000u : (uint32_t)v;
                } else if (strcmp(k, "notes") == 0) {
                    if (c.p >= c.end || *c.p != '[') { ok = false; break; }
                    has_notes = true;
                    note_count = 0;
                    if (notes == NULL) {
                        notes = psram_alloc(FACE_SYNTH_MAX_NOTES * sizeof(*notes));
                        if (notes == NULL) { oom = true; ok = false; break; }
                    }
                    c.p++;
                    jc_ws(&c);
                    if (c.p < c.end && *c.p == ']') {
                        c.p++;
                    } else {
                        for (;;) {
                            face_synth_note_t nt;
                            if (!parse_synth_note_obj(&c, &nt)) { ok = false; break; }
                            if (note_count >= FACE_SYNTH_MAX_NOTES) {
                                too_many_notes = true;
                                ok = false;
                                break;
                            }
                            notes[note_count++] = nt;
                            jc_ws(&c);
                            if (c.p >= c.end) { ok = false; break; }
                            if (*c.p == ']') { c.p++; break; }
                            if (*c.p != ',') { ok = false; break; }
                            c.p++;
                        }
                        if (!ok) break;
                    }
                } else {
                    if (!jc_skip(&c, 1)) { ok = false; break; }
                }
                jc_ws(&c);
                if (c.p >= c.end) { ok = false; break; }
                if (*c.p == '}') { c.p++; break; }
                if (*c.p != ',') { ok = false; break; }
                c.p++;
            }
            if (ok) {
                jc_ws(&c);
                ok = (c.p == c.end);
            }
        }
    }
    free(body);
    if (!ok) {
        free(notes);
        if (oom) {
            return net_http_send_json_err(req, "500 Internal Server Error", "oom");
        }
        if (too_many_notes) {
            return net_http_send_json_err(req, "400 Bad Request",
                                          "too many notes (max 24)");
        }
        return net_http_send_json_err(req, "400 Bad Request", "invalid synth json");
    }

    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (motif[0] != '\0') {
        err = audio_synth_start_motif(motif);
    } else if (ambient[0] != '\0') {
        if (strcasecmp(ambient, "none") == 0 || strcasecmp(ambient, "off") == 0) {
            audio_synth_stop();
            err = ESP_OK;
        } else {
            err = audio_synth_start_ambient(ambient, duration_ms);
        }
    } else if (has_notes && note_count > 0 && notes != NULL) {
        err = audio_synth_start_notes(notes, note_count);
    }
    free(notes);

    if (err == ESP_ERR_INVALID_STATE) {
        return net_http_send_json_err(req, "409 Conflict", "audio busy (duplex voice active)");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid motif, ambient, or notes");
    }
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return synth_get_handler(req);
}

static esp_err_t synth_stop_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    net_http_drain_small_body(req);
    audio_synth_stop();
    char sj[256], resp[320];
    if (audio_synth_status_json(sj, sizeof(sj)) < 0 || sj[0] != '{') {
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"stopped\":true,\"active\":false}\n");
    } else {
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"stopped\":true,%s\n", sj + 1);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, resp);
}

/* =========================================================================
 * M26: Living Room Sense (/api/sense)
 * ========================================================================= */

static esp_err_t sense_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char sj[448];
    if (face_app_sense_status_json(sj, sizeof(sj)) < 0) {
        snprintf(sj, sizeof(sj), "{\"room_sync\":false,\"acoustic\":false,\"gestures\":false}");
    }
    return send_ok_wrapped(req, sj, 512);
}

static esp_err_t sense_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 1024, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }
    face_sense_cfg_patch_t patch;
    memset(&patch, 0, sizeof(patch));

    jc_t c = { (const char *)body, (const char *)body + len };
    jc_ws(&c);
    bool ok = (c.p < c.end && *c.p == '{');
    if (ok) {
        c.p++;
        jc_ws(&c);
        if (c.p < c.end && *c.p == '}') {
            c.p++;
            jc_ws(&c);
            ok = (c.p == c.end);
        } else {
            for (;;) {
                char k[28];
                if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                c.p++;
                if (strcmp(k, "room_sync") == 0) {
                    if (!jc_bool(&c, &patch.room_sync)) { ok = false; break; }
                    patch.has_room_sync = true;
                } else if (strcmp(k, "acoustic") == 0) {
                    if (!jc_bool(&c, &patch.acoustic)) { ok = false; break; }
                    patch.has_acoustic = true;
                } else if (strcmp(k, "gestures") == 0) {
                    if (!jc_bool(&c, &patch.gestures)) { ok = false; break; }
                    patch.has_gestures = true;
                } else if (strcmp(k, "auto_pause_on_palm") == 0) {
                    if (!jc_bool(&c, &patch.auto_pause_on_palm)) { ok = false; break; }
                    patch.has_auto_pause_on_palm = true;
                } else {
                    if (!jc_skip(&c, 1)) { ok = false; break; }
                }
                jc_ws(&c);
                if (c.p >= c.end) { ok = false; break; }
                if (*c.p == '}') { c.p++; break; }
                if (*c.p != ',') { ok = false; break; }
                c.p++;
            }
            if (ok) {
                jc_ws(&c);
                ok = (c.p == c.end);
            }
        }
    }
    free(body);
    if (!ok) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid sense json");
    }
    const esp_err_t err = face_app_set_sense(&patch);
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return sense_get_handler(req);
}

/* =========================================================================
 * M27a: Living Desk World (/api/world)
 * ========================================================================= */

static esp_err_t world_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char wj[320];
    if (face_app_world_status_json(wj, sizeof(wj)) < 0) {
        snprintf(wj, sizeof(wj), "{\"active\":false,\"idle_mode\":\"sleep\",\"scene\":\"bangkok\"}");
    }
    return send_ok_wrapped(req, wj, 384);
}

static esp_err_t world_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 1024, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }
    bool has_active = false, active = false;
    char idle_mode[16] = { 0 };
    char scene[24] = { 0 };

    jc_t c = { (const char *)body, (const char *)body + len };
    jc_ws(&c);
    bool ok = (c.p < c.end && *c.p == '{');
    if (ok) {
        c.p++;
        jc_ws(&c);
        if (c.p < c.end && *c.p == '}') {
            c.p++;
            jc_ws(&c);
            ok = (c.p == c.end);
        } else {
            for (;;) {
                char k[24];
                if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                c.p++;
                if (strcmp(k, "active") == 0) {
                    if (!jc_bool(&c, &active)) { ok = false; break; }
                    has_active = true;
                } else if (strcmp(k, "idle_mode") == 0) {
                    if (!jc_str(&c, idle_mode, sizeof(idle_mode))) { ok = false; break; }
                } else if (strcmp(k, "scene") == 0) {
                    if (!jc_str(&c, scene, sizeof(scene))) { ok = false; break; }
                } else {
                    if (!jc_skip(&c, 1)) { ok = false; break; }
                }
                jc_ws(&c);
                if (c.p >= c.end) { ok = false; break; }
                if (*c.p == '}') { c.p++; break; }
                if (*c.p != ',') { ok = false; break; }
                c.p++;
            }
            if (ok) {
                jc_ws(&c);
                ok = (c.p == c.end);
            }
        }
    }
    free(body);
    if (!ok) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid world json");
    }
    const esp_err_t err = face_app_set_world(has_active, active,
                                             idle_mode[0] ? idle_mode : NULL,
                                             scene[0] ? scene : NULL);
    if (err == ESP_ERR_INVALID_ARG) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid scene or idle_mode");
    }
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return world_get_handler(req);
}

/* =========================================================================
 * M27b: Physical Scrapbook (/api/scrapbook*)
 * ========================================================================= */

static esp_err_t scrapbook_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    bool showing = false;
    int cur_idx = 0;
    face_app_scrapbook_get_view(&showing, &cur_idx);
    enum { SB_JSON_CAP = 32768 };
    char *buf = psram_alloc(SB_JSON_CAP);
    if (buf == NULL) return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    const int n = scrapbook_list_json(buf, SB_JSON_CAP - 2, showing, cur_idx);
    if (n <= 0) {
        free(buf);
        return net_http_send_json_err(req, "500 Internal Server Error", "scrapbook list failed");
    }
    buf[n] = '\n';
    buf[n + 1] = '\0';
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, buf);
    free(buf);
    return err;
}

static esp_err_t scrapbook_pin_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char title[48] = { 0 };
    char note[96] = { 0 };
    char source[16] = "screen";
    char mood[24] = { 0 };

    if (req->content_len > 0) {
        size_t len = 0;
        uint8_t *body = net_http_recv_body_psram(req, 1024, &len, 10000);
        if (body == NULL) {
            return net_http_send_json_err(req, "400 Bad Request", "invalid body");
        }
        jc_t c = { (const char *)body, (const char *)body + len };
        jc_ws(&c);
        bool ok = (c.p < c.end && *c.p == '{');
        if (ok) {
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
                jc_ws(&c);
                ok = (c.p == c.end);
            } else {
                for (;;) {
                    char k[20];
                    if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                    jc_ws(&c);
                    if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                    c.p++;
                    if (strcmp(k, "title") == 0) {
                        if (!jc_str(&c, title, sizeof(title))) { ok = false; break; }
                    } else if (strcmp(k, "note") == 0) {
                        if (!jc_str(&c, note, sizeof(note))) { ok = false; break; }
                    } else if (strcmp(k, "source") == 0) {
                        if (!jc_str(&c, source, sizeof(source))) { ok = false; break; }
                    } else if (strcmp(k, "mood") == 0) {
                        if (!jc_str(&c, mood, sizeof(mood))) { ok = false; break; }
                    } else {
                        if (!jc_skip(&c, 1)) { ok = false; break; }
                    }
                    jc_ws(&c);
                    if (c.p >= c.end) { ok = false; break; }
                    if (*c.p == '}') { c.p++; break; }
                    if (*c.p != ',') { ok = false; break; }
                    c.p++;
                }
                if (ok) {
                    jc_ws(&c);
                    ok = (c.p == c.end);
                }
            }
        }
        free(body);
        if (!ok) {
            return net_http_send_json_err(req, "400 Bad Request", "invalid scrapbook pin json");
        }
    }

    if (strcmp(source, "screen") != 0 && strcmp(source, "camera") != 0) {
        return net_http_send_json_err(req, "400 Bad Request", "source must be 'screen' or 'camera'");
    }
    if (mood[0] == '\0') {
        face_app_stats_t st;
        face_app_get_stats(&st);
        snprintf(mood, sizeof(mood), "%s", st.showing[0] ? st.showing : st.mood);
    }

    uint8_t *jpeg = NULL;
    size_t jlen = 0;
    esp_err_t cap_err;
    if (strcmp(source, "camera") == 0) {
        int cw = 1288, ch = 728;
        cap_err = camera_take_jpeg(&jpeg, &jlen, &cw, &ch);
    } else {
        cap_err = display_screenshot_jpeg(&jpeg, &jlen);
    }
    if (cap_err != ESP_OK || jpeg == NULL || jlen == 0) {
        free(jpeg);
        const char *st = (cap_err == ESP_ERR_INVALID_STATE) ? "409 Conflict" : "500 Internal Server Error";
        return net_http_send_json_err(req, st, "capture failed");
    }

    char card_id[32] = { 0 };
    const esp_err_t perr = scrapbook_pin(title, note, mood, source, jpeg, jlen,
                                         card_id, sizeof(card_id));
    free(jpeg);
    if (perr != ESP_OK) {
        const char *st = (perr == ESP_ERR_INVALID_STATE) ? "409 Conflict" : "500 Internal Server Error";
        return net_http_send_json_err(req, st, esp_err_to_name(perr));
    }

    char esc_id[64], resp[256];
    face_proto_json_escape(esc_id, sizeof(esc_id), card_id);
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"id\":\"%s\",\"source\":\"%s\",\"count\":%d}\n",
             esc_id, source, scrapbook_count());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t scrapbook_show_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    int idx = 0;
    char card_id[48] = { 0 };

    if (req->content_len > 0) {
        size_t len = 0;
        uint8_t *body = net_http_recv_body_psram(req, 512, &len, 10000);
        if (body == NULL) {
            return net_http_send_json_err(req, "400 Bad Request", "invalid body");
        }
        jc_t c = { (const char *)body, (const char *)body + len };
        jc_ws(&c);
        bool ok = (c.p < c.end && *c.p == '{');
        if (ok) {
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
                jc_ws(&c);
                ok = (c.p == c.end);
            } else {
                for (;;) {
                    char k[20];
                    if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                    jc_ws(&c);
                    if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                    c.p++;
                    if (strcmp(k, "id") == 0) {
                        if (!jc_str(&c, card_id, sizeof(card_id))) { ok = false; break; }
                    } else if (strcmp(k, "index") == 0) {
                        int64_t n = 0;
                        if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                        idx = (int)n;
                    } else {
                        if (!jc_skip(&c, 1)) { ok = false; break; }
                    }
                    jc_ws(&c);
                    if (c.p >= c.end) { ok = false; break; }
                    if (*c.p == '}') { c.p++; break; }
                    if (*c.p != ',') { ok = false; break; }
                    c.p++;
                }
                if (ok) {
                    jc_ws(&c);
                    ok = (c.p == c.end);
                }
            }
        }
        free(body);
        if (!ok) {
            return net_http_send_json_err(req, "400 Bad Request", "invalid scrapbook show json");
        }
    }

    if (card_id[0] != '\0') {
        if (!scrapbook_id_is_valid(card_id)) {
            return net_http_send_json_err(req, "400 Bad Request", "invalid scrapbook id");
        }
        idx = scrapbook_find_index(card_id);
        if (idx < 0) {
            return net_http_send_json_err(req, "404 Not Found", "card not found");
        }
    }

    const esp_err_t err = face_app_scrapbook_show(idx);
    if (err == ESP_ERR_NOT_FOUND) {
        return net_http_send_json_err(req, "404 Not Found", "no card at index");
    }
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return scrapbook_get_handler(req);
}

static esp_err_t scrapbook_clear_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    net_http_drain_small_body(req);
    face_app_scrapbook_close();
    return scrapbook_get_handler(req);
}

static esp_err_t scrapbook_delete_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 512, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }
    bool del_all = false;
    bool has_id = false;
    char card_id[48] = { 0 };

    jc_t c = { (const char *)body, (const char *)body + len };
    jc_ws(&c);
    bool ok = (c.p < c.end && *c.p == '{');
    if (ok) {
        c.p++;
        jc_ws(&c);
        if (c.p < c.end && *c.p == '}') {
            c.p++;
            jc_ws(&c);
            ok = (c.p == c.end);
        } else {
            for (;;) {
                char k[20];
                if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                c.p++;
                if (strcmp(k, "all") == 0) {
                    if (!jc_bool(&c, &del_all)) { ok = false; break; }
                } else if (strcmp(k, "id") == 0) {
                    if (!jc_str(&c, card_id, sizeof(card_id))) { ok = false; break; }
                    has_id = true;
                } else {
                    if (!jc_skip(&c, 1)) { ok = false; break; }
                }
                jc_ws(&c);
                if (c.p >= c.end) { ok = false; break; }
                if (*c.p == '}') { c.p++; break; }
                if (*c.p != ',') { ok = false; break; }
                c.p++;
            }
            if (ok) {
                jc_ws(&c);
                ok = (c.p == c.end);
            }
        }
    }
    free(body);
    if (!ok) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid scrapbook delete json");
    }

    if (del_all && has_id) {
        return net_http_send_json_err(req, "400 Bad Request",
                                      "cannot specify both id and all=true");
    }

    if (del_all) {
        face_app_scrapbook_close();
        const esp_err_t err = scrapbook_clear_all();
        if (err != ESP_OK) {
            return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
        }
        return scrapbook_get_handler(req);
    }

    if (!has_id || card_id[0] == '\0' || !scrapbook_id_is_valid(card_id)) {
        return net_http_send_json_err(req, "400 Bad Request", "missing or invalid card id");
    }
    const esp_err_t err = scrapbook_delete(card_id);
    if (err == ESP_ERR_NOT_FOUND) {
        return net_http_send_json_err(req, "404 Not Found", "card not found");
    }
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    face_app_scrapbook_clamp_after_delete();
    return scrapbook_get_handler(req);
}

static esp_err_t scrapbook_img_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[160] = { 0 };
    char card_id[64] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "id", card_id, sizeof(card_id));
    }
    if (card_id[0] == '\0' || !scrapbook_id_is_valid(card_id)) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid card id");
    }
    uint8_t *jpg = NULL;
    size_t jlen = 0;
    const esp_err_t err = scrapbook_read_jpeg(card_id, &jpg, &jlen);
    if (err == ESP_ERR_NOT_FOUND) {
        return net_http_send_json_err(req, "404 Not Found", "card not found");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid card id");
    }
    if (err != ESP_OK || jpg == NULL) {
        free(jpg);
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_send(req, (const char *)jpg, (ssize_t)jlen);
    free(jpg);
    return sret;
}

/* =========================================================================
 * M28: Opt-In Hardware Expansion (/api/hw*)
 * ========================================================================= */

static esp_err_t hw_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *buf = psram_alloc(1536);
    if (buf == NULL) return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    const int n = hw_expand_status_json(buf, 1534);
    if (n <= 0) {
        free(buf);
        return net_http_send_json_err(req, "500 Internal Server Error", "hw status failed");
    }
    buf[n] = '\n';
    buf[n + 1] = '\0';
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, buf);
    free(buf);
    return err;
}

static bool parse_hw_subobj(jc_t *c, const char *section, hw_expand_config_t *cfg)
{
    jc_ws(c);
    if (c->p >= c->end || *c->p != '{') return false;
    c->p++;
    jc_ws(c);
    if (c->p < c->end && *c->p == '}') { c->p++; return true; }
    for (;;) {
        char k[24];
        if (!jc_str(c, k, sizeof(k))) return false;
        jc_ws(c);
        if (c->p >= c->end || *c->p != ':') return false;
        c->p++;
        if (strcmp(section, "servo") == 0) {
            if (strcmp(k, "enabled") == 0) { if (!jc_bool(c, &cfg->servo_enabled)) return false; }
            else if (strcmp(k, "pan_gpio") == 0) { int64_t n = -1; if (!jc_num(c, NULL, &n)) return false; cfg->servo_pan_gpio = (int)n; }
            else if (strcmp(k, "tilt_gpio") == 0) { int64_t n = -1; if (!jc_num(c, NULL, &n)) return false; cfg->servo_tilt_gpio = (int)n; }
            else if (strcmp(k, "track_eyes") == 0) { if (!jc_bool(c, &cfg->servo_track_eyes)) return false; }
            else { if (!jc_skip(c, 2)) return false; }
        } else if (strcmp(section, "aura") == 0) {
            if (strcmp(k, "enabled") == 0) { if (!jc_bool(c, &cfg->aura_enabled)) return false; }
            else if (strcmp(k, "gpio") == 0) { int64_t n = -1; if (!jc_num(c, NULL, &n)) return false; cfg->aura_gpio = (int)n; }
            else if (strcmp(k, "led_count") == 0) { int64_t n = 12; if (!jc_num(c, NULL, &n)) return false; cfg->aura_led_count = (int)n; }
            else { if (!jc_skip(c, 2)) return false; }
        } else if (strcmp(section, "env") == 0) {
            if (strcmp(k, "enabled") == 0) { if (!jc_bool(c, &cfg->env_enabled)) return false; }
            else if (strcmp(k, "sda_gpio") == 0 || strcmp(k, "i2c_sda") == 0 || strcmp(k, "i2c_sda_gpio") == 0) {
                int64_t n = -1; if (!jc_num(c, NULL, &n)) return false; cfg->i2c_sda_gpio = (int)n;
            } else if (strcmp(k, "scl_gpio") == 0 || strcmp(k, "i2c_scl") == 0 || strcmp(k, "i2c_scl_gpio") == 0) {
                int64_t n = -1; if (!jc_num(c, NULL, &n)) return false; cfg->i2c_scl_gpio = (int)n;
            } else { if (!jc_skip(c, 2)) return false; }
        } else {
            if (!jc_skip(c, 2)) return false;
        }
        jc_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == '}') { c->p++; return true; }
        if (*c->p != ',') return false;
        c->p++;
    }
}

static esp_err_t hw_config_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 2048, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }

    hw_expand_config_t cfg;
    hw_expand_get_config(&cfg);
    bool save_nvs = true;

    jc_t c = { (const char *)body, (const char *)body + len };
    jc_ws(&c);
    bool ok = (c.p < c.end && *c.p == '{');
    if (ok) {
        c.p++;
        jc_ws(&c);
        if (c.p < c.end && *c.p == '}') {
            c.p++;
            jc_ws(&c);
            ok = (c.p == c.end);
        } else {
            for (;;) {
                char k[28];
                if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                c.p++;
                if (strcmp(k, "servo_enabled") == 0) {
                    if (!jc_bool(&c, &cfg.servo_enabled)) { ok = false; break; }
                } else if (strcmp(k, "pan_gpio") == 0 || strcmp(k, "servo_pan_gpio") == 0) {
                    int64_t n = -1; if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                    cfg.servo_pan_gpio = (int)n;
                } else if (strcmp(k, "tilt_gpio") == 0 || strcmp(k, "servo_tilt_gpio") == 0) {
                    int64_t n = -1; if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                    cfg.servo_tilt_gpio = (int)n;
                } else if (strcmp(k, "track_eyes") == 0 || strcmp(k, "servo_track_eyes") == 0) {
                    if (!jc_bool(&c, &cfg.servo_track_eyes)) { ok = false; break; }
                } else if (strcmp(k, "aura_enabled") == 0) {
                    if (!jc_bool(&c, &cfg.aura_enabled)) { ok = false; break; }
                } else if (strcmp(k, "aura_gpio") == 0) {
                    int64_t n = -1; if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                    cfg.aura_gpio = (int)n;
                } else if (strcmp(k, "led_count") == 0 || strcmp(k, "aura_led_count") == 0) {
                    int64_t n = 12; if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                    cfg.aura_led_count = (int)n;
                } else if (strcmp(k, "env_enabled") == 0) {
                    if (!jc_bool(&c, &cfg.env_enabled)) { ok = false; break; }
                } else if (strcmp(k, "i2c_sda") == 0 || strcmp(k, "i2c_sda_gpio") == 0 ||
                           strcmp(k, "sda_gpio") == 0) {
                    int64_t n = -1; if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                    cfg.i2c_sda_gpio = (int)n;
                } else if (strcmp(k, "i2c_scl") == 0 || strcmp(k, "i2c_scl_gpio") == 0 ||
                           strcmp(k, "scl_gpio") == 0) {
                    int64_t n = -1; if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                    cfg.i2c_scl_gpio = (int)n;
                } else if (strcmp(k, "save_nvs") == 0 || strcmp(k, "persist") == 0) {
                    if (!jc_bool(&c, &save_nvs)) { ok = false; break; }
                } else if (strcmp(k, "servo") == 0 || strcmp(k, "aura") == 0 || strcmp(k, "env") == 0) {
                    if (!parse_hw_subobj(&c, k, &cfg)) { ok = false; break; }
                } else {
                    if (!jc_skip(&c, 1)) { ok = false; break; }
                }
                jc_ws(&c);
                if (c.p >= c.end) { ok = false; break; }
                if (*c.p == '}') { c.p++; break; }
                if (*c.p != ',') { ok = false; break; }
                c.p++;
            }
            if (ok) {
                jc_ws(&c);
                ok = (c.p == c.end);
            }
        }
    }
    free(body);
    if (!ok) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid hw config json");
    }

    const esp_err_t err = hw_expand_set_config(&cfg, save_nvs);
    if (err == ESP_ERR_INVALID_ARG) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid, duplicate, or reserved GPIO pin");
    }
    if (err == ESP_ERR_TIMEOUT) {
        return net_http_send_json_err(req, "503 Service Unavailable", "hw worker shutdown timeout");
    }
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return hw_get_handler(req);
}

static esp_err_t hw_servo_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 512, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }

    hw_expand_state_t st;
    hw_expand_get_state(&st);
    float pan = st.pan_deg;
    float tilt = st.tilt_deg;
    bool track_eyes = st.cfg.servo_track_eyes;
    bool has_pose = false;
    char gesture[24] = { 0 };

    jc_t c = { (const char *)body, (const char *)body + len };
    jc_ws(&c);
    bool ok = (c.p < c.end && *c.p == '{');
    if (ok) {
        c.p++;
        jc_ws(&c);
        if (c.p < c.end && *c.p == '}') {
            c.p++;
            jc_ws(&c);
            ok = (c.p == c.end);
        } else {
            for (;;) {
                char k[24];
                if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                c.p++;
                if (strcmp(k, "pan_deg") == 0 || strcmp(k, "pan") == 0) {
                    double d = 0.0; if (!jc_num(&c, &d, NULL)) { ok = false; break; }
                    pan = (float)d; has_pose = true;
                } else if (strcmp(k, "tilt_deg") == 0 || strcmp(k, "tilt") == 0) {
                    double d = 0.0; if (!jc_num(&c, &d, NULL)) { ok = false; break; }
                    tilt = (float)d; has_pose = true;
                } else if (strcmp(k, "track_eyes") == 0) {
                    if (!jc_bool(&c, &track_eyes)) { ok = false; break; }
                    has_pose = true;
                } else if (strcmp(k, "gesture") == 0) {
                    if (!jc_str(&c, gesture, sizeof(gesture))) { ok = false; break; }
                } else {
                    if (!jc_skip(&c, 1)) { ok = false; break; }
                }
                jc_ws(&c);
                if (c.p >= c.end) { ok = false; break; }
                if (*c.p == '}') { c.p++; break; }
                if (*c.p != ',') { ok = false; break; }
                c.p++;
            }
            if (ok) {
                jc_ws(&c);
                ok = (c.p == c.end);
            }
        }
    }
    free(body);
    if (!ok || (!has_pose && gesture[0] == '\0')) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid servo json");
    }

    esp_err_t err = ESP_OK;
    if (has_pose) {
        err = hw_expand_servo_set(pan, tilt, track_eyes);
    }
    if (err == ESP_OK && gesture[0] != '\0') {
        err = hw_expand_servo_gesture(gesture);
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return net_http_send_json_err(req, "409 Conflict", "servo expansion disabled");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid servo gesture or parameter");
    }
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return hw_get_handler(req);
}

static esp_err_t hw_aura_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = net_http_recv_body_psram(req, 512, &len, 10000);
    if (body == NULL) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid body");
    }

    hw_expand_state_t st;
    hw_expand_get_state(&st);
    char mode[16] = { 0 };
    char color[16] = { 0 };
    int brightness = -1;
    bool mood_sync = st.aura_mood_sync;

    jc_t c = { (const char *)body, (const char *)body + len };
    jc_ws(&c);
    bool ok = (c.p < c.end && *c.p == '{');
    if (ok) {
        c.p++;
        jc_ws(&c);
        if (c.p < c.end && *c.p == '}') {
            c.p++;
            jc_ws(&c);
            ok = (c.p == c.end);
        } else {
            for (;;) {
                char k[20];
                if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                c.p++;
                if (strcmp(k, "mode") == 0) {
                    if (!jc_str(&c, mode, sizeof(mode))) { ok = false; break; }
                } else if (strcmp(k, "color") == 0) {
                    if (!jc_str(&c, color, sizeof(color))) { ok = false; break; }
                } else if (strcmp(k, "brightness") == 0) {
                    int64_t n = 0; if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                    if (n < 0) n = 0;
                    if (n > 255) n = 255;
                    brightness = (int)n;
                } else if (strcmp(k, "mood_sync") == 0) {
                    if (!jc_bool(&c, &mood_sync)) { ok = false; break; }
                } else {
                    if (!jc_skip(&c, 1)) { ok = false; break; }
                }
                jc_ws(&c);
                if (c.p >= c.end) { ok = false; break; }
                if (*c.p == '}') { c.p++; break; }
                if (*c.p != ',') { ok = false; break; }
                c.p++;
            }
            if (ok) {
                jc_ws(&c);
                ok = (c.p == c.end);
            }
        }
    }
    free(body);
    if (!ok) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid aura json");
    }

    const esp_err_t err = hw_expand_aura_set(mode[0] ? mode : NULL,
                                             color[0] ? color : NULL,
                                             brightness, mood_sync);
    if (err == ESP_ERR_INVALID_STATE) {
        return net_http_send_json_err(req, "409 Conflict", "aura expansion disabled");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return net_http_send_json_err(req, "400 Bad Request", "invalid aura mode or color");
    }
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return hw_get_handler(req);
}

static esp_err_t hw_env_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char ej[384];
    if (hw_expand_env_json(ej, sizeof(ej)) <= 0) {
        snprintf(ej, sizeof(ej), "{\"enabled\":false,\"detected\":false}");
    }
    return send_ok_wrapped(req, ej, 448);
}

/* =========================================================================
 * M29: RuView Wi-Fi CSI Human Sensing & C6 SDIO OTA
 * ========================================================================= */

static esp_err_t ruview_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *rj = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rj == NULL) rj = malloc(4096);
    if (rj == NULL) return net_http_send_json_err(req, "500 Internal Server Error", "out of memory");
    if (face_app_ruview_status_json(rj, 4096) <= 0) {
        snprintf(rj, 4096, "{\"active\":false,\"sensing\":false,\"nodes\":[]}");
    }
    char cj[512];
    if (ruview_bridge_c6_status_json(cj, sizeof(cj)) != ESP_OK) {
        snprintf(cj, sizeof(cj), "{\"c6_csi_ready\":false}");
    }
    char *out = heap_caps_malloc(5120, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (out == NULL) out = malloc(5120);
    if (out == NULL) {
        free(rj);
        return net_http_send_json_err(req, "500 Internal Server Error", "out of memory");
    }
    snprintf(out, 5120, "{\"ok\":true,\"ruview\":%s,\"bridge\":%s}", rj, cj);
    free(rj);
    httpd_resp_set_type(req, "application/json");
    const esp_err_t err = httpd_resp_sendstr(req, out);
    free(out);
    return err;
}

static esp_err_t ruview_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t blen = 0;
    uint8_t *body = net_http_recv_body_psram(req, 4096, &blen, esp_timer_get_time() / 1000LL + 5000LL);
    bool has_active = false, active = false;
    bool has_sensing = false, sensing = false;
    bool has_c6 = false, c6 = true;
    bool has_udp = false, udp = true;
    uint8_t hz = 0;
    bool has_promisc = false, promisc = false;
    bool has_react = false, react = false;
    bool has_view_3d = false, view_3d = true;
    bool recalibrate = false;
    bool ok = true;

    if (body != NULL && blen > 0) {
        jc_t c = { (const char *)body, (const char *)body + blen };
        jc_ws(&c);
        if (c.p < c.end && *c.p == '{') {
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
            } else {
                for (;;) {
                    char k[32];
                    if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                    jc_ws(&c);
                    if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                    c.p++;
                    jc_ws(&c);
                    if (strcmp(k, "active") == 0) {
                        if (!jc_bool(&c, &active)) { ok = false; break; }
                        has_active = true;
                    } else if (strcmp(k, "sensing") == 0) {
                        if (!jc_bool(&c, &sensing)) { ok = false; break; }
                        has_sensing = true;
                    } else if (strcmp(k, "c6_csi") == 0 || strcmp(k, "c6") == 0) {
                        if (!jc_bool(&c, &c6)) { ok = false; break; }
                        has_c6 = true;
                    } else if (strcmp(k, "udp") == 0) {
                        if (!jc_bool(&c, &udp)) { ok = false; break; }
                        has_udp = true;
                    } else if (strcmp(k, "hz") == 0) {
                        int64_t n = 0;
                        if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                        if (n < 5) n = 5;
                        if (n > 25) n = 25;
                        hz = (uint8_t)n;
                    } else if (strcmp(k, "promiscuous") == 0 || strcmp(k, "promisc") == 0) {
                        if (!jc_bool(&c, &promisc)) { ok = false; break; }
                        has_promisc = true;
                    } else if (strcmp(k, "react_face") == 0 || strcmp(k, "react") == 0) {
                        if (!jc_bool(&c, &react)) { ok = false; break; }
                        has_react = true;
                    } else if (strcmp(k, "view_3d") == 0) {
                        if (!jc_bool(&c, &view_3d)) { ok = false; break; }
                        has_view_3d = true;
                    } else if (strcmp(k, "view") == 0) {
                        char vs[16];
                        if (!jc_str(&c, vs, sizeof(vs))) { ok = false; break; }
                        if (strcmp(vs, "3d") == 0 || strcmp(vs, "3D") == 0) {
                            view_3d = true; has_view_3d = true;
                        } else if (strcmp(vs, "2d") == 0 || strcmp(vs, "2D") == 0) {
                            view_3d = false; has_view_3d = true;
                        } else {
                            ok = false; break;
                        }
                    } else if (strcmp(k, "recalibrate") == 0) {
                        if (!jc_bool(&c, &recalibrate)) { ok = false; break; }
                    } else {
                        if (!jc_skip(&c, 1)) { ok = false; break; }
                    }
                    jc_ws(&c);
                    if (c.p >= c.end) { ok = false; break; }
                    if (*c.p == '}') { c.p++; break; }
                    if (*c.p != ',') { ok = false; break; }
                    c.p++;
                }
            }
            if (ok) { jc_ws(&c); ok = (c.p == c.end); }
        } else {
            ok = false;
        }
    }
    free(body);
    if (!ok) return net_http_send_json_err(req, "400 Bad Request", "invalid ruview json");

    const esp_err_t err = face_app_ruview_set(has_active, active, has_sensing, sensing,
                                              has_c6, c6, has_udp, udp, hz,
                                              has_promisc, promisc, has_react, react,
                                              has_view_3d, view_3d, recalibrate);
    if (err != ESP_OK) return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    return ruview_get_handler(req);
}

static esp_err_t ruview_clear_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    bool stop_sensing = true;
    size_t blen = 0;
    uint8_t *body = net_http_recv_body_psram(req, 512, &blen, esp_timer_get_time() / 1000LL + 3000LL);
    if (body != NULL && blen > 0) {
        jc_t c = { (const char *)body, (const char *)body + blen };
        jc_ws(&c);
        if (c.p < c.end && *c.p == '{') {
            c.p++;
            jc_ws(&c);
            while (c.p < c.end && *c.p != '}') {
                char k[32];
                if (!jc_str(&c, k, sizeof(k))) break;
                jc_ws(&c);
                if (c.p >= c.end || *c.p != ':') break;
                c.p++;
                jc_ws(&c);
                if (strcmp(k, "stop_sensing") == 0) {
                    (void)jc_bool(&c, &stop_sensing);
                } else {
                    if (!jc_skip(&c, 1)) break;
                }
                jc_ws(&c);
                if (c.p < c.end && *c.p == ',') { c.p++; jc_ws(&c); }
            }
        }
    }
    free(body);
    face_app_ruview_clear(stop_sensing);
    return ruview_get_handler(req);
}

static esp_err_t c6_ota_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char cj[512];
    if (ruview_bridge_c6_status_json(cj, sizeof(cj)) != ESP_OK) {
        snprintf(cj, sizeof(cj), "{\"c6_csi_ready\":false}");
    }
    return send_ok_wrapped(req, cj, 576);
}

static esp_err_t c6_ota_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t flen = 0;
    uint8_t *fw = net_http_recv_body_psram(req, 1966080u, &flen,
                                           esp_timer_get_time() / 1000LL + 120000LL);
    if (fw == NULL || flen < 65536u) {
        free(fw);
        return net_http_send_json_err(req, "400 Bad Request", "invalid or missing C6 firmware body");
    }
    char err_msg[192] = { 0 };
    const esp_err_t err = ruview_c6_ota_upload_psram(fw, flen, err_msg, sizeof(err_msg));
    free(fw);
    if (err != ESP_OK) {
        return net_http_send_json_err(req, "500 Internal Server Error",
                                      err_msg[0] ? err_msg : esp_err_to_name(err));
    }
    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"bytes\":%u,\"rebooting\":true}", (unsigned)flen);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

/* =========================================================================
 * Kagamian OS app launcher (/api/launcher, /api/launcher/apps)
 * ========================================================================= */

enum { LAUNCHER_JSON_CAP = 8192 };

static esp_err_t launcher_send_status(httpd_req_t *req)
{
    char *lj = psram_alloc(LAUNCHER_JSON_CAP);
    if (lj == NULL) return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    if (face_app_launcher_status_json(lj, LAUNCHER_JSON_CAP) <= 0) {
        snprintf(lj, LAUNCHER_JSON_CAP, "{\"open\":false,\"page\":0,\"count\":0,\"apps\":[]}");
    }
    char *out = psram_alloc(LAUNCHER_JSON_CAP + 32);
    if (out == NULL) {
        free(lj);
        return net_http_send_json_err(req, "500 Internal Server Error", "oom");
    }
    snprintf(out, LAUNCHER_JSON_CAP + 32, "{\"ok\":true,\"launcher\":%s}", lj);
    free(lj);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, out);
    free(out);
    return err;
}

static esp_err_t launcher_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    return launcher_send_status(req);
}

static bool parse_launcher_color(jc_t *c, uint32_t *rgb_out)
{
    jc_ws(c);
    if (c->p >= c->end) return false;
    if (*c->p == '"') {
        char buf[24];
        if (!jc_str(c, buf, sizeof(buf))) return false;
        uint32_t rgb = 0;
        if (!parse_rgb24_str(buf, &rgb)) return false;
        if (rgb_out) *rgb_out = rgb;
        return true;
    }
    int64_t n = 0;
    if (!jc_num(c, NULL, &n) || n < 0) return false;
    if (rgb_out) *rgb_out = (uint32_t)n & 0xFFFFFFu;
    return true;
}

static esp_err_t launcher_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t blen = 0;
    uint8_t *body = net_http_recv_body_psram(req, 2048, &blen, esp_timer_get_time() / 1000LL + 5000LL);
    bool has_open = false, open = false;
    bool has_page = false;
    int page = 0;
    bool has_status = false;
    char status[48] = { 0 };
    bool has_launch = false;
    char launch_id[24] = { 0 };
    bool ok = true;

    if (body != NULL && blen > 0) {
        jc_t c = { (const char *)body, (const char *)body + blen };
        jc_ws(&c);
        if (c.p < c.end && *c.p == '{') {
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
            } else {
                for (;;) {
                    char k[24];
                    if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                    jc_ws(&c);
                    if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                    c.p++;
                    jc_ws(&c);
                    if (strcmp(k, "open") == 0) {
                        if (!jc_bool(&c, &open)) { ok = false; break; }
                        has_open = true;
                    } else if (strcmp(k, "page") == 0) {
                        int64_t n = 0;
                        if (!jc_num(&c, NULL, &n)) { ok = false; break; }
                        page = (int)n;
                        has_page = true;
                    } else if (strcmp(k, "status") == 0) {
                        if (!jc_str(&c, status, sizeof(status))) { ok = false; break; }
                        has_status = true;
                    } else if (strcmp(k, "launch") == 0) {
                        if (!jc_str(&c, launch_id, sizeof(launch_id))) { ok = false; break; }
                        has_launch = true;
                    } else {
                        if (!jc_skip(&c, 1)) { ok = false; break; }
                    }
                    jc_ws(&c);
                    if (c.p >= c.end) { ok = false; break; }
                    if (*c.p == '}') { c.p++; break; }
                    if (*c.p != ',') { ok = false; break; }
                    c.p++;
                }
            }
            if (ok) { jc_ws(&c); ok = (c.p == c.end); }
        } else {
            ok = false;
        }
    }
    free(body);
    if (!ok) return net_http_send_json_err(req, "400 Bad Request", "invalid launcher json");

    if (has_open) {
        const esp_err_t err = face_app_launcher_open(open);
        if (err != ESP_OK) return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    if (has_page) {
        const esp_err_t err = face_app_launcher_set_page(page);
        if (err != ESP_OK) return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    if (has_status) {
        const esp_err_t err = face_app_launcher_set_status(status);
        if (err != ESP_OK) return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    if (has_launch) {
        const esp_err_t err = face_app_launcher_launch(launch_id);
        if (err == ESP_ERR_NOT_FOUND) return net_http_send_json_err(req, "400 Bad Request", "unknown app id");
        if (err != ESP_OK) return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return launcher_send_status(req);
}

static esp_err_t launcher_apps_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t blen = 0;
    uint8_t *body = net_http_recv_body_psram(req, 2048, &blen, esp_timer_get_time() / 1000LL + 5000LL);
    bool heartbeat = false;
    bool has_heartbeat = false;
    char host_name[24] = { 0 };
    bool has_host_name = false;
    char id[24] = { 0 };
    bool has_id = false;
    bool remove = false;
    bool has_remove = false;
    char label[16] = { 0 };
    bool has_label = false;
    char badge[16] = { 0 };
    bool has_badge = false;
    char kind[12] = { 0 };
    bool has_kind = false;
    char icon[16] = { 0 };
    bool has_icon = false;
    uint32_t color_rgb = 0;
    bool has_running = false;
    bool running = false;
    bool ok = (body != NULL && blen > 0);

    if (ok) {
        jc_t c = { (const char *)body, (const char *)body + blen };
        jc_ws(&c);
        if (c.p < c.end && *c.p == '{') {
            c.p++;
            jc_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
            } else {
                for (;;) {
                    char k[24];
                    if (!jc_str(&c, k, sizeof(k))) { ok = false; break; }
                    jc_ws(&c);
                    if (c.p >= c.end || *c.p != ':') { ok = false; break; }
                    c.p++;
                    jc_ws(&c);
                    if (strcmp(k, "heartbeat") == 0) {
                        if (!jc_bool(&c, &heartbeat)) { ok = false; break; }
                        has_heartbeat = true;
                    } else if (strcmp(k, "host_name") == 0) {
                        if (!jc_str(&c, host_name, sizeof(host_name))) { ok = false; break; }
                        has_host_name = true;
                    } else if (strcmp(k, "id") == 0) {
                        if (!jc_str(&c, id, sizeof(id))) { ok = false; break; }
                        has_id = (id[0] != '\0');
                    } else if (strcmp(k, "remove") == 0) {
                        if (!jc_bool(&c, &remove)) { ok = false; break; }
                        has_remove = true;
                    } else if (strcmp(k, "label") == 0) {
                        if (!jc_str(&c, label, sizeof(label))) { ok = false; break; }
                        has_label = true;
                    } else if (strcmp(k, "badge") == 0) {
                        if (!jc_str(&c, badge, sizeof(badge))) { ok = false; break; }
                        has_badge = true;
                    } else if (strcmp(k, "kind") == 0) {
                        if (!jc_str(&c, kind, sizeof(kind))) { ok = false; break; }
                        has_kind = true;
                    } else if (strcmp(k, "icon") == 0) {
                        if (!jc_str(&c, icon, sizeof(icon))) { ok = false; break; }
                        has_icon = true;
                    } else if (strcmp(k, "color") == 0) {
                        if (!parse_launcher_color(&c, &color_rgb)) { ok = false; break; }
                    } else if (strcmp(k, "running") == 0) {
                        if (!jc_bool(&c, &running)) { ok = false; break; }
                        has_running = true;
                    } else {
                        if (!jc_skip(&c, 1)) { ok = false; break; }
                    }
                    jc_ws(&c);
                    if (c.p >= c.end) { ok = false; break; }
                    if (*c.p == '}') { c.p++; break; }
                    if (*c.p != ',') { ok = false; break; }
                    c.p++;
                }
            }
            if (ok) { jc_ws(&c); ok = (c.p == c.end); }
        } else {
            ok = false;
        }
    }
    free(body);
    if (!ok) return net_http_send_json_err(req, "400 Bad Request", "invalid launcher apps json");

    if (has_heartbeat && heartbeat) {
        const esp_err_t err = face_app_launcher_heartbeat(has_host_name ? host_name : NULL);
        if (err != ESP_OK) return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
        if (!has_id) return launcher_send_status(req);
    }

    if (!has_id) return net_http_send_json_err(req, "400 Bad Request", "missing required id");

    if (has_remove && remove) {
        const esp_err_t err = face_app_launcher_remove_app(id);
        if (err == ESP_ERR_NOT_FOUND) return net_http_send_json_err(req, "400 Bad Request", "unknown app id");
        if (err != ESP_OK) return net_http_send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
        return launcher_send_status(req);
    }

    const esp_err_t err = face_app_launcher_upsert_app(id,
                                                       has_label ? label : NULL,
                                                       has_badge ? badge : NULL,
                                                       has_kind ? kind : "host",
                                                       has_icon ? icon : "sparkle",
                                                       color_rgb, has_running, running);
    if (err != ESP_OK) return net_http_send_json_err(req, "400 Bad Request", "launcher upsert failed");
    return launcher_send_status(req);
}

/* =========================================================================
 * Route registration (M23–M29 + OS launcher routes)
 * ========================================================================= */

esp_err_t net_m23_register_routes(httpd_handle_t hd)
{
    if (hd == NULL) return ESP_ERR_INVALID_ARG;

    static const httpd_uri_t uris[] = {
        { .uri = "/api/mind",             .method = HTTP_GET,  .handler = mind_get_handler },
        { .uri = "/api/mind",             .method = HTTP_POST, .handler = mind_post_handler },
        { .uri = "/api/mind/clear",       .method = HTTP_POST, .handler = mind_clear_handler },

        { .uri = "/api/canvas",           .method = HTTP_GET,  .handler = canvas_get_handler },
        { .uri = "/api/canvas",           .method = HTTP_POST, .handler = canvas_post_handler },
        { .uri = "/api/canvas/clear",     .method = HTTP_POST, .handler = canvas_clear_handler },
        { .uri = "/api/canvas/export",    .method = HTTP_GET,  .handler = canvas_export_handler },
        { .uri = "/api/desk/look",        .method = HTTP_POST, .handler = desk_look_handler },

        { .uri = "/api/synth",            .method = HTTP_GET,  .handler = synth_get_handler },
        { .uri = "/api/synth",            .method = HTTP_POST, .handler = synth_post_handler },
        { .uri = "/api/synth/stop",       .method = HTTP_POST, .handler = synth_stop_handler },

        { .uri = "/api/sense",            .method = HTTP_GET,  .handler = sense_get_handler },
        { .uri = "/api/sense",            .method = HTTP_POST, .handler = sense_post_handler },

        { .uri = "/api/world",            .method = HTTP_GET,  .handler = world_get_handler },
        { .uri = "/api/world",            .method = HTTP_POST, .handler = world_post_handler },

        { .uri = "/api/scrapbook",        .method = HTTP_GET,  .handler = scrapbook_get_handler },
        { .uri = "/api/scrapbook/pin",    .method = HTTP_POST, .handler = scrapbook_pin_handler },
        { .uri = "/api/scrapbook/show",   .method = HTTP_POST, .handler = scrapbook_show_handler },
        { .uri = "/api/scrapbook/clear",  .method = HTTP_POST, .handler = scrapbook_clear_handler },
        { .uri = "/api/scrapbook/delete", .method = HTTP_POST, .handler = scrapbook_delete_handler },
        { .uri = "/api/scrapbook/img",    .method = HTTP_GET,  .handler = scrapbook_img_handler },

        { .uri = "/api/hw",               .method = HTTP_GET,  .handler = hw_get_handler },
        { .uri = "/api/hw/config",        .method = HTTP_POST, .handler = hw_config_post_handler },
        { .uri = "/api/hw/servo",         .method = HTTP_POST, .handler = hw_servo_post_handler },
        { .uri = "/api/hw/aura",          .method = HTTP_POST, .handler = hw_aura_post_handler },
        { .uri = "/api/hw/env",           .method = HTTP_GET,  .handler = hw_env_get_handler },

        { .uri = "/api/ruview",           .method = HTTP_GET,  .handler = ruview_get_handler },
        { .uri = "/api/ruview",           .method = HTTP_POST, .handler = ruview_post_handler },
        { .uri = "/api/ruview/clear",     .method = HTTP_POST, .handler = ruview_clear_handler },
        { .uri = "/api/ota/c6",           .method = HTTP_GET,  .handler = c6_ota_get_handler },
        { .uri = "/api/ota/c6",           .method = HTTP_POST, .handler = c6_ota_post_handler },

        { .uri = "/api/launcher",         .method = HTTP_GET,  .handler = launcher_get_handler },
        { .uri = "/api/launcher",         .method = HTTP_POST, .handler = launcher_post_handler },
        { .uri = "/api/launcher/apps",    .method = HTTP_POST, .handler = launcher_apps_post_handler },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        const esp_err_t err = httpd_register_uri_handler(hd, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register URI %s failed: %s", uris[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "registered %u M23–M29 HTTP routes", (unsigned)(sizeof(uris) / sizeof(uris[0])));
    return ESP_OK;
}
