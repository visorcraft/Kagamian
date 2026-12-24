/*
 * face_proto: portable line-based JSON command protocol (and plain-text
 * shorthand) shared by USB serial, TCP, WebSocket, and HTTP.
 *
 * Pure C99 with no ESP-IDF or board dependencies, so the same parser and
 * formatters are exercised directly by host tests on the laptop.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FACE_CMD_INVALID = 0,
    FACE_CMD_EXPRESS,
    FACE_CMD_MOOD,
    FACE_CMD_LOOK,
    FACE_CMD_TALK,
    FACE_CMD_BLINK,
    FACE_CMD_FACES,
    FACE_CMD_STATE,
    FACE_CMD_STATS,
    FACE_CMD_SNAPSHOT,
    FACE_CMD_SCREENSHOT,
    FACE_CMD_SOUND,
    FACE_CMD_CHIME,
    FACE_CMD_TONE,
    FACE_CMD_VOLUME,
    FACE_CMD_PLAY,
    FACE_CMD_MIC,
    FACE_CMD_BRIGHTNESS,
    FACE_CMD_POKE,
    FACE_CMD_OTA,
    FACE_CMD_PING,
    FACE_CMD_RESTART,
    FACE_CMD_SAY,
    FACE_CMD_CLEAR_TEXT,
    FACE_CMD_CLEAR_MEDIA,
    FACE_CMD_MEDIA_STATE,
    FACE_CMD_SD,
    FACE_CMD_ANIMATE,
    FACE_CMD_STOP_ANIM,
    FACE_CMD_ANIMATIONS,
    FACE_CMD_PACK,
    FACE_CMD_CLOCK,
    FACE_CMD_ETH,
    FACE_CMD_SCREEN,
    FACE_CMD_MIRROR,
    FACE_CMD_STOP_SPEAK,
    FACE_CMD_AUTH,
    FACE_CMD_VISION,
    FACE_CMD_ACTIVITY,
    FACE_CMD_PERFORM,
    FACE_CMD_PERSONALITY,
    FACE_CMD_AGENTS,
    FACE_CMD_VOICE,
    FACE_CMD_PROMPT,
    FACE_CMD_WIDGET,
    FACE_CMD_DISPLAY_STREAM,
} face_cmd_kind_t;

typedef struct {
    face_cmd_kind_t kind;

    bool has_id;
    bool id_is_string;
    int64_t id_num;
    char id_str[48];

    char face[24];
    float intensity;
    uint32_t ms;

    float x;
    float y;
    bool has_xy;

    float level;

    int width;
    int height;

    int hz;

    int percent;
    bool has_percent;

    bool has_enabled;
    bool enabled;

    bool has_chime;
    bool chime;

    bool has_talk;
    bool talk;

    char text[220];
    char style[16];
    char action[24];
    char path[96];
    int loops;
    bool has_loops;

    char tz[48];
    bool has_show_clock;
    bool show_clock;
    bool has_night_enabled;
    bool night_enabled;
    bool has_night_start;
    int night_start;
    bool has_night_end;
    int night_end;
    bool has_night_brightness;
    int night_brightness;

    bool has_timeout_s;
    uint32_t timeout_s;
    bool has_sleep;
    bool sleep_now;
    bool has_hud;
    bool hud_open;

    char token[96];
    bool has_token;

    char source[32];
    char state[24];
    char anim[24];
    char profile[24];
    int priority;
    bool has_priority;
    uint32_t ttl_ms;
    bool has_ttl_ms;
    bool has_eye_contact;
    bool eye_contact;
    bool pip;
    bool has_pip;

    /* Zero-copy slice into the caller's input buffer for base64 WAV/PCM data. */
    const char *wav_b64;
    size_t wav_b64_len;

    char error[96];
} face_cmd_t;

/* Parse one command line (JSON object or plain-text shorthand).
 * Returns 0 on success, -1 on error (with out->error populated; out->id*
 * is still preserved whenever it was parsed before the error). */
int face_proto_parse(const char *line, size_t len, face_cmd_t *out);

/* Escape src as JSON string contents (without surrounding quotes).
 * Returns the number of bytes written (excluding NUL). */
size_t face_proto_json_escape(char *dst, size_t cap, const char *src);

/* Write the opening {"id":...,"ok":true or {"ok":true (or false) without the
 * closing brace, so callers can append extra comma-prefixed fields.
 * Returns the number of bytes written (excluding NUL). */
size_t face_proto_prefix(char *buf, size_t cap, const face_cmd_t *cmd, bool ok);

/* Write a complete newline-terminated JSON error response. */
size_t face_proto_error(char *buf, size_t cap, const face_cmd_t *cmd, const char *message);

/* Write a complete newline-terminated JSON touch event. */
size_t face_proto_touch_event(char *buf, size_t cap, int x, int y, int count);

/* Write a complete newline-terminated JSON touch event with a face zone name. */
size_t face_proto_touch_event_zoned(char *buf, size_t cap, int x, int y, int count, const char *zone);

/* Write a complete newline-terminated JSON media_done event. */
size_t face_proto_media_event(char *buf, size_t cap, const char *reason);

/* Write a complete newline-terminated JSON prompt_reply event. */
size_t face_proto_prompt_reply_event(char *buf, size_t cap, const char *prompt_id,
                                     const char *button_id, const char *label);

/* Strict, length-aware typed JSON decoders for HTTP admin endpoints.
 * All reject malformed JSON, wrong types, trailing garbage, and out-of-range
 * numbers without relying on NUL-terminated input. Return 0 on success, -1 on error. */
typedef struct {
    bool has_brightness;
    int brightness;       /* 5..100 */
    bool has_volume;
    int volume;           /* 0..100 */
    bool has_timeout_s;
    uint32_t timeout_s;   /* 0..86400 */
    bool has_sound;
    bool sound;
    bool has_hud;
    bool hud_open;
    bool has_sleep;
    bool sleep_now;
    bool has_wake;
    bool wake_now;
} face_settings_patch_t;

int face_proto_parse_settings(const char *json, size_t len, face_settings_patch_t *out,
                              char *err, size_t err_cap);

/* Empty/whitespace or {} returns 0 with *has_enabled = false (toggle). */
int face_proto_parse_mirror(const char *json, size_t len, bool *has_enabled,
                            bool *enabled, char *err, size_t err_cap);

/* Strict clock-only JSON patch parser; rejects any non-"clock" cmd field. */
int face_proto_parse_clock(const char *json, size_t len, face_cmd_t *out,
                           char *err, size_t err_cap);

/* 32-bit overflow-safe VCAF container header & frame table validator.
 * Returns 0 if valid, -1 if malformed or truncated. */
int face_proto_validate_vcaf_header(const uint8_t *data, size_t len,
                                    int *w_out, int *h_out, int *count_out);

/* Strict vision patch decoder for POST /api/vision. */
int face_proto_parse_vision(const char *json, size_t len,
                            bool *has_enabled, bool *enabled,
                            bool *has_eye_contact, bool *eye_contact,
                            char *err, size_t err_cap);

/* Strict agent runtime decoder for POST /api/agent.
 * Accepts cmd: activity, perform, personality/profile, agents/release/clear. */
int face_proto_parse_agent(const char *json, size_t len, face_cmd_t *out,
                           char *err, size_t err_cap);

/* POD spec structs for prompt & widget HTTP JSON decoders (no circular deps). */
#define FACE_PROTO_MAX_PROMPT_BUTTONS 4
#define FACE_PROTO_MAX_WIDGET_ITEMS   6

typedef struct {
    char id[24];
    char label[32];
    char style[16]; /* "primary", "danger", "neutral", "success" */
} face_prompt_button_spec_t;

typedef struct {
    char id[32];
    char title[64];
    char body[220];
    uint32_t timeout_ms;
    bool has_timeout_ms;
    int button_count; /* 1..4 */
    face_prompt_button_spec_t buttons[FACE_PROTO_MAX_PROMPT_BUTTONS];
} face_prompt_spec_t;

typedef struct {
    char label[40];
    char value[24];
    int status; /* 0=pending, 1=active, 2=done, 3=failed */
} face_widget_item_spec_t;

typedef struct {
    char kind[16]; /* "progress", "checklist", "metrics", "none" */
    char title[48];
    char subtitle[96];
    int value;     /* 0..100 */
    bool has_value;
    uint32_t ttl_ms;
    bool has_ttl_ms;
    int item_count; /* 0..6 */
    face_widget_item_spec_t items[FACE_PROTO_MAX_WIDGET_ITEMS];
} face_widget_spec_t;

/* Strict length-aware JSON decoder for POST /api/prompt. */
int face_proto_parse_prompt(const char *json, size_t len, face_prompt_spec_t *out,
                            char *err, size_t err_cap);

/* Strict length-aware JSON decoder for POST /api/widget. */
int face_proto_parse_widget(const char *json, size_t len, face_widget_spec_t *out,
                            char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif
