/*
 * face_pack: portable pure-C99 JSON face-pack parser and animation player.
 */
#include "face_pack.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static void copy_str(char *dst, size_t dst_len, const char *src)
{
    if (dst_len == 0) return;
    snprintf(dst, dst_len, "%s", src ? src : "");
}

static float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : (v > hi ? hi : v);
}

static void set_err(char *buf, size_t len, const char *msg)
{
    if (buf != NULL && len > 0) {
        snprintf(buf, len, "%s", msg ? msg : "invalid pack");
    }
}

/* ---- enum name helpers ---- */

const char *face_head_shape_name(face_head_shape_t v)
{
    switch (v) {
    case FACE_HEAD_CIRCLE:   return "circle";
    case FACE_HEAD_SQUIRCLE: return "squircle";
    case FACE_HEAD_CAT:      return "cat";
    case FACE_HEAD_ROBOT:    return "robot";
    case FACE_HEAD_BLOB:     return "blob";
    case FACE_HEAD_NONE:     return "none";
    default:                 return "circle";
    }
}

const char *face_eye_style_name(face_eye_style_t v)
{
    switch (v) {
    case FACE_EYE_ROUND: return "round";
    case FACE_EYE_LED:   return "led";
    case FACE_EYE_ANIME: return "anime";
    case FACE_EYE_PIXEL: return "pixel";
    case FACE_EYE_CAT:   return "cat";
    default:             return "round";
    }
}

const char *face_mouth_style_name(face_mouth_style_t v)
{
    switch (v) {
    case FACE_MOUTH_CLASSIC: return "classic";
    case FACE_MOUTH_CAT:     return "cat";
    case FACE_MOUTH_WAVE:    return "wave";
    case FACE_MOUTH_PIXEL:   return "pixel";
    case FACE_MOUTH_MINIMAL: return "minimal";
    default:                 return "classic";
    }
}

const char *face_brow_style_name(face_brow_style_t v)
{
    switch (v) {
    case FACE_BROW_CLASSIC: return "classic";
    case FACE_BROW_THICK:   return "thick";
    case FACE_BROW_NONE:    return "none";
    default:                return "classic";
    }
}

const char *face_bg_fx_name(face_bg_fx_t v)
{
    switch (v) {
    case FACE_BG_GRADIENT:  return "gradient";
    case FACE_BG_SCANLINES: return "scanlines";
    case FACE_BG_GRID:      return "grid";
    case FACE_BG_STARS:     return "stars";
    default:                return "gradient";
    }
}

static int parse_head_shape(const char *s, face_head_shape_t *out)
{
    if (str_eq_ci(s, "circle"))   { *out = FACE_HEAD_CIRCLE; return 0; }
    if (str_eq_ci(s, "squircle")) { *out = FACE_HEAD_SQUIRCLE; return 0; }
    if (str_eq_ci(s, "cat"))      { *out = FACE_HEAD_CAT; return 0; }
    if (str_eq_ci(s, "robot"))    { *out = FACE_HEAD_ROBOT; return 0; }
    if (str_eq_ci(s, "blob"))     { *out = FACE_HEAD_BLOB; return 0; }
    if (str_eq_ci(s, "none"))     { *out = FACE_HEAD_NONE; return 0; }
    return -1;
}

static int parse_eye_style(const char *s, face_eye_style_t *out)
{
    if (str_eq_ci(s, "round")) { *out = FACE_EYE_ROUND; return 0; }
    if (str_eq_ci(s, "led"))   { *out = FACE_EYE_LED; return 0; }
    if (str_eq_ci(s, "anime")) { *out = FACE_EYE_ANIME; return 0; }
    if (str_eq_ci(s, "pixel")) { *out = FACE_EYE_PIXEL; return 0; }
    if (str_eq_ci(s, "cat"))   { *out = FACE_EYE_CAT; return 0; }
    return -1;
}

static int parse_mouth_style(const char *s, face_mouth_style_t *out)
{
    if (str_eq_ci(s, "classic")) { *out = FACE_MOUTH_CLASSIC; return 0; }
    if (str_eq_ci(s, "cat"))     { *out = FACE_MOUTH_CAT; return 0; }
    if (str_eq_ci(s, "wave"))    { *out = FACE_MOUTH_WAVE; return 0; }
    if (str_eq_ci(s, "pixel"))   { *out = FACE_MOUTH_PIXEL; return 0; }
    if (str_eq_ci(s, "minimal")) { *out = FACE_MOUTH_MINIMAL; return 0; }
    return -1;
}

static int parse_brow_style(const char *s, face_brow_style_t *out)
{
    if (str_eq_ci(s, "classic")) { *out = FACE_BROW_CLASSIC; return 0; }
    if (str_eq_ci(s, "thick"))   { *out = FACE_BROW_THICK; return 0; }
    if (str_eq_ci(s, "none"))    { *out = FACE_BROW_NONE; return 0; }
    return -1;
}

static int parse_bg_fx(const char *s, face_bg_fx_t *out)
{
    if (str_eq_ci(s, "gradient"))  { *out = FACE_BG_GRADIENT; return 0; }
    if (str_eq_ci(s, "scanlines")) { *out = FACE_BG_SCANLINES; return 0; }
    if (str_eq_ci(s, "grid"))      { *out = FACE_BG_GRID; return 0; }
    if (str_eq_ci(s, "stars"))     { *out = FACE_BG_STARS; return 0; }
    return -1;
}

/* ---- built-in default pack + 8 animations ---- */

static void add_anim_step(face_pack_anim_t *a, const char *expr, uint32_t hold_ms,
                          float intensity, int has_look, float lx, float ly,
                          int has_talk, float talk, int blink)
{
    if (a->step_count >= FACE_PACK_MAX_STEPS) return;
    face_anim_step_t *s = &a->steps[a->step_count++];
    memset(s, 0, sizeof(*s));
    copy_str(s->expr, sizeof(s->expr), expr);
    s->hold_ms = hold_ms;
    s->intensity = intensity;
    s->has_look = has_look;
    s->look_x = lx;
    s->look_y = ly;
    s->has_talk = has_talk;
    s->talk = talk;
    s->blink = blink;
}

void face_pack_init_default(face_pack_t *pack)
{
    if (pack == NULL) return;
    memset(pack, 0, sizeof(*pack));
    pack->version = 1;
    copy_str(pack->id, sizeof(pack->id), "classic");
    copy_str(pack->name, sizeof(pack->name), "Classic Smiley");
    copy_str(pack->author, sizeof(pack->author), "kagamian");
    copy_str(pack->description, sizeof(pack->description),
             "The original warm yellow expressive desk companion.");
    copy_str(pack->default_mood, sizeof(pack->default_mood), "neutral");
    face_theme_init_default(&pack->theme);

    face_pack_anim_t *a;

    /* 1. celebrate */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "celebrate");
    a->default_loops = 1;
    add_anim_step(a, "surprised", 260, 1.0f, 0, 0, 0, 0, 0, 0);
    add_anim_step(a, "joy", 500, 1.0f, 0, 0, 0, 1, 0.4f, 0);
    add_anim_step(a, "starstruck", 650, 1.0f, 0, 0, 0, 0, 0, 0);
    add_anim_step(a, "happy", 450, 1.0f, 0, 0, 0, 0, 0, 1);

    /* 2. gasp */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "gasp");
    a->default_loops = 1;
    add_anim_step(a, "surprised", 600, 1.0f, 0, 0, -0.3f, 0, 0, 0);
    add_anim_step(a, "curious", 550, 0.9f, 1, 0.4f, -0.2f, 0, 0, 0);

    /* 3. nod */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "nod");
    a->default_loops = 1;
    add_anim_step(a, "happy", 260, 0.8f, 1, 0, -0.45f, 0, 0, 0);
    add_anim_step(a, "happy", 280, 0.9f, 1, 0, 0.55f, 0, 0, 1);
    add_anim_step(a, "happy", 260, 0.8f, 1, 0, -0.35f, 0, 0, 0);
    add_anim_step(a, "happy", 340, 0.9f, 1, 0, 0.35f, 0, 0, 0);

    /* 4. shake */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "shake");
    a->default_loops = 1;
    add_anim_step(a, "confused", 240, 0.85f, 1, -0.75f, 0, 0, 0, 0);
    add_anim_step(a, "confused", 240, 0.85f, 1, 0.75f, 0, 0, 0, 0);
    add_anim_step(a, "confused", 240, 0.85f, 1, -0.65f, 0, 0, 0, 0);
    add_anim_step(a, "unamused", 380, 0.75f, 1, 0.0f, 0, 0, 0, 0);

    /* 5. wink */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "wink");
    a->default_loops = 1;
    add_anim_step(a, "happy", 280, 0.85f, 0, 0, 0, 0, 0, 0);
    add_anim_step(a, "mischievous", 650, 1.0f, 1, 0.3f, 0, 0, 0, 0);
    add_anim_step(a, "happy", 380, 0.9f, 0, 0, 0, 0, 0, 0);

    /* 6. jam */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "jam");
    a->default_loops = 2;
    add_anim_step(a, "happy", 260, 0.95f, 1, -0.45f, -0.2f, 1, 0.6f, 0);
    add_anim_step(a, "joy", 260, 1.0f, 1, 0.45f, 0.25f, 1, 0.8f, 0);
    add_anim_step(a, "starstruck", 260, 0.95f, 1, -0.45f, 0.2f, 1, 0.4f, 0);
    add_anim_step(a, "love", 260, 0.95f, 1, 0.45f, -0.2f, 1, 0.7f, 0);

    /* 7. scan */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "scan");
    a->default_loops = 1;
    add_anim_step(a, "thinking", 420, 0.9f, 1, -0.85f, -0.25f, 0, 0, 0);
    add_anim_step(a, "curious", 420, 0.95f, 1, 0.85f, -0.25f, 0, 0, 0);
    add_anim_step(a, "thinking", 380, 0.85f, 1, 0.0f, 0.35f, 0, 0, 1);
    add_anim_step(a, "happy", 360, 0.85f, 1, 0.0f, 0.0f, 0, 0, 0);

    /* 8. sleepy_nod */
    a = &pack->anims[pack->anim_count++];
    copy_str(a->name, sizeof(a->name), "sleepy_nod");
    a->default_loops = 1;
    add_anim_step(a, "sleepy", 650, 0.75f, 1, 0.0f, 0.4f, 0, 0, 0);
    add_anim_step(a, "sleepy", 850, 1.0f, 1, 0.0f, 0.65f, 0, 0, 1);
    add_anim_step(a, "surprised", 300, 0.55f, 1, 0.0f, -0.2f, 0, 0, 0);
    add_anim_step(a, "sleepy", 950, 1.0f, 1, 0.0f, 0.5f, 0, 0, 0);
}

/* ---- minimal recursive-descent JSON reader (zero heap allocations!) ---- */

typedef struct {
    const char *p;
    const char *end;
    const char *err;
} jcur_t;

static void j_ws(jcur_t *c)
{
    while (c->p < c->end) {
        char ch = *c->p;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->p++;
        } else {
            break;
        }
    }
}

static int j_peek(jcur_t *c)
{
    j_ws(c);
    return (c->p < c->end) ? (unsigned char)*c->p : -1;
}

static int j_expect(jcur_t *c, char ch)
{
    if (j_peek(c) != (unsigned char)ch) {
        c->err = "unexpected JSON token";
        return -1;
    }
    c->p++;
    return 0;
}

static int j_parse_hex4(const char *p, uint32_t *out)
{
    uint32_t code = 0;
    for (int i = 0; i < 4; i++) {
        const char h = p[i];
        code <<= 4;
        if (h >= '0' && h <= '9') code |= (uint32_t)(h - '0');
        else if (h >= 'a' && h <= 'f') code |= (uint32_t)(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F') code |= (uint32_t)(h - 'A' + 10);
        else return -1;
    }
    *out = code;
    return 0;
}

static size_t j_utf8_valid_seq_len(const char *s, size_t avail)
{
    if (avail == 0) return 0;
    const unsigned char b0 = (unsigned char)s[0];
    if (b0 < 0x80u) return 1;
    size_t seq_len = 0;
    if (b0 >= 0xC2u && b0 <= 0xDFu) seq_len = 2;
    else if (b0 >= 0xE0u && b0 <= 0xEFu) seq_len = 3;
    else if (b0 >= 0xF0u && b0 <= 0xF4u) seq_len = 4;
    else return 0;
    if (avail < seq_len) return 0;
    for (size_t k = 1; k < seq_len; k++) {
        if (((unsigned char)s[k] & 0xC0u) != 0x80u) return 0;
    }
    const unsigned char b1 = (unsigned char)s[1];
    if ((b0 == 0xE0u && b1 < 0xA0u) ||
        (b0 == 0xEDu && b1 >= 0xA0u) ||
        (b0 == 0xF0u && b1 < 0x90u) ||
        (b0 == 0xF4u && b1 >= 0x90u)) {
        return 0;
    }
    return seq_len;
}

static int j_append_utf8(char *out, size_t out_len, size_t *n, uint32_t cp)
{
    if (out == NULL || out_len == 0) return 1;
    uint8_t tmp[4];
    size_t k = 0;
    if (cp < 0x80u) {
        tmp[0] = (uint8_t)cp;
        k = 1;
    } else if (cp < 0x800u) {
        tmp[0] = (uint8_t)(0xC0u | (cp >> 6));
        tmp[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        k = 2;
    } else if (cp < 0x10000u) {
        tmp[0] = (uint8_t)(0xE0u | (cp >> 12));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        k = 3;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (uint8_t)(0xF0u | (cp >> 18));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        k = 4;
    } else {
        return 1;
    }
    if (*n + k < out_len) {
        memcpy(out + *n, tmp, k);
        *n += k;
        return 1;
    }
    return 0;
}

static int j_read_string(jcur_t *c, char *out, size_t out_len)
{
    if (j_expect(c, '"') != 0) return -1;
    size_t n = 0;
    int truncated = 0;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && out_len > 0) out[n] = '\0';
            return 0;
        }
        if (ch == '\\') {
            if (c->p >= c->end) {
                c->err = "unterminated escape";
                return -1;
            }
            char e = *c->p++;
            switch (e) {
            case '"':  ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/':  ch = '/'; break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'n':  ch = '\n'; break;
            case 'r':  ch = '\r'; break;
            case 't':  ch = '\t'; break;
            case 'u': {
                if (c->end - c->p < 4) {
                    c->err = "bad unicode escape";
                    return -1;
                }
                uint32_t code = 0;
                if (j_parse_hex4(c->p, &code) != 0) {
                    c->err = "bad unicode hex";
                    return -1;
                }
                c->p += 4;
                if (code >= 0xD800u && code <= 0xDBFFu) {
                    if (c->end - c->p < 6 || c->p[0] != '\\' || c->p[1] != 'u') {
                        c->err = "missing low surrogate";
                        return -1;
                    }
                    uint32_t lo = 0;
                    if (j_parse_hex4(c->p + 2, &lo) != 0 || lo < 0xDC00u || lo > 0xDFFFu) {
                        c->err = "invalid low surrogate";
                        return -1;
                    }
                    c->p += 6;
                    code = 0x10000u + (((code - 0xD800u) << 10) | (lo - 0xDC00u));
                } else if (code >= 0xDC00u && code <= 0xDFFFu) {
                    c->err = "lone low surrogate";
                    return -1;
                }
                if (!truncated && !j_append_utf8(out, out_len, &n, code)) {
                    truncated = 1;
                }
                continue;
            }
            default:
                c->err = "unknown escape sequence";
                return -1;
            }
        } else if ((unsigned char)ch < 0x20u) {
            c->err = "control character in string";
            return -1;
        } else if ((unsigned char)ch >= 0x80u) {
            const char *seq_start = c->p - 1;
            const size_t seq_len = j_utf8_valid_seq_len(seq_start, (size_t)(c->end - seq_start));
            if (seq_len >= 2) {
                if (out && out_len > 0 && !truncated) {
                    if (n + seq_len < out_len) {
                        memcpy(out + n, seq_start, seq_len);
                        n += seq_len;
                    } else {
                        truncated = 1;
                    }
                }
                c->p += seq_len - 1;
            }
            continue;
        }
        if (out && out_len > 0 && !truncated) {
            if (n + 1 < out_len) {
                out[n++] = ch;
            } else {
                truncated = 1;
            }
        }
    }
    c->err = "unterminated string";
    return -1;
}

static int j_read_number(jcur_t *c, double *out)
{
    j_ws(c);
    if (c->p >= c->end) {
        c->err = "expected number";
        return -1;
    }
    char num[48];
    size_t n = 0;
    while (c->p < c->end && n + 1 < sizeof(num)) {
        char ch = *c->p;
        if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' || ch == 'E') {
            num[n++] = ch;
            c->p++;
        } else {
            break;
        }
    }
    if (n == 0) {
        c->err = "expected number";
        return -1;
    }
    num[n] = '\0';
    char *ep = NULL;
    double val = strtod(num, &ep);
    if (ep != num + n || !isfinite(val)) {
        c->err = "invalid number";
        return -1;
    }
    *out = val;
    return 0;
}

static int j_read_bool(jcur_t *c, int *out)
{
    j_ws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        *out = 1;
        return 0;
    }
    if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        *out = 0;
        return 0;
    }
    c->err = "expected boolean";
    return -1;
}

static int j_skip_value(jcur_t *c, int depth)
{
    if (depth > 20) {
        c->err = "JSON nesting too deep";
        return -1;
    }
    int ch = j_peek(c);
    if (ch < 0) {
        c->err = "unexpected end of JSON";
        return -1;
    }
    if (ch == '"') {
        return j_read_string(c, NULL, 0);
    }
    if (ch == '{') {
        c->p++;
        if (j_peek(c) == '}') { c->p++; return 0; }
        for (;;) {
            if (j_read_string(c, NULL, 0) != 0) return -1;
            if (j_expect(c, ':') != 0) return -1;
            if (j_skip_value(c, depth + 1) != 0) return -1;
            int sep = j_peek(c);
            if (sep == ',') { c->p++; continue; }
            if (sep == '}') { c->p++; return 0; }
            c->err = "expected ',' or '}'";
            return -1;
        }
    }
    if (ch == '[') {
        c->p++;
        if (j_peek(c) == ']') { c->p++; return 0; }
        for (;;) {
            if (j_skip_value(c, depth + 1) != 0) return -1;
            int sep = j_peek(c);
            if (sep == ',') { c->p++; continue; }
            if (sep == ']') { c->p++; return 0; }
            c->err = "expected ',' or ']'";
            return -1;
        }
    }
    if (ch == 't') {
        int b;
        return j_read_bool(c, &b);
    }
    if (ch == 'f') {
        int b;
        return j_read_bool(c, &b);
    }
    if (ch == 'n') {
        if (c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
            c->p += 4;
            return 0;
        }
        c->err = "invalid literal";
        return -1;
    }
    double d;
    return j_read_number(c, &d);
}

static int parse_hex_color(const char *s, uint32_t *out)
{
    if (s == NULL || s[0] == '\0') return -1;
    if (s[0] == '#') s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    size_t len = strlen(s);
    if (len != 6) return -1;
    uint32_t v = 0;
    for (size_t i = 0; i < 6; i++) {
        char ch = s[i];
        uint32_t d;
        if (ch >= '0' && ch <= '9') d = (uint32_t)(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = (uint32_t)(10 + ch - 'a');
        else if (ch >= 'A' && ch <= 'F') d = (uint32_t)(10 + ch - 'A');
        else return -1;
        v = (v << 4) | d;
    }
    *out = v & 0xFFFFFFu;
    return 0;
}

static int j_read_color(jcur_t *c, uint32_t *out)
{
    int ch = j_peek(c);
    if (ch == '"') {
        char buf[32];
        if (j_read_string(c, buf, sizeof(buf)) != 0) return -1;
        if (parse_hex_color(buf, out) != 0) {
            c->err = "invalid hex color (use #RRGGBB)";
            return -1;
        }
        return 0;
    }
    double d;
    if (j_read_number(c, &d) != 0) return -1;
    if (d < 0.0 || d > (double)0xFFFFFFu) {
        c->err = "color integer out of range";
        return -1;
    }
    *out = (uint32_t)d;
    return 0;
}

static int j_read_bool_or_int(jcur_t *c, uint8_t *out)
{
    int ch = j_peek(c);
    if (ch == 't' || ch == 'f') {
        int b = 0;
        if (j_read_bool(c, &b) != 0) return -1;
        *out = (uint8_t)(b ? 1 : 0);
        return 0;
    }
    double d;
    if (j_read_number(c, &d) != 0) return -1;
    *out = (uint8_t)(d != 0.0 ? 1 : 0);
    return 0;
}

static float clamp_face_param(int idx, float v)
{
    if (idx == FACE_MARK) {
        return clampf((float)floor((double)v), 0.0f, (float)(FACE_MARK_COUNT - 1));
    }
    if (idx == FACE_EYE_SCALE) {
        return clampf(v, 0.5f, 1.5f);
    }
    if (idx == FACE_EYE_OPEN_L || idx == FACE_EYE_OPEN_R || idx == FACE_EYE_SQUINT ||
        idx == FACE_MOUTH_OPEN || idx == FACE_BLUSH || idx == FACE_MARK_ALPHA || idx == FACE_GLOW) {
        return clampf(v, 0.0f, 1.0f);
    }
    if (idx == FACE_OFFSET_X || idx == FACE_OFFSET_Y) {
        return clampf(v, -0.25f, 0.25f);
    }
    return clampf(v, -1.0f, 1.0f);
}

static int parse_param_value(jcur_t *c, int idx, float *out_val)
{
    if (idx == FACE_MARK) {
        int ch = j_peek(c);
        if (ch == '"') {
            char mk[24];
            if (j_read_string(c, mk, sizeof(mk)) != 0) return -1;
            int m = face_mark_from_name(mk);
            if (m < 0) { c->err = "unknown mark name"; return -1; }
            *out_val = (float)m;
            return 0;
        }
        double d;
        if (j_read_number(c, &d) != 0) return -1;
        *out_val = clamp_face_param(FACE_MARK, (float)d);
        return 0;
    }
    double d;
    if (j_read_number(c, &d) != 0) return -1;
    *out_val = clamp_face_param(idx, (float)d);
    return 0;
}

static int parse_params_obj(jcur_t *c, face_params_t *pose, uint8_t *set_mask)
{
    if (j_expect(c, '{') != 0) return -1;
    if (j_peek(c) == '}') { c->p++; return 0; }
    for (;;) {
        char key[32];
        if (j_read_string(c, key, sizeof(key)) != 0) return -1;
        if (j_expect(c, ':') != 0) return -1;
        int idx = face_param_index_from_name(key);
        if (idx >= 0 && idx < FACE_PARAM_COUNT) {
            float v = 0.0f;
            if (parse_param_value(c, idx, &v) != 0) return -1;
            pose->v[idx] = v;
            if (set_mask != NULL) {
                set_mask[idx] = 1;
            }
        } else {
            if (j_skip_value(c, 1) != 0) return -1;
        }
        int sep = j_peek(c);
        if (sep == ',') { c->p++; continue; }
        if (sep == '}') { c->p++; return 0; }
        c->err = "expected ',' or '}' in params";
        return -1;
    }
}

static int parse_theme_obj(jcur_t *c, face_theme_t *th)
{
    if (j_expect(c, '{') != 0) return -1;
    if (j_peek(c) == '}') { c->p++; return 0; }
    for (;;) {
        char key[32];
        if (j_read_string(c, key, sizeof(key)) != 0) return -1;
        if (j_expect(c, ':') != 0) return -1;
        double d;
        char s[32];

        if (str_eq_ci(key, "bg_top"))              { if (j_read_color(c, &th->bg_top) != 0) return -1; }
        else if (str_eq_ci(key, "bg_bottom"))      { if (j_read_color(c, &th->bg_bottom) != 0) return -1; }
        else if (str_eq_ci(key, "glow_color"))     { if (j_read_color(c, &th->glow_color) != 0) return -1; }
        else if (str_eq_ci(key, "bg_fx")) {
            if (j_read_string(c, s, sizeof(s)) != 0) return -1;
            if (parse_bg_fx(s, &th->bg_fx) != 0) { c->err = "unknown bg_fx"; return -1; }
        }
        else if (str_eq_ci(key, "head_shape")) {
            if (j_read_string(c, s, sizeof(s)) != 0) return -1;
            if (parse_head_shape(s, &th->head_shape) != 0) { c->err = "unknown head_shape"; return -1; }
        }
        else if (str_eq_ci(key, "face_color"))       { if (j_read_color(c, &th->face_color) != 0) return -1; }
        else if (str_eq_ci(key, "rim_color"))        { if (j_read_color(c, &th->rim_color) != 0) return -1; }
        else if (str_eq_ci(key, "feature_color"))    { if (j_read_color(c, &th->feature_color) != 0) return -1; }
        else if (str_eq_ci(key, "highlight_color"))  { if (j_read_color(c, &th->highlight_color) != 0) return -1; }
        else if (str_eq_ci(key, "blush_color"))      { if (j_read_color(c, &th->blush_color) != 0) return -1; }
        else if (str_eq_ci(key, "mouth_fill_color")) { if (j_read_color(c, &th->mouth_fill_color) != 0) return -1; }
        else if (str_eq_ci(key, "tongue_color"))     { if (j_read_color(c, &th->tongue_color) != 0) return -1; }
        else if (str_eq_ci(key, "accent_color"))     { if (j_read_color(c, &th->accent_color) != 0) return -1; }
        else if (str_eq_ci(key, "mark_blue_color"))  { if (j_read_color(c, &th->mark_blue_color) != 0) return -1; }
        else if (str_eq_ci(key, "mark_red_color"))   { if (j_read_color(c, &th->mark_red_color) != 0) return -1; }
        else if (str_eq_ci(key, "heart_color"))      { if (j_read_color(c, &th->heart_color) != 0) return -1; }
        else if (str_eq_ci(key, "heart_edge_color")) { if (j_read_color(c, &th->heart_edge_color) != 0) return -1; }
        else if (str_eq_ci(key, "star_color"))       { if (j_read_color(c, &th->star_color) != 0) return -1; }
        else if (str_eq_ci(key, "star_edge_color"))  { if (j_read_color(c, &th->star_edge_color) != 0) return -1; }
        else if (str_eq_ci(key, "bubble_bg"))        { if (j_read_color(c, &th->bubble_bg) != 0) return -1; }
        else if (str_eq_ci(key, "bubble_border"))    { if (j_read_color(c, &th->bubble_border) != 0) return -1; }
        else if (str_eq_ci(key, "bubble_fg"))        { if (j_read_color(c, &th->bubble_fg) != 0) return -1; }
        else if (str_eq_ci(key, "eye_style")) {
            if (j_read_string(c, s, sizeof(s)) != 0) return -1;
            if (parse_eye_style(s, &th->eye_style) != 0) { c->err = "unknown eye_style"; return -1; }
        }
        else if (str_eq_ci(key, "mouth_style")) {
            if (j_read_string(c, s, sizeof(s)) != 0) return -1;
            if (parse_mouth_style(s, &th->mouth_style) != 0) { c->err = "unknown mouth_style"; return -1; }
        }
        else if (str_eq_ci(key, "brow_style")) {
            if (j_read_string(c, s, sizeof(s)) != 0) return -1;
            if (parse_brow_style(s, &th->brow_style) != 0) { c->err = "unknown brow_style"; return -1; }
        }
        else if (str_eq_ci(key, "head_scale"))       { if (j_read_number(c, &d) != 0) return -1; th->head_scale = clampf((float)d, 0.65f, 1.15f); }
        else if (str_eq_ci(key, "eye_spacing"))      { if (j_read_number(c, &d) != 0) return -1; th->eye_spacing = clampf((float)d, 0.22f, 0.52f); }
        else if (str_eq_ci(key, "eye_y"))            { if (j_read_number(c, &d) != 0) return -1; th->eye_y = clampf((float)d, -0.45f, 0.05f); }
        else if (str_eq_ci(key, "eye_radius"))       { if (j_read_number(c, &d) != 0) return -1; th->eye_radius = clampf((float)d, 0.07f, 0.22f); }
        else if (str_eq_ci(key, "brow_y"))           { if (j_read_number(c, &d) != 0) return -1; th->brow_y = clampf((float)d, -0.68f, -0.20f); }
        else if (str_eq_ci(key, "mouth_y"))          { if (j_read_number(c, &d) != 0) return -1; th->mouth_y = clampf((float)d, 0.10f, 0.60f); }
        else if (str_eq_ci(key, "mouth_width"))      { if (j_read_number(c, &d) != 0) return -1; th->mouth_width = clampf((float)d, 0.12f, 0.40f); }
        else if (str_eq_ci(key, "blush_x"))          { if (j_read_number(c, &d) != 0) return -1; th->blush_x = clampf((float)d, 0.25f, 0.78f); }
        else if (str_eq_ci(key, "blush_y"))          { if (j_read_number(c, &d) != 0) return -1; th->blush_y = clampf((float)d, -0.10f, 0.42f); }
        else if (str_eq_ci(key, "show_antenna"))     { if (j_read_bool_or_int(c, &th->show_antenna) != 0) return -1; }
        else if (str_eq_ci(key, "show_whiskers"))    { if (j_read_bool_or_int(c, &th->show_whiskers) != 0) return -1; }
        else if (str_eq_ci(key, "show_ear_inner"))   { if (j_read_bool_or_int(c, &th->show_ear_inner) != 0) return -1; }
        else if (str_eq_ci(key, "show_nose"))        { if (j_read_bool_or_int(c, &th->show_nose) != 0) return -1; }
        else if (str_eq_ci(key, "feature_glow"))     { if (j_read_bool_or_int(c, &th->feature_glow) != 0) return -1; }
        else {
            if (j_skip_value(c, 1) != 0) return -1;
        }
        int sep = j_peek(c);
        if (sep == ',') { c->p++; continue; }
        if (sep == '}') { c->p++; return 0; }
        c->err = "expected ',' or '}' in theme";
        return -1;
    }
}

static int parse_exprs_obj(jcur_t *c, face_pack_t *pack)
{
    if (j_expect(c, '{') != 0) return -1;
    if (j_peek(c) == '}') { c->p++; return 0; }
    const face_expression_t *neutral = face_expression_find("neutral");
    for (;;) {
        char ename[24];
        if (j_read_string(c, ename, sizeof(ename)) != 0) return -1;
        if (j_expect(c, ':') != 0) return -1;

        /* Reuse existing slot if re-defined, otherwise append up to MAX_EXPRS. */
        int existing_idx = -1;
        for (int i = 0; i < pack->expr_count; i++) {
            if (str_eq_ci(pack->exprs[i].name, ename)) {
                existing_idx = i;
                break;
            }
        }
        if (existing_idx < 0 && pack->expr_count >= FACE_PACK_MAX_EXPRS) {
            if (j_skip_value(c, 1) != 0) return -1;
        } else {
            char base_name[24] = { 0 };
            int has_base = 0;
            face_params_t ov_pose;
            memset(&ov_pose, 0, sizeof(ov_pose));
            uint8_t ov_mask[FACE_PARAM_COUNT];
            memset(ov_mask, 0, sizeof(ov_mask));
            float ov_settle_ms = 0.0f;
            int has_settle = 0;
            float ov_spring = 0.0f;
            int has_spring = 0;

            if (j_expect(c, '{') != 0) return -1;
            if (j_peek(c) != '}') {
                for (;;) {
                    char key[32];
                    if (j_read_string(c, key, sizeof(key)) != 0) return -1;
                    if (j_expect(c, ':') != 0) return -1;
                    if (str_eq_ci(key, "base") || str_eq_ci(key, "inherit")) {
                        if (j_read_string(c, base_name, sizeof(base_name)) != 0) return -1;
                        has_base = 1;
                    } else if (str_eq_ci(key, "settle_ms")) {
                        double d;
                        if (j_read_number(c, &d) != 0) return -1;
                        ov_settle_ms = clampf((float)d, 20.0f, 3000.0f);
                        has_settle = 1;
                    } else if (str_eq_ci(key, "spring")) {
                        double d;
                        if (j_read_number(c, &d) != 0) return -1;
                        ov_spring = clampf((float)d, 0.0f, 1.0f);
                        has_spring = 1;
                    } else if (str_eq_ci(key, "params") || str_eq_ci(key, "set")) {
                        if (parse_params_obj(c, &ov_pose, ov_mask) != 0) return -1;
                    } else {
                        int idx = face_param_index_from_name(key);
                        if (idx >= 0 && idx < FACE_PARAM_COUNT) {
                            float v = 0.0f;
                            if (parse_param_value(c, idx, &v) != 0) return -1;
                            ov_pose.v[idx] = v;
                            ov_mask[idx] = 1;
                        } else {
                            if (j_skip_value(c, 1) != 0) return -1;
                        }
                    }
                    int sep = j_peek(c);
                    if (sep == ',') { c->p++; continue; }
                    if (sep == '}') { c->p++; break; }
                    c->err = "expected ',' or '}' in expression";
                    return -1;
                }
            } else {
                c->p++;
            }

            /* Resolve base after reading all keys so member order never matters. */
            face_pack_expr_t resolved;
            memset(&resolved, 0, sizeof(resolved));
            copy_str(resolved.name, sizeof(resolved.name), ename);
            const face_expression_t *def_base = face_expression_find(ename);
            if (def_base == NULL) def_base = neutral;
            resolved.pose = def_base->pose;
            resolved.settle_ms = def_base->settle_ms;
            resolved.spring = def_base->spring;

            if (has_base) {
                const face_pack_expr_t *pe = NULL;
                for (int i = 0; i < pack->expr_count; i++) {
                    if (i != existing_idx && str_eq_ci(pack->exprs[i].name, base_name)) {
                        pe = &pack->exprs[i];
                        break;
                    }
                }
                const face_expression_t *be = face_expression_find(base_name);
                if (pe != NULL) {
                    resolved.pose = pe->pose;
                    resolved.settle_ms = pe->settle_ms;
                    resolved.spring = pe->spring;
                } else if (be != NULL) {
                    resolved.pose = be->pose;
                    resolved.settle_ms = be->settle_ms;
                    resolved.spring = be->spring;
                }
            }

            if (has_settle) resolved.settle_ms = ov_settle_ms;
            if (has_spring) resolved.spring = ov_spring;
            for (int i = 0; i < FACE_PARAM_COUNT; i++) {
                if (ov_mask[i]) {
                    resolved.pose.v[i] = ov_pose.v[i];
                }
            }

            face_pack_expr_t *dst = (existing_idx >= 0)
                ? &pack->exprs[existing_idx]
                : &pack->exprs[pack->expr_count++];
            *dst = resolved;
        }

        int sep = j_peek(c);
        if (sep == ',') { c->p++; continue; }
        if (sep == '}') { c->p++; return 0; }
        c->err = "expected ',' or '}' in expressions";
        return -1;
    }
}

static int parse_anim_steps(jcur_t *c, const face_pack_t *pack, face_pack_anim_t *anim)
{
    if (j_expect(c, '[') != 0) return -1;
    anim->step_count = 0;
    if (j_peek(c) == ']') { c->p++; return 0; }
    const face_expression_t *neutral = face_expression_find("neutral");
    for (;;) {
        if (j_expect(c, '{') != 0) return -1;
        face_anim_step_t st;
        memset(&st, 0, sizeof(st));
        copy_str(st.expr, sizeof(st.expr), "neutral");
        st.intensity = 1.0f;
        st.hold_ms = 350;
        st.settle_ms = 240.0f;
        st.pose = neutral->pose;

        face_params_t ov_pose;
        memset(&ov_pose, 0, sizeof(ov_pose));
        uint8_t ov_mask[FACE_PARAM_COUNT];
        memset(ov_mask, 0, sizeof(ov_mask));
        int has_params = 0;
        float ov_settle_ms = 0.0f;
        int has_settle = 0;
        float ov_spring = 0.0f;
        int has_spring = 0;

        if (j_peek(c) != '}') {
            for (;;) {
                char key[32];
                if (j_read_string(c, key, sizeof(key)) != 0) return -1;
                if (j_expect(c, ':') != 0) return -1;
                if (str_eq_ci(key, "expr") || str_eq_ci(key, "face")) {
                    if (j_read_string(c, st.expr, sizeof(st.expr)) != 0) return -1;
                } else if (str_eq_ci(key, "hold_ms") || str_eq_ci(key, "ms")) {
                    double d;
                    if (j_read_number(c, &d) != 0) return -1;
                    st.hold_ms = (uint32_t)clampf((float)d, 40.0f, 15000.0f);
                } else if (str_eq_ci(key, "settle_ms")) {
                    double d;
                    if (j_read_number(c, &d) != 0) return -1;
                    ov_settle_ms = clampf((float)d, 20.0f, 3000.0f);
                    has_settle = 1;
                } else if (str_eq_ci(key, "spring")) {
                    double d;
                    if (j_read_number(c, &d) != 0) return -1;
                    ov_spring = clampf((float)d, 0.0f, 1.0f);
                    has_spring = 1;
                } else if (str_eq_ci(key, "intensity")) {
                    double d;
                    if (j_read_number(c, &d) != 0) return -1;
                    st.intensity = clampf((float)d, 0.0f, 1.0f);
                } else if (str_eq_ci(key, "talk")) {
                    double d;
                    if (j_read_number(c, &d) != 0) return -1;
                    st.talk = clampf((float)d, 0.0f, 1.0f);
                    st.has_talk = 1;
                } else if (str_eq_ci(key, "blink")) {
                    int b = 0;
                    if (j_read_bool(c, &b) != 0) return -1;
                    st.blink = b;
                } else if (str_eq_ci(key, "look")) {
                    if (j_expect(c, '[') != 0) return -1;
                    double lx = 0, ly = 0;
                    if (j_read_number(c, &lx) != 0) return -1;
                    if (j_expect(c, ',') != 0) return -1;
                    if (j_read_number(c, &ly) != 0) return -1;
                    if (j_expect(c, ']') != 0) return -1;
                    st.look_x = clampf((float)lx, -1.0f, 1.0f);
                    st.look_y = clampf((float)ly, -1.0f, 1.0f);
                    st.has_look = 1;
                } else if (str_eq_ci(key, "params") || str_eq_ci(key, "set")) {
                    if (parse_params_obj(c, &ov_pose, ov_mask) != 0) return -1;
                    has_params = 1;
                } else {
                    if (j_skip_value(c, 1) != 0) return -1;
                }
                int sep = j_peek(c);
                if (sep == ',') { c->p++; continue; }
                if (sep == '}') { c->p++; break; }
                c->err = "expected ',' or '}' in animation step";
                return -1;
            }
        } else {
            c->p++;
        }

        if (has_params || has_settle || has_spring) {
            const face_pack_expr_t *pe = face_pack_find_expr(pack, st.expr);
            const face_expression_t *be = face_expression_find(st.expr);
            if (pe != NULL) {
                st.pose = pe->pose;
                st.settle_ms = pe->settle_ms;
                st.spring = pe->spring;
            } else if (be != NULL) {
                st.pose = be->pose;
                st.settle_ms = be->settle_ms;
                st.spring = be->spring;
            } else {
                st.pose = neutral->pose;
                st.settle_ms = neutral->settle_ms;
                st.spring = neutral->spring;
            }
            if (has_settle) st.settle_ms = ov_settle_ms;
            if (has_spring) st.spring = ov_spring;
            for (int i = 0; i < FACE_PARAM_COUNT; i++) {
                if (ov_mask[i]) {
                    st.pose.v[i] = ov_pose.v[i];
                }
            }
            st.has_pose = 1;
        }

        if (anim->step_count < FACE_PACK_MAX_STEPS) {
            anim->steps[anim->step_count++] = st;
        }
        int sep = j_peek(c);
        if (sep == ',') { c->p++; continue; }
        if (sep == ']') { c->p++; return 0; }
        c->err = "expected ',' or ']' in animation steps";
        return -1;
    }
}

static int parse_anims_obj(jcur_t *c, face_pack_t *pack)
{
    if (j_expect(c, '{') != 0) return -1;
    if (j_peek(c) == '}') { c->p++; return 0; }
    for (;;) {
        char aname[24];
        if (j_read_string(c, aname, sizeof(aname)) != 0) return -1;
        if (j_expect(c, ':') != 0) return -1;

        face_pack_anim_t *dst = NULL;
        for (int i = 0; i < pack->anim_count; i++) {
            if (str_eq_ci(pack->anims[i].name, aname)) {
                dst = &pack->anims[i];
                break;
            }
        }
        if (dst == NULL && pack->anim_count < FACE_PACK_MAX_ANIMS) {
            dst = &pack->anims[pack->anim_count++];
        }
        if (dst == NULL) {
            if (j_skip_value(c, 1) != 0) return -1;
        } else {
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->name, sizeof(dst->name), aname);
            dst->default_loops = 1;
            if (j_peek(c) == '[') {
                if (parse_anim_steps(c, pack, dst) != 0) return -1;
            } else if (j_expect(c, '{') == 0) {
                if (j_peek(c) != '}') {
                    for (;;) {
                        char key[32];
                        if (j_read_string(c, key, sizeof(key)) != 0) return -1;
                        if (j_expect(c, ':') != 0) return -1;
                        if (str_eq_ci(key, "loops")) {
                            double d;
                            if (j_read_number(c, &d) != 0) return -1;
                            dst->default_loops = (int)clampf((float)d, 0.0f, 100.0f);
                        } else if (str_eq_ci(key, "steps")) {
                            if (parse_anim_steps(c, pack, dst) != 0) return -1;
                        } else {
                            if (j_skip_value(c, 1) != 0) return -1;
                        }
                        int sep = j_peek(c);
                        if (sep == ',') { c->p++; continue; }
                        if (sep == '}') { c->p++; break; }
                        c->err = "expected ',' or '}' in animation";
                        return -1;
                    }
                } else {
                    c->p++;
                }
            } else {
                c->err = "animation must be object or array of steps";
                return -1;
            }
        }
        int sep = j_peek(c);
        if (sep == ',') { c->p++; continue; }
        if (sep == '}') { c->p++; return 0; }
        c->err = "expected ',' or '}' in animations";
        return -1;
    }
}

int face_pack_parse_json(const char *json, size_t len, face_pack_t *out,
                         char *err_buf, size_t err_len)
{
    if (json == NULL || out == NULL || len == 0) {
        set_err(err_buf, err_len, "empty pack JSON");
        return -1;
    }
    if (len > FACE_PACK_MAX_JSON) {
        set_err(err_buf, err_len, "pack JSON exceeds 48 KB limit");
        return -1;
    }
    face_pack_init_default(out);

    jcur_t c = { .p = json, .end = json + len, .err = NULL };
    if (j_expect(&c, '{') != 0) {
        set_err(err_buf, err_len, c.err ? c.err : "expected JSON object");
        return -1;
    }
    if (j_peek(&c) != '}') {
        for (;;) {
            char key[32];
            if (j_read_string(&c, key, sizeof(key)) != 0) {
                set_err(err_buf, err_len, c.err ? c.err : "bad key");
                return -1;
            }
            if (j_expect(&c, ':') != 0) {
                set_err(err_buf, err_len, c.err ? c.err : "expected ':'");
                return -1;
            }
            int rc = 0;
            if (str_eq_ci(key, "version")) {
                double d;
                rc = j_read_number(&c, &d);
                if (rc == 0) out->version = (int)d;
            } else if (str_eq_ci(key, "id")) {
                rc = j_read_string(&c, out->id, sizeof(out->id));
            } else if (str_eq_ci(key, "name")) {
                rc = j_read_string(&c, out->name, sizeof(out->name));
            } else if (str_eq_ci(key, "author")) {
                rc = j_read_string(&c, out->author, sizeof(out->author));
            } else if (str_eq_ci(key, "description")) {
                rc = j_read_string(&c, out->description, sizeof(out->description));
            } else if (str_eq_ci(key, "default_mood") || str_eq_ci(key, "mood")) {
                rc = j_read_string(&c, out->default_mood, sizeof(out->default_mood));
            } else if (str_eq_ci(key, "theme")) {
                rc = parse_theme_obj(&c, &out->theme);
            } else if (str_eq_ci(key, "expressions")) {
                rc = parse_exprs_obj(&c, out);
            } else if (str_eq_ci(key, "animations")) {
                rc = parse_anims_obj(&c, out);
            } else {
                rc = j_skip_value(&c, 1);
            }
            if (rc != 0) {
                set_err(err_buf, err_len, c.err ? c.err : "invalid pack field");
                return -1;
            }
            int sep = j_peek(&c);
            if (sep == ',') { c.p++; continue; }
            if (sep == '}') { c.p++; break; }
            set_err(err_buf, err_len, "expected ',' or '}' at root");
            return -1;
        }
    } else {
        c.p++;
    }
    if (j_peek(&c) != -1) {
        set_err(err_buf, err_len, "trailing data after JSON object");
        return -1;
    }
    return 0;
}

const face_pack_expr_t *face_pack_find_expr(const face_pack_t *pack, const char *name)
{
    if (pack == NULL || name == NULL || name[0] == '\0') return NULL;
    for (int i = 0; i < pack->expr_count; i++) {
        if (str_eq_ci(pack->exprs[i].name, name)) {
            return &pack->exprs[i];
        }
    }
    return NULL;
}

const face_pack_anim_t *face_pack_find_anim(const face_pack_t *pack, const char *name)
{
    if (pack == NULL || name == NULL || name[0] == '\0') return NULL;
    for (int i = 0; i < pack->anim_count; i++) {
        if (str_eq_ci(pack->anims[i].name, name)) {
            return &pack->anims[i];
        }
    }
    return NULL;
}

static size_t json_esc(char *dst, size_t cap, const char *src)
{
    if (cap == 0) return 0;
    size_t w = 0;
    for (const char *p = src ? src : ""; *p && w + 2 < cap; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '"' || ch == '\\') {
            if (w + 3 >= cap) break;
            dst[w++] = '\\';
            dst[w++] = (char)ch;
        } else if (ch == '\n') {
            if (w + 3 >= cap) break;
            dst[w++] = '\\';
            dst[w++] = 'n';
        } else if (ch == '\r') {
            if (w + 3 >= cap) break;
            dst[w++] = '\\';
            dst[w++] = 'r';
        } else if (ch == '\t') {
            if (w + 3 >= cap) break;
            dst[w++] = '\\';
            dst[w++] = 't';
        } else if (ch < 0x20) {
            continue;
        } else if (ch >= 0x80u) {
            const size_t seq_len = j_utf8_valid_seq_len(p, strlen(p));
            if (seq_len >= 2) {
                if (w + seq_len >= cap) break;
                memcpy(dst + w, p, seq_len);
                w += seq_len;
                p += seq_len - 1;
            }
        } else {
            if (w + 1 >= cap) break;
            dst[w++] = (char)ch;
        }
    }
    dst[w] = '\0';
    return w;
}

int face_pack_summary_json(const face_pack_t *pack, char *out, size_t out_len)
{
    if (pack == NULL || out == NULL || out_len < 64) return -1;
    const face_theme_t *th = &pack->theme;
    char e_id[72], e_name[104], e_author[72], e_mood[56];
    json_esc(e_id, sizeof(e_id), pack->id);
    json_esc(e_name, sizeof(e_name), pack->name);
    json_esc(e_author, sizeof(e_author), pack->author);
    json_esc(e_mood, sizeof(e_mood), pack->default_mood);
    int off = snprintf(out, out_len,
        "{\"id\":\"%s\",\"name\":\"%s\",\"author\":\"%s\",\"version\":%d,"
        "\"default_mood\":\"%s\",\"head_shape\":\"%s\",\"eye_style\":\"%s\","
        "\"mouth_style\":\"%s\",\"brow_style\":\"%s\",\"bg_fx\":\"%s\","
        "\"custom_expressions\":[",
        e_id, e_name, e_author, pack->version,
        e_mood,
        face_head_shape_name(th->head_shape),
        face_eye_style_name(th->eye_style),
        face_mouth_style_name(th->mouth_style),
        face_brow_style_name(th->brow_style),
        face_bg_fx_name(th->bg_fx));
    if (off < 0 || (size_t)off >= out_len) return -1;

    char e_item[56];
    for (int i = 0; i < pack->expr_count; i++) {
        json_esc(e_item, sizeof(e_item), pack->exprs[i].name);
        int n = snprintf(out + off, out_len - (size_t)off, "%s\"%s\"", i ? "," : "", e_item);
        if (n < 0 || (size_t)(off + n) >= out_len) return -1;
        off += n;
    }
    int mid = snprintf(out + off, out_len - (size_t)off, "],\"animations\":[");
    if (mid < 0 || (size_t)(off + mid) >= out_len) return -1;
    off += mid;

    for (int i = 0; i < pack->anim_count; i++) {
        json_esc(e_item, sizeof(e_item), pack->anims[i].name);
        int n = snprintf(out + off, out_len - (size_t)off, "%s\"%s\"", i ? "," : "", e_item);
        if (n < 0 || (size_t)(off + n) >= out_len) return -1;
        off += n;
    }
    int end = snprintf(out + off, out_len - (size_t)off, "]}");
    if (end < 0 || (size_t)(off + end) >= out_len) return -1;
    return off + end;
}

/* ---- keyframe animation player ---- */

static void apply_step(const face_pack_t *pack, face_engine_t *engine, const face_anim_step_t *st)
{
    if (st->has_pose) {
        face_express_pose(engine, st->expr, &st->pose, st->settle_ms, st->spring,
                          st->intensity, st->hold_ms + 80);
    } else {
        const face_pack_expr_t *pe = face_pack_find_expr(pack, st->expr);
        if (pe != NULL) {
            face_express_pose(engine, pe->name, &pe->pose, pe->settle_ms, pe->spring,
                              st->intensity, st->hold_ms + 80);
        } else {
            face_express(engine, st->expr, st->intensity, st->hold_ms + 80);
        }
    }
    if (st->has_look) {
        face_look(engine, st->look_x, st->look_y);
    }
    if (st->has_talk) {
        face_set_talk(engine, st->talk);
    }
    if (st->blink) {
        face_blink_now(engine);
    }
}

void face_anim_player_init(face_anim_player_t *player)
{
    if (player == NULL) return;
    memset(player, 0, sizeof(*player));
}

int face_anim_player_start(face_anim_player_t *player, const face_pack_t *pack,
                           face_engine_t *engine, const char *name, int loops)
{
    if (player == NULL || pack == NULL || engine == NULL || name == NULL) return -1;
    const face_pack_anim_t *a = face_pack_find_anim(pack, name);
    if (a == NULL || a->step_count <= 0) return -1;
    memset(player, 0, sizeof(*player));
    copy_str(player->anim_name, sizeof(player->anim_name), a->name);
    player->active = 1;
    player->step_index = 0;
    if (loops < 0) loops = a->default_loops;
    player->infinite = (loops == 0);
    player->loops_left = loops;
    player->step_left_ms = (int32_t)a->steps[0].hold_ms;
    apply_step(pack, engine, &a->steps[0]);
    return 0;
}

void face_anim_player_stop(face_anim_player_t *player, face_engine_t *engine)
{
    if (player == NULL) return;
    if (player->active && engine != NULL) {
        face_set_talk(engine, 0.0f);
    }
    memset(player, 0, sizeof(*player));
}

int face_anim_player_tick(face_anim_player_t *player, const face_pack_t *pack,
                          face_engine_t *engine, uint32_t dt_ms)
{
    if (player == NULL || !player->active || pack == NULL || engine == NULL) return 0;
    const face_pack_anim_t *a = face_pack_find_anim(pack, player->anim_name);
    if (a == NULL || a->step_count <= 0) {
        face_anim_player_stop(player, engine);
        return 0;
    }
    int32_t rem_dt = (dt_ms > 60000u) ? 60000 : (int32_t)dt_ms;
    player->step_left_ms -= rem_dt;
    int guard = 0;
    while (player->active && player->step_left_ms <= 0 && guard++ < 16) {
        const int32_t overshoot = -player->step_left_ms;
        player->step_index++;
        if (player->step_index >= a->step_count) {
            if (!player->infinite) {
                player->loops_left--;
                if (player->loops_left <= 0) {
                    face_anim_player_stop(player, engine);
                    return 0;
                }
            }
            player->step_index = 0;
        }
        const face_anim_step_t *st = &a->steps[player->step_index];
        apply_step(pack, engine, st);
        const int32_t next_hold = (st->hold_ms > 86400000u) ? 86400000 : (int32_t)st->hold_ms;
        if (next_hold <= 0) {
            player->step_left_ms = 0;
            break;
        }
        player->step_left_ms = next_hold - overshoot;
    }
    if (player->step_left_ms < 0) {
        player->step_left_ms = 0;
    }
    return 1;
}
