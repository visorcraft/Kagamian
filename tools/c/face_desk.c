/*
 * face_desk.c — Pure-C11 Desk Vision Annotation (--look), Co-Sketch (--sketch),
 * and Passive Desk Watchdog (--watch) for Kagamian.
 *
 * Parity replacement for tools/face_desk.py on top of tools/c/kag_*.{h,c}.
 *
 * Features & safety guarantees:
 *   - R2-M28-M7 / R2-M28-M6 / M28-M2: strict 0700 private dir (kag_private_dir)
 *     and 0600 O_NOFOLLOW atomic writes (kag_write_file_private) for all captures.
 *   - Built-in libjpeg (kag_jpeg_decode_rgb24) region/color/luma heuristic
 *     analyzer + user-stroke bounding-box analysis when no --vision-url is set.
 *   - OpenAI-compatible Vision API client via libcurl (kag_curl_post_json) +
 *     Base64 JPEG data URL (kag_b64_encode).
 *   - Safe fork/execvp --handler execution (zero system()/popen(), zero shell).
 *   - Lightweight frame-diff watchdog using kag_jpeg_diff_score with cooldown
 *     and clean SIGINT/SIGTERM teardown.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_client.h"
#include "kag_fs.h"
#include "kag_json.h"
#include "kag_media.h"
#include "kag_net.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DESK_SCREEN_W 1024
#define DESK_SCREEN_H 600
#define DESK_DEFAULT_VISION_URL   "https://api.openai.com/v1/chat/completions"
#define DESK_DEFAULT_VISION_MODEL "gpt-4o-mini"

typedef enum {
    DESK_MODE_NONE = 0,
    DESK_MODE_LOOK,
    DESK_MODE_SKETCH,
    DESK_MODE_WATCH
} desk_mode_t;

typedef struct {
    char        host[256];
    uint16_t    tcp_port;
    uint16_t    http_port;
    double      timeout_s;
    char        token[256];

    desk_mode_t mode;
    char        title[128];
    char        prompt[1024];
    bool        no_wait;
    double      wait_timeout_s;
    int         rounds;
    char        save_dir[512];

    char        vision_url[512];
    char        vision_model[128];
    char        vision_api_key[256];
    char        handler[1024];
    double      handler_timeout_s;

    double      interval_s;
    char        goal[512];
    double      threshold;
    int         max_polls;
    double      cooldown_s;
    char        alert_mood[32];
    char        alert_motif[32];
    bool        no_synth;
    int         say_ms;

    bool        dry_run;
    bool        json_out;
} desk_opts_t;

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_interruptible(double secs) {
    double end_t = mono_sec() + secs;
    while (!g_stop) {
        double rem = end_t - mono_sec();
        if (rem <= 0.0) break;
        double step = rem < 0.05 ? rem : 0.05;
        struct timespec ts;
        ts.tv_sec = (time_t)step;
        ts.tv_nsec = (long)((step - (double)ts.tv_sec) * 1e9);
        if (ts.tv_nsec < 0) ts.tv_nsec = 0;
        nanosleep(&ts, NULL);
    }
}

static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static const char *first_nonempty(const char *a, const char *b, const char *c) {
    if (a && a[0]) return a;
    if (b && b[0]) return b;
    if (c && c[0]) return c;
    return "";
}

static bool str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static void to_lower_trimmed(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src) return;
    while (*src && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) len--;
    if (len >= cap) len = cap - 1;
    for (size_t i = 0; i < len; i++) out[i] = (char)tolower((unsigned char)src[i]);
    out[len] = '\0';
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ============================================================================
 * Color, Callout, Stroke & Structured Vision JSON Response Parser
 * ============================================================================ */

static void normalize_color(const kag_json_t *v, char out[16], int64_t *int_out, bool *is_int) {
    *is_int = false;
    *int_out = 0;
    snprintf(out, 16, "#38bdf8");
    if (!v || kag_json_is_null(v)) return;
    if (kag_json_is_int(v)) {
        *is_int = true;
        *int_out = kag_json_as_int(v, 0);
        return;
    }
    if (!kag_json_is_string(v)) return;

    char s[32];
    to_lower_trimmed(kag_json_as_str(v, ""), s, sizeof(s));
    static const struct { const char *name; const char *hex; } named[] = {
        {"cyan", "#38bdf8"}, {"sky", "#38bdf8"}, {"blue", "#60a5fa"},
        {"amber", "#f59e0b"}, {"yellow", "#facc15"}, {"orange", "#fb923c"},
        {"rose", "#f43f5e"}, {"red", "#ef4444"}, {"pink", "#ec4899"},
        {"emerald", "#10b981"}, {"green", "#22c55e"}, {"mint", "#34d399"},
        {"violet", "#a78bfa"}, {"purple", "#a855f7"}, {"white", "#ffffff"},
        {NULL, NULL}
    };
    for (int i = 0; named[i].name; i++) {
        if (strcmp(s, named[i].name) == 0) {
            snprintf(out, 16, "%s", named[i].hex);
            return;
        }
    }
    if (s[0] == '#' && strlen(s) == 7) {
        bool ok = true;
        for (int i = 1; i < 7; i++) if (!isxdigit((unsigned char)s[i])) ok = false;
        if (ok) { memcpy(out, s, 8); return; }
    }
    if (s[0] == '#' && strlen(s) == 4) {
        bool ok = true;
        for (int i = 1; i < 4; i++) if (!isxdigit((unsigned char)s[i])) ok = false;
        if (ok) {
            snprintf(out, 16, "#%c%c%c%c%c%c", s[1], s[1], s[2], s[2], s[3], s[3]);
            return;
        }
    }
}

static const char *normalize_callout_kind(const char *raw) {
    char k[32];
    to_lower_trimmed(raw ? raw : "", k, sizeof(k));
    if (strcmp(k, "arrow") == 0 || strcmp(k, "pointer") == 0 || strcmp(k, "line") == 0) return "arrow";
    if (strcmp(k, "box") == 0 || strcmp(k, "rect") == 0 ||
        strcmp(k, "rectangle") == 0 || strcmp(k, "bbox") == 0) return "box";
    if (strcmp(k, "circle") == 0 || strcmp(k, "ring") == 0 || strcmp(k, "ellipse") == 0) return "circle";
    if (strcmp(k, "pin") == 0 || strcmp(k, "point") == 0 ||
        strcmp(k, "dot") == 0 || strcmp(k, "marker") == 0) return "pin";
    return "arrow";
}

static bool valid_synth_motif(const char *m) {
    static const char *motifs[] = {
        "curious", "eureka", "success", "fail", "thinking",
        "greeting", "warning", "celebrate", "listening", "sleepy", NULL
    };
    for (int i = 0; motifs[i]; i++) {
        if (strcmp(m, motifs[i]) == 0) return true;
    }
    return false;
}

static bool is_normalized_callout(const kag_json_t *entry) {
    if (kag_json_get_bool(entry, "normalized", false)) return true;
    static const char *keys[] = {"x", "y", "tx", "ty", "w", "h"};
    int count = 0;
    bool has_frac = false;
    for (int i = 0; i < 6; i++) {
        kag_json_t *v = kag_json_get(entry, keys[i]);
        if (!v || kag_json_is_null(v)) continue;
        if (!kag_json_is_number(v)) return false;
        double d = kag_json_as_num(v, -1.0);
        if (d < 0.0 || d > 1.0) return false;
        if (d > 0.0 && d < 1.0) has_frac = true;
        count++;
    }
    return count > 0 && has_frac;
}

static bool is_normalized_points(const kag_json_t *pts) {
    size_t n = kag_json_len(pts);
    int count = 0;
    bool has_frac = false;
    for (size_t i = 0; i < n; i++) {
        kag_json_t *pt = kag_json_arr_get(pts, i);
        double x = -1.0, y = -1.0;
        if (kag_json_is_array(pt) && kag_json_len(pt) >= 2) {
            x = kag_json_as_num(kag_json_arr_get(pt, 0), -1.0);
            y = kag_json_as_num(kag_json_arr_get(pt, 1), -1.0);
        } else if (kag_json_is_object(pt) && kag_json_has(pt, "x") && kag_json_has(pt, "y")) {
            x = kag_json_get_num(pt, "x", -1.0);
            y = kag_json_get_num(pt, "y", -1.0);
        } else {
            continue;
        }
        if (x < 0.0 || x > 1.0 || y < 0.0 || y > 1.0) return false;
        if ((x > 0.0 && x < 1.0) || (y > 0.0 && y < 1.0)) has_frac = true;
        count++;
    }
    return count > 0 && has_frac;
}

static int scale_coord(double val, int max_dim, bool norm) {
    if (norm) val *= (double)max_dim;
    if (val < 0.0) val = 0.0;
    if (val > (double)(max_dim - 1)) val = (double)(max_dim - 1);
    return (int)llround(val);
}

/* Extract first balanced JSON object from raw text or fenced markdown blocks. */
static kag_json_t *extract_json_object(const char *text) {
    if (!text) return NULL;
    while (*text && isspace((unsigned char)*text)) text++;
    if (!*text) return NULL;

    /* 1. Direct parse */
    kag_json_t *direct = kag_json_parse_str(text, NULL);
    if (direct) {
        if (kag_json_is_object(direct)) return direct;
        kag_json_free(direct);
    }

    /* 2. Markdown code fences ```...``` */
    const char *p = text;
    while ((p = strstr(p, "```")) != NULL) {
        p += 3;
        const char *end = strstr(p, "```");
        if (!end) break;
        const char *blk = p;
        while (blk < end && isspace((unsigned char)*blk)) blk++;
        if (end - blk >= 4 &&
            tolower((unsigned char)blk[0]) == 'j' &&
            tolower((unsigned char)blk[1]) == 's' &&
            tolower((unsigned char)blk[2]) == 'o' &&
            tolower((unsigned char)blk[3]) == 'n') {
            blk += 4;
            while (blk < end && isspace((unsigned char)*blk)) blk++;
        }
        kag_json_t *obj = kag_json_parse(blk, (size_t)(end - blk), NULL);
        if (obj) {
            if (kag_json_is_object(obj)) return obj;
            kag_json_free(obj);
        }
        p = end + 3;
    }

    /* 3. Balanced brace scan respecting JSON quoted strings */
    const char *start = strchr(text, '{');
    while (start) {
        int depth = 0;
        bool in_str = false;
        bool esc = false;
        for (const char *q = start; *q; q++) {
            char ch = *q;
            if (in_str) {
                if (esc) esc = false;
                else if (ch == '\\') esc = true;
                else if (ch == '"') in_str = false;
                continue;
            }
            if (ch == '"') {
                in_str = true;
            } else if (ch == '{') {
                depth++;
            } else if (ch == '}') {
                depth--;
                if (depth == 0) {
                    kag_json_t *obj = kag_json_parse(start, (size_t)(q - start + 1), NULL);
                    if (obj) {
                        if (kag_json_is_object(obj)) return obj;
                        kag_json_free(obj);
                    }
                    break;
                }
            }
        }
        start = strchr(start + 1, '{');
    }
    return NULL;
}

static kag_json_t *parse_vision_obj(const kag_json_t *obj) {
    kag_json_t *out = kag_json_object();

    const char *raw_cap = kag_json_get_str(obj, "caption", NULL);
    if (!raw_cap || !raw_cap[0]) raw_cap = kag_json_get_str(obj, "summary", NULL);
    if (!raw_cap || !raw_cap[0]) raw_cap = kag_json_get_str(obj, "say", NULL);
    if (!raw_cap || !raw_cap[0]) raw_cap = kag_json_get_str(obj, "message", "");
    char cap_trunc[220];
    kag_utf8_truncate(raw_cap, 219, cap_trunc, sizeof(cap_trunc));
    kag_json_obj_set_str(out, "caption", cap_trunc);

    const char *raw_face = kag_json_get_str(obj, "face", NULL);
    if (!raw_face || !raw_face[0]) raw_face = kag_json_get_str(obj, "mood", "");
    char face_trunc[24];
    kag_utf8_truncate(raw_face, 23, face_trunc, sizeof(face_trunc));
    kag_json_obj_set_str(out, "face", face_trunc);

    char motif_buf[32];
    to_lower_trimmed(kag_json_get_str(obj, "motif", ""), motif_buf, sizeof(motif_buf));
    if (!valid_synth_motif(motif_buf)) motif_buf[0] = '\0';
    kag_json_obj_set_str(out, "motif", motif_buf);

    char sev_buf[32];
    to_lower_trimmed(kag_json_get_str(obj, "severity", ""), sev_buf, sizeof(sev_buf));
    bool alert = kag_json_get_bool(obj, "alert", false) ||
                 strcmp(sev_buf, "warn") == 0 || strcmp(sev_buf, "warning") == 0 ||
                 strcmp(sev_buf, "alert") == 0 || strcmp(sev_buf, "high") == 0 ||
                 strcmp(sev_buf, "critical") == 0;
    kag_json_obj_set_bool(out, "alert", alert);

    /* Normalize callouts */
    kag_json_t *raw_co = kag_json_get(obj, "callouts");
    if (!kag_json_is_array(raw_co)) raw_co = kag_json_get(obj, "annotations");
    kag_json_t *pre_co = kag_json_array();
    if (kag_json_is_array(raw_co)) {
        size_t n = kag_json_len(raw_co);
        if (n > 16) n = 16;
        for (size_t i = 0; i < n; i++) {
            kag_json_t *ent = kag_json_arr_get(raw_co, i);
            if (!kag_json_is_object(ent)) continue;
            bool norm = is_normalized_callout(ent);
            const char *rk = kag_json_get_str(ent, "kind", NULL);
            if (!rk || !rk[0]) rk = kag_json_get_str(ent, "type", "arrow");

            kag_json_t *item = kag_json_object();
            kag_json_obj_set_str(item, "kind", normalize_callout_kind(rk));
            kag_json_obj_set_int(item, "x", scale_coord(kag_json_get_num(ent, "x", 0.0), DESK_SCREEN_W, norm));
            kag_json_obj_set_int(item, "y", scale_coord(kag_json_get_num(ent, "y", 0.0), DESK_SCREEN_H, norm));

            char col[16];
            int64_t icol = 0;
            bool is_icol = false;
            normalize_color(kag_json_get(ent, "color"), col, &icol, &is_icol);
            if (is_icol) kag_json_obj_set_int(item, "color", icol);
            else kag_json_obj_set_str(item, "color", col);

            if (kag_json_is_number(kag_json_get(ent, "tx")))
                kag_json_obj_set_int(item, "tx", scale_coord(kag_json_get_num(ent, "tx", 0.0), DESK_SCREEN_W, norm));
            if (kag_json_is_number(kag_json_get(ent, "ty")))
                kag_json_obj_set_int(item, "ty", scale_coord(kag_json_get_num(ent, "ty", 0.0), DESK_SCREEN_H, norm));
            if (kag_json_is_number(kag_json_get(ent, "w"))) {
                int wv = scale_coord(kag_json_get_num(ent, "w", 8.0), DESK_SCREEN_W, norm);
                kag_json_obj_set_int(item, "w", wv < 8 ? 8 : wv);
            }
            if (kag_json_is_number(kag_json_get(ent, "h"))) {
                int hv = scale_coord(kag_json_get_num(ent, "h", 8.0), DESK_SCREEN_H, norm);
                kag_json_obj_set_int(item, "h", hv < 8 ? 8 : hv);
            }
            if (kag_json_is_number(kag_json_get(ent, "r"))) {
                double rv = kag_json_get_num(ent, "r", 8.0);
                if (norm) rv *= (double)DESK_SCREEN_H;
                kag_json_obj_set_int(item, "r", clamp_int((int)llround(rv), 8, 300));
            }
            const char *lbl = kag_json_get_str(ent, "label", NULL);
            if (!lbl || !lbl[0]) lbl = kag_json_get_str(ent, "text", "");
            if (lbl && lbl[0]) {
                char lt[48];
                kag_utf8_truncate(lbl, 47, lt, sizeof(lt));
                kag_json_obj_set_str(item, "label", lt);
            }
            kag_json_arr_push(pre_co, item);
        }
    }
    kag_json_obj_set(out, "callouts", kag_normalize_canvas_callouts(pre_co));
    kag_json_free(pre_co);

    /* Normalize ai_strokes */
    kag_json_t *raw_st = kag_json_get(obj, "ai_strokes");
    if (!kag_json_is_array(raw_st)) raw_st = kag_json_get(obj, "strokes");
    kag_json_t *pre_st = kag_json_array();
    if (kag_json_is_array(raw_st)) {
        size_t n = kag_json_len(raw_st);
        if (n > 32) n = 32;
        for (size_t i = 0; i < n; i++) {
            kag_json_t *ent = kag_json_arr_get(raw_st, i);
            if (!kag_json_is_object(ent)) continue;
            kag_json_t *pts_in = kag_json_get(ent, "points");
            if (!kag_json_is_array(pts_in) || kag_json_len(pts_in) == 0) continue;
            bool norm = kag_json_get_bool(ent, "normalized", false) || is_normalized_points(pts_in);

            kag_json_t *pts = kag_json_array();
            size_t m = kag_json_len(pts_in);
            for (size_t j = 0; j < m; j++) {
                kag_json_t *pt = kag_json_arr_get(pts_in, j);
                double px = 0.0, py = 0.0;
                if (kag_json_is_array(pt) && kag_json_len(pt) >= 2) {
                    px = kag_json_as_num(kag_json_arr_get(pt, 0), 0.0);
                    py = kag_json_as_num(kag_json_arr_get(pt, 1), 0.0);
                } else if (kag_json_is_object(pt) && kag_json_has(pt, "x") && kag_json_has(pt, "y")) {
                    px = kag_json_get_num(pt, "x", 0.0);
                    py = kag_json_get_num(pt, "y", 0.0);
                } else {
                    continue;
                }
                kag_json_t *pair = kag_json_array();
                kag_json_arr_push(pair, kag_json_int(scale_coord(px, DESK_SCREEN_W, norm)));
                kag_json_arr_push(pair, kag_json_int(scale_coord(py, DESK_SCREEN_H, norm)));
                kag_json_arr_push(pts, pair);
            }
            if (kag_json_len(pts) == 0) {
                kag_json_free(pts);
                continue;
            }
            kag_json_t *item = kag_json_object();
            char col[16];
            int64_t icol = 0;
            bool is_icol = false;
            normalize_color(kag_json_get(ent, "color"), col, &icol, &is_icol);
            if (is_icol) kag_json_obj_set_int(item, "color", icol);
            else kag_json_obj_set_str(item, "color", col);
            kag_json_obj_set_int(item, "width", clamp_int((int)kag_json_get_int(ent, "width", 4), 1, 24));
            kag_json_obj_set_bool(item, "animate", kag_json_get_bool(ent, "animate", true));
            kag_json_obj_set(item, "points", pts);
            kag_json_arr_push(pre_st, item);
        }
    }
    kag_json_obj_set(out, "ai_strokes", kag_normalize_canvas_strokes(pre_st));
    kag_json_free(pre_st);

    return out;
}

static kag_json_t *parse_vision_text(const char *raw_text) {
    kag_json_t *obj = extract_json_object(raw_text);
    if (!obj) {
        kag_json_t *out = kag_json_object();
        char cap[220];
        const char *s = raw_text ? raw_text : "";
        while (*s && isspace((unsigned char)*s)) s++;
        kag_utf8_truncate(s, 219, cap, sizeof(cap));
        kag_json_obj_set_str(out, "caption", cap);
        kag_json_obj_set_str(out, "face", "");
        kag_json_obj_set(out, "callouts", kag_json_array());
        kag_json_obj_set(out, "ai_strokes", kag_json_array());
        kag_json_obj_set_bool(out, "alert", false);
        kag_json_obj_set_str(out, "motif", "");
        return out;
    }
    kag_json_t *res = parse_vision_obj(obj);
    kag_json_free(obj);
    return res;
}

/* ============================================================================
 * Built-in libjpeg RGB24 Region/Color/Luma & Stroke Heuristic Analyzers
 * ============================================================================ */

typedef struct {
    bool valid;
    int  min_x, min_y, max_x, max_y;
    int  w, h, cx, cy;
    int  points;
    int  stroke_count;
} stroke_bounds_t;

static stroke_bounds_t extract_stroke_bounds(const kag_json_t *export_data) {
    stroke_bounds_t b;
    memset(&b, 0, sizeof(b));
    if (!kag_json_is_object(export_data)) return b;
    kag_json_t *strokes = kag_json_get(export_data, "user_strokes");
    if (!kag_json_is_array(strokes)) strokes = kag_json_get(export_data, "strokes");
    if (!kag_json_is_array(strokes)) return b;

    double min_x = 1e9, min_y = 1e9, max_x = -1e9, max_y = -1e9;
    size_t ns = kag_json_len(strokes);
    for (size_t i = 0; i < ns; i++) {
        kag_json_t *s = kag_json_arr_get(strokes, i);
        if (!kag_json_is_object(s)) continue;
        kag_json_t *pts = kag_json_get(s, "points");
        if (!kag_json_is_array(pts) || kag_json_len(pts) == 0) continue;
        b.stroke_count++;
        size_t np = kag_json_len(pts);
        for (size_t j = 0; j < np; j++) {
            kag_json_t *pt = kag_json_arr_get(pts, j);
            double x = 0.0, y = 0.0;
            if (kag_json_is_array(pt) && kag_json_len(pt) >= 2) {
                x = kag_json_as_num(kag_json_arr_get(pt, 0), 0.0);
                y = kag_json_as_num(kag_json_arr_get(pt, 1), 0.0);
            } else if (kag_json_is_object(pt) && kag_json_has(pt, "x") && kag_json_has(pt, "y")) {
                x = kag_json_get_num(pt, "x", 0.0);
                y = kag_json_get_num(pt, "y", 0.0);
            } else {
                continue;
            }
            if (x < min_x) min_x = x;
            if (y < min_y) min_y = y;
            if (x > max_x) max_x = x;
            if (y > max_y) max_y = y;
            b.points++;
        }
    }
    if (b.points == 0) return b;
    b.valid = true;
    b.min_x = clamp_int((int)min_x, 0, DESK_SCREEN_W - 1);
    b.min_y = clamp_int((int)min_y, 0, DESK_SCREEN_H - 1);
    b.max_x = clamp_int((int)max_x, 0, DESK_SCREEN_W - 1);
    b.max_y = clamp_int((int)max_y, 0, DESK_SCREEN_H - 1);
    b.w = (b.max_x - b.min_x > 24) ? (b.max_x - b.min_x) : 24;
    b.h = (b.max_y - b.min_y > 24) ? (b.max_y - b.min_y) : 24;
    b.cx = (b.min_x + b.max_x) / 2;
    b.cy = (b.min_y + b.max_y) / 2;
    return b;
}

typedef struct {
    bool   decoded;
    int    w, h;
    double mean_luma;
    const char *tint;
    int    hot_x, hot_y, hot_w, hot_h;
    double hot_score;
    double hot_luma;
    const char *hot_color;
} img_heuristic_t;

static const char *classify_tint(double r, double g, double b) {
    double mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    double mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    if (mx - mn < 18.0) {
        if (mx < 70.0) return "dark";
        if (mx > 185.0) return "bright";
        return "neutral";
    }
    if (r >= g && r >= b) return (g > b + 20.0) ? "warm-amber" : "warm-red";
    if (b >= r && b >= g) return (g > r + 15.0) ? "cool-cyan" : "cool-blue";
    return "emerald";
}

static img_heuristic_t inspect_jpeg_rgb24(const uint8_t *jpeg, size_t jpeg_len) {
    img_heuristic_t h;
    memset(&h, 0, sizeof(h));
    h.tint = "neutral";
    h.hot_color = "#38bdf8";

    uint8_t *rgb = NULL;
    int w = 0, height = 0;
    if (!jpeg || jpeg_len < 4 ||
        kag_jpeg_decode_rgb24(jpeg, jpeg_len, &rgb, &w, &height) != 0 ||
        w <= 0 || height <= 0) {
        return h;
    }

    h.decoded = true;
    h.w = w;
    h.h = height;

    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_y = 0.0;
    size_t npix = (size_t)w * (size_t)height;
    for (size_t i = 0; i < npix; i++) {
        double r = rgb[i * 3 + 0];
        double g = rgb[i * 3 + 1];
        double b = rgb[i * 3 + 2];
        sum_r += r; sum_g += g; sum_b += b;
        sum_y += 0.299 * r + 0.587 * g + 0.114 * b;
    }
    double mr = sum_r / (double)npix;
    double mg = sum_g / (double)npix;
    double mb = sum_b / (double)npix;
    h.mean_luma = sum_y / (double)npix;
    h.tint = classify_tint(mr, mg, mb);

    /* Divide image into a 4x3 grid to find the highest-contrast salient region. */
    const int gx_n = 4, gy_n = 3;
    int best_gx = 1, best_gy = 1;
    double best_score = -1.0;
    double best_luma = h.mean_luma;
    double best_r = mr, best_g = mg, best_b = mb;

    for (int gy = 0; gy < gy_n; gy++) {
        int y0 = (gy * height) / gy_n;
        int y1 = ((gy + 1) * height) / gy_n;
        if (y1 <= y0) y1 = y0 + 1;
        for (int gx = 0; gx < gx_n; gx++) {
            int x0 = (gx * w) / gx_n;
            int x1 = ((gx + 1) * w) / gx_n;
            if (x1 <= x0) x1 = x0 + 1;
            double cr = 0, cg = 0, cb = 0, cy = 0, cy2 = 0;
            size_t cnt = 0;
            for (int y = y0; y < y1; y++) {
                const uint8_t *row = rgb + (size_t)y * (size_t)w * 3u;
                for (int x = x0; x < x1; x++) {
                    double r = row[x * 3 + 0];
                    double g = row[x * 3 + 1];
                    double b = row[x * 3 + 2];
                    double lum = 0.299 * r + 0.587 * g + 0.114 * b;
                    cr += r; cg += g; cb += b; cy += lum; cy2 += lum * lum;
                    cnt++;
                }
            }
            if (cnt == 0) continue;
            double lmean = cy / (double)cnt;
            double lvar = (cy2 / (double)cnt) - lmean * lmean;
            double lstd = lvar > 0.0 ? sqrt(lvar) : 0.0;
            double ldev = fabs(lmean - h.mean_luma);
            double sat = (fabs(cr - cg) + fabs(cg - cb) + fabs(cr - cb)) / (3.0 * (double)cnt);
            double score = lstd + 0.8 * ldev + 0.6 * sat;
            if (score > best_score) {
                best_score = score;
                best_gx = gx;
                best_gy = gy;
                best_luma = lmean;
                best_r = cr / (double)cnt;
                best_g = cg / (double)cnt;
                best_b = cb / (double)cnt;
            }
        }
    }

    free(rgb);

    h.hot_x = (best_gx * DESK_SCREEN_W) / gx_n;
    h.hot_y = (best_gy * DESK_SCREEN_H) / gy_n;
    h.hot_w = DESK_SCREEN_W / gx_n;
    h.hot_h = DESK_SCREEN_H / gy_n;
    h.hot_score = best_score;
    h.hot_luma = best_luma;
    const char *rtint = classify_tint(best_r, best_g, best_b);
    if (strstr(rtint, "warm")) h.hot_color = "#f59e0b";
    else if (strstr(rtint, "emerald")) h.hot_color = "#10b981";
    else h.hot_color = "#38bdf8";
    return h;
}

static kag_json_t *heuristic_look_analysis(const uint8_t *image_jpeg, size_t image_len,
                                           const kag_json_t *export_data, const char *prompt) {
    stroke_bounds_t b = extract_stroke_bounds(export_data);
    img_heuristic_t ih = inspect_jpeg_rgb24(image_jpeg, image_len);

    kag_json_t *raw = kag_json_object();
    kag_json_t *callouts = kag_json_array();

    if (b.valid) {
        int pad = 14;
        int bx = b.min_x - pad; if (bx < 8) bx = 8;
        int by = b.min_y - pad; if (by < 8) by = 8;
        int bw = b.w + 2 * pad; if (bw > DESK_SCREEN_W - bx - 8) bw = DESK_SCREEN_W - bx - 8;
        int bh = b.h + 2 * pad; if (bh > DESK_SCREEN_H - by - 8) bh = DESK_SCREEN_H - by - 8;
        int ax = (bx > 140) ? (bx - 90 > 40 ? bx - 90 : 40)
                            : (bx + bw + 90 < DESK_SCREEN_W - 60 ? bx + bw + 90 : DESK_SCREEN_W - 60);
        int ay = (by > 90) ? (by - 50 > 48 ? by - 50 : 48)
                           : (by + bh + 50 < DESK_SCREEN_H - 90 ? by + bh + 50 : DESK_SCREEN_H - 90);

        char lbl[64];
        snprintf(lbl, sizeof(lbl), "Marked (%d stroke%s)",
                 b.stroke_count, b.stroke_count == 1 ? "" : "s");
        kag_json_t *c1 = kag_json_object();
        kag_json_obj_set_str(c1, "kind", "box");
        kag_json_obj_set_int(c1, "x", bx);
        kag_json_obj_set_int(c1, "y", by);
        kag_json_obj_set_int(c1, "w", bw);
        kag_json_obj_set_int(c1, "h", bh);
        kag_json_obj_set_str(c1, "color", "#38bdf8");
        kag_json_obj_set_str(c1, "label", lbl);
        kag_json_arr_push(callouts, c1);

        kag_json_t *c2 = kag_json_object();
        kag_json_obj_set_str(c2, "kind", "arrow");
        kag_json_obj_set_int(c2, "x", ax);
        kag_json_obj_set_int(c2, "y", ay);
        kag_json_obj_set_int(c2, "tx", b.cx);
        kag_json_obj_set_int(c2, "ty", b.cy);
        kag_json_obj_set_str(c2, "color", "#f59e0b");
        kag_json_obj_set_str(c2, "label", "Focus");
        kag_json_arr_push(callouts, c2);

        char cap[1400];
        if (ih.decoded) {
            snprintf(cap, sizeof(cap),
                     "Got your mark (%d stroke%s) around (%d, %d); scene %s luma %.0f.",
                     b.stroke_count, b.stroke_count == 1 ? "" : "s",
                     b.cx, b.cy, ih.tint, ih.mean_luma);
        } else {
            snprintf(cap, sizeof(cap),
                     "Got your mark (%d stroke%s) around (%d, %d).",
                     b.stroke_count, b.stroke_count == 1 ? "" : "s", b.cx, b.cy);
        }
        if (prompt && prompt[0]) {
            size_t l = strlen(cap);
            snprintf(cap + l, sizeof(cap) - l, " Prompt: %.220s", prompt);
        }
        kag_json_obj_set_str(raw, "caption", cap);
        kag_json_obj_set_str(raw, "face", "curious");
    } else if (ih.decoded && ih.hot_score > 12.0) {
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "Region (Y=%.0f %s)", ih.hot_luma, ih.tint);
        kag_json_t *c1 = kag_json_object();
        kag_json_obj_set_str(c1, "kind", "box");
        kag_json_obj_set_int(c1, "x", ih.hot_x);
        kag_json_obj_set_int(c1, "y", ih.hot_y);
        kag_json_obj_set_int(c1, "w", ih.hot_w);
        kag_json_obj_set_int(c1, "h", ih.hot_h);
        kag_json_obj_set_str(c1, "color", ih.hot_color);
        kag_json_obj_set_str(c1, "label", lbl);
        kag_json_arr_push(callouts, c1);

        char cap[512];
        snprintf(cap, sizeof(cap),
                 "Captured %dx%d desk view (%s, mean luma %.0f).%s%.220s",
                 ih.w, ih.h, ih.tint, ih.mean_luma,
                 (prompt && prompt[0]) ? " " : "",
                 (prompt && prompt[0]) ? prompt : "");
        kag_json_obj_set_str(raw, "caption", cap);
        kag_json_obj_set_str(raw, "face", "happy");
    } else {
        kag_json_t *c1 = kag_json_object();
        kag_json_obj_set_str(c1, "kind", "pin");
        kag_json_obj_set_int(c1, "x", DESK_SCREEN_W / 2);
        kag_json_obj_set_int(c1, "y", DESK_SCREEN_H / 2);
        kag_json_obj_set_str(c1, "color", "#38bdf8");
        kag_json_obj_set_str(c1, "label", "Captured Desk");
        kag_json_arr_push(callouts, c1);

        char cap[512];
        if (prompt && prompt[0]) snprintf(cap, sizeof(cap), "Captured desk view. %.220s", prompt);
        else snprintf(cap, sizeof(cap), "Captured desk view.");
        kag_json_obj_set_str(raw, "caption", cap);
        kag_json_obj_set_str(raw, "face", "happy");
    }

    kag_json_obj_set(raw, "callouts", callouts);
    kag_json_obj_set(raw, "ai_strokes", kag_json_array());
    kag_json_t *res = parse_vision_obj(raw);
    kag_json_free(raw);
    return res;
}

static kag_json_t *heuristic_sketch_reply(const kag_json_t *export_data,
                                          int round_idx, const char *prompt) {
    stroke_bounds_t b = extract_stroke_bounds(export_data);
    int cx = b.valid ? b.cx : (DESK_SCREEN_W / 2);
    int cy = b.valid ? b.cy : (DESK_SCREEN_H / 2);
    int ox = clamp_int(cx + (cx < DESK_SCREEN_W / 2 ? 150 : -150), 110, DESK_SCREEN_W - 110);
    int oy = clamp_int(cy - 30, 90, DESK_SCREEN_H - 120);

    kag_json_t *star_pts = kag_json_array();
    for (int i = 0; i < 11; i++) {
        double ang = -3.14159265358979323846 / 2.0 + ((double)i * 3.14159265358979323846 / 5.0);
        double rad = (i % 2 == 0) ? 46.0 : 20.0;
        kag_json_t *pt = kag_json_array();
        kag_json_arr_push(pt, kag_json_int((int)llround((double)ox + rad * cos(ang))));
        kag_json_arr_push(pt, kag_json_int((int)llround((double)oy + rad * sin(ang))));
        kag_json_arr_push(star_pts, pt);
    }

    kag_json_t *arc_pts = kag_json_array();
    for (int i = 0; i < 7; i++) {
        double t = (double)i / 6.0;
        int px = (int)llround((double)cx * (1.0 - t) + (double)ox * t);
        int py = (int)llround((double)cy * (1.0 - t) + (double)oy * t -
                              36.0 * sin(3.14159265358979323846 * t));
        kag_json_t *pt = kag_json_array();
        kag_json_arr_push(pt, kag_json_int(px));
        kag_json_arr_push(pt, kag_json_int(py));
        kag_json_arr_push(arc_pts, pt);
    }

    kag_json_t *strokes = kag_json_array();
    kag_json_t *s1 = kag_json_object();
    kag_json_obj_set_str(s1, "color", "#38bdf8");
    kag_json_obj_set_int(s1, "width", 4);
    kag_json_obj_set_bool(s1, "animate", true);
    kag_json_obj_set(s1, "points", star_pts);
    kag_json_arr_push(strokes, s1);

    kag_json_t *s2 = kag_json_object();
    kag_json_obj_set_str(s2, "color", "#f59e0b");
    kag_json_obj_set_int(s2, "width", 3);
    kag_json_obj_set_bool(s2, "animate", true);
    kag_json_obj_set(s2, "points", arc_pts);
    kag_json_arr_push(strokes, s2);

    kag_json_t *callouts = kag_json_array();
    kag_json_t *pin = kag_json_object();
    char lbl[32];
    snprintf(lbl, sizeof(lbl), "AI Turn %d", round_idx);
    kag_json_obj_set_str(pin, "kind", "pin");
    kag_json_obj_set_int(pin, "x", ox);
    kag_json_obj_set_int(pin, "y", oy - 54 > 30 ? oy - 54 : 30);
    kag_json_obj_set_str(pin, "color", "#10b981");
    kag_json_obj_set_str(pin, "label", lbl);
    kag_json_arr_push(callouts, pin);

    char cap[512];
    snprintf(cap, sizeof(cap),
             "Round %d: added an animated flourish next to your %d stroke(s)!",
             round_idx, b.stroke_count);
    if (prompt && prompt[0]) {
        size_t l = strlen(cap);
        snprintf(cap + l, sizeof(cap) - l, " (%.220s)", prompt);
    }

    kag_json_t *raw = kag_json_object();
    kag_json_obj_set_str(raw, "caption", cap);
    kag_json_obj_set_str(raw, "face", "happy");
    kag_json_obj_set(raw, "ai_strokes", strokes);
    kag_json_obj_set(raw, "callouts", callouts);

    kag_json_t *res = parse_vision_obj(raw);
    kag_json_free(raw);
    return res;
}

/* ============================================================================
 * Safe External --handler Execution (fork/execvp, zero shell, JSON stdin)
 * ============================================================================ */

static void free_argv(char **argv) {
    if (!argv) return;
    for (size_t i = 0; argv[i]; i++) free(argv[i]);
    free(argv);
}

static int split_cmd_argv(const char *cmd, char ***out_argv, int *out_argc,
                          char *err, size_t err_cap) {
    *out_argv = NULL;
    if (out_argc) *out_argc = 0;
    if (err && err_cap > 0) err[0] = '\0';
    if (!cmd) return 0;

    char **argv = NULL;
    size_t argc = 0, cap = 0;
    const char *p = cmd;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;

        kag_buf_t tok;
        kag_buf_init(&tok);
        bool in_sq = false, in_dq = false;
        while (*p) {
            char ch = *p;
            if (in_sq) {
                if (ch == '\'') in_sq = false;
                else if (kag_buf_append(&tok, &ch, 1) != 0) { kag_buf_free(&tok); free_argv(argv); return -1; }
                p++;
            } else if (in_dq) {
                if (ch == '"') { in_dq = false; p++; }
                else if (ch == '\\' && (p[1] == '"' || p[1] == '\\')) {
                    p++;
                    if (kag_buf_append(&tok, p, 1) != 0) { kag_buf_free(&tok); free_argv(argv); return -1; }
                    p++;
                } else {
                    if (kag_buf_append(&tok, &ch, 1) != 0) { kag_buf_free(&tok); free_argv(argv); return -1; }
                    p++;
                }
            } else {
                if (isspace((unsigned char)ch)) break;
                if (ch == '\'') { in_sq = true; p++; }
                else if (ch == '"') { in_dq = true; p++; }
                else if (ch == '\\') {
                    p++;
                    if (!*p) { kag_buf_free(&tok); free_argv(argv); snprintf(err, err_cap, "trailing backslash"); return -1; }
                    if (kag_buf_append(&tok, p, 1) != 0) { kag_buf_free(&tok); free_argv(argv); return -1; }
                    p++;
                } else {
                    if (kag_buf_append(&tok, &ch, 1) != 0) { kag_buf_free(&tok); free_argv(argv); return -1; }
                    p++;
                }
            }
        }
        if (in_sq || in_dq) {
            kag_buf_free(&tok); free_argv(argv);
            snprintf(err, err_cap, "unclosed quote in --handler");
            return -1;
        }
        char nul = '\0';
        (void)kag_buf_append(&tok, &nul, 1);
        if (argc + 2 > cap) {
            size_t ncap = cap ? cap * 2 : 8;
            char **na = (char **)realloc(argv, ncap * sizeof(char *));
            if (!na) { kag_buf_free(&tok); free_argv(argv); return -1; }
            argv = na; cap = ncap;
        }
        argv[argc++] = (char *)tok.data;
        argv[argc] = NULL;
    }
    *out_argv = argv;
    if (out_argc) *out_argc = (int)argc;
    return 0;
}

static char *replace_str(const char *src, const char *needle, const char *val) {
    if (!src) return dup_str("");
    if (!needle || !needle[0]) return dup_str(src);
    if (!val) val = "";
    size_t nlen = strlen(needle), vlen = strlen(val);
    kag_buf_t out;
    kag_buf_init(&out);
    const char *p = src;
    while (*p) {
        const char *hit = strstr(p, needle);
        if (!hit) {
            (void)kag_buf_append(&out, p, strlen(p));
            break;
        }
        if (hit > p) (void)kag_buf_append(&out, p, (size_t)(hit - p));
        if (vlen > 0) (void)kag_buf_append(&out, val, vlen);
        p = hit + nlen;
    }
    char nul = '\0';
    (void)kag_buf_append(&out, &nul, 1);
    return (char *)out.data;
}

static pid_t waitpid_eintr_d(pid_t pid, int *status, int options) {
    pid_t w;
    do {
        w = waitpid(pid, status, options);
    } while (w < 0 && errno == EINTR);
    return w;
}

static int make_cloexec_pipe_d(int pfd[2]) {
    if (pipe(pfd) != 0) return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

static bool parse_double_bounded_d(const char *s, double min_v, double max_v, double *out) {
    if (!s || !s[0] || !out) return false;
    char *ep = NULL;
    errno = 0;
    double v = strtod(s, &ep);
    if (errno != 0 || ep == s || *ep != '\0' || !isfinite(v) || v < min_v || v > max_v) {
        return false;
    }
    *out = v;
    return true;
}

static int sec_to_ms_clamped_d(double sec, int min_ms, int max_ms) {
    if (!isfinite(sec)) return min_ms;
    double ms_d = sec * 1000.0;
    if (ms_d <= (double)min_ms) return min_ms;
    if (ms_d >= (double)max_ms) return max_ms;
    return (int)llround(ms_d);
}

static void reap_child_clean(pid_t pid) {
    if (pid <= 0) return;
    int status = 0;
    pid_t w = waitpid_eintr_d(pid, &status, WNOHANG);
    if (w == pid || (w < 0 && errno == ECHILD)) return;
    (void)kill(pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
        w = waitpid_eintr_d(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) return;
        struct timespec req = {0, 10000000L};
        nanosleep(&req, NULL);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid_eintr_d(pid, &status, 0);
}

static kag_json_t *invoke_handler(const desk_opts_t *opts, const char *mode,
                                  const char *image_path, const char *strokes_path,
                                  const kag_json_t *export_data, int round_idx,
                                  char *err, size_t err_cap) {
    char **argv = NULL;
    int argc = 0;
    if (split_cmd_argv(opts->handler, &argv, &argc, err, err_cap) != 0 || argc == 0) {
        free_argv(argv);
        if (!err[0]) snprintf(err, err_cap, "empty --handler command");
        return NULL;
    }

    /* Triage bonus: check every replace_str() allocation before chaining. */
    for (int i = 0; i < argc; i++) {
        char *s0 = replace_str(argv[i], "{image}", image_path ? image_path : "");
        char *s1 = s0 ? replace_str(s0, "{strokes}", strokes_path ? strokes_path : "") : NULL;
        char *s2 = s1 ? replace_str(s1, "{prompt}", opts->prompt) : NULL;
        char *s3 = s2 ? replace_str(s2, "{goal}", opts->goal) : NULL;
        char *s4 = s3 ? replace_str(s3, "{mode}", mode) : NULL;
        free(s0); free(s1); free(s2); free(s3);
        if (!s4) {
            free_argv(argv);
            snprintf(err, err_cap, "out of memory expanding handler arguments");
            return NULL;
        }
        free(argv[i]);
        argv[i] = s4;
    }

    kag_json_t *payload = kag_json_object();
    kag_json_obj_set_str(payload, "mode", mode);
    kag_json_obj_set_str(payload, "image_path", image_path ? image_path : "");
    kag_json_obj_set_str(payload, "strokes_path", strokes_path ? strokes_path : "");
    kag_json_obj_set(payload, "strokes", export_data ? kag_json_clone(export_data) : kag_json_object());
    kag_json_obj_set_str(payload, "prompt", opts->prompt);
    kag_json_obj_set_str(payload, "goal", opts->goal);
    kag_json_obj_set_int(payload, "round", round_idx);
    char *stdin_str = kag_json_stringify(payload);
    kag_json_free(payload);

    int in_p[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (!stdin_str || make_cloexec_pipe_d(in_p) != 0 ||
        make_cloexec_pipe_d(out_p) != 0 || make_cloexec_pipe_d(err_p) != 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        free(stdin_str);
        free_argv(argv);
        snprintf(err, err_cap, "failed creating handler pipes");
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        free(stdin_str);
        free_argv(argv);
        snprintf(err, err_cap, "fork failed: %s", strerror(errno));
        return NULL;
    }
    if (pid == 0) {
        close(in_p[1]); dup2(in_p[0], STDIN_FILENO); close(in_p[0]);
        close(out_p[0]); dup2(out_p[1], STDOUT_FILENO); close(out_p[1]);
        close(err_p[0]); dup2(err_p[1], STDERR_FILENO); close(err_p[1]);
        execvp(argv[0], argv);
        _exit(127);
    }

    free_argv(argv);
    close(in_p[0]); close(out_p[1]); close(err_p[1]);

    int wfd = in_p[1], rfd_o = out_p[0], rfd_e = err_p[0];
    fcntl(wfd, F_SETFL, O_NONBLOCK);
    fcntl(rfd_o, F_SETFL, O_NONBLOCK);
    fcntl(rfd_e, F_SETFL, O_NONBLOCK);

    size_t in_len = strlen(stdin_str), in_off = 0;
    kag_buf_t bo, be;
    kag_buf_init(&bo);
    kag_buf_init(&be);
    int64_t deadline = kag_monotonic_ms() +
                       (int64_t)sec_to_ms_clamped_d(opts->handler_timeout_s, 100, 3600000);
    bool timed_out = false;

    while (wfd >= 0 || rfd_o >= 0 || rfd_e >= 0) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0 || g_stop) { timed_out = true; break; }
        struct pollfd pfds[3];
        int nfds = 0, i_in = -1, i_out = -1, i_err = -1;
        if (wfd >= 0) { i_in = nfds; pfds[nfds].fd = wfd; pfds[nfds].events = POLLOUT; pfds[nfds].revents = 0; nfds++; }
        if (rfd_o >= 0) { i_out = nfds; pfds[nfds].fd = rfd_o; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        if (rfd_e >= 0) { i_err = nfds; pfds[nfds].fd = rfd_e; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        int pr = poll(pfds, (nfds_t)nfds, rem > 100 ? 100 : (int)rem);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr == 0) continue;

        if (i_in >= 0 && (pfds[i_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t nw = write(wfd, stdin_str + in_off, in_len - in_off);
            if (nw > 0) {
                in_off += (size_t)nw;
                if (in_off >= in_len) { close(wfd); wfd = -1; }
            } else if (nw < 0 && errno != EAGAIN && errno != EINTR) {
                close(wfd); wfd = -1;
            }
        }
        if (i_out >= 0 && (pfds[i_out].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t tmp[4096];
            ssize_t nr = read(rfd_o, tmp, sizeof(tmp));
            if (nr > 0 && bo.len + (size_t)nr <= 2u * 1024u * 1024u) {
                (void)kag_buf_append(&bo, tmp, (size_t)nr);
            } else if (nr == 0 || (nr < 0 && errno != EAGAIN && errno != EINTR)) {
                close(rfd_o); rfd_o = -1;
            }
        }
        if (i_err >= 0 && (pfds[i_err].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t tmp[2048];
            ssize_t nr = read(rfd_e, tmp, sizeof(tmp));
            if (nr > 0 && be.len + (size_t)nr <= 128u * 1024u) {
                (void)kag_buf_append(&be, tmp, (size_t)nr);
            } else if (nr == 0 || (nr < 0 && errno != EAGAIN && errno != EINTR)) {
                close(rfd_e); rfd_e = -1;
            }
        }
    }

    if (wfd >= 0) close(wfd);
    if (rfd_o >= 0) close(rfd_o);
    if (rfd_e >= 0) close(rfd_e);
    free(stdin_str);

    /* P2-02: Enforce monotonic deadline even after child closes pipes. */
    int status = 0;
    pid_t wr = 0;
    if (!timed_out) {
        while (true) {
            wr = waitpid_eintr_d(pid, &status, WNOHANG);
            if (wr == pid) break;
            if (wr < 0 && errno == ECHILD) break;
            if (g_stop || kag_monotonic_ms() >= deadline) {
                timed_out = true;
                break;
            }
            struct timespec req = {0, 10000000L};
            nanosleep(&req, NULL);
        }
    }

    if (timed_out) {
        reap_child_clean(pid);
        kag_buf_free(&bo);
        kag_buf_free(&be);
        snprintf(err, err_cap, "handler timed out");
        return NULL;
    }

    char nul = '\0';
    (void)kag_buf_append(&bo, &nul, 1);
    (void)kag_buf_append(&be, &nul, 1);

    if (wr != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        snprintf(err, err_cap, "handler failed (%d): %s",
                 WIFEXITED(status) ? WEXITSTATUS(status) : 128,
                 be.data ? (const char *)be.data : "");
        kag_buf_free(&bo);
        kag_buf_free(&be);
        return NULL;
    }
    kag_buf_free(&be);

    kag_json_t *res = parse_vision_text(bo.data ? (const char *)bo.data : "");
    kag_buf_free(&bo);
    return res;
}

/* ============================================================================
 * OpenAI-Compatible Vision API Client (libcurl + Base64 JPEG data URL)
 * ============================================================================ */

static void resolve_vision_endpoint(const char *url, char *out, size_t cap) {
    if (!url || !url[0]) {
        snprintf(out, cap, "%s", DESK_DEFAULT_VISION_URL);
        return;
    }
    size_t l = strlen(url);
    if (l >= 17 && strcmp(url + l - 17, "/chat/completions") == 0) {
        snprintf(out, cap, "%s", url);
    } else if (l >= 3 && strcmp(url + l - 3, "/v1") == 0) {
        snprintf(out, cap, "%s/chat/completions", url);
    } else if (l >= 4 && strcmp(url + l - 4, "/v1/") == 0) {
        snprintf(out, cap, "%.*s/chat/completions", (int)(l - 1), url);
    } else {
        snprintf(out, cap, "%s", url);
    }
}

static kag_json_t *invoke_vision_api(const desk_opts_t *opts, const char *mode,
                                     const uint8_t *image_jpeg, size_t image_len,
                                     const kag_json_t *export_data,
                                     const char *vision_url, const char *api_key,
                                     char *err, size_t err_cap) {
    char endpoint[640];
    resolve_vision_endpoint(vision_url, endpoint, sizeof(endpoint));

    size_t b64_len = 0;
    char *b64 = kag_b64_encode(image_jpeg, image_len, &b64_len);
    if (!b64) {
        snprintf(err, err_cap, "base64 encode failed");
        return NULL;
    }
    size_t data_url_len = 23 + b64_len + 1;
    char *data_url = (char *)malloc(data_url_len);
    if (!data_url) {
        free(b64);
        snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    memcpy(data_url, "data:image/jpeg;base64,", 23);
    memcpy(data_url + 23, b64, b64_len + 1);
    free(b64);

    const char *sys_prompt = NULL;
    char user_text[4096];
    char *exp_str = export_data ? kag_json_stringify(export_data) : dup_str("{}");

    if (strcmp(mode, "watch") == 0) {
        sys_prompt =
            "You are Kagamian Desk Watchdog. Inspect the camera photo against the user's goal. "
            "Respond ONLY with a JSON object: "
            "{\"alert\": true|false, \"caption\": \"short <=120 char status\", "
            "\"face\": \"neutral|curious|surprised|warning|happy\", "
            "\"motif\": \"warning|curious|eureka|success|none\", \"callouts\": []}.";
        snprintf(user_text, sizeof(user_text), "Watchdog goal: %s",
                 opts->goal[0] ? opts->goal : "Detect meaningful desk changes.");
    } else if (strcmp(mode, "sketch") == 0) {
        sys_prompt =
            "You are Kagamian Co-Sketch companion on a 1024x600 screen. "
            "Respond ONLY with a JSON object containing animated AI drawing strokes and optional callouts: "
            "{\"caption\": \"short playful remark\", \"face\": \"happy|curious|starstruck\", "
            "\"ai_strokes\": [{\"color\": \"#38bdf8\", \"width\": 4, \"animate\": true, \"points\": [[x,y],...]}], "
            "\"callouts\": [{\"kind\": \"arrow|box|circle|pin\", \"x\": 0..1023, \"y\": 0..599, \"label\": \"...\"}]}.";
        snprintf(user_text, sizeof(user_text), "User prompt: %s\nExported strokes JSON: %.2400s",
                 opts->prompt[0] ? opts->prompt : "Collaborate on this drawing.",
                 exp_str ? exp_str : "{}");
    } else {
        sys_prompt =
            "You are Kagamian Desk Vision assistant projecting spatial annotations onto a 1024x600 screen. "
            "Respond ONLY with a JSON object: "
            "{\"caption\": \"concise helpful answer <=180 chars\", \"face\": \"curious|happy|thinking|surprised\", "
            "\"callouts\": [{\"kind\": \"arrow|box|circle|pin\", \"x\": 0..1023, \"y\": 0..599, "
            "\"tx\": 0..1023, \"ty\": 0..599, \"w\": 1..1024, \"h\": 1..600, \"color\": \"#38bdf8\", \"label\": \"short label\"}], "
            "\"ai_strokes\": []}.";
        snprintf(user_text, sizeof(user_text), "User prompt: %s\nExported strokes JSON: %.2400s",
                 opts->prompt[0] ? opts->prompt : "Inspect the desk photo and user markings.",
                 exp_str ? exp_str : "{}");
    }
    free(exp_str);

    kag_json_t *content_arr = kag_json_array();
    kag_json_t *p_txt = kag_json_object();
    kag_json_obj_set_str(p_txt, "type", "text");
    kag_json_obj_set_str(p_txt, "text", user_text);
    kag_json_arr_push(content_arr, p_txt);

    kag_json_t *p_img = kag_json_object();
    kag_json_obj_set_str(p_img, "type", "image_url");
    kag_json_t *img_url_obj = kag_json_object();
    kag_json_obj_set_str(img_url_obj, "url", data_url);
    free(data_url);
    kag_json_obj_set(p_img, "image_url", img_url_obj);
    kag_json_arr_push(content_arr, p_img);

    kag_json_t *msgs = kag_json_array();
    kag_json_t *m_sys = kag_json_object();
    kag_json_obj_set_str(m_sys, "role", "system");
    kag_json_obj_set_str(m_sys, "content", sys_prompt);
    kag_json_arr_push(msgs, m_sys);

    kag_json_t *m_usr = kag_json_object();
    kag_json_obj_set_str(m_usr, "role", "user");
    kag_json_obj_set(m_usr, "content", content_arr);
    kag_json_arr_push(msgs, m_usr);

    kag_json_t *req = kag_json_object();
    kag_json_obj_set_str(req, "model", opts->vision_model[0] ? opts->vision_model : DESK_DEFAULT_VISION_MODEL);
    kag_json_obj_set_num(req, "temperature", 0.2);
    kag_json_obj_set_int(req, "max_tokens", 600);
    kag_json_obj_set(req, "messages", msgs);

    char *body = kag_json_stringify(req);
    kag_json_free(req);
    if (!body) {
        snprintf(err, err_cap, "out of memory");
        return NULL;
    }

    kag_http_resp_t resp;
    int tms = sec_to_ms_clamped_d(opts->handler_timeout_s, 5000, 3600000);
    if (kag_curl_post_json(endpoint, (api_key && api_key[0]) ? api_key : NULL,
                           body, strlen(body), tms, &resp) != 0) {
        free(body);
        snprintf(err, err_cap, "Vision API request failed: %.200s", resp.err);
        kag_http_resp_free(&resp);
        return NULL;
    }
    free(body);

    if (resp.status < 200 || resp.status >= 300) {
        snprintf(err, err_cap, "Vision API HTTP %d: %.*s", resp.status,
                 (int)(resp.body_len < 160 ? resp.body_len : 160),
                 resp.body ? (const char *)resp.body : "");
        kag_http_resp_free(&resp);
        return NULL;
    }

    kag_json_t *parsed = kag_json_parse((const char *)resp.body, resp.body_len, NULL);
    kag_http_resp_free(&resp);
    if (!parsed || !kag_json_is_object(parsed)) {
        kag_json_free(parsed);
        snprintf(err, err_cap, "Vision API returned invalid JSON");
        return NULL;
    }

    kag_buf_t content_buf;
    kag_buf_init(&content_buf);
    kag_json_t *choices = kag_json_get(parsed, "choices");
    if (kag_json_is_array(choices) && kag_json_len(choices) > 0) {
        kag_json_t *c0 = kag_json_arr_get(choices, 0);
        kag_json_t *msg = kag_json_get(c0, "message");
        kag_json_t *rc = msg ? kag_json_get(msg, "content") : NULL;
        if (kag_json_is_string(rc)) {
            const char *s = kag_json_as_str(rc, "");
            (void)kag_buf_append(&content_buf, s, strlen(s));
        } else if (kag_json_is_array(rc)) {
            size_t m = kag_json_len(rc);
            for (size_t i = 0; i < m; i++) {
                kag_json_t *part = kag_json_arr_get(rc, i);
                const char *t = kag_json_get_str(part, "text", "");
                if (t[0]) {
                    if (content_buf.len > 0) (void)kag_buf_append(&content_buf, "\n", 1);
                    (void)kag_buf_append(&content_buf, t, strlen(t));
                }
            }
        }
    }
    char nul = '\0';
    (void)kag_buf_append(&content_buf, &nul, 1);
    kag_json_free(parsed);

    kag_json_t *res = parse_vision_text(content_buf.data ? (const char *)content_buf.data : "");
    kag_buf_free(&content_buf);
    return res;
}

static kag_json_t *analyze_frame(const desk_opts_t *opts, const char *mode,
                                 const uint8_t *image_jpeg, size_t image_len,
                                 const char *image_path, const kag_json_t *export_data,
                                 const char *strokes_path, int round_idx,
                                 char *err, size_t err_cap) {
    if (opts->handler[0]) {
        return invoke_handler(opts, mode, image_path, strokes_path, export_data,
                              round_idx, err, err_cap);
    }

    const char *api_key = first_nonempty(opts->vision_api_key,
                                         getenv("VISION_API_KEY"),
                                         getenv("OPENAI_API_KEY"));
    const char *vision_url = first_nonempty(opts->vision_url,
                                            getenv("VISION_URL"),
                                            getenv("OPENAI_BASE_URL"));
    if (!opts->dry_run && (api_key[0] || vision_url[0])) {
        return invoke_vision_api(opts, mode, image_jpeg, image_len, export_data,
                                 vision_url, api_key, err, err_cap);
    }

    if (strcmp(mode, "sketch") == 0) {
        return heuristic_sketch_reply(export_data, round_idx, opts->prompt);
    }
    if (strcmp(mode, "watch") == 0) {
        kag_json_t *w = kag_json_object();
        char cap[320];
        if (opts->goal[0]) snprintf(cap, sizeof(cap), "Desk change detected: %.220s", opts->goal);
        else snprintf(cap, sizeof(cap), "Desk change detected.");
        char cap_t[220];
        kag_utf8_truncate(cap, 219, cap_t, sizeof(cap_t));
        kag_json_obj_set_str(w, "caption", cap_t);
        kag_json_obj_set_str(w, "face", opts->alert_mood);
        kag_json_obj_set(w, "callouts", kag_json_array());
        kag_json_obj_set(w, "ai_strokes", kag_json_array());
        kag_json_obj_set_bool(w, "alert", true);
        const char *m = (opts->no_synth || str_eq_ci(opts->alert_motif, "none")) ? "" : opts->alert_motif;
        kag_json_obj_set_str(w, "motif", m);
        return w;
    }
    return heuristic_look_analysis(image_jpeg, image_len, export_data, opts->prompt);
}

static int write_private_json(const char *path, const kag_json_t *obj, char *err, size_t err_cap) {
    char *s = kag_json_stringify_pretty(obj, 2);
    if (!s) { snprintf(err, err_cap, "out of memory"); return -1; }
    size_t len = strlen(s);
    char *with_nl = (char *)malloc(len + 2);
    if (!with_nl) { free(s); snprintf(err, err_cap, "out of memory"); return -1; }
    memcpy(with_nl, s, len);
    with_nl[len] = '\n';
    with_nl[len + 1] = '\0';
    free(s);
    int rc = kag_write_file_private(path, (const uint8_t *)with_nl, len + 1, false, err, err_cap);
    free(with_nl);
    return rc;
}

static void make_stamp(char out[64], size_t cap) {
    char rhex[9] = {0};
    if (kag_random_hex(rhex, 4) != 0) snprintf(rhex, sizeof(rhex), "%08x", (unsigned int)getpid());
    snprintf(out, cap, "%lld-%s", (long long)time(NULL), rhex);
}

/* ============================================================================
 * Mode 1: --look (Desk Vision Annotation)
 * ============================================================================ */

static kag_json_t *run_look(kag_client_t *client, const desk_opts_t *opts) {
    const char *title = opts->title[0] ? opts->title : "Desk Look";
    char err[256] = {0};
    char save_dir[512];
    if (kag_private_dir(opts->save_dir[0] ? opts->save_dir : NULL,
                        "kagamian-desk", save_dir, sizeof(save_dir)) != 0) {
        kag_json_t *r = kag_json_object();
        kag_json_obj_set_bool(r, "ok", false);
        kag_json_obj_set_str(r, "mode", "look");
        kag_json_obj_set_str(r, "error", "unsafe or uncreatable 0700 save directory");
        return r;
    }

    char stamp[64], image_path[640], strokes_path[640];
    make_stamp(stamp, sizeof(stamp));
    snprintf(image_path, sizeof(image_path), "%s/desk-look-%s.jpg", save_dir, stamp);
    snprintf(strokes_path, sizeof(strokes_path), "%s/desk-look-%s-strokes.json", save_dir, stamp);

    if (opts->dry_run) {
        uint8_t *jpg = NULL;
        size_t jlen = 0;
        if (kag_make_synthetic_jpeg(160, 96, 0, 78, &jpg, &jlen) != 0) {
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "error", "failed creating synthetic JPEG");
            return r;
        }
        kag_json_t *exp = kag_json_parse_str(
            "{\"ok\":true,\"mode\":\"annotate\",\"has_photo\":true,"
            "\"user_strokes\":[{\"color\":\"#f59e0b\",\"width\":5,"
            "\"points\":[[280,210],[420,210],[420,340],[280,340],[280,210]]}],"
            "\"callouts\":[]}", NULL);
        if (kag_write_file_private(image_path, jpg, jlen, false, err, sizeof(err)) != 0 ||
            write_private_json(strokes_path, exp, err, sizeof(err)) != 0) {
            free(jpg);
            kag_json_free(exp);
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "error", err);
            return r;
        }
        kag_json_t *analysis = analyze_frame(opts, "look", jpg, jlen, image_path, exp, strokes_path,
                                             1, err, sizeof(err));
        free(jpg);
        if (!analysis) {
            kag_json_free(exp);
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "error", err);
            return r;
        }

        char ttitle[64];
        kag_utf8_truncate(title, 63, ttitle, sizeof(ttitle));
        kag_json_t *cp = kag_json_object();
        kag_json_obj_set_str(cp, "mode", "annotate");
        kag_json_obj_set_str(cp, "title", ttitle);
        kag_json_obj_set_bool(cp, "clear_ai", true);
        kag_json_obj_set(cp, "callouts", kag_json_clone(kag_json_get(analysis, "callouts")));
        kag_json_obj_set(cp, "ai_strokes", kag_json_clone(kag_json_get(analysis, "ai_strokes")));

        kag_json_t *sp = kag_json_object();
        kag_json_obj_set_str(sp, "text", kag_json_get_str(analysis, "caption", ""));
        kag_json_obj_set_int(sp, "ms", opts->say_ms);
        kag_json_obj_set_str(sp, "style", "banner");
        const char *fc = kag_json_get_str(analysis, "face", "");
        if (fc[0]) kag_json_obj_set_str(sp, "face", fc);
        else kag_json_obj_set_null(sp, "face");

        kag_json_t *res = kag_json_object();
        kag_json_obj_set_bool(res, "ok", true);
        kag_json_obj_set_bool(res, "dry_run", true);
        kag_json_obj_set_str(res, "mode", "look");
        kag_json_obj_set_str(res, "image_path", image_path);
        kag_json_obj_set_str(res, "strokes_path", strokes_path);
        kag_json_obj_set(res, "export", exp);
        kag_json_obj_set(res, "analysis", analysis);
        kag_json_obj_set(res, "canvas_payload", cp);
        kag_json_obj_set(res, "say_payload", sp);
        return res;
    }

    kag_json_t *look_reply = NULL;
    kag_json_t *send_event = NULL;

    if (opts->no_wait) {
        look_reply = kag_client_desk_look(client, title, opts->prompt, err, sizeof(err));
        if (!look_reply || !kag_json_get_bool(look_reply, "ok", false)) {
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "mode", "look");
            kag_json_obj_set_str(r, "error", look_reply ? kag_json_get_str(look_reply, "error", "desk_look failed") : err);
            if (look_reply) kag_json_obj_set(r, "desk_look", look_reply);
            return r;
        }
    } else {
        kag_event_stream_t es;
        if (kag_client_event_stream_open(client, &es, KAG_TRANSPORT_WS, 5000, 300, err, sizeof(err)) != KAG_NET_OK) {
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "mode", "look");
            kag_json_obj_set_str(r, "error", err);
            return r;
        }
        look_reply = kag_client_desk_look(client, title, opts->prompt, err, sizeof(err));
        if (!look_reply || !kag_json_get_bool(look_reply, "ok", false)) {
            kag_client_event_stream_close(&es);
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "mode", "look");
            kag_json_obj_set_str(r, "error", look_reply ? kag_json_get_str(look_reply, "error", "desk_look failed") : err);
            if (look_reply) kag_json_obj_set(r, "desk_look", look_reply);
            return r;
        }
        double dl = mono_sec() + opts->wait_timeout_s;
        while (!g_stop && mono_sec() < dl) {
            kag_json_t *ev = NULL;
            int rc = kag_client_event_stream_recv(&es, 250, &ev);
            if (rc == KAG_NET_TIMEOUT) continue;
            if (rc != KAG_NET_OK) break;
            if (strcmp(kag_json_get_str(ev, "event", ""), "canvas_send") == 0) {
                send_event = ev;
                break;
            }
            kag_json_free(ev);
        }
        kag_client_event_stream_close(&es);
        if (!send_event) {
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "mode", "look");
            kag_json_obj_set_bool(r, "timeout", true);
            kag_json_obj_set(r, "desk_look", look_reply);
            return r;
        }
    }

    uint8_t *jpg = NULL;
    size_t jlen = 0;
    if (kag_client_screenshot_jpeg(client, &jpg, &jlen, err, sizeof(err)) != 0) {
        kag_json_free(look_reply);
        kag_json_free(send_event);
        kag_json_t *r = kag_json_object();
        kag_json_obj_set_bool(r, "ok", false);
        kag_json_obj_set_str(r, "mode", "look");
        kag_json_obj_set_str(r, "error", err);
        return r;
    }

    kag_json_t *exp = kag_client_canvas_export(client, err, sizeof(err));
    if (!exp) exp = kag_json_object();

    if (kag_write_file_private(image_path, jpg, jlen, false, err, sizeof(err)) != 0 ||
        write_private_json(strokes_path, exp, err, sizeof(err)) != 0) {
        free(jpg);
        kag_json_free(exp);
        kag_json_free(look_reply);
        kag_json_free(send_event);
        kag_json_t *r = kag_json_object();
        kag_json_obj_set_bool(r, "ok", false);
        kag_json_obj_set_str(r, "mode", "look");
        kag_json_obj_set_str(r, "error", err);
        return r;
    }

    kag_json_t *analysis = analyze_frame(opts, "look", jpg, jlen, image_path, exp, strokes_path,
                                         1, err, sizeof(err));
    free(jpg);
    if (!analysis) {
        kag_json_free(exp);
        kag_json_free(look_reply);
        kag_json_free(send_event);
        kag_json_t *r = kag_json_object();
        kag_json_obj_set_bool(r, "ok", false);
        kag_json_obj_set_str(r, "mode", "look");
        kag_json_obj_set_str(r, "error", err);
        return r;
    }

    kag_json_t *st_arr = kag_json_get(analysis, "ai_strokes");
    kag_json_t *co_arr = kag_json_get(analysis, "callouts");
    kag_json_t *canvas_reply = kag_client_canvas(
        client, "annotate", title, -1, 1,
        (kag_json_is_array(st_arr) && kag_json_len(st_arr) > 0) ? st_arr : NULL,
        co_arr, err, sizeof(err));

    kag_json_t *say_reply = NULL;
    const char *caption = kag_json_get_str(analysis, "caption", "");
    if (caption[0]) {
        const char *face = kag_json_get_str(analysis, "face", "");
        say_reply = kag_client_say(client, caption, opts->say_ms, "banner",
                                   face[0] ? face : NULL, false,
                                   KAG_TRANSPORT_HTTP, err, sizeof(err));
    }

    bool ok = canvas_reply && kag_json_get_bool(canvas_reply, "ok", false);
    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", ok);
    kag_json_obj_set_str(res, "mode", "look");
    kag_json_obj_set(res, "desk_look", look_reply);
    kag_json_obj_set(res, "event", send_event ? send_event : kag_json_null());
    kag_json_obj_set_str(res, "image_path", image_path);
    kag_json_obj_set_str(res, "strokes_path", strokes_path);
    kag_json_obj_set_int(res, "image_bytes", (int64_t)jlen);
    kag_json_obj_set(res, "export", exp);
    kag_json_obj_set(res, "analysis", analysis);
    kag_json_obj_set(res, "canvas_reply", canvas_reply ? canvas_reply : kag_json_null());
    kag_json_obj_set(res, "say_reply", say_reply ? say_reply : kag_json_null());
    return res;
}

/* ============================================================================
 * Mode 2: --sketch (Collaborative Drawing)
 * ============================================================================ */

static kag_json_t *run_sketch(kag_client_t *client, const desk_opts_t *opts) {
    const char *title = opts->title[0] ? opts->title : "Co-Sketch";
    char err[256] = {0};
    char save_dir[512];
    if (kag_private_dir(opts->save_dir[0] ? opts->save_dir : NULL,
                        "kagamian-desk", save_dir, sizeof(save_dir)) != 0) {
        kag_json_t *r = kag_json_object();
        kag_json_obj_set_bool(r, "ok", false);
        kag_json_obj_set_str(r, "mode", "sketch");
        kag_json_obj_set_str(r, "error", "unsafe or uncreatable 0700 save directory");
        return r;
    }

    int rounds = opts->rounds;
    kag_json_t *turns = kag_json_array();

    if (opts->dry_run) {
        int target_rounds = rounds > 0 ? rounds : 1;
        for (int idx = 1; idx <= target_rounds; idx++) {
            char stamp[64], image_path[640], strokes_path[640];
            make_stamp(stamp, sizeof(stamp));
            snprintf(image_path, sizeof(image_path), "%s/sketch-r%d-%s.jpg", save_dir, idx, stamp);
            snprintf(strokes_path, sizeof(strokes_path), "%s/sketch-r%d-%s-strokes.json", save_dir, idx, stamp);

            uint8_t *jpg = NULL;
            size_t jlen = 0;
            if (kag_make_synthetic_jpeg(160, 96, idx, 78, &jpg, &jlen) != 0) {
                kag_json_free(turns);
                kag_json_t *r = kag_json_object();
                kag_json_obj_set_bool(r, "ok", false);
                kag_json_obj_set_str(r, "error", "failed creating synthetic JPEG");
                return r;
            }
            kag_json_t *exp = kag_json_parse_str(
                "{\"ok\":true,\"mode\":\"draw\",\"has_photo\":false,"
                "\"user_strokes\":[{\"color\":\"#38bdf8\",\"width\":5,"
                "\"points\":[[220,320],[320,240],[420,320]]}],\"callouts\":[]}", NULL);
            if (kag_write_file_private(image_path, jpg, jlen, false, err, sizeof(err)) != 0 ||
                write_private_json(strokes_path, exp, err, sizeof(err)) != 0) {
                free(jpg); kag_json_free(exp); kag_json_free(turns);
                kag_json_t *r = kag_json_object();
                kag_json_obj_set_bool(r, "ok", false);
                kag_json_obj_set_str(r, "error", err);
                return r;
            }
            kag_json_t *analysis = analyze_frame(opts, "sketch", jpg, jlen, image_path, exp,
                                                 strokes_path, idx, err, sizeof(err));
            free(jpg);
            kag_json_free(exp);
            if (!analysis) {
                kag_json_free(turns);
                kag_json_t *r = kag_json_object();
                kag_json_obj_set_bool(r, "ok", false);
                kag_json_obj_set_str(r, "error", err);
                return r;
            }

            char ttitle[64];
            kag_utf8_truncate(title, 63, ttitle, sizeof(ttitle));
            kag_json_t *cp = kag_json_object();
            kag_json_obj_set_str(cp, "mode", "draw");
            kag_json_obj_set_str(cp, "title", ttitle);
            kag_json_obj_set(cp, "ai_strokes", kag_json_clone(kag_json_get(analysis, "ai_strokes")));
            kag_json_obj_set(cp, "callouts", kag_json_clone(kag_json_get(analysis, "callouts")));

            kag_json_t *t = kag_json_object();
            kag_json_obj_set_int(t, "round", idx);
            kag_json_obj_set_str(t, "image_path", image_path);
            kag_json_obj_set_str(t, "strokes_path", strokes_path);
            kag_json_obj_set(t, "analysis", analysis);
            kag_json_obj_set(t, "canvas_payload", cp);
            kag_json_arr_push(turns, t);
        }
        kag_json_t *res = kag_json_object();
        kag_json_obj_set_bool(res, "ok", true);
        kag_json_obj_set_bool(res, "dry_run", true);
        kag_json_obj_set_str(res, "mode", "sketch");
        kag_json_obj_set(res, "turns", turns);
        return res;
    }

    kag_event_stream_t es;
    bool es_open = false;
    if (!opts->no_wait) {
        if (kag_client_event_stream_open(client, &es, KAG_TRANSPORT_WS, 5000, 300, err, sizeof(err)) != KAG_NET_OK) {
            kag_json_free(turns);
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "mode", "sketch");
            kag_json_obj_set_str(r, "error", err);
            return r;
        }
        es_open = true;
    }

    kag_json_t *init_reply = kag_client_canvas(client, "draw", title, -1, -1, NULL, NULL, err, sizeof(err));
    if (!init_reply || !kag_json_get_bool(init_reply, "ok", false)) {
        if (es_open) kag_client_event_stream_close(&es);
        kag_json_t *r = kag_json_object();
        kag_json_obj_set_bool(r, "ok", false);
        kag_json_obj_set_str(r, "mode", "sketch");
        kag_json_obj_set_str(r, "error", init_reply ? kag_json_get_str(init_reply, "error", "canvas init failed") : err);
        kag_json_obj_set(r, "turns", turns);
        kag_json_free(init_reply);
        return r;
    }
    kag_json_free(init_reply);

    int round_idx = 0;
    bool ok = true;
    bool timed_out = false;

    while (!g_stop && (rounds == 0 || round_idx < rounds)) {
        round_idx++;
        kag_json_t *send_event = NULL;
        if (es_open) {
            double dl = mono_sec() + opts->wait_timeout_s;
            while (!g_stop && mono_sec() < dl) {
                kag_json_t *ev = NULL;
                int rc = kag_client_event_stream_recv(&es, 250, &ev);
                if (rc == KAG_NET_TIMEOUT) continue;
                if (rc != KAG_NET_OK) break;
                if (strcmp(kag_json_get_str(ev, "event", ""), "canvas_send") == 0) {
                    send_event = ev;
                    break;
                }
                kag_json_free(ev);
            }
            if (!send_event) {
                ok = false;
                timed_out = true;
                break;
            }
        }

        char stamp[64], image_path[640], strokes_path[640];
        make_stamp(stamp, sizeof(stamp));
        snprintf(image_path, sizeof(image_path), "%s/sketch-r%d-%s.jpg", save_dir, round_idx, stamp);
        snprintf(strokes_path, sizeof(strokes_path), "%s/sketch-r%d-%s-strokes.json", save_dir, round_idx, stamp);

        uint8_t *jpg = NULL;
        size_t jlen = 0;
        if (kag_client_screenshot_jpeg(client, &jpg, &jlen, err, sizeof(err)) != 0) {
            kag_json_free(send_event);
            ok = false;
            break;
        }
        kag_json_t *exp = kag_client_canvas_export(client, err, sizeof(err));
        if (!exp) exp = kag_json_object();

        if (kag_write_file_private(image_path, jpg, jlen, false, err, sizeof(err)) != 0 ||
            write_private_json(strokes_path, exp, err, sizeof(err)) != 0) {
            free(jpg); kag_json_free(exp); kag_json_free(send_event);
            ok = false;
            break;
        }

        kag_json_t *analysis = analyze_frame(opts, "sketch", jpg, jlen, image_path, exp,
                                             strokes_path, round_idx, err, sizeof(err));
        free(jpg);
        kag_json_free(exp);
        if (!analysis) {
            kag_json_free(send_event);
            ok = false;
            break;
        }

        kag_json_t *st_arr = kag_json_get(analysis, "ai_strokes");
        kag_json_t *co_arr = kag_json_get(analysis, "callouts");
        kag_json_t *canvas_reply = kag_client_canvas(
            client, "draw", title, -1, -1, st_arr,
            (kag_json_is_array(co_arr) && kag_json_len(co_arr) > 0) ? co_arr : NULL,
            err, sizeof(err));

        kag_json_t *say_reply = NULL;
        const char *caption = kag_json_get_str(analysis, "caption", "");
        if (caption[0]) {
            const char *face = kag_json_get_str(analysis, "face", "");
            say_reply = kag_client_say(client, caption, opts->say_ms, "toast",
                                       face[0] ? face : NULL, false,
                                       KAG_TRANSPORT_HTTP, err, sizeof(err));
        }

        bool turn_ok = canvas_reply && kag_json_get_bool(canvas_reply, "ok", false);
        kag_json_t *t = kag_json_object();
        kag_json_obj_set_int(t, "round", round_idx);
        kag_json_obj_set(t, "event", send_event ? send_event : kag_json_null());
        kag_json_obj_set_str(t, "image_path", image_path);
        kag_json_obj_set_str(t, "strokes_path", strokes_path);
        kag_json_obj_set(t, "analysis", analysis);
        kag_json_obj_set(t, "canvas_reply", canvas_reply ? canvas_reply : kag_json_null());
        kag_json_obj_set(t, "say_reply", say_reply ? say_reply : kag_json_null());
        kag_json_arr_push(turns, t);
        if (!turn_ok) {
            ok = false;
            break;
        }
    }

    if (es_open) kag_client_event_stream_close(&es);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", ok);
    kag_json_obj_set_str(res, "mode", "sketch");
    if (timed_out) kag_json_obj_set_bool(res, "timeout", true);
    if (!ok && err[0]) kag_json_obj_set_str(res, "error", err);
    kag_json_obj_set(res, "turns", turns);
    return res;
}

/* ============================================================================
 * Mode 3: --watch (Passive Frame-Diff Desk Watchdog)
 * ============================================================================ */

static kag_json_t *run_watch(kag_client_t *client, const desk_opts_t *opts) {
    double interval = opts->interval_s < 0.05 ? 0.05 : opts->interval_s;
    double threshold = opts->threshold;
    if (threshold < 0.0) threshold = 0.0;
    if (threshold > 1.0) threshold = 1.0;

    char err[256] = {0};
    char save_dir[512];
    if (kag_private_dir(opts->save_dir[0] ? opts->save_dir : NULL,
                        "kagamian-desk", save_dir, sizeof(save_dir)) != 0) {
        kag_json_t *r = kag_json_object();
        kag_json_obj_set_bool(r, "ok", false);
        kag_json_obj_set_str(r, "mode", "watch");
        kag_json_obj_set_str(r, "error", "unsafe or uncreatable 0700 save directory");
        return r;
    }

    if (opts->dry_run) {
        uint8_t *f0 = NULL, *f2 = NULL;
        size_t l0 = 0, l2 = 0;
        if (kag_make_synthetic_jpeg(160, 96, 0, 78, &f0, &l0) != 0 ||
            kag_make_synthetic_jpeg(160, 96, 12, 78, &f2, &l2) != 0) {
            free(f0); free(f2);
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "error", "failed creating synthetic watch frames");
            return r;
        }
        /* Invert f2 to ensure a strong visual delta for deterministic dry-run trigger */
        uint8_t *rgb2 = NULL;
        int w2 = 0, h2 = 0;
        if (kag_jpeg_decode_rgb24(f2, l2, &rgb2, &w2, &h2) == 0) {
            for (size_t i = 0; i < (size_t)w2 * (size_t)h2 * 3u; i++) rgb2[i] = (uint8_t)(255 - rgb2[i]);
            uint8_t *inv = NULL;
            size_t inv_l = 0;
            if (kag_jpeg_encode_rgb24(rgb2, w2, h2, 78, &inv, &inv_l) == 0) {
                free(f2);
                f2 = inv;
                l2 = inv_l;
            }
            free(rgb2);
        }

        double s_same = kag_jpeg_diff_score(f0, l0, f0, l0);
        double s_diff = kag_jpeg_diff_score(f0, l0, f2, l2);
        free(f0);

        char stamp[64], image_path[640];
        make_stamp(stamp, sizeof(stamp));
        snprintf(image_path, sizeof(image_path), "%s/watch-dry-%s.jpg", save_dir, stamp);
        if (kag_write_file_private(image_path, f2, l2, false, err, sizeof(err)) != 0) {
            free(f2);
            kag_json_t *r = kag_json_object();
            kag_json_obj_set_bool(r, "ok", false);
            kag_json_obj_set_str(r, "error", err);
            return r;
        }

        bool triggered = (s_diff >= threshold);
        kag_json_t *analysis = triggered
            ? analyze_frame(opts, "watch", f2, l2, image_path, NULL, "", 1, err, sizeof(err))
            : NULL;
        free(f2);

        kag_json_t *sc = kag_json_object();
        kag_json_obj_set_num(sc, "steady", s_same);
        kag_json_obj_set_num(sc, "changed", s_diff);

        kag_json_t *res = kag_json_object();
        kag_json_obj_set_bool(res, "ok", true);
        kag_json_obj_set_bool(res, "dry_run", true);
        kag_json_obj_set_str(res, "mode", "watch");
        kag_json_obj_set_str(res, "goal", opts->goal);
        kag_json_obj_set_num(res, "interval_s", interval);
        kag_json_obj_set_num(res, "threshold", threshold);
        kag_json_obj_set(res, "scores", sc);
        kag_json_obj_set_bool(res, "triggered", triggered);
        kag_json_obj_set_bool(res, "alert_would_fire",
                              triggered && analysis && kag_json_get_bool(analysis, "alert", false));
        kag_json_obj_set(res, "analysis", analysis ? analysis : kag_json_null());
        kag_json_obj_set_str(res, "image_path", image_path);
        return res;
    }

    uint8_t *prev_jpeg = NULL;
    size_t prev_len = 0;
    int polls = 0;
    int ok_polls = 0;
    double last_alert_t = -1e9;
    kag_json_t *alerts = kag_json_array();
    kag_json_t *scores = kag_json_array();

    while (!g_stop && (opts->max_polls == 0 || polls < opts->max_polls)) {
        polls++;
        uint8_t *curr_jpeg = NULL;
        size_t curr_len = 0;
        if (kag_client_snapshot_jpeg(client, &curr_jpeg, &curr_len, err, sizeof(err)) != 0) {
            kag_json_t *e = kag_json_object();
            kag_json_obj_set_int(e, "poll", polls);
            kag_json_obj_set_str(e, "error", err);
            kag_json_arr_push(scores, e);
            if (!g_stop && (opts->max_polls == 0 || polls < opts->max_polls)) {
                sleep_interruptible(interval);
            }
            continue;
        }
        ok_polls++;

        if (!prev_jpeg) {
            prev_jpeg = curr_jpeg;
            prev_len = curr_len;
            kag_json_t *e = kag_json_object();
            kag_json_obj_set_int(e, "poll", polls);
            kag_json_obj_set_num(e, "score", 0.0);
            kag_json_obj_set_bool(e, "baseline", true);
            kag_json_arr_push(scores, e);
        } else {
            double score = kag_jpeg_diff_score(prev_jpeg, prev_len, curr_jpeg, curr_len);
            free(prev_jpeg);
            prev_jpeg = curr_jpeg;
            prev_len = curr_len;

            bool changed = (score >= threshold);
            kag_json_t *e = kag_json_object();
            kag_json_obj_set_int(e, "poll", polls);
            kag_json_obj_set_num(e, "score", score);
            kag_json_obj_set_bool(e, "changed", changed);

            double now = mono_sec();
            bool in_cooldown = (opts->cooldown_s > 0.0 && (now - last_alert_t) < opts->cooldown_s);
            if (changed && !in_cooldown) {
                char stamp[64], image_path[640];
                make_stamp(stamp, sizeof(stamp));
                snprintf(image_path, sizeof(image_path), "%s/watch-p%d-%s.jpg", save_dir, polls, stamp);
                if (kag_write_file_private(image_path, prev_jpeg, prev_len, false, err, sizeof(err)) == 0) {
                    kag_json_obj_set_str(e, "image_path", image_path);
                    kag_json_t *analysis = analyze_frame(opts, "watch", prev_jpeg, prev_len,
                                                         image_path, NULL, "", polls, err, sizeof(err));
                    if (analysis) {
                        bool fire = kag_json_get_bool(analysis, "alert", true);
                        kag_json_obj_set(e, "analysis", kag_json_clone(analysis));
                        if (fire) {
                            last_alert_t = now;
                            const char *aface = kag_json_get_str(analysis, "face", "");
                            if (!aface[0]) aface = opts->alert_mood;
                            char cap[320];
                            const char *acap = kag_json_get_str(analysis, "caption", "");
                            if (acap[0]) {
                                snprintf(cap, sizeof(cap), "%.220s", acap);
                            } else if (opts->goal[0]) {
                                snprintf(cap, sizeof(cap), "Desk change (%.0f%%): %.220s", score * 100.0, opts->goal);
                            } else {
                                snprintf(cap, sizeof(cap), "Desk change detected (%.0f%%)", score * 100.0);
                            }
                            kag_json_t *mood_r = kag_client_express(client, aface, 0.9, opts->say_ms,
                                                                    false, KAG_TRANSPORT_HTTP, err, sizeof(err));
                            kag_json_t *say_r = kag_client_say(client, cap, opts->say_ms, "toast",
                                                               aface, false, KAG_TRANSPORT_HTTP, err, sizeof(err));
                            const char *motif = kag_json_get_str(analysis, "motif", "");
                            if (!motif[0] && !opts->no_synth && !str_eq_ci(opts->alert_motif, "none")) {
                                motif = opts->alert_motif;
                            }
                            kag_json_t *synth_r = NULL;
                            if (motif[0] && !opts->no_synth && !str_eq_ci(motif, "none")) {
                                synth_r = kag_client_synth(client, motif, NULL, -1, NULL, err, sizeof(err));
                            }
                            kag_json_t *rec = kag_json_object();
                            kag_json_obj_set_int(rec, "poll", polls);
                            kag_json_obj_set_num(rec, "score", score);
                            kag_json_obj_set_str(rec, "caption", cap);
                            kag_json_obj_set_str(rec, "face", aface);
                            kag_json_obj_set_str(rec, "motif", motif);
                            kag_json_obj_set_str(rec, "image_path", image_path);
                            kag_json_obj_set(rec, "mood_reply", mood_r ? mood_r : kag_json_null());
                            kag_json_obj_set(rec, "say_reply", say_r ? say_r : kag_json_null());
                            kag_json_obj_set(rec, "synth_reply", synth_r ? synth_r : kag_json_null());
                            kag_json_obj_set(e, "alert", kag_json_clone(rec));
                            kag_json_arr_push(alerts, rec);
                        }
                        kag_json_free(analysis);
                    }
                }
            } else if (changed && in_cooldown) {
                kag_json_obj_set_bool(e, "cooldown_suppressed", true);
            }
            kag_json_arr_push(scores, e);
        }

        if (!g_stop && (opts->max_polls == 0 || polls < opts->max_polls)) {
            sleep_interruptible(interval);
        }
    }

    free(prev_jpeg);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", ok_polls > 0);
    kag_json_obj_set_str(res, "mode", "watch");
    kag_json_obj_set_str(res, "goal", opts->goal);
    kag_json_obj_set_int(res, "polls", polls);
    kag_json_obj_set_int(res, "ok_polls", ok_polls);
    kag_json_obj_set_num(res, "threshold", threshold);
    kag_json_obj_set(res, "alerts", alerts);
    kag_json_obj_set(res, "scores", scores);
    return res;
}

static void print_usage(FILE *fp) {
    fprintf(fp,
        "Usage: face-desk [OPTIONS] (--look | --sketch | --watch)\n"
        "\n"
        "Kagamian Desk Vision Annotation (--look), Co-Sketch (--sketch) & Watchdog (--watch).\n"
        "\n"
        "Options:\n"
        "  --host HOST                    Board hostname or IP (default: FACE_HOST or %s)\n"
        "  --port, --http-port N          Board HTTP port (default: %u)\n"
        "  --tcp-port N                   Board TCP port (default: %u)\n"
        "  --timeout FLOAT                HTTP/TCP timeout in seconds (default: 20)\n"
        "  --token TOKEN                  Optional Bearer token (or FACE_TOKEN env)\n"
        "  --look                         Desk Vision Annotation (POST /api/desk/look + callouts)\n"
        "  --sketch                       Co-Sketch collaborative canvas session\n"
        "  --watch                        Desk Watchdog polling /api/snapshot with frame diff\n"
        "  --title TEXT                   Canvas / Desk Look header title\n"
        "  --prompt TEXT                  Instruction prompt for --look or --sketch\n"
        "  --no-wait                      Do not wait for canvas_send event before capturing\n"
        "  --wait-timeout FLOAT           Seconds to wait for canvas_send (default: 90)\n"
        "  --rounds N                     Number of collaborative --sketch turns (0 = continuous)\n"
        "  --save-dir PATH                Private 0700 directory for saved screenshots/strokes\n"
        "  --vision-url URL               OpenAI-compatible chat completions URL\n"
        "  --vision-model MODEL           Vision model name (default: %s)\n"
        "  --vision-api-key, --vision-key API key for Vision API\n"
        "  --handler CMD                  External command template (JSON stdin; {image} {strokes})\n"
        "  --handler-timeout FLOAT        Handler/Vision timeout in seconds (default: 45)\n"
        "  --interval FLOAT               Polling interval in seconds for --watch (default: 5)\n"
        "  --goal TEXT                    Watchdog goal prompt for --watch\n"
        "  --threshold FLOAT              Frame-diff threshold 0..1 for --watch (default: 0.12)\n"
        "  --max-polls, --max-checks N    Maximum snapshot polls for --watch (0 = unlimited)\n"
        "  --cooldown FLOAT               Minimum seconds between --watch alerts (default: 0)\n"
        "  --alert-mood NAME              Expression shown on --watch alert (default: surprised)\n"
        "  --alert-motif NAME             Synth motif on --watch alert (default: warning)\n"
        "  --no-synth                     Disable synth audio alerts during --watch\n"
        "  --say-ms N                     Caption bubble duration in ms (default: 6000)\n"
        "  --dry-run                      Run completely offline without contacting a board\n"
        "  --json                         Emit JSON report (default)\n"
        "  -h, --help                     Show this help message and exit\n",
        KAG_DEFAULT_HOST, (unsigned int)KAG_DEFAULT_HTTP_PORT,
        (unsigned int)KAG_DEFAULT_TCP_PORT, DESK_DEFAULT_VISION_MODEL);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    desk_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    snprintf(opts.host, sizeof(opts.host), "%s",
             first_nonempty(getenv("FACE_HOST"), KAG_DEFAULT_HOST, ""));
    opts.tcp_port = KAG_DEFAULT_TCP_PORT;
    opts.http_port = KAG_DEFAULT_HTTP_PORT;
    opts.timeout_s = 20.0;
    snprintf(opts.token, sizeof(opts.token), "%s", first_nonempty(getenv("FACE_TOKEN"), "", ""));
    opts.wait_timeout_s = 90.0;
    opts.rounds = 1;
    snprintf(opts.vision_model, sizeof(opts.vision_model), "%s",
             first_nonempty(getenv("VISION_MODEL"), DESK_DEFAULT_VISION_MODEL, ""));
    opts.handler_timeout_s = 45.0;
    opts.interval_s = 5.0;
    opts.threshold = 0.12;
    snprintf(opts.alert_mood, sizeof(opts.alert_mood), "surprised");
    snprintf(opts.alert_motif, sizeof(opts.alert_motif), "warning");
    opts.say_ms = 6000;
    opts.json_out = true;

    int mode_count = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--host") == 0 && i + 1 < argc) {
            snprintf(opts.host, sizeof(opts.host), "%s", argv[++i]);
        } else if ((strcmp(arg, "--port") == 0 || strcmp(arg, "--http-port") == 0) && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p <= 0 || p > 65535) { fprintf(stderr, "face-desk: invalid --port\n"); return 2; }
            opts.http_port = (uint16_t)p;
        } else if (strcmp(arg, "--tcp-port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p <= 0 || p > 65535) { fprintf(stderr, "face-desk: invalid --tcp-port\n"); return 2; }
            opts.tcp_port = (uint16_t)p;
        } else if (strcmp(arg, "--timeout") == 0 && i + 1 < argc) {
            if (!parse_double_bounded_d(argv[++i], 0.1, 86400.0, &opts.timeout_s)) {
                fprintf(stderr, "face-desk: invalid --timeout\n");
                return 2;
            }
        } else if (strcmp(arg, "--token") == 0 && i + 1 < argc) {
            snprintf(opts.token, sizeof(opts.token), "%s", argv[++i]);
        } else if (strcmp(arg, "--look") == 0) {
            opts.mode = DESK_MODE_LOOK;
            mode_count++;
        } else if (strcmp(arg, "--sketch") == 0) {
            opts.mode = DESK_MODE_SKETCH;
            mode_count++;
        } else if (strcmp(arg, "--watch") == 0) {
            opts.mode = DESK_MODE_WATCH;
            mode_count++;
        } else if (strcmp(arg, "--title") == 0 && i + 1 < argc) {
            snprintf(opts.title, sizeof(opts.title), "%s", argv[++i]);
        } else if (strcmp(arg, "--prompt") == 0 && i + 1 < argc) {
            snprintf(opts.prompt, sizeof(opts.prompt), "%s", argv[++i]);
        } else if (strcmp(arg, "--no-wait") == 0) {
            opts.no_wait = true;
        } else if (strcmp(arg, "--wait-timeout") == 0 && i + 1 < argc) {
            if (!parse_double_bounded_d(argv[++i], 0.1, 86400.0, &opts.wait_timeout_s)) {
                fprintf(stderr, "face-desk: invalid --wait-timeout\n");
                return 2;
            }
        } else if (strcmp(arg, "--rounds") == 0 && i + 1 < argc) {
            opts.rounds = atoi(argv[++i]);
            if (opts.rounds < 0) opts.rounds = 0;
        } else if (strcmp(arg, "--save-dir") == 0 && i + 1 < argc) {
            snprintf(opts.save_dir, sizeof(opts.save_dir), "%s", argv[++i]);
        } else if (strcmp(arg, "--vision-url") == 0 && i + 1 < argc) {
            snprintf(opts.vision_url, sizeof(opts.vision_url), "%s", argv[++i]);
        } else if (strcmp(arg, "--vision-model") == 0 && i + 1 < argc) {
            snprintf(opts.vision_model, sizeof(opts.vision_model), "%s", argv[++i]);
        } else if ((strcmp(arg, "--vision-api-key") == 0 || strcmp(arg, "--vision-key") == 0) && i + 1 < argc) {
            snprintf(opts.vision_api_key, sizeof(opts.vision_api_key), "%s", argv[++i]);
        } else if (strcmp(arg, "--handler") == 0 && i + 1 < argc) {
            snprintf(opts.handler, sizeof(opts.handler), "%s", argv[++i]);
        } else if (strcmp(arg, "--handler-timeout") == 0 && i + 1 < argc) {
            if (!parse_double_bounded_d(argv[++i], 0.1, 3600.0, &opts.handler_timeout_s)) {
                fprintf(stderr, "face-desk: invalid --handler-timeout\n");
                return 2;
            }
        } else if (strcmp(arg, "--interval") == 0 && i + 1 < argc) {
            if (!parse_double_bounded_d(argv[++i], 0.05, 86400.0, &opts.interval_s)) {
                fprintf(stderr, "face-desk: invalid --interval\n");
                return 2;
            }
        } else if (strcmp(arg, "--goal") == 0 && i + 1 < argc) {
            snprintf(opts.goal, sizeof(opts.goal), "%s", argv[++i]);
        } else if (strcmp(arg, "--threshold") == 0 && i + 1 < argc) {
            if (!parse_double_bounded_d(argv[++i], 0.0, 255.0, &opts.threshold)) {
                fprintf(stderr, "face-desk: invalid --threshold\n");
                return 2;
            }
        } else if ((strcmp(arg, "--max-polls") == 0 || strcmp(arg, "--max-checks") == 0) && i + 1 < argc) {
            opts.max_polls = atoi(argv[++i]);
            if (opts.max_polls < 0) opts.max_polls = 0;
        } else if (strcmp(arg, "--cooldown") == 0 && i + 1 < argc) {
            if (!parse_double_bounded_d(argv[++i], 0.0, 86400.0, &opts.cooldown_s)) {
                fprintf(stderr, "face-desk: invalid --cooldown\n");
                return 2;
            }
        } else if (strcmp(arg, "--alert-mood") == 0 && i + 1 < argc) {
            snprintf(opts.alert_mood, sizeof(opts.alert_mood), "%s", argv[++i]);
        } else if (strcmp(arg, "--alert-motif") == 0 && i + 1 < argc) {
            snprintf(opts.alert_motif, sizeof(opts.alert_motif), "%s", argv[++i]);
        } else if (strcmp(arg, "--no-synth") == 0) {
            opts.no_synth = true;
        } else if (strcmp(arg, "--say-ms") == 0 && i + 1 < argc) {
            opts.say_ms = atoi(argv[++i]);
        } else if (strcmp(arg, "--dry-run") == 0) {
            opts.dry_run = true;
        } else if (strcmp(arg, "--json") == 0) {
            opts.json_out = true;
        } else {
            fprintf(stderr, "face-desk: unknown or incomplete option '%s'\n", arg);
            print_usage(stderr);
            return 2;
        }
    }

    if (mode_count > 1) {
        fprintf(stderr, "face-desk: --look, --sketch, and --watch are mutually exclusive\n");
        return 2;
    }
    if (mode_count == 0) {
        if (opts.dry_run) {
            opts.mode = DESK_MODE_LOOK;
        } else {
            fprintf(stderr, "face-desk: one of --look, --sketch, or --watch is required\n");
            print_usage(stderr);
            return 2;
        }
    }

    kag_client_t client;
    kag_client_init(&client, opts.host, opts.tcp_port, opts.http_port, opts.token,
                    sec_to_ms_clamped_d(opts.timeout_s, 100, 86400000));

    kag_json_t *res = NULL;
    if (opts.mode == DESK_MODE_LOOK) res = run_look(&client, &opts);
    else if (opts.mode == DESK_MODE_SKETCH) res = run_sketch(&client, &opts);
    else res = run_watch(&client, &opts);

    bool ok = res && kag_json_get_bool(res, "ok", false);
    char *out_s = res ? kag_json_stringify_pretty(res, 2) : NULL;
    kag_json_free(res);
    if (out_s) {
        printf("%s\n", out_s);
        free(out_s);
    }
    kag_client_close(&client);
    return ok ? 0 : 1;
}
