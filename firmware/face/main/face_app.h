/*
 * The face application: the expression engine, the renderer and the animation
 * loop, plus the commands that drive them.
 *
 * The loop runs once per screen frame: it waits for the frame boundary, moves
 * the engine forward, draws into the frame buffer that is not being shown and,
 * if anything changed, makes that buffer the shown one. It runs on the second
 * CPU core, so that console and network traffic never stall the animation.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "face_canvas.h"
#include "face_mind.h"
#include "face_proto.h"
#include "face_text.h"

typedef struct {
    int fps;
    int shown;
    int32_t draw_us;
    int32_t max_draw_us;
    int32_t show_us;
    int32_t plate_us;
    int32_t restore_us;
    int32_t features_us;
    long pixels;
    int touches;
    bool sound_enabled;
    int brightness;
    int volume;
    uint32_t timeout_s;
    bool sleeping;
    bool hud_open;
    bool mirror_active;
    bool cam_active;
    bool mic_active;
    bool vision_enabled;
    bool eye_contact;
    bool person_present;
    bool offline;
    char profile[24];
    char mood[24];
    char showing[24];
    char pack_id[32];
    char pack_name[48];
    char anim[24];
} face_app_stats_t;

/* Called outside s_engine_lock whenever a new touch occurs. Must not block. */
typedef void (*face_touch_cb_t)(int x, int y, int count, const char *zone);
/* Extended touch event callback for "touch", "touch_hold", and "touch_up". */
typedef void (*face_touch_event_cb_t)(const char *event_type, int x, int y,
                                      int count, const char *zone, uint32_t hold_ms);
/* Anonymous vision presence callback. */
typedef void (*face_presence_cb_t)(bool present, float x, float y, float confidence);
/* Proactive vision attention callback ("wave" / "approach"). */
typedef void (*face_attention_cb_t)(const char *kind, float x, float y,
                                    float motion, float confidence);
/* Interactive touch prompt reply callback (button tap or timeout). */
typedef void (*face_prompt_reply_cb_t)(const char *id, const char *button,
                                       const char *label, bool timed_out);
/* M23 Glass Mind / Swarm tap, pin, dismiss, exit callback. */
typedef void (*face_mind_tap_cb_t)(const char *node_id, const char *action, bool pinned);
/* M24 Tactile Canvas / Desk Look send callback. */
typedef void (*face_canvas_send_cb_t)(const char *mode, int strokes, int points, bool has_photo);
/* M26 Living Room Sense acoustic & vision gesture cue callback. */
typedef void (*face_sense_cb_t)(const char *kind, const char *source, float confidence,
                                float ambient_db, const char *room_mood);
/* M29 RuView Wi-Fi CSI presence / departure / fall event callback. */
typedef void (*face_ruview_event_cb_t)(const char *kind, bool present, int n_persons,
                                       bool fall_alert, float breathing_bpm,
                                       float heartrate_bpm, float motion_energy);

/* Start the animation. Call display_init() first. Returns ESP_OK or an error. */
esp_err_t face_app_start(void);

/* Handle one console command given as words. Returns 1 if the command was one
 * of the face's (and a reply was printed), 0 if it was not recognised. */
int face_app_command(int argc, char **argv);

/* Show bright colour bars instead of the face, so that a person looking at the
 * screen can tell at once whether a picture reaches the glass. */
void face_app_pattern(bool on);

/* Stop the animation. The screen itself keeps running; face_app_start() starts
 * the animation again. Returns true if the Core-1 render task exited cleanly. */
bool face_app_stop(void);

/* React as if a finger had touched the glass at this point of the screen. */
void face_app_poke(int x, int y);

/* How many times the screen has been touched since the board started. */
int face_app_touch_count(void);

/* Thread-safe accessors shared by console, TCP, WebSocket, and HTTP. */
void face_app_get_stats(face_app_stats_t *out);
int face_app_express(const char *name, float intensity, uint32_t hold_ms, bool play_chime);
int face_app_set_mood(const char *name);
void face_app_look(float x, float y);
void face_app_talk(float level);
void face_app_blink(void);
void face_app_set_sound(bool on);
bool face_app_get_sound(void);
void face_app_set_touch_callback(face_touch_cb_t cb);
void face_app_set_touch_event_callback(face_touch_event_cb_t cb);
void face_app_set_clock_config(bool overlay, bool night_enabled,
                               int night_start, int night_end, int night_brightness);
void face_app_set_net_status(bool wifi_connected, int wifi_rssi,
                             const char *ssid, const char *ip,
                             bool eth_connected, const char *eth_ip);
void face_app_set_day_brightness(int percent);
int face_app_get_day_brightness(void);
void face_app_set_volume_pref(int percent, bool save_nvs);
void face_app_set_sound_pref(bool on, bool save_nvs);
void face_app_set_screen_timeout(uint32_t seconds, bool save_nvs);
uint32_t face_app_get_screen_timeout(void);
void face_app_flush_prefs(void);
void face_app_wake(void);
void face_app_sleep(void);
bool face_app_is_sleeping(void);
void face_app_set_hud_open(bool open);
bool face_app_is_hud_open(void);
esp_err_t face_app_set_mirror(bool on);
bool face_app_is_mirror(void);
bool face_app_is_healthy(void);

/* Anonymous vision & eye-contact controls (M17). */
esp_err_t face_app_set_vision(bool enabled, bool eye_contact, bool update_eye_contact);
void face_app_get_vision(bool *enabled, bool *eye_contact, bool *present,
                         float *x, float *y, float *confidence);
void face_app_set_presence_callback(face_presence_cb_t cb);
void face_app_set_attention_callback(face_attention_cb_t cb);

/* Interactive touch prompt card (M20). */
int face_app_show_prompt(const face_prompt_spec_t *spec);
void face_app_clear_prompt(void);
int face_app_prompt_status_json(char *out, size_t cap);
void face_app_set_prompt_reply_callback(face_prompt_reply_cb_t cb);
bool face_app_prompt_button_center(int idx, int *x, int *y);

/* Native progress / checklist / metrics widgets (M21). */
int face_app_show_widget(const face_widget_spec_t *spec);
void face_app_clear_widget(void);
int face_app_widget_status_json(char *out, size_t cap);

/* Semantic agent runtime, arbitration & personality profiles (M18). */
int face_app_set_activity(const char *source, const char *state, const char *detail,
                          int priority, uint32_t ttl_ms, bool *applied_out,
                          char *preempted_by, size_t preempted_cap);
bool face_app_perform(const char *source, int priority, uint32_t ttl_ms,
                      const char *expr, const char *anim, bool has_look,
                      float look_x, float look_y, const char *say_text,
                      char *preempted_by, size_t preempted_cap);
int face_app_set_personality(const char *name);
const char *face_app_get_personality(void);
bool face_app_release_agent(const char *source);
void face_app_clear_agents(void);
int face_app_agent_status_json(char *out, size_t cap);
bool face_app_is_offline(void);

/* Drive the live animated OTA download/install progress overlay (eyes track
 * the progress bar left-to-right; shimmer bar along the bottom edge). */
void face_app_set_ota_progress(bool active, int percent, const char *stage_text);

/* On-screen speech bubble / caption banner / toast. */
void face_app_say(const char *text, uint32_t ms, face_text_style_t style,
                  const char *face_name, bool auto_talk);
void face_app_clear_text(void);

/* Custom face packs and keyframe animations. */
int face_app_apply_pack_json(const char *json, size_t len, bool persist,
                             char *err_buf, size_t err_len);
int face_app_reset_pack(void);
int face_app_get_pack_summary(char *out, size_t out_len);
int face_app_animate(const char *name, int loops);
void face_app_stop_anim(void);
int face_app_expression_list_json(char *out, size_t out_len);
int face_app_animation_list_json(char *out, size_t out_len);

/* M23: Glass Mind & Swarm Terrarium (PSRAM state, guarded by overlay lock). */
typedef void (*face_mind_mutate_fn_t)(face_mind_t *m, void *ctx);
void face_app_set_mind_tap_callback(face_mind_tap_cb_t cb);
esp_err_t face_app_mind_mutate(bool activate, face_mind_mutate_fn_t fn, void *ctx);
void face_app_mind_clear(void);
int face_app_mind_status_json(char *out, size_t cap);
bool face_app_mind_is_active(void);

/* M24: Shared Tactile Canvas & Desk Vision Look (lazy PSRAM backdrop, 0 KB when idle). */
typedef void (*face_canvas_mutate_fn_t)(face_canvas_t *c, void *ctx);
void face_app_set_canvas_send_callback(face_canvas_send_cb_t cb);
esp_err_t face_app_canvas_mutate(bool activate, bool release_bg,
                                 face_canvas_mutate_fn_t fn, void *ctx);
void face_app_canvas_clear(void);
esp_err_t face_app_desk_look(const char *title, int *photo_w, int *photo_h, size_t *photo_bytes);
int face_app_canvas_status_json(char *out, size_t cap);
int face_app_canvas_export_json(char *out, size_t cap);
bool face_app_canvas_is_active(void);

/* M26: Living Room Sense (all default OFF; acoustic task runs ONLY when acoustic=true). */
typedef struct {
    bool has_room_sync;
    bool room_sync;
    bool has_acoustic;
    bool acoustic;
    bool has_gestures;
    bool gestures;
    bool has_auto_pause_on_palm;
    bool auto_pause_on_palm;
} face_sense_cfg_patch_t;

void face_app_set_sense_callback(face_sense_cb_t cb);
esp_err_t face_app_set_sense(const face_sense_cfg_patch_t *patch);
int face_app_sense_status_json(char *out, size_t cap);
void face_app_get_sense_flags(bool *room_sync, bool *acoustic,
                              bool *gestures, bool *auto_pause_on_palm);

/* M27a: Living Desk World idle diorama (default inactive, idle_mode="sleep"). */
esp_err_t face_app_set_world(bool has_active, bool active,
                             const char *idle_mode, const char *scene);
int face_app_world_status_json(char *out, size_t cap);
bool face_app_world_is_active(void);

/* M27b: Physical Scrapbook viewer overlay (0 KB PSRAM when closed). */
esp_err_t face_app_scrapbook_show(int index);
void face_app_scrapbook_close(void);
void face_app_scrapbook_get_view(bool *showing, int *current_idx);
void face_app_scrapbook_clamp_after_delete(void);

/* Dismiss all interactive M23-M27 overlays cleanly (used before OTA / sleep). */
void face_app_clear_all_overlays(void);

/* M29: RuView Wi-Fi CSI human sensing (lazy PSRAM allocation; 0 KB when idle). */
void face_app_set_ruview_callback(face_ruview_event_cb_t cb);
esp_err_t face_app_ruview_set(bool has_active, bool active,
                              bool has_sensing, bool sensing,
                              bool has_c6, bool c6,
                              bool has_udp, bool udp,
                              uint8_t hz,
                              bool has_promisc, bool promisc,
                              bool has_react, bool react,
                              bool has_view_3d, bool view_3d,
                              bool recalibrate);
void face_app_ruview_clear(bool stop_sensing);
void face_app_ruview_ingest_packet(const uint8_t *data, size_t len,
                                   bool from_c6, int8_t fallback_rssi);
int face_app_ruview_status_json(char *out, size_t cap);
bool face_app_ruview_is_active(void);
bool face_app_ruview_is_sensing(void);

/* Kagamian OS app launcher & 2-way host companion. */
esp_err_t face_app_launcher_open(bool open);
esp_err_t face_app_launcher_launch(const char *id);
esp_err_t face_app_launcher_set_page(int page);
esp_err_t face_app_launcher_set_status(const char *msg);
esp_err_t face_app_launcher_heartbeat(const char *host_name);
esp_err_t face_app_launcher_upsert_app(const char *id, const char *label, const char *badge,
                                       const char *kind, const char *icon, uint32_t color_rgb,
                                       bool has_running, bool running);
esp_err_t face_app_launcher_remove_app(const char *id);
int face_app_launcher_status_json(char *out, size_t cap);
bool face_app_launcher_is_open(void);
bool face_app_os_host_connected(void);
