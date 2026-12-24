/*
 * kag_json.h — Strict RFC 8259 dynamic JSON DOM, parser, serializer,
 * and UTF-8 codepoint-safe truncation helper (M-22).
 */
#ifndef KAG_JSON_H
#define KAG_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KAG_JSON_NULL   = 0,
    KAG_JSON_BOOL   = 1,
    KAG_JSON_NUMBER = 2,
    KAG_JSON_STRING = 3,
    KAG_JSON_ARRAY  = 4,
    KAG_JSON_OBJECT = 5,
} kag_json_type_t;

typedef struct kag_json kag_json_t;

/* Constructors (return NULL on allocation failure). */
kag_json_t *kag_json_null(void);
kag_json_t *kag_json_bool(bool b);
kag_json_t *kag_json_number(double num);
kag_json_t *kag_json_int(int64_t val);
kag_json_t *kag_json_string(const char *s);
kag_json_t *kag_json_string_n(const char *s, size_t len);
kag_json_t *kag_json_array(void);
kag_json_t *kag_json_object(void);
kag_json_t *kag_json_clone(const kag_json_t *v);

/* Deep-free any JSON value (safe on NULL). */
void kag_json_free(kag_json_t *v);

/* Type inspection. */
kag_json_type_t kag_json_type(const kag_json_t *v);
bool kag_json_is_null(const kag_json_t *v);
bool kag_json_is_bool(const kag_json_t *v);
bool kag_json_is_number(const kag_json_t *v);
bool kag_json_is_int(const kag_json_t *v);
bool kag_json_is_string(const kag_json_t *v);
bool kag_json_is_array(const kag_json_t *v);
bool kag_json_is_object(const kag_json_t *v);

/* Scalar value accessors with fallback. */
const char *kag_json_as_str(const kag_json_t *v, const char *fallback);
double      kag_json_as_num(const kag_json_t *v, double fallback);
int64_t     kag_json_as_int(const kag_json_t *v, int64_t fallback);
bool        kag_json_as_bool(const kag_json_t *v, bool fallback);
size_t      kag_json_len(const kag_json_t *v);

/* Object / array lookup helpers. */
kag_json_t *kag_json_get(const kag_json_t *obj, const char *key);
bool        kag_json_has(const kag_json_t *obj, const char *key);
const char *kag_json_get_str(const kag_json_t *obj, const char *key, const char *fallback);
double      kag_json_get_num(const kag_json_t *obj, const char *key, double fallback);
int64_t     kag_json_get_int(const kag_json_t *obj, const char *key, int64_t fallback);
bool        kag_json_get_bool(const kag_json_t *obj, const char *key, bool fallback);

kag_json_t *kag_json_arr_get(const kag_json_t *arr, size_t idx);
const char *kag_json_obj_key(const kag_json_t *obj, size_t idx);
kag_json_t *kag_json_obj_val(const kag_json_t *obj, size_t idx);

/* Mutators: kag_json_obj_set / kag_json_arr_push take ownership of val
 * (and free val on error so inline builder calls cannot leak). */
int kag_json_obj_set(kag_json_t *obj, const char *key, kag_json_t *val);
int kag_json_obj_set_str(kag_json_t *obj, const char *key, const char *val);
int kag_json_obj_set_int(kag_json_t *obj, const char *key, int64_t val);
int kag_json_obj_set_num(kag_json_t *obj, const char *key, double val);
int kag_json_obj_set_bool(kag_json_t *obj, const char *key, bool val);
int kag_json_obj_set_null(kag_json_t *obj, const char *key);
int kag_json_obj_del(kag_json_t *obj, const char *key);
int kag_json_arr_push(kag_json_t *arr, kag_json_t *val);

/* Strict RFC 8259 parser.
 * On error, returns NULL and (if err_out != NULL) sets *err_out to a
 * malloc'd error string that the caller must free(). */
kag_json_t *kag_json_parse(const char *src, size_t len, char **err_out);
kag_json_t *kag_json_parse_str(const char *src, char **err_out);

/* Serializers (return malloc'd UTF-8 JSON string, caller must free()). */
char *kag_json_stringify(const kag_json_t *v);
char *kag_json_stringify_pretty(const kag_json_t *v, int indent);

/* UTF-8 byte-bounded truncation on a valid codepoint boundary (M-22).
 * Never splits a multi-byte UTF-8 sequence. Writes NUL-terminated output
 * into out (up to min(max_bytes, out_cap - 1) bytes) and returns byte length. */
size_t kag_utf8_truncate(const char *s, size_t max_bytes, char *out, size_t out_cap);
char  *kag_utf8_truncate_dup(const char *s, size_t max_bytes);

#ifdef __cplusplus
}
#endif

#endif /* KAG_JSON_H */
