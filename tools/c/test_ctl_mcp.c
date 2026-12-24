/*
 * test_ctl_mcp.c — Thorough mock HTTP/WS/TCP + piped binary integration test
 * suite for tools/c/face_ctl.c (face-ctl) and tools/c/face_mcp.c (face-mcp).
 *
 * Designed to pass with 0 warnings under:
 *   cc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -Wshadow
 * AND 0 errors/leaks under ASan/UBSan/LSan.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_dsp.h"
#include "kag_fs.h"
#include "kag_json.h"
#include "kag_media.h"
#include "kag_net.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, fmt, ...) do {                                              \
    if (cond) {                                                                 \
        g_passed++;                                                             \
    } else {                                                                    \
        g_failed++;                                                             \
        fprintf(stderr, "FAIL [%s:%d] " fmt "\n", __FILE__, __LINE__,           \
                ##__VA_ARGS__);                                                 \
    }                                                                           \
} while (0)

#define CHECK_EQ_INT(a, b, msg) do {                                            \
    long long _va = (long long)(a), _vb = (long long)(b);                       \
    CHECK(_va == _vb, "%s (got %lld, expected %lld)", msg, _va, _vb);           \
} while (0)

#define CHECK_STREQ(a, b, msg) do {                                             \
    const char *_sa = (a), *_sb = (b);                                          \
    CHECK(_sa && _sb && strcmp(_sa, _sb) == 0,                                  \
          "%s (got '%s', expected '%s')", msg, _sa ? _sa : "(null)",             \
          _sb ? _sb : "(null)");                                                \
} while (0)

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* ============================================================================
 * In-Process Loopback Mock HTTP + TCP Server
 * ============================================================================ */

#define MAX_REC_REQS 256

typedef struct {
    char   method[16];
    char   path[256];
    char   auth[256];
    char   content_type[128];
    char  *body;
    size_t body_len;
} rec_http_t;

typedef struct {
    char *line;
} rec_tcp_t;

typedef struct {
    int             http_listen_fd;
    int             tcp_listen_fd;
    uint16_t        http_port;
    uint16_t        tcp_port;
    volatile int    stop;
    pthread_t       http_thread;
    pthread_t       tcp_thread;
    pthread_mutex_t lock;

    rec_http_t      http_reqs[MAX_REC_REQS];
    size_t          http_count;
    rec_tcp_t       tcp_reqs[MAX_REC_REQS];
    size_t          tcp_count;

    int             ota_flash_count;
    int             scrapbook_delete_count;
    int             synth_post_count;
    int             send_tcp_event_on_connect;
} mock_server_t;

static int make_listen_sock(uint16_t *port_out) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(fd, 32) != 0) {
        close(fd);
        return -1;
    }
    socklen_t slen = sizeof(sin);
    if (getsockname(fd, (struct sockaddr *)&sin, &slen) != 0) {
        close(fd);
        return -1;
    }
    *port_out = ntohs(sin.sin_port);
    return fd;
}

static void mock_reset_records(mock_server_t *m) {
    pthread_mutex_lock(&m->lock);
    for (size_t i = 0; i < m->http_count; i++) {
        free(m->http_reqs[i].body);
        m->http_reqs[i].body = NULL;
    }
    m->http_count = 0;
    for (size_t i = 0; i < m->tcp_count; i++) {
        free(m->tcp_reqs[i].line);
        m->tcp_reqs[i].line = NULL;
    }
    m->tcp_count = 0;
    m->ota_flash_count = 0;
    m->scrapbook_delete_count = 0;
    m->synth_post_count = 0;
    pthread_mutex_unlock(&m->lock);
}

static bool mock_last_http(mock_server_t *m, char *method_out, size_t mcap,
                           char *path_out, size_t pcap,
                           char *auth_out, size_t acap,
                           char **body_out) {
    pthread_mutex_lock(&m->lock);
    if (m->http_count == 0) {
        pthread_mutex_unlock(&m->lock);
        return false;
    }
    const rec_http_t *r = &m->http_reqs[m->http_count - 1];
    if (method_out) snprintf(method_out, mcap, "%s", r->method);
    if (path_out)   snprintf(path_out, pcap, "%s", r->path);
    if (auth_out)   snprintf(auth_out, acap, "%s", r->auth);
    if (body_out) {
        *body_out = (char *)malloc(r->body_len + 1);
        if (*body_out) {
            if (r->body_len > 0 && r->body) memcpy(*body_out, r->body, r->body_len);
            (*body_out)[r->body_len] = '\0';
        }
    }
    pthread_mutex_unlock(&m->lock);
    return true;
}

static char *mock_last_tcp(mock_server_t *m) {
    pthread_mutex_lock(&m->lock);
    char *out = NULL;
    if (m->tcp_count > 0 && m->tcp_reqs[m->tcp_count - 1].line) {
        out = strdup(m->tcp_reqs[m->tcp_count - 1].line);
    }
    pthread_mutex_unlock(&m->lock);
    return out;
}

static char *build_tcp_reply_for_cmd(const char *line) {
    kag_json_t *req = kag_json_parse_str(line, NULL);
    kag_json_t *rep = kag_json_object();
    kag_json_obj_set_bool(rep, "ok", true);

    if (req && kag_json_is_object(req)) {
        kag_json_t *id_v = kag_json_get(req, "id");
        if (id_v) kag_json_obj_set(rep, "id", kag_json_clone(id_v));
        const char *cmd = kag_json_get_str(req, "cmd", "unknown");
        kag_json_obj_set_str(rep, "cmd", cmd);

        if (strcmp(cmd, "stats") == 0) {
            kag_json_obj_set_str(rep, "mood", "happy");
            kag_json_obj_set_int(rep, "fps", 60);
            kag_json_obj_set_bool(rep, "sound", false);
        } else if (strcmp(cmd, "ota") == 0) {
            kag_json_obj_set_str(rep, "partition", "ota_0");
            kag_json_obj_set_str(rep, "state", "valid");
        } else if (strcmp(cmd, "auth") == 0) {
            kag_json_obj_set_bool(rep, "auth_enabled", true);
        } else if (strcmp(cmd, "mic") == 0) {
            uint8_t pcm[640];
            memset(pcm, 0, sizeof(pcm));
            pcm[0] = 0x10; pcm[1] = 0x01;
            char *b64 = kag_b64_encode(pcm, sizeof(pcm), NULL);
            kag_json_obj_set_int(rep, "rate", 44100);
            kag_json_obj_set_int(rep, "channels", 1);
            kag_json_obj_set_str(rep, "data", b64 ? b64 : "");
            free(b64);
        } else if (strcmp(cmd, "animations") == 0) {
            kag_json_t *arr = kag_json_array();
            kag_json_arr_push(arr, kag_json_string("celebrate"));
            kag_json_arr_push(arr, kag_json_string("nod"));
            kag_json_obj_set(rep, "animations", arr);
        } else if (strcmp(cmd, "express") == 0) {
            kag_json_obj_set_str(rep, "face", kag_json_get_str(req, "face", "neutral"));
        } else if (strcmp(cmd, "say") == 0) {
            kag_json_obj_set_str(rep, "text", kag_json_get_str(req, "text", ""));
        } else if (strcmp(cmd, "eth") == 0) {
            kag_json_obj_set_bool(rep, "connected", false);
        }
    }
    kag_json_free(req);

    char *s = kag_json_stringify(rep);
    kag_json_free(rep);
    return s;
}

static void send_http_resp(int fd, int status, const char *ctype,
                           const uint8_t *body, size_t len) {
    char hdr[512];
    const char *st_text = (status == 200) ? "OK" : ((status == 400) ? "Bad Request" : "Error");
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     status, st_text, ctype, len);
    if (n > 0) (void)kag_tcp_send_all(fd, hdr, (size_t)n);
    if (len > 0 && body) (void)kag_tcp_send_all(fd, body, len);
}

static void handle_mock_http_conn(mock_server_t *m, int cfd) {
    (void)kag_tcp_set_timeout(cfd, 3000);
    kag_buf_t rx;
    kag_buf_init(&rx);

    /* Read until \r\n\r\n */
    size_t hdr_end = 0;
    while (rx.len < 65536) {
        uint8_t tmp[4096];
        ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
        if (r <= 0) break;
        if (kag_buf_append(&rx, tmp, (size_t)r) != 0) break;
        for (size_t i = 0; i + 3 < rx.len; i++) {
            if (rx.data[i] == '\r' && rx.data[i + 1] == '\n' &&
                rx.data[i + 2] == '\r' && rx.data[i + 3] == '\n') {
                hdr_end = i + 4;
                break;
            }
        }
        if (hdr_end > 0) break;
    }
    if (hdr_end == 0) {
        kag_buf_free(&rx);
        return;
    }

    char *hdrs = (char *)malloc(hdr_end + 1);
    if (!hdrs) { kag_buf_free(&rx); return; }
    memcpy(hdrs, rx.data, hdr_end);
    hdrs[hdr_end] = '\0';

    char method[16] = {0}, path[256] = {0}, auth[256] = {0}, ctype[128] = {0};
    size_t content_len = 0;
    (void)sscanf(hdrs, "%15s %255s", method, path);

    char *p = strstr(hdrs, "\r\n");
    while (p) {
        p += 2;
        if (p[0] == '\r' && p[1] == '\n') break;
        char *eol = strstr(p, "\r\n");
        if (!eol) break;
        size_t llen = (size_t)(eol - p);
        if (llen > 14 && strncasecmp(p, "Authorization:", 14) == 0) {
            const char *v = p + 14;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            size_t vl = (size_t)(eol - v);
            if (vl >= sizeof(auth)) vl = sizeof(auth) - 1;
            memcpy(auth, v, vl);
            auth[vl] = '\0';
        } else if (llen > 13 && strncasecmp(p, "Content-Type:", 13) == 0) {
            const char *v = p + 13;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            size_t vl = (size_t)(eol - v);
            if (vl >= sizeof(ctype)) vl = sizeof(ctype) - 1;
            memcpy(ctype, v, vl);
            ctype[vl] = '\0';
        } else if (llen > 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
            content_len = (size_t)strtoull(p + 15, NULL, 10);
        }
        p = eol;
    }
    free(hdrs);

    kag_buf_consume(&rx, hdr_end);
    while (rx.len < content_len && rx.len < 4u * 1024u * 1024u) {
        uint8_t tmp[4096];
        size_t want = content_len - rx.len;
        if (want > sizeof(tmp)) want = sizeof(tmp);
        ssize_t r = recv(cfd, tmp, want, 0);
        if (r <= 0) break;
        if (kag_buf_append(&rx, tmp, (size_t)r) != 0) break;
    }

    /* Record request */
    pthread_mutex_lock(&m->lock);
    if (m->http_count < MAX_REC_REQS) {
        rec_http_t *rec = &m->http_reqs[m->http_count++];
        snprintf(rec->method, sizeof(rec->method), "%s", method);
        snprintf(rec->path, sizeof(rec->path), "%s", path);
        snprintf(rec->auth, sizeof(rec->auth), "%s", auth);
        snprintf(rec->content_type, sizeof(rec->content_type), "%s", ctype);
        rec->body_len = rx.len;
        rec->body = (char *)malloc(rx.len + 1);
        if (rec->body) {
            if (rx.len > 0) memcpy(rec->body, rx.data, rx.len);
            rec->body[rx.len] = '\0';
        }
    }
    if (strncmp(path, "/api/ota", 8) == 0) m->ota_flash_count++;
    if (strcmp(path, "/api/scrapbook/delete") == 0) m->scrapbook_delete_count++;
    if (strcmp(path, "/api/synth") == 0 && strcmp(method, "POST") == 0) m->synth_post_count++;
    pthread_mutex_unlock(&m->lock);

    /* Route responses */
    if (strcmp(path, "/api/snapshot") == 0 ||
        strcmp(path, "/api/screenshot") == 0 ||
        strncmp(path, "/api/scrapbook/img", 18) == 0) {
        send_http_resp(cfd, 200, "image/jpeg", KAG_MINIMAL_JPEG, KAG_MINIMAL_JPEG_LEN);
    } else if (strcmp(path, "/api/cmd") == 0) {
        char *body_s = (char *)malloc(rx.len + 1);
        if (body_s) {
            if (rx.len > 0) memcpy(body_s, rx.data, rx.len);
            body_s[rx.len] = '\0';
            char *rep = build_tcp_reply_for_cmd(body_s);
            free(body_s);
            if (rep) {
                send_http_resp(cfd, 200, "application/json", (const uint8_t *)rep, strlen(rep));
                free(rep);
            }
        }
    } else if (strcmp(path, "/api/info") == 0) {
        const char *j = "{\"ok\":true,\"version\":\"1.4.0\",\"wifi\":{\"connected\":true,\"ssid\":\"MockNet\",\"ip\":\"127.0.0.1\"}}";
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    } else if (strcmp(path, "/api/pack") == 0 && strcmp(method, "GET") == 0) {
        const char *j = "{\"ok\":true,\"id\":\"classic\",\"name\":\"Classic\"}";
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    } else if (strcmp(path, "/api/canvas/export") == 0) {
        const char *j = "{\"ok\":true,\"strokes\":[{\"points\":[[10,20],[30,40]]}]}";
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    } else if (strcmp(path, "/api/scrapbook") == 0 && strcmp(method, "GET") == 0) {
        const char *j = "{\"ok\":true,\"cards\":[{\"id\":\"card_01\",\"title\":\"Demo\"}]}";
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    } else if (strcmp(path, "/api/hw/env") == 0) {
        const char *j = "{\"ok\":true,\"temp_c\":24.5,\"humidity\":48.0}";
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    } else if (strncmp(path, "/api/ota", 8) == 0) {
        char j[128];
        snprintf(j, sizeof(j), "{\"ok\":true,\"written\":%zu}", rx.len);
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    } else if (strcmp(path, "/api/prompt") == 0 && strcmp(method, "POST") == 0) {
        const char *j = "{\"ok\":true,\"prompt\":{\"id\":\"p-mock\"}}";
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    } else {
        const char *j = "{\"ok\":true,\"mock\":true}";
        send_http_resp(cfd, 200, "application/json", (const uint8_t *)j, strlen(j));
    }

    kag_buf_free(&rx);
}

static void *mock_http_thread(void *arg) {
    mock_server_t *m = (mock_server_t *)arg;
    while (!m->stop) {
        struct pollfd pf;
        pf.fd = m->http_listen_fd;
        pf.events = POLLIN;
        int pr = poll(&pf, 1, 50);
        if (pr <= 0) continue;
        int cfd = accept(m->http_listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        handle_mock_http_conn(m, cfd);
        close(cfd);
    }
    return NULL;
}

static void handle_mock_tcp_conn(mock_server_t *m, int cfd) {
    (void)kag_tcp_set_timeout(cfd, 500);
    kag_buf_t rx;
    kag_buf_init(&rx);

    bool push_event = false;
    pthread_mutex_lock(&m->lock);
    push_event = (m->send_tcp_event_on_connect != 0);
    pthread_mutex_unlock(&m->lock);

    if (push_event) {
        /* If auth arrives first, handle it, then emit an async event. */
        char *line = NULL;
        size_t llen = 0;
        if (kag_tcp_recv_line(cfd, &rx, &line, &llen, 150) == KAG_NET_OK && line) {
            pthread_mutex_lock(&m->lock);
            if (m->tcp_count < MAX_REC_REQS) m->tcp_reqs[m->tcp_count++].line = strdup(line);
            pthread_mutex_unlock(&m->lock);
            char *rep = build_tcp_reply_for_cmd(line);
            free(line);
            if (rep) {
                (void)kag_tcp_send_all(cfd, rep, strlen(rep));
                (void)kag_tcp_send_all(cfd, "\n", 1);
                free(rep);
            }
        }
        const char *ev = "{\"event\":\"touch\",\"x\":512,\"y\":300,\"zone\":\"center\"}\n";
        (void)kag_tcp_send_all(cfd, ev, strlen(ev));
        /* Keep open briefly until client disconnects or server stops */
        for (int i = 0; i < 20 && !m->stop; i++) {
            uint8_t sink[64];
            struct pollfd pf = { .fd = cfd, .events = POLLIN };
            int pr = poll(&pf, 1, 50);
            if (pr > 0) {
                if (recv(cfd, sink, sizeof(sink), 0) <= 0) break;
            }
        }
        kag_buf_free(&rx);
        return;
    }

    char *line = NULL;
    size_t llen = 0;
    if (kag_tcp_recv_line(cfd, &rx, &line, &llen, 2000) == KAG_NET_OK && line) {
        pthread_mutex_lock(&m->lock);
        if (m->tcp_count < MAX_REC_REQS) {
            m->tcp_reqs[m->tcp_count++].line = strdup(line);
        }
        pthread_mutex_unlock(&m->lock);

        char *rep = build_tcp_reply_for_cmd(line);
        free(line);
        if (rep) {
            (void)kag_tcp_send_all(cfd, rep, strlen(rep));
            (void)kag_tcp_send_all(cfd, "\n", 1);
            free(rep);
        }
    }
    kag_buf_free(&rx);
}

static void *mock_tcp_thread(void *arg) {
    mock_server_t *m = (mock_server_t *)arg;
    while (!m->stop) {
        struct pollfd pf;
        pf.fd = m->tcp_listen_fd;
        pf.events = POLLIN;
        int pr = poll(&pf, 1, 50);
        if (pr <= 0) continue;
        int cfd = accept(m->tcp_listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        handle_mock_tcp_conn(m, cfd);
        close(cfd);
    }
    return NULL;
}

static int mock_start(mock_server_t *m) {
    memset(m, 0, sizeof(*m));
    pthread_mutex_init(&m->lock, NULL);
    m->http_listen_fd = make_listen_sock(&m->http_port);
    m->tcp_listen_fd = make_listen_sock(&m->tcp_port);
    if (m->http_listen_fd < 0 || m->tcp_listen_fd < 0) return -1;
    if (pthread_create(&m->http_thread, NULL, mock_http_thread, m) != 0) return -1;
    if (pthread_create(&m->tcp_thread, NULL, mock_tcp_thread, m) != 0) return -1;
    return 0;
}

static void mock_stop(mock_server_t *m) {
    m->stop = 1;
    pthread_join(m->http_thread, NULL);
    pthread_join(m->tcp_thread, NULL);
    if (m->http_listen_fd >= 0) close(m->http_listen_fd);
    if (m->tcp_listen_fd >= 0) close(m->tcp_listen_fd);
    mock_reset_records(m);
    pthread_mutex_destroy(&m->lock);
}

/* ============================================================================
 * Subprocess Runners (fork/execv, zero system/popen)
 * ============================================================================ */

static int run_cli(char *const argv[], char *const extra_env[],
                   char **out_stdout, char **out_stderr, int *exit_code) {
    if (out_stdout) *out_stdout = NULL;
    if (out_stderr) *out_stderr = NULL;
    if (exit_code) *exit_code = -1;

    int out_p[2], err_p[2];
    if (pipe(out_p) != 0) return -1;
    if (pipe(err_p) != 0) { close(out_p[0]); close(out_p[1]); return -1; }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        /* Clear ambient env vars that could interfere unless set in extra_env */
        unsetenv("FACE_HOST");
        unsetenv("FACE_TOKEN");
        unsetenv("FACE_TCP_PORT");
        unsetenv("FACE_HTTP_PORT");
        unsetenv("KAGAMIAN_HOST");
        unsetenv("KAGAMIAN_TOKEN");
        unsetenv("KAGAMIAN_TCP_PORT");
        unsetenv("KAGAMIAN_HTTP_PORT");
        if (extra_env) {
            for (size_t i = 0; extra_env[i]; i++) {
                const char *eq = strchr(extra_env[i], '=');
                if (eq) {
                    char key[128];
                    size_t kl = (size_t)(eq - extra_env[i]);
                    if (kl < sizeof(key)) {
                        memcpy(key, extra_env[i], kl);
                        key[kl] = '\0';
                        setenv(key, eq + 1, 1);
                    }
                }
            }
        }
        execv(argv[0], argv);
        _exit(127);
    }

    close(out_p[1]);
    close(err_p[1]);

    kag_buf_t ob, eb;
    kag_buf_init(&ob);
    kag_buf_init(&eb);

    int open_cnt = 2;
    struct pollfd fds[2] = {
        { .fd = out_p[0], .events = POLLIN },
        { .fd = err_p[0], .events = POLLIN },
    };
    while (open_cnt > 0) {
        int pr = poll(fds, 2, 5000);
        if (pr <= 0) break;
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd < 0) continue;
            if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                uint8_t tmp[4096];
                ssize_t r = read(fds[i].fd, tmp, sizeof(tmp));
                if (r > 0) {
                    (void)kag_buf_append(i == 0 ? &ob : &eb, tmp, (size_t)r);
                } else {
                    close(fds[i].fd);
                    fds[i].fd = -1;
                    open_cnt--;
                }
            }
        }
    }
    if (fds[0].fd >= 0) close(fds[0].fd);
    if (fds[1].fd >= 0) close(fds[1].fd);

    int status = 0;
    (void)waitpid(pid, &status, 0);
    if (exit_code) {
        *exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

    uint8_t nul = 0;
    (void)kag_buf_append(&ob, &nul, 1);
    (void)kag_buf_append(&eb, &nul, 1);
    if (out_stdout) { *out_stdout = (char *)ob.data; ob.data = NULL; }
    if (out_stderr) { *out_stderr = (char *)eb.data; eb.data = NULL; }
    kag_buf_free(&ob);
    kag_buf_free(&eb);
    return 0;
}

typedef struct {
    pid_t     pid;
    int       stdin_fd;
    int       stdout_fd;
    int       stderr_fd;
    kag_buf_t rx;
} mcp_proc_t;

static int mcp_spawn(mcp_proc_t *p, const char *mcp_bin, uint16_t tcp_port,
                     uint16_t http_port, const char *token) {
    memset(p, 0, sizeof(*p));
    p->stdin_fd = p->stdout_fd = p->stderr_fd = -1;
    kag_buf_init(&p->rx);

    int in_p[2], out_p[2], err_p[2];
    if (pipe(in_p) != 0) return -1;
    if (pipe(out_p) != 0) { close(in_p[0]); close(in_p[1]); return -1; }
    if (pipe(err_p) != 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        return -1;
    }

    char tp_s[16], hp_s[16];
    snprintf(tp_s, sizeof(tp_s), "%u", (unsigned int)tcp_port);
    snprintf(hp_s, sizeof(hp_s), "%u", (unsigned int)http_port);

    pid_t pid = fork();
    if (pid < 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        unsetenv("FACE_HOST");
        unsetenv("FACE_TOKEN");
        unsetenv("KAGAMIAN_HOST");
        unsetenv("KAGAMIAN_TOKEN");
        char *args[12];
        int n = 0;
        args[n++] = (char *)mcp_bin;
        args[n++] = "--host";
        args[n++] = "127.0.0.1";
        args[n++] = "--port";
        args[n++] = tp_s;
        args[n++] = "--http-port";
        args[n++] = hp_s;
        if (token && token[0]) {
            args[n++] = "--token";
            args[n++] = (char *)token;
        }
        args[n++] = "--timeout";
        args[n++] = "5";
        args[n] = NULL;
        execv(mcp_bin, args);
        _exit(127);
    }

    close(in_p[0]);
    close(out_p[1]);
    close(err_p[1]);
    p->pid = pid;
    p->stdin_fd = in_p[1];
    p->stdout_fd = out_p[0];
    p->stderr_fd = err_p[0];
    return 0;
}

static int mcp_send_raw(mcp_proc_t *p, const char *line) {
    size_t len = strlen(line);
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(p->stdin_fd, line + sent, len - sent);
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    if (len == 0 || line[len - 1] != '\n') {
        if (write(p->stdin_fd, "\n", 1) != 1) return -1;
    }
    return 0;
}

static kag_json_t *mcp_recv_json(mcp_proc_t *p, int timeout_ms) {
    int64_t deadline = kag_monotonic_ms() + timeout_ms;
    while (true) {
        uint8_t *nl = p->rx.len ? (uint8_t *)memchr(p->rx.data, '\n', p->rx.len) : NULL;
        if (nl) {
            size_t len = (size_t)(nl - p->rx.data);
            kag_json_t *obj = kag_json_parse((const char *)p->rx.data, len, NULL);
            kag_buf_consume(&p->rx, len + 1);
            return obj;
        }
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) return NULL;
        struct pollfd pf = { .fd = p->stdout_fd, .events = POLLIN };
        int pr = poll(&pf, 1, (int)rem);
        if (pr <= 0) return NULL;
        uint8_t tmp[4096];
        ssize_t r = read(p->stdout_fd, tmp, sizeof(tmp));
        if (r <= 0) return NULL;
        if (kag_buf_append(&p->rx, tmp, (size_t)r) != 0) return NULL;
    }
}

static kag_json_t *mcp_rpc(mcp_proc_t *p, const char *line) {
    if (mcp_send_raw(p, line) != 0) return NULL;
    return mcp_recv_json(p, 5000);
}

static int mcp_close(mcp_proc_t *p, char **stderr_out) {
    if (p->stdin_fd >= 0) { close(p->stdin_fd); p->stdin_fd = -1; }
    kag_buf_t eb;
    kag_buf_init(&eb);
    if (p->stderr_fd >= 0) {
        while (true) {
            struct pollfd pf = { .fd = p->stderr_fd, .events = POLLIN };
            if (poll(&pf, 1, 200) <= 0) break;
            uint8_t tmp[1024];
            ssize_t r = read(p->stderr_fd, tmp, sizeof(tmp));
            if (r <= 0) break;
            (void)kag_buf_append(&eb, tmp, (size_t)r);
        }
        close(p->stderr_fd);
        p->stderr_fd = -1;
    }
    if (p->stdout_fd >= 0) { close(p->stdout_fd); p->stdout_fd = -1; }
    int st = 0;
    (void)waitpid(p->pid, &st, 0);
    kag_buf_free(&p->rx);
    uint8_t nul = 0;
    (void)kag_buf_append(&eb, &nul, 1);
    if (stderr_out) { *stderr_out = (char *)eb.data; eb.data = NULL; }
    kag_buf_free(&eb);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static kag_json_t *extract_tool_text_json(const kag_json_t *rpc_resp, bool *is_err_out) {
    kag_json_t *res = kag_json_get(rpc_resp, "result");
    if (!res) return NULL;
    if (is_err_out) *is_err_out = kag_json_get_bool(res, "isError", false);
    kag_json_t *content = kag_json_get(res, "content");
    kag_json_t *first = kag_json_arr_get(content, 0);
    const char *txt = kag_json_get_str(first, "text", NULL);
    if (!txt) return NULL;
    return kag_json_parse_str(txt, NULL);
}

/* ============================================================================
 * Part 1: face-mcp Piped Binary Test Suite
 * ============================================================================ */

static const char *const k_expected_43_tools[43] = {
    "face_express", "face_mood", "face_look", "face_talk", "face_blink",
    "face_state", "face_snapshot", "face_screenshot", "face_listen",
    "face_sound", "face_say", "face_show_media", "face_clear",
    "face_wait_touch", "face_sd", "face_list_presets", "face_load_preset",
    "face_load_custom_pack", "face_animate", "face_speak", "face_clock",
    "face_power", "face_mirror", "face_vision", "face_voice_status",
    "face_activity", "face_perform", "face_personality", "face_prompt",
    "face_widget", "face_display_stream", "face_mind", "face_canvas",
    "face_desk_look", "face_synth", "face_sense", "face_world",
    "face_scrapbook", "face_hw", "face_ruview", "face_ruview_clear",
    "face_launcher", "face_launcher_app",
};

static void test_face_mcp(const char *mcp_bin, mock_server_t *srv) {
    printf("[test] face-mcp piped stdio suite...\n");
    mock_reset_records(srv);

    /* 0. --help */
    {
        char *out = NULL, *err_s = NULL;
        int rc = -1;
        char *argv[] = { (char *)mcp_bin, "--help", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              out && strstr(out, "face-mcp") != NULL && strstr(out, "1.4.0") != NULL,
              "face-mcp --help exits 0 with version 1.4.0");
        free(out); free(err_s);
    }

    const char *tok = "kag-mcp-secret-99";
    mcp_proc_t p;
    CHECK(mcp_spawn(&p, mcp_bin, srv->tcp_port, srv->http_port, tok) == 0,
          "spawned face-mcp binary");

    /* 1. initialize */
    kag_json_t *r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    CHECK(r != NULL, "initialize returned response");
    CHECK_STREQ(kag_json_get_str(r, "jsonrpc", ""), "2.0", "initialize jsonrpc == 2.0");
    CHECK(kag_json_is_int(kag_json_get(r, "id")) && kag_json_get_int(r, "id", -1) == 1,
          "initialize preserves integer id 1");
    kag_json_t *res = kag_json_get(r, "result");
    CHECK_STREQ(kag_json_get_str(res, "protocolVersion", ""), "2024-11-05",
                "initialize protocolVersion == 2024-11-05");
    CHECK(kag_json_is_object(kag_json_get(kag_json_get(res, "capabilities"), "tools")),
          "initialize capabilities.tools is object");
    kag_json_t *si = kag_json_get(res, "serverInfo");
    CHECK_STREQ(kag_json_get_str(si, "name", ""), "kagamian", "serverInfo.name == kagamian");
    CHECK_STREQ(kag_json_get_str(si, "version", ""), "1.4.0", "serverInfo.version == 1.4.0");
    kag_json_free(r);

    /* 2. notifications/initialized & notification without id must be silent */
    CHECK(mcp_send_raw(&p, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}") == 0,
          "sent notifications/initialized");
    CHECK(mcp_send_raw(&p, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/custom\",\"params\":{}}") == 0,
          "sent custom notification");
    /* Send ping right after and confirm first response is ping (not notifications) */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":\"ping-str-42\",\"method\":\"ping\"}");
    CHECK(r != NULL, "ping returned response");
    CHECK(kag_json_is_string(kag_json_get(r, "id")), "ping preserves string id type");
    CHECK_STREQ(kag_json_get_str(r, "id", ""), "ping-str-42", "ping string id matches");
    CHECK(kag_json_is_object(kag_json_get(r, "result")), "ping result is {}");
    kag_json_free(r);

    /* Integer id == 0 preserved */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"ping\"}");
    CHECK(r != NULL && kag_json_is_int(kag_json_get(r, "id")) &&
          kag_json_get_int(r, "id", -1) == 0, "ping preserves integer id 0");
    kag_json_free(r);

    /* 3. tools/list: exact count 43 + every tool name + inputSchema */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}");
    CHECK(r != NULL, "tools/list returned response");
    kag_json_t *tools = kag_json_get(kag_json_get(r, "result"), "tools");
    CHECK(kag_json_is_array(tools), "tools/list result.tools is array");
    CHECK_EQ_INT(kag_json_len(tools), 43, "tools/list returns EXACTLY 43 tools");
    for (size_t i = 0; i < 43 && i < kag_json_len(tools); i++) {
        kag_json_t *t = kag_json_arr_get(tools, i);
        const char *tn = kag_json_get_str(t, "name", "");
        const char *td = kag_json_get_str(t, "description", "");
        kag_json_t *sc = kag_json_get(t, "inputSchema");
        CHECK_STREQ(tn, k_expected_43_tools[i], "tool name matches expected order");
        CHECK(td && td[0] != '\0', "tool has non-empty description");
        CHECK(kag_json_is_object(sc) &&
              strcmp(kag_json_get_str(sc, "type", ""), "object") == 0 &&
              kag_json_is_object(kag_json_get(sc, "properties")),
              "tool has valid object inputSchema with properties");
    }
    kag_json_free(r);

    /* 4. I-8 JSON-RPC 2.0 Error Codes (-32700, -32600, -32601, -32602) */
    r = mcp_rpc(&p, "{bad json");
    CHECK(r != NULL && kag_json_is_null(kag_json_get(r, "id")) &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32700,
          "I-8 parse error returns -32700 with id:null");
    kag_json_free(r);

    r = mcp_rpc(&p, "[1, 2, 3]");
    CHECK(r != NULL && kag_json_is_null(kag_json_get(r, "id")) &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32600,
          "I-8 non-object request returns -32600 with id:null");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"\"}");
    CHECK(r != NULL && kag_json_get_int(r, "id", 0) == 7 &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32600,
          "I-8 empty method returns -32600 with id:7");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"unknown/method\"}");
    CHECK(r != NULL && kag_json_get_int(r, "id", 0) == 8 &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32601,
          "I-8 unknown method returns -32601");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":[1,2]}");
    CHECK(r != NULL && kag_json_get_int(r, "id", 0) == 9 &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32602,
          "I-8 non-object params returns -32602");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":{\"name\":123,\"arguments\":{}}}");
    CHECK(r != NULL && kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32602,
          "I-8 non-string tool name returns -32602");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\",\"params\":{\"name\":\"face_blink\",\"arguments\":\"bad\"}}");
    CHECK(r != NULL && kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32602,
          "I-8 non-object tool arguments returns -32602");
    kag_json_free(r);

    /* F-07 / F-08: Strict JSON-RPC 2.0 envelope & tools/call params.name validation */
    r = mcp_rpc(&p, "{\"id\":101,\"method\":\"ping\"}");
    CHECK(r != NULL && kag_json_get_int(r, "id", 0) == 101 &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32600,
          "F-07 missing jsonrpc returns -32600");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"1.0\",\"id\":102,\"method\":\"ping\"}");
    CHECK(r != NULL && kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32600,
          "F-07 wrong jsonrpc version returns -32600");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\"}");
    CHECK(r != NULL && kag_json_is_null(kag_json_get(r, "id")) &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32600,
          "F-07 malformed request without id returns -32600 with id:null");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":true,\"method\":\"ping\"}");
    CHECK(r != NULL && kag_json_is_null(kag_json_get(r, "id")) &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32600,
          "F-07 boolean id rejected with -32600 and id:null");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"ping\"}");
    CHECK(r != NULL && kag_json_has(r, "id") && kag_json_is_null(kag_json_get(r, "id")) &&
          kag_json_has(r, "result"),
          "F-07 explicit id:null request receives response (not treated as notification)");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":105,\"method\":\"tools/call\",\"params\":{}}");
    CHECK(r != NULL && kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32602,
          "F-08 tools/call missing params.name returns -32602");
    kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":106,\"method\":\"tools/call\",\"params\":{\"name\":\"\"}}");
    CHECK(r != NULL && kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32602,
          "F-08 tools/call empty params.name returns -32602");
    kag_json_free(r);

    /* P2-11: face_hw config validates nested config integer types too */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":107,\"method\":\"tools/call\",\"params\":{\"name\":\"face_hw\",\"arguments\":{\"action\":\"config\",\"config\":{\"pan_gpio\":\"bad\"}}}}");
    {
        bool hw_err = false;
        kag_json_t *hwj = extract_tool_text_json(r, &hw_err);
        CHECK(r != NULL && hw_err && hwj && !kag_json_get_bool(hwj, "ok", true),
              "P2-11 MCP face_hw rejects nested non-integer pan_gpio");
        kag_json_free(hwj);
        kag_json_free(r);
    }

    /* P2-04: face_wait_touch rejects overflow timeout_s cleanly */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":108,\"method\":\"tools/call\",\"params\":{\"name\":\"face_wait_touch\",\"arguments\":{\"timeout_s\":1e30}}}");
    {
        bool to_err = false;
        kag_json_t *toj = extract_tool_text_json(r, &to_err);
        CHECK(r != NULL && to_err && toj && !kag_json_get_bool(toj, "ok", true),
              "P2-04 MCP face_wait_touch rejects overflow timeout_s");
        kag_json_free(toj);
        kag_json_free(r);
    }

    /* 5. Security Audit Hardenings (M28-H1, R2-M28-M1, M28-L2, R2-M28-L2) */
    bool is_err = false;
    kag_json_t *tj = NULL;

    /* Strict boolean rejection (do NOT coerce strings or ints to bool) */
    const char *bad_bool_calls[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\",\"params\":{\"name\":\"face_express\",\"arguments\":{\"face\":\"happy\",\"chime\":\"true\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\",\"params\":{\"name\":\"face_snapshot\",\"arguments\":{\"overwrite\":\"true\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\",\"params\":{\"name\":\"face_snapshot\",\"arguments\":{\"overwrite\":1}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":23,\"method\":\"tools/call\",\"params\":{\"name\":\"face_sense\",\"arguments\":{\"room_sync\":\"true\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"all\":\"true\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":25,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"all\":1}}}",
        NULL
    };
    for (int i = 0; bad_bool_calls[i]; i++) {
        r = mcp_rpc(&p, bad_bool_calls[i]);
        is_err = false;
        tj = extract_tool_text_json(r, &is_err);
        CHECK(r != NULL && is_err && tj && !kag_json_get_bool(tj, "ok", true),
              "M28-H1 strict bool rejected call #%d", i);
        kag_json_free(tj);
        kag_json_free(r);
    }

    /* R2-M28-M1: scrapbook_delete rejects BOTH id+all:true AND {"id":"","all":true} */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":26,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"id\":\"card_01\",\"all\":true}}}");
    is_err = false; tj = extract_tool_text_json(r, &is_err);
    CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
          "M28-H1 rejects scrapbook delete with id + all:true");
    kag_json_free(tj); kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":27,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"id\":\"\",\"all\":true}}}");
    is_err = false; tj = extract_tool_text_json(r, &is_err);
    CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
          "R2-M28-M1 rejects scrapbook delete with {\"id\":\"\",\"all\":true}");
    kag_json_free(tj); kag_json_free(r);

    /* M28-L2: invalid scrapbook IDs rejected */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":28,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"id\":\"../etc\"}}}");
    is_err = false; tj = extract_tool_text_json(r, &is_err);
    CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
          "M28-L2 rejects path traversal scrapbook id");
    kag_json_free(tj); kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":29,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"id\":\"1234567890123456789012345\"}}}");
    is_err = false; tj = extract_tool_text_json(r, &is_err);
    CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
          "M28-L2 rejects 25-char scrapbook id");
    kag_json_free(tj); kag_json_free(r);

    CHECK_EQ_INT(srv->scrapbook_delete_count, 0,
                 "zero HTTP delete requests reached server on rejected scrapbook calls");

    /* R2-M28-L2: 25-note synth rejected, 24-note synth accepted */
    kag_json_t *s25_req = kag_json_object();
    kag_json_obj_set_str(s25_req, "jsonrpc", "2.0");
    kag_json_obj_set_int(s25_req, "id", 30);
    kag_json_obj_set_str(s25_req, "method", "tools/call");
    kag_json_t *s25_p = kag_json_object();
    kag_json_obj_set_str(s25_p, "name", "face_synth");
    kag_json_t *s25_a = kag_json_object();
    kag_json_obj_set_str(s25_a, "action", "play");
    kag_json_t *n25 = kag_json_array();
    for (int i = 0; i < 25; i++) {
        kag_json_t *n = kag_json_object();
        kag_json_obj_set_str(n, "wave", "sine");
        kag_json_obj_set_num(n, "freq", 440.0 + i * 10.0);
        kag_json_obj_set_int(n, "ms", 100);
        kag_json_arr_push(n25, n);
    }
    kag_json_obj_set(s25_a, "notes", n25);
    kag_json_obj_set(s25_p, "arguments", s25_a);
    kag_json_obj_set(s25_req, "params", s25_p);
    char *s25_str = kag_json_stringify(s25_req);
    kag_json_free(s25_req);
    r = mcp_rpc(&p, s25_str);
    free(s25_str);
    is_err = false; tj = extract_tool_text_json(r, &is_err);
    CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
          "R2-M28-L2 rejects 25 synth notes");
    CHECK_EQ_INT(srv->synth_post_count, 0, "0 HTTP synth POSTs on 25-note rejection");
    kag_json_free(tj); kag_json_free(r);

    /* Exact boundary: 24 synth notes accepted */
    kag_json_t *s24_req = kag_json_object();
    kag_json_obj_set_str(s24_req, "jsonrpc", "2.0");
    kag_json_obj_set_int(s24_req, "id", 31);
    kag_json_obj_set_str(s24_req, "method", "tools/call");
    kag_json_t *s24_p = kag_json_object();
    kag_json_obj_set_str(s24_p, "name", "face_synth");
    kag_json_t *s24_a = kag_json_object();
    kag_json_obj_set_str(s24_a, "action", "play");
    kag_json_t *n24 = kag_json_array();
    for (int i = 0; i < 24; i++) {
        kag_json_t *n = kag_json_object();
        kag_json_obj_set_str(n, "wave", "sine");
        kag_json_obj_set_num(n, "freq", 440.0 + i * 10.0);
        kag_json_obj_set_int(n, "ms", 100);
        kag_json_arr_push(n24, n);
    }
    kag_json_obj_set(s24_a, "notes", n24);
    kag_json_obj_set(s24_p, "arguments", s24_a);
    kag_json_obj_set(s24_req, "params", s24_p);
    char *s24_str = kag_json_stringify(s24_req);
    kag_json_free(s24_req);
    r = mcp_rpc(&p, s24_str);
    free(s24_str);
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false),
          "R2-M28-L2 accepts exact boundary of 24 synth notes");
    CHECK_EQ_INT(srv->synth_post_count, 1, "24-note synth reached server");
    kag_json_free(tj); kag_json_free(r);

    /* M-22: UTF-8 safe truncation on face_say (>219 bytes with 4-byte emoji at boundary) */
    {
        char long_txt[300];
        memset(long_txt, 'A', 217);
        memcpy(long_txt + 217, "\xF0\x9F\x98\x80" "tail", 9); /* 217 + 4 = 221 > 219 */
        kag_json_t *say_req = kag_json_object();
        kag_json_obj_set_str(say_req, "jsonrpc", "2.0");
        kag_json_obj_set_int(say_req, "id", 32);
        kag_json_obj_set_str(say_req, "method", "tools/call");
        kag_json_t *sp = kag_json_object();
        kag_json_obj_set_str(sp, "name", "face_say");
        kag_json_t *sa = kag_json_object();
        kag_json_obj_set_str(sa, "text", long_txt);
        kag_json_obj_set(sp, "arguments", sa);
        kag_json_obj_set(say_req, "params", sp);
        char *say_s = kag_json_stringify(say_req);
        kag_json_free(say_req);
        r = mcp_rpc(&p, say_s);
        free(say_s);
        is_err = true; tj = extract_tool_text_json(r, &is_err);
        const char *echoed = kag_json_get_str(tj, "text", "");
        CHECK(!is_err && tj && strlen(echoed) == 217,
              "M-22 face_say truncated cleanly at 217 bytes before 4-byte emoji (got %zu)",
              strlen(echoed));
        kag_json_free(tj); kag_json_free(r);
    }

    /* Symlink leaf rejection on face_snapshot (overwrite=false and overwrite=true) */
    {
        char rhex2[17];
        (void)kag_random_hex(rhex2, 8);
        char victim[256], sym[256], req_sym[512];
        snprintf(victim, sizeof(victim), "/tmp/kag-mcp-vic-%lu-%s.jpg", (unsigned long)getpid(), rhex2);
        snprintf(sym, sizeof(sym), "/tmp/kag-mcp-sym-%lu-%s.jpg", (unsigned long)getpid(), rhex2);
        char ferr[128];
        CHECK(kag_write_file_atomic(victim, (const uint8_t *)"SAFE", 4, true, ferr, sizeof(ferr)) == 0 &&
              symlink(victim, sym) == 0, "prepared symlink test files");
        snprintf(req_sym, sizeof(req_sym),
                 "{\"jsonrpc\":\"2.0\",\"id\":33,\"method\":\"tools/call\",\"params\":{\"name\":\"face_snapshot\",\"arguments\":{\"save_path\":\"%s\",\"overwrite\":true}}}",
                 sym);
        r = mcp_rpc(&p, req_sym);
        is_err = false; tj = extract_tool_text_json(r, &is_err);
        CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
              "R2-M28-M6 face_snapshot refuses symlink target even with overwrite=true");
        uint8_t *vdata = NULL; size_t vlen = 0;
        CHECK(kag_read_file(victim, &vdata, &vlen, 64, ferr, sizeof(ferr)) == 0 &&
              vlen == 4 && memcmp(vdata, "SAFE", 4) == 0,
              "symlink victim untouched after refused face_snapshot");
        free(vdata);
        kag_json_free(tj); kag_json_free(r);
        unlink(sym);
        unlink(victim);
    }

    /* 6. Live mock calls across core + M19..M28 tools */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":40,\"method\":\"tools/call\",\"params\":{\"name\":\"face_state\",\"arguments\":{}}}");
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false) &&
          kag_json_get_int(tj, "fps", 0) == 60, "face_state live mock ok");
    char *last_tcp = mock_last_tcp(srv);
    CHECK(last_tcp && strstr(last_tcp, tok) != NULL, "face-mcp forwarded TCP token");
    free(last_tcp);
    kag_json_free(tj); kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":41,\"method\":\"tools/call\",\"params\":{\"name\":\"face_express\",\"arguments\":{\"face\":\"happy\",\"intensity\":0.9,\"hold_ms\":1200,\"chime\":true}}}");
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false), "face_express live mock ok");
    kag_json_free(tj); kag_json_free(r);

    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\",\"params\":{\"name\":\"face_say\",\"arguments\":{\"text\":\"Hello \xF0\x9F\x98\x80 Kagamian\",\"style\":\"toast\",\"talk\":false}}}");
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false), "face_say live mock ok");
    kag_json_free(tj); kag_json_free(r);

    /* Photo & screenshot atomic 0600 write verification (R2-M28-M6 & R2-M28-M7) */
    char rhex[17];
    (void)kag_random_hex(rhex, 8);
    char snap_path[256], scr_path[256], wav_path[256], sb_path[256];
    snprintf(snap_path, sizeof(snap_path), "/tmp/kag-mcp-snap-%lu-%s.jpg", (unsigned long)getpid(), rhex);
    snprintf(scr_path, sizeof(scr_path), "/tmp/kag-mcp-scr-%lu-%s.jpg", (unsigned long)getpid(), rhex);
    snprintf(wav_path, sizeof(wav_path), "/tmp/kag-mcp-mic-%lu-%s.wav", (unsigned long)getpid(), rhex);
    snprintf(sb_path, sizeof(sb_path), "/tmp/kag-mcp-sb-%lu-%s.jpg", (unsigned long)getpid(), rhex);

    /* First test default private 0700 capture dir on face_snapshot (no save_path) */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":43,\"method\":\"tools/call\",\"params\":{\"name\":\"face_snapshot\",\"arguments\":{}}}");
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false), "face_snapshot default path ok");
    const char *def_snap = kag_json_get_str(tj, "path", "");
    struct stat st;
    CHECK(def_snap[0] && lstat(def_snap, &st) == 0 && (st.st_mode & 07777) == 0600,
          "R2-M28-M6 face_snapshot default file created with mode 0600");
    /* Verify image block returned */
    kag_json_t *c_arr = kag_json_get(kag_json_get(r, "result"), "content");
    CHECK_EQ_INT(kag_json_len(c_arr), 2, "face_snapshot returns text + image blocks");
    CHECK_STREQ(kag_json_get_str(kag_json_arr_get(c_arr, 1), "mimeType", ""), "image/jpeg",
                "face_snapshot image mimeType == image/jpeg");
    /* Verify Bearer token forwarded on HTTP request */
    char m_meth[16], m_path[256], m_auth[256];
    CHECK(mock_last_http(srv, m_meth, sizeof(m_meth), m_path, sizeof(m_path),
                         m_auth, sizeof(m_auth), NULL) &&
          strcmp(m_path, "/api/snapshot") == 0 &&
          strstr(m_auth, tok) != NULL,
          "face-mcp forwarded Bearer token on HTTP /api/snapshot");
    if (def_snap[0]) unlink(def_snap);
    kag_json_free(tj); kag_json_free(r);

    /* Explicit save_path + overwrite=false rejection + overwrite=true replacement */
    char cmd_buf[512];
    snprintf(cmd_buf, sizeof(cmd_buf),
             "{\"jsonrpc\":\"2.0\",\"id\":44,\"method\":\"tools/call\",\"params\":{\"name\":\"face_screenshot\",\"arguments\":{\"save_path\":\"%s\"}}}",
             scr_path);
    r = mcp_rpc(&p, cmd_buf);
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false), "face_screenshot explicit path ok");
    CHECK(lstat(scr_path, &st) == 0 && (st.st_mode & 07777) == 0600 &&
          (size_t)st.st_size == KAG_MINIMAL_JPEG_LEN,
          "R2-M28-M6 face_screenshot wrote exact JPEG with mode 0600");
    kag_json_free(tj); kag_json_free(r);

    /* Re-writing same path with overwrite=false MUST fail */
    r = mcp_rpc(&p, cmd_buf);
    is_err = false; tj = extract_tool_text_json(r, &is_err);
    CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
          "R2-M28-M6 face_screenshot refuses overwrite when overwrite=false");
    kag_json_free(tj); kag_json_free(r);

    /* Re-writing same path with overwrite=true succeeds with 0600 */
    snprintf(cmd_buf, sizeof(cmd_buf),
             "{\"jsonrpc\":\"2.0\",\"id\":45,\"method\":\"tools/call\",\"params\":{\"name\":\"face_screenshot\",\"arguments\":{\"save_path\":\"%s\",\"overwrite\":true}}}",
             scr_path);
    r = mcp_rpc(&p, cmd_buf);
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false) &&
          lstat(scr_path, &st) == 0 && (st.st_mode & 07777) == 0600,
          "R2-M28-M6 face_screenshot atomic overwrite=true keeps mode 0600");
    kag_json_free(tj); kag_json_free(r);

    /* Escape attempt outside confined dirs MUST fail */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":46,\"method\":\"tools/call\",\"params\":{\"name\":\"face_snapshot\",\"arguments\":{\"save_path\":\"/etc/kag_nope.jpg\"}}}");
    is_err = false; tj = extract_tool_text_json(r, &is_err);
    CHECK(is_err && tj && !kag_json_get_bool(tj, "ok", true),
          "face_snapshot rejects save_path outside confined dir");
    kag_json_free(tj); kag_json_free(r);

    /* face_listen WAV atomic 0600 write */
    snprintf(cmd_buf, sizeof(cmd_buf),
             "{\"jsonrpc\":\"2.0\",\"id\":47,\"method\":\"tools/call\",\"params\":{\"name\":\"face_listen\",\"arguments\":{\"duration_ms\":200,\"save_path\":\"%s\"}}}",
             wav_path);
    r = mcp_rpc(&p, cmd_buf);
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false) &&
          lstat(wav_path, &st) == 0 && (st.st_mode & 07777) == 0600,
          "face_listen wrote 0600 WAV file");
    kag_json_free(tj); kag_json_free(r);

    /* M19..M28 live MCP calls */
    const char *m19_m28_calls[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":50,\"method\":\"tools/call\",\"params\":{\"name\":\"face_activity\",\"arguments\":{\"state\":\"working\",\"source\":\"mcp\",\"priority\":65,\"ttl_ms\":10000}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":51,\"method\":\"tools/call\",\"params\":{\"name\":\"face_perform\",\"arguments\":{\"face\":\"joy\",\"look\":[0.25,-0.1],\"detail\":\"Done!\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":52,\"method\":\"tools/call\",\"params\":{\"name\":\"face_personality\",\"arguments\":{\"profile\":\"playful\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":53,\"method\":\"tools/call\",\"params\":{\"name\":\"face_prompt\",\"arguments\":{\"action\":\"show\",\"title\":\"Deploy?\",\"body\":\"Ship v1.0.1\",\"buttons\":[{\"id\":\"yes\",\"label\":\"Yes\",\"style\":\"success\"},{\"id\":\"no\",\"label\":\"No\",\"style\":\"danger\"}]}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":54,\"method\":\"tools/call\",\"params\":{\"name\":\"face_widget\",\"arguments\":{\"action\":\"show\",\"kind\":\"progress\",\"title\":\"Build\",\"value\":80}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":55,\"method\":\"tools/call\",\"params\":{\"name\":\"face_display_stream\",\"arguments\":{\"action\":\"status\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":56,\"method\":\"tools/call\",\"params\":{\"name\":\"face_mind\",\"arguments\":{\"action\":\"show\",\"mode\":\"swarm\",\"title\":\"Agents\",\"nodes\":[{\"id\":\"a\",\"label\":\"Alpha\"}],\"edges\":[{\"from\":\"a\",\"to\":\"b\"}]}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":57,\"method\":\"tools/call\",\"params\":{\"name\":\"face_canvas\",\"arguments\":{\"action\":\"show\",\"mode\":\"draw\",\"title\":\"Notes\",\"ai_strokes\":[{\"color\":\"#00ff00\",\"width\":3,\"points\":[[10,10],[50,50]]}],\"callouts\":[{\"kind\":\"pin\",\"x\":50,\"y\":50,\"label\":\"Here\"}]}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":58,\"method\":\"tools/call\",\"params\":{\"name\":\"face_synth\",\"arguments\":{\"action\":\"play\",\"motif\":\"eureka\",\"notes\":[{\"wave\":\"sine\",\"freq\":880,\"ms\":120}]}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":59,\"method\":\"tools/call\",\"params\":{\"name\":\"face_sense\",\"arguments\":{\"room_sync\":true,\"acoustic\":false,\"gestures\":true,\"auto_pause_on_palm\":true}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":60,\"method\":\"tools/call\",\"params\":{\"name\":\"face_world\",\"arguments\":{\"active\":true,\"idle_mode\":\"world\",\"scene\":\"cosmos\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"id\":\"card_01\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"delete\",\"all\":true}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":63,\"method\":\"tools/call\",\"params\":{\"name\":\"face_hw\",\"arguments\":{\"action\":\"servo\",\"pan_deg\":15,\"tilt_deg\":-5,\"gesture\":\"nod\",\"track_eyes\":true}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":64,\"method\":\"tools/call\",\"params\":{\"name\":\"face_hw\",\"arguments\":{\"action\":\"aura\",\"mode\":\"breathe\",\"color\":\"#38bdf8\",\"brightness\":180,\"mood_sync\":true}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":65,\"method\":\"tools/call\",\"params\":{\"name\":\"face_hw\",\"arguments\":{\"action\":\"env\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":66,\"method\":\"tools/call\",\"params\":{\"name\":\"face_list_presets\",\"arguments\":{}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":69,\"method\":\"tools/call\",\"params\":{\"name\":\"face_load_custom_pack\",\"arguments\":{\"pack\":{\"version\":1,\"id\":\"custom-test\",\"name\":\"Custom\"}}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":70,\"method\":\"tools/call\",\"params\":{\"name\":\"face_load_custom_pack\",\"arguments\":{\"pack\":\"{\\\"version\\\":1,\\\"id\\\":\\\"custom-str\\\"}\",\"persist\":false}}}",
        NULL
    };
    for (int i = 0; m19_m28_calls[i]; i++) {
        r = mcp_rpc(&p, m19_m28_calls[i]);
        is_err = true; tj = extract_tool_text_json(r, &is_err);
        CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false),
              "M19-M28 MCP tool call #%d succeeded", i);
        kag_json_free(tj); kag_json_free(r);
    }

    /* face_desk_look with capture=true saves 0600 screenshot + export + image block */
    snprintf(cmd_buf, sizeof(cmd_buf),
             "{\"jsonrpc\":\"2.0\",\"id\":67,\"method\":\"tools/call\",\"params\":{\"name\":\"face_desk_look\",\"arguments\":{\"title\":\"Desk\",\"capture\":true,\"save_path\":\"%s\"}}}",
             snap_path);
    r = mcp_rpc(&p, cmd_buf);
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false) &&
          lstat(snap_path, &st) == 0 && (st.st_mode & 07777) == 0600 &&
          kag_json_len(kag_json_get(kag_json_get(r, "result"), "content")) == 2,
          "face_desk_look capture=true saves 0600 JPEG + export + image");
    kag_json_free(tj); kag_json_free(r);

    /* face_scrapbook download saves 0600 JPEG */
    snprintf(cmd_buf, sizeof(cmd_buf),
             "{\"jsonrpc\":\"2.0\",\"id\":68,\"method\":\"tools/call\",\"params\":{\"name\":\"face_scrapbook\",\"arguments\":{\"action\":\"download\",\"id\":\"card_01\",\"save_path\":\"%s\"}}}",
             sb_path);
    r = mcp_rpc(&p, cmd_buf);
    is_err = true; tj = extract_tool_text_json(r, &is_err);
    CHECK(!is_err && tj && kag_json_get_bool(tj, "ok", false) &&
          lstat(sb_path, &st) == 0 && (st.st_mode & 07777) == 0600,
          "face_scrapbook download wrote 0600 JPEG");
    kag_json_free(tj); kag_json_free(r);

    /* R2-11: ID-bearing notifications/initialized MUST return a JSON-RPC response */
    r = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":77,\"method\":\"notifications/initialized\"}");
    CHECK(r != NULL && kag_json_get_int(r, "id", 0) == 77 &&
          kag_json_get_int(kag_json_get(r, "error"), "code", 0) == -32601,
          "R2-11 ID-bearing notifications/initialized returns JSON-RPC error instead of hanging");
    kag_json_free(r);

    char *mcp_stderr = NULL;
    int exit_rc = mcp_close(&p, &mcp_stderr);
    CHECK_EQ_INT(exit_rc, 0, "face-mcp exited cleanly with status 0 on EOF");
    CHECK(mcp_stderr && mcp_stderr[0] == '\0', "face-mcp produced zero stderr noise: '%s'",
          mcp_stderr ? mcp_stderr : "");
    free(mcp_stderr);

    unlink(snap_path);
    unlink(scr_path);
    unlink(wav_path);
    unlink(sb_path);
}

/* ============================================================================
 * Part 2: face-ctl CLI Binary Test Suite
 * ============================================================================ */

static void test_face_ctl(const char *ctl_bin, mock_server_t *srv) {
    printf("[test] face-ctl CLI suite...\n");
    mock_reset_records(srv);

    char tp_s[16], hp_s[16];
    snprintf(tp_s, sizeof(tp_s), "%u", (unsigned int)srv->tcp_port);
    snprintf(hp_s, sizeof(hp_s), "%u", (unsigned int)srv->http_port);
    const char *tok = "cli-bearer-tok-77";

    char *out = NULL, *err_s = NULL;
    int rc = -1;

    /* 1. --help */
    {
        char *argv[] = { (char *)ctl_bin, "--help", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              out && strstr(out, "face-ctl") != NULL && strstr(out, "scrapbook") != NULL,
              "face-ctl --help exits 0 with usage");
        free(out); free(err_s);
    }

    /* 1b. launcher --help */
    {
        char *argv[] = { (char *)ctl_bin, "launcher", "--help", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              out && strstr(out, "face-ctl launcher") != NULL && strstr(out, "heartbeat") != NULL,
              "face-ctl launcher --help exits 0 with usage");
        free(out); free(err_s);
    }

    /* 2. stats + Bearer/token forwarding */
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "--token", (char *)tok, "stats", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl stats exits 0");
        kag_json_t *j = kag_json_parse_str(out, NULL);
        CHECK(j && kag_json_get_bool(j, "ok", false) && kag_json_get_int(j, "fps", 0) == 60,
              "face-ctl stats parsed JSON ok");
        char *lt = mock_last_tcp(srv);
        CHECK(lt && strstr(lt, tok) != NULL, "face-ctl stats forwarded token over TCP");
        free(lt); kag_json_free(j); free(out); free(err_s);
    }

    /* 3. HTTP transport + KAGAMIAN_HOST/KAGAMIAN_TOKEN env vars -> Bearer header check */
    {
        char env_host[64], env_tok[64], env_tp[64], env_hp[64];
        snprintf(env_host, sizeof(env_host), "KAGAMIAN_HOST=127.0.0.1");
        snprintf(env_tok, sizeof(env_tok), "KAGAMIAN_TOKEN=%s", tok);
        snprintf(env_tp, sizeof(env_tp), "KAGAMIAN_TCP_PORT=%u", (unsigned int)srv->tcp_port);
        snprintf(env_hp, sizeof(env_hp), "KAGAMIAN_HTTP_PORT=%u", (unsigned int)srv->http_port);
        char *envs[] = { env_host, env_tok, env_tp, env_hp, NULL };
        char *argv[] = { (char *)ctl_bin, "--transport", "http", "ping", NULL };
        CHECK(run_cli(argv, envs, &out, &err_s, &rc) == 0 && rc == 0,
              "face-ctl --transport http ping with KAGAMIAN_* env exits 0");
        char m_meth[16], m_path[256], m_auth[256];
        char exp_auth[128];
        snprintf(exp_auth, sizeof(exp_auth), "Bearer %s", tok);
        CHECK(mock_last_http(srv, m_meth, sizeof(m_meth), m_path, sizeof(m_path),
                             m_auth, sizeof(m_auth), NULL) &&
              strcmp(m_path, "/api/cmd") == 0 &&
              strcmp(m_auth, exp_auth) == 0,
              "face-ctl forwarded exact Authorization: Bearer header");
        free(out); free(err_s);
    }

    /* 4. express & say */
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "express", "happy",
                         "--intensity", "0.85", "--ms", "1500", "--chime", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl express exits 0");
        char *lt = mock_last_tcp(srv);
        CHECK(lt && strstr(lt, "\"face\":\"happy\"") != NULL && strstr(lt, "\"chime\":true") != NULL,
              "face-ctl express sent face+chime");
        free(lt); free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "say", "Hello C11", "--ms", "3000",
                         "--style", "toast", "--face", "joy", "--no-talk", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl say exits 0");
        char *lt = mock_last_tcp(srv);
        CHECK(lt && strstr(lt, "\"cmd\":\"say\"") != NULL &&
              strstr(lt, "\"style\":\"toast\"") != NULL &&
              strstr(lt, "\"talk\":false") != NULL,
              "face-ctl say sent style+no-talk");
        free(lt); free(out); free(err_s);
    }

    /* 5. OTA SAFETY: ota --status works; bare ota REJECTED with 0 flashes! */
    mock_reset_records(srv);
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "ota", "--status", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl ota --status exits 0");
        kag_json_t *j = kag_json_parse_str(out, NULL);
        CHECK(j && kag_json_get_bool(j, "ok", false) &&
              strcmp(kag_json_get_str(j, "partition", ""), "ota_0") == 0,
              "face-ctl ota --status returned partition ota_0");
        CHECK_EQ_INT(srv->ota_flash_count, 0, "ota --status performed 0 flashes");
        kag_json_free(j); free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "ota", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "OTA SAFETY: bare 'face-ctl ota' exits non-zero");
        CHECK_EQ_INT(srv->ota_flash_count, 0, "OTA SAFETY: bare 'ota' triggered ZERO flashes");
        free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "ota", "--no-wait", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "OTA SAFETY: 'ota --no-wait' without .bin rejected");
        CHECK_EQ_INT(srv->ota_flash_count, 0, "OTA SAFETY: 0 flashes without .bin");
        free(out); free(err_s);
    }
    {
        /* Explicit .bin upload works */
        char fw_path[128];
        snprintf(fw_path, sizeof(fw_path), "/tmp/kag-test-fw-%lu.bin", (unsigned long)getpid());
        const uint8_t dummy_fw[64] = { 0xE9, 0x01, 0x02, 0x03 };
        char ferr[128];
        CHECK(kag_write_file_atomic(fw_path, dummy_fw, sizeof(dummy_fw), true, ferr, sizeof(ferr)) == 0,
              "wrote dummy .bin file");
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "--token", (char *)tok,
                         "ota", fw_path, "--no-wait", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0,
              "explicit 'face-ctl ota <file.bin> --no-wait' succeeds");
        CHECK_EQ_INT(srv->ota_flash_count, 1, "explicit .bin triggered exactly 1 OTA upload");
        unlink(fw_path);
        free(out); free(err_s);
    }

    /* 6. prompt */
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "--token", (char *)tok,
                         "prompt", "Approve?", "--body", "Push release?",
                         "--button", "yes:Approve:success", "--button", "no:Cancel:danger",
                         "--id", "p-77", "--timeout", "10", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl prompt exits 0");
        char m_meth[16], m_path[256], m_auth[256];
        char *body = NULL;
        CHECK(mock_last_http(srv, m_meth, sizeof(m_meth), m_path, sizeof(m_path),
                             m_auth, sizeof(m_auth), &body) &&
              strcmp(m_path, "/api/prompt") == 0 &&
              body && strstr(body, "\"prompt_id\":\"p-77\"") != NULL &&
              strstr(body, "\"timeout_ms\":10000") != NULL &&
              strstr(body, "\"style\":\"success\"") != NULL,
              "face-ctl prompt sent normalized buttons, id, and timeout_ms");
        free(body); free(out); free(err_s);
    }

    /* 7. widget */
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "widget", "checklist", "Checks",
                         "--item", "Build:done", "--item", "Tests:active", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl widget exits 0");
        char m_meth[16], m_path[256], m_auth[256];
        char *body = NULL;
        CHECK(mock_last_http(srv, m_meth, sizeof(m_meth), m_path, sizeof(m_path),
                             m_auth, sizeof(m_auth), &body) &&
              strcmp(m_path, "/api/widget") == 0 &&
              body && strstr(body, "\"kind\":\"checklist\"") != NULL,
              "face-ctl widget posted checklist to /api/widget");
        free(body); free(out); free(err_s);
    }

    /* 8. mind, canvas, desk-look */
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "mind", "show", "--mode", "swarm",
                         "--title", "Graph", "--node", "a:Alpha:agent:working",
                         "--edge", "a->b:flow:hi", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl mind exits 0");
        char m_path[256];
        CHECK(mock_last_http(srv, NULL, 0, m_path, sizeof(m_path), NULL, 0, NULL) &&
              strcmp(m_path, "/api/mind") == 0, "face-ctl mind hit /api/mind");
        free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "canvas", "show", "--mode", "draw",
                         "--title", "Sketch", "--callout", "arrow:10,20:100,200:Look:#ff0000", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl canvas exits 0");
        char m_path[256];
        CHECK(mock_last_http(srv, NULL, 0, m_path, sizeof(m_path), NULL, 0, NULL) &&
              strcmp(m_path, "/api/canvas") == 0, "face-ctl canvas hit /api/canvas");
        free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "desk-look", "--title", "Desk",
                         "--prompt", "Circle part", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl desk-look exits 0");
        char m_path[256];
        CHECK(mock_last_http(srv, NULL, 0, m_path, sizeof(m_path), NULL, 0, NULL) &&
              strcmp(m_path, "/api/desk/look") == 0, "face-ctl desk-look hit /api/desk/look");
        free(out); free(err_s);
    }

    /* 9. synth: valid + >24 notes rejected */
    mock_reset_records(srv);
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "synth", "play", "--motif", "eureka",
                         "--note", "440:120:sine", "--note", "880:150:tri", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl synth valid exits 0");
        CHECK_EQ_INT(srv->synth_post_count, 1, "valid synth sent 1 POST");
        free(out); free(err_s);
    }
    {
        /* Build 25-note JSON array -> MUST be rejected with 0 extra POSTs */
        kag_json_t *arr = kag_json_array();
        for (int i = 0; i < 25; i++) {
            kag_json_t *n = kag_json_object();
            kag_json_obj_set_str(n, "wave", "sine");
            kag_json_obj_set_num(n, "freq", 440.0);
            kag_json_obj_set_int(n, "ms", 100);
            kag_json_arr_push(arr, n);
        }
        char *njson = kag_json_stringify(arr);
        kag_json_free(arr);
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "synth", "play", "--notes-json", njson, NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "R2-M28-L2 face-ctl synth rejects >24 notes");
        CHECK_EQ_INT(srv->synth_post_count, 1, "rejected >24 notes made 0 HTTP requests");
        free(njson); free(out); free(err_s);
    }

    /* 10. sense & world */
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "sense", "--room-sync", "on",
                         "--acoustic", "off", "--gestures", "on",
                         "--auto-pause-on-palm", "on", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl sense exits 0");
        char m_path[256];
        CHECK(mock_last_http(srv, NULL, 0, m_path, sizeof(m_path), NULL, 0, NULL) &&
              strcmp(m_path, "/api/sense") == 0, "face-ctl sense hit /api/sense");
        free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "world", "--active", "on",
                         "--idle-mode", "world", "--scene", "cosmos", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl world exits 0");
        char m_path[256];
        CHECK(mock_last_http(srv, NULL, 0, m_path, sizeof(m_path), NULL, 0, NULL) &&
              strcmp(m_path, "/api/world") == 0, "face-ctl world hit /api/world");
        free(out); free(err_s);
    }

    /* 11. scrapbook: valid + id+all rejected + invalid ID rejected + atomic 0600 download */
    mock_reset_records(srv);
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "scrapbook", "delete",
                         "--id", "card_01", "--all", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "M28-H1 face-ctl scrapbook delete rejects --id + --all");
        free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "scrapbook", "delete",
                         "--id", "", "--all", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "R2-M28-M1 face-ctl scrapbook delete rejects --id \"\" + --all");
        free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "scrapbook", "delete",
                         "--id", "../evil", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "M28-L2 face-ctl scrapbook delete rejects invalid id");
        free(out); free(err_s);
    }
    CHECK_EQ_INT(srv->scrapbook_delete_count, 0,
                 "zero HTTP deletes on rejected scrapbook CLI invocations");

    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "scrapbook", "delete",
                         "--id", "card_01", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0,
              "face-ctl scrapbook delete --id card_01 exits 0");
        CHECK_EQ_INT(srv->scrapbook_delete_count, 1, "valid scrapbook delete hit server once");
        free(out); free(err_s);
    }
    {
        char img_out[128];
        snprintf(img_out, sizeof(img_out), "/tmp/kag-cli-sb-%lu.jpg", (unsigned long)getpid());
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "scrapbook", "img",
                         "--id", "card_01", "--out", img_out, NULL };
        struct stat st;
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              lstat(img_out, &st) == 0 && (st.st_mode & 07777) == 0600,
              "face-ctl scrapbook img writes 0600 JPEG");
        unlink(img_out);
        free(out); free(err_s);
    }

    /* 12. hw */
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "hw", "servo", "--pan", "-20",
                         "--tilt", "15", "--gesture", "nod", "--track-eyes", "on", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl hw servo exits 0");
        char m_path[256];
        char *body = NULL;
        CHECK(mock_last_http(srv, NULL, 0, m_path, sizeof(m_path), NULL, 0, &body) &&
              strcmp(m_path, "/api/hw/servo") == 0 &&
              body && strstr(body, "\"gesture\":\"nod\"") != NULL,
              "face-ctl hw servo hit /api/hw/servo with gesture=nod");
        free(body); free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "hw", "aura", "--mode", "breathe",
                         "--color", "#00ffcc", "--brightness", "128", "--mood-sync", "on", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl hw aura exits 0");
        free(out); free(err_s);
    }
    {
        char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                         "--http-port", hp_s, "hw", "env", NULL };
        CHECK(run_cli(argv, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              out && strstr(out, "24.5") != NULL, "face-ctl hw env exits 0 with temp_c");
        free(out); free(err_s);
    }

    /* 13. photo, screenshot, mic atomic 0600 file writes + extra aliases */
    {
        char ph_out[128], sc_out[128], mc_out[128];
        snprintf(ph_out, sizeof(ph_out), "/tmp/kag-cli-photo-%lu.jpg", (unsigned long)getpid());
        snprintf(sc_out, sizeof(sc_out), "/tmp/kag-cli-scr-%lu.jpg", (unsigned long)getpid());
        snprintf(mc_out, sizeof(mc_out), "/tmp/kag-cli-mic-%lu.wav", (unsigned long)getpid());
        struct stat st;

        char *a1[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                       "--http-port", hp_s, "photo", "--out", ph_out, NULL };
        CHECK(run_cli(a1, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              lstat(ph_out, &st) == 0 && (st.st_mode & 07777) == 0600,
              "face-ctl photo writes 0600 JPEG");
        free(out); free(err_s);

        char *a2[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                       "--http-port", hp_s, "screenshot", "--out", sc_out, NULL };
        CHECK(run_cli(a2, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              lstat(sc_out, &st) == 0 && (st.st_mode & 07777) == 0600,
              "face-ctl screenshot writes 0600 JPEG");
        free(out); free(err_s);

        char *a3[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                       "--http-port", hp_s, "mic", "--ms", "200", "--out", mc_out, NULL };
        CHECK(run_cli(a3, NULL, &out, &err_s, &rc) == 0 && rc == 0 &&
              lstat(mc_out, &st) == 0 && (st.st_mode & 07777) == 0600,
              "face-ctl mic writes 0600 WAV");
        free(out); free(err_s);

        unlink(ph_out);
        unlink(sc_out);
        unlink(mc_out);
    }

    /* 14. Additional commands: info, show --raw, stopspeak, cleartext, clearmedia, pack get, display, auth, face-mcp --help */
    {
        char *a_info[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s, "info", NULL };
        CHECK(run_cli(a_info, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl info exits 0");
        free(out); free(err_s);

        char img_in[128];
        snprintf(img_in, sizeof(img_in), "/tmp/kag-cli-show-%lu.jpg", (unsigned long)getpid());
        char ferr[128];
        CHECK(kag_write_file_atomic(img_in, KAG_MINIMAL_JPEG, KAG_MINIMAL_JPEG_LEN, true, ferr, sizeof(ferr)) == 0,
              "wrote temp JPEG for face-ctl show");
        char *a_show[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s,
                           "--token", (char *)tok, "show", img_in, "--raw",
                           "--duration", "4000", "--caption", "Demo", "--pip",
                           "--after-face", "happy", "--after-say", "Done", "--quality", "75", NULL };
        CHECK(run_cli(a_show, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl show --raw exits 0");
        char m_path[256], m_auth[256];
        CHECK(mock_last_http(srv, NULL, 0, m_path, sizeof(m_path), m_auth, sizeof(m_auth), NULL) &&
              strstr(m_path, "/api/media?") != NULL &&
              strstr(m_path, "ms=4000") != NULL &&
              strstr(m_path, "pip=1") != NULL &&
              strstr(m_path, "after_face=happy") != NULL &&
              strstr(m_auth, tok) != NULL,
              "face-ctl show forwarded duration, pip, after-face, and Bearer token");
        unlink(img_in);
        free(out); free(err_s);

        char *a_ss[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s, "stopspeak", NULL };
        CHECK(run_cli(a_ss, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl stopspeak exits 0");
        free(out); free(err_s);

        char *a_ct[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s, "cleartext", NULL };
        CHECK(run_cli(a_ct, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl cleartext exits 0");
        free(out); free(err_s);

        char *a_cm[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s, "clearmedia", NULL };
        CHECK(run_cli(a_cm, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl clearmedia exits 0");
        free(out); free(err_s);

        char *a_pk[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s, "pack", "get", NULL };
        CHECK(run_cli(a_pk, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl pack get exits 0");
        free(out); free(err_s);

        char *a_dp[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s, "display", NULL };
        CHECK(run_cli(a_dp, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl display exits 0");
        free(out); free(err_s);

        char *a_au[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s, "--http-port", hp_s, "auth", "status", NULL };
        CHECK(run_cli(a_au, NULL, &out, &err_s, &rc) == 0 && rc == 0, "face-ctl auth status exits 0");
        free(out); free(err_s);
    }

    /* 15. events stream + clean SIGTERM exit */
    {
        pthread_mutex_lock(&srv->lock);
        srv->send_tcp_event_on_connect = 1;
        pthread_mutex_unlock(&srv->lock);

        int pfd[2];
        CHECK(pipe(pfd) == 0, "pipe for events SIGTERM test");
        pid_t ep = fork();
        if (ep == 0) {
            dup2(pfd[1], STDOUT_FILENO);
            close(pfd[0]); close(pfd[1]);
            char *argv[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                             "--http-port", hp_s, "--tcp", "--token", (char *)tok,
                             "events", NULL };
            execv(ctl_bin, argv);
            _exit(127);
        }
        close(pfd[1]);
        char ev_buf[512] = {0};
        struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
        ssize_t got = 0;
        if (poll(&pf, 1, 2000) > 0) {
            got = read(pfd[0], ev_buf, sizeof(ev_buf) - 1);
        }
        kill(ep, SIGTERM);
        int st = 0;
        (void)waitpid(ep, &st, 0);
        close(pfd[0]);

        pthread_mutex_lock(&srv->lock);
        srv->send_tcp_event_on_connect = 0;
        pthread_mutex_unlock(&srv->lock);

        CHECK(got > 0 && strstr(ev_buf, "\"event\":\"touch\"") != NULL,
              "face-ctl events received authenticated TCP touch event");
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
              "face-ctl events exited cleanly (0) on SIGTERM");
    }

    /* Phase 3c: P2-04 overflow timeout & P2-11 hw config nested type validation */
    {
        char *argv1[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                          "--http-port", hp_s, "--timeout", "1e30", "stats", NULL };
        CHECK(run_cli(argv1, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "P2-04 face-ctl rejects overflow --timeout 1e30");
        free(out); free(err_s);

        char *argv2[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                          "--http-port", hp_s, "hw", "config",
                          "--config-json", "{\"pan_gpio\":\"bad\"}", NULL };
        CHECK(run_cli(argv2, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "P2-11 face-ctl hw config rejects non-int pan_gpio");
        free(out); free(err_s);

        char *argv3[] = { (char *)ctl_bin, "--host", "127.0.0.1", "--port", tp_s,
                          "--http-port", hp_s, "hw", "config",
                          "--config-json", "{\"servo_enabled\":\"yes\"}", NULL };
        CHECK(run_cli(argv3, NULL, &out, &err_s, &rc) == 0 && rc != 0,
              "P2-11 face-ctl hw config rejects non-bool servo_enabled");
        free(out); free(err_s);
    }
}

/* ============================================================================
 * Binary Locator & Main
 * ============================================================================ */

static bool file_is_exec(const char *path) {
    return path && access(path, X_OK) == 0;
}

static void resolve_bin_path(const char *argv0, const char *override, const char *name,
                             char *out, size_t cap) {
    if (override && file_is_exec(override)) {
        snprintf(out, cap, "%s", override);
        return;
    }
    const char *bin_dir = getenv("KAG_BIN_DIR");
    if (bin_dir && bin_dir[0]) {
        snprintf(out, cap, "%s/%s", bin_dir, name);
        if (file_is_exec(out)) return;
    }
    if (argv0) {
        const char *slash = strrchr(argv0, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - argv0);
            if (dlen + strlen(name) + 2 < cap) {
                snprintf(out, cap, "%.*s/%s", (int)dlen, argv0, name);
                if (file_is_exec(out)) return;
            }
        }
    }
    snprintf(out, cap, "tools/bin/%s", name);
}

/* ============================================================================
 * Part 1b: face-mcp Persistent HTTP Keep-Alive Reuse & Reconnect Suite
 * ============================================================================ */

typedef struct {
    int        listen_fd;
    atomic_int stop;
    atomic_int accept_count;
    atomic_int req_count;
} mcp_ka_srv_t;

static void *mcp_ka_srv_thread(void *arg) {
    mcp_ka_srv_t *s = (mcp_ka_srv_t *)arg;
    while (!atomic_load(&s->stop)) {
        struct pollfd lp = { s->listen_fd, POLLIN, 0 };
        if (poll(&lp, 1, 30) <= 0) continue;
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        atomic_fetch_add(&s->accept_count, 1);

        kag_buf_t rx;
        kag_buf_init(&rx);
        while (!atomic_load(&s->stop)) {
            uint8_t tmp[4096];
            size_t hdr_end = 0;
            bool got_hdr = false;
            while (!atomic_load(&s->stop)) {
                for (size_t i = 0; i + 4 <= rx.len; i++) {
                    if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) {
                        hdr_end = i;
                        got_hdr = true;
                        break;
                    }
                }
                if (got_hdr) break;
                struct pollfd cp = { cfd, POLLIN, 0 };
                int pr = poll(&cp, 1, 50);
                if (pr == 0) continue;
                if (pr < 0) break;
                ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
                if (r <= 0) break;
                if (kag_buf_append(&rx, tmp, (size_t)r) != 0) break;
            }
            if (!got_hdr) break;

            char *hdr = (char *)malloc(hdr_end + 1);
            if (!hdr) break;
            memcpy(hdr, rx.data, hdr_end);
            hdr[hdr_end] = '\0';

            size_t cl = 0;
            const char *clp = strstr(hdr, "Content-Length:");
            if (!clp) clp = strstr(hdr, "content-length:");
            if (clp) cl = (size_t)strtoull(clp + 15, NULL, 10);

            size_t total_req = hdr_end + 4 + cl;
            while (rx.len < total_req && !atomic_load(&s->stop)) {
                struct pollfd cp = { cfd, POLLIN, 0 };
                if (poll(&cp, 1, 100) <= 0) break;
                ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
                if (r <= 0) break;
                if (kag_buf_append(&rx, tmp, (size_t)r) != 0) break;
            }
            if (rx.len < total_req) {
                free(hdr);
                break;
            }
            kag_buf_consume(&rx, total_req);

            int req_n = atomic_fetch_add(&s->req_count, 1) + 1;
            /* Req 1..5: keep-alive; Req 6 (/api/sense): Connection: close;
             * Req 7 (/api/synth): advertise keep-alive then drop idle socket;
             * Req 8 (/api/prompt): keep-alive on fresh reconnected socket. */
            bool send_close = (strstr(hdr, "GET /api/sense ") != NULL);
            bool drop_idle  = (strstr(hdr, "GET /api/synth ") != NULL);
            free(hdr);

            char body[128];
            snprintf(body, sizeof(body), "{\"ok\":true,\"req\":%d}", req_n);
            char resp[512];
            int rl = snprintf(resp, sizeof(resp),
                              "HTTP/1.1 200 OK\r\n"
                              "Content-Type: application/json\r\n"
                              "Content-Length: %zu\r\n"
                              "Connection: %s\r\n\r\n%s",
                              strlen(body), send_close ? "close" : "keep-alive", body);
            (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
            if (send_close || drop_idle) break;
        }
        kag_buf_free(&rx);
        close(cfd);
    }
    return NULL;
}

static void test_mcp_http_keepalive(const char *mcp_bin, uint16_t tcp_port) {
    printf("[test] face-mcp persistent HTTP keep-alive reuse & reconnect...\n");
    uint16_t ka_port = 0;
    int lfd = make_listen_sock(&ka_port);
    CHECK(lfd >= 0, "bound face-mcp keep-alive HTTP mock on port %u", (unsigned int)ka_port);

    mcp_ka_srv_t ks;
    memset(&ks, 0, sizeof(ks));
    ks.listen_fd = lfd;
    atomic_init(&ks.stop, 0);
    atomic_init(&ks.accept_count, 0);
    atomic_init(&ks.req_count, 0);
    pthread_t thr;
    pthread_create(&thr, NULL, mcp_ka_srv_thread, &ks);

    mcp_proc_t p;
    CHECK(mcp_spawn(&p, mcp_bin, tcp_port, ka_port, "mcp-ka-tok") == 0,
          "spawned face-mcp for keep-alive test");

    /* 5 consecutive HTTP-backed MCP tool calls MUST reuse 1 TCP connection */
    const char *five_calls[5] = {
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"face_display_stream\",\"arguments\":{\"action\":\"status\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"face_hw\",\"arguments\":{\"action\":\"env\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"face_widget\",\"arguments\":{\"action\":\"status\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"face_mind\",\"arguments\":{\"action\":\"status\"}}}",
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"face_world\",\"arguments\":{}}}",
    };
    for (int i = 0; i < 5; i++) {
        kag_json_t *r = mcp_rpc(&p, five_calls[i]);
        bool is_err = true;
        kag_json_t *tj = extract_tool_text_json(r, &is_err);
        CHECK(r != NULL && !is_err && tj && kag_json_get_bool(tj, "ok", false) &&
              kag_json_get_int(tj, "req", 0) == i + 1,
              "face-mcp keep-alive call #%d ok", i + 1);
        kag_json_free(tj);
        kag_json_free(r);
    }
    CHECK_EQ_INT(atomic_load(&ks.req_count), 5, "face-mcp served 5 HTTP requests");
    CHECK_EQ_INT(atomic_load(&ks.accept_count), 1,
                 "face-mcp reused 1 TCP connection across 5 consecutive calls (accept_count == 1)");

    /* Call #6 receives Connection: close; Call #7 transparently reconnects (and then server drops idle socket) */
    kag_json_t *r6 = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"face_sense\",\"arguments\":{}}}");
    bool err6 = true;
    kag_json_t *t6 = extract_tool_text_json(r6, &err6);
    CHECK(r6 != NULL && !err6 && t6 && kag_json_get_bool(t6, "ok", false),
          "face-mcp call #6 (Connection: close) ok");
    kag_json_free(t6); kag_json_free(r6);
    CHECK_EQ_INT(atomic_load(&ks.accept_count), 1, "call #6 still on conn #1");

    kag_json_t *r7 = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"face_synth\",\"arguments\":{\"action\":\"status\"}}}");
    bool err7 = true;
    kag_json_t *t7 = extract_tool_text_json(r7, &err7);
    CHECK(r7 != NULL && !err7 && t7 && kag_json_get_bool(t7, "ok", false),
          "face-mcp call #7 reconnected after Connection: close");
    kag_json_free(t7); kag_json_free(r7);
    CHECK_EQ_INT(atomic_load(&ks.accept_count), 2, "call #7 opened conn #2");

    /* Wait for server idle drop FIN, then call #8 MUST transparently reconnect */
    sleep_ms(30);
    kag_json_t *r8 = mcp_rpc(&p, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{\"name\":\"face_prompt\",\"arguments\":{\"action\":\"status\"}}}");
    bool err8 = true;
    kag_json_t *t8 = extract_tool_text_json(r8, &err8);
    CHECK(r8 != NULL && !err8 && t8 && kag_json_get_bool(t8, "ok", false),
          "face-mcp call #8 transparently reconnected after idle socket drop");
    kag_json_free(t8); kag_json_free(r8);
    CHECK_EQ_INT(atomic_load(&ks.accept_count), 3, "call #8 opened conn #3");

    char *mcp_stderr = NULL;
    int exit_rc = mcp_close(&p, &mcp_stderr);
    CHECK_EQ_INT(exit_rc, 0, "face-mcp keep-alive session exited 0 cleanly");
    CHECK(mcp_stderr && mcp_stderr[0] == '\0', "face-mcp keep-alive session had zero stderr: '%s'",
          mcp_stderr ? mcp_stderr : "");
    free(mcp_stderr);

    atomic_store(&ks.stop, 1);
    pthread_join(thr, NULL);
    close(lfd);
}

int main(int argc, char **argv) {
    (void)signal(SIGPIPE, SIG_IGN);

    char ctl_bin[1024], mcp_bin[1024];
    resolve_bin_path(argv[0], argc > 1 ? argv[1] : NULL, "face-ctl", ctl_bin, sizeof(ctl_bin));
    resolve_bin_path(argv[0], argc > 2 ? argv[2] : NULL, "face-mcp", mcp_bin, sizeof(mcp_bin));

    CHECK(file_is_exec(ctl_bin), "located face-ctl binary: %s", ctl_bin);
    CHECK(file_is_exec(mcp_bin), "located face-mcp binary: %s", mcp_bin);
    if (g_failed > 0) return 1;

    mock_server_t srv;
    if (mock_start(&srv) != 0) {
        fprintf(stderr, "FATAL: failed to start loopback mock server\n");
        return 1;
    }
    sleep_ms(30);

    test_face_mcp(mcp_bin, &srv);
    test_mcp_http_keepalive(mcp_bin, srv.tcp_port);
    test_face_ctl(ctl_bin, &srv);

    mock_stop(&srv);

    printf("\n=== test_ctl_mcp summary: %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
