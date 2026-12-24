/*
 * kag_client.h — Complete Kagamian host client matching FaceClient in
 * tools/face_ctl.py across all Milestones M1..M28 (TCP JSON-RPC, WS, HTTP,
 * authenticated event streams M-1, prompt_wait H-12, synth <=24 notes R2-M28-L2,
 * scrapbook strict bool + id+all reject M28-H1, scrapbook ID validation M28-L2).
 */
#ifndef KAG_CLIENT_H
#define KAG_CLIENT_H

#include "kag_json.h"
#include "kag_net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KAG_DEFAULT_HOST      "kagamian.local"
#define KAG_DEFAULT_TCP_PORT  5555u
#define KAG_DEFAULT_HTTP_PORT 80u
#define KAG_DEFAULT_VOICE_PORT 82u
#define KAG_DEFAULT_DISPLAY_PORT 83u

#define KAG_SYNTH_MAX_NOTES   24u
#define KAG_PACK_MAX_BYTES    (48u * 1024u)
#define KAG_SPEAK_MAX_BYTES   (512u * 1024u)

typedef enum {
    KAG_TRANSPORT_TCP  = 0,
    KAG_TRANSPORT_WS   = 1,
    KAG_TRANSPORT_HTTP = 2,
} kag_transport_t;

typedef struct {
    char            host[256];
    uint16_t        tcp_port;
    uint16_t        http_port;
    char            token[256];
    int             timeout_ms;
    uint32_t        next_id;
    kag_http_conn_t http_conn;
    bool            http_conn_open;
    pthread_mutex_t http_lock;
    bool            http_lock_init;
} kag_client_t;

/* Initialize client. NULL/0 arguments fall back to FACE_HOST/FACE_TCP_PORT/
 * FACE_HTTP_PORT/FACE_TOKEN env vars and built-in defaults.
 * Lifecycle contract: once initialized, kag_client_t is non-copyable (it owns
 * an initialized pthread_mutex_t and persistent HTTP socket). Callers must
 * ensure all concurrent requests finish/join before calling kag_client_close(). */
void kag_client_init(kag_client_t *c, const char *host, uint16_t tcp_port,
                     uint16_t http_port, const char *token, int timeout_ms);

/* Close any persistent keep-alive HTTP connection and destroy internal lock.
 * Safe to call multiple times, on NULL, or on a zero-initialized struct.
 * Must only be called after all threads using this client have joined. */
void kag_client_close(kag_client_t *c);

/* ---------- Core RPC / HTTP / Event Stream ---------- */

kag_json_t *kag_client_send_tcp(kag_client_t *c, const kag_json_t *payload,
                                char *err, size_t err_cap);
kag_json_t *kag_client_send_tcp_raw(kag_client_t *c, const char *raw_line,
                                    char *err, size_t err_cap);
kag_json_t *kag_client_send_ws(kag_client_t *c, const kag_json_t *payload,
                               char *err, size_t err_cap);
kag_json_t *kag_client_send_http(kag_client_t *c, const kag_json_t *payload,
                                 char *err, size_t err_cap);
kag_json_t *kag_client_send(kag_client_t *c, const kag_json_t *payload,
                            kag_transport_t transport, char *err, size_t err_cap);

kag_json_t *kag_client_http_json(kag_client_t *c, const char *method,
                                 const char *path, const kag_json_t *body,
                                 char *err, size_t err_cap);

int kag_client_http_get_bytes(kag_client_t *c, const char *path,
                              uint8_t **out_buf, size_t *out_len,
                              char *err, size_t err_cap);

/* Auth-aware WS (with automatic authenticated TCP M-1 fallback) event stream. */
typedef struct {
    bool         use_ws;
    kag_ws_t     ws;
    int          tcp_fd;
    kag_buf_t    tcp_buf;
    kag_json_t **pending;
    size_t       pending_len;
    size_t       pending_cap;
    int          recv_timeout_ms;
} kag_event_stream_t;

int  kag_client_event_stream_open(kag_client_t *c, kag_event_stream_t *es,
                                  kag_transport_t transport,
                                  int connect_timeout_ms, int recv_timeout_ms,
                                  char *err, size_t err_cap);
int  kag_client_event_stream_recv(kag_event_stream_t *es, int timeout_ms,
                                  kag_json_t **event_out);
void kag_client_event_stream_close(kag_event_stream_t *es);

/* ---------- Normalization Helpers (shared with CLI/MCP/Desk) ---------- */

kag_json_t *kag_normalize_prompt_buttons(const kag_json_t *buttons);
kag_json_t *kag_normalize_widget_items(const kag_json_t *items, const char *kind);
kag_json_t *kag_normalize_mind_nodes(const kag_json_t *nodes);
kag_json_t *kag_normalize_mind_edges(const kag_json_t *edges);
kag_json_t *kag_normalize_mind_packets(const kag_json_t *packets);
kag_json_t *kag_normalize_canvas_strokes(const kag_json_t *strokes);
kag_json_t *kag_normalize_canvas_callouts(const kag_json_t *callouts);

/* Strictly validates synth notes array (<= 24 entries, R2-M28-L2).
 * Returns normalized JSON array on success, or NULL with err set. */
kag_json_t *kag_normalize_synth_notes(const kag_json_t *notes, char *err, size_t err_cap);

/* ---------- Core Face / Audio / Camera / System Methods (M1..M15) ---------- */

kag_json_t *kag_client_http_info(kag_client_t *c, char *err, size_t err_cap);
int         kag_client_snapshot_jpeg(kag_client_t *c, uint8_t **out_buf, size_t *out_len,
                                     char *err, size_t err_cap);
int         kag_client_screenshot_jpeg(kag_client_t *c, uint8_t **out_buf, size_t *out_len,
                                       char *err, size_t err_cap);
int         kag_client_stream_url(const kag_client_t *c, char *out_url, size_t cap);

kag_json_t *kag_client_express(kag_client_t *c, const char *face, double intensity,
                               int hold_ms, bool chime, kag_transport_t transport,
                               char *err, size_t err_cap);
kag_json_t *kag_client_mood(kag_client_t *c, const char *face,
                            kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_look(kag_client_t *c, double x, double y,
                            kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_talk(kag_client_t *c, double level,
                            kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_simple_cmd(kag_client_t *c, const char *cmd,
                                  kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_brightness(kag_client_t *c, int percent,
                                  kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_poke(kag_client_t *c, int x, int y,
                            kag_transport_t transport, char *err, size_t err_cap);

/* enabled_opt: <0 query only, 0 off, >0 on. */
kag_json_t *kag_client_sound(kag_client_t *c, int enabled_opt,
                             kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_chime(kag_client_t *c, const char *face,
                             kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_tone(kag_client_t *c, int hz, int ms,
                            kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_volume(kag_client_t *c, int percent,
                              kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_play_wav_bytes(kag_client_t *c, const uint8_t *wav, size_t wav_len,
                                      kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_mic_record(kag_client_t *c, int ms,
                                  kag_transport_t transport, char *err, size_t err_cap);

kag_json_t *kag_client_say(kag_client_t *c, const char *text, int ms,
                           const char *style, const char *face, bool talk,
                           kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_clear_text(kag_client_t *c, kag_transport_t transport,
                                  char *err, size_t err_cap);

kag_json_t *kag_client_clear_media(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_media_state(kag_client_t *c, kag_transport_t transport,
                                   char *err, size_t err_cap);
kag_json_t *kag_client_show_media_bytes(kag_client_t *c, const uint8_t *data, size_t len,
                                        int ms, const char *caption,
                                        const char *after_face, int after_ms,
                                        const char *after_say, bool dismiss_on_touch,
                                        bool pip, char *err, size_t err_cap);
kag_json_t *kag_client_show_media(kag_client_t *c, const char *source, int ms,
                                  const char *caption, const char *after_face,
                                  int after_ms, const char *after_say,
                                  bool dismiss_on_touch, bool raw,
                                  int max_w, int max_h, int max_frames,
                                  int fps, int quality, bool pip,
                                  char *err, size_t err_cap);

kag_json_t *kag_client_sd(kag_client_t *c, const char *action, const char *path,
                          kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_eth_status(kag_client_t *c, kag_transport_t transport,
                                  char *err, size_t err_cap);

/* ---------- Face Packs, Presets & Animations ---------- */

kag_json_t *kag_client_get_pack(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_load_pack_json(kag_client_t *c, const char *json_text,
                                      size_t json_len, bool persist,
                                      char *err, size_t err_cap);
kag_json_t *kag_client_load_pack_file(kag_client_t *c, const char *path, bool persist,
                                      char *err, size_t err_cap);
kag_json_t *kag_client_reset_pack(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_list_presets(const char *presets_dir, char *err, size_t err_cap);
kag_json_t *kag_client_load_preset(kag_client_t *c, const char *presets_dir,
                                   const char *name_or_id, bool persist,
                                   char *err, size_t err_cap);

kag_json_t *kag_client_animate(kag_client_t *c, const char *name, int loops,
                               kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_stop_anim(kag_client_t *c, kag_transport_t transport,
                                 char *err, size_t err_cap);
kag_json_t *kag_client_animations(kag_client_t *c, kag_transport_t transport,
                                  char *err, size_t err_cap);

/* ---------- Clock, Settings, Speak, PTT, Mirror, Vision, Voice ---------- */

kag_json_t *kag_client_clock_get(kag_client_t *c, char *err, size_t err_cap);
/* For optional ints/bools: pass < 0 to omit from payload. */
kag_json_t *kag_client_clock_set(kag_client_t *c, const char *tz,
                                 int overlay_opt, int night_enabled_opt,
                                 int night_start_opt, int night_end_opt,
                                 int night_brightness_opt,
                                 char *err, size_t err_cap);

typedef struct {
    bool has_brightness; int  brightness;
    bool has_volume;     int  volume;
    bool has_sound;      bool sound;
    bool has_timeout_s;  int  timeout_s;
    bool has_sleep;      bool sleep_now;
    bool has_wake;       bool wake_now;
    bool has_hud;        bool hud;
} kag_settings_req_t;

kag_json_t *kag_client_settings_get(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_settings_set(kag_client_t *c, const kag_settings_req_t *req,
                                    char *err, size_t err_cap);

kag_json_t *kag_client_speak_wav(kag_client_t *c, const uint8_t *wav, size_t wav_len,
                                 const char *text, const char *face, const char *style,
                                 int ms, bool async_play, char *err, size_t err_cap);
kag_json_t *kag_client_speak_tts(kag_client_t *c, const char *text, const char *face,
                                 const char *style, int ms, bool silent,
                                 char *err, size_t err_cap);
kag_json_t *kag_client_speak_stop(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_mic_start(kag_client_t *c, int max_ms, char *err, size_t err_cap);
int         kag_client_mic_stop(kag_client_t *c, uint8_t **out_wav, size_t *out_len,
                                char *err, size_t err_cap);

kag_json_t *kag_client_mirror(kag_client_t *c, int enabled_opt,
                              kag_transport_t transport, char *err, size_t err_cap);
kag_json_t *kag_client_vision_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_vision(kag_client_t *c, int enabled_opt, int eye_contact_opt,
                              char *err, size_t err_cap);
kag_json_t *kag_client_voice_status(kag_client_t *c, char *err, size_t err_cap);

/* ---------- Agent Arbitration (M17..M20) ---------- */

kag_json_t *kag_client_activity(kag_client_t *c, const char *state, const char *source,
                                int priority, int ttl_ms, const char *detail,
                                char *err, size_t err_cap);
kag_json_t *kag_client_perform(kag_client_t *c, const char *source, int priority,
                               int ttl_ms, const char *face, const char *anim,
                               bool has_look, double look_x, double look_y,
                               const char *detail, char *err, size_t err_cap);
kag_json_t *kag_client_personality(kag_client_t *c, const char *profile,
                                   char *err, size_t err_cap);
kag_json_t *kag_client_agents(kag_client_t *c, const char *action, const char *source,
                              char *err, size_t err_cap);

/* ---------- Interactive Touch Prompt & Widgets & Display Stream (M21..M22) ---------- */

kag_json_t *kag_client_prompt(kag_client_t *c, const char *title, const char *body,
                              const kag_json_t *buttons, const char *prompt_id,
                              int timeout_ms, kag_transport_t transport,
                              char *err, size_t err_cap);
kag_json_t *kag_client_prompt_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_prompt_clear(kag_client_t *c, char *err, size_t err_cap);
/* Opens WS/TCP listener before posting prompt; enforces H-12 timeout semantics. */
kag_json_t *kag_client_prompt_wait(kag_client_t *c, const char *title, const char *body,
                                   const kag_json_t *buttons, const char *prompt_id,
                                   int timeout_ms, kag_transport_t transport,
                                   char *err, size_t err_cap);

kag_json_t *kag_client_widget(kag_client_t *c, const char *kind, const char *title,
                              const char *subtitle, int value, const kag_json_t *items,
                              int ttl_ms, char *err, size_t err_cap);
kag_json_t *kag_client_widget_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_widget_clear(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_display_stream_status(kag_client_t *c, char *err, size_t err_cap);

/* ---------- Glass Mind & Swarm Terrarium (M23) ---------- */

kag_json_t *kag_client_mind_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_mind(kag_client_t *c, const char *mode, const char *title,
                            const kag_json_t *nodes, const kag_json_t *edges,
                            const kag_json_t *packets, bool patch,
                            char *err, size_t err_cap);
kag_json_t *kag_client_mind_clear(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_wait_mind_tap(kag_client_t *c, int timeout_ms,
                                     const char *node_filter,
                                     const char *const *actions_filter,
                                     size_t n_actions, kag_transport_t transport,
                                     char *err, size_t err_cap);

/* ---------- Shared Tactile Canvas & Desk Look (M24) ---------- */

kag_json_t *kag_client_canvas_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_canvas(kag_client_t *c, const char *mode, const char *title,
                              int clear_user_opt, int clear_ai_opt,
                              const kag_json_t *ai_strokes, const kag_json_t *callouts,
                              char *err, size_t err_cap);
kag_json_t *kag_client_canvas_clear(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_canvas_export(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_desk_look(kag_client_t *c, const char *title, const char *prompt,
                                 char *err, size_t err_cap);
kag_json_t *kag_client_wait_canvas_send(kag_client_t *c, int timeout_ms,
                                        kag_transport_t transport,
                                        char *err, size_t err_cap);

/* ---------- Procedural Synth (M25, R2-M28-L2 <= 24 notes) ---------- */

kag_json_t *kag_client_synth_status(kag_client_t *c, char *err, size_t err_cap);
/* duration_ms_opt < 0 omits duration_ms. */
kag_json_t *kag_client_synth(kag_client_t *c, const char *motif, const char *ambient,
                             int duration_ms_opt, const kag_json_t *notes,
                             char *err, size_t err_cap);
kag_json_t *kag_client_synth_stop(kag_client_t *c, char *err, size_t err_cap);

/* ---------- Living Room Sense (M26) ---------- */

kag_json_t *kag_client_sense_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_sense(kag_client_t *c, int room_sync_opt, int acoustic_opt,
                             int gestures_opt, int auto_pause_opt,
                             char *err, size_t err_cap);

/* ---------- Living Desk World & Physical Scrapbook (M27, M28-H1/L2) ---------- */

kag_json_t *kag_client_world_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_world(kag_client_t *c, int active_opt,
                             const char *idle_mode, const char *scene,
                             char *err, size_t err_cap);

kag_json_t *kag_client_scrapbook_list(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_scrapbook_pin(kag_client_t *c, const char *title, const char *note,
                                     const char *source, const char *mood,
                                     char *err, size_t err_cap);
kag_json_t *kag_client_scrapbook_show(kag_client_t *c, int index_opt,
                                      const char *card_id, char *err, size_t err_cap);
kag_json_t *kag_client_scrapbook_clear(kag_client_t *c, char *err, size_t err_cap);
/* Enforces M28-H1 (rejects id + delete_all) & M28-L2 (strict scrapbook ID). */
kag_json_t *kag_client_scrapbook_delete(kag_client_t *c, const char *card_id,
                                        bool delete_all, char *err, size_t err_cap);
/* Enforces M28-H1 strict JSON bool on "all" + strict string on "id" + id+all reject. */
kag_json_t *kag_client_scrapbook_delete_from_json(kag_client_t *c, const kag_json_t *args,
                                                  char *err, size_t err_cap);
int         kag_client_scrapbook_download(kag_client_t *c, const char *card_id,
                                          uint8_t **out_jpeg, size_t *out_len,
                                          char *err, size_t err_cap);

/* ---------- Opt-In Hardware Expansion (M28) ---------- */

kag_json_t *kag_client_hw_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_hw_config(kag_client_t *c, const kag_json_t *cfg,
                                 char *err, size_t err_cap);
kag_json_t *kag_client_hw_servo(kag_client_t *c, bool has_pan, double pan_deg,
                                bool has_tilt, double tilt_deg,
                                const char *gesture, int track_eyes_opt,
                                char *err, size_t err_cap);
kag_json_t *kag_client_hw_aura(kag_client_t *c, const char *mode, const char *color,
                               int brightness_opt, int mood_sync_opt,
                               char *err, size_t err_cap);
kag_json_t *kag_client_hw_env(kag_client_t *c, char *err, size_t err_cap);

/* ---------- Touch Wait, PTT & Streaming OTA ---------- */

kag_json_t *kag_client_wait_touch_event(kag_client_t *c,
                                        const char *const *events, size_t n_events,
                                        int timeout_ms, char *err, size_t err_cap);
kag_json_t *kag_client_listen_ptt(kag_client_t *c, int max_ms, const char *out_path,
                                  int timeout_ms, char *err, size_t err_cap);
kag_json_t *kag_client_upload_ota(kag_client_t *c, const char *bin_path,
                                  bool rollback_test, int wait_ms,
                                  char *err, size_t err_cap);

/* ---------- RuView Wi-Fi CSI & C6 Coprocessor OTA (M29) ---------- */

kag_json_t *kag_client_ruview_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_ruview_set(kag_client_t *c, const kag_json_t *body,
                                  char *err, size_t err_cap);
kag_json_t *kag_client_ruview_clear(kag_client_t *c, bool stop_sensing,
                                    char *err, size_t err_cap);
kag_json_t *kag_client_c6_ota_status(kag_client_t *c, char *err, size_t err_cap);
kag_json_t *kag_client_c6_ota_upload(kag_client_t *c, const char *bin_path,
                                     int wait_ms, char *err, size_t err_cap);

/* ---------- Kagamian OS App Launcher ---------- */

kag_json_t *kag_client_launcher_status(kag_client_t *cli, char *err, size_t err_cap);
kag_json_t *kag_client_launcher_set(kag_client_t *cli, const kag_json_t *body,
                                    char *err, size_t err_cap);
kag_json_t *kag_client_launcher_app(kag_client_t *cli, const kag_json_t *body,
                                    char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* KAG_CLIENT_H */
