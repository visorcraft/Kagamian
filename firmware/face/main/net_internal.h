/*
 * net_internal.h: internal declarations shared across net_conn.c,
 * net_stream.c, and net_http.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"
#include "net_server.h"

#define TCP_INIT_BUF_CAP   1024
#define TCP_MAX_BUF_CAP    (256 * 1024)
#define WS_MAX_FRAME_CAP   (768 * 1024)

/* Provided by net_conn.c */
esp_err_t net_ensure_nvs(void);
void net_schedule_restart(uint32_t delay_ms);
void net_services_start(void);
int net_get_ws_client_count(void);
int net_get_tcp_client_count(void);
void net_url_decode(char *dst, size_t cap, const char *src);
bool net_read_http_headers(int fd, char *buf, size_t cap, int64_t deadline_ms);
bool net_extract_http_header(const char *req, const char *name, char *out, size_t cap);
bool net_extract_query_param(const char *req, const char *key, char *out, size_t cap);
bool net_check_raw_req_auth(const char *req);
uint32_t net_auth_generation(void);
bool net_auth_verify_gen(const char *provided, uint32_t *gen_out);
void net_mark_tcp_stopped(void);
void net_mark_mjpeg_stopped(void);
void net_mark_voice_stopped(void);
void net_mark_display_stopped(void);

/* Provided by net_stream.c */
esp_err_t net_stream_init(void);
esp_err_t net_stream_start_tcp(void);
esp_err_t net_stream_start_mjpeg(void);
esp_err_t net_voice_start(void);
esp_err_t net_display_start(void);
void net_on_touch_event(const char *event_name, int x, int y,
                        int count, const char *zone, uint32_t hold_ms);
void net_on_media_done(const char *reason);
void net_on_presence_event(bool present, float x, float y, float confidence);
void net_on_prompt_reply(const char *id, const char *button,
                         const char *label, bool timed_out);
void net_on_attention_event(const char *kind, float x, float y,
                            float motion, float confidence);
void net_on_mind_tap_event(const char *node_id, const char *action, bool pinned);
void net_on_canvas_send_event(const char *mode, int strokes, int points, bool has_photo);
void net_on_sense_event(const char *kind, const char *source, float confidence,
                        float ambient_db, const char *room_mood);
void net_on_ruview_event(const char *kind, bool present, int n_persons,
                         bool fall_alert, float breathing_bpm,
                         float heartrate_bpm, float motion_energy);
void net_on_app_launch_event(const char *id, const char *label, const char *kind, bool running);
void net_on_app_close_event(const char *id, const char *reason);
bool net_ws_register_fd(int fd);
bool net_ws_register_fd_gen(int fd, uint32_t auth_gen);
void net_ws_unregister_fd(int fd);
bool net_ws_is_registered(int fd);
void net_ws_close_cb(httpd_handle_t hd, int sockfd);
void net_ws_set_httpd(httpd_handle_t hd);
void net_ws_broadcast_text(const char *msg, size_t len);
int net_ws_client_count(void);
int net_tcp_client_count(void);
uint32_t net_events_dropped_count(void);

/* Provided by net_http.c */
esp_err_t net_http_start(void);
esp_err_t net_http_stop(void);
httpd_handle_t net_http_handle(void);
bool net_http_check_auth(httpd_req_t *req);
bool net_http_check_auth_gen(httpd_req_t *req, uint32_t *gen_out);
esp_err_t net_http_send_unauthorized(httpd_req_t *req);
void net_http_get_query_decoded(const char *query, const char *key,
                                char *dst, size_t cap);
uint8_t *net_http_recv_body_psram(httpd_req_t *req, size_t max_bytes, size_t *out_len,
                                  int64_t deadline_ms);
esp_err_t net_http_send_json_err(httpd_req_t *req, const char *status, const char *msg);
void net_http_drain_small_body(httpd_req_t *req);

/* Provided by net_m23.c */
esp_err_t net_m23_register_routes(httpd_handle_t hd);
