/*
 * face_proto: portable line-based JSON command parser and reply formatter.
 */
#include "face_proto.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_error(face_cmd_t *out, const char *msg)
{
    snprintf(out->error, sizeof(out->error), "%s", msg ? msg : "invalid command");
}

static int str_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void str_to_lower(char *s)
{
    for (; *s; s++) {
        if (*s >= 'A' && *s <= 'Z') {
            *s = (char)(*s - 'A' + 'a');
        }
    }
}

static size_t utf8_valid_seq_len(const char *s, size_t avail)
{
    if (avail == 0) {
        return 0;
    }
    const unsigned char b0 = (unsigned char)s[0];
    if (b0 < 0x80u) {
        return 1;
    }
    size_t seq_len = 0;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        seq_len = 2;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        seq_len = 3;
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
        seq_len = 4;
    } else {
        return 0;
    }
    if (avail < seq_len) {
        return 0;
    }
    for (size_t k = 1; k < seq_len; k++) {
        if (((unsigned char)s[k] & 0xC0u) != 0x80u) {
            return 0;
        }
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

static size_t utf8_safe_prefix_len(const char *s, size_t len, size_t max_bytes)
{
    size_t pos = 0;
    while (pos < len) {
        const size_t step = utf8_valid_seq_len(s + pos, len - pos);
        if (step == 0 || pos + step > max_bytes) {
            break;
        }
        pos += step;
    }
    return pos;
}

static face_cmd_kind_t cmd_kind_from_name(const char *name)
{
    if (str_eq_ci(name, "express") || str_eq_ci(name, "face")) return FACE_CMD_EXPRESS;
    if (str_eq_ci(name, "mood")) return FACE_CMD_MOOD;
    if (str_eq_ci(name, "look")) return FACE_CMD_LOOK;
    if (str_eq_ci(name, "talk")) return FACE_CMD_TALK;
    if (str_eq_ci(name, "blink")) return FACE_CMD_BLINK;
    if (str_eq_ci(name, "faces")) return FACE_CMD_FACES;
    if (str_eq_ci(name, "state")) return FACE_CMD_STATE;
    if (str_eq_ci(name, "stats") || str_eq_ci(name, "fps") || str_eq_ci(name, "info")) return FACE_CMD_STATS;
    if (str_eq_ci(name, "snapshot") || str_eq_ci(name, "photo")) return FACE_CMD_SNAPSHOT;
    if (str_eq_ci(name, "screenshot") || str_eq_ci(name, "shot")) return FACE_CMD_SCREENSHOT;
    if (str_eq_ci(name, "sound")) return FACE_CMD_SOUND;
    if (str_eq_ci(name, "chime")) return FACE_CMD_CHIME;
    if (str_eq_ci(name, "tone")) return FACE_CMD_TONE;
    if (str_eq_ci(name, "volume")) return FACE_CMD_VOLUME;
    if (str_eq_ci(name, "play") || str_eq_ci(name, "playwav")) return FACE_CMD_PLAY;
    if (str_eq_ci(name, "mic")) return FACE_CMD_MIC;
    if (str_eq_ci(name, "brightness") || str_eq_ci(name, "bl")) return FACE_CMD_BRIGHTNESS;
    if (str_eq_ci(name, "poke")) return FACE_CMD_POKE;
    if (str_eq_ci(name, "ota")) return FACE_CMD_OTA;
    if (str_eq_ci(name, "ping")) return FACE_CMD_PING;
    if (str_eq_ci(name, "restart") || str_eq_ci(name, "reboot")) return FACE_CMD_RESTART;
    if (str_eq_ci(name, "say") || str_eq_ci(name, "text")) return FACE_CMD_SAY;
    if (str_eq_ci(name, "clear_text") || str_eq_ci(name, "cleartext")) return FACE_CMD_CLEAR_TEXT;
    if (str_eq_ci(name, "clear_media") || str_eq_ci(name, "clearmedia")) return FACE_CMD_CLEAR_MEDIA;
    if (str_eq_ci(name, "media_state") || str_eq_ci(name, "media")) return FACE_CMD_MEDIA_STATE;
    if (str_eq_ci(name, "sd") || str_eq_ci(name, "sdcard")) return FACE_CMD_SD;
    if (str_eq_ci(name, "animate") || str_eq_ci(name, "anim")) return FACE_CMD_ANIMATE;
    if (str_eq_ci(name, "stop_anim") || str_eq_ci(name, "stopanim")) return FACE_CMD_STOP_ANIM;
    if (str_eq_ci(name, "animations") || str_eq_ci(name, "anims")) return FACE_CMD_ANIMATIONS;
    if (str_eq_ci(name, "pack")) return FACE_CMD_PACK;
    if (str_eq_ci(name, "clock") || str_eq_ci(name, "time")) return FACE_CMD_CLOCK;
    if (str_eq_ci(name, "eth") || str_eq_ci(name, "ethernet")) return FACE_CMD_ETH;
    if (str_eq_ci(name, "screen") || str_eq_ci(name, "power") || str_eq_ci(name, "display")) return FACE_CMD_SCREEN;
    if (str_eq_ci(name, "sleep") || str_eq_ci(name, "wake") ||
        str_eq_ci(name, "hud") || str_eq_ci(name, "timeout")) return FACE_CMD_SCREEN;
    if (str_eq_ci(name, "mirror")) return FACE_CMD_MIRROR;
    if (str_eq_ci(name, "stop_speak") || str_eq_ci(name, "stopspeak") || str_eq_ci(name, "shush")) return FACE_CMD_STOP_SPEAK;
    if (str_eq_ci(name, "auth")) return FACE_CMD_AUTH;
    if (str_eq_ci(name, "vision") || str_eq_ci(name, "presence")) return FACE_CMD_VISION;
    if (str_eq_ci(name, "activity")) return FACE_CMD_ACTIVITY;
    if (str_eq_ci(name, "perform")) return FACE_CMD_PERFORM;
    if (str_eq_ci(name, "personality") || str_eq_ci(name, "profile")) return FACE_CMD_PERSONALITY;
    if (str_eq_ci(name, "agents") || str_eq_ci(name, "release")) return FACE_CMD_AGENTS;
    if (str_eq_ci(name, "voice")) return FACE_CMD_VOICE;
    if (str_eq_ci(name, "prompt")) return FACE_CMD_PROMPT;
    if (str_eq_ci(name, "widget")) return FACE_CMD_WIDGET;
    if (str_eq_ci(name, "display_stream") || str_eq_ci(name, "displaystream")) return FACE_CMD_DISPLAY_STREAM;
    return FACE_CMD_INVALID;
}

static void init_cmd_defaults(face_cmd_t *out)
{
    memset(out, 0, sizeof(*out));
    out->kind = FACE_CMD_INVALID;
    out->intensity = 1.0f;
    out->width = 1288;
    out->height = 728;
    out->hz = 440;
}

/* ---- minimal safe JSON scanner ---- */

typedef struct {
    const char *p;
    const char *end;
} jcur_t;

static void jskip_ws(jcur_t *c)
{
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static int jparse_hex4(const char *p, uint32_t *out)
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

static bool jappend_utf8(char *dst, size_t cap, size_t *w, uint32_t cp)
{
    if (dst == NULL || cap == 0) return true;
    uint8_t tmp[4];
    size_t n = 0;
    if (cp < 0x80u) {
        tmp[0] = (uint8_t)cp;
        n = 1;
    } else if (cp < 0x800u) {
        tmp[0] = (uint8_t)(0xC0u | (cp >> 6));
        tmp[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp < 0x10000u) {
        tmp[0] = (uint8_t)(0xE0u | (cp >> 12));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (uint8_t)(0xF0u | (cp >> 18));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 4;
    } else {
        return true;
    }
    if (*w + n < cap) {
        memcpy(dst + *w, tmp, n);
        *w += n;
        return true;
    }
    return false;
}

/* Parse a JSON string starting at '"'. Writes decoded UTF-8 bytes into dst (if non-NULL,
 * capped at cap-1 on a valid UTF-8 codepoint boundary) and optionally reports the raw
 * slice between quotes. */
static int jparse_string(jcur_t *c, char *dst, size_t cap, const char **raw_out, size_t *raw_len_out)
{
    jskip_ws(c);
    if (c->p >= c->end || *c->p != '"') {
        return -1;
    }
    c->p++;
    const char *raw_start = c->p;
    size_t w = 0;
    bool truncated = false;

    while (c->p < c->end) {
        const char ch = *c->p++;
        if (ch == '"') {
            if (raw_out) *raw_out = raw_start;
            if (raw_len_out) *raw_len_out = (size_t)((c->p - 1) - raw_start);
            if (dst && cap > 0) {
                dst[w] = '\0';
            }
            return 0;
        }
        char out_ch = ch;
        if (ch == '\\') {
            if (c->p >= c->end) {
                return -1;
            }
            const char esc = *c->p++;
            switch (esc) {
            case '"':  out_ch = '"'; break;
            case '\\': out_ch = '\\'; break;
            case '/':  out_ch = '/'; break;
            case 'b':  out_ch = '\b'; break;
            case 'f':  out_ch = '\f'; break;
            case 'n':  out_ch = '\n'; break;
            case 'r':  out_ch = '\r'; break;
            case 't':  out_ch = '\t'; break;
            case 'u': {
                if (c->end - c->p < 4) {
                    return -1;
                }
                uint32_t code = 0;
                if (jparse_hex4(c->p, &code) != 0) {
                    return -1;
                }
                c->p += 4;
                if (code >= 0xD800u && code <= 0xDBFFu) {
                    /* High surrogate: must be followed by \uDC00..\uDFFF. */
                    if (c->end - c->p < 6 || c->p[0] != '\\' || c->p[1] != 'u') {
                        return -1;
                    }
                    uint32_t lo = 0;
                    if (jparse_hex4(c->p + 2, &lo) != 0 || lo < 0xDC00u || lo > 0xDFFFu) {
                        return -1;
                    }
                    c->p += 6;
                    code = 0x10000u + (((code - 0xD800u) << 10) | (lo - 0xDC00u));
                } else if (code >= 0xDC00u && code <= 0xDFFFu) {
                    return -1; /* lone low surrogate */
                }
                if (!truncated && !jappend_utf8(dst, cap, &w, code)) {
                    truncated = true;
                }
                continue;
            }
            default:
                return -1;
            }
        } else if ((unsigned char)ch < 0x20u) {
            return -1;
        } else if ((unsigned char)ch >= 0x80u) {
            const char *seq_start = c->p - 1;
            const size_t seq_len = utf8_valid_seq_len(seq_start, (size_t)(c->end - seq_start));
            if (seq_len >= 2) {
                if (dst && cap > 0 && !truncated) {
                    if (w + seq_len < cap) {
                        memcpy(dst + w, seq_start, seq_len);
                        w += seq_len;
                    } else {
                        truncated = true;
                    }
                }
                c->p += seq_len - 1;
            }
            continue;
        }
        if (dst && cap > 0 && !truncated) {
            if (w + 1 < cap) {
                dst[w++] = out_ch;
            } else {
                truncated = true;
            }
        }
    }
    return -1;
}

static int jparse_number(jcur_t *c, double *val_out, int64_t *int_out, bool *is_float_out)
{
    jskip_ws(c);
    const char *start = c->p;
    bool is_float = false;

    if (c->p < c->end && *c->p == '-') {
        c->p++;
    }
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) {
        return -1;
    }
    if (*c->p == '0') {
        c->p++;
    } else {
        while (c->p < c->end && isdigit((unsigned char)*c->p)) {
            c->p++;
        }
    }
    if (c->p < c->end && *c->p == '.') {
        is_float = true;
        c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) {
            return -1;
        }
        while (c->p < c->end && isdigit((unsigned char)*c->p)) {
            c->p++;
        }
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        is_float = true;
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) {
            c->p++;
        }
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) {
            return -1;
        }
        while (c->p < c->end && isdigit((unsigned char)*c->p)) {
            c->p++;
        }
    }

    const size_t n = (size_t)(c->p - start);
    if (n == 0 || n >= 64) {
        return -1;
    }
    char tmp[64];
    memcpy(tmp, start, n);
    tmp[n] = '\0';

    if (val_out || int_out) {
        errno = 0;
        char *ep = NULL;
        const double d = strtod(tmp, &ep);
        if (errno == ERANGE || ep != tmp + n || !isfinite(d)) {
            return -1;
        }
        if (val_out) {
            *val_out = d;
        }
        if (int_out) {
            if (!is_float) {
                errno = 0;
                char *iep = NULL;
                const long long iv = strtoll(tmp, &iep, 10);
                if (errno == ERANGE || iep != tmp + n) {
                    return -1;
                }
                *int_out = (int64_t)iv;
            } else {
                if (d < (double)INT64_MIN || d > 9223372036854774784.0) {
                    return -1;
                }
                *int_out = (int64_t)d;
            }
        }
    }
    if (is_float_out) {
        *is_float_out = is_float;
    }
    return 0;
}

static int jskip_value(jcur_t *c, int depth)
{
    if (depth > 16) {
        return -1;
    }
    jskip_ws(c);
    if (c->p >= c->end) {
        return -1;
    }
    const char ch = *c->p;
    if (ch == '"') {
        return jparse_string(c, NULL, 0, NULL, NULL);
    }
    if (ch == '{') {
        c->p++;
        jskip_ws(c);
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            return 0;
        }
        for (;;) {
            if (jparse_string(c, NULL, 0, NULL, NULL) != 0) return -1;
            jskip_ws(c);
            if (c->p >= c->end || *c->p != ':') return -1;
            c->p++;
            if (jskip_value(c, depth + 1) != 0) return -1;
            jskip_ws(c);
            if (c->p >= c->end) return -1;
            if (*c->p == '}') {
                c->p++;
                return 0;
            }
            if (*c->p != ',') return -1;
            c->p++;
        }
    }
    if (ch == '[') {
        c->p++;
        jskip_ws(c);
        if (c->p < c->end && *c->p == ']') {
            c->p++;
            return 0;
        }
        for (;;) {
            if (jskip_value(c, depth + 1) != 0) return -1;
            jskip_ws(c);
            if (c->p >= c->end) return -1;
            if (*c->p == ']') {
                c->p++;
                return 0;
            }
            if (*c->p != ',') return -1;
            c->p++;
        }
    }
    if (ch == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        return 0;
    }
    if (ch == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        return 0;
    }
    if (ch == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return 0;
    }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        return jparse_number(c, NULL, NULL, NULL);
    }
    return -1;
}

static int jparse_bool(jcur_t *c, bool *val_out)
{
    jskip_ws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        *val_out = true;
        return 0;
    }
    if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        *val_out = false;
        return 0;
    }
    return -1;
}

static int finalize_cmd(face_cmd_t *out, bool has_ms, bool has_hz, bool has_width, bool has_height)
{
    if (out->kind == FACE_CMD_INVALID) {
        set_error(out, "unknown or missing cmd");
        return -1;
    }
    switch (out->kind) {
    case FACE_CMD_EXPRESS:
    case FACE_CMD_MOOD:
    case FACE_CMD_CHIME:
        if (out->face[0] == '\0') {
            set_error(out, "missing face name");
            return -1;
        }
        str_to_lower(out->face);
        break;
    case FACE_CMD_TONE:
        if (!has_hz) out->hz = 440;
        if (!has_ms) out->ms = 300;
        break;
    case FACE_CMD_MIC:
        if (!has_ms) out->ms = 500;
        break;
    case FACE_CMD_SNAPSHOT:
        if (!has_width) out->width = 1288;
        if (!has_height) out->height = 728;
        break;
    case FACE_CMD_VOLUME:
    case FACE_CMD_BRIGHTNESS:
        if (!out->has_percent) {
            set_error(out, "missing percent/value");
            return -1;
        }
        break;
    case FACE_CMD_PLAY:
        if (out->wav_b64 == NULL || out->wav_b64_len == 0) {
            set_error(out, "missing wav base64 data");
            return -1;
        }
        break;
    case FACE_CMD_SAY:
        if (out->text[0] == '\0') {
            set_error(out, "missing text");
            return -1;
        }
        if (out->style[0] == '\0') {
            snprintf(out->style, sizeof(out->style), "bubble");
        }
        if (!has_ms) {
            out->ms = 5000u;
        }
        if (!out->has_talk) {
            out->talk = true;
            out->has_talk = true;
        }
        if (out->face[0] != '\0') {
            str_to_lower(out->face);
        }
        break;
    case FACE_CMD_SD:
        if (out->action[0] == '\0') {
            snprintf(out->action, sizeof(out->action), "status");
        }
        str_to_lower(out->action);
        break;
    case FACE_CMD_ANIMATE:
        if (out->face[0] == '\0') {
            set_error(out, "missing animation name");
            return -1;
        }
        str_to_lower(out->face);
        if (!out->has_loops) {
            out->loops = -1; /* use animation's default_loops */
        }
        break;
    case FACE_CMD_PACK:
        if (out->action[0] == '\0') {
            snprintf(out->action, sizeof(out->action), "info");
        }
        str_to_lower(out->action);
        break;
    case FACE_CMD_ACTIVITY:
        if (out->state[0] == '\0' && out->face[0] != '\0') {
            snprintf(out->state, sizeof(out->state), "%s", out->face);
        }
        if (out->state[0] == '\0') {
            set_error(out, "missing activity state");
            return -1;
        }
        str_to_lower(out->state);
        if (out->source[0] == '\0') {
            snprintf(out->source, sizeof(out->source), "default");
        }
        if (!out->has_priority) out->priority = 50;
        if (!out->has_ttl_ms) out->ttl_ms = has_ms ? out->ms : 30000u;
        break;
    case FACE_CMD_PERFORM:
        if (out->source[0] == '\0') {
            snprintf(out->source, sizeof(out->source), "default");
        }
        if (!out->has_priority) out->priority = 60;
        if (!out->has_ttl_ms) out->ttl_ms = has_ms ? out->ms : 5000u;
        if (out->face[0] != '\0') str_to_lower(out->face);
        if (out->anim[0] != '\0') str_to_lower(out->anim);
        break;
    case FACE_CMD_PERSONALITY:
        if (out->profile[0] != '\0') {
            str_to_lower(out->profile);
        } else if (out->face[0] != '\0') {
            snprintf(out->profile, sizeof(out->profile), "%s", out->face);
            str_to_lower(out->profile);
        }
        break;
    case FACE_CMD_AGENTS:
        if (out->action[0] == '\0') {
            snprintf(out->action, sizeof(out->action), "status");
        }
        str_to_lower(out->action);
        break;
    case FACE_CMD_PROMPT:
    case FACE_CMD_WIDGET:
        if (out->action[0] != '\0') {
            str_to_lower(out->action);
        }
        break;
    case FACE_CMD_DISPLAY_STREAM:
        if (out->action[0] == '\0') {
            snprintf(out->action, sizeof(out->action), "status");
        }
        str_to_lower(out->action);
        break;
    default:
        break;
    }
    return 0;
}

static int parse_json(const char *start, const char *end, face_cmd_t *out)
{
    jcur_t c = { start, end };
    char cmd_name[32] = { 0 };
    bool has_ms = false;
    bool has_hz = false;
    bool has_width = false;
    bool has_height = false;
    bool has_x = false;
    bool has_y = false;

    jskip_ws(&c);
    if (c.p >= c.end || *c.p != '{') {
        set_error(out, "expected JSON object");
        return -1;
    }
    c.p++;
    jskip_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        jskip_ws(&c);
        if (c.p != c.end) {
            set_error(out, "trailing characters after JSON object");
            return -1;
        }
        set_error(out, "missing cmd");
        return -1;
    }

    for (;;) {
        char key[32];
        if (jparse_string(&c, key, sizeof(key), NULL, NULL) != 0) {
            set_error(out, "invalid JSON key");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end || *c.p != ':') {
            set_error(out, "expected ':' in JSON object");
            return -1;
        }
        c.p++;
        jskip_ws(&c);
        if (c.p >= c.end) {
            set_error(out, "unexpected end of JSON");
            return -1;
        }

        if (strcmp(key, "id") == 0) {
            if (*c.p == '"') {
                if (jparse_string(&c, out->id_str, sizeof(out->id_str), NULL, NULL) != 0) {
                    set_error(out, "invalid id string");
                    return -1;
                }
                out->has_id = true;
                out->id_is_string = true;
            } else if (*c.p == '-' || isdigit((unsigned char)*c.p)) {
                int64_t id_val = 0;
                if (jparse_number(&c, NULL, &id_val, NULL) != 0) {
                    set_error(out, "invalid id number");
                    return -1;
                }
                out->has_id = true;
                out->id_is_string = false;
                out->id_num = id_val;
            } else {
                if (jskip_value(&c, 1) != 0) {
                    set_error(out, "invalid id value");
                    return -1;
                }
            }
        } else if (strcmp(key, "cmd") == 0) {
            if (jparse_string(&c, cmd_name, sizeof(cmd_name), NULL, NULL) != 0) {
                set_error(out, "cmd must be a string");
                return -1;
            }
            out->kind = cmd_kind_from_name(cmd_name);
        } else if (strcmp(key, "face") == 0 || strcmp(key, "name") == 0) {
            if (jparse_string(&c, out->face, sizeof(out->face), NULL, NULL) != 0) {
                set_error(out, "face must be a string");
                return -1;
            }
        } else if (strcmp(key, "intensity") == 0) {
            double d = 1.0;
            if (jparse_number(&c, &d, NULL, NULL) != 0) {
                set_error(out, "intensity must be a number");
                return -1;
            }
            out->intensity = (float)d;
        } else if (strcmp(key, "ms") == 0 || strcmp(key, "hold_ms") == 0 ||
                   strcmp(key, "duration_ms") == 0) {
            int64_t n = 0;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "ms must be a number");
                return -1;
            }
            if (n < 0) {
                out->ms = 0u;
            } else if (n > 86400000LL) {
                out->ms = 86400000u;
            } else {
                out->ms = (uint32_t)n;
            }
            has_ms = true;
        } else if (strcmp(key, "x") == 0) {
            double d = 0.0;
            if (jparse_number(&c, &d, NULL, NULL) != 0) {
                set_error(out, "x must be a number");
                return -1;
            }
            out->x = (float)d;
            has_x = true;
        } else if (strcmp(key, "y") == 0) {
            double d = 0.0;
            if (jparse_number(&c, &d, NULL, NULL) != 0) {
                set_error(out, "y must be a number");
                return -1;
            }
            out->y = (float)d;
            has_y = true;
        } else if (strcmp(key, "level") == 0) {
            double d = 0.0;
            if (jparse_number(&c, &d, NULL, NULL) != 0) {
                set_error(out, "level must be a number");
                return -1;
            }
            out->level = (float)d;
        } else if (strcmp(key, "width") == 0) {
            int64_t n = 0;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "width must be a number");
                return -1;
            }
            out->width = (int)n;
            has_width = true;
        } else if (strcmp(key, "height") == 0) {
            int64_t n = 0;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "height must be a number");
                return -1;
            }
            out->height = (int)n;
            has_height = true;
        } else if (strcmp(key, "hz") == 0) {
            int64_t n = 0;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "hz must be a number");
                return -1;
            }
            out->hz = (int)n;
            has_hz = true;
        } else if (strcmp(key, "percent") == 0 || strcmp(key, "value") == 0) {
            int64_t n = 0;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "percent must be a number");
                return -1;
            }
            out->percent = (int)n;
            out->has_percent = true;
        } else if (strcmp(key, "enabled") == 0 || strcmp(key, "on") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "enabled must be a boolean");
                return -1;
            }
            out->enabled = b;
            out->has_enabled = true;
        } else if (strcmp(key, "chime") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "chime must be a boolean");
                return -1;
            }
            out->chime = b;
            out->has_chime = true;
        } else if (strcmp(key, "talk") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "talk must be a boolean");
                return -1;
            }
            out->talk = b;
            out->has_talk = true;
        } else if (strcmp(key, "text") == 0 || strcmp(key, "msg") == 0) {
            if (jparse_string(&c, out->text, sizeof(out->text), NULL, NULL) != 0) {
                set_error(out, "text must be a string");
                return -1;
            }
        } else if (strcmp(key, "style") == 0) {
            if (jparse_string(&c, out->style, sizeof(out->style), NULL, NULL) != 0) {
                set_error(out, "style must be a string");
                return -1;
            }
        } else if (strcmp(key, "action") == 0) {
            if (jparse_string(&c, out->action, sizeof(out->action), NULL, NULL) != 0) {
                set_error(out, "action must be a string");
                return -1;
            }
        } else if (strcmp(key, "path") == 0 || strcmp(key, "dir") == 0) {
            if (jparse_string(&c, out->path, sizeof(out->path), NULL, NULL) != 0) {
                set_error(out, "path must be a string");
                return -1;
            }
        } else if (strcmp(key, "loops") == 0) {
            int64_t n = 1;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "loops must be a number");
                return -1;
            }
            out->loops = (n < 0) ? -1 : (int)(n > 100 ? 100 : n);
            out->has_loops = true;
        } else if (strcmp(key, "tz") == 0 || strcmp(key, "timezone") == 0) {
            if (jparse_string(&c, out->tz, sizeof(out->tz), NULL, NULL) != 0) {
                set_error(out, "tz must be a string");
                return -1;
            }
        } else if (strcmp(key, "show") == 0 || strcmp(key, "overlay") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "show must be a boolean");
                return -1;
            }
            out->show_clock = b;
            out->has_show_clock = true;
        } else if (strcmp(key, "night_enabled") == 0 || strcmp(key, "night") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "night_enabled must be a boolean");
                return -1;
            }
            out->night_enabled = b;
            out->has_night_enabled = true;
        } else if (strcmp(key, "night_start") == 0) {
            int64_t n = 23;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "night_start must be a number");
                return -1;
            }
            out->night_start = (int)((n < 0) ? 0 : (n > 23 ? 23 : n));
            out->has_night_start = true;
        } else if (strcmp(key, "night_end") == 0) {
            int64_t n = 7;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "night_end must be a number");
                return -1;
            }
            out->night_end = (int)((n < 0) ? 0 : (n > 23 ? 23 : n));
            out->has_night_end = true;
        } else if (strcmp(key, "night_brightness") == 0) {
            int64_t n = 18;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "night_brightness must be a number");
                return -1;
            }
            out->night_brightness = (int)((n < 5) ? 5 : (n > 100 ? 100 : n));
            out->has_night_brightness = true;
        } else if (strcmp(key, "timeout_s") == 0 || strcmp(key, "timeout") == 0) {
            int64_t n = 300;
            if (jparse_number(&c, NULL, &n, NULL) != 0) {
                set_error(out, "timeout_s must be a number");
                return -1;
            }
            out->timeout_s = (n <= 0) ? 0u : (uint32_t)(n > 86400 ? 86400 : n);
            out->has_timeout_s = true;
        } else if (strcmp(key, "sleep") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "sleep must be a boolean");
                return -1;
            }
            out->sleep_now = b;
            out->has_sleep = true;
        } else if (strcmp(key, "wake") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "wake must be a boolean");
                return -1;
            }
            if (b) {
                out->sleep_now = false;
                out->has_sleep = true;
            }
        } else if (strcmp(key, "hud") == 0 || strcmp(key, "hud_open") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "hud must be a boolean");
                return -1;
            }
            out->hud_open = b;
            out->has_hud = true;
        } else if (strcmp(key, "token") == 0) {
            if (jparse_string(&c, out->token, sizeof(out->token), NULL, NULL) != 0) {
                set_error(out, "token must be a string");
                return -1;
            }
            out->has_token = true;
        } else if (strcmp(key, "source") == 0) {
            if (jparse_string(&c, out->source, sizeof(out->source), NULL, NULL) != 0) {
                set_error(out, "source must be a string");
                return -1;
            }
        } else if (strcmp(key, "state") == 0 || strcmp(key, "activity") == 0) {
            if (jparse_string(&c, out->state, sizeof(out->state), NULL, NULL) != 0) {
                set_error(out, "state must be a string");
                return -1;
            }
        } else if (strcmp(key, "anim") == 0 || strcmp(key, "animation") == 0) {
            if (jparse_string(&c, out->anim, sizeof(out->anim), NULL, NULL) != 0) {
                set_error(out, "anim must be a string");
                return -1;
            }
        } else if (strcmp(key, "profile") == 0 || strcmp(key, "personality") == 0) {
            if (jparse_string(&c, out->profile, sizeof(out->profile), NULL, NULL) != 0) {
                set_error(out, "profile must be a string");
                return -1;
            }
        } else if (strcmp(key, "detail") == 0) {
            if (jparse_string(&c, out->text, sizeof(out->text), NULL, NULL) != 0) {
                set_error(out, "detail must be a string");
                return -1;
            }
        } else if (strcmp(key, "priority") == 0) {
            int64_t n = 50;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f) {
                set_error(out, "priority must be an integer");
                return -1;
            }
            out->priority = (int)((n < 0) ? 0 : (n > 100 ? 100 : n));
            out->has_priority = true;
        } else if (strcmp(key, "ttl_ms") == 0 || strcmp(key, "ttl") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0) {
                set_error(out, "ttl_ms must be a non-negative integer");
                return -1;
            }
            out->ttl_ms = (n > 3600000) ? 3600000u : (uint32_t)n;
            out->has_ttl_ms = true;
        } else if (strcmp(key, "eye_contact") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "eye_contact must be a boolean");
                return -1;
            }
            out->eye_contact = b;
            out->has_eye_contact = true;
        } else if (strcmp(key, "pip") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_error(out, "pip must be a boolean");
                return -1;
            }
            out->pip = b;
            out->has_pip = true;
        } else if (strcmp(key, "look") == 0) {
            jskip_ws(&c);
            if (c.p >= c.end || *c.p != '[') {
                set_error(out, "look must be [x, y] array");
                return -1;
            }
            c.p++;
            double lx = 0.0, ly = 0.0;
            if (jparse_number(&c, &lx, NULL, NULL) != 0) {
                set_error(out, "look x must be a number");
                return -1;
            }
            jskip_ws(&c);
            if (c.p >= c.end || *c.p != ',') {
                set_error(out, "look expects [x, y]");
                return -1;
            }
            c.p++;
            if (jparse_number(&c, &ly, NULL, NULL) != 0) {
                set_error(out, "look y must be a number");
                return -1;
            }
            jskip_ws(&c);
            if (c.p >= c.end || *c.p != ']') {
                set_error(out, "unterminated look array");
                return -1;
            }
            c.p++;
            out->x = (float)lx;
            out->y = (float)ly;
            has_x = true;
            has_y = true;
        } else if (strcmp(key, "wav") == 0 || strcmp(key, "data") == 0) {
            const char *raw = NULL;
            size_t raw_len = 0;
            if (jparse_string(&c, NULL, 0, &raw, &raw_len) != 0) {
                set_error(out, "wav must be a base64 string");
                return -1;
            }
            out->wav_b64 = raw;
            out->wav_b64_len = raw_len;
        } else {
            if (jskip_value(&c, 1) != 0) {
                set_error(out, "malformed JSON value");
                return -1;
            }
        }

        jskip_ws(&c);
        if (c.p >= c.end) {
            set_error(out, "unterminated JSON object");
            return -1;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') {
            set_error(out, "expected ',' or '}' in JSON object");
            return -1;
        }
        c.p++;
    }

    jskip_ws(&c);
    if (c.p != c.end) {
        set_error(out, "trailing characters after JSON object");
        return -1;
    }

    if (has_x || has_y) {
        out->has_xy = true;
    }
    return finalize_cmd(out, has_ms, has_hz, has_width, has_height);
}

static int parse_plain(const char *start, const char *end, face_cmd_t *out)
{
    char buf[256];
    const size_t n = (size_t)(end - start);
    if (n >= sizeof(buf)) {
        set_error(out, "plain command too long");
        return -1;
    }
    memcpy(buf, start, n);
    buf[n] = '\0';

    char *argv[8];
    int argc = 0;
    for (char *p = buf; *p != '\0' && argc < 8; ) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        argv[argc++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p != '\0') {
            *p++ = '\0';
        }
    }
    if (argc == 0) {
        set_error(out, "empty command");
        return -1;
    }

    const face_cmd_kind_t k = cmd_kind_from_name(argv[0]);
    bool has_ms = false, has_hz = false, has_width = false, has_height = false;

    if (argc == 1) {
        if (k == FACE_CMD_EXPRESS || k == FACE_CMD_MOOD || k == FACE_CMD_CHIME ||
            k == FACE_CMD_VOLUME || k == FACE_CMD_BRIGHTNESS || k == FACE_CMD_PLAY ||
            k == FACE_CMD_ANIMATE) {
            out->kind = k;
            return finalize_cmd(out, has_ms, has_hz, has_width, has_height);
        }
        if (k != FACE_CMD_INVALID) {
            out->kind = k;
            if (str_eq_ci(argv[0], "sleep")) {
                out->has_sleep = true;
                out->sleep_now = true;
            } else if (str_eq_ci(argv[0], "wake")) {
                out->has_sleep = true;
                out->sleep_now = false;
            }
            return finalize_cmd(out, has_ms, has_hz, has_width, has_height);
        }
        /* Single unknown word: treat as shorthand expression name. */
        out->kind = FACE_CMD_EXPRESS;
        snprintf(out->face, sizeof(out->face), "%s", argv[0]);
        return finalize_cmd(out, has_ms, has_hz, has_width, has_height);
    }

    out->kind = k;
    switch (k) {
    case FACE_CMD_EXPRESS:
        snprintf(out->face, sizeof(out->face), "%s", argv[1]);
        if (argc > 2) out->intensity = (float)atof(argv[2]);
        if (argc > 3) {
            const long v = atol(argv[3]);
            out->ms = (v < 0) ? 0u : (uint32_t)v;
            has_ms = true;
        }
        break;
    case FACE_CMD_MOOD:
    case FACE_CMD_CHIME:
        snprintf(out->face, sizeof(out->face), "%s", argv[1]);
        break;
    case FACE_CMD_LOOK:
        out->x = (float)atof(argv[1]);
        out->y = (argc > 2) ? (float)atof(argv[2]) : 0.0f;
        out->has_xy = true;
        break;
    case FACE_CMD_TALK:
        out->level = (float)atof(argv[1]);
        break;
    case FACE_CMD_MIRROR:
        if (str_eq_ci(argv[1], "on") || strcmp(argv[1], "1") == 0 || str_eq_ci(argv[1], "true")) {
            out->has_enabled = true;
            out->enabled = true;
        } else if (str_eq_ci(argv[1], "off") || strcmp(argv[1], "0") == 0 || str_eq_ci(argv[1], "false")) {
            out->has_enabled = true;
            out->enabled = false;
        } else {
            set_error(out, "mirror expects on or off");
            return -1;
        }
        break;
    case FACE_CMD_SOUND:
        if (str_eq_ci(argv[1], "on") || strcmp(argv[1], "1") == 0 || str_eq_ci(argv[1], "true")) {
            out->has_enabled = true;
            out->enabled = true;
        } else if (str_eq_ci(argv[1], "off") || strcmp(argv[1], "0") == 0 || str_eq_ci(argv[1], "false")) {
            out->has_enabled = true;
            out->enabled = false;
        } else {
            set_error(out, "sound expects on or off");
            return -1;
        }
        break;
    case FACE_CMD_TONE:
        out->hz = atoi(argv[1]);
        has_hz = true;
        if (argc > 2) {
            const long v = atol(argv[2]);
            out->ms = (v < 0) ? 0u : (uint32_t)v;
            has_ms = true;
        }
        break;
    case FACE_CMD_VOLUME:
    case FACE_CMD_BRIGHTNESS:
        out->percent = atoi(argv[1]);
        out->has_percent = true;
        break;
    case FACE_CMD_MIC: {
        const long v = atol(argv[1]);
        out->ms = (v < 0) ? 0u : (uint32_t)v;
        has_ms = true;
        break;
    }
    case FACE_CMD_SNAPSHOT:
        out->width = atoi(argv[1]);
        has_width = true;
        if (argc > 2) {
            out->height = atoi(argv[2]);
            has_height = true;
        }
        break;
    case FACE_CMD_POKE:
        out->x = (float)atof(argv[1]);
        out->y = (argc > 2) ? (float)atof(argv[2]) : 0.0f;
        out->has_xy = true;
        break;
    case FACE_CMD_SAY: {
        const char *ws = start;
        while (ws < end && !isspace((unsigned char)*ws)) ws++;
        while (ws < end && isspace((unsigned char)*ws)) ws++;
        const size_t tlen = utf8_safe_prefix_len(ws, (size_t)(end - ws), sizeof(out->text) - 1);
        memcpy(out->text, ws, tlen);
        out->text[tlen] = '\0';
        break;
    }
    case FACE_CMD_SD:
        snprintf(out->action, sizeof(out->action), "%s", argv[1]);
        if (argc > 2) {
            snprintf(out->path, sizeof(out->path), "%s", argv[2]);
        }
        break;
    case FACE_CMD_ANIMATE:
        snprintf(out->face, sizeof(out->face), "%s", argv[1]);
        if (argc > 2) {
            out->loops = atoi(argv[2]);
            out->has_loops = true;
        }
        break;
    case FACE_CMD_PACK:
        snprintf(out->action, sizeof(out->action), "%s", argv[1]);
        break;
    case FACE_CMD_VISION:
        if (str_eq_ci(argv[1], "on") || strcmp(argv[1], "1") == 0 || str_eq_ci(argv[1], "true")) {
            out->has_enabled = true;
            out->enabled = true;
        } else if (str_eq_ci(argv[1], "off") || strcmp(argv[1], "0") == 0 || str_eq_ci(argv[1], "false")) {
            out->has_enabled = true;
            out->enabled = false;
        } else if (str_eq_ci(argv[1], "status")) {
            snprintf(out->action, sizeof(out->action), "status");
        } else {
            set_error(out, "vision expects on, off, or status");
            return -1;
        }
        break;
    case FACE_CMD_PERSONALITY:
        snprintf(out->profile, sizeof(out->profile), "%s", argv[1]);
        break;
    case FACE_CMD_AGENTS:
        snprintf(out->action, sizeof(out->action), "%s", argv[1]);
        if (argc > 2) snprintf(out->source, sizeof(out->source), "%s", argv[2]);
        break;
    case FACE_CMD_PROMPT:
    case FACE_CMD_WIDGET:
    case FACE_CMD_DISPLAY_STREAM:
        snprintf(out->action, sizeof(out->action), "%s", argv[1]);
        break;
    case FACE_CMD_ACTIVITY:
        snprintf(out->state, sizeof(out->state), "%s", argv[1]);
        if (argc > 2) snprintf(out->source, sizeof(out->source), "%s", argv[2]);
        if (argc > 3) {
            out->priority = atoi(argv[3]);
            out->has_priority = true;
        }
        break;
    case FACE_CMD_SCREEN:
        if (str_eq_ci(argv[0], "hud")) {
            out->has_hud = true;
            out->hud_open = (str_eq_ci(argv[1], "on") || strcmp(argv[1], "1") == 0 ||
                             str_eq_ci(argv[1], "open") || str_eq_ci(argv[1], "true"));
        } else if (str_eq_ci(argv[0], "timeout")) {
            out->has_timeout_s = true;
            if (str_eq_ci(argv[1], "off") || strcmp(argv[1], "0") == 0) {
                out->timeout_s = 0u;
            } else {
                const long v = atol(argv[1]);
                out->timeout_s = (v <= 0) ? 0u : (uint32_t)(v > 86400 ? 86400 : v);
            }
        }
        break;
    default:
        set_error(out, "unknown command");
        return -1;
    }

    return finalize_cmd(out, has_ms, has_hz, has_width, has_height);
}

int face_proto_parse(const char *line, size_t len, face_cmd_t *out)
{
    if (out == NULL) {
        return -1;
    }
    init_cmd_defaults(out);
    if (line == NULL) {
        set_error(out, "empty command");
        return -1;
    }
    const char *start = line;
    const char *end = line + len;
    while (start < end && isspace((unsigned char)*start)) {
        start++;
    }
    while (end > start && isspace((unsigned char)end[-1])) {
        end--;
    }
    if (start == end) {
        set_error(out, "empty command");
        return -1;
    }
    if (*start == '{') {
        return parse_json(start, end, out);
    }
    return parse_plain(start, end, out);
}

size_t face_proto_json_escape(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return 0;
    }
    size_t w = 0;
    if (src == NULL) {
        dst[0] = '\0';
        return 0;
    }
    for (const char *p = src; *p != '\0'; p++) {
        const unsigned char c = (unsigned char)*p;
        const char *esc = NULL;
        switch (c) {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\b': esc = "\\b"; break;
        case '\f': esc = "\\f"; break;
        case '\n': esc = "\\n"; break;
        case '\r': esc = "\\r"; break;
        case '\t': esc = "\\t"; break;
        default: break;
        }
        if (esc != NULL) {
            if (w + 2 >= cap) break;
            dst[w++] = esc[0];
            dst[w++] = esc[1];
        } else if (c < 0x20) {
            if (w + 6 >= cap) break;
            w += (size_t)snprintf(dst + w, cap - w, "\\u%04x", (unsigned)c);
        } else if (c >= 0x80u) {
            const size_t rem = strlen(p);
            const size_t seq_len = utf8_valid_seq_len(p, rem);
            if (seq_len >= 2) {
                if (w + seq_len >= cap) break;
                memcpy(dst + w, p, seq_len);
                w += seq_len;
                p += seq_len - 1;
            }
        } else {
            if (w + 1 >= cap) break;
            dst[w++] = (char)c;
        }
    }
    dst[w] = '\0';
    return w;
}

size_t face_proto_prefix(char *buf, size_t cap, const face_cmd_t *cmd, bool ok)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    int n = 0;
    if (cmd != NULL && cmd->has_id) {
        if (cmd->id_is_string) {
            char esc[128];
            face_proto_json_escape(esc, sizeof(esc), cmd->id_str);
            n = snprintf(buf, cap, "{\"id\":\"%s\",\"ok\":%s", esc, ok ? "true" : "false");
        } else {
            n = snprintf(buf, cap, "{\"id\":%" PRId64 ",\"ok\":%s", cmd->id_num, ok ? "true" : "false");
        }
    } else {
        n = snprintf(buf, cap, "{\"ok\":%s", ok ? "true" : "false");
    }
    if (n < 0) return 0;
    return ((size_t)n < cap) ? (size_t)n : cap - 1;
}

size_t face_proto_error(char *buf, size_t cap, const face_cmd_t *cmd, const char *message)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    size_t w = face_proto_prefix(buf, cap, cmd, false);
    if (w + 1 >= cap) return w;
    char esc[192];
    face_proto_json_escape(esc, sizeof(esc), message ? message : "error");
    const int n = snprintf(buf + w, cap - w, ",\"error\":\"%s\"}\n", esc);
    if (n < 0) return w;
    return (w + (size_t)n < cap) ? w + (size_t)n : cap - 1;
}

size_t face_proto_touch_event(char *buf, size_t cap, int x, int y, int count)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    const int n = snprintf(buf, cap, "{\"event\":\"touch\",\"x\":%d,\"y\":%d,\"count\":%d}\n", x, y, count);
    if (n < 0) return 0;
    return ((size_t)n < cap) ? (size_t)n : cap - 1;
}

size_t face_proto_touch_event_zoned(char *buf, size_t cap, int x, int y, int count, const char *zone)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    if (zone == NULL || zone[0] == '\0') {
        return face_proto_touch_event(buf, cap, x, y, count);
    }
    char esc[48];
    face_proto_json_escape(esc, sizeof(esc), zone);
    const int n = snprintf(buf, cap, "{\"event\":\"touch\",\"x\":%d,\"y\":%d,\"count\":%d,\"zone\":\"%s\"}\n",
                           x, y, count, esc);
    if (n < 0) return 0;
    return ((size_t)n < cap) ? (size_t)n : cap - 1;
}

size_t face_proto_media_event(char *buf, size_t cap, const char *reason)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    char esc[48];
    face_proto_json_escape(esc, sizeof(esc), reason ? reason : "done");
    const int n = snprintf(buf, cap, "{\"event\":\"media_done\",\"reason\":\"%s\"}\n", esc);
    if (n < 0) return 0;
    return ((size_t)n < cap) ? (size_t)n : cap - 1;
}

size_t face_proto_prompt_reply_event(char *buf, size_t cap, const char *prompt_id,
                                     const char *button_id, const char *label)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    char esc_pid[64], esc_bid[48], esc_lbl[64];
    face_proto_json_escape(esc_pid, sizeof(esc_pid), prompt_id ? prompt_id : "");
    face_proto_json_escape(esc_bid, sizeof(esc_bid), button_id ? button_id : "");
    face_proto_json_escape(esc_lbl, sizeof(esc_lbl), label ? label : "");
    const int n = snprintf(buf, cap,
                           "{\"event\":\"prompt_reply\",\"id\":\"%s\",\"button\":\"%s\",\"label\":\"%s\"}\n",
                           esc_pid, esc_bid, esc_lbl);
    if (n < 0) return 0;
    return ((size_t)n < cap) ? (size_t)n : cap - 1;
}

static void set_err_buf(char *err, size_t cap, const char *msg)
{
    if (err != NULL && cap > 0) {
        snprintf(err, cap, "%s", msg ? msg : "invalid JSON");
    }
}

int face_proto_parse_settings(const char *json, size_t len, face_settings_patch_t *out,
                              char *err, size_t err_cap)
{
    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (json == NULL || len == 0) {
        set_err_buf(err, err_cap, "empty body");
        return -1;
    }
    jcur_t c = { json, json + len };
    jskip_ws(&c);
    if (c.p >= c.end || *c.p != '{') {
        set_err_buf(err, err_cap, "expected JSON object");
        return -1;
    }
    c.p++;
    jskip_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        jskip_ws(&c);
        if (c.p != c.end) {
            set_err_buf(err, err_cap, "trailing characters");
            return -1;
        }
        return 0;
    }
    for (;;) {
        char key[32];
        if (jparse_string(&c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid key");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end || *c.p != ':') {
            set_err_buf(err, err_cap, "expected ':'");
            return -1;
        }
        c.p++;
        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unexpected end");
            return -1;
        }

        if (strcmp(key, "brightness") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 5 || n > 100) {
                set_err_buf(err, err_cap, "brightness must be integer 5..100");
                return -1;
            }
            out->brightness = (int)n;
            out->has_brightness = true;
        } else if (strcmp(key, "volume") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 100) {
                set_err_buf(err, err_cap, "volume must be integer 0..100");
                return -1;
            }
            out->volume = (int)n;
            out->has_volume = true;
        } else if (strcmp(key, "timeout_s") == 0 || strcmp(key, "timeout") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 86400) {
                set_err_buf(err, err_cap, "timeout_s must be integer 0..86400");
                return -1;
            }
            out->timeout_s = (uint32_t)n;
            out->has_timeout_s = true;
        } else if (strcmp(key, "sound") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "sound must be boolean");
                return -1;
            }
            out->sound = b;
            out->has_sound = true;
        } else if (strcmp(key, "hud") == 0 || strcmp(key, "hud_open") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "hud must be boolean");
                return -1;
            }
            out->hud_open = b;
            out->has_hud = true;
        } else if (strcmp(key, "sleep") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "sleep must be boolean");
                return -1;
            }
            out->sleep_now = b;
            out->has_sleep = true;
        } else if (strcmp(key, "wake") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "wake must be boolean");
                return -1;
            }
            out->wake_now = b;
            out->has_wake = true;
        } else {
            if (jskip_value(&c, 1) != 0) {
                set_err_buf(err, err_cap, "malformed value");
                return -1;
            }
        }

        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unterminated object");
            return -1;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}'");
            return -1;
        }
        c.p++;
    }
    jskip_ws(&c);
    if (c.p != c.end) {
        set_err_buf(err, err_cap, "trailing characters");
        return -1;
    }
    return 0;
}

int face_proto_parse_mirror(const char *json, size_t len, bool *has_enabled,
                            bool *enabled, char *err, size_t err_cap)
{
    if (has_enabled == NULL || enabled == NULL) {
        return -1;
    }
    *has_enabled = false;
    *enabled = false;
    if (json == NULL || len == 0) {
        return 0;
    }
    jcur_t c = { json, json + len };
    jskip_ws(&c);
    if (c.p == c.end) {
        return 0;
    }
    if (*c.p != '{') {
        set_err_buf(err, err_cap, "expected JSON object");
        return -1;
    }
    c.p++;
    jskip_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        jskip_ws(&c);
        if (c.p != c.end) {
            set_err_buf(err, err_cap, "trailing characters");
            return -1;
        }
        return 0;
    }
    for (;;) {
        char key[32];
        if (jparse_string(&c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid key");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end || *c.p != ':') {
            set_err_buf(err, err_cap, "expected ':'");
            return -1;
        }
        c.p++;
        jskip_ws(&c);
        if (strcmp(key, "enabled") == 0 || strcmp(key, "on") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "enabled must be boolean");
                return -1;
            }
            *has_enabled = true;
            *enabled = b;
        } else {
            set_err_buf(err, err_cap, "unexpected field");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unterminated object");
            return -1;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}'");
            return -1;
        }
        c.p++;
    }
    jskip_ws(&c);
    if (c.p != c.end) {
        set_err_buf(err, err_cap, "trailing characters");
        return -1;
    }
    return 0;
}

int face_proto_parse_clock(const char *json, size_t len, face_cmd_t *out,
                           char *err, size_t err_cap)
{
    if (out == NULL) {
        return -1;
    }
    init_cmd_defaults(out);
    out->kind = FACE_CMD_CLOCK;
    if (json == NULL || len == 0) {
        set_err_buf(err, err_cap, "empty body");
        return -1;
    }
    jcur_t c = { json, json + len };
    jskip_ws(&c);
    if (c.p >= c.end || *c.p != '{') {
        set_err_buf(err, err_cap, "expected JSON object");
        return -1;
    }
    c.p++;
    jskip_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        jskip_ws(&c);
        if (c.p != c.end) {
            set_err_buf(err, err_cap, "trailing characters");
            return -1;
        }
        return 0;
    }
    for (;;) {
        char key[32];
        if (jparse_string(&c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid key");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end || *c.p != ':') {
            set_err_buf(err, err_cap, "expected ':'");
            return -1;
        }
        c.p++;
        jskip_ws(&c);
        if (strcmp(key, "cmd") == 0) {
            char cmd_name[32];
            if (jparse_string(&c, cmd_name, sizeof(cmd_name), NULL, NULL) != 0 ||
                cmd_kind_from_name(cmd_name) != FACE_CMD_CLOCK) {
                set_err_buf(err, err_cap, "only cmd=clock is allowed");
                return -1;
            }
        } else if (strcmp(key, "tz") == 0 || strcmp(key, "timezone") == 0) {
            if (jparse_string(&c, out->tz, sizeof(out->tz), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "tz must be string");
                return -1;
            }
        } else if (strcmp(key, "overlay") == 0 || strcmp(key, "show") == 0 ||
                   strcmp(key, "show_clock") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "overlay must be boolean");
                return -1;
            }
            out->show_clock = b;
            out->has_show_clock = true;
        } else if (strcmp(key, "night_enabled") == 0 || strcmp(key, "night") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "night_enabled must be boolean");
                return -1;
            }
            out->night_enabled = b;
            out->has_night_enabled = true;
        } else if (strcmp(key, "night_start") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 23) {
                set_err_buf(err, err_cap, "night_start must be integer 0..23");
                return -1;
            }
            out->night_start = (int)n;
            out->has_night_start = true;
        } else if (strcmp(key, "night_end") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 23) {
                set_err_buf(err, err_cap, "night_end must be integer 0..23");
                return -1;
            }
            out->night_end = (int)n;
            out->has_night_end = true;
        } else if (strcmp(key, "night_brightness") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 5 || n > 100) {
                set_err_buf(err, err_cap, "night_brightness must be integer 5..100");
                return -1;
            }
            out->night_brightness = (int)n;
            out->has_night_brightness = true;
        } else {
            if (jskip_value(&c, 1) != 0) {
                set_err_buf(err, err_cap, "malformed value");
                return -1;
            }
        }
        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unterminated object");
            return -1;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}'");
            return -1;
        }
        c.p++;
    }
    jskip_ws(&c);
    if (c.p != c.end) {
        set_err_buf(err, err_cap, "trailing characters");
        return -1;
    }
    return 0;
}

static uint16_t vcaf_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t vcaf_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int face_proto_validate_vcaf_header(const uint8_t *data, size_t len,
                                    int *w_out, int *h_out, int *count_out)
{
    if (data == NULL || len < 12 || memcmp(data, "VCAF", 4) != 0) {
        return -1;
    }
    const int w = (int)vcaf_le16(data + 4);
    const int h = (int)vcaf_le16(data + 6);
    const int count = (int)vcaf_le16(data + 8);
    if (w <= 0 || h <= 0 || w > 1024 || h > 600 || count <= 0 || count > 400) {
        return -1;
    }
    const size_t table_end = 12u + (size_t)count * 12u;
    if (table_end > len) {
        return -1;
    }
    for (int i = 0; i < count; i++) {
        const uint8_t *e = data + 12u + (size_t)i * 12u;
        const uint32_t off = vcaf_le32(e);
        const uint32_t flen = vcaf_le32(e + 4);
        /* Subtraction-based check: safe against 32-bit off + flen wraparound. */
        if (flen == 0u || (size_t)off < table_end || (size_t)off > len ||
            (size_t)flen > len - (size_t)off) {
            return -1;
        }
    }
    if (w_out) *w_out = w;
    if (h_out) *h_out = h;
    if (count_out) *count_out = count;
    return 0;
}

int face_proto_parse_vision(const char *json, size_t len,
                            bool *has_enabled, bool *enabled,
                            bool *has_eye_contact, bool *eye_contact,
                            char *err, size_t err_cap)
{
    if (has_enabled == NULL || enabled == NULL ||
        has_eye_contact == NULL || eye_contact == NULL) {
        return -1;
    }
    *has_enabled = false;
    *enabled = false;
    *has_eye_contact = false;
    *eye_contact = false;
    if (json == NULL || len == 0) {
        return 0;
    }
    jcur_t c = { json, json + len };
    jskip_ws(&c);
    if (c.p == c.end) {
        return 0;
    }
    if (*c.p != '{') {
        set_err_buf(err, err_cap, "expected JSON object");
        return -1;
    }
    c.p++;
    jskip_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        jskip_ws(&c);
        if (c.p != c.end) {
            set_err_buf(err, err_cap, "trailing characters");
            return -1;
        }
        return 0;
    }
    for (;;) {
        char key[32];
        if (jparse_string(&c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid key");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end || *c.p != ':') {
            set_err_buf(err, err_cap, "expected ':'");
            return -1;
        }
        c.p++;
        jskip_ws(&c);
        if (strcmp(key, "enabled") == 0 || strcmp(key, "on") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "enabled must be boolean");
                return -1;
            }
            *has_enabled = true;
            *enabled = b;
        } else if (strcmp(key, "eye_contact") == 0) {
            bool b = false;
            if (jparse_bool(&c, &b) != 0) {
                set_err_buf(err, err_cap, "eye_contact must be boolean");
                return -1;
            }
            *has_eye_contact = true;
            *eye_contact = b;
        } else {
            set_err_buf(err, err_cap, "unexpected field");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unterminated object");
            return -1;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}'");
            return -1;
        }
        c.p++;
    }
    jskip_ws(&c);
    if (c.p != c.end) {
        set_err_buf(err, err_cap, "trailing characters");
        return -1;
    }
    return 0;
}

int face_proto_parse_agent(const char *json, size_t len, face_cmd_t *out,
                           char *err, size_t err_cap)
{
    if (out == NULL) {
        return -1;
    }
    if (face_proto_parse(json, len, out) != 0) {
        set_err_buf(err, err_cap, out->error);
        return -1;
    }
    if (out->kind != FACE_CMD_ACTIVITY &&
        out->kind != FACE_CMD_PERFORM &&
        out->kind != FACE_CMD_PERSONALITY &&
        out->kind != FACE_CMD_AGENTS) {
        set_err_buf(err, err_cap, "only activity/perform/personality/agents allowed");
        return -1;
    }
    return 0;
}

static int jparse_prompt_button(jcur_t *c, face_prompt_button_spec_t *btn,
                                char *err, size_t err_cap)
{
    memset(btn, 0, sizeof(*btn));
    snprintf(btn->style, sizeof(btn->style), "neutral");
    bool has_id = false;
    bool has_label = false;

    jskip_ws(c);
    if (c->p >= c->end || *c->p != '{') {
        set_err_buf(err, err_cap, "button must be a JSON object");
        return -1;
    }
    c->p++;
    jskip_ws(c);
    if (c->p < c->end && *c->p == '}') {
        set_err_buf(err, err_cap, "button missing label");
        return -1;
    }

    for (;;) {
        char key[32];
        if (jparse_string(c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid button key");
            return -1;
        }
        jskip_ws(c);
        if (c->p >= c->end || *c->p != ':') {
            set_err_buf(err, err_cap, "expected ':' in button");
            return -1;
        }
        c->p++;
        jskip_ws(c);
        if (c->p >= c->end) {
            set_err_buf(err, err_cap, "unexpected end in button");
            return -1;
        }

        if (strcmp(key, "id") == 0) {
            if (jparse_string(c, btn->id, sizeof(btn->id), NULL, NULL) != 0 || btn->id[0] == '\0') {
                set_err_buf(err, err_cap, "button id must be non-empty string");
                return -1;
            }
            has_id = true;
        } else if (strcmp(key, "label") == 0) {
            if (jparse_string(c, btn->label, sizeof(btn->label), NULL, NULL) != 0 || btn->label[0] == '\0') {
                set_err_buf(err, err_cap, "button label must be non-empty string");
                return -1;
            }
            has_label = true;
        } else if (strcmp(key, "style") == 0) {
            char st[24];
            if (jparse_string(c, st, sizeof(st), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "button style must be string");
                return -1;
            }
            str_to_lower(st);
            const char *norm = NULL;
            if (strcmp(st, "primary") == 0) norm = "primary";
            else if (strcmp(st, "danger") == 0) norm = "danger";
            else if (strcmp(st, "neutral") == 0 || strcmp(st, "secondary") == 0) norm = "neutral";
            else if (strcmp(st, "success") == 0) norm = "success";
            else {
                set_err_buf(err, err_cap, "button style must be primary/danger/neutral/success");
                return -1;
            }
            snprintf(btn->style, sizeof(btn->style), "%s", norm);
        } else {
            if (jskip_value(c, 2) != 0) {
                set_err_buf(err, err_cap, "malformed button field");
                return -1;
            }
        }

        jskip_ws(c);
        if (c->p >= c->end) {
            set_err_buf(err, err_cap, "unterminated button object");
            return -1;
        }
        if (*c->p == '}') {
            c->p++;
            break;
        }
        if (*c->p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}' in button");
            return -1;
        }
        c->p++;
    }

    if (!has_label) {
        set_err_buf(err, err_cap, "button missing label");
        return -1;
    }
    if (!has_id) {
        const size_t n = utf8_safe_prefix_len(btn->label, strlen(btn->label), sizeof(btn->id) - 1);
        memcpy(btn->id, btn->label, n);
        btn->id[n] = '\0';
        str_to_lower(btn->id);
    }
    return 0;
}

int face_proto_parse_prompt(const char *json, size_t len, face_prompt_spec_t *out,
                            char *err, size_t err_cap)
{
    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (json == NULL || len == 0) {
        set_err_buf(err, err_cap, "empty body");
        return -1;
    }

    jcur_t c = { json, json + len };
    jskip_ws(&c);
    if (c.p >= c.end || *c.p != '{') {
        set_err_buf(err, err_cap, "expected JSON object");
        return -1;
    }
    c.p++;
    jskip_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        set_err_buf(err, err_cap, "missing title and buttons");
        return -1;
    }

    bool has_buttons = false;
    bool has_prompt_id = false;
    bool has_fallback_id = false;
    char fallback_id[sizeof(out->id)] = { 0 };
    for (;;) {
        char key[32];
        if (jparse_string(&c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid key");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end || *c.p != ':') {
            set_err_buf(err, err_cap, "expected ':'");
            return -1;
        }
        c.p++;
        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unexpected end");
            return -1;
        }

        if (strcmp(key, "cmd") == 0) {
            char cname[32];
            if (jparse_string(&c, cname, sizeof(cname), NULL, NULL) != 0 ||
                cmd_kind_from_name(cname) != FACE_CMD_PROMPT) {
                set_err_buf(err, err_cap, "only cmd=prompt is allowed");
                return -1;
            }
        } else if (strcmp(key, "prompt_id") == 0) {
            if (jparse_string(&c, out->id, sizeof(out->id), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "prompt_id must be string");
                return -1;
            }
            has_prompt_id = true;
        } else if (strcmp(key, "id") == 0) {
            if (*c.p == '"') {
                if (jparse_string(&c, fallback_id, sizeof(fallback_id), NULL, NULL) != 0) {
                    set_err_buf(err, err_cap, "invalid id string");
                    return -1;
                }
                has_fallback_id = true;
            } else if (*c.p == '-' || isdigit((unsigned char)*c.p)) {
                double id_num = 0.0;
                if (jparse_number(&c, &id_num, NULL, NULL) != 0) {
                    set_err_buf(err, err_cap, "invalid id number");
                    return -1;
                }
                (void)id_num;
                has_fallback_id = false;
            } else {
                set_err_buf(err, err_cap, "id must be string or number");
                return -1;
            }
        } else if (strcmp(key, "title") == 0) {
            if (jparse_string(&c, out->title, sizeof(out->title), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "title must be string");
                return -1;
            }
        } else if (strcmp(key, "body") == 0) {
            if (jparse_string(&c, out->body, sizeof(out->body), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "body must be string");
                return -1;
            }
        } else if (strcmp(key, "timeout_ms") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 600000) {
                set_err_buf(err, err_cap, "timeout_ms must be integer 0..600000");
                return -1;
            }
            out->timeout_ms = (uint32_t)n;
            out->has_timeout_ms = true;
        } else if (strcmp(key, "buttons") == 0) {
            if (*c.p != '[') {
                set_err_buf(err, err_cap, "buttons must be an array");
                return -1;
            }
            c.p++;
            jskip_ws(&c);
            out->button_count = 0;
            has_buttons = true;
            if (c.p < c.end && *c.p == ']') {
                set_err_buf(err, err_cap, "buttons must have 1..4 items");
                return -1;
            }
            for (;;) {
                if (out->button_count >= FACE_PROTO_MAX_PROMPT_BUTTONS) {
                    set_err_buf(err, err_cap, "at most 4 buttons allowed");
                    return -1;
                }
                if (jparse_prompt_button(&c, &out->buttons[out->button_count], err, err_cap) != 0) {
                    return -1;
                }
                out->button_count++;
                jskip_ws(&c);
                if (c.p >= c.end) {
                    set_err_buf(err, err_cap, "unterminated buttons array");
                    return -1;
                }
                if (*c.p == ']') {
                    c.p++;
                    break;
                }
                if (*c.p != ',') {
                    set_err_buf(err, err_cap, "expected ',' or ']' in buttons");
                    return -1;
                }
                c.p++;
            }
        } else {
            if (jskip_value(&c, 1) != 0) {
                set_err_buf(err, err_cap, "malformed value");
                return -1;
            }
        }

        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unterminated object");
            return -1;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}'");
            return -1;
        }
        c.p++;
    }

    jskip_ws(&c);
    if (c.p != c.end) {
        set_err_buf(err, err_cap, "trailing characters");
        return -1;
    }
    if (out->title[0] == '\0') {
        set_err_buf(err, err_cap, "missing title");
        return -1;
    }
    if (!has_buttons || out->button_count < 1) {
        set_err_buf(err, err_cap, "buttons must have 1..4 items");
        return -1;
    }
    if (!has_prompt_id && has_fallback_id) {
        memcpy(out->id, fallback_id, sizeof(out->id));
    }
    return 0;
}

static int jparse_widget_item(jcur_t *c, face_widget_item_spec_t *item,
                              char *err, size_t err_cap)
{
    memset(item, 0, sizeof(*item));
    bool has_label = false;

    jskip_ws(c);
    if (c->p >= c->end || *c->p != '{') {
        set_err_buf(err, err_cap, "item must be a JSON object");
        return -1;
    }
    c->p++;
    jskip_ws(c);
    if (c->p < c->end && *c->p == '}') {
        set_err_buf(err, err_cap, "item missing label");
        return -1;
    }

    for (;;) {
        char key[32];
        if (jparse_string(c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid item key");
            return -1;
        }
        jskip_ws(c);
        if (c->p >= c->end || *c->p != ':') {
            set_err_buf(err, err_cap, "expected ':' in item");
            return -1;
        }
        c->p++;
        jskip_ws(c);
        if (c->p >= c->end) {
            set_err_buf(err, err_cap, "unexpected end in item");
            return -1;
        }

        if (strcmp(key, "label") == 0) {
            if (jparse_string(c, item->label, sizeof(item->label), NULL, NULL) != 0 ||
                item->label[0] == '\0') {
                set_err_buf(err, err_cap, "item label must be non-empty string");
                return -1;
            }
            has_label = true;
        } else if (strcmp(key, "value") == 0) {
            if (jparse_string(c, item->value, sizeof(item->value), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "item value must be string");
                return -1;
            }
        } else if (strcmp(key, "status") == 0) {
            if (*c->p == '"') {
                char st[24];
                if (jparse_string(c, st, sizeof(st), NULL, NULL) != 0) {
                    set_err_buf(err, err_cap, "invalid item status string");
                    return -1;
                }
                str_to_lower(st);
                if (strcmp(st, "pending") == 0) item->status = 0;
                else if (strcmp(st, "active") == 0) item->status = 1;
                else if (strcmp(st, "done") == 0) item->status = 2;
                else if (strcmp(st, "failed") == 0) item->status = 3;
                else {
                    set_err_buf(err, err_cap, "status must be 0..3 or pending/active/done/failed");
                    return -1;
                }
            } else {
                int64_t n = 0;
                bool is_f = false;
                if (jparse_number(c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 3) {
                    set_err_buf(err, err_cap, "item status must be integer 0..3");
                    return -1;
                }
                item->status = (int)n;
            }
        } else {
            if (jskip_value(c, 2) != 0) {
                set_err_buf(err, err_cap, "malformed item field");
                return -1;
            }
        }

        jskip_ws(c);
        if (c->p >= c->end) {
            set_err_buf(err, err_cap, "unterminated item object");
            return -1;
        }
        if (*c->p == '}') {
            c->p++;
            break;
        }
        if (*c->p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}' in item");
            return -1;
        }
        c->p++;
    }

    if (!has_label) {
        set_err_buf(err, err_cap, "item missing label");
        return -1;
    }
    return 0;
}

int face_proto_parse_widget(const char *json, size_t len, face_widget_spec_t *out,
                            char *err, size_t err_cap)
{
    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (json == NULL || len == 0) {
        set_err_buf(err, err_cap, "empty body");
        return -1;
    }

    jcur_t c = { json, json + len };
    jskip_ws(&c);
    if (c.p >= c.end || *c.p != '{') {
        set_err_buf(err, err_cap, "expected JSON object");
        return -1;
    }
    c.p++;
    jskip_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        set_err_buf(err, err_cap, "missing kind");
        return -1;
    }

    for (;;) {
        char key[32];
        if (jparse_string(&c, key, sizeof(key), NULL, NULL) != 0) {
            set_err_buf(err, err_cap, "invalid key");
            return -1;
        }
        jskip_ws(&c);
        if (c.p >= c.end || *c.p != ':') {
            set_err_buf(err, err_cap, "expected ':'");
            return -1;
        }
        c.p++;
        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unexpected end");
            return -1;
        }

        if (strcmp(key, "cmd") == 0) {
            char cname[32];
            if (jparse_string(&c, cname, sizeof(cname), NULL, NULL) != 0 ||
                cmd_kind_from_name(cname) != FACE_CMD_WIDGET) {
                set_err_buf(err, err_cap, "only cmd=widget is allowed");
                return -1;
            }
        } else if (strcmp(key, "kind") == 0) {
            char kbuf[24];
            if (jparse_string(&c, kbuf, sizeof(kbuf), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "kind must be string");
                return -1;
            }
            str_to_lower(kbuf);
            const char *norm = NULL;
            if (strcmp(kbuf, "progress") == 0) norm = "progress";
            else if (strcmp(kbuf, "checklist") == 0) norm = "checklist";
            else if (strcmp(kbuf, "metrics") == 0) norm = "metrics";
            else if (strcmp(kbuf, "none") == 0) norm = "none";
            else {
                set_err_buf(err, err_cap, "kind must be progress/checklist/metrics/none");
                return -1;
            }
            snprintf(out->kind, sizeof(out->kind), "%s", norm);
        } else if (strcmp(key, "title") == 0) {
            if (jparse_string(&c, out->title, sizeof(out->title), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "title must be string");
                return -1;
            }
        } else if (strcmp(key, "subtitle") == 0) {
            if (jparse_string(&c, out->subtitle, sizeof(out->subtitle), NULL, NULL) != 0) {
                set_err_buf(err, err_cap, "subtitle must be string");
                return -1;
            }
        } else if (strcmp(key, "value") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 100) {
                set_err_buf(err, err_cap, "value must be integer 0..100");
                return -1;
            }
            out->value = (int)n;
            out->has_value = true;
        } else if (strcmp(key, "ttl_ms") == 0 || strcmp(key, "ttl") == 0) {
            int64_t n = 0;
            bool is_f = false;
            if (jparse_number(&c, NULL, &n, &is_f) != 0 || is_f || n < 0 || n > 3600000) {
                set_err_buf(err, err_cap, "ttl_ms must be integer 0..3600000");
                return -1;
            }
            out->ttl_ms = (uint32_t)n;
            out->has_ttl_ms = true;
        } else if (strcmp(key, "items") == 0) {
            if (*c.p != '[') {
                set_err_buf(err, err_cap, "items must be an array");
                return -1;
            }
            c.p++;
            jskip_ws(&c);
            out->item_count = 0;
            if (c.p < c.end && *c.p == ']') {
                c.p++;
            } else {
                for (;;) {
                    if (out->item_count >= FACE_PROTO_MAX_WIDGET_ITEMS) {
                        set_err_buf(err, err_cap, "at most 6 items allowed");
                        return -1;
                    }
                    if (jparse_widget_item(&c, &out->items[out->item_count], err, err_cap) != 0) {
                        return -1;
                    }
                    out->item_count++;
                    jskip_ws(&c);
                    if (c.p >= c.end) {
                        set_err_buf(err, err_cap, "unterminated items array");
                        return -1;
                    }
                    if (*c.p == ']') {
                        c.p++;
                        break;
                    }
                    if (*c.p != ',') {
                        set_err_buf(err, err_cap, "expected ',' or ']' in items");
                        return -1;
                    }
                    c.p++;
                }
            }
        } else {
            if (jskip_value(&c, 1) != 0) {
                set_err_buf(err, err_cap, "malformed value");
                return -1;
            }
        }

        jskip_ws(&c);
        if (c.p >= c.end) {
            set_err_buf(err, err_cap, "unterminated object");
            return -1;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') {
            set_err_buf(err, err_cap, "expected ',' or '}'");
            return -1;
        }
        c.p++;
    }

    jskip_ws(&c);
    if (c.p != c.end) {
        set_err_buf(err, err_cap, "trailing characters");
        return -1;
    }
    if (out->kind[0] == '\0') {
        set_err_buf(err, err_cap, "missing kind");
        return -1;
    }
    if (strcmp(out->kind, "none") != 0 && out->title[0] == '\0') {
        set_err_buf(err, err_cap, "missing title");
        return -1;
    }
    return 0;
}
