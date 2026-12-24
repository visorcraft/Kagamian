/*
 * net_stream.c: TCP JSON-lines server (:5555), dedicated async event
 * broadcaster (WS + TCP), priority-aware UI event queue with monotonic
 * sequence numbers, and dedicated MJPEG camera streaming server (:81/stream).
 */
#include "net_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "camera.h"
#include "cmd_dispatch.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "face_proto.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#define TAG "net_stream"

typedef struct {
    uint8_t kind; /* 0=touch, 1=media_done, 2=presence, 3=prompt_reply, 4=attention, 5=mind_tap, 6=canvas_send, 7=sense, 8=ruview, 9=app_launch, 10=app_close */
    bool priority; /* touch_up, touch_hold, media_done, presence, prompt_reply, attention, mind_tap, canvas_send, sense, ruview, app_launch, app_close */
    uint32_t seq;
    char event_name[16];
    int x;
    int y;
    int count;
    uint32_t hold_ms;
    float fx;
    float fy;
    float conf;
    float motion;
    bool present;
    bool timed_out;
    char zone[24];
    char prompt_id[32];
    char label[32];
} ui_evt_t;

typedef struct {
    int fd;
    bool authed;
    uint32_t auth_gen;
    char *buf;
    size_t len;
    size_t cap;
} tcp_client_t;

static QueueHandle_t s_touch_queue;
static portMUX_TYPE s_evt_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_evt_seq;
static uint32_t s_evt_dropped;

static SemaphoreHandle_t s_ws_lock;
static SemaphoreHandle_t s_tcp_tx_lock;
static httpd_handle_t s_httpd;
static int s_ws_fds[NET_MAX_WS_CLIENTS];
static uint32_t s_ws_auth_gen[NET_MAX_WS_CLIENTS];
static int s_tcp_bcast_fds[NET_MAX_TCP_CLIENTS];
static bool s_tcp_bcast_authed[NET_MAX_TCP_CLIENTS];
static uint32_t s_tcp_bcast_auth_gen[NET_MAX_TCP_CLIENTS];
static volatile int s_tcp_client_count;
static bool s_evt_task_started;

static bool send_all(int fd, const char *data, size_t len);
static void evt_bcast_task(void *arg);

esp_err_t net_stream_init(void)
{
    if (s_ws_lock == NULL) {
        s_ws_lock = xSemaphoreCreateMutex();
        for (int i = 0; i < NET_MAX_WS_CLIENTS; i++) {
            s_ws_fds[i] = -1;
            s_ws_auth_gen[i] = 0u;
        }
    }
    if (s_tcp_tx_lock == NULL) {
        s_tcp_tx_lock = xSemaphoreCreateMutex();
        for (int i = 0; i < NET_MAX_TCP_CLIENTS; i++) {
            s_tcp_bcast_fds[i] = -1;
            s_tcp_bcast_authed[i] = false;
            s_tcp_bcast_auth_gen[i] = 0u;
        }
    }
    if (s_touch_queue == NULL) {
        s_touch_queue = xQueueCreate(16, sizeof(ui_evt_t));
    }
    if (!s_evt_task_started && s_ws_lock != NULL && s_tcp_tx_lock != NULL && s_touch_queue != NULL) {
        if (xTaskCreatePinnedToCore(evt_bcast_task, "evt_bcast", 4096, NULL, 4, NULL, 0) == pdPASS) {
            s_evt_task_started = true;
        }
    }
    return (s_ws_lock != NULL && s_tcp_tx_lock != NULL && s_touch_queue != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
}

void net_ws_set_httpd(httpd_handle_t hd)
{
    s_httpd = hd;
}

uint32_t net_events_dropped_count(void)
{
    uint32_t d;
    portENTER_CRITICAL(&s_evt_mux);
    d = s_evt_dropped;
    portEXIT_CRITICAL(&s_evt_mux);
    return d;
}

static void enqueue_event(ui_evt_t *ev)
{
    if (s_touch_queue == NULL) return;
    portENTER_CRITICAL(&s_evt_mux);
    ev->seq = ++s_evt_seq;
    portEXIT_CRITICAL(&s_evt_mux);

    if (xQueueSend(s_touch_queue, ev, 0) != pdTRUE) {
        if (ev->priority) {
            /* Evict one oldest event so lifecycle events (touch_up/media_done) survive (F25). */
            ui_evt_t dropped;
            (void)xQueueReceive(s_touch_queue, &dropped, 0);
            (void)xQueueSend(s_touch_queue, ev, 0);
        }
        portENTER_CRITICAL(&s_evt_mux);
        s_evt_dropped++;
        portEXIT_CRITICAL(&s_evt_mux);
    }
}

void net_on_touch_event(const char *event_name, int x, int y,
                        int count, const char *zone, uint32_t hold_ms)
{
    const char *en = event_name ? event_name : "touch";
    ui_evt_t ev = {
        .kind = 0,
        .priority = (strcmp(en, "touch_up") == 0 || strcmp(en, "touch_hold") == 0),
        .x = x,
        .y = y,
        .count = count,
        .hold_ms = hold_ms,
    };
    snprintf(ev.event_name, sizeof(ev.event_name), "%s", en);
    snprintf(ev.zone, sizeof(ev.zone), "%s", zone ? zone : "face");
    enqueue_event(&ev);
}

void net_on_media_done(const char *reason)
{
    ui_evt_t ev = {
        .kind = 1,
        .priority = true,
    };
    snprintf(ev.zone, sizeof(ev.zone), "%s", reason ? reason : "done");
    enqueue_event(&ev);
}

void net_on_presence_event(bool present, float x, float y, float confidence)
{
    ui_evt_t ev = {
        .kind = 2,
        .priority = true,
        .present = present,
        .fx = x,
        .fy = y,
        .conf = confidence,
    };
    enqueue_event(&ev);
}

void net_on_prompt_reply(const char *id, const char *button,
                         const char *label, bool timed_out)
{
    ui_evt_t ev = {
        .kind = 3,
        .priority = true,
        .timed_out = timed_out,
    };
    snprintf(ev.prompt_id, sizeof(ev.prompt_id), "%s", id ? id : "");
    snprintf(ev.zone, sizeof(ev.zone), "%s", button ? button : "");
    snprintf(ev.label, sizeof(ev.label), "%s", label ? label : "");
    enqueue_event(&ev);
}

void net_on_attention_event(const char *kind, float x, float y,
                            float motion, float confidence)
{
    ui_evt_t ev = {
        .kind = 4,
        .priority = true,
        .fx = x,
        .fy = y,
        .motion = motion,
        .conf = confidence,
    };
    snprintf(ev.zone, sizeof(ev.zone), "%s", kind ? kind : "attention");
    enqueue_event(&ev);
}

void net_on_mind_tap_event(const char *node_id, const char *action, bool pinned)
{
    ui_evt_t ev = {
        .kind = 5,
        .priority = true,
        .present = pinned,
    };
    snprintf(ev.prompt_id, sizeof(ev.prompt_id), "%s", node_id ? node_id : "");
    snprintf(ev.zone, sizeof(ev.zone), "%s", action ? action : "tap");
    enqueue_event(&ev);
}

void net_on_canvas_send_event(const char *mode, int strokes, int points, bool has_photo)
{
    ui_evt_t ev = {
        .kind = 6,
        .priority = true,
        .x = strokes,
        .y = points,
        .present = has_photo,
    };
    snprintf(ev.zone, sizeof(ev.zone), "%s", mode ? mode : "draw");
    enqueue_event(&ev);
}

void net_on_sense_event(const char *kind, const char *source, float confidence,
                        float ambient_db, const char *room_mood)
{
    ui_evt_t ev = {
        .kind = 7,
        .priority = true,
        .conf = confidence,
        .fx = ambient_db,
    };
    snprintf(ev.zone, sizeof(ev.zone), "%s", kind ? kind : "sense");
    snprintf(ev.event_name, sizeof(ev.event_name), "%s", source ? source : "sense");
    snprintf(ev.label, sizeof(ev.label), "%s", room_mood ? room_mood : "indoor");
    enqueue_event(&ev);
}

void net_on_ruview_event(const char *kind, bool present, int n_persons,
                         bool fall_alert, float breathing_bpm,
                         float heartrate_bpm, float motion_energy)
{
    ui_evt_t ev = {
        .kind = 8,
        .priority = true,
        .present = present,
        .x = n_persons,
        .y = fall_alert ? 1 : 0,
        .fx = breathing_bpm,
        .fy = heartrate_bpm,
        .motion = motion_energy,
    };
    snprintf(ev.zone, sizeof(ev.zone), "%s", kind ? kind : "ruview");
    enqueue_event(&ev);
}

void net_on_app_launch_event(const char *id, const char *label, const char *kind, bool running)
{
    ui_evt_t ev = {
        .kind = 9,
        .priority = true,
        .present = running,
    };
    snprintf(ev.prompt_id, sizeof(ev.prompt_id), "%s", id ? id : "");
    snprintf(ev.label, sizeof(ev.label), "%s", label ? label : "");
    snprintf(ev.zone, sizeof(ev.zone), "%s", kind ? kind : "local");
    enqueue_event(&ev);
}

void net_on_app_close_event(const char *id, const char *reason)
{
    ui_evt_t ev = {
        .kind = 10,
        .priority = true,
    };
    snprintf(ev.prompt_id, sizeof(ev.prompt_id), "%s", id ? id : "");
    snprintf(ev.zone, sizeof(ev.zone), "%s", reason ? reason : "close");
    enqueue_event(&ev);
}

/* Dedicated Core-0 broadcaster decoupled from blocking TCP commands (M-10). */
static void evt_bcast_task(void *arg)
{
    (void)arg;
    ui_evt_t ev;
    while (true) {
        if (xQueueReceive(s_touch_queue, &ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        char msg[512];
        char esc_zone[64];
        face_proto_json_escape(esc_zone, sizeof(esc_zone), ev.zone);
        int mlen_i = 0;
        if (ev.kind == 1) {
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"media_done\",\"reason\":\"%s\",\"seq\":%" PRIu32 "}\n",
                              esc_zone, ev.seq);
        } else if (ev.kind == 2) {
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"presence\",\"present\":%s,\"x\":%.3f,\"y\":%.3f,\"confidence\":%.2f,\"seq\":%" PRIu32 "}\n",
                              ev.present ? "true" : "false", ev.fx, ev.fy, ev.conf, ev.seq);
        } else if (ev.kind == 3) {
            char esc_pid[64], esc_lbl[64];
            face_proto_json_escape(esc_pid, sizeof(esc_pid), ev.prompt_id);
            face_proto_json_escape(esc_lbl, sizeof(esc_lbl), ev.label);
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"prompt_reply\",\"id\":\"%s\",\"button\":\"%s\",\"label\":\"%s\",\"timed_out\":%s,\"seq\":%" PRIu32 "}\n",
                              esc_pid, esc_zone, esc_lbl, ev.timed_out ? "true" : "false", ev.seq);
        } else if (ev.kind == 4) {
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"attention\",\"kind\":\"%s\",\"x\":%.3f,\"y\":%.3f,\"motion\":%.3f,\"confidence\":%.2f,\"seq\":%" PRIu32 "}\n",
                              esc_zone, ev.fx, ev.fy, ev.motion, ev.conf, ev.seq);
        } else if (ev.kind == 5) {
            char esc_node[64];
            face_proto_json_escape(esc_node, sizeof(esc_node), ev.prompt_id);
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"mind_tap\",\"node\":\"%s\",\"action\":\"%s\",\"pinned\":%s,\"seq\":%" PRIu32 "}\n",
                              esc_node, esc_zone, ev.present ? "true" : "false", ev.seq);
        } else if (ev.kind == 6) {
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"canvas_send\",\"mode\":\"%s\",\"strokes\":%d,\"points\":%d,\"has_photo\":%s,\"seq\":%" PRIu32 "}\n",
                              esc_zone, ev.x, ev.y, ev.present ? "true" : "false", ev.seq);
        } else if (ev.kind == 7) {
            char esc_src[32], esc_rm[48];
            face_proto_json_escape(esc_src, sizeof(esc_src), ev.event_name);
            face_proto_json_escape(esc_rm, sizeof(esc_rm), ev.label);
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"sense\",\"kind\":\"%s\",\"source\":\"%s\",\"confidence\":%.2f,\"ambient_db\":%.1f,\"room_mood\":\"%s\",\"seq\":%" PRIu32 "}\n",
                              esc_zone, esc_src, ev.conf, ev.fx, esc_rm, ev.seq);
        } else if (ev.kind == 8) {
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"ruview\",\"kind\":\"%s\",\"present\":%s,\"n_persons\":%d,\"fall_alert\":%s,\"breathing_bpm\":%.1f,\"heartrate_bpm\":%.1f,\"motion_energy\":%.3f,\"seq\":%" PRIu32 "}\n",
                              esc_zone, ev.present ? "true" : "false", ev.x,
                              ev.y ? "true" : "false", ev.fx, ev.fy, ev.motion, ev.seq);
        } else if (ev.kind == 9) {
            char esc_id[64], esc_title[64];
            face_proto_json_escape(esc_id, sizeof(esc_id), ev.prompt_id);
            face_proto_json_escape(esc_title, sizeof(esc_title), ev.label);
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"app_launch\",\"id\":\"%s\",\"title\":\"%s\",\"kind\":\"%s\",\"running\":%s,\"seq\":%" PRIu32 "}\n",
                              esc_id, esc_title, esc_zone, ev.present ? "true" : "false", ev.seq);
        } else if (ev.kind == 10) {
            char esc_id[64];
            face_proto_json_escape(esc_id, sizeof(esc_id), ev.prompt_id);
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"app_close\",\"id\":\"%s\",\"reason\":\"%s\",\"seq\":%" PRIu32 "}\n",
                              esc_id, esc_zone, ev.seq);
        } else if (strcmp(ev.event_name, "touch_hold") == 0 ||
                   strcmp(ev.event_name, "touch_up") == 0) {
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"%s\",\"x\":%d,\"y\":%d,\"count\":%d,\"zone\":\"%s\",\"ms\":%" PRIu32 ",\"seq\":%" PRIu32 "}\n",
                              ev.event_name, ev.x, ev.y, ev.count, esc_zone, ev.hold_ms, ev.seq);
        } else {
            mlen_i = snprintf(msg, sizeof(msg),
                              "{\"event\":\"touch\",\"x\":%d,\"y\":%d,\"count\":%d,\"zone\":\"%s\",\"seq\":%" PRIu32 "}\n",
                              ev.x, ev.y, ev.count, esc_zone, ev.seq);
        }
        if (mlen_i <= 0) continue;
        const size_t mlen = ((size_t)mlen_i < sizeof(msg)) ? (size_t)mlen_i : (sizeof(msg) - 1u);

        /* Broadcast to WebSocket clients first (non-blocking httpd_queue_work). */
        net_ws_broadcast_text(msg, mlen);

        /* Broadcast to authenticated TCP clients matching current auth generation (R2-H1). */
        const bool need_auth = net_auth_is_enabled();
        const uint32_t cur_auth_gen = net_auth_generation();
        xSemaphoreTake(s_tcp_tx_lock, portMAX_DELAY);
        for (int i = 0; i < NET_MAX_TCP_CLIENTS; i++) {
            const int fd = s_tcp_bcast_fds[i];
            const bool gen_ok = (!need_auth) ||
                                (s_tcp_bcast_authed[i] && s_tcp_bcast_auth_gen[i] == cur_auth_gen);
            if (fd >= 0 && gen_ok) {
                if (!send_all(fd, msg, mlen)) {
                    (void)shutdown(fd, SHUT_RDWR);
                    s_tcp_bcast_fds[i] = -1;
                    s_tcp_bcast_authed[i] = false;
                    s_tcp_bcast_auth_gen[i] = 0u;
                }
            }
        }
        xSemaphoreGive(s_tcp_tx_lock);
    }
}

/* ---- TCP JSON-lines server (:5555) ---- */

static bool send_all(int fd, const char *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool tcp_send_locked(int slot, int fd, const char *data, size_t len)
{
    xSemaphoreTake(s_tcp_tx_lock, portMAX_DELAY);
    const bool ok = send_all(fd, data, len);
    if (!ok && slot >= 0 && slot < NET_MAX_TCP_CLIENTS && s_tcp_bcast_fds[slot] == fd) {
        s_tcp_bcast_fds[slot] = -1;
        s_tcp_bcast_authed[slot] = false;
        s_tcp_bcast_auth_gen[slot] = 0u;
    }
    xSemaphoreGive(s_tcp_tx_lock);
    return ok;
}

static void tcp_client_free(tcp_client_t *c, int slot)
{
    xSemaphoreTake(s_tcp_tx_lock, portMAX_DELAY);
    if (slot >= 0 && slot < NET_MAX_TCP_CLIENTS) {
        s_tcp_bcast_fds[slot] = -1;
        s_tcp_bcast_authed[slot] = false;
        s_tcp_bcast_auth_gen[slot] = 0u;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    xSemaphoreGive(s_tcp_tx_lock);
    c->authed = false;
    c->auth_gen = 0u;
    free(c->buf);
    c->buf = NULL;
    c->len = 0;
    c->cap = 0;
}

static bool tcp_client_append(tcp_client_t *c, const char *data, size_t n)
{
    if (c->len + n + 1 > c->cap) {
        size_t new_cap = c->cap ? c->cap : TCP_INIT_BUF_CAP;
        while (new_cap < c->len + n + 1) new_cap *= 2;
        if (new_cap > TCP_MAX_BUF_CAP) return false;
        char *nb = heap_caps_realloc(c->buf, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (nb == NULL) nb = realloc(c->buf, new_cap);
        if (nb == NULL) return false;
        c->buf = nb;
        c->cap = new_cap;
    }
    memcpy(c->buf + c->len, data, n);
    c->len += n;
    c->buf[c->len] = '\0';
    return true;
}

static void tcp_server_task(void *arg)
{
    (void)arg;
    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "TCP socket() failed: errno %d", errno);
        net_mark_tcp_stopped();
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(NET_TCP_PORT),
    };
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 4) != 0) {
        ESP_LOGE(TAG, "TCP bind/listen on :%d failed: errno %d", NET_TCP_PORT, errno);
        close(listen_fd);
        net_mark_tcp_stopped();
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "TCP JSON server listening on :%d", NET_TCP_PORT);

    tcp_client_t clients[NET_MAX_TCP_CLIENTS];
    memset(clients, 0, sizeof(clients));
    for (int i = 0; i < NET_MAX_TCP_CLIENTS; i++) {
        clients[i].fd = -1;
    }

    char *rx = malloc(2048);
    face_cmd_t *pcmd = malloc(sizeof(*pcmd));
    if (rx == NULL || pcmd == NULL) {
        free(rx);
        free(pcmd);
        close(listen_fd);
        net_mark_tcp_stopped();
        vTaskDelete(NULL);
        return;
    }

    while (true) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        int max_fd = listen_fd;
        int active = 0;
        for (int i = 0; i < NET_MAX_TCP_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                FD_SET(clients[i].fd, &rfds);
                if (clients[i].fd > max_fd) max_fd = clients[i].fd;
                active++;
            }
        }
        s_tcp_client_count = active;

        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        const int ready = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        if (ready <= 0) continue;

        if (FD_ISSET(listen_fd, &rfds)) {
            struct sockaddr_in caddr;
            socklen_t clen = sizeof(caddr);
            const int cfd = accept(listen_fd, (struct sockaddr *)&caddr, &clen);
            if (cfd >= 0) {
                int nodelay = 1;
                (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                struct timeval snd_tv = { .tv_sec = 2, .tv_usec = 0 };
                setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
                int slot = -1;
                for (int i = 0; i < NET_MAX_TCP_CLIENTS; i++) {
                    if (clients[i].fd < 0) {
                        slot = i;
                        break;
                    }
                }
                if (slot >= 0) {
                    const uint32_t cur_gen = net_auth_generation();
                    const bool init_authed = !net_auth_is_enabled();
                    clients[slot].fd = cfd;
                    clients[slot].len = 0;
                    clients[slot].authed = init_authed;
                    clients[slot].auth_gen = init_authed ? cur_gen : 0u;
                    xSemaphoreTake(s_tcp_tx_lock, portMAX_DELAY);
                    s_tcp_bcast_fds[slot] = cfd;
                    s_tcp_bcast_authed[slot] = init_authed;
                    s_tcp_bcast_auth_gen[slot] = clients[slot].auth_gen;
                    xSemaphoreGive(s_tcp_tx_lock);
                } else {
                    const char *busy = "{\"ok\":false,\"error\":\"too many clients\"}\n";
                    send_all(cfd, busy, strlen(busy));
                    close(cfd);
                }
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
        }

        for (int i = 0; i < NET_MAX_TCP_CLIENTS; i++) {
            if (clients[i].fd < 0 || !FD_ISSET(clients[i].fd, &rfds)) continue;
            const ssize_t n = recv(clients[i].fd, rx, 2048, 0);
            if (n <= 0) {
                tcp_client_free(&clients[i], i);
                continue;
            }
            if (!tcp_client_append(&clients[i], rx, (size_t)n)) {
                const char *err = "{\"ok\":false,\"error\":\"line too long\"}\n";
                (void)tcp_send_locked(i, clients[i].fd, err, strlen(err));
                tcp_client_free(&clients[i], i);
                continue;
            }
            char *nl;
            while (clients[i].fd >= 0 && (nl = memchr(clients[i].buf, '\n', clients[i].len)) != NULL) {
                const size_t line_len = (size_t)(nl - clients[i].buf);
                bool allowed = true;
                if (net_auth_is_enabled()) {
                    const uint32_t cur_gen = net_auth_generation();
                    /* Invalidate pre-auth or stale-token sessions after token enable/rotation (R2-H1). */
                    if (clients[i].authed && clients[i].auth_gen != cur_gen) {
                        clients[i].authed = false;
                        clients[i].auth_gen = 0u;
                    }
                    if (face_proto_parse(clients[i].buf, line_len, pcmd) == 0) {
                        uint32_t vgen = 0u;
                        if (pcmd->kind == FACE_CMD_AUTH) {
                            if (pcmd->has_token && net_auth_verify_gen(pcmd->token, &vgen)) {
                                clients[i].authed = true;
                                clients[i].auth_gen = vgen;
                            } else {
                                clients[i].authed = false;
                                clients[i].auth_gen = 0u;
                                allowed = false;
                            }
                        } else if (pcmd->kind == FACE_CMD_PING) {
                            allowed = true;
                        } else if (pcmd->has_token && net_auth_verify_gen(pcmd->token, &vgen)) {
                            clients[i].authed = true;
                            clients[i].auth_gen = vgen;
                        } else if (!clients[i].authed) {
                            allowed = false;
                        }
                    } else if (!clients[i].authed) {
                        allowed = false;
                    }
                    xSemaphoreTake(s_tcp_tx_lock, portMAX_DELAY);
                    s_tcp_bcast_authed[i] = clients[i].authed;
                    s_tcp_bcast_auth_gen[i] = clients[i].auth_gen;
                    xSemaphoreGive(s_tcp_tx_lock);
                }
                if (!allowed) {
                    const char *unauth = "{\"ok\":false,\"error\":\"unauthorized\"}\n";
                    if (!tcp_send_locked(i, clients[i].fd, unauth, strlen(unauth))) {
                        tcp_client_free(&clients[i], i);
                        break;
                    }
                } else {
                    bool should_reboot = false;
                    char *reply = cmd_dispatch_json(clients[i].buf, line_len, &should_reboot);
                    if (reply != NULL) {
                        const bool ok = tcp_send_locked(i, clients[i].fd, reply, strlen(reply));
                        free(reply);
                        if (!ok) {
                            tcp_client_free(&clients[i], i);
                            break;
                        }
                    }
                    if (should_reboot) {
                        net_schedule_restart(250);
                    }
                }
                const size_t remain = clients[i].len - (line_len + 1);
                if (remain > 0) memmove(clients[i].buf, nl + 1, remain);
                clients[i].len = remain;
                clients[i].buf[remain] = '\0';
            }
        }
    }
}

/* ---- WebSocket client registry & broadcast ---- */

bool net_ws_register_fd_gen(int fd, uint32_t auth_gen)
{
    if (s_ws_lock == NULL || fd < 0) return false;
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    int free_slot = -1;
    for (int i = 0; i < NET_MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) {
            s_ws_auth_gen[i] = auth_gen;
            xSemaphoreGive(s_ws_lock);
            return true;
        }
        if (s_ws_fds[i] < 0 && free_slot < 0) free_slot = i;
    }
    bool ok = false;
    if (free_slot >= 0) {
        s_ws_fds[free_slot] = fd;
        s_ws_auth_gen[free_slot] = auth_gen;
        ok = true;
    }
    xSemaphoreGive(s_ws_lock);
    return ok;
}

bool net_ws_register_fd(int fd)
{
    return net_ws_register_fd_gen(fd, net_auth_generation());
}

bool net_ws_is_registered(int fd)
{
    if (s_ws_lock == NULL || fd < 0) return false;
    const bool need_auth = net_auth_is_enabled();
    const uint32_t cur_gen = net_auth_generation();
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    bool found = false;
    for (int i = 0; i < NET_MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) {
            if (!need_auth || s_ws_auth_gen[i] == cur_gen) {
                found = true;
            } else {
                /* Stale auth generation after token enable/rotation (R2-H1). */
                s_ws_fds[i] = -1;
                s_ws_auth_gen[i] = 0u;
            }
            break;
        }
    }
    xSemaphoreGive(s_ws_lock);
    return found;
}

void net_ws_unregister_fd(int fd)
{
    if (s_ws_lock == NULL) return;
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    for (int i = 0; i < NET_MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) {
            s_ws_fds[i] = -1;
            s_ws_auth_gen[i] = 0u;
        }
    }
    xSemaphoreGive(s_ws_lock);
}

void net_ws_close_cb(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    net_ws_unregister_fd(sockfd);
    close(sockfd);
}

int net_ws_client_count(void)
{
    if (s_ws_lock == NULL) return 0;
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    int count = 0;
    for (int i = 0; i < NET_MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] >= 0) count++;
    }
    xSemaphoreGive(s_ws_lock);
    return count;
}

int net_tcp_client_count(void)
{
    return s_tcp_client_count;
}

typedef struct {
    httpd_handle_t hd;
    char *msg;
    size_t len;
} ws_bcast_arg_t;

static void ws_broadcast_work(void *arg)
{
    ws_bcast_arg_t *a = (ws_bcast_arg_t *)arg;
    int fds[NET_MAX_WS_CLIENTS];
    uint32_t gens[NET_MAX_WS_CLIENTS];
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    memcpy(fds, s_ws_fds, sizeof(fds));
    memcpy(gens, s_ws_auth_gen, sizeof(gens));
    xSemaphoreGive(s_ws_lock);

    const bool need_auth = net_auth_is_enabled();
    const uint32_t cur_gen = net_auth_generation();
    httpd_ws_frame_t pkt = {
        .final = true,
        .fragmented = false,
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)a->msg,
        .len = a->len,
    };
    for (int i = 0; i < NET_MAX_WS_CLIENTS; i++) {
        if (fds[i] < 0) continue;
        if (httpd_ws_get_fd_info(a->hd, fds[i]) != HTTPD_WS_CLIENT_WEBSOCKET) {
            net_ws_unregister_fd(fds[i]);
            continue;
        }
        if (need_auth && gens[i] != cur_gen) {
            net_ws_unregister_fd(fds[i]);
            uint8_t close_code[2] = { 0x03u, 0xF0u }; /* 1008 Policy Violation */
            httpd_ws_frame_t cf = {
                .final = true,
                .type = HTTPD_WS_TYPE_CLOSE,
                .payload = close_code,
                .len = sizeof(close_code),
            };
            (void)httpd_ws_send_frame_async(a->hd, fds[i], &cf);
            continue;
        }
        if (httpd_ws_send_frame_async(a->hd, fds[i], &pkt) != ESP_OK) {
            net_ws_unregister_fd(fds[i]);
        }
    }
    free(a->msg);
    free(a);
}

void net_ws_broadcast_text(const char *msg, size_t len)
{
    if (s_httpd == NULL || s_ws_lock == NULL || msg == NULL || len == 0) return;
    while (len > 0 && (msg[len - 1] == '\n' || msg[len - 1] == '\r')) len--;
    if (len == 0) return;

    bool any = false;
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    for (int i = 0; i < NET_MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] >= 0) {
            any = true;
            break;
        }
    }
    xSemaphoreGive(s_ws_lock);
    if (!any) return;

    ws_bcast_arg_t *a = malloc(sizeof(*a));
    if (a == NULL) return;
    a->msg = malloc(len + 1);
    if (a->msg == NULL) {
        free(a);
        return;
    }
    memcpy(a->msg, msg, len);
    a->msg[len] = '\0';
    a->len = len;
    a->hd = s_httpd;
    if (httpd_queue_work(s_httpd, ws_broadcast_work, a) != ESP_OK) {
        free(a->msg);
        free(a);
    }
}

/* ---- Dedicated MJPEG camera stream server (:81, NO global media lock) ---- */

static bool mjpeg_send_frame(const uint8_t *jpeg, size_t len, void *ctx)
{
    const int fd = *(int *)ctx;
    char hdr[128];
    const int hlen = snprintf(hdr, sizeof(hdr),
                              "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                              (unsigned)len);
    if (!send_all(fd, hdr, (size_t)hlen)) return false;
    if (!send_all(fd, (const char *)jpeg, len)) return false;
    if (!send_all(fd, "\r\n", 2)) return false;
    return true;
}

enum { MAX_MJPEG_CLIENTS = 2 };
static volatile int s_mjpeg_clients;

static void mjpeg_client_task(void *arg)
{
    int cfd = (int)(intptr_t)arg;
    static const char resp_hdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n";
    if (send_all(cfd, resp_hdr, sizeof(resp_hdr) - 1)) {
        const esp_err_t serr = camera_stream_mjpeg(mjpeg_send_frame, &cfd, 0);
        if (serr != ESP_OK) {
            ESP_LOGW(TAG, "MJPEG stream ended: %s", esp_err_to_name(serr));
        }
    }
    close(cfd);
    portENTER_CRITICAL(&s_evt_mux);
    if (s_mjpeg_clients > 0) s_mjpeg_clients--;
    portEXIT_CRITICAL(&s_evt_mux);
    vTaskDelete(NULL);
}

static void mjpeg_server_task(void *arg)
{
    (void)arg;
    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "MJPEG socket() failed");
        net_mark_mjpeg_stopped();
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(NET_STREAM_PORT),
    };
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 4) != 0) {
        ESP_LOGE(TAG, "MJPEG bind/listen on :%d failed", NET_STREAM_PORT);
        close(listen_fd);
        net_mark_mjpeg_stopped();
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "MJPEG camera server listening on :%d (up to %d clients)",
             NET_STREAM_PORT, (int)MAX_MJPEG_CLIENTS);

    while (true) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(listen_fd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            continue;
        }

        int nodelay = 1;
        (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        /* Hint 32 KB send buffer (lwIP currently applies CONFIG_LWIP_TCP_SND_BUF_DEFAULT=32768). */
        int sndbuf = 32768;
        (void)setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

        struct timeval rtv = { .tv_sec = 2, .tv_usec = 0 };
        struct timeval stv = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

        char req_buf[1024];
        if (!net_read_http_headers(cfd, req_buf, sizeof(req_buf), 2000)) {
            close(cfd);
            continue;
        }

        if (strncmp(req_buf, "GET /stream ", 12) != 0 &&
            strncmp(req_buf, "GET /stream?", 12) != 0 &&
            strncmp(req_buf, "GET / ", 6) != 0 &&
            strncmp(req_buf, "GET /?", 6) != 0) {
            static const char bad[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\nbad request\n";
            (void)send_all(cfd, bad, sizeof(bad) - 1);
            close(cfd);
            continue;
        }

        if (!net_check_raw_req_auth(req_buf)) {
            static const char unauth[] = "HTTP/1.1 401 Unauthorized\r\nConnection: close\r\n\r\nunauthorized\n";
            (void)send_all(cfd, unauth, sizeof(unauth) - 1);
            close(cfd);
            continue;
        }

        bool accepted = false;
        portENTER_CRITICAL(&s_evt_mux);
        if (s_mjpeg_clients < MAX_MJPEG_CLIENTS) {
            s_mjpeg_clients++;
            accepted = true;
        }
        portEXIT_CRITICAL(&s_evt_mux);

        if (!accepted) {
            static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\ntoo many stream clients\n";
            (void)send_all(cfd, busy, sizeof(busy) - 1);
            close(cfd);
            continue;
        }
        if (xTaskCreatePinnedToCore(mjpeg_client_task, "mjpeg_cli", 4096,
                                    (void *)(intptr_t)cfd, 3, NULL, 0) != pdPASS) {
            portENTER_CRITICAL(&s_evt_mux);
            if (s_mjpeg_clients > 0) s_mjpeg_clients--;
            portEXIT_CRITICAL(&s_evt_mux);
            close(cfd);
        }
    }
}

esp_err_t net_stream_start_tcp(void)
{
    return (xTaskCreatePinnedToCore(tcp_server_task, "tcp_srv", 16384, NULL, 4, NULL, 0) == pdPASS)
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}

esp_err_t net_stream_start_mjpeg(void)
{
    return (xTaskCreatePinnedToCore(mjpeg_server_task, "mjpeg_srv", 8192, NULL, 3, NULL, 0) == pdPASS)
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
