/*
 * kag_json.c — Strict RFC 8259 JSON DOM, parser, serializer & UTF-8 truncation.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_json.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KAG_JSON_MAX_DEPTH 128

typedef struct {
    char       *key;
    kag_json_t *val;
} kag_json_kv_t;

struct kag_json {
    kag_json_type_t type;
    union {
        bool b;
        struct {
            double  num;
            int64_t iv;
            bool    is_int;
        } num;
        struct {
            char  *ptr;
            size_t len;
        } str;
        struct {
            kag_json_t **items;
            size_t       len;
            size_t       cap;
        } arr;
        struct {
            kag_json_kv_t *entries;
            size_t         len;
            size_t         cap;
        } obj;
    } u;
};

/* ---------- Dynamic string builder ---------- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    bool   oom;
} kag_sb_t;

static void sb_init(kag_sb_t *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->oom = false;
}

static bool sb_reserve(kag_sb_t *sb, size_t extra) {
    if (sb->oom) return false;
    if (extra > SIZE_MAX - sb->len - 1) {
        sb->oom = true;
        return false;
    }
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return true;
    size_t ncap = sb->cap ? sb->cap : 64;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *p = (char *)realloc(sb->data, ncap);
    if (!p) {
        sb->oom = true;
        return false;
    }
    sb->data = p;
    sb->cap = ncap;
    return true;
}

static void sb_append_mem(kag_sb_t *sb, const char *s, size_t n) {
    if (!sb_reserve(sb, n)) return;
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append_ch(kag_sb_t *sb, char c) {
    if (!sb_reserve(sb, 1)) return;
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static char *sb_finish(kag_sb_t *sb) {
    if (sb->oom) {
        free(sb->data);
        sb->data = NULL;
        return NULL;
    }
    if (!sb->data) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    return sb->data;
}

static char *dup_mem(const char *s, size_t len) {
    char *p = (char *)malloc(len + 1);
    if (!p) return NULL;
    if (len > 0 && s) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static char *fmt_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)need + 1);
    if (!buf) {
        va_end(ap2);
        return NULL;
    }
    vsnprintf(buf, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    return buf;
}

/* ---------- Constructors & Destructor ---------- */

static kag_json_t *alloc_node(kag_json_type_t t) {
    kag_json_t *v = (kag_json_t *)calloc(1, sizeof(*v));
    if (v) v->type = t;
    return v;
}

kag_json_t *kag_json_null(void) {
    return alloc_node(KAG_JSON_NULL);
}

kag_json_t *kag_json_bool(bool b) {
    kag_json_t *v = alloc_node(KAG_JSON_BOOL);
    if (v) v->u.b = b;
    return v;
}

kag_json_t *kag_json_number(double num) {
    kag_json_t *v = alloc_node(KAG_JSON_NUMBER);
    if (v) {
        v->u.num.num = num;
        v->u.num.iv = 0;
        v->u.num.is_int = false;
    }
    return v;
}

kag_json_t *kag_json_int(int64_t val) {
    kag_json_t *v = alloc_node(KAG_JSON_NUMBER);
    if (v) {
        v->u.num.num = (double)val;
        v->u.num.iv = val;
        v->u.num.is_int = true;
    }
    return v;
}

kag_json_t *kag_json_string_n(const char *s, size_t len) {
    kag_json_t *v = alloc_node(KAG_JSON_STRING);
    if (!v) return NULL;
    v->u.str.ptr = dup_mem(s ? s : "", s ? len : 0);
    if (!v->u.str.ptr) {
        free(v);
        return NULL;
    }
    v->u.str.len = s ? len : 0;
    return v;
}

kag_json_t *kag_json_string(const char *s) {
    if (!s) s = "";
    return kag_json_string_n(s, strlen(s));
}

kag_json_t *kag_json_array(void) {
    return alloc_node(KAG_JSON_ARRAY);
}

kag_json_t *kag_json_object(void) {
    return alloc_node(KAG_JSON_OBJECT);
}

void kag_json_free(kag_json_t *v) {
    if (!v) return;
    switch (v->type) {
        case KAG_JSON_STRING:
            free(v->u.str.ptr);
            break;
        case KAG_JSON_ARRAY:
            for (size_t i = 0; i < v->u.arr.len; i++) {
                kag_json_free(v->u.arr.items[i]);
            }
            free(v->u.arr.items);
            break;
        case KAG_JSON_OBJECT:
            for (size_t i = 0; i < v->u.obj.len; i++) {
                free(v->u.obj.entries[i].key);
                kag_json_free(v->u.obj.entries[i].val);
            }
            free(v->u.obj.entries);
            break;
        case KAG_JSON_NULL:
        case KAG_JSON_BOOL:
        case KAG_JSON_NUMBER:
        default:
            break;
    }
    free(v);
}

kag_json_t *kag_json_clone(const kag_json_t *v) {
    if (!v) return NULL;
    switch (v->type) {
        case KAG_JSON_NULL:
            return kag_json_null();
        case KAG_JSON_BOOL:
            return kag_json_bool(v->u.b);
        case KAG_JSON_NUMBER:
            return v->u.num.is_int ? kag_json_int(v->u.num.iv)
                                   : kag_json_number(v->u.num.num);
        case KAG_JSON_STRING:
            return kag_json_string_n(v->u.str.ptr, v->u.str.len);
        case KAG_JSON_ARRAY: {
            kag_json_t *arr = kag_json_array();
            if (!arr) return NULL;
            for (size_t i = 0; i < v->u.arr.len; i++) {
                kag_json_t *item = kag_json_clone(v->u.arr.items[i]);
                if (!item || kag_json_arr_push(arr, item) != 0) {
                    kag_json_free(arr);
                    return NULL;
                }
            }
            return arr;
        }
        case KAG_JSON_OBJECT: {
            kag_json_t *obj = kag_json_object();
            if (!obj) return NULL;
            for (size_t i = 0; i < v->u.obj.len; i++) {
                kag_json_t *cv = kag_json_clone(v->u.obj.entries[i].val);
                if (!cv || kag_json_obj_set(obj, v->u.obj.entries[i].key, cv) != 0) {
                    kag_json_free(obj);
                    return NULL;
                }
            }
            return obj;
        }
        default:
            return NULL;
    }
}

/* ---------- Accessors ---------- */

kag_json_type_t kag_json_type(const kag_json_t *v) {
    return v ? v->type : KAG_JSON_NULL;
}

bool kag_json_is_null(const kag_json_t *v)   { return v && v->type == KAG_JSON_NULL; }
bool kag_json_is_bool(const kag_json_t *v)   { return v && v->type == KAG_JSON_BOOL; }
bool kag_json_is_number(const kag_json_t *v) { return v && v->type == KAG_JSON_NUMBER; }
bool kag_json_is_int(const kag_json_t *v)    { return v && v->type == KAG_JSON_NUMBER && v->u.num.is_int; }
bool kag_json_is_string(const kag_json_t *v) { return v && v->type == KAG_JSON_STRING; }
bool kag_json_is_array(const kag_json_t *v)  { return v && v->type == KAG_JSON_ARRAY; }
bool kag_json_is_object(const kag_json_t *v) { return v && v->type == KAG_JSON_OBJECT; }

const char *kag_json_as_str(const kag_json_t *v, const char *fallback) {
    if (!v || v->type != KAG_JSON_STRING) return fallback;
    return v->u.str.ptr;
}

double kag_json_as_num(const kag_json_t *v, double fallback) {
    if (!v || v->type != KAG_JSON_NUMBER) return fallback;
    return v->u.num.num;
}

int64_t kag_json_as_int(const kag_json_t *v, int64_t fallback) {
    if (!v || v->type != KAG_JSON_NUMBER) return fallback;
    if (v->u.num.is_int) return v->u.num.iv;
    if (!isfinite(v->u.num.num)) return fallback;
    if (v->u.num.num < (double)INT64_MIN || v->u.num.num >= 9223372036854775808.0) {
        return fallback;
    }
    return (int64_t)v->u.num.num;
}

bool kag_json_as_bool(const kag_json_t *v, bool fallback) {
    if (!v || v->type != KAG_JSON_BOOL) return fallback;
    return v->u.b;
}

size_t kag_json_len(const kag_json_t *v) {
    if (!v) return 0;
    switch (v->type) {
        case KAG_JSON_STRING: return v->u.str.len;
        case KAG_JSON_ARRAY:  return v->u.arr.len;
        case KAG_JSON_OBJECT: return v->u.obj.len;
        default:              return 0;
    }
}

kag_json_t *kag_json_get(const kag_json_t *obj, const char *key) {
    if (!obj || obj->type != KAG_JSON_OBJECT || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.entries[i].key, key) == 0) {
            return obj->u.obj.entries[i].val;
        }
    }
    return NULL;
}

bool kag_json_has(const kag_json_t *obj, const char *key) {
    return kag_json_get(obj, key) != NULL;
}

const char *kag_json_get_str(const kag_json_t *obj, const char *key, const char *fallback) {
    return kag_json_as_str(kag_json_get(obj, key), fallback);
}

double kag_json_get_num(const kag_json_t *obj, const char *key, double fallback) {
    return kag_json_as_num(kag_json_get(obj, key), fallback);
}

int64_t kag_json_get_int(const kag_json_t *obj, const char *key, int64_t fallback) {
    return kag_json_as_int(kag_json_get(obj, key), fallback);
}

bool kag_json_get_bool(const kag_json_t *obj, const char *key, bool fallback) {
    return kag_json_as_bool(kag_json_get(obj, key), fallback);
}

kag_json_t *kag_json_arr_get(const kag_json_t *arr, size_t idx) {
    if (!arr || arr->type != KAG_JSON_ARRAY || idx >= arr->u.arr.len) return NULL;
    return arr->u.arr.items[idx];
}

const char *kag_json_obj_key(const kag_json_t *obj, size_t idx) {
    if (!obj || obj->type != KAG_JSON_OBJECT || idx >= obj->u.obj.len) return NULL;
    return obj->u.obj.entries[idx].key;
}

kag_json_t *kag_json_obj_val(const kag_json_t *obj, size_t idx) {
    if (!obj || obj->type != KAG_JSON_OBJECT || idx >= obj->u.obj.len) return NULL;
    return obj->u.obj.entries[idx].val;
}

/* ---------- Mutators ---------- */

int kag_json_obj_set(kag_json_t *obj, const char *key, kag_json_t *val) {
    if (!obj || obj->type != KAG_JSON_OBJECT || !key || !val) {
        kag_json_free(val);
        return -1;
    }
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.entries[i].key, key) == 0) {
            kag_json_free(obj->u.obj.entries[i].val);
            obj->u.obj.entries[i].val = val;
            return 0;
        }
    }
    if (obj->u.obj.len == obj->u.obj.cap) {
        size_t ncap = obj->u.obj.cap ? obj->u.obj.cap * 2 : 8;
        kag_json_kv_t *ne = (kag_json_kv_t *)realloc(
            obj->u.obj.entries, ncap * sizeof(kag_json_kv_t));
        if (!ne) {
            kag_json_free(val);
            return -1;
        }
        obj->u.obj.entries = ne;
        obj->u.obj.cap = ncap;
    }
    char *kdup = dup_mem(key, strlen(key));
    if (!kdup) {
        kag_json_free(val);
        return -1;
    }
    obj->u.obj.entries[obj->u.obj.len].key = kdup;
    obj->u.obj.entries[obj->u.obj.len].val = val;
    obj->u.obj.len++;
    return 0;
}

int kag_json_obj_set_str(kag_json_t *obj, const char *key, const char *val) {
    return kag_json_obj_set(obj, key, kag_json_string(val));
}

int kag_json_obj_set_int(kag_json_t *obj, const char *key, int64_t val) {
    return kag_json_obj_set(obj, key, kag_json_int(val));
}

int kag_json_obj_set_num(kag_json_t *obj, const char *key, double val) {
    return kag_json_obj_set(obj, key, kag_json_number(val));
}

int kag_json_obj_set_bool(kag_json_t *obj, const char *key, bool val) {
    return kag_json_obj_set(obj, key, kag_json_bool(val));
}

int kag_json_obj_set_null(kag_json_t *obj, const char *key) {
    return kag_json_obj_set(obj, key, kag_json_null());
}

int kag_json_obj_del(kag_json_t *obj, const char *key) {
    if (!obj || obj->type != KAG_JSON_OBJECT || !key) return -1;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.entries[i].key, key) == 0) {
            free(obj->u.obj.entries[i].key);
            kag_json_free(obj->u.obj.entries[i].val);
            if (i + 1 < obj->u.obj.len) {
                memmove(&obj->u.obj.entries[i], &obj->u.obj.entries[i + 1],
                        (obj->u.obj.len - i - 1) * sizeof(kag_json_kv_t));
            }
            obj->u.obj.len--;
            return 0;
        }
    }
    return -1;
}

int kag_json_arr_push(kag_json_t *arr, kag_json_t *val) {
    if (!arr || arr->type != KAG_JSON_ARRAY || !val) {
        kag_json_free(val);
        return -1;
    }
    if (arr->u.arr.len == arr->u.arr.cap) {
        size_t ncap = arr->u.arr.cap ? arr->u.arr.cap * 2 : 8;
        kag_json_t **ni = (kag_json_t **)realloc(
            arr->u.arr.items, ncap * sizeof(kag_json_t *));
        if (!ni) {
            kag_json_free(val);
            return -1;
        }
        arr->u.arr.items = ni;
        arr->u.arr.cap = ncap;
    }
    arr->u.arr.items[arr->u.arr.len++] = val;
    return 0;
}

/* ---------- Strict RFC 8259 Parser ---------- */

typedef struct {
    const char *src;
    size_t      len;
    size_t      pos;
    int         depth;
    char       *err;
} json_parser_t;

static void set_parse_err(json_parser_t *p, const char *fmt, ...) {
    if (p->err) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    char *msg = (char *)malloc((size_t)need + 1);
    if (msg) {
        vsnprintf(msg, (size_t)need + 1, fmt, ap2);
        p->err = msg;
    }
    va_end(ap2);
}

static void skip_ws(json_parser_t *p) {
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            p->pos++;
        } else {
            break;
        }
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool parse_hex4(json_parser_t *p, uint32_t *out) {
    if (p->pos + 4 > p->len) {
        set_parse_err(p, "truncated \\uXXXX escape at byte %zu", p->pos);
        return false;
    }
    uint32_t val = 0;
    for (int i = 0; i < 4; i++) {
        int hv = hex_val(p->src[p->pos + (size_t)i]);
        if (hv < 0) {
            set_parse_err(p, "invalid hex digit in \\uXXXX at byte %zu", p->pos + (size_t)i);
            return false;
        }
        val = (val << 4) | (uint32_t)hv;
    }
    p->pos += 4;
    *out = val;
    return true;
}

static void sb_append_utf8_cp(kag_sb_t *sb, uint32_t cp) {
    char buf[4];
    if (cp <= 0x7F) {
        buf[0] = (char)cp;
        sb_append_mem(sb, buf, 1);
    } else if (cp <= 0x7FF) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        sb_append_mem(sb, buf, 2);
    } else if (cp <= 0xFFFF) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        sb_append_mem(sb, buf, 3);
    } else {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        sb_append_mem(sb, buf, 4);
    }
}

static bool parse_raw_string(json_parser_t *p, char **out_ptr, size_t *out_len) {
    if (p->pos >= p->len || p->src[p->pos] != '"') {
        set_parse_err(p, "expected '\"' at byte %zu", p->pos);
        return false;
    }
    p->pos++; /* consume opening '"' */
    kag_sb_t sb;
    sb_init(&sb);

    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->src[p->pos++];
        if (c == '"') {
            char *res = sb_finish(&sb);
            if (!res) {
                set_parse_err(p, "out of memory parsing string");
                return false;
            }
            *out_ptr = res;
            *out_len = sb.len;
            return true;
        }
        if (c < 0x20) {
            free(sb.data);
            set_parse_err(p, "unescaped control character 0x%02x at byte %zu", c, p->pos - 1);
            return false;
        }
        if (c == '\\') {
            if (p->pos >= p->len) {
                free(sb.data);
                set_parse_err(p, "unterminated escape at byte %zu", p->pos);
                return false;
            }
            char esc = p->src[p->pos++];
            switch (esc) {
                case '"':  sb_append_ch(&sb, '"'); break;
                case '\\': sb_append_ch(&sb, '\\'); break;
                case '/':  sb_append_ch(&sb, '/'); break;
                case 'b':  sb_append_ch(&sb, '\b'); break;
                case 'f':  sb_append_ch(&sb, '\f'); break;
                case 'n':  sb_append_ch(&sb, '\n'); break;
                case 'r':  sb_append_ch(&sb, '\r'); break;
                case 't':  sb_append_ch(&sb, '\t'); break;
                case 'u': {
                    uint32_t u1 = 0;
                    if (!parse_hex4(p, &u1)) {
                        free(sb.data);
                        return false;
                    }
                    if (u1 >= 0xD800 && u1 <= 0xDBFF) {
                        /* High surrogate: MUST be followed by \uXXXX low surrogate. */
                        if (p->pos + 2 > p->len || p->src[p->pos] != '\\' || p->src[p->pos + 1] != 'u') {
                            free(sb.data);
                            set_parse_err(p, "unpaired high surrogate \\u%04x at byte %zu", u1, p->pos);
                            return false;
                        }
                        p->pos += 2;
                        uint32_t u2 = 0;
                        if (!parse_hex4(p, &u2)) {
                            free(sb.data);
                            return false;
                        }
                        if (u2 < 0xDC00 || u2 > 0xDFFF) {
                            free(sb.data);
                            set_parse_err(p, "invalid low surrogate \\u%04x at byte %zu", u2, p->pos - 4);
                            return false;
                        }
                        uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                        sb_append_utf8_cp(&sb, cp);
                    } else if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                        free(sb.data);
                        set_parse_err(p, "unpaired low surrogate \\u%04x at byte %zu", u1, p->pos - 4);
                        return false;
                    } else {
                        sb_append_utf8_cp(&sb, u1);
                    }
                    break;
                }
                default:
                    free(sb.data);
                    set_parse_err(p, "invalid escape '\\%c' at byte %zu", esc, p->pos - 1);
                    return false;
            }
        } else {
            sb_append_ch(&sb, (char)c);
        }
        if (sb.oom) {
            free(sb.data);
            set_parse_err(p, "out of memory parsing string");
            return false;
        }
    }

    free(sb.data);
    set_parse_err(p, "unterminated string");
    return false;
}

static kag_json_t *parse_value(json_parser_t *p);

static kag_json_t *parse_number(json_parser_t *p) {
    size_t start = p->pos;
    if (p->pos < p->len && p->src[p->pos] == '-') {
        p->pos++;
    }
    if (p->pos >= p->len) {
        set_parse_err(p, "invalid number at byte %zu", start);
        return NULL;
    }
    if (p->src[p->pos] == '0') {
        p->pos++;
        if (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') {
            set_parse_err(p, "leading zero in number at byte %zu", start);
            return NULL;
        }
    } else if (p->src[p->pos] >= '1' && p->src[p->pos] <= '9') {
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') {
            p->pos++;
        }
    } else {
        set_parse_err(p, "invalid number at byte %zu", start);
        return NULL;
    }

    bool is_float = false;
    if (p->pos < p->len && p->src[p->pos] == '.') {
        is_float = true;
        p->pos++;
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') {
            set_parse_err(p, "missing fraction digits at byte %zu", p->pos);
            return NULL;
        }
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') {
            p->pos++;
        }
    }
    if (p->pos < p->len && (p->src[p->pos] == 'e' || p->src[p->pos] == 'E')) {
        is_float = true;
        p->pos++;
        if (p->pos < p->len && (p->src[p->pos] == '+' || p->src[p->pos] == '-')) {
            p->pos++;
        }
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') {
            set_parse_err(p, "missing exponent digits at byte %zu", p->pos);
            return NULL;
        }
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') {
            p->pos++;
        }
    }

    size_t nlen = p->pos - start;
    char stack_buf[128];
    char *num_str = stack_buf;
    if (nlen >= sizeof(stack_buf)) {
        num_str = (char *)malloc(nlen + 1);
        if (!num_str) {
            set_parse_err(p, "out of memory parsing number");
            return NULL;
        }
    }
    memcpy(num_str, p->src + start, nlen);
    num_str[nlen] = '\0';

    kag_json_t *node = NULL;
    if (!is_float && !(nlen == 2 && num_str[0] == '-' && num_str[1] == '0')) {
        errno = 0;
        char *endp = NULL;
        long long iv = strtoll(num_str, &endp, 10);
        if (errno == 0 && endp == num_str + nlen) {
            node = kag_json_int((int64_t)iv);
        }
    }
    if (!node) {
        errno = 0;
        char *endp = NULL;
        double dv = strtod(num_str, &endp);
        if (endp != num_str + nlen || !isfinite(dv)) {
            if (num_str != stack_buf) free(num_str);
            set_parse_err(p, "number out of range at byte %zu", start);
            return NULL;
        }
        node = kag_json_number(dv);
    }
    if (num_str != stack_buf) free(num_str);
    if (!node) set_parse_err(p, "out of memory parsing number");
    return node;
}

static kag_json_t *parse_array(json_parser_t *p) {
    if (p->depth >= KAG_JSON_MAX_DEPTH) {
        set_parse_err(p, "maximum JSON nesting depth exceeded");
        return NULL;
    }
    p->pos++; /* '[' */
    p->depth++;
    kag_json_t *arr = kag_json_array();
    if (!arr) {
        p->depth--;
        set_parse_err(p, "out of memory");
        return NULL;
    }
    skip_ws(p);
    if (p->pos < p->len && p->src[p->pos] == ']') {
        p->pos++;
        p->depth--;
        return arr;
    }
    while (true) {
        skip_ws(p);
        kag_json_t *item = parse_value(p);
        if (!item) {
            kag_json_free(arr);
            p->depth--;
            return NULL;
        }
        if (kag_json_arr_push(arr, item) != 0) {
            kag_json_free(arr);
            p->depth--;
            set_parse_err(p, "out of memory");
            return NULL;
        }
        skip_ws(p);
        if (p->pos >= p->len) {
            kag_json_free(arr);
            p->depth--;
            set_parse_err(p, "unterminated array");
            return NULL;
        }
        if (p->src[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->src[p->pos] == ']') {
            p->pos++;
            p->depth--;
            return arr;
        }
        kag_json_free(arr);
        p->depth--;
        set_parse_err(p, "expected ',' or ']' at byte %zu", p->pos);
        return NULL;
    }
}

static kag_json_t *parse_object(json_parser_t *p) {
    if (p->depth >= KAG_JSON_MAX_DEPTH) {
        set_parse_err(p, "maximum JSON nesting depth exceeded");
        return NULL;
    }
    p->pos++; /* '{' */
    p->depth++;
    kag_json_t *obj = kag_json_object();
    if (!obj) {
        p->depth--;
        set_parse_err(p, "out of memory");
        return NULL;
    }
    skip_ws(p);
    if (p->pos < p->len && p->src[p->pos] == '}') {
        p->pos++;
        p->depth--;
        return obj;
    }
    while (true) {
        skip_ws(p);
        char *key = NULL;
        size_t klen = 0;
        if (!parse_raw_string(p, &key, &klen)) {
            kag_json_free(obj);
            p->depth--;
            return NULL;
        }
        /* P2-12: Reject embedded NUL (\u0000) in object keys to prevent C-string key collision. */
        if (klen > 0 && memchr(key, '\0', klen) != NULL) {
            free(key);
            kag_json_free(obj);
            p->depth--;
            set_parse_err(p, "embedded NUL byte not allowed in object key at byte %zu", p->pos);
            return NULL;
        }
        skip_ws(p);
        if (p->pos >= p->len || p->src[p->pos] != ':') {
            free(key);
            kag_json_free(obj);
            p->depth--;
            set_parse_err(p, "expected ':' after object key at byte %zu", p->pos);
            return NULL;
        }
        p->pos++;
        skip_ws(p);
        kag_json_t *val = parse_value(p);
        if (!val) {
            free(key);
            kag_json_free(obj);
            p->depth--;
            return NULL;
        }
        int rc = kag_json_obj_set(obj, key, val);
        free(key);
        if (rc != 0) {
            kag_json_free(obj);
            p->depth--;
            set_parse_err(p, "out of memory");
            return NULL;
        }
        skip_ws(p);
        if (p->pos >= p->len) {
            kag_json_free(obj);
            p->depth--;
            set_parse_err(p, "unterminated object");
            return NULL;
        }
        if (p->src[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->src[p->pos] == '}') {
            p->pos++;
            p->depth--;
            return obj;
        }
        kag_json_free(obj);
        p->depth--;
        set_parse_err(p, "expected ',' or '}' at byte %zu", p->pos);
        return NULL;
    }
}

static kag_json_t *parse_value(json_parser_t *p) {
    skip_ws(p);
    if (p->pos >= p->len) {
        set_parse_err(p, "unexpected end of JSON input");
        return NULL;
    }
    char c = p->src[p->pos];
    if (c == 'n') {
        if (p->pos + 4 <= p->len && memcmp(p->src + p->pos, "null", 4) == 0) {
            p->pos += 4;
            return kag_json_null();
        }
        set_parse_err(p, "invalid literal at byte %zu", p->pos);
        return NULL;
    }
    if (c == 't') {
        if (p->pos + 4 <= p->len && memcmp(p->src + p->pos, "true", 4) == 0) {
            p->pos += 4;
            return kag_json_bool(true);
        }
        set_parse_err(p, "invalid literal at byte %zu", p->pos);
        return NULL;
    }
    if (c == 'f') {
        if (p->pos + 5 <= p->len && memcmp(p->src + p->pos, "false", 5) == 0) {
            p->pos += 5;
            return kag_json_bool(false);
        }
        set_parse_err(p, "invalid literal at byte %zu", p->pos);
        return NULL;
    }
    if (c == '"') {
        char *s = NULL;
        size_t slen = 0;
        if (!parse_raw_string(p, &s, &slen)) return NULL;
        kag_json_t *node = alloc_node(KAG_JSON_STRING);
        if (!node) {
            free(s);
            set_parse_err(p, "out of memory");
            return NULL;
        }
        node->u.str.ptr = s;
        node->u.str.len = slen;
        return node;
    }
    if (c == '[') return parse_array(p);
    if (c == '{') return parse_object(p);
    if (c == '-' || (c >= '0' && c <= '9')) return parse_number(p);

    set_parse_err(p, "unexpected character '%c' (0x%02x) at byte %zu",
                  (c >= 0x20 && c < 0x7F) ? c : '?', (unsigned char)c, p->pos);
    return NULL;
}

kag_json_t *kag_json_parse(const char *src, size_t len, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!src) {
        if (err_out) *err_out = fmt_err("NULL JSON input");
        return NULL;
    }
    json_parser_t p;
    p.src = src;
    p.len = len;
    p.pos = 0;
    p.depth = 0;
    p.err = NULL;

    kag_json_t *root = parse_value(&p);
    if (!root) {
        if (err_out) {
            *err_out = p.err ? p.err : fmt_err("JSON parse failed");
        } else {
            free(p.err);
        }
        return NULL;
    }

    skip_ws(&p);
    if (p.pos != p.len) {
        kag_json_free(root);
        free(p.err);
        if (err_out) {
            *err_out = fmt_err("trailing garbage at byte %zu", p.pos);
        }
        return NULL;
    }
    free(p.err);
    return root;
}

kag_json_t *kag_json_parse_str(const char *src, char **err_out) {
    if (!src) return kag_json_parse(NULL, 0, err_out);
    return kag_json_parse(src, strlen(src), err_out);
}

/* ---------- Serializer ---------- */

static void emit_indent(kag_sb_t *sb, int spaces) {
    for (int i = 0; i < spaces; i++) sb_append_ch(sb, ' ');
}

static void emit_escaped_string(kag_sb_t *sb, const char *s, size_t len) {
    sb_append_ch(sb, '"');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  sb_append_mem(sb, "\\\"", 2); break;
            case '\\': sb_append_mem(sb, "\\\\", 2); break;
            case '\b': sb_append_mem(sb, "\\b", 2); break;
            case '\f': sb_append_mem(sb, "\\f", 2); break;
            case '\n': sb_append_mem(sb, "\\n", 2); break;
            case '\r': sb_append_mem(sb, "\\r", 2); break;
            case '\t': sb_append_mem(sb, "\\t", 2); break;
            default:
                if (c < 0x20) {
                    char esc[7];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned int)c);
                    sb_append_mem(sb, esc, 6);
                } else {
                    sb_append_ch(sb, (char)c);
                }
                break;
        }
    }
    sb_append_ch(sb, '"');
}

static void emit_value(kag_sb_t *sb, const kag_json_t *v, int indent, int level) {
    if (!v) {
        sb_append_mem(sb, "null", 4);
        return;
    }
    switch (v->type) {
        case KAG_JSON_NULL:
            sb_append_mem(sb, "null", 4);
            break;
        case KAG_JSON_BOOL:
            if (v->u.b) sb_append_mem(sb, "true", 4);
            else        sb_append_mem(sb, "false", 5);
            break;
        case KAG_JSON_NUMBER:
            if (v->u.num.is_int) {
                char buf[32];
                int n = snprintf(buf, sizeof(buf), "%" PRId64, v->u.num.iv);
                if (n > 0) sb_append_mem(sb, buf, (size_t)n);
            } else if (!isfinite(v->u.num.num)) {
                sb_append_mem(sb, "null", 4);
            } else {
                char buf[64];
                double d = v->u.num.num;
                if (d == 0.0) d = 0.0; /* normalize -0.0 cleanly unless needed */
                int n = snprintf(buf, sizeof(buf), "%.15g", d);
                char *endp = NULL;
                double check = strtod(buf, &endp);
                if (check != v->u.num.num) {
                    n = snprintf(buf, sizeof(buf), "%.17g", v->u.num.num);
                }
                if (n > 0) sb_append_mem(sb, buf, (size_t)n);
            }
            break;
        case KAG_JSON_STRING:
            emit_escaped_string(sb, v->u.str.ptr, v->u.str.len);
            break;
        case KAG_JSON_ARRAY:
            sb_append_ch(sb, '[');
            if (v->u.arr.len > 0) {
                if (indent > 0) sb_append_ch(sb, '\n');
                for (size_t i = 0; i < v->u.arr.len; i++) {
                    if (indent > 0) emit_indent(sb, (level + 1) * indent);
                    emit_value(sb, v->u.arr.items[i], indent, level + 1);
                    if (i + 1 < v->u.arr.len) sb_append_ch(sb, ',');
                    if (indent > 0) sb_append_ch(sb, '\n');
                }
                if (indent > 0) emit_indent(sb, level * indent);
            }
            sb_append_ch(sb, ']');
            break;
        case KAG_JSON_OBJECT:
            sb_append_ch(sb, '{');
            if (v->u.obj.len > 0) {
                if (indent > 0) sb_append_ch(sb, '\n');
                for (size_t i = 0; i < v->u.obj.len; i++) {
                    if (indent > 0) emit_indent(sb, (level + 1) * indent);
                    emit_escaped_string(sb, v->u.obj.entries[i].key,
                                        strlen(v->u.obj.entries[i].key));
                    if (indent > 0) sb_append_mem(sb, ": ", 2);
                    else            sb_append_ch(sb, ':');
                    emit_value(sb, v->u.obj.entries[i].val, indent, level + 1);
                    if (i + 1 < v->u.obj.len) sb_append_ch(sb, ',');
                    if (indent > 0) sb_append_ch(sb, '\n');
                }
                if (indent > 0) emit_indent(sb, level * indent);
            }
            sb_append_ch(sb, '}');
            break;
        default:
            sb_append_mem(sb, "null", 4);
            break;
    }
}

char *kag_json_stringify(const kag_json_t *v) {
    kag_sb_t sb;
    sb_init(&sb);
    emit_value(&sb, v, 0, 0);
    return sb_finish(&sb);
}

char *kag_json_stringify_pretty(const kag_json_t *v, int indent) {
    if (indent <= 0) indent = 2;
    kag_sb_t sb;
    sb_init(&sb);
    emit_value(&sb, v, indent, 0);
    return sb_finish(&sb);
}

/* ---------- UTF-8 Byte-Bounded Truncation (M-22) ---------- */

static size_t utf8_valid_seq_len(const unsigned char *p, size_t avail) {
    if (avail == 0) return 0;
    unsigned char b0 = p[0];
    if (b0 < 0x80) return 1;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (avail >= 2 && (p[1] & 0xC0) == 0x80) return 2;
        return 0;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (avail >= 3 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
            if (b0 == 0xE0 && p[1] < 0xA0) return 0; /* overlong */
            if (b0 == 0xED && p[1] >= 0xA0) return 0; /* UTF-16 surrogate */
            return 3;
        }
        return 0;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (avail >= 4 && (p[1] & 0xC0) == 0x80 &&
            (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
            if (b0 == 0xF0 && p[1] < 0x90) return 0; /* overlong */
            if (b0 == 0xF4 && p[1] > 0x8F) return 0; /* > U+10FFFF */
            return 4;
        }
        return 0;
    }
    return 0;
}

size_t kag_utf8_truncate(const char *s, size_t max_bytes, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    if (!s || max_bytes == 0) {
        out[0] = '\0';
        return 0;
    }
    size_t limit = out_cap - 1;
    if (max_bytes < limit) limit = max_bytes;

    size_t slen = strlen(s);
    const unsigned char *u = (const unsigned char *)s;
    size_t in_pos = 0;
    size_t out_pos = 0;

    while (in_pos < slen) {
        size_t seq = utf8_valid_seq_len(u + in_pos, slen - in_pos);
        if (seq > 0) {
            if (out_pos + seq > limit) break;
            memcpy(out + out_pos, u + in_pos, seq);
            out_pos += seq;
            in_pos += seq;
        } else {
            /* Invalid byte sequence: replace with U+FFFD if it fits, else stop. */
            if (out_pos + 3 > limit) break;
            out[out_pos++] = (char)0xEF;
            out[out_pos++] = (char)0xBF;
            out[out_pos++] = (char)0xBD;
            in_pos++;
        }
    }
    out[out_pos] = '\0';
    return out_pos;
}

char *kag_utf8_truncate_dup(const char *s, size_t max_bytes) {
    if (!s) s = "";
    size_t slen = strlen(s);
    size_t cap = (slen < max_bytes ? slen : max_bytes) + 1;
    /* Account for potential U+FFFD expansion if invalid bytes present: cap <= max_bytes+1 */
    if (max_bytes < SIZE_MAX && cap > max_bytes + 1) cap = max_bytes + 1;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    kag_utf8_truncate(s, max_bytes, out, cap);
    return out;
}
