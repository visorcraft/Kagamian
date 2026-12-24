/*
 * kag_client.c — Full Kagamian host client (M1..M28) matching tools/face_ctl.py.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_client.h"
#include "kag_dsp.h"
#include "kag_fs.h"
#include "kag_media.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void set_cli_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static void copy_trimmed_str(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    while (*src && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) len--;
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static int obj_set_trunc(kag_json_t *obj, const char *key, const char *val, size_t max_bytes) {
    char buf[512];
    if (max_bytes >= sizeof(buf)) {
        char *dup = kag_utf8_truncate_dup(val ? val : "", max_bytes);
        if (!dup) return -1;
        int rc = kag_json_obj_set_str(obj, key, dup);
        free(dup);
        return rc;
    }
    kag_utf8_truncate(val ? val : "", max_bytes, buf, sizeof(buf));
    return kag_json_obj_set_str(obj, key, buf);
}

void kag_client_init(kag_client_t *c, const char *host, uint16_t tcp_port,
                     uint16_t http_port, const char *token, int timeout_ms) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    const char *env_host = getenv("FACE_HOST");
    const char *h = (host && host[0]) ? host : ((env_host && env_host[0]) ? env_host : KAG_DEFAULT_HOST);
    copy_trimmed_str(h, c->host, sizeof(c->host));

    const char *env_tcp = getenv("FACE_TCP_PORT");
    c->tcp_port = tcp_port ? tcp_port : (uint16_t)((env_tcp && env_tcp[0]) ? atoi(env_tcp) : (int)KAG_DEFAULT_TCP_PORT);
    if (c->tcp_port == 0) c->tcp_port = KAG_DEFAULT_TCP_PORT;

    const char *env_http = getenv("FACE_HTTP_PORT");
    c->http_port = http_port ? http_port : (uint16_t)((env_http && env_http[0]) ? atoi(env_http) : (int)KAG_DEFAULT_HTTP_PORT);
    if (c->http_port == 0) c->http_port = KAG_DEFAULT_HTTP_PORT;

    const char *tok = token;
    if (!tok) tok = getenv("FACE_TOKEN");
    copy_trimmed_str(tok ? tok : "", c->token, sizeof(c->token));

    c->timeout_ms = timeout_ms > 0 ? timeout_ms : 15000;
    c->next_id = 0;

    c->http_conn.fd = -1;
    kag_buf_init(&c->http_conn.rxbuf);
    c->http_conn_open = false;
    if (pthread_mutex_init(&c->http_lock, NULL) == 0) {
        c->http_lock_init = true;
    } else {
        c->http_lock_init = false;
    }
}

static void client_http_close_conn_locked(kag_client_t *c) {
    if (c->http_conn_open) {
        kag_http_conn_close(&c->http_conn);
        c->http_conn_open = false;
    }
}

void kag_client_close(kag_client_t *c) {
    if (!c) return;
    if (c->http_lock_init) {
        pthread_mutex_lock(&c->http_lock);
        client_http_close_conn_locked(c);
        pthread_mutex_unlock(&c->http_lock);
        pthread_mutex_destroy(&c->http_lock);
        c->http_lock_init = false;
    } else if (c->http_conn_open) {
        kag_http_conn_close(&c->http_conn);
        c->http_conn_open = false;
    }
}

/* Non-blocking check whether an idle keep-alive socket has already been closed,
 * errored, or has unexpected unread kernel bytes (non-pipelined HTTP/1.1) before
 * sending the next HTTP request. */
static bool http_conn_fd_is_dead(int fd) {
    if (fd < 0) return true;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr;
    do {
        pr = poll(&pfd, 1, 0);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0) return true;
    if (pr == 0) return false;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return true;
    if (pfd.revents & POLLIN) {
        uint8_t b = 0;
        ssize_t r;
        do {
            r = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
        } while (r < 0 && errno == EINTR);
        /* r == 0: peer FIN; r > 0: unsolicited/stale unread bytes on idle socket. */
        if (r >= 0) return true;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return true;
    }
    return false;
}

/* Retryable ONLY for replay-safe idempotent methods (GET/HEAD) on stale reused
 * connections that dropped before any response headers arrived — NEVER retry
 * POST/DELETE/PUT, send/recv timeouts, mid-body drops, or validation errors. */
static bool is_reused_stale_http_err(const kag_http_req_t *req, const kag_http_resp_t *resp) {
    if (!req || !resp || !resp->err[0]) return false;
    const char *method = (req->method && req->method[0]) ? req->method : "GET";
    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) return false;
    if (strcmp(resp->err, "failed sending HTTP headers") == 0) return true;
    if (strcmp(resp->err, "HTTP connection closed during headers") == 0) return true;
    if (!req->use_body_fd && strcmp(resp->err, "failed sending HTTP body") == 0) return true;
    return false;
}

static int client_http_request(kag_client_t *c, const kag_http_req_t *req,
                               kag_http_resp_t *resp) {
    if (!c || !req || !resp) return -1;
    memset(resp, 0, sizeof(*resp));

    const char *host = (req->host && req->host[0]) ? req->host : c->host;
    uint16_t port = req->port ? req->port : (c->http_port ? c->http_port : 80u);
    int timeout_ms = (req->timeout_ms > 0) ? req->timeout_ms : c->timeout_ms;
    if (timeout_ms <= 0) timeout_ms = 15000;

    /* L4: If mutex init failed (or client wasn't initialized), never share
     * mutable http_conn unsynchronized — fall back cleanly to one-shot HTTP. */
    if (!c->http_lock_init) {
        kag_http_req_t local_req = *req;
        local_req.host = host;
        local_req.port = port;
        local_req.timeout_ms = timeout_ms;
        return kag_http_request(&local_req, resp);
    }

    pthread_mutex_lock(&c->http_lock);

    if (c->http_conn_open &&
        (c->http_conn.port != port || strcmp(c->http_conn.host, host) != 0)) {
        client_http_close_conn_locked(c);
    }

    if (!c->http_conn_open) {
        memset(&c->http_conn, 0, sizeof(c->http_conn));
        c->http_conn.fd = -1;
        c->http_conn.port = port;
        c->http_conn.timeout_ms = timeout_ms;
        size_t hl = strlen(host);
        if (hl >= sizeof(c->http_conn.host)) hl = sizeof(c->http_conn.host) - 1;
        memcpy(c->http_conn.host, host, hl);
        c->http_conn.host[hl] = '\0';
        kag_buf_init(&c->http_conn.rxbuf);
        c->http_conn_open = true;
    } else {
        c->http_conn.timeout_ms = timeout_ms;
        if (c->http_conn.fd >= 0) {
            if (c->http_conn.rxbuf.len > 0 || http_conn_fd_is_dead(c->http_conn.fd)) {
                close(c->http_conn.fd);
                c->http_conn.fd = -1;
                kag_buf_clear(&c->http_conn.rxbuf);
            } else {
                (void)kag_tcp_set_timeout(c->http_conn.fd, timeout_ms);
            }
        }
    }

    bool reused = (c->http_conn.fd >= 0);
    int rc = kag_http_conn_request(&c->http_conn, req, resp);
    if (rc != 0 && reused && is_reused_stale_http_err(req, resp)) {
        kag_http_resp_free(resp);
        if (c->http_conn.fd >= 0) {
            close(c->http_conn.fd);
            c->http_conn.fd = -1;
        }
        kag_buf_clear(&c->http_conn.rxbuf);
        c->http_conn.timeout_ms = timeout_ms;
        rc = kag_http_conn_request(&c->http_conn, req, resp);
    }

    if (c->http_lock_init) pthread_mutex_unlock(&c->http_lock);
    return rc;
}

static uint32_t next_req_id(kag_client_t *c) {
    c->next_id++;
    if (c->next_id == 0) c->next_id = 1;
    return c->next_id;
}

/* Clone payload and attach JSON-RPC id, token, and M-21 prompt_id correlation fix. */
static kag_json_t *prepare_payload(kag_client_t *c, const kag_json_t *payload, int64_t *req_id_out) {
    kag_json_t *msg = kag_json_clone(payload);
    if (!msg) return NULL;
    if (!kag_json_is_object(msg)) {
        if (req_id_out) *req_id_out = -1;
        return msg;
    }

    const char *cmd = kag_json_get_str(msg, "cmd", "");
    if (strcmp(cmd, "prompt") == 0) {
        /* M-21: carry prompt correlation identity in "prompt_id" so numeric
         * JSON-RPC envelope "id" does not conflict with face_proto_parse_prompt. */
        kag_json_t *id_v = kag_json_get(msg, "id");
        if (id_v && kag_json_is_string(id_v) && !kag_json_has(msg, "prompt_id")) {
            char pid[32];
            kag_utf8_truncate(kag_json_as_str(id_v, ""), 31, pid, sizeof(pid));
            kag_json_obj_set_str(msg, "prompt_id", pid);
            kag_json_obj_del(msg, "id");
        } else if (kag_json_has(msg, "prompt_id")) {
            const char *cur = kag_json_get_str(msg, "prompt_id", NULL);
            if (cur) obj_set_trunc(msg, "prompt_id", cur, 31);
        }
    }

    if (!kag_json_has(msg, "id")) {
        uint32_t rid = next_req_id(c);
        kag_json_obj_set_int(msg, "id", (int64_t)rid);
        if (req_id_out) *req_id_out = (int64_t)rid;
    } else {
        kag_json_t *id_v = kag_json_get(msg, "id");
        if (req_id_out) {
            *req_id_out = kag_json_is_number(id_v) ? kag_json_as_int(id_v, -1) : -1;
        }
    }

    if (c->token[0] && !kag_json_has(msg, "token")) {
        kag_json_obj_set_str(msg, "token", c->token);
    }
    return msg;
}

static bool is_async_event_to_skip(const kag_json_t *obj, int64_t req_id) {
    if (!kag_json_is_object(obj)) return false;
    if (!kag_json_has(obj, "event")) return false;
    if (req_id < 0) return true;
    kag_json_t *id_v = kag_json_get(obj, "id");
    if (!id_v || !kag_json_is_number(id_v)) return true;
    return kag_json_as_int(id_v, -1) != req_id;
}

kag_json_t *kag_client_send_tcp_raw(kag_client_t *c, const char *raw_line,
                                    char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !raw_line) {
        set_cli_err(err, err_cap, "invalid TCP send arguments");
        return NULL;
    }
    int64_t req_id = -1;
    kag_json_t *probe = kag_json_parse_str(raw_line, NULL);
    if (probe) {
        if (kag_json_is_object(probe) && kag_json_is_number(kag_json_get(probe, "id"))) {
            req_id = kag_json_get_int(probe, "id", -1);
        }
        kag_json_free(probe);
    }

    int fd = kag_tcp_connect(c->host, c->tcp_port, c->timeout_ms);
    if (fd < 0) {
        set_cli_err(err, err_cap, "TCP connect to %s:%u failed", c->host, (unsigned int)c->tcp_port);
        return NULL;
    }

    size_t rlen = strlen(raw_line);
    while (rlen > 0 && (raw_line[rlen - 1] == '\n' || raw_line[rlen - 1] == '\r')) rlen--;
    char *wire = (char *)malloc(rlen + 2);
    if (!wire) {
        close(fd);
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    memcpy(wire, raw_line, rlen);
    wire[rlen] = '\n';
    wire[rlen + 1] = '\0';

    if (kag_tcp_send_all(fd, wire, rlen + 1) != KAG_NET_OK) {
        free(wire);
        close(fd);
        set_cli_err(err, err_cap, "TCP send failed");
        return NULL;
    }
    free(wire);

    kag_buf_t rxbuf;
    kag_buf_init(&rxbuf);
    int64_t deadline = kag_monotonic_ms() + c->timeout_ms;
    kag_json_t *reply = NULL;

    while (true) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) {
            set_cli_err(err, err_cap, "TCP reply timed out");
            break;
        }
        char *line = NULL;
        size_t llen = 0;
        int rc = kag_tcp_recv_line(fd, &rxbuf, &line, &llen, (int)rem);
        if (rc == KAG_NET_TIMEOUT) {
            set_cli_err(err, err_cap, "TCP reply timed out");
            break;
        }
        if (rc != KAG_NET_OK) {
            set_cli_err(err, err_cap, "TCP connection closed before reply");
            break;
        }
        if (llen == 0) {
            free(line);
            continue;
        }
        char *jerr = NULL;
        kag_json_t *obj = kag_json_parse(line, llen, &jerr);
        free(line);
        if (!obj) {
            set_cli_err(err, err_cap, "invalid JSON TCP reply: %s", jerr ? jerr : "parse error");
            free(jerr);
            break;
        }
        if (is_async_event_to_skip(obj, req_id)) {
            kag_json_free(obj);
            continue;
        }
        reply = obj;
        break;
    }

    kag_buf_free(&rxbuf);
    close(fd);
    return reply;
}

kag_json_t *kag_client_send_tcp(kag_client_t *c, const kag_json_t *payload,
                                char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !payload) {
        set_cli_err(err, err_cap, "invalid arguments");
        return NULL;
    }
    int64_t req_id = -1;
    kag_json_t *msg = prepare_payload(c, payload, &req_id);
    if (!msg) {
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    char *s = kag_json_stringify(msg);
    kag_json_free(msg);
    if (!s) {
        set_cli_err(err, err_cap, "JSON stringify failed");
        return NULL;
    }
    kag_json_t *res = kag_client_send_tcp_raw(c, s, err, err_cap);
    free(s);
    return res;
}

kag_json_t *kag_client_send_ws(kag_client_t *c, const kag_json_t *payload,
                               char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !payload) {
        set_cli_err(err, err_cap, "invalid arguments");
        return NULL;
    }
    int64_t req_id = -1;
    kag_json_t *msg = prepare_payload(c, payload, &req_id);
    if (!msg) {
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    char *s = kag_json_stringify(msg);
    kag_json_free(msg);
    if (!s) {
        set_cli_err(err, err_cap, "JSON stringify failed");
        return NULL;
    }

    kag_ws_t ws;
    if (kag_ws_connect(&ws, c->host, c->http_port, "/ws", c->token, c->timeout_ms, err, err_cap) != KAG_NET_OK) {
        free(s);
        return NULL;
    }
    if (kag_ws_send_text(&ws, s, strlen(s)) != KAG_NET_OK) {
        free(s);
        kag_ws_close(&ws);
        set_cli_err(err, err_cap, "WS send failed");
        return NULL;
    }
    free(s);

    int64_t deadline = kag_monotonic_ms() + c->timeout_ms;
    kag_json_t *reply = NULL;
    while (true) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) {
            set_cli_err(err, err_cap, "WS reply timed out");
            break;
        }
        char *txt = NULL;
        size_t tlen = 0;
        int rc = kag_ws_recv_text(&ws, &txt, &tlen, (int)rem);
        if (rc != KAG_NET_OK) {
            set_cli_err(err, err_cap, rc == KAG_NET_TIMEOUT ? "WS reply timed out" : "WS closed");
            break;
        }
        char *jerr = NULL;
        kag_json_t *obj = kag_json_parse(txt, tlen, &jerr);
        free(txt);
        if (!obj) {
            set_cli_err(err, err_cap, "invalid WS JSON: %s", jerr ? jerr : "parse error");
            free(jerr);
            break;
        }
        if (is_async_event_to_skip(obj, req_id)) {
            kag_json_free(obj);
            continue;
        }
        reply = obj;
        break;
    }

    kag_ws_close(&ws);
    return reply;
}

kag_json_t *kag_client_http_json(kag_client_t *c, const char *method,
                                 const char *path, const kag_json_t *body,
                                 char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !method || !path) {
        set_cli_err(err, err_cap, "invalid HTTP JSON arguments");
        return NULL;
    }
    char *body_str = NULL;
    size_t body_len = 0;
    if (body) {
        body_str = kag_json_stringify(body);
        if (!body_str) {
            set_cli_err(err, err_cap, "JSON stringify failed");
            return NULL;
        }
        body_len = strlen(body_str);
    }

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = method;
    req.host = c->host;
    req.port = c->http_port;
    req.path = path;
    req.token = c->token[0] ? c->token : NULL;
    req.content_type = body ? "application/json" : NULL;
    req.body = (const uint8_t *)body_str;
    req.body_len = body_len;
    req.timeout_ms = c->timeout_ms;

    kag_http_resp_t resp;
    int rc = client_http_request(c, &req, &resp);
    free(body_str);
    if (rc != 0) {
        set_cli_err(err, err_cap, "%s", resp.err[0] ? resp.err : "HTTP request failed");
        kag_http_resp_free(&resp);
        return NULL;
    }

    char *jerr = NULL;
    kag_json_t *obj = kag_json_parse((const char *)resp.body, resp.body_len, &jerr);
    free(jerr);
    if (obj) {
        kag_http_resp_free(&resp);
        return obj;
    }

    /* Non-JSON error body: synthesize {"ok":false,"status":code,"error":...} like face_ctl.py. */
    kag_json_t *fallback = kag_json_object();
    if (fallback) {
        kag_json_obj_set_bool(fallback, "ok", false);
        kag_json_obj_set_int(fallback, "status", resp.status);
        kag_json_obj_set_str(fallback, "error",
                             resp.body_len > 0 ? (const char *)resp.body : "non-JSON HTTP response");
    }
    kag_http_resp_free(&resp);
    return fallback;
}

kag_json_t *kag_client_send_http(kag_client_t *c, const kag_json_t *payload,
                                 char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !payload) {
        set_cli_err(err, err_cap, "invalid arguments");
        return NULL;
    }
    kag_json_t *msg = prepare_payload(c, payload, NULL);
    if (!msg) {
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/cmd", msg, err, err_cap);
    kag_json_free(msg);
    return res;
}

kag_json_t *kag_client_send(kag_client_t *c, const kag_json_t *payload,
                            kag_transport_t transport, char *err, size_t err_cap) {
    if (transport == KAG_TRANSPORT_WS)   return kag_client_send_ws(c, payload, err, err_cap);
    if (transport == KAG_TRANSPORT_HTTP) return kag_client_send_http(c, payload, err, err_cap);
    return kag_client_send_tcp(c, payload, err, err_cap);
}

int kag_client_http_get_bytes(kag_client_t *c, const char *path,
                              uint8_t **out_buf, size_t *out_len,
                              char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !path || !out_buf || !out_len) {
        set_cli_err(err, err_cap, "invalid arguments");
        return -1;
    }
    *out_buf = NULL;
    *out_len = 0;

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.host = c->host;
    req.port = c->http_port;
    req.path = path;
    req.token = c->token[0] ? c->token : NULL;
    req.timeout_ms = c->timeout_ms;

    kag_http_resp_t resp;
    if (client_http_request(c, &req, &resp) != 0) {
        set_cli_err(err, err_cap, "%s", resp.err[0] ? resp.err : "HTTP GET failed");
        kag_http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        set_cli_err(err, err_cap, "HTTP %d: %s", resp.status,
                    resp.body_len > 0 ? (const char *)resp.body : "request failed");
        kag_http_resp_free(&resp);
        return -1;
    }
    *out_buf = resp.body;
    *out_len = resp.body_len;
    resp.body = NULL;
    resp.body_len = 0;
    kag_http_resp_free(&resp);
    return 0;
}

/* ---------- Authenticated Event Stream (M-1 TCP auth + WS) ---------- */

static int es_push_pending(kag_event_stream_t *es, kag_json_t *ev) {
    if (es->pending_len == es->pending_cap) {
        size_t ncap = es->pending_cap ? es->pending_cap * 2 : 8;
        kag_json_t **np = (kag_json_t **)realloc(es->pending, ncap * sizeof(kag_json_t *));
        if (!np) {
            kag_json_free(ev);
            return -1;
        }
        es->pending = np;
        es->pending_cap = ncap;
    }
    es->pending[es->pending_len++] = ev;
    return 0;
}

static kag_json_t *es_pop_pending(kag_event_stream_t *es) {
    if (es->pending_len == 0) return NULL;
    kag_json_t *ev = es->pending[0];
    if (es->pending_len > 1) {
        memmove(&es->pending[0], &es->pending[1],
                (es->pending_len - 1) * sizeof(kag_json_t *));
    }
    es->pending_len--;
    return ev;
}

int kag_client_event_stream_open(kag_client_t *c, kag_event_stream_t *es,
                                 kag_transport_t transport,
                                 int connect_timeout_ms, int recv_timeout_ms,
                                 char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !es) return KAG_NET_ERR;
    memset(es, 0, sizeof(*es));
    es->tcp_fd = -1;
    es->recv_timeout_ms = recv_timeout_ms > 0 ? recv_timeout_ms : 500;
    kag_buf_init(&es->tcp_buf);

    int conn_to = connect_timeout_ms > 0 ? connect_timeout_ms : 5000;
    bool try_ws = (transport != KAG_TRANSPORT_TCP);

    if (try_ws) {
        if (kag_ws_connect(&es->ws, c->host, c->http_port, "/ws",
                           c->token, conn_to, NULL, 0) == KAG_NET_OK) {
            es->use_ws = true;
            return KAG_NET_OK;
        }
    }

    /* Authenticated TCP event socket (M-1). */
    es->use_ws = false;
    es->tcp_fd = kag_tcp_connect(c->host, c->tcp_port, conn_to);
    if (es->tcp_fd < 0) {
        set_cli_err(err, err_cap, "TCP event connect to %s:%u failed",
                    c->host, (unsigned int)c->tcp_port);
        return KAG_NET_ERR;
    }

    if (c->token[0]) {
        int auth_to = c->timeout_ms < 5000 ? c->timeout_ms : 5000;
        if (auth_to <= 0) auth_to = 5000;
        uint32_t rid = next_req_id(c);

        kag_json_t *auth_obj = kag_json_object();
        if (!auth_obj) {
            kag_client_event_stream_close(es);
            set_cli_err(err, err_cap, "out of memory");
            return KAG_NET_ERR;
        }
        kag_json_obj_set_int(auth_obj, "id", (int64_t)rid);
        kag_json_obj_set_str(auth_obj, "cmd", "auth");
        kag_json_obj_set_str(auth_obj, "token", c->token);
        char *auth_s = kag_json_stringify(auth_obj);
        kag_json_free(auth_obj);
        if (!auth_s) {
            kag_client_event_stream_close(es);
            set_cli_err(err, err_cap, "out of memory");
            return KAG_NET_ERR;
        }
        size_t alen = strlen(auth_s);
        char *wire = (char *)malloc(alen + 2);
        if (!wire) {
            free(auth_s);
            kag_client_event_stream_close(es);
            set_cli_err(err, err_cap, "out of memory");
            return KAG_NET_ERR;
        }
        memcpy(wire, auth_s, alen);
        wire[alen] = '\n';
        wire[alen + 1] = '\0';
        free(auth_s);

        int sr = kag_tcp_send_all(es->tcp_fd, wire, alen + 1);
        free(wire);
        if (sr != KAG_NET_OK) {
            kag_client_event_stream_close(es);
            set_cli_err(err, err_cap, "TCP auth send failed");
            return KAG_NET_ERR;
        }

        int64_t deadline = kag_monotonic_ms() + auth_to;
        bool authed = false;
        while (true) {
            int64_t rem = deadline - kag_monotonic_ms();
            if (rem <= 0) {
                set_cli_err(err, err_cap, "TCP auth timed out");
                kag_client_event_stream_close(es);
                return KAG_NET_TIMEOUT;
            }
            char *line = NULL;
            size_t llen = 0;
            int rc = kag_tcp_recv_line(es->tcp_fd, &es->tcp_buf, &line, &llen, (int)rem);
            if (rc == KAG_NET_TIMEOUT) {
                set_cli_err(err, err_cap, "TCP auth timed out");
                kag_client_event_stream_close(es);
                return KAG_NET_TIMEOUT;
            }
            if (rc != KAG_NET_OK) {
                set_cli_err(err, err_cap, "TCP connection closed during auth");
                kag_client_event_stream_close(es);
                return KAG_NET_CLOSED;
            }
            if (llen == 0) {
                free(line);
                continue;
            }
            kag_json_t *obj = kag_json_parse(line, llen, NULL);
            free(line);
            if (!obj || !kag_json_is_object(obj)) {
                kag_json_free(obj);
                continue;
            }
            if (kag_json_has(obj, "event") && kag_json_get_int(obj, "id", -1) != (int64_t)rid) {
                (void)es_push_pending(es, obj);
                continue;
            }
            if (kag_json_get_int(obj, "id", -1) == (int64_t)rid || kag_json_has(obj, "ok")) {
                if (!kag_json_get_bool(obj, "ok", false)) {
                    const char *emsg = kag_json_get_str(obj, "error", "unauthorized");
                    set_cli_err(err, err_cap, "TCP auth failed: %s", emsg);
                    kag_json_free(obj);
                    kag_client_event_stream_close(es);
                    return KAG_NET_ERR;
                }
                kag_json_free(obj);
                authed = true;
                break;
            }
            kag_json_free(obj);
        }
        if (!authed) {
            set_cli_err(err, err_cap, "TCP auth failed");
            kag_client_event_stream_close(es);
            return KAG_NET_ERR;
        }
    }

    (void)kag_tcp_set_timeout(es->tcp_fd, es->recv_timeout_ms);
    return KAG_NET_OK;
}

int kag_client_event_stream_recv(kag_event_stream_t *es, int timeout_ms,
                                 kag_json_t **event_out) {
    if (!es || !event_out) return KAG_NET_ERR;
    *event_out = NULL;

    kag_json_t *queued = es_pop_pending(es);
    if (queued) {
        *event_out = queued;
        return KAG_NET_OK;
    }

    int64_t deadline = (timeout_ms >= 0) ? (kag_monotonic_ms() + timeout_ms) : -1;

    while (true) {
        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - kag_monotonic_ms();
            if (rem <= 0) return KAG_NET_TIMEOUT;
            wait_ms = (rem > INT_MAX) ? INT_MAX : (int)rem;
        }

        char *raw = NULL;
        size_t rlen = 0;
        int rc;
        if (es->use_ws) {
            rc = kag_ws_recv_text(&es->ws, &raw, &rlen, wait_ms);
        } else {
            rc = kag_tcp_recv_line(es->tcp_fd, &es->tcp_buf, &raw, &rlen, wait_ms);
        }
        if (rc != KAG_NET_OK) return rc;
        if (rlen == 0) {
            free(raw);
            continue;
        }
        kag_json_t *obj = kag_json_parse(raw, rlen, NULL);
        free(raw);
        if (obj && kag_json_is_object(obj)) {
            *event_out = obj;
            return KAG_NET_OK;
        }
        kag_json_free(obj);
    }
}

void kag_client_event_stream_close(kag_event_stream_t *es) {
    if (!es) return;
    if (es->use_ws) {
        kag_ws_close(&es->ws);
        es->use_ws = false;
    }
    if (es->tcp_fd >= 0) {
        close(es->tcp_fd);
        es->tcp_fd = -1;
    }
    kag_buf_free(&es->tcp_buf);
    for (size_t i = 0; i < es->pending_len; i++) {
        kag_json_free(es->pending[i]);
    }
    free(es->pending);
    es->pending = NULL;
    es->pending_len = 0;
    es->pending_cap = 0;
}

/* ---------- Normalization Helpers ---------- */

static void slugify_btn_id(const char *lbl, size_t idx, char *out, size_t cap) {
    char tmp[64];
    size_t j = 0;
    bool prev_us = true;
    for (const char *p = lbl; p && *p && j + 1 < sizeof(tmp); p++) {
        unsigned char c = (unsigned char)tolower((unsigned char)*p);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            tmp[j++] = (char)c;
            prev_us = false;
        } else if (!prev_us) {
            tmp[j++] = '_';
            prev_us = true;
        }
    }
    while (j > 0 && tmp[j - 1] == '_') j--;
    tmp[j] = '\0';
    if (j == 0) snprintf(tmp, sizeof(tmp), "btn%zu", idx + 1);
    kag_utf8_truncate(tmp, 23, out, cap);
}

kag_json_t *kag_normalize_prompt_buttons(const kag_json_t *buttons) {
    kag_json_t *out = kag_json_array();
    if (!out) return NULL;

    if (!buttons || kag_json_is_null(buttons)) {
        kag_json_t *b1 = kag_json_object();
        kag_json_obj_set_str(b1, "id", "ok");
        kag_json_obj_set_str(b1, "label", "OK");
        kag_json_obj_set_str(b1, "style", "primary");
        kag_json_arr_push(out, b1);

        kag_json_t *b2 = kag_json_object();
        kag_json_obj_set_str(b2, "id", "cancel");
        kag_json_obj_set_str(b2, "label", "Cancel");
        kag_json_obj_set_str(b2, "style", "neutral");
        kag_json_arr_push(out, b2);
        return out;
    }

    char seen[4][32];
    size_t seen_cnt = 0;
    size_t n = kag_json_is_array(buttons) ? kag_json_len(buttons) : 0;
    if (n > 4) n = 4;

    for (size_t i = 0; i < n; i++) {
        kag_json_t *ent = kag_json_arr_get(buttons, i);
        char bid[32] = {0};
        char lbl[48] = {0};
        char style[24] = {0};
        const char *def_style = (i == 0) ? "primary" : "neutral";

        if (kag_json_is_string(ent)) {
            char raw[256];
            copy_trimmed_str(kag_json_as_str(ent, ""), raw, sizeof(raw));
            if (!raw[0]) continue;
            char *c1 = strchr(raw, ':');
            if (c1) {
                *c1 = '\0';
                char *p2 = c1 + 1;
                char *c2 = strchr(p2, ':');
                char *p3 = NULL;
                if (c2) { *c2 = '\0'; p3 = c2 + 1; }
                char tb[64], tl[64], ts[32];
                copy_trimmed_str(raw, tb, sizeof(tb));
                copy_trimmed_str(p2, tl, sizeof(tl));
                copy_trimmed_str(p3 ? p3 : "", ts, sizeof(ts));
                kag_utf8_truncate(tb, 23, bid, sizeof(bid));
                kag_utf8_truncate(tl[0] ? tl : tb, 31, lbl, sizeof(lbl));
                kag_utf8_truncate(ts[0] ? ts : def_style, 15, style, sizeof(style));
            } else {
                kag_utf8_truncate(raw, 31, lbl, sizeof(lbl));
                slugify_btn_id(raw, i, bid, sizeof(bid));
                kag_utf8_truncate(def_style, 15, style, sizeof(style));
            }
        } else if (kag_json_is_object(ent)) {
            const char *jl = kag_json_get_str(ent, "label", NULL);
            const char *ji = kag_json_get_str(ent, "id", NULL);
            const char *js = kag_json_get_str(ent, "style", NULL);
            char def_lbl[32];
            snprintf(def_lbl, sizeof(def_lbl), "Option %zu", i + 1);
            const char *use_lbl = (jl && jl[0]) ? jl : ((ji && ji[0]) ? ji : def_lbl);
            kag_utf8_truncate(use_lbl, 31, lbl, sizeof(lbl));
            if (ji && ji[0]) {
                kag_utf8_truncate(ji, 23, bid, sizeof(bid));
            } else {
                slugify_btn_id(use_lbl, i, bid, sizeof(bid));
            }
            kag_utf8_truncate((js && js[0]) ? js : def_style, 15, style, sizeof(style));
        } else {
            continue;
        }

        if (!bid[0]) snprintf(bid, sizeof(bid), "btn%zu", i + 1);
        /* Deduplicate button IDs. */
        bool dup = false;
        for (size_t k = 0; k < seen_cnt; k++) {
            if (strcmp(seen[k], bid) == 0) { dup = true; break; }
        }
        if (dup) {
            char suffix[8];
            snprintf(suffix, sizeof(suffix), "_%zu", i + 1);
            char base[24];
            kag_utf8_truncate(bid, 23 - strlen(suffix), base, sizeof(base));
            snprintf(bid, sizeof(bid), "%.23s%.7s", base, suffix);
        }
        if (seen_cnt < 4) {
            snprintf(seen[seen_cnt++], sizeof(seen[0]), "%s", bid);
        }
        if (!lbl[0]) snprintf(lbl, sizeof(lbl), "%s", bid);
        if (!style[0]) snprintf(style, sizeof(style), "neutral");

        kag_json_t *item = kag_json_object();
        kag_json_obj_set_str(item, "id", bid);
        kag_json_obj_set_str(item, "label", lbl);
        kag_json_obj_set_str(item, "style", style);
        kag_json_arr_push(out, item);
    }

    if (kag_json_len(out) == 0) {
        kag_json_t *b1 = kag_json_object();
        kag_json_obj_set_str(b1, "id", "ok");
        kag_json_obj_set_str(b1, "label", "OK");
        kag_json_obj_set_str(b1, "style", "primary");
        kag_json_arr_push(out, b1);
    }
    return out;
}

static int parse_widget_status_str(const char *s, bool *recognized) {
    if (recognized) *recognized = false;
    if (!s) return 0;
    char low[32];
    copy_trimmed_str(s, low, sizeof(low));
    for (char *p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!low[0]) return 0;
    bool all_digit = true;
    for (const char *p = low; *p; p++) {
        if (!isdigit((unsigned char)*p)) { all_digit = false; break; }
    }
    if (all_digit) {
        int v = atoi(low);
        if (v < 0) v = 0;
        if (v > 3) v = 3;
        if (recognized) *recognized = true;
        return v;
    }
    static const struct { const char *name; int code; } map[] = {
        {"pending", 0}, {"todo", 0}, {"wait", 0}, {"waiting", 0},
        {"active", 1}, {"running", 1}, {"in_progress", 1}, {"working", 1},
        {"done", 2}, {"ok", 2}, {"pass", 2}, {"passed", 2}, {"complete", 2},
        {"failed", 3}, {"fail", 3}, {"error", 3}, {"err", 3},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(low, map[i].name) == 0) {
            if (recognized) *recognized = true;
            return map[i].code;
        }
    }
    return 0;
}

static int parse_widget_status_json(const kag_json_t *v) {
    if (!v) return 0;
    if (kag_json_is_bool(v)) return kag_json_as_bool(v, false) ? 2 : 0;
    if (kag_json_is_number(v)) {
        int n = (int)kag_json_as_int(v, 0);
        if (n < 0) n = 0;
        if (n > 3) n = 3;
        return n;
    }
    if (kag_json_is_string(v)) {
        return parse_widget_status_str(kag_json_as_str(v, ""), NULL);
    }
    return 0;
}

kag_json_t *kag_normalize_widget_items(const kag_json_t *items, const char *kind) {
    kag_json_t *out = kag_json_array();
    if (!out || !items || !kag_json_is_array(items)) return out;
    size_t n = kag_json_len(items);
    if (n > 6) n = 6;
    bool is_checklist = kind && str_eq_ci(kind, "checklist");

    for (size_t i = 0; i < n; i++) {
        kag_json_t *ent = kag_json_arr_get(items, i);
        kag_json_t *item = kag_json_object();
        if (kag_json_is_string(ent)) {
            char raw[256];
            copy_trimmed_str(kag_json_as_str(ent, ""), raw, sizeof(raw));
            if (!raw[0]) { kag_json_free(item); continue; }
            char *c1 = strchr(raw, ':');
            char lbl[64] = {0}, val[64] = {0};
            int st = 0;
            if (!c1) {
                copy_trimmed_str(raw, lbl, sizeof(lbl));
            } else {
                *c1 = '\0';
                char *p2 = c1 + 1;
                char *c2 = strchr(p2, ':');
                copy_trimmed_str(raw, lbl, sizeof(lbl));
                if (c2) {
                    *c2 = '\0';
                    copy_trimmed_str(p2, val, sizeof(val));
                    st = parse_widget_status_str(c2 + 1, NULL);
                } else {
                    char sec[64];
                    copy_trimmed_str(p2, sec, sizeof(sec));
                    bool rec = false;
                    int parsed = parse_widget_status_str(sec, &rec);
                    if (is_checklist && rec) {
                        val[0] = '\0';
                        st = parsed;
                    } else {
                        snprintf(val, sizeof(val), "%s", sec);
                        st = 0;
                    }
                }
            }
            obj_set_trunc(item, "label", lbl, 39);
            obj_set_trunc(item, "value", val, 23);
            kag_json_obj_set_int(item, "status", st);
            kag_json_arr_push(out, item);
        } else if (kag_json_is_object(ent)) {
            obj_set_trunc(item, "label", kag_json_get_str(ent, "label", ""), 39);
            obj_set_trunc(item, "value", kag_json_get_str(ent, "value", ""), 23);
            kag_json_obj_set_int(item, "status", parse_widget_status_json(kag_json_get(ent, "status")));
            kag_json_arr_push(out, item);
        } else {
            kag_json_free(item);
        }
    }
    return out;
}

kag_json_t *kag_normalize_mind_nodes(const kag_json_t *nodes) {
    kag_json_t *out = kag_json_array();
    if (!out || !nodes || !kag_json_is_array(nodes)) return out;
    size_t n = kag_json_len(nodes);
    if (n > 24) n = 24;

    for (size_t i = 0; i < n; i++) {
        kag_json_t *ent = kag_json_arr_get(nodes, i);
        char def_id[16];
        snprintf(def_id, sizeof(def_id), "n%zu", i + 1);
        if (kag_json_is_string(ent)) {
            char raw[256];
            copy_trimmed_str(kag_json_as_str(ent, ""), raw, sizeof(raw));
            if (!raw[0]) continue;
            char *parts[5] = {NULL};
            int np = 0;
            char *p = raw;
            while (np < 4) {
                char *c = strchr(p, ':');
                parts[np++] = p;
                if (!c) { p = NULL; break; }
                *c = '\0';
                p = c + 1;
            }
            if (p && np < 5) parts[np++] = p;

            char s0[64] = {0}, s1[64] = {0};
            if (np > 0) copy_trimmed_str(parts[0], s0, sizeof(s0));
            if (np > 1) copy_trimmed_str(parts[1], s1, sizeof(s1));
            const char *nid = s0[0] ? s0 : def_id;
            const char *lbl = s1[0] ? s1 : nid;

            kag_json_t *item = kag_json_object();
            obj_set_trunc(item, "id", nid, 31);
            obj_set_trunc(item, "label", lbl, 47);
            if (np > 2) {
                char s2[64]; copy_trimmed_str(parts[2], s2, sizeof(s2));
                if (s2[0]) obj_set_trunc(item, "kind", s2, 15);
            }
            if (np > 3) {
                char s3[64]; copy_trimmed_str(parts[3], s3, sizeof(s3));
                if (s3[0]) obj_set_trunc(item, "state", s3, 15);
            }
            if (np > 4) {
                char s4[128]; copy_trimmed_str(parts[4], s4, sizeof(s4));
                if (s4[0]) obj_set_trunc(item, "subtitle", s4, 47);
            }
            kag_json_arr_push(out, item);
        } else if (kag_json_is_object(ent)) {
            const char *nid = kag_json_get_str(ent, "id", NULL);
            if (!nid || !nid[0]) nid = def_id;
            const char *lbl = kag_json_get_str(ent, "label", NULL);
            if (!lbl) lbl = nid;
            kag_json_t *item = kag_json_object();
            obj_set_trunc(item, "id", nid, 31);
            obj_set_trunc(item, "label", lbl, 47);
            if (kag_json_has(ent, "subtitle") && !kag_json_is_null(kag_json_get(ent, "subtitle"))) {
                obj_set_trunc(item, "subtitle", kag_json_get_str(ent, "subtitle", ""), 47);
            }
            if (kag_json_has(ent, "kind") && !kag_json_is_null(kag_json_get(ent, "kind"))) {
                obj_set_trunc(item, "kind", kag_json_get_str(ent, "kind", ""), 15);
            }
            if (kag_json_has(ent, "state") && !kag_json_is_null(kag_json_get(ent, "state"))) {
                obj_set_trunc(item, "state", kag_json_get_str(ent, "state", ""), 15);
            }
            kag_json_t *cv = kag_json_get(ent, "color");
            if (cv && !kag_json_is_null(cv)) {
                if (kag_json_is_string(cv)) obj_set_trunc(item, "color", kag_json_as_str(cv, ""), 15);
                else if (kag_json_is_number(cv)) kag_json_obj_set_int(item, "color", kag_json_as_int(cv, 0));
            }
            const char *fkeys[] = {"x", "y", "energy"};
            for (int fk = 0; fk < 3; fk++) {
                kag_json_t *fv = kag_json_get(ent, fkeys[fk]);
                if (fv && kag_json_is_number(fv)) kag_json_obj_set_num(item, fkeys[fk], kag_json_as_num(fv, 0.0));
            }
            kag_json_t *pv = kag_json_get(ent, "pinned");
            if (pv && !kag_json_is_null(pv)) kag_json_obj_set_bool(item, "pinned", kag_json_as_bool(pv, false));
            kag_json_arr_push(out, item);
        }
    }
    return out;
}

kag_json_t *kag_normalize_mind_edges(const kag_json_t *edges) {
    kag_json_t *out = kag_json_array();
    if (!out || !edges || !kag_json_is_array(edges)) return out;
    size_t n = kag_json_len(edges);
    if (n > 40) n = 40;

    for (size_t i = 0; i < n; i++) {
        kag_json_t *ent = kag_json_arr_get(edges, i);
        if (kag_json_is_string(ent)) {
            char raw[256];
            copy_trimmed_str(kag_json_as_str(ent, ""), raw, sizeof(raw));
            char *arrow = strstr(raw, "->");
            if (!arrow) continue;
            *arrow = '\0';
            char src[64];
            copy_trimmed_str(raw, src, sizeof(src));
            char *rest = arrow + 2;
            char *c1 = strchr(rest, ':');
            char *p2 = NULL, *p3 = NULL;
            if (c1) {
                *c1 = '\0';
                p2 = c1 + 1;
                char *c2 = strchr(p2, ':');
                if (c2) { *c2 = '\0'; p3 = c2 + 1; }
            }
            char dst[64];
            copy_trimmed_str(rest, dst, sizeof(dst));
            if (!src[0] || !dst[0]) continue;
            kag_json_t *item = kag_json_object();
            obj_set_trunc(item, "from", src, 31);
            obj_set_trunc(item, "to", dst, 31);
            if (p2) {
                char s2[64]; copy_trimmed_str(p2, s2, sizeof(s2));
                if (s2[0]) obj_set_trunc(item, "kind", s2, 15);
            }
            if (p3) {
                char s3[64]; copy_trimmed_str(p3, s3, sizeof(s3));
                if (s3[0]) obj_set_trunc(item, "label", s3, 23);
            }
            kag_json_arr_push(out, item);
        } else if (kag_json_is_object(ent)) {
            kag_json_t *item = kag_json_object();
            const char *ekeys[] = {"from", "to", "from_id", "to_id"};
            for (int k = 0; k < 4; k++) {
                kag_json_t *v = kag_json_get(ent, ekeys[k]);
                if (v && !kag_json_is_null(v)) {
                    if (kag_json_is_string(v)) obj_set_trunc(item, ekeys[k], kag_json_as_str(v, ""), 31);
                    else if (kag_json_is_number(v)) kag_json_obj_set_int(item, ekeys[k], kag_json_as_int(v, 0));
                }
            }
            const char *ikeys[] = {"from_idx", "to_idx"};
            for (int k = 0; k < 2; k++) {
                kag_json_t *v = kag_json_get(ent, ikeys[k]);
                if (v && kag_json_is_number(v)) kag_json_obj_set_int(item, ikeys[k], kag_json_as_int(v, 0));
            }
            if (kag_json_is_string(kag_json_get(ent, "kind"))) {
                obj_set_trunc(item, "kind", kag_json_get_str(ent, "kind", ""), 15);
            }
            if (kag_json_is_string(kag_json_get(ent, "label"))) {
                obj_set_trunc(item, "label", kag_json_get_str(ent, "label", ""), 23);
            }
            if (kag_json_len(item) > 0) kag_json_arr_push(out, item);
            else kag_json_free(item);
        }
    }
    return out;
}

kag_json_t *kag_normalize_mind_packets(const kag_json_t *packets) {
    kag_json_t *out = kag_json_array();
    if (!out || !packets || !kag_json_is_array(packets)) return out;
    size_t n = kag_json_len(packets);
    if (n > 12) n = 12;

    for (size_t i = 0; i < n; i++) {
        kag_json_t *ent = kag_json_arr_get(packets, i);
        if (kag_json_is_string(ent)) {
            char raw[256];
            copy_trimmed_str(kag_json_as_str(ent, ""), raw, sizeof(raw));
            char *arrow = strstr(raw, "->");
            if (!arrow) continue;
            *arrow = '\0';
            char src[64]; copy_trimmed_str(raw, src, sizeof(src));
            char *rest = arrow + 2;
            char *c1 = strchr(rest, ':');
            char *p2 = NULL, *p3 = NULL;
            if (c1) {
                *c1 = '\0';
                p2 = c1 + 1;
                char *c2 = strchr(p2, ':');
                if (c2) { *c2 = '\0'; p3 = c2 + 1; }
            }
            char dst[64]; copy_trimmed_str(rest, dst, sizeof(dst));
            if (!src[0] || !dst[0]) continue;
            kag_json_t *item = kag_json_object();
            obj_set_trunc(item, "from", src, 31);
            obj_set_trunc(item, "to", dst, 31);
            if (p2) {
                char s2[64]; copy_trimmed_str(p2, s2, sizeof(s2));
                if (s2[0]) obj_set_trunc(item, "label", s2, 19);
            }
            if (p3) {
                char s3[64]; copy_trimmed_str(p3, s3, sizeof(s3));
                if (s3[0]) obj_set_trunc(item, "color", s3, 15);
            }
            kag_json_arr_push(out, item);
        } else if (kag_json_is_object(ent)) {
            kag_json_t *item = kag_json_object();
            const char *ekeys[] = {"from", "to", "from_id", "to_id"};
            for (int k = 0; k < 4; k++) {
                kag_json_t *v = kag_json_get(ent, ekeys[k]);
                if (v && !kag_json_is_null(v)) {
                    if (kag_json_is_string(v)) obj_set_trunc(item, ekeys[k], kag_json_as_str(v, ""), 31);
                    else if (kag_json_is_number(v)) kag_json_obj_set_int(item, ekeys[k], kag_json_as_int(v, 0));
                }
            }
            const char *ikeys[] = {"from_idx", "to_idx"};
            for (int k = 0; k < 2; k++) {
                kag_json_t *v = kag_json_get(ent, ikeys[k]);
                if (v && kag_json_is_number(v)) kag_json_obj_set_int(item, ikeys[k], kag_json_as_int(v, 0));
            }
            if (kag_json_is_string(kag_json_get(ent, "label"))) {
                obj_set_trunc(item, "label", kag_json_get_str(ent, "label", ""), 19);
            }
            kag_json_t *cv = kag_json_get(ent, "color");
            if (cv && !kag_json_is_null(cv)) {
                if (kag_json_is_string(cv)) obj_set_trunc(item, "color", kag_json_as_str(cv, ""), 15);
                else if (kag_json_is_number(cv)) kag_json_obj_set_int(item, "color", kag_json_as_int(cv, 0));
            }
            kag_json_t *tv = kag_json_get(ent, "t");
            if (tv && kag_json_is_number(tv)) kag_json_obj_set_num(item, "t", kag_json_as_num(tv, 0.0));
            if (kag_json_len(item) > 0) kag_json_arr_push(out, item);
            else kag_json_free(item);
        }
    }
    return out;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

kag_json_t *kag_normalize_canvas_strokes(const kag_json_t *strokes) {
    kag_json_t *out = kag_json_array();
    if (!out || !strokes || !kag_json_is_array(strokes)) return out;
    size_t n = kag_json_len(strokes);
    if (n > 32) n = 32;
    size_t total_pts = 0;

    for (size_t i = 0; i < n && total_pts < 1024; i++) {
        kag_json_t *ent = kag_json_arr_get(strokes, i);
        if (!kag_json_is_object(ent)) continue;
        kag_json_t *raw_pts = kag_json_get(ent, "points");
        if (!kag_json_is_array(raw_pts)) continue;

        kag_json_t *pts = kag_json_array();
        size_t m = kag_json_len(raw_pts);
        for (size_t j = 0; j < m && total_pts < 1024; j++) {
            kag_json_t *pt = kag_json_arr_get(raw_pts, j);
            double fx = 0.0, fy = 0.0;
            if (kag_json_is_array(pt) && kag_json_len(pt) >= 2) {
                fx = kag_json_as_num(kag_json_arr_get(pt, 0), 0.0);
                fy = kag_json_as_num(kag_json_arr_get(pt, 1), 0.0);
            } else if (kag_json_is_object(pt) && kag_json_has(pt, "x") && kag_json_has(pt, "y")) {
                fx = kag_json_get_num(pt, "x", 0.0);
                fy = kag_json_get_num(pt, "y", 0.0);
            } else {
                continue;
            }
            kag_json_t *pair = kag_json_array();
            kag_json_arr_push(pair, kag_json_int(clamp_int((int)llround(fx), 0, 1023)));
            kag_json_arr_push(pair, kag_json_int(clamp_int((int)llround(fy), 0, 599)));
            kag_json_arr_push(pts, pair);
            total_pts++;
        }
        if (kag_json_len(pts) == 0) {
            kag_json_free(pts);
            continue;
        }
        kag_json_t *item = kag_json_object();
        kag_json_obj_set(item, "points", pts);
        kag_json_t *cv = kag_json_get(ent, "color");
        if (cv && !kag_json_is_null(cv)) {
            if (kag_json_is_string(cv)) obj_set_trunc(item, "color", kag_json_as_str(cv, ""), 15);
            else if (kag_json_is_number(cv)) kag_json_obj_set_int(item, "color", kag_json_as_int(cv, 0));
        }
        kag_json_t *wv = kag_json_get(ent, "width");
        if (wv && kag_json_is_number(wv)) {
            kag_json_obj_set_int(item, "width", clamp_int((int)kag_json_as_int(wv, 4), 1, 32));
        }
        kag_json_t *av = kag_json_get(ent, "animate");
        if (av && !kag_json_is_null(av)) {
            kag_json_obj_set_bool(item, "animate", kag_json_as_bool(av, false));
        }
        kag_json_arr_push(out, item);
    }
    return out;
}

kag_json_t *kag_normalize_canvas_callouts(const kag_json_t *callouts) {
    kag_json_t *out = kag_json_array();
    if (!out || !callouts || !kag_json_is_array(callouts)) return out;
    size_t n = kag_json_len(callouts);
    if (n > 16) n = 16;

    for (size_t i = 0; i < n; i++) {
        kag_json_t *ent = kag_json_arr_get(callouts, i);
        if (kag_json_is_string(ent)) {
            char raw[256];
            copy_trimmed_str(kag_json_as_str(ent, ""), raw, sizeof(raw));
            char *parts[5] = {NULL};
            int np = 0;
            char *p = raw;
            while (np < 4) {
                char *c = strchr(p, ':');
                parts[np++] = p;
                if (!c) { p = NULL; break; }
                *c = '\0';
                p = c + 1;
            }
            if (p && np < 5) parts[np++] = p;
            if (np < 2 || !strchr(parts[1], ',')) continue;

            char kind[24];
            copy_trimmed_str(parts[0], kind, sizeof(kind));
            if (!kind[0]) snprintf(kind, sizeof(kind), "arrow");

            double x = 0.0, y = 0.0;
            if (sscanf(parts[1], "%lf,%lf", &x, &y) != 2) continue;

            kag_json_t *item = kag_json_object();
            obj_set_trunc(item, "kind", kind, 15);
            kag_json_obj_set_int(item, "x", clamp_int((int)llround(x), 0, 1023));
            kag_json_obj_set_int(item, "y", clamp_int((int)llround(y), 0, 599));

            int ridx = 2;
            if (ridx < np && strchr(parts[ridx], ',')) {
                double a = 0.0, b = 0.0;
                if (sscanf(parts[ridx], "%lf,%lf", &a, &b) == 2) {
                    if (strcmp(kind, "box") == 0) {
                        kag_json_obj_set_int(item, "w", clamp_int((int)llround(a), 1, 1024));
                        kag_json_obj_set_int(item, "h", clamp_int((int)llround(b), 1, 600));
                    } else {
                        kag_json_obj_set_int(item, "tx", clamp_int((int)llround(a), 0, 1023));
                        kag_json_obj_set_int(item, "ty", clamp_int((int)llround(b), 0, 599));
                    }
                    ridx++;
                }
            } else if (ridx < np && strcmp(kind, "circle") == 0) {
                char srad[32];
                copy_trimmed_str(parts[ridx], srad, sizeof(srad));
                bool alldig = srad[0] != '\0';
                for (const char *q = srad; *q; q++) {
                    if (!isdigit((unsigned char)*q)) { alldig = false; break; }
                }
                if (alldig) {
                    kag_json_obj_set_int(item, "r", clamp_int(atoi(srad), 1, 600));
                    ridx++;
                }
            }
            if (ridx < np) {
                char sl[64]; copy_trimmed_str(parts[ridx++], sl, sizeof(sl));
                if (sl[0]) obj_set_trunc(item, "label", sl, 47);
            }
            if (ridx < np) {
                char sc[32]; copy_trimmed_str(parts[ridx++], sc, sizeof(sc));
                if (sc[0]) obj_set_trunc(item, "color", sc, 15);
            }
            kag_json_arr_push(out, item);
        } else if (kag_json_is_object(ent)) {
            const char *kind = kag_json_get_str(ent, "kind", NULL);
            if (!kind || !kind[0]) kind = kag_json_get_str(ent, "type", "arrow");
            kag_json_t *item = kag_json_object();
            obj_set_trunc(item, "kind", kind, 15);
            kag_json_obj_set_int(item, "x", clamp_int((int)llround(kag_json_get_num(ent, "x", 0.0)), 0, 1023));
            kag_json_obj_set_int(item, "y", clamp_int((int)llround(kag_json_get_num(ent, "y", 0.0)), 0, 599));
            if (kag_json_is_number(kag_json_get(ent, "tx")))
                kag_json_obj_set_int(item, "tx", clamp_int((int)llround(kag_json_get_num(ent, "tx", 0.0)), 0, 1023));
            if (kag_json_is_number(kag_json_get(ent, "ty")))
                kag_json_obj_set_int(item, "ty", clamp_int((int)llround(kag_json_get_num(ent, "ty", 0.0)), 0, 599));
            if (kag_json_is_number(kag_json_get(ent, "w")))
                kag_json_obj_set_int(item, "w", clamp_int((int)llround(kag_json_get_num(ent, "w", 1.0)), 1, 1024));
            if (kag_json_is_number(kag_json_get(ent, "h")))
                kag_json_obj_set_int(item, "h", clamp_int((int)llround(kag_json_get_num(ent, "h", 1.0)), 1, 600));
            if (kag_json_is_number(kag_json_get(ent, "r")))
                kag_json_obj_set_int(item, "r", clamp_int((int)llround(kag_json_get_num(ent, "r", 1.0)), 1, 600));
            kag_json_t *cv = kag_json_get(ent, "color");
            if (cv && !kag_json_is_null(cv)) {
                if (kag_json_is_string(cv)) obj_set_trunc(item, "color", kag_json_as_str(cv, ""), 15);
                else if (kag_json_is_number(cv)) kag_json_obj_set_int(item, "color", kag_json_as_int(cv, 0));
            }
            if (kag_json_is_string(kag_json_get(ent, "label"))) {
                obj_set_trunc(item, "label", kag_json_get_str(ent, "label", ""), 47);
            }
            kag_json_arr_push(out, item);
        }
    }
    return out;
}

static bool valid_synth_wave(const char *w) {
    static const char *waves[] = {
        "sine", "tri", "triangle", "fm", "marimba", "chord", "noise", NULL
    };
    for (int i = 0; waves[i]; i++) {
        if (strcmp(w, waves[i]) == 0) return true;
    }
    return false;
}

static bool valid_synth_chord(const char *c) {
    static const char *modes[] = { "maj9", "maj", "min7", "sus2", NULL };
    for (int i = 0; modes[i]; i++) {
        if (strcmp(c, modes[i]) == 0) return true;
    }
    return false;
}

static bool validate_synth_float_json(const kag_json_t *v, const char *name,
                                      double lo, double hi, double *out,
                                      char *err, size_t err_cap) {
    if (!kag_json_is_number(v)) {
        set_cli_err(err, err_cap, "synth note '%s' must be a number", name);
        return false;
    }
    double f = kag_json_as_num(v, 0.0);
    if (!isfinite(f) || f < lo || f > hi) {
        set_cli_err(err, err_cap, "synth note '%s' must be in [%g, %g]", name, lo, hi);
        return false;
    }
    *out = f;
    return true;
}

static bool validate_synth_int_json(const kag_json_t *v, const char *name,
                                    int64_t lo, int64_t hi, int64_t *out,
                                    char *err, size_t err_cap) {
    if (!kag_json_is_int(v)) {
        set_cli_err(err, err_cap, "synth note '%s' must be an integer", name);
        return false;
    }
    int64_t iv = kag_json_as_int(v, 0);
    if (iv < lo || iv > hi) {
        set_cli_err(err, err_cap, "synth note '%s' must be in [%lld, %lld]",
                    name, (long long)lo, (long long)hi);
        return false;
    }
    *out = iv;
    return true;
}

kag_json_t *kag_normalize_synth_notes(const kag_json_t *notes, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!notes || !kag_json_is_array(notes)) {
        set_cli_err(err, err_cap, "synth notes must be a JSON array");
        return NULL;
    }
    size_t n = kag_json_len(notes);
    /* R2-M28-L2: strictly enforce <= 24 notes! */
    if (n > KAG_SYNTH_MAX_NOTES) {
        set_cli_err(err, err_cap, "too many synth notes (%zu > %u max)",
                    n, (unsigned int)KAG_SYNTH_MAX_NOTES);
        return NULL;
    }

    kag_json_t *out = kag_json_array();
    if (!out) return NULL;

    for (size_t i = 0; i < n; i++) {
        kag_json_t *ent = kag_json_arr_get(notes, i);
        if (kag_json_is_string(ent)) {
            char raw[256];
            copy_trimmed_str(kag_json_as_str(ent, ""), raw, sizeof(raw));
            if (!raw[0]) continue;
            char *parts[5] = {NULL};
            int np = 0;
            char *p = raw;
            while (np < 5) {
                char *c = strchr(p, ':');
                parts[np++] = p;
                if (!c) break;
                *c = '\0';
                p = c + 1;
            }
            char s0[64]; copy_trimmed_str(parts[0], s0, sizeof(s0));
            if (!s0[0]) continue;
            char *ep = NULL;
            double freq = strtod(s0, &ep);
            if (!ep || *ep != '\0' || !isfinite(freq) || freq < 0.0 || freq > 20000.0) {
                set_cli_err(err, err_cap, "invalid synth note freq: %s", s0);
                kag_json_free(out);
                return NULL;
            }
            kag_json_t *item = kag_json_object();
            kag_json_obj_set_num(item, "freq", freq);

            if (np > 1) {
                char s1[64]; copy_trimmed_str(parts[1], s1, sizeof(s1));
                if (s1[0]) {
                    char *ep1 = NULL;
                    long long ms = strtoll(s1, &ep1, 10);
                    if (!ep1 || *ep1 != '\0' || ms < 10 || ms > 10000) {
                        set_cli_err(err, err_cap, "invalid synth note ms: %s", s1);
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_int(item, "ms", (int64_t)ms);
                }
            }
            if (np > 2) {
                char s2[64]; copy_trimmed_str(parts[2], s2, sizeof(s2));
                for (char *q = s2; *q; q++) *q = (char)tolower((unsigned char)*q);
                if (s2[0]) {
                    if (!valid_synth_wave(s2)) {
                        set_cli_err(err, err_cap, "invalid synth note wave: %s", s2);
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_str(item, "wave", s2);
                }
            }
            if (np > 3) {
                char s3[64]; copy_trimmed_str(parts[3], s3, sizeof(s3));
                if (s3[0]) {
                    char *ep3 = NULL;
                    double fe = strtod(s3, &ep3);
                    if (!ep3 || *ep3 != '\0' || !isfinite(fe) || fe < 0.0 || fe > 20000.0) {
                        set_cli_err(err, err_cap, "invalid synth note freq_end: %s", s3);
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_num(item, "freq_end", fe);
                }
            }
            if (np > 4) {
                char s4[64]; copy_trimmed_str(parts[4], s4, sizeof(s4));
                if (s4[0]) {
                    char *ep4 = NULL;
                    double amp = strtod(s4, &ep4);
                    if (!ep4 || *ep4 != '\0' || !isfinite(amp) || amp < 0.0 || amp > 1.0) {
                        set_cli_err(err, err_cap, "invalid synth note amp: %s", s4);
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_num(item, "amp", amp);
                }
            }
            kag_json_arr_push(out, item);
        } else if (kag_json_is_object(ent)) {
            kag_json_t *item = kag_json_object();

            const char *wkeys[] = {"wave", "waveform"};
            for (int k = 0; k < 2; k++) {
                kag_json_t *v = kag_json_get(ent, wkeys[k]);
                if (v && !kag_json_is_null(v)) {
                    if (!kag_json_is_string(v)) {
                        set_cli_err(err, err_cap, "synth note '%s' must be a string", wkeys[k]);
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    char w[32];
                    copy_trimmed_str(kag_json_as_str(v, ""), w, sizeof(w));
                    for (char *q = w; *q; q++) *q = (char)tolower((unsigned char)*q);
                    if (!valid_synth_wave(w)) {
                        set_cli_err(err, err_cap, "invalid synth note '%s': %s", wkeys[k], w);
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_str(item, wkeys[k], w);
                }
            }

            const char *fkeys[] = {"freq", "freq_hz", "freq_start_hz", "freq_end", "freq_end_hz"};
            for (int k = 0; k < 5; k++) {
                kag_json_t *v = kag_json_get(ent, fkeys[k]);
                if (v && !kag_json_is_null(v)) {
                    double dv = 0.0;
                    if (!validate_synth_float_json(v, fkeys[k], 0.0, 20000.0, &dv, err, err_cap)) {
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_num(item, fkeys[k], dv);
                }
            }

            const char *akeys[] = {"amp", "gain"};
            for (int k = 0; k < 2; k++) {
                kag_json_t *v = kag_json_get(ent, akeys[k]);
                if (v && !kag_json_is_null(v)) {
                    double dv = 0.0;
                    if (!validate_synth_float_json(v, akeys[k], 0.0, 1.0, &dv, err, err_cap)) {
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_num(item, akeys[k], dv);
                }
            }

            kag_json_t *fmr = kag_json_get(ent, "fm_ratio");
            if (fmr && !kag_json_is_null(fmr)) {
                double dv = 0.0;
                if (!validate_synth_float_json(fmr, "fm_ratio", 0.0, 8.0, &dv, err, err_cap)) {
                    kag_json_free(item); kag_json_free(out);
                    return NULL;
                }
                kag_json_obj_set_num(item, "fm_ratio", dv);
            }
            kag_json_t *fmi = kag_json_get(ent, "fm_index");
            if (fmi && !kag_json_is_null(fmi)) {
                double dv = 0.0;
                if (!validate_synth_float_json(fmi, "fm_index", 0.0, 6.0, &dv, err, err_cap)) {
                    kag_json_free(item); kag_json_free(out);
                    return NULL;
                }
                kag_json_obj_set_num(item, "fm_index", dv);
            }

            const char *dkeys[] = {"ms", "duration_ms"};
            for (int k = 0; k < 2; k++) {
                kag_json_t *v = kag_json_get(ent, dkeys[k]);
                if (v && !kag_json_is_null(v)) {
                    int64_t iv = 0;
                    if (!validate_synth_int_json(v, dkeys[k], 10, 10000, &iv, err, err_cap)) {
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_int(item, dkeys[k], iv);
                }
            }

            kag_json_t *dlv = kag_json_get(ent, "delay_ms");
            if (dlv && !kag_json_is_null(dlv)) {
                int64_t iv = 0;
                if (!validate_synth_int_json(dlv, "delay_ms", 0, 10000, &iv, err, err_cap)) {
                    kag_json_free(item); kag_json_free(out);
                    return NULL;
                }
                kag_json_obj_set_int(item, "delay_ms", iv);
            }

            const char *ekeys[] = {"attack_ms", "release_ms"};
            for (int k = 0; k < 2; k++) {
                kag_json_t *v = kag_json_get(ent, ekeys[k]);
                if (v && !kag_json_is_null(v)) {
                    int64_t iv = 0;
                    if (!validate_synth_int_json(v, ekeys[k], 0, 5000, &iv, err, err_cap)) {
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_int(item, ekeys[k], iv);
                }
            }

            kag_json_t *cm = kag_json_get(ent, "chord_mode");
            if (cm && !kag_json_is_null(cm)) {
                if (kag_json_is_int(cm)) {
                    int64_t iv = kag_json_as_int(cm, -1);
                    if (iv < 0 || iv > 3) {
                        set_cli_err(err, err_cap, "synth note 'chord_mode' integer must be in [0, 3]");
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_int(item, "chord_mode", iv);
                } else if (kag_json_is_string(cm)) {
                    char cms[32];
                    copy_trimmed_str(kag_json_as_str(cm, ""), cms, sizeof(cms));
                    for (char *q = cms; *q; q++) *q = (char)tolower((unsigned char)*q);
                    if (!valid_synth_chord(cms)) {
                        set_cli_err(err, err_cap, "invalid synth note 'chord_mode': %s", cms);
                        kag_json_free(item); kag_json_free(out);
                        return NULL;
                    }
                    kag_json_obj_set_str(item, "chord_mode", cms);
                } else {
                    set_cli_err(err, err_cap, "synth note 'chord_mode' must be string or int 0..3");
                    kag_json_free(item); kag_json_free(out);
                    return NULL;
                }
            }

            if (kag_json_len(item) > 0) kag_json_arr_push(out, item);
            else kag_json_free(item);
        } else {
            set_cli_err(err, err_cap, "synth note entry must be object or spec string");
            kag_json_free(out);
            return NULL;
        }
    }
    return out;
}

/* ---------- High-Level M1..M28 Methods ---------- */

kag_json_t *kag_client_http_info(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/info", NULL, err, err_cap);
}

int kag_client_snapshot_jpeg(kag_client_t *c, uint8_t **out_buf, size_t *out_len,
                             char *err, size_t err_cap) {
    return kag_client_http_get_bytes(c, "/api/snapshot", out_buf, out_len, err, err_cap);
}

int kag_client_screenshot_jpeg(kag_client_t *c, uint8_t **out_buf, size_t *out_len,
                               char *err, size_t err_cap) {
    return kag_client_http_get_bytes(c, "/api/screenshot", out_buf, out_len, err, err_cap);
}

int kag_client_stream_url(const kag_client_t *c, char *out_url, size_t cap) {
    if (!c || !out_url || cap < 16) return -1;
    char ip[256];
    (void)kag_resolve_host(c->host, ip, sizeof(ip));
    if (c->token[0]) {
        char *enc = kag_url_encode(c->token);
        if (!enc) return -1;
        int n = snprintf(out_url, cap, "http://%s:81/stream?token=%s", ip, enc);
        free(enc);
        return (n > 0 && (size_t)n < cap) ? 0 : -1;
    }
    int n = snprintf(out_url, cap, "http://%s:81/stream", ip);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

kag_json_t *kag_client_express(kag_client_t *c, const char *face, double intensity,
                               int hold_ms, bool chime, kag_transport_t transport,
                               char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "express");
    obj_set_trunc(p, "face", face ? face : "neutral", 23);
    kag_json_obj_set_num(p, "intensity", intensity);
    kag_json_obj_set_int(p, "ms", hold_ms);
    if (chime) kag_json_obj_set_bool(p, "chime", true);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_mood(kag_client_t *c, const char *face,
                            kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "mood");
    obj_set_trunc(p, "face", face ? face : "neutral", 23);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_look(kag_client_t *c, double x, double y,
                            kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "look");
    kag_json_obj_set_num(p, "x", x);
    kag_json_obj_set_num(p, "y", y);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_talk(kag_client_t *c, double level,
                            kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "talk");
    kag_json_obj_set_num(p, "level", level);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_simple_cmd(kag_client_t *c, const char *cmd,
                                  kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", cmd ? cmd : "ping");
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_brightness(kag_client_t *c, int percent,
                                  kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "brightness");
    kag_json_obj_set_int(p, "percent", percent);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_poke(kag_client_t *c, int x, int y,
                            kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "poke");
    kag_json_obj_set_int(p, "x", x);
    kag_json_obj_set_int(p, "y", y);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_sound(kag_client_t *c, int enabled_opt,
                             kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "sound");
    if (enabled_opt >= 0) kag_json_obj_set_bool(p, "enabled", enabled_opt != 0);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_chime(kag_client_t *c, const char *face,
                             kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "chime");
    obj_set_trunc(p, "face", face ? face : "happy", 23);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_tone(kag_client_t *c, int hz, int ms,
                            kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "tone");
    kag_json_obj_set_int(p, "hz", hz);
    kag_json_obj_set_int(p, "ms", ms);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_volume(kag_client_t *c, int percent,
                              kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "volume");
    kag_json_obj_set_int(p, "percent", percent);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_play_wav_bytes(kag_client_t *c, const uint8_t *wav, size_t wav_len,
                                      kag_transport_t transport, char *err, size_t err_cap) {
    if (!wav || wav_len == 0) {
        set_cli_err(err, err_cap, "empty WAV payload");
        return NULL;
    }
    char *b64 = kag_b64_encode(wav, wav_len, NULL);
    if (!b64) {
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "play");
    kag_json_obj_set_str(p, "wav", b64);
    free(b64);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_mic_record(kag_client_t *c, int ms,
                                  kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "mic");
    kag_json_obj_set_int(p, "ms", ms);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_say(kag_client_t *c, const char *text, int ms,
                           const char *style, const char *face, bool talk,
                           kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "say");
    obj_set_trunc(p, "text", text ? text : "", 219);
    kag_json_obj_set_int(p, "ms", ms);
    obj_set_trunc(p, "style", (style && style[0]) ? style : "bubble", 15);
    kag_json_obj_set_bool(p, "talk", talk);
    if (face && face[0]) obj_set_trunc(p, "face", face, 23);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_clear_text(kag_client_t *c, kag_transport_t transport,
                                  char *err, size_t err_cap) {
    return kag_client_simple_cmd(c, "clear_text", transport, err, err_cap);
}

kag_json_t *kag_client_clear_media(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "POST", "/api/media/clear", NULL, err, err_cap);
}

kag_json_t *kag_client_media_state(kag_client_t *c, kag_transport_t transport,
                                   char *err, size_t err_cap) {
    return kag_client_simple_cmd(c, "media_state", transport, err, err_cap);
}

/* P2-10: Dynamic query-string builder with checked appends (no 1024B truncation). */
static int qs_append_kv_buf(kag_buf_t *qs, bool *first, const char *k, const char *v) {
    char *enc = kag_url_encode(v ? v : "");
    if (!enc) return -1;
    int rc = 0;
    if (!*first) rc |= kag_buf_append(qs, "&", 1);
    rc |= kag_buf_append(qs, k, strlen(k));
    rc |= kag_buf_append(qs, "=", 1);
    rc |= kag_buf_append(qs, enc, strlen(enc));
    free(enc);
    if (rc != 0) return -1;
    *first = false;
    return 0;
}

kag_json_t *kag_client_show_media_bytes(kag_client_t *c, const uint8_t *data, size_t len,
                                        int ms, const char *caption,
                                        const char *after_face, int after_ms,
                                        const char *after_say, bool dismiss_on_touch,
                                        bool pip, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !data || len == 0) {
        set_cli_err(err, err_cap, "empty media upload");
        return NULL;
    }

    kag_buf_t path_buf;
    kag_buf_init(&path_buf);
    if (kag_buf_append(&path_buf, "/api/media?", 11) != 0) {
        kag_buf_free(&path_buf);
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    bool first = true;
    int qrc = 0;
    char numbuf[32];
    snprintf(numbuf, sizeof(numbuf), "%d", ms);
    qrc |= qs_append_kv_buf(&path_buf, &first, "ms", numbuf);
    qrc |= qs_append_kv_buf(&path_buf, &first, "dismiss_on_touch", dismiss_on_touch ? "1" : "0");
    if (caption && caption[0]) {
        char t[220]; kag_utf8_truncate(caption, 219, t, sizeof(t));
        qrc |= qs_append_kv_buf(&path_buf, &first, "caption", t);
    }
    if (after_face && after_face[0]) {
        char t[24]; kag_utf8_truncate(after_face, 23, t, sizeof(t));
        qrc |= qs_append_kv_buf(&path_buf, &first, "after_face", t);
        snprintf(numbuf, sizeof(numbuf), "%d", after_ms);
        qrc |= qs_append_kv_buf(&path_buf, &first, "after_ms", numbuf);
    }
    if (after_say && after_say[0]) {
        char t[220]; kag_utf8_truncate(after_say, 219, t, sizeof(t));
        qrc |= qs_append_kv_buf(&path_buf, &first, "after_say", t);
    }
    if (pip) qrc |= qs_append_kv_buf(&path_buf, &first, "pip", "1");
    qrc |= kag_buf_append(&path_buf, "", 1);
    if (qrc != 0) {
        kag_buf_free(&path_buf);
        set_cli_err(err, err_cap, "failed building media query string");
        return NULL;
    }

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.host = c->host;
    req.port = c->http_port;
    req.path = (const char *)path_buf.data;
    req.token = c->token[0] ? c->token : NULL;
    req.content_type = "application/octet-stream";
    req.body = data;
    req.body_len = len;
    req.timeout_ms = 60000;

    kag_http_resp_t resp;
    int hrc = client_http_request(c, &req, &resp);
    kag_buf_free(&path_buf);
    if (hrc != 0) {
        set_cli_err(err, err_cap, "%s", resp.err);
        kag_http_resp_free(&resp);
        return NULL;
    }
    kag_json_t *obj = kag_json_parse((const char *)resp.body, resp.body_len, NULL);
    if (!obj) {
        obj = kag_json_object();
        kag_json_obj_set_bool(obj, "ok", resp.status >= 200 && resp.status < 300);
        kag_json_obj_set_int(obj, "status", resp.status);
    }
    kag_json_obj_set_int(obj, "upload_bytes", (int64_t)len);
    kag_http_resp_free(&resp);
    return obj;
}

kag_json_t *kag_client_show_media(kag_client_t *c, const char *source, int ms,
                                  const char *caption, const char *after_face,
                                  int after_ms, const char *after_say,
                                  bool dismiss_on_touch, bool raw,
                                  int max_w, int max_h, int max_frames,
                                  int fps, int quality, bool pip,
                                  char *err, size_t err_cap) {
    uint8_t *body = NULL;
    size_t body_len = 0;
    if (raw) {
        if (strncmp(source, "http://", 7) == 0 || strncmp(source, "https://", 8) == 0) {
            kag_http_resp_t dl;
            if (kag_curl_get(source, NULL, 30000, 16u * 1024u * 1024u, &dl) != 0 ||
                dl.status < 200 || dl.status >= 300) {
                set_cli_err(err, err_cap, "download failed: %s", dl.err);
                kag_http_resp_free(&dl);
                return NULL;
            }
            body = dl.body;
            body_len = dl.body_len;
            dl.body = NULL;
            kag_http_resp_free(&dl);
        } else {
            if (kag_read_file(source, &body, &body_len, 16u * 1024u * 1024u, err, err_cap) != 0) {
                return NULL;
            }
        }
    } else {
        if (kag_pack_media_to_vcaf(source, max_w, max_h, max_frames, fps, quality,
                                   &body, &body_len, err, err_cap) != 0) {
            return NULL;
        }
    }
    kag_json_t *res = kag_client_show_media_bytes(c, body, body_len, ms, caption,
                                                  after_face, after_ms, after_say,
                                                  dismiss_on_touch, pip, err, err_cap);
    free(body);
    return res;
}

kag_json_t *kag_client_sd(kag_client_t *c, const char *action, const char *path,
                          kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "sd");
    kag_json_obj_set_str(p, "action", (action && action[0]) ? action : "status");
    if (path && path[0]) kag_json_obj_set_str(p, "path", path);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_eth_status(kag_client_t *c, kag_transport_t transport,
                                  char *err, size_t err_cap) {
    return kag_client_simple_cmd(c, "eth", transport, err, err_cap);
}

/* ---------- Face Packs, Presets & Animations ---------- */

kag_json_t *kag_client_get_pack(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/pack", NULL, err, err_cap);
}

kag_json_t *kag_client_load_pack_json(kag_client_t *c, const char *json_text,
                                      size_t json_len, bool persist,
                                      char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !json_text || json_len == 0) {
        set_cli_err(err, err_cap, "empty pack JSON");
        return NULL;
    }
    if (json_len > KAG_PACK_MAX_BYTES) {
        set_cli_err(err, err_cap, "pack JSON too large (%zu bytes > %u limit)",
                    json_len, (unsigned int)KAG_PACK_MAX_BYTES);
        return NULL;
    }
    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.host = c->host;
    req.port = c->http_port;
    req.path = persist ? "/api/pack?persist=1" : "/api/pack?persist=0";
    req.token = c->token[0] ? c->token : NULL;
    req.content_type = "application/json";
    req.body = (const uint8_t *)json_text;
    req.body_len = json_len;
    req.timeout_ms = c->timeout_ms;

    kag_http_resp_t resp;
    if (client_http_request(c, &req, &resp) != 0) {
        set_cli_err(err, err_cap, "%s", resp.err);
        kag_http_resp_free(&resp);
        return NULL;
    }
    kag_json_t *obj = kag_json_parse((const char *)resp.body, resp.body_len, NULL);
    if (!obj) {
        obj = kag_json_object();
        kag_json_obj_set_bool(obj, "ok", false);
        kag_json_obj_set_str(obj, "error", resp.body_len ? (const char *)resp.body : "pack upload failed");
    }
    kag_http_resp_free(&resp);
    return obj;
}

kag_json_t *kag_client_load_pack_file(kag_client_t *c, const char *path, bool persist,
                                      char *err, size_t err_cap) {
    uint8_t *data = NULL;
    size_t len = 0;
    if (kag_read_file(path, &data, &len, KAG_PACK_MAX_BYTES + 1, err, err_cap) != 0) {
        return NULL;
    }
    kag_json_t *res = kag_client_load_pack_json(c, (const char *)data, len, persist, err, err_cap);
    free(data);
    return res;
}

kag_json_t *kag_client_reset_pack(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "POST", "/api/pack/reset", NULL, err, err_cap);
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

kag_json_t *kag_client_list_presets(const char *presets_dir, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    const char *dir = (presets_dir && presets_dir[0]) ? presets_dir : "presets";
    kag_json_t *list = kag_json_array();
    if (!list) return NULL;

    DIR *d = opendir(dir);
    if (!d) return list;

    char **names = NULL;
    size_t n_names = 0, cap_names = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        if (l < 6 || strcmp(de->d_name + l - 5, ".json") != 0) continue;
        if (n_names == cap_names) {
            size_t nc = cap_names ? cap_names * 2 : 16;
            char **nn = (char **)realloc(names, nc * sizeof(char *));
            if (!nn) break;
            names = nn;
            cap_names = nc;
        }
        names[n_names++] = strdup(de->d_name);
    }
    closedir(d);

    if (n_names > 1) qsort(names, n_names, sizeof(char *), cmp_str_ptr);

    for (size_t i = 0; i < n_names; i++) {
        char fpath[1024];
        snprintf(fpath, sizeof(fpath), "%s/%s", dir, names[i]);
        uint8_t *raw = NULL;
        size_t rlen = 0;
        if (kag_read_file(fpath, &raw, &rlen, KAG_PACK_MAX_BYTES * 2, NULL, 0) == 0) {
            kag_json_t *data = kag_json_parse((const char *)raw, rlen, NULL);
            free(raw);
            if (data && kag_json_is_object(data)) {
                char stem[128];
                size_t sl = strlen(names[i]) - 5;
                if (sl >= sizeof(stem)) sl = sizeof(stem) - 1;
                memcpy(stem, names[i], sl);
                stem[sl] = '\0';

                kag_json_t *theme = kag_json_get(data, "theme");
                kag_json_t *ent = kag_json_object();
                const char *pid = kag_json_get_str(data, "id", NULL);
                kag_json_obj_set_str(ent, "id", (pid && pid[0]) ? pid : stem);
                kag_json_obj_set_str(ent, "name", kag_json_get_str(data, "name", names[i]));
                kag_json_obj_set_str(ent, "description", kag_json_get_str(data, "description", ""));
                kag_json_obj_set_str(ent, "default_mood", kag_json_get_str(data, "default_mood", "neutral"));
                kag_json_obj_set_str(ent, "head_shape", kag_json_get_str(theme, "head_shape", "circle"));
                kag_json_obj_set_str(ent, "eye_style", kag_json_get_str(theme, "eye_style", "round"));
                kag_json_obj_set_str(ent, "mouth_style", kag_json_get_str(theme, "mouth_style", "classic"));
                kag_json_obj_set_str(ent, "brow_style", kag_json_get_str(theme, "brow_style", "classic"));
                kag_json_obj_set_str(ent, "bg_fx", kag_json_get_str(theme, "bg_fx", "gradient"));

                kag_json_t *expr_keys = kag_json_array();
                kag_json_t *exprs = kag_json_get(data, "expressions");
                if (kag_json_is_object(exprs)) {
                    for (size_t k = 0; k < kag_json_len(exprs); k++) {
                        kag_json_arr_push(expr_keys, kag_json_string(kag_json_obj_key(exprs, k)));
                    }
                }
                kag_json_obj_set(ent, "custom_expressions", expr_keys);

                kag_json_t *anim_keys = kag_json_array();
                kag_json_t *anims = kag_json_get(data, "animations");
                if (kag_json_is_object(anims)) {
                    for (size_t k = 0; k < kag_json_len(anims); k++) {
                        kag_json_arr_push(anim_keys, kag_json_string(kag_json_obj_key(anims, k)));
                    }
                }
                kag_json_obj_set(ent, "animations", anim_keys);
                kag_json_obj_set_str(ent, "path", fpath);
                kag_json_arr_push(list, ent);
            }
            kag_json_free(data);
        }
        free(names[i]);
    }
    free(names);
    return list;
}

kag_json_t *kag_client_load_preset(kag_client_t *c, const char *presets_dir,
                                   const char *name_or_id, bool persist,
                                   char *err, size_t err_cap) {
    if (!c || !name_or_id || !name_or_id[0]) {
        set_cli_err(err, err_cap, "preset name is required");
        return NULL;
    }
    kag_json_t *presets = kag_client_list_presets(presets_dir, err, err_cap);
    if (!presets) return NULL;

    char target[128];
    copy_trimmed_str(name_or_id, target, sizeof(target));
    kag_json_t *res = NULL;
    bool found = false;

    for (size_t i = 0; i < kag_json_len(presets); i++) {
        kag_json_t *p = kag_json_arr_get(presets, i);
        const char *pid = kag_json_get_str(p, "id", "");
        const char *fpath = kag_json_get_str(p, "path", "");
        const char *base = strrchr(fpath, '/');
        base = base ? base + 1 : fpath;
        char stem[128] = {0};
        size_t bl = strlen(base);
        if (bl > 5) {
            size_t sl = bl - 5;
            if (sl >= sizeof(stem)) sl = sizeof(stem) - 1;
            memcpy(stem, base, sl);
            stem[sl] = '\0';
        }
        if (str_eq_ci(pid, target) || str_eq_ci(stem, target)) {
            found = true;
            res = kag_client_load_pack_file(c, fpath, persist, err, err_cap);
            break;
        }
    }
    kag_json_free(presets);
    if (!found) {
        set_cli_err(err, err_cap, "unknown preset '%s'", name_or_id);
        return NULL;
    }
    return res;
}

kag_json_t *kag_client_animate(kag_client_t *c, const char *name, int loops,
                               kag_transport_t transport, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "animate");
    kag_json_obj_set_str(p, "face", name ? name : "");
    kag_json_obj_set_int(p, "loops", loops);
    kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_stop_anim(kag_client_t *c, kag_transport_t transport,
                                 char *err, size_t err_cap) {
    return kag_client_simple_cmd(c, "stop_anim", transport, err, err_cap);
}

kag_json_t *kag_client_animations(kag_client_t *c, kag_transport_t transport,
                                  char *err, size_t err_cap) {
    return kag_client_simple_cmd(c, "animations", transport, err, err_cap);
}

/* ---------- Clock, Settings, Speak, PTT, Mirror, Vision, Voice ---------- */

kag_json_t *kag_client_clock_get(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/clock", NULL, err, err_cap);
}

kag_json_t *kag_client_clock_set(kag_client_t *c, const char *tz,
                                 int overlay_opt, int night_enabled_opt,
                                 int night_start_opt, int night_end_opt,
                                 int night_brightness_opt,
                                 char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_str(p, "cmd", "clock");
    if (tz) kag_json_obj_set_str(p, "tz", tz);
    if (overlay_opt >= 0) kag_json_obj_set_bool(p, "show", overlay_opt != 0);
    if (night_enabled_opt >= 0) kag_json_obj_set_bool(p, "night_enabled", night_enabled_opt != 0);
    if (night_start_opt >= 0) kag_json_obj_set_int(p, "night_start", night_start_opt);
    if (night_end_opt >= 0) kag_json_obj_set_int(p, "night_end", night_end_opt);
    if (night_brightness_opt >= 0) kag_json_obj_set_int(p, "night_brightness", night_brightness_opt);
    kag_json_t *res = kag_client_send_tcp(c, p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_settings_get(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/settings", NULL, err, err_cap);
}

kag_json_t *kag_client_settings_set(kag_client_t *c, const kag_settings_req_t *req,
                                    char *err, size_t err_cap) {
    kag_json_t *body = kag_json_object();
    if (req) {
        if (req->has_brightness) kag_json_obj_set_int(body, "brightness", req->brightness);
        if (req->has_volume)     kag_json_obj_set_int(body, "volume", req->volume);
        if (req->has_sound)      kag_json_obj_set_bool(body, "sound", req->sound);
        if (req->has_timeout_s)  kag_json_obj_set_int(body, "timeout_s", req->timeout_s);
        if (req->has_sleep)      kag_json_obj_set_bool(body, "sleep", req->sleep_now);
        if (req->has_wake)       kag_json_obj_set_bool(body, "wake", req->wake_now);
        if (req->has_hud)        kag_json_obj_set_bool(body, "hud", req->hud);
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/settings", body, err, err_cap);
    kag_json_free(body);
    return res;
}

kag_json_t *kag_client_speak_wav(kag_client_t *c, const uint8_t *wav, size_t wav_len,
                                 const char *text, const char *face, const char *style,
                                 int ms, bool async_play, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !wav || wav_len == 0) {
        set_cli_err(err, err_cap, "empty WAV payload");
        return NULL;
    }
    if (wav_len > KAG_SPEAK_MAX_BYTES) {
        set_cli_err(err, err_cap, "WAV too large (%zu bytes > 512 KB)", wav_len);
        return NULL;
    }
    kag_buf_t path_buf;
    kag_buf_init(&path_buf);
    if (kag_buf_append(&path_buf, "/api/speak?", 11) != 0) {
        kag_buf_free(&path_buf);
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    bool first = true;
    int qrc = 0;
    char numbuf[32];
    snprintf(numbuf, sizeof(numbuf), "%d", ms);
    qrc |= qs_append_kv_buf(&path_buf, &first, "ms", numbuf);
    char tstyle[16];
    kag_utf8_truncate((style && style[0]) ? style : "bubble", 15, tstyle, sizeof(tstyle));
    qrc |= qs_append_kv_buf(&path_buf, &first, "style", tstyle);
    if (text && text[0]) {
        char t[220]; kag_utf8_truncate(text, 219, t, sizeof(t));
        qrc |= qs_append_kv_buf(&path_buf, &first, "text", t);
    }
    if (face && face[0]) {
        char t[24]; kag_utf8_truncate(face, 23, t, sizeof(t));
        qrc |= qs_append_kv_buf(&path_buf, &first, "face", t);
    }
    if (async_play) qrc |= qs_append_kv_buf(&path_buf, &first, "async", "1");
    qrc |= kag_buf_append(&path_buf, "", 1);
    if (qrc != 0) {
        kag_buf_free(&path_buf);
        set_cli_err(err, err_cap, "failed building speak query string");
        return NULL;
    }

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.host = c->host;
    req.port = c->http_port;
    req.path = (const char *)path_buf.data;
    req.token = c->token[0] ? c->token : NULL;
    req.content_type = "audio/wav";
    req.body = wav;
    req.body_len = wav_len;
    req.timeout_ms = 30000;

    kag_http_resp_t resp;
    int hrc = client_http_request(c, &req, &resp);
    kag_buf_free(&path_buf);
    if (hrc != 0) {
        set_cli_err(err, err_cap, "%s", resp.err);
        kag_http_resp_free(&resp);
        return NULL;
    }
    kag_json_t *obj = kag_json_parse((const char *)resp.body, resp.body_len, NULL);
    if (!obj) {
        obj = kag_json_object();
        kag_json_obj_set_bool(obj, "ok", false);
        kag_json_obj_set_str(obj, "error", resp.body_len ? (const char *)resp.body : "speak failed");
    }
    kag_http_resp_free(&resp);
    return obj;
}

kag_json_t *kag_client_speak_tts(kag_client_t *c, const char *text, const char *face,
                                 const char *style, int ms, bool silent,
                                 char *err, size_t err_cap) {
    if (!silent && text && text[0]) {
        kag_tts_stream_t ts;
        if (kag_tts_stream_open(&ts, text, KAG_VOICE_SAMPLE_RATE, KAG_VOICE_FRAME_SAMPLES, NULL, 0) == 0) {
            kag_buf_t pcm;
            kag_buf_init(&pcm);
            int16_t frame[KAG_VOICE_FRAME_SAMPLES];
            while (pcm.len < KAG_SPEAK_MAX_BYTES - 1024) {
                ssize_t n = kag_tts_stream_read_frame(&ts, frame, KAG_VOICE_FRAME_SAMPLES);
                if (n <= 0) break;
                if (kag_buf_append(&pcm, frame, (size_t)n * 2u) != 0) break;
            }
            kag_tts_stream_close(&ts);
            if (pcm.len > 0) {
                uint8_t *wav = NULL;
                size_t wav_len = 0;
                if (kag_wav_build_pcm16((const int16_t *)pcm.data, pcm.len / 2u,
                                        KAG_VOICE_SAMPLE_RATE, 1, &wav, &wav_len) == 0) {
                    kag_buf_free(&pcm);
                    kag_json_t *res = kag_client_speak_wav(c, wav, wav_len, text, face,
                                                           style, ms, false, err, err_cap);
                    free(wav);
                    return res;
                }
            }
            kag_buf_free(&pcm);
        }
    }
    return kag_client_say(c, text, ms, style, face, true, KAG_TRANSPORT_TCP, err, err_cap);
}

kag_json_t *kag_client_speak_stop(kag_client_t *c, char *err, size_t err_cap) {
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/speak/stop", empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_mic_start(kag_client_t *c, int max_ms, char *err, size_t err_cap) {
    char path[64];
    snprintf(path, sizeof(path), "/api/mic/start?max_ms=%d", max_ms);
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", path, empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

int kag_client_mic_stop(kag_client_t *c, uint8_t **out_wav, size_t *out_len,
                        char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !out_wav || !out_len) return -1;
    *out_wav = NULL;
    *out_len = 0;

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.host = c->host;
    req.port = c->http_port;
    req.path = "/api/mic/stop";
    req.token = c->token[0] ? c->token : NULL;
    req.timeout_ms = 15000;

    kag_http_resp_t resp;
    if (client_http_request(c, &req, &resp) != 0) {
        set_cli_err(err, err_cap, "%s", resp.err);
        kag_http_resp_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        set_cli_err(err, err_cap, "mic_stop HTTP %d", resp.status);
        kag_http_resp_free(&resp);
        return -1;
    }
    *out_wav = resp.body;
    *out_len = resp.body_len;
    resp.body = NULL;
    kag_http_resp_free(&resp);
    return 0;
}

kag_json_t *kag_client_mirror(kag_client_t *c, int enabled_opt,
                              kag_transport_t transport, char *err, size_t err_cap) {
    if (transport == KAG_TRANSPORT_TCP || transport == KAG_TRANSPORT_WS) {
        kag_json_t *p = kag_json_object();
        kag_json_obj_set_str(p, "cmd", "mirror");
        if (enabled_opt >= 0) kag_json_obj_set_bool(p, "enabled", enabled_opt != 0);
        kag_json_t *res = kag_client_send(c, p, transport, err, err_cap);
        kag_json_free(p);
        return res;
    }
    kag_json_t *body = kag_json_object();
    if (enabled_opt >= 0) kag_json_obj_set_bool(body, "enabled", enabled_opt != 0);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/mirror", body, err, err_cap);
    kag_json_free(body);
    return res;
}

kag_json_t *kag_client_vision_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/vision", NULL, err, err_cap);
}

kag_json_t *kag_client_vision(kag_client_t *c, int enabled_opt, int eye_contact_opt,
                              char *err, size_t err_cap) {
    kag_json_t *body = kag_json_object();
    if (enabled_opt >= 0) kag_json_obj_set_bool(body, "enabled", enabled_opt != 0);
    if (eye_contact_opt >= 0) kag_json_obj_set_bool(body, "eye_contact", eye_contact_opt != 0);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/vision", body, err, err_cap);
    kag_json_free(body);
    return res;
}

kag_json_t *kag_client_voice_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/voice", NULL, err, err_cap);
}

/* ---------- Agent Arbitration ---------- */

kag_json_t *kag_client_activity(kag_client_t *c, const char *state, const char *source,
                                int priority, int ttl_ms, const char *detail,
                                char *err, size_t err_cap) {
    kag_json_t *body = kag_json_object();
    kag_json_obj_set_str(body, "cmd", "activity");
    obj_set_trunc(body, "state", state ? state : "idle", 23);
    obj_set_trunc(body, "source", (source && source[0]) ? source : "default", 31);
    kag_json_obj_set_int(body, "priority", priority);
    kag_json_obj_set_int(body, "ttl_ms", ttl_ms);
    if (detail && detail[0]) obj_set_trunc(body, "detail", detail, 219);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/agent", body, err, err_cap);
    kag_json_free(body);
    return res;
}

kag_json_t *kag_client_perform(kag_client_t *c, const char *source, int priority,
                               int ttl_ms, const char *face, const char *anim,
                               bool has_look, double look_x, double look_y,
                               const char *detail, char *err, size_t err_cap) {
    kag_json_t *body = kag_json_object();
    kag_json_obj_set_str(body, "cmd", "perform");
    obj_set_trunc(body, "source", (source && source[0]) ? source : "mcp", 31);
    kag_json_obj_set_int(body, "priority", priority);
    kag_json_obj_set_int(body, "ttl_ms", ttl_ms);
    if (face && face[0]) obj_set_trunc(body, "face", face, 23);
    if (anim && anim[0]) obj_set_trunc(body, "anim", anim, 23);
    if (has_look) {
        kag_json_t *lk = kag_json_array();
        kag_json_arr_push(lk, kag_json_number(look_x));
        kag_json_arr_push(lk, kag_json_number(look_y));
        kag_json_obj_set(body, "look", lk);
    }
    if (detail && detail[0]) obj_set_trunc(body, "detail", detail, 219);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/agent", body, err, err_cap);
    kag_json_free(body);
    return res;
}

kag_json_t *kag_client_personality(kag_client_t *c, const char *profile,
                                   char *err, size_t err_cap) {
    kag_json_t *body = kag_json_object();
    kag_json_obj_set_str(body, "cmd", "personality");
    if (profile && profile[0]) kag_json_obj_set_str(body, "profile", profile);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/agent", body, err, err_cap);
    kag_json_free(body);
    return res;
}

kag_json_t *kag_client_agents(kag_client_t *c, const char *action, const char *source,
                              char *err, size_t err_cap) {
    if (!action || !action[0] || strcmp(action, "status") == 0) {
        return kag_client_http_json(c, "GET", "/api/agent", NULL, err, err_cap);
    }
    kag_json_t *body = kag_json_object();
    kag_json_obj_set_str(body, "cmd", "agents");
    kag_json_obj_set_str(body, "action", action);
    if (source && source[0]) kag_json_obj_set_str(body, "source", source);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/agent", body, err, err_cap);
    kag_json_free(body);
    return res;
}

/* ---------- Prompt, Widget & Display Stream ---------- */

kag_json_t *kag_client_prompt(kag_client_t *c, const char *title, const char *body,
                              const kag_json_t *buttons, const char *prompt_id,
                              int timeout_ms, kag_transport_t transport,
                              char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    obj_set_trunc(p, "title", title ? title : "", 63);
    obj_set_trunc(p, "body", body ? body : "", 219);
    kag_json_obj_set(p, "buttons", kag_normalize_prompt_buttons(buttons));
    kag_json_obj_set_int(p, "timeout_ms", timeout_ms);

    char pid[32] = {0};
    if (prompt_id && prompt_id[0]) {
        kag_utf8_truncate(prompt_id, 31, pid, sizeof(pid));
    }

    kag_json_t *res;
    if (transport == KAG_TRANSPORT_TCP || transport == KAG_TRANSPORT_WS) {
        kag_json_obj_set_str(p, "cmd", "prompt");
        kag_json_obj_set_str(p, "action", "show");
        if (pid[0]) kag_json_obj_set_str(p, "prompt_id", pid);
        res = kag_client_send(c, p, transport, err, err_cap);
    } else {
        if (pid[0]) {
            kag_json_obj_set_str(p, "prompt_id", pid);
            kag_json_obj_set_str(p, "id", pid);
        }
        res = kag_client_http_json(c, "POST", "/api/prompt", p, err, err_cap);
    }
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_prompt_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/prompt", NULL, err, err_cap);
}

kag_json_t *kag_client_prompt_clear(kag_client_t *c, char *err, size_t err_cap) {
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/prompt/clear", empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

static kag_json_t *format_prompt_reply(const kag_json_t *ev, const kag_json_t *posted, const char *pid) {
    const char *btn_id = kag_json_get_str(ev, "button", NULL);
    if (!btn_id || !btn_id[0]) btn_id = kag_json_get_str(ev, "button_id", NULL);
    if (!btn_id || !btn_id[0]) btn_id = kag_json_get_str(ev, "choice", "");

    const char *btn_lbl = kag_json_get_str(ev, "label", NULL);
    if (!btn_lbl) btn_lbl = kag_json_get_str(ev, "button_label", "");

    bool timed_out = kag_json_get_bool(ev, "timed_out", false) ||
                     kag_json_get_bool(ev, "timeout", false);
    const char *ev_pid = kag_json_get_str(ev, "id", NULL);
    if (!ev_pid || !ev_pid[0]) ev_pid = kag_json_get_str(ev, "prompt_id", pid);

    kag_json_t *out = kag_json_object();
    if (timed_out) {
        /* H-12: strict timeout semantics -> ok:false, timeout:true, timed_out:true. */
        kag_json_obj_set_bool(out, "ok", false);
        kag_json_obj_set_bool(out, "timeout", true);
        kag_json_obj_set_bool(out, "timed_out", true);
        kag_json_obj_set_str(out, "prompt_id", ev_pid);
        kag_json_obj_set_str(out, "button", "");
        kag_json_obj_set_str(out, "label", "");
        kag_json_obj_set_str(out, "reason", "timeout");
    } else if (!btn_id[0]) {
        const char *reason = kag_json_get_str(ev, "reason", "closed");
        bool is_to = (strcmp(reason, "timeout") == 0);
        kag_json_obj_set_bool(out, "ok", false);
        kag_json_obj_set_bool(out, "timeout", is_to);
        kag_json_obj_set_bool(out, "timed_out", is_to);
        kag_json_obj_set_str(out, "prompt_id", ev_pid);
        kag_json_obj_set_str(out, "button", "");
        kag_json_obj_set_str(out, "label", btn_lbl);
        kag_json_obj_set_str(out, "reason", reason);
    } else {
        const char *reason = kag_json_get_str(ev, "reason", "tapped");
        kag_json_obj_set_bool(out, "ok", true);
        kag_json_obj_set_bool(out, "timeout", false);
        kag_json_obj_set_bool(out, "timed_out", false);
        kag_json_obj_set_str(out, "prompt_id", ev_pid);
        kag_json_obj_set_str(out, "button", btn_id);
        kag_json_obj_set_str(out, "label", btn_lbl);
        kag_json_obj_set_str(out, "reason", reason);
    }
    if (ev) kag_json_obj_set(out, "event", kag_json_clone(ev));
    if (posted) kag_json_obj_set(out, "prompt", kag_json_clone(posted));
    return out;
}

kag_json_t *kag_client_prompt_wait(kag_client_t *c, const char *title, const char *body,
                                   const kag_json_t *buttons, const char *prompt_id,
                                   int timeout_ms, kag_transport_t transport,
                                   char *err, size_t err_cap) {
    char pid[32];
    if (prompt_id && prompt_id[0]) {
        char trimmed[64];
        copy_trimmed_str(prompt_id, trimmed, sizeof(trimmed));
        kag_utf8_truncate(trimmed, 31, pid, sizeof(pid));
    } else {
        snprintf(pid, sizeof(pid), "p-%06x", (unsigned int)(kag_monotonic_ms() & 0xFFFFFF));
    }

    int wait_ms = (timeout_ms > 0) ? ((timeout_ms < 1000 ? 1000 : timeout_ms) + 3000) : 60000;
    int64_t deadline = kag_monotonic_ms() + wait_ms;

    /* Open event listener BEFORE posting prompt so fast taps are never missed. */
    kag_event_stream_t es;
    if (kag_client_event_stream_open(c, &es, transport, 5000, 500, err, err_cap) != KAG_NET_OK) {
        return NULL;
    }

    kag_json_t *posted = kag_client_prompt(c, title, body, buttons, pid, timeout_ms,
                                           KAG_TRANSPORT_HTTP, err, err_cap);
    if (!posted) {
        kag_client_event_stream_close(&es);
        return NULL;
    }
    if (!kag_json_get_bool(posted, "ok", false)) {
        kag_client_event_stream_close(&es);
        return posted;
    }

    kag_json_t *pobj = kag_json_get(posted, "prompt");
    const char *srv_id = kag_json_is_object(pobj) ? kag_json_get_str(pobj, "id", NULL) : NULL;
    if (!srv_id || !srv_id[0]) srv_id = kag_json_get_str(posted, "id", NULL);
    if (srv_id && srv_id[0]) kag_utf8_truncate(srv_id, 31, pid, sizeof(pid));

    while (true) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) break;
        kag_json_t *ev = NULL;
        int rc = kag_client_event_stream_recv(&es, (int)(rem > 500 ? 500 : rem), &ev);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        const char *ev_name = kag_json_get_str(ev, "event", "");
        const char *ev_id = kag_json_get_str(ev, "id", NULL);
        if (!ev_id || !ev_id[0]) ev_id = kag_json_get_str(ev, "prompt_id", "");
        if (strcmp(ev_name, "prompt_reply") == 0 && ev_id[0] && strcmp(ev_id, pid) == 0) {
            kag_json_t *res = format_prompt_reply(ev, posted, pid);
            kag_json_free(ev);
            kag_json_free(posted);
            kag_client_event_stream_close(&es);
            return res;
        }
        kag_json_free(ev);
    }

    kag_client_event_stream_close(&es);
    /* H-12: timeout returns ok:false, timeout:true, timed_out:true. */
    kag_json_t *to = kag_json_object();
    kag_json_obj_set_bool(to, "ok", false);
    kag_json_obj_set_bool(to, "timeout", true);
    kag_json_obj_set_bool(to, "timed_out", true);
    kag_json_obj_set_str(to, "prompt_id", pid);
    kag_json_obj_set_str(to, "button", "");
    kag_json_obj_set_str(to, "label", "");
    kag_json_obj_set_str(to, "reason", "timeout");
    kag_json_obj_set(to, "prompt", posted);
    return to;
}

kag_json_t *kag_client_widget(kag_client_t *c, const char *kind, const char *title,
                              const char *subtitle, int value, const kag_json_t *items,
                              int ttl_ms, char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    obj_set_trunc(p, "kind", kind ? kind : "progress", 15);
    obj_set_trunc(p, "title", title ? title : "", 47);
    obj_set_trunc(p, "subtitle", subtitle ? subtitle : "", 95);
    kag_json_obj_set_int(p, "value", value);
    kag_json_obj_set_int(p, "ttl_ms", ttl_ms);
    if (items && !kag_json_is_null(items)) {
        kag_json_obj_set(p, "items", kag_normalize_widget_items(items, kind));
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/widget", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_widget_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/widget", NULL, err, err_cap);
}

kag_json_t *kag_client_widget_clear(kag_client_t *c, char *err, size_t err_cap) {
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/widget/clear", empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_display_stream_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/display", NULL, err, err_cap);
}

/* ---------- Glass Mind & Swarm Terrarium (M23) ---------- */

kag_json_t *kag_client_mind_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/mind", NULL, err, err_cap);
}

kag_json_t *kag_client_mind(kag_client_t *c, const char *mode, const char *title,
                            const kag_json_t *nodes, const kag_json_t *edges,
                            const kag_json_t *packets, bool patch,
                            char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_bool(p, "patch", patch);
    if (mode && mode[0]) obj_set_trunc(p, "mode", mode, 15);
    else if (!patch) kag_json_obj_set_str(p, "mode", "mind");
    if (title) obj_set_trunc(p, "title", title, 63);
    if (nodes && !kag_json_is_null(nodes)) kag_json_obj_set(p, "nodes", kag_normalize_mind_nodes(nodes));
    if (edges && !kag_json_is_null(edges)) kag_json_obj_set(p, "edges", kag_normalize_mind_edges(edges));
    if (packets && !kag_json_is_null(packets)) kag_json_obj_set(p, "packets", kag_normalize_mind_packets(packets));
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/mind", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_mind_clear(kag_client_t *c, char *err, size_t err_cap) {
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/mind/clear", empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_wait_mind_tap(kag_client_t *c, int timeout_ms,
                                     const char *node_filter,
                                     const char *const *actions_filter,
                                     size_t n_actions, kag_transport_t transport,
                                     char *err, size_t err_cap) {
    kag_event_stream_t es;
    if (kag_client_event_stream_open(c, &es, transport, 5000, 500, err, err_cap) != KAG_NET_OK) {
        return NULL;
    }
    int64_t deadline = kag_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 30000);
    kag_json_t *found = NULL;

    while (true) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) break;
        kag_json_t *ev = NULL;
        int rc = kag_client_event_stream_recv(&es, (int)(rem > 500 ? 500 : rem), &ev);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        if (strcmp(kag_json_get_str(ev, "event", ""), "mind_tap") != 0) {
            kag_json_free(ev);
            continue;
        }
        if (node_filter && node_filter[0] &&
            strcmp(kag_json_get_str(ev, "node", ""), node_filter) != 0) {
            kag_json_free(ev);
            continue;
        }
        if (actions_filter && n_actions > 0) {
            const char *act = kag_json_get_str(ev, "action", "");
            bool ok = false;
            for (size_t i = 0; i < n_actions; i++) {
                if (actions_filter[i] && strcmp(act, actions_filter[i]) == 0) {
                    ok = true;
                    break;
                }
            }
            if (!ok) { kag_json_free(ev); continue; }
        }
        found = ev;
        break;
    }

    kag_client_event_stream_close(&es);
    return found;
}

/* ---------- Shared Tactile Canvas & Desk Look (M24) ---------- */

kag_json_t *kag_client_canvas_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/canvas", NULL, err, err_cap);
}

kag_json_t *kag_client_canvas(kag_client_t *c, const char *mode, const char *title,
                              int clear_user_opt, int clear_ai_opt,
                              const kag_json_t *ai_strokes, const kag_json_t *callouts,
                              char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    if (mode && mode[0]) obj_set_trunc(p, "mode", mode, 15);
    if (title) obj_set_trunc(p, "title", title, 63);
    if (clear_user_opt >= 0) kag_json_obj_set_bool(p, "clear_user", clear_user_opt != 0);
    if (clear_ai_opt >= 0)   kag_json_obj_set_bool(p, "clear_ai", clear_ai_opt != 0);
    if (ai_strokes && !kag_json_is_null(ai_strokes)) {
        kag_json_obj_set(p, "ai_strokes", kag_normalize_canvas_strokes(ai_strokes));
    }
    if (callouts && !kag_json_is_null(callouts)) {
        kag_json_obj_set(p, "callouts", kag_normalize_canvas_callouts(callouts));
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/canvas", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_canvas_clear(kag_client_t *c, char *err, size_t err_cap) {
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/canvas/clear", empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_canvas_export(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/canvas/export", NULL, err, err_cap);
}

kag_json_t *kag_client_desk_look(kag_client_t *c, const char *title, const char *prompt,
                                 char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    if (title && title[0]) obj_set_trunc(p, "title", title, 63);
    if (prompt && prompt[0]) obj_set_trunc(p, "prompt", prompt, 219);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/desk/look", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_wait_canvas_send(kag_client_t *c, int timeout_ms,
                                        kag_transport_t transport,
                                        char *err, size_t err_cap) {
    kag_event_stream_t es;
    if (kag_client_event_stream_open(c, &es, transport, 5000, 500, err, err_cap) != KAG_NET_OK) {
        return NULL;
    }
    int64_t deadline = kag_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 60000);
    kag_json_t *found = NULL;

    while (true) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) break;
        kag_json_t *ev = NULL;
        int rc = kag_client_event_stream_recv(&es, (int)(rem > 500 ? 500 : rem), &ev);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        if (strcmp(kag_json_get_str(ev, "event", ""), "canvas_send") == 0) {
            found = ev;
            break;
        }
        kag_json_free(ev);
    }

    kag_client_event_stream_close(&es);
    return found;
}

/* ---------- Procedural Synth (M25, R2-M28-L2) ---------- */

kag_json_t *kag_client_synth_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/synth", NULL, err, err_cap);
}

kag_json_t *kag_client_synth(kag_client_t *c, const char *motif, const char *ambient,
                             int duration_ms_opt, const kag_json_t *notes,
                             char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    kag_json_t *p = kag_json_object();
    if (motif) {
        char t[64]; copy_trimmed_str(motif, t, sizeof(t));
        if (t[0]) obj_set_trunc(p, "motif", t, 23);
    }
    if (ambient) {
        char t[64]; copy_trimmed_str(ambient, t, sizeof(t));
        if (t[0]) obj_set_trunc(p, "ambient", t, 23);
    }
    if (duration_ms_opt >= 0) {
        kag_json_obj_set_int(p, "duration_ms", duration_ms_opt);
    }
    if (notes && !kag_json_is_null(notes)) {
        kag_json_t *norm = kag_normalize_synth_notes(notes, err, err_cap);
        if (!norm) {
            kag_json_free(p);
            return NULL;
        }
        kag_json_obj_set(p, "notes", norm);
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/synth", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_synth_stop(kag_client_t *c, char *err, size_t err_cap) {
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/synth/stop", empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

/* ---------- Living Room Sense (M26) ---------- */

kag_json_t *kag_client_sense_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/sense", NULL, err, err_cap);
}

kag_json_t *kag_client_sense(kag_client_t *c, int room_sync_opt, int acoustic_opt,
                             int gestures_opt, int auto_pause_opt,
                             char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    if (room_sync_opt >= 0)  kag_json_obj_set_bool(p, "room_sync", room_sync_opt != 0);
    if (acoustic_opt >= 0)   kag_json_obj_set_bool(p, "acoustic", acoustic_opt != 0);
    if (gestures_opt >= 0)   kag_json_obj_set_bool(p, "gestures", gestures_opt != 0);
    if (auto_pause_opt >= 0) kag_json_obj_set_bool(p, "auto_pause_on_palm", auto_pause_opt != 0);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/sense", p, err, err_cap);
    kag_json_free(p);
    return res;
}

/* ---------- Living Desk World & Physical Scrapbook (M27, M28-H1/L2) ---------- */

kag_json_t *kag_client_world_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/world", NULL, err, err_cap);
}

kag_json_t *kag_client_world(kag_client_t *c, int active_opt,
                             const char *idle_mode, const char *scene,
                             char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    if (active_opt >= 0) kag_json_obj_set_bool(p, "active", active_opt != 0);
    if (idle_mode) {
        char t[32]; copy_trimmed_str(idle_mode, t, sizeof(t));
        if (t[0]) obj_set_trunc(p, "idle_mode", t, 15);
    }
    if (scene) {
        char t[32]; copy_trimmed_str(scene, t, sizeof(t));
        if (t[0]) obj_set_trunc(p, "scene", t, 23);
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/world", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_scrapbook_list(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/scrapbook", NULL, err, err_cap);
}

kag_json_t *kag_client_scrapbook_pin(kag_client_t *c, const char *title, const char *note,
                                     const char *source, const char *mood,
                                     char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    obj_set_trunc(p, "source", (source && source[0]) ? source : "screen", 15);
    if (title && title[0]) obj_set_trunc(p, "title", title, 47);
    if (note && note[0])   obj_set_trunc(p, "note", note, 95);
    if (mood && mood[0])   obj_set_trunc(p, "mood", mood, 23);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/scrapbook/pin", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_scrapbook_show(kag_client_t *c, int index_opt,
                                      const char *card_id, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    kag_json_t *p = kag_json_object();
    if (card_id && card_id[0]) {
        if (!kag_validate_scrapbook_id(card_id, 24)) {
            set_cli_err(err, err_cap, "invalid scrapbook card id: '%s'", card_id);
            kag_json_free(p);
            return NULL;
        }
        kag_json_obj_set_str(p, "id", card_id);
    } else if (index_opt >= 0) {
        kag_json_obj_set_int(p, "index", index_opt);
    } else {
        kag_json_obj_set_int(p, "index", 0);
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/scrapbook/show", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_scrapbook_clear(kag_client_t *c, char *err, size_t err_cap) {
    kag_json_t *empty = kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/scrapbook/clear", empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_scrapbook_delete(kag_client_t *c, const char *card_id,
                                        bool delete_all, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    /* M28-H1: reject specifying both id and delete_all=true! */
    if (delete_all && card_id != NULL) {
        set_cli_err(err, err_cap, "cannot specify both card id and all=true in scrapbook_delete");
        return NULL;
    }
    kag_json_t *p = kag_json_object();
    if (delete_all) {
        kag_json_obj_set_bool(p, "all", true);
    } else {
        if (!card_id || !card_id[0]) {
            set_cli_err(err, err_cap, "scrapbook_delete requires card_id or all=true");
            kag_json_free(p);
            return NULL;
        }
        if (!kag_validate_scrapbook_id(card_id, 24)) {
            set_cli_err(err, err_cap, "invalid scrapbook card id: '%s'", card_id);
            kag_json_free(p);
            return NULL;
        }
        kag_json_obj_set_str(p, "id", card_id);
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/scrapbook/delete", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_scrapbook_delete_from_json(kag_client_t *c, const kag_json_t *args,
                                                  char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!args || !kag_json_is_object(args)) {
        set_cli_err(err, err_cap, "scrapbook_delete expects a JSON object");
        return NULL;
    }
    bool delete_all = false;
    kag_json_t *all_v = kag_json_get(args, "all");
    if (all_v) {
        /* M28-H1: strict boolean check — reject "true", 1, null, etc.! */
        if (!kag_json_is_bool(all_v)) {
            set_cli_err(err, err_cap, "scrapbook_delete 'all' must be a strict boolean");
            return NULL;
        }
        delete_all = kag_json_as_bool(all_v, false);
    }

    const char *card_id = NULL;
    kag_json_t *id_v = kag_json_get(args, "id");
    if (id_v && !kag_json_is_null(id_v)) {
        if (!kag_json_is_string(id_v)) {
            set_cli_err(err, err_cap, "scrapbook_delete 'id' must be a string");
            return NULL;
        }
        card_id = kag_json_as_str(id_v, NULL);
    }

    if (delete_all && card_id != NULL) {
        set_cli_err(err, err_cap, "cannot specify both 'id' and 'all': true");
        return NULL;
    }
    return kag_client_scrapbook_delete(c, delete_all ? NULL : card_id, delete_all, err, err_cap);
}

int kag_client_scrapbook_download(kag_client_t *c, const char *card_id,
                                  uint8_t **out_jpeg, size_t *out_len,
                                  char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!kag_validate_scrapbook_id(card_id, 24)) {
        set_cli_err(err, err_cap, "invalid scrapbook card id: '%s'", card_id ? card_id : "(null)");
        return -1;
    }
    char path[96];
    snprintf(path, sizeof(path), "/api/scrapbook/img?id=%s", card_id);
    return kag_client_http_get_bytes(c, path, out_jpeg, out_len, err, err_cap);
}

/* ---------- Hardware Expansion (M28) ---------- */

kag_json_t *kag_client_hw_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/hw", NULL, err, err_cap);
}

/* P2-11: Shared strict bool & integer/range validation for /api/hw/config.
 * Preserves firmware-side authoritative rejection of reserved GPIOs (M28-H2). */
static int validate_hw_int_field(const kag_json_t *obj, const char *key,
                                 int64_t min_v, int64_t max_v,
                                 char *err, size_t err_cap) {
    const kag_json_t *v = kag_json_get(obj, key);
    if (!v) return 0;
    if (!kag_json_is_int(v)) {
        set_cli_err(err, err_cap, "hw config '%s' must be an integer", key);
        return -1;
    }
    int64_t n = kag_json_as_int(v, 0);
    if (n < min_v || n > max_v) {
        set_cli_err(err, err_cap, "hw config '%s' out of range (%lld..%lld)",
                    key, (long long)min_v, (long long)max_v);
        return -1;
    }
    return 0;
}

static int validate_hw_bool_field(const kag_json_t *obj, const char *key,
                                  char *err, size_t err_cap) {
    const kag_json_t *v = kag_json_get(obj, key);
    if (!v) return 0;
    if (!kag_json_is_bool(v)) {
        set_cli_err(err, err_cap, "hw config '%s' must be a boolean", key);
        return -1;
    }
    return 0;
}

static int validate_hw_config_obj(const kag_json_t *cfg, char *err, size_t err_cap) {
    if (!cfg) return 0;
    if (!kag_json_is_object(cfg)) {
        set_cli_err(err, err_cap, "hw config must be a JSON object");
        return -1;
    }
    static const char *const bool_keys[] = {
        "servo_enabled", "aura_enabled", "env_enabled",
        "track_eyes", "servo_track_eyes", "save_nvs", "persist", NULL
    };
    for (int i = 0; bool_keys[i]; i++) {
        if (validate_hw_bool_field(cfg, bool_keys[i], err, err_cap) != 0) return -1;
    }
    static const char *const gpio_keys[] = {
        "pan_gpio", "servo_pan_gpio", "tilt_gpio", "servo_tilt_gpio",
        "aura_gpio", "i2c_sda", "i2c_sda_gpio", "sda_gpio",
        "i2c_scl", "i2c_scl_gpio", "scl_gpio", NULL
    };
    for (int i = 0; gpio_keys[i]; i++) {
        if (validate_hw_int_field(cfg, gpio_keys[i], -1, 54, err, err_cap) != 0) return -1;
    }
    if (validate_hw_int_field(cfg, "led_count", 0, 256, err, err_cap) != 0 ||
        validate_hw_int_field(cfg, "aura_led_count", 0, 256, err, err_cap) != 0) {
        return -1;
    }

    const kag_json_t *servo = kag_json_get(cfg, "servo");
    if (servo) {
        if (!kag_json_is_object(servo)) {
            set_cli_err(err, err_cap, "hw config 'servo' must be an object");
            return -1;
        }
        if (validate_hw_bool_field(servo, "enabled", err, err_cap) != 0 ||
            validate_hw_bool_field(servo, "track_eyes", err, err_cap) != 0 ||
            validate_hw_int_field(servo, "pan_gpio", -1, 54, err, err_cap) != 0 ||
            validate_hw_int_field(servo, "tilt_gpio", -1, 54, err, err_cap) != 0) {
            return -1;
        }
    }
    const kag_json_t *aura = kag_json_get(cfg, "aura");
    if (aura) {
        if (!kag_json_is_object(aura)) {
            set_cli_err(err, err_cap, "hw config 'aura' must be an object");
            return -1;
        }
        if (validate_hw_bool_field(aura, "enabled", err, err_cap) != 0 ||
            validate_hw_int_field(aura, "gpio", -1, 54, err, err_cap) != 0 ||
            validate_hw_int_field(aura, "led_count", 0, 256, err, err_cap) != 0) {
            return -1;
        }
    }
    const kag_json_t *env = kag_json_get(cfg, "env");
    if (env) {
        if (!kag_json_is_object(env)) {
            set_cli_err(err, err_cap, "hw config 'env' must be an object");
            return -1;
        }
        /* R2-07: Validate all 6 firmware-recognized I2C GPIO aliases. */
        if (validate_hw_bool_field(env, "enabled", err, err_cap) != 0 ||
            validate_hw_int_field(env, "sda_gpio", -1, 54, err, err_cap) != 0 ||
            validate_hw_int_field(env, "i2c_sda", -1, 54, err, err_cap) != 0 ||
            validate_hw_int_field(env, "i2c_sda_gpio", -1, 54, err, err_cap) != 0 ||
            validate_hw_int_field(env, "scl_gpio", -1, 54, err, err_cap) != 0 ||
            validate_hw_int_field(env, "i2c_scl", -1, 54, err, err_cap) != 0 ||
            validate_hw_int_field(env, "i2c_scl_gpio", -1, 54, err, err_cap) != 0) {
            return -1;
        }
    }
    return 0;
}

kag_json_t *kag_client_hw_config(kag_client_t *c, const kag_json_t *cfg,
                                 char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (validate_hw_config_obj(cfg, err, err_cap) != 0) return NULL;
    kag_json_t *body = (cfg && kag_json_is_object(cfg)) ? kag_json_clone(cfg) : kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/hw/config", body, err, err_cap);
    kag_json_free(body);
    return res;
}

kag_json_t *kag_client_hw_servo(kag_client_t *c, bool has_pan, double pan_deg,
                                bool has_tilt, double tilt_deg,
                                const char *gesture, int track_eyes_opt,
                                char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    if (has_pan)  kag_json_obj_set_num(p, "pan_deg", pan_deg);
    if (has_tilt) kag_json_obj_set_num(p, "tilt_deg", tilt_deg);
    if (gesture) {
        char t[32]; copy_trimmed_str(gesture, t, sizeof(t));
        if (t[0]) obj_set_trunc(p, "gesture", t, 23);
    }
    if (track_eyes_opt >= 0) kag_json_obj_set_bool(p, "track_eyes", track_eyes_opt != 0);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/hw/servo", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_hw_aura(kag_client_t *c, const char *mode, const char *color,
                               int brightness_opt, int mood_sync_opt,
                               char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    if (mode) {
        char t[32]; copy_trimmed_str(mode, t, sizeof(t));
        if (t[0]) obj_set_trunc(p, "mode", t, 15);
    }
    if (color) {
        char t[32]; copy_trimmed_str(color, t, sizeof(t));
        if (t[0]) obj_set_trunc(p, "color", t, 15);
    }
    if (brightness_opt >= 0) {
        kag_json_obj_set_int(p, "brightness", clamp_int(brightness_opt, 0, 255));
    }
    if (mood_sync_opt >= 0) {
        kag_json_obj_set_bool(p, "mood_sync", mood_sync_opt != 0);
    }
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/hw/aura", p, err, err_cap);
    kag_json_free(p);
    return res;
}

kag_json_t *kag_client_hw_env(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/hw/env", NULL, err, err_cap);
}

/* ---------- Touch Wait, PTT & Streaming OTA ---------- */

kag_json_t *kag_client_wait_touch_event(kag_client_t *c,
                                        const char *const *events, size_t n_events,
                                        int timeout_ms, char *err, size_t err_cap) {
    static const char *default_events[] = { "touch", "touch_hold", "touch_up" };
    if (!events || n_events == 0) {
        events = default_events;
        n_events = 3;
    }

    kag_event_stream_t es;
    if (kag_client_event_stream_open(c, &es, KAG_TRANSPORT_TCP, 5000, 500, err, err_cap) != KAG_NET_OK) {
        return NULL;
    }
    int64_t deadline = kag_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 15000);
    kag_json_t *found = NULL;

    while (true) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) break;
        kag_json_t *ev = NULL;
        int rc = kag_client_event_stream_recv(&es, (int)(rem > 500 ? 500 : rem), &ev);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        const char *en = kag_json_get_str(ev, "event", "");
        bool match = false;
        for (size_t i = 0; i < n_events; i++) {
            if (events[i] && strcmp(en, events[i]) == 0) { match = true; break; }
        }
        if (match) {
            found = ev;
            break;
        }
        kag_json_free(ev);
    }

    kag_client_event_stream_close(&es);
    return found;
}

kag_json_t *kag_client_listen_ptt(kag_client_t *c, int max_ms, const char *out_path,
                                  int timeout_ms, char *err, size_t err_cap) {
    if (!out_path || !out_path[0]) out_path = "/tmp/face-ptt.wav";
    kag_event_stream_t es;
    if (kag_client_event_stream_open(c, &es, KAG_TRANSPORT_TCP, 5000, 500, err, err_cap) != KAG_NET_OK) {
        return NULL;
    }
    int64_t hold_deadline = kag_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 30000);
    kag_json_t *trigger = NULL;

    while (true) {
        int64_t rem = hold_deadline - kag_monotonic_ms();
        if (rem <= 0) break;
        kag_json_t *ev = NULL;
        int rc = kag_client_event_stream_recv(&es, (int)(rem > 500 ? 500 : rem), &ev);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        if (strcmp(kag_json_get_str(ev, "event", ""), "touch_hold") == 0) {
            trigger = ev;
            break;
        }
        kag_json_free(ev);
    }

    if (!trigger) {
        kag_client_event_stream_close(&es);
        kag_json_t *res = kag_json_object();
        kag_json_obj_set_bool(res, "ok", false);
        kag_json_obj_set_bool(res, "timeout", true);
        return res;
    }

    kag_json_t *start_res = kag_client_mic_start(c, max_ms, err, err_cap);
    if (!start_res || !kag_json_get_bool(start_res, "ok", false)) {
        kag_client_event_stream_close(&es);
        kag_json_t *res = kag_json_object();
        kag_json_obj_set_bool(res, "ok", false);
        kag_json_obj_set_str(res, "error",
                             start_res ? kag_json_get_str(start_res, "error", "mic_start failed")
                                       : "mic_start failed");
        kag_json_obj_set(res, "trigger", trigger);
        if (start_res) kag_json_obj_set(res, "mic_start", start_res);
        return res;
    }
    kag_json_free(start_res);

    int up_wait = max_ms + 2000;
    if (up_wait < 2000) up_wait = 2000;
    int64_t up_deadline = kag_monotonic_ms() + up_wait;
    kag_json_t *release = NULL;

    while (true) {
        int64_t rem = up_deadline - kag_monotonic_ms();
        if (rem <= 0) break;
        kag_json_t *ev = NULL;
        int rc = kag_client_event_stream_recv(&es, (int)(rem > 500 ? 500 : rem), &ev);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        if (strcmp(kag_json_get_str(ev, "event", ""), "touch_up") == 0) {
            release = ev;
            break;
        }
        kag_json_free(ev);
    }
    kag_client_event_stream_close(&es);

    uint8_t *wav = NULL;
    size_t wav_len = 0;
    if (kag_client_mic_stop(c, &wav, &wav_len, err, err_cap) != 0) {
        kag_json_free(trigger);
        kag_json_free(release);
        return NULL;
    }
    if (kag_write_file_atomic(out_path, wav, wav_len, true, err, err_cap) != 0) {
        free(wav);
        kag_json_free(trigger);
        kag_json_free(release);
        return NULL;
    }
    free(wav);

    kag_json_t *out = kag_json_object();
    kag_json_obj_set_bool(out, "ok", true);
    kag_json_obj_set(out, "trigger", trigger);
    kag_json_obj_set(out, "release", release ? release : kag_json_null());
    kag_json_obj_set_str(out, "path", out_path);
    kag_json_obj_set_int(out, "bytes", (int64_t)wav_len);
    return out;
}

kag_json_t *kag_client_upload_ota(kag_client_t *c, const char *bin_path,
                                  bool rollback_test, int wait_ms,
                                  char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !bin_path || !bin_path[0]) {
        set_cli_err(err, err_cap, "OTA binary path required");
        return NULL;
    }

    int fd = open(bin_path, O_RDONLY);
    if (fd < 0) {
        set_cli_err(err, err_cap, "cannot open OTA binary %s: %s", bin_path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        set_cli_err(err, err_cap, "invalid OTA binary %s", bin_path);
        return NULL;
    }
    size_t bin_len = (size_t)st.st_size;

    /* F-03 / R2-03: Capture pre-upload partition AND uptime_s when wait_ms > 0
     * so post-reboot partition transition (or rollback) and actual reboot can
     * be distinguished from delayed pre-reboot firmware. */
    char before_part[64] = {0};
    bool has_before_uptime = false;
    int64_t before_uptime_s = 0;
    if (wait_ms > 0) {
        char pre_err[128] = {0};
        kag_json_t *pre_ota = kag_client_simple_cmd(c, "ota", KAG_TRANSPORT_TCP,
                                                    pre_err, sizeof(pre_err));
        if (pre_ota) {
            const char *rp = kag_json_get_str(pre_ota, "running", NULL);
            if (!rp || !rp[0]) rp = kag_json_get_str(pre_ota, "partition", NULL);
            if (rp && rp[0]) snprintf(before_part, sizeof(before_part), "%s", rp);
            kag_json_free(pre_ota);
        }
        kag_json_t *pre_info = kag_client_http_info(c, pre_err, sizeof(pre_err));
        if (pre_info) {
            if (!before_part[0]) {
                const char *rp = kag_json_get_str(pre_info, "partition", NULL);
                if (rp && rp[0]) snprintf(before_part, sizeof(before_part), "%s", rp);
            }
            const kag_json_t *up_v = kag_json_get(pre_info, "uptime_s");
            if (up_v && kag_json_is_number(up_v)) {
                has_before_uptime = true;
                before_uptime_s = kag_json_as_int(up_v, 0);
            }
            kag_json_free(pre_info);
        }
    }

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.host = c->host;
    req.port = c->http_port;
    req.path = rollback_test ? "/api/ota?rollback_test=1" : "/api/ota";
    req.token = c->token[0] ? c->token : NULL;
    req.content_type = "application/octet-stream";
    req.use_body_fd = true;
    req.body_fd = fd;
    req.body_fd_len = bin_len;
    req.timeout_ms = 120000;

    /* Hold http_lock atomically across keep-alive eviction and the one-shot OTA
     * upload so no concurrent caller can reopen a persistent socket during
     * flashing, then release before post-reboot polling. */
    if (c->http_lock_init) pthread_mutex_lock(&c->http_lock);
    client_http_close_conn_locked(c);
    int64_t t0 = kag_monotonic_ms();
    kag_http_resp_t resp;
    int rc = kag_http_request(&req, &resp);
    if (c->http_lock_init) pthread_mutex_unlock(&c->http_lock);
    close(fd);
    if (rc != 0) {
        set_cli_err(err, err_cap, "OTA upload failed: %s", resp.err);
        kag_http_resp_free(&resp);
        return NULL;
    }
    double elapsed_s = (double)(kag_monotonic_ms() - t0) / 1000.0;
    if (elapsed_s < 0.001) elapsed_s = 0.001;

    /* F-01: Capture HTTP status BEFORE freeing resp; require HTTP 2xx AND explicit ok:true. */
    int http_status = resp.status;
    kag_json_t *upload_reply = kag_json_parse((const char *)resp.body, resp.body_len, NULL);
    kag_http_resp_free(&resp);

    bool upload_ok = (http_status >= 200 && http_status < 300) &&
                     upload_reply && kag_json_is_object(upload_reply) &&
                     kag_json_get_bool(upload_reply, "ok", false);
    if (!upload_ok) {
        const char *srv_err = (upload_reply && kag_json_is_object(upload_reply))
                                  ? kag_json_get_str(upload_reply, "error", NULL)
                                  : NULL;
        if (srv_err && srv_err[0]) {
            set_cli_err(err, err_cap, "OTA upload rejected (HTTP %d): %s", http_status, srv_err);
        } else {
            set_cli_err(err, err_cap, "OTA upload failed (HTTP %d, ok!=true)", http_status);
        }
        kag_json_free(upload_reply);
        return NULL;
    }

    /* R2-02: Copy target_part to local buffer BEFORE transferring upload_reply
     * ownership into result, and check result allocation + every obj_set(). */
    char target_part[64] = {0};
    {
        const char *tp = kag_json_get_str(upload_reply, "partition", NULL);
        if (tp && tp[0]) snprintf(target_part, sizeof(target_part), "%s", tp);
    }

    kag_json_t *result = kag_json_object();
    if (!result) {
        kag_json_free(upload_reply);
        set_cli_err(err, err_cap, "out of memory");
        return NULL;
    }
    double kbps = ((double)bin_len / 1024.0) / elapsed_s;
    /* Note: kag_json_obj_set() takes ownership of upload_reply (and frees it on failure). */
    if (kag_json_obj_set(result, "upload", upload_reply) != 0 ||
        kag_json_obj_set_bool(result, "ok", true) != 0 ||
        kag_json_obj_set_int(result, "http_status", http_status) != 0 ||
        kag_json_obj_set_int(result, "bytes", (int64_t)bin_len) != 0 ||
        kag_json_obj_set_num(result, "upload_seconds", floor(elapsed_s * 100.0 + 0.5) / 100.0) != 0 ||
        kag_json_obj_set_num(result, "kbps", floor(kbps * 10.0 + 0.5) / 10.0) != 0 ||
        (before_part[0] && kag_json_obj_set_str(result, "before_partition", before_part) != 0)) {
        kag_json_free(result);
        set_cli_err(err, err_cap, "out of memory building OTA result");
        return NULL;
    }

    if (wait_ms <= 0) return result;

    /* R2-01: Must have at least one partition reference (before or target) to verify transition. */
    if (!before_part[0] && !target_part[0]) {
        kag_json_free(result);
        set_cli_err(err, err_cap,
                    "OTA verification failed: neither pre-upload nor target partition is known");
        return NULL;
    }

    struct timespec sleep_init = { 2, 500000000L };
    nanosleep(&sleep_init, NULL);
    int64_t deadline = kag_monotonic_ms() + wait_ms;
    char last_err[256] = "no reply";

    while (kag_monotonic_ms() < deadline) {
        kag_json_t *info = kag_client_http_info(c, last_err, sizeof(last_err));
        if (info) {
            /* R2-01: Require explicit JSON boolean boot_healthy == true. */
            const kag_json_t *bh_v = kag_json_get(info, "boot_healthy");
            if (!bh_v || !kag_json_is_bool(bh_v) || !kag_json_as_bool(bh_v, false)) {
                snprintf(last_err, sizeof(last_err), "%s",
                         !bh_v ? "boot_healthy missing" : "boot_healthy is not true");
                kag_json_free(info);
                struct timespec step = { 0, 500000000L };
                nanosleep(&step, NULL);
                continue;
            }
            const kag_json_t *up_v = kag_json_get(info, "uptime_s");
            bool has_after_uptime = (up_v != NULL && kag_json_is_number(up_v));
            int64_t after_uptime_s = has_after_uptime ? kag_json_as_int(up_v, 0) : 0;

            kag_json_t *ota = kag_client_simple_cmd(c, "ota", KAG_TRANSPORT_TCP, last_err, sizeof(last_err));
            if (ota) {
                if (!kag_json_get_bool(ota, "ok", false)) {
                    snprintf(last_err, sizeof(last_err), "after_ota ok!=true");
                    kag_json_free(ota);
                    kag_json_free(info);
                    struct timespec step = { 0, 500000000L };
                    nanosleep(&step, NULL);
                    continue;
                }
                /* R2-01 & R2-02: Copy after_part to local buffer and require non-empty evidence. */
                char after_part[64] = {0};
                {
                    const char *ap = kag_json_get_str(ota, "running", NULL);
                    if (!ap || !ap[0]) ap = kag_json_get_str(info, "partition", NULL);
                    if (ap && ap[0]) snprintf(after_part, sizeof(after_part), "%s", ap);
                }
                if (!after_part[0]) {
                    snprintf(last_err, sizeof(last_err), "post-OTA running partition missing");
                    kag_json_free(ota);
                    kag_json_free(info);
                    struct timespec step = { 0, 500000000L };
                    nanosleep(&step, NULL);
                    continue;
                }

                /* R2-03 & R3-01: Distinguish pre-reboot old firmware from actual reboot.
                 * - In rollback_test mode (where partition returns to before_part), require
                 *   positive reboot evidence: both pre & post uptime_s with after < before.
                 * - In normal mode, if uptime_s has not reset on before_part, keep polling. */
                if (rollback_test) {
                    if (!has_before_uptime || !has_after_uptime || after_uptime_s >= before_uptime_s) {
                        snprintf(last_err, sizeof(last_err),
                                 "rollback test waiting for reboot evidence (has_pre=%d has_post=%d pre=%lld post=%lld)",
                                 (int)has_before_uptime, (int)has_after_uptime,
                                 (long long)before_uptime_s, (long long)after_uptime_s);
                        kag_json_free(ota);
                        kag_json_free(info);
                        struct timespec step = { 0, 500000000L };
                        nanosleep(&step, NULL);
                        continue;
                    }
                } else if (has_before_uptime && has_after_uptime &&
                           before_part[0] && strcmp(after_part, before_part) == 0 &&
                           after_uptime_s >= before_uptime_s) {
                    snprintf(last_err, sizeof(last_err),
                             "waiting for reboot (uptime_s=%lld >= pre=%lld on %s)",
                             (long long)after_uptime_s, (long long)before_uptime_s, before_part);
                    kag_json_free(ota);
                    kag_json_free(info);
                    struct timespec step = { 0, 500000000L };
                    nanosleep(&step, NULL);
                    continue;
                }

                /* F-03 / R2-02: Perform ALL verification checks on local strings
                 * BEFORE inserting info/ota into result. */
                if (!rollback_test) {
                    if (target_part[0] && strcmp(after_part, target_part) != 0) {
                        set_cli_err(err, err_cap,
                                    "OTA booted '%s' instead of expected target '%s' (possible rollback)",
                                    after_part, target_part);
                        kag_json_free(ota);
                        kag_json_free(info);
                        kag_json_free(result);
                        return NULL;
                    }
                    if (before_part[0] && strcmp(before_part, after_part) == 0) {
                        set_cli_err(err, err_cap,
                                    "OTA did not switch partition (stayed on '%s' — possible rollback)",
                                    before_part);
                        kag_json_free(ota);
                        kag_json_free(info);
                        kag_json_free(result);
                        return NULL;
                    }
                } else {
                    if (target_part[0] && strcmp(after_part, target_part) == 0) {
                        set_cli_err(err, err_cap,
                                    "OTA rollback test stayed on target '%s' instead of rolling back",
                                    target_part);
                        kag_json_free(ota);
                        kag_json_free(info);
                        kag_json_free(result);
                        return NULL;
                    }
                    if (before_part[0] && strcmp(before_part, after_part) != 0) {
                        set_cli_err(err, err_cap,
                                    "OTA rollback test did not roll back (before='%s', after='%s')",
                                    before_part, after_part);
                        kag_json_free(ota);
                        kag_json_free(info);
                        kag_json_free(result);
                        return NULL;
                    }
                }

                bool part_changed = before_part[0]
                                        ? (strcmp(before_part, after_part) != 0)
                                        : (target_part[0] && strcmp(after_part, target_part) == 0);
                if (kag_json_obj_set(result, "after_info", info) != 0) {
                    /* info freed by kag_json_obj_set on failure; ota still owned locally. */
                    kag_json_free(ota);
                    kag_json_free(result);
                    set_cli_err(err, err_cap, "out of memory building OTA result");
                    return NULL;
                }
                if (kag_json_obj_set(result, "after_ota", ota) != 0 ||
                    kag_json_obj_set_str(result, "after_partition", after_part) != 0 ||
                    kag_json_obj_set_bool(result, "partition_changed", part_changed) != 0 ||
                    kag_json_obj_set_bool(result, "boot_healthy", true) != 0 ||
                    kag_json_obj_set_bool(result, "verified", true) != 0) {
                    kag_json_free(result);
                    set_cli_err(err, err_cap, "out of memory building OTA result");
                    return NULL;
                }
                return result;
            }
            kag_json_free(info);
        }
        struct timespec step = { 1, 500000000L };
        nanosleep(&step, NULL);
    }

    kag_json_free(result);
    set_cli_err(err, err_cap, "Board did not come back healthy within %d ms after OTA (%s)", wait_ms, last_err);
    return NULL;
}

/* ---------- RuView Wi-Fi CSI & C6 Coprocessor OTA (M29) ---------- */

kag_json_t *kag_client_ruview_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/ruview", NULL, err, err_cap);
}

kag_json_t *kag_client_ruview_set(kag_client_t *c, const kag_json_t *body,
                                  char *err, size_t err_cap) {
    kag_json_t *empty = body ? NULL : kag_json_object();
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/ruview",
                                           body ? body : empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_ruview_clear(kag_client_t *c, bool stop_sensing,
                                    char *err, size_t err_cap) {
    kag_json_t *p = kag_json_object();
    kag_json_obj_set_bool(p, "stop_sensing", stop_sensing);
    kag_json_t *res = kag_client_http_json(c, "POST", "/api/ruview/clear", p, err, err_cap);
    kag_json_free(p);
    return res;
}

/* ---------- Kagamian OS App Launcher ---------- */

kag_json_t *kag_client_launcher_status(kag_client_t *cli, char *err, size_t err_cap) {
    return kag_client_http_json(cli, "GET", "/api/launcher", NULL, err, err_cap);
}

kag_json_t *kag_client_launcher_set(kag_client_t *cli, const kag_json_t *body,
                                    char *err, size_t err_cap) {
    kag_json_t *empty = body ? NULL : kag_json_object();
    kag_json_t *res = kag_client_http_json(cli, "POST", "/api/launcher",
                                           body ? body : empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_launcher_app(kag_client_t *cli, const kag_json_t *body,
                                    char *err, size_t err_cap) {
    kag_json_t *empty = body ? NULL : kag_json_object();
    kag_json_t *res = kag_client_http_json(cli, "POST", "/api/launcher/apps",
                                           body ? body : empty, err, err_cap);
    kag_json_free(empty);
    return res;
}

kag_json_t *kag_client_c6_ota_status(kag_client_t *c, char *err, size_t err_cap) {
    return kag_client_http_json(c, "GET", "/api/ota/c6", NULL, err, err_cap);
}

kag_json_t *kag_client_c6_ota_upload(kag_client_t *c, const char *bin_path,
                                     int wait_ms, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!c || !bin_path || !bin_path[0]) {
        set_cli_err(err, err_cap, "c6_ota_upload requires a firmware .bin path");
        return NULL;
    }
    int fd = open(bin_path, O_RDONLY);
    if (fd < 0) {
        set_cli_err(err, err_cap, "open %s failed: %s", bin_path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 65536 || st.st_size > 1966080) {
        long long sz = (long long)st.st_size;
        close(fd);
        set_cli_err(err, err_cap, "invalid ESP32-C6 firmware size (%lld bytes)", sz);
        return NULL;
    }
    uint8_t magic = 0;
    if (read(fd, &magic, 1) != 1 || magic != 0xE9u || lseek(fd, 0, SEEK_SET) != 0) {
        close(fd);
        set_cli_err(err, err_cap, "invalid ESP32-C6 firmware magic (expected 0xE9, got 0x%02x)", magic);
        return NULL;
    }
    const size_t fw_len = (size_t)st.st_size;

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.host = c->host;
    req.port = c->http_port;
    req.path = "/api/ota/c6";
    req.token = c->token[0] ? c->token : NULL;
    req.content_type = "application/octet-stream";
    req.use_body_fd = true;
    req.body_fd = fd;
    req.body_fd_len = fw_len;
    req.timeout_ms = 180000;

    if (c->http_lock_init) pthread_mutex_lock(&c->http_lock);
    client_http_close_conn_locked(c);
    int64_t t0 = kag_monotonic_ms();
    kag_http_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    int rc = kag_http_request(&req, &resp);
    if (c->http_lock_init) pthread_mutex_unlock(&c->http_lock);
    close(fd);
    double elapsed_s = (double)(kag_monotonic_ms() - t0) / 1000.0;
    if (elapsed_s < 0.001) elapsed_s = 0.001;

    /* Fix C: accept HTTP 200 OR post-upload socket reset/EOF (in case factory C6
     * v2.3.0 reboots immediately inside esp_hosted_slave_ota_end()). */
    bool upload_ok = false;
    bool soft_eof = false;
    int http_status = resp.status;
    if (rc == 0 && http_status >= 200 && http_status < 300) {
        upload_ok = true;
    } else if (rc == 0 && http_status >= 400) {
        set_cli_err(err, err_cap, "C6 OTA HTTP %d: %.*s",
                    http_status, (int)(resp.body_len < 200 ? resp.body_len : 200),
                    resp.body ? (const char *)resp.body : "");
        kag_http_resp_free(&resp);
        return NULL;
    } else if (rc != 0 && elapsed_s >= 5.0) {
        upload_ok = true;
        soft_eof = true;
    }
    char last_resp_err[256];
    snprintf(last_resp_err, sizeof(last_resp_err), "%s", resp.err);
    kag_http_resp_free(&resp);

    if (!upload_ok) {
        set_cli_err(err, err_cap, "C6 OTA upload failed: %s",
                    last_resp_err[0] ? last_resp_err : "network error");
        return NULL;
    }

    if (wait_ms <= 0) wait_ms = 50000;
    struct timespec sleep_init = { 3, 0 };
    nanosleep(&sleep_init, NULL);
    int64_t deadline = kag_monotonic_ms() + wait_ms;
    char last_err[256] = "waiting for reboot";
    while (kag_monotonic_ms() < deadline) {
        kag_json_t *cst = kag_client_c6_ota_status(c, last_err, sizeof(last_err));
        if (cst) {
            const char *fv = kag_json_get_str(cst, "c6_fw_version", "");
            bool ready = kag_json_get_bool(cst, "c6_csi_ready", false);
            if (ready && fv && strcmp(fv, "2.11.0") == 0) {
                kag_json_t *out = kag_json_object();
                kag_json_obj_set_bool(out, "ok", true);
                kag_json_obj_set_bool(out, "verified", true);
                kag_json_obj_set_bool(out, "soft_eof", soft_eof);
                kag_json_obj_set_int(out, "http_status", http_status);
                kag_json_obj_set_int(out, "bytes", (int64_t)fw_len);
                kag_json_obj_set_num(out, "upload_seconds", elapsed_s);
                kag_json_obj_set(out, "after_c6", cst);
                return out;
            }
            snprintf(last_err, sizeof(last_err), "c6_fw_version=%s c6_csi_ready=%d",
                     fv ? fv : "", (int)ready);
            kag_json_free(cst);
        }
        struct timespec step = { 1, 0 };
        nanosleep(&step, NULL);
    }

    set_cli_err(err, err_cap, "C6 OTA did not verify 2.11.0 + c6_csi_ready within %d ms (%s)",
                wait_ms, last_err);
    return NULL;
}
