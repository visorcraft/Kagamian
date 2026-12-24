/*
 * kag_net.c — SHA-1, Base64, URL encoding, POSIX TCP, HTTP/1.1, libcurl HTTPS,
 * and RFC 6455 WebSocket with M-3 timeout-safe peek framing & R2-X1 send_lock.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_net.h"
#include "kag_fs.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define KAG_HTTP_DEFAULT_MAX_RESP (16u * 1024u * 1024u)
#define KAG_HTTP_MAX_HDR_BYTES    (64u * 1024u)
#define KAG_WS_MAX_FRAME_BYTES    (16u * 1024u * 1024u)
#define KAG_WS_GUID               "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

static void set_net_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

/* ---------- Buffer helpers ---------- */

void kag_buf_init(kag_buf_t *b) {
    if (!b) return;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void kag_buf_free(kag_buf_t *b) {
    if (!b) return;
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void kag_buf_clear(kag_buf_t *b) {
    if (!b) return;
    b->len = 0;
}

int kag_buf_append(kag_buf_t *b, const void *src, size_t n) {
    if (!b) return -1;
    if (n == 0) return 0;
    if (!src) return -1;
    if (n > SIZE_MAX - b->len) return -1;
    size_t need = b->len + n;
    if (need > b->cap) {
        size_t ncap = b->cap ? b->cap : 256;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2) {
                ncap = need;
                break;
            }
            ncap *= 2;
        }
        uint8_t *p = (uint8_t *)realloc(b->data, ncap);
        if (!p) return -1;
        b->data = p;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return 0;
}

void kag_buf_consume(kag_buf_t *b, size_t n) {
    if (!b || n == 0) return;
    if (n >= b->len) {
        b->len = 0;
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
}

int64_t kag_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* ---------- Pure-C SHA-1 (FIPS 180-4) ---------- */

static inline uint32_t sha1_rol32(uint32_t v, unsigned int bits) {
    return (v << bits) | (v >> (32u - bits));
}

static void sha1_transform(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = sha1_rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];

    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        uint32_t temp = sha1_rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = sha1_rol32(b, 30);
        b = a;
        a = temp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

void kag_sha1(const uint8_t *data, size_t len, uint8_t digest[20]) {
    uint32_t state[5] = {
        0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u
    };
    size_t pos = 0;
    while (len - pos >= 64) {
        sha1_transform(state, data + pos);
        pos += 64;
    }

    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - pos;
    if (rem > 0 && data) memcpy(tail, data + pos, rem);
    tail[rem] = 0x80u;
    size_t total_tail = (rem < 56) ? 64 : 128;

    uint64_t bit_len = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) {
        tail[total_tail - 1 - (size_t)i] = (uint8_t)(bit_len >> (i * 8));
    }
    sha1_transform(state, tail);
    if (total_tail == 128) sha1_transform(state, tail + 64);

    for (int i = 0; i < 5; i++) {
        digest[i * 4]     = (uint8_t)(state[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)(state[i]);
    }
}

/* ---------- Base64 ---------- */

static const char B64_ENC[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *kag_b64_encode(const uint8_t *data, size_t len, size_t *out_len) {
    if (len > (SIZE_MAX / 4) * 3) return NULL;
    size_t olen = ((len + 2) / 3) * 4;
    char *out = (char *)malloc(olen + 1);
    if (!out) return NULL;

    size_t i = 0, j = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)data[i] << 16) |
                     ((uint32_t)data[i + 1] << 8) |
                     ((uint32_t)data[i + 2]);
        out[j++] = B64_ENC[(v >> 18) & 0x3Fu];
        out[j++] = B64_ENC[(v >> 12) & 0x3Fu];
        out[j++] = B64_ENC[(v >> 6) & 0x3Fu];
        out[j++] = B64_ENC[v & 0x3Fu];
        i += 3;
    }
    size_t rem = len - i;
    if (rem == 1) {
        uint32_t v = (uint32_t)data[i] << 16;
        out[j++] = B64_ENC[(v >> 18) & 0x3Fu];
        out[j++] = B64_ENC[(v >> 12) & 0x3Fu];
        out[j++] = '=';
        out[j++] = '=';
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8);
        out[j++] = B64_ENC[(v >> 18) & 0x3Fu];
        out[j++] = B64_ENC[(v >> 12) & 0x3Fu];
        out[j++] = B64_ENC[(v >> 6) & 0x3Fu];
        out[j++] = '=';
    }
    out[j] = '\0';
    if (out_len) *out_len = j;
    return out;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int kag_b64_decode(const char *src, size_t src_len, uint8_t **out_data, size_t *out_len) {
    if (!out_data || !out_len) return -1;
    *out_data = NULL;
    *out_len = 0;
    if (!src && src_len > 0) return -1;

    /* Strip ASCII whitespace while validating length. */
    uint8_t *clean = (uint8_t *)malloc(src_len + 1);
    if (!clean) return -1;
    size_t clen = 0;
    for (size_t i = 0; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        clean[clen++] = c;
    }

    if (clen == 0) {
        free(clean);
        uint8_t *empty = (uint8_t *)malloc(1);
        if (!empty) return -1;
        empty[0] = 0;
        *out_data = empty;
        *out_len = 0;
        return 0;
    }
    if ((clen % 4) != 0) {
        free(clean);
        return -1;
    }

    size_t max_out = (clen / 4) * 3;
    uint8_t *out = (uint8_t *)malloc(max_out + 1);
    if (!out) {
        free(clean);
        return -1;
    }

    size_t o = 0;
    for (size_t i = 0; i < clen; i += 4) {
        unsigned char c0 = clean[i];
        unsigned char c1 = clean[i + 1];
        unsigned char c2 = clean[i + 2];
        unsigned char c3 = clean[i + 3];

        int v0 = b64_val(c0);
        int v1 = b64_val(c1);
        if (v0 < 0 || v1 < 0) {
            free(clean);
            free(out);
            return -1;
        }
        bool is_last = (i + 4 == clen);
        if (c2 == '=') {
            if (!is_last || c3 != '=') {
                free(clean);
                free(out);
                return -1;
            }
            out[o++] = (uint8_t)((v0 << 2) | (v1 >> 4));
        } else if (c3 == '=') {
            int v2 = b64_val(c2);
            if (!is_last || v2 < 0) {
                free(clean);
                free(out);
                return -1;
            }
            out[o++] = (uint8_t)((v0 << 2) | (v1 >> 4));
            out[o++] = (uint8_t)(((v1 & 0x0F) << 4) | (v2 >> 2));
        } else {
            int v2 = b64_val(c2);
            int v3 = b64_val(c3);
            if (v2 < 0 || v3 < 0) {
                free(clean);
                free(out);
                return -1;
            }
            out[o++] = (uint8_t)((v0 << 2) | (v1 >> 4));
            out[o++] = (uint8_t)(((v1 & 0x0F) << 4) | (v2 >> 2));
            out[o++] = (uint8_t)(((v2 & 0x03) << 6) | v3);
        }
    }

    free(clean);
    out[o] = 0;
    *out_data = out;
    *out_len = o;
    return 0;
}

char *kag_url_encode(const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    if (!s) s = "";
    size_t len = strlen(s);
    if (len > (SIZE_MAX - 1) / 3) return NULL;
    char *out = (char *)malloc(len * 3 + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[j++] = (char)c;
        } else {
            out[j++] = '%';
            out[j++] = hex[(c >> 4) & 0x0F];
            out[j++] = hex[c & 0x0F];
        }
    }
    out[j] = '\0';
    return out;
}

/* ---------- Host Resolution (.local fallback via avahi-resolve) ---------- */

static bool ends_with_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s);
    size_t fl = strlen(suffix);
    if (sl < fl) return false;
    for (size_t i = 0; i < fl; i++) {
        if (tolower((unsigned char)s[sl - fl + i]) != tolower((unsigned char)suffix[i])) {
            return false;
        }
    }
    return true;
}

int kag_resolve_host(const char *host, char *ip_out, size_t cap) {
    if (!host || !host[0] || !ip_out || cap < 2) return -1;

    /* Fast path: numeric IPv4 literal. */
    struct in_addr in4;
    if (inet_pton(AF_INET, host, &in4) == 1) {
        if (!inet_ntop(AF_INET, &in4, ip_out, (socklen_t)cap)) return -1;
        return 0;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
        struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
        const char *ok = inet_ntop(AF_INET, &sin->sin_addr, ip_out, (socklen_t)cap);
        freeaddrinfo(res);
        if (ok) return 0;
    } else if (res) {
        freeaddrinfo(res);
    }

    /* Fallback for *.local using avahi-resolve -n -4 -- <host> (no shell). */
    if (ends_with_ci(host, ".local")) {
        int pfd[2];
        if (pipe(pfd) == 0) {
            (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
            (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
            pid_t pid = fork();
            if (pid == 0) {
                close(pfd[0]);
                dup2(pfd[1], STDOUT_FILENO);
                close(pfd[1]);
                int devnull = open("/dev/null", O_RDWR);
                if (devnull >= 0) {
                    dup2(devnull, STDIN_FILENO);
                    dup2(devnull, STDERR_FILENO);
                    close(devnull);
                }
                char *const argv[] = {
                    (char *)"avahi-resolve", (char *)"-n", (char *)"-4",
                    (char *)"--", (char *)host, NULL
                };
                execvp("avahi-resolve", argv);
                _exit(127);
            } else if (pid > 0) {
                close(pfd[1]);
                char outbuf[512];
                size_t got = 0;
                int64_t deadline = kag_monotonic_ms() + 3000;
                while (got + 1 < sizeof(outbuf)) {
                    int64_t rem = deadline - kag_monotonic_ms();
                    if (rem <= 0) break;
                    struct pollfd pf;
                    pf.fd = pfd[0];
                    pf.events = POLLIN;
                    int pr = poll(&pf, 1, (int)rem);
                    if (pr < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (pr == 0) break;
                    ssize_t r = read(pfd[0], outbuf + got, sizeof(outbuf) - 1 - got);
                    if (r < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (r == 0) break;
                    got += (size_t)r;
                }
                close(pfd[0]);
                int status = 0;
                pid_t wr = 0;
                do {
                    wr = waitpid(pid, &status, WNOHANG);
                } while (wr < 0 && errno == EINTR);
                if (wr == 0) {
                    (void)kill(pid, SIGKILL);
                    do {
                        wr = waitpid(pid, &status, 0);
                    } while (wr < 0 && errno == EINTR);
                }
                outbuf[got] = '\0';
                if (wr == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 && got > 0) {
                    /* Output format: "<name>\t<ip>\n" */
                    char *p = outbuf;
                    while (*p && !isspace((unsigned char)*p)) p++;
                    while (*p && isspace((unsigned char)*p)) p++;
                    char *ip_start = p;
                    while (*p && !isspace((unsigned char)*p)) p++;
                    *p = '\0';
                    if (inet_pton(AF_INET, ip_start, &in4) == 1) {
                        if (inet_ntop(AF_INET, &in4, ip_out, (socklen_t)cap)) {
                            return 0;
                        }
                    }
                }
            } else {
                close(pfd[0]);
                close(pfd[1]);
            }
        }
    }

    size_t hlen = strlen(host);
    if (hlen >= cap) hlen = cap - 1;
    memcpy(ip_out, host, hlen);
    ip_out[hlen] = '\0';
    return -1;
}

/* ---------- POSIX TCP Client ---------- */

int kag_tcp_set_timeout(int fd, int timeout_ms) {
    if (fd < 0) return -1;
    struct timeval tv;
    if (timeout_ms <= 0) {
        tv.tv_sec = 0;
        tv.tv_usec = 0;
    } else {
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) return -1;
    return 0;
}

int kag_tcp_connect(const char *host, uint16_t port, int timeout_ms) {
    if (!host || !host[0] || port == 0) return -1;
    if (timeout_ms <= 0) timeout_ms = 15000;

    char ip_str[256];
    (void)kag_resolve_host(host, ip_str, sizeof(ip_str));

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned int)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(ip_str, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        int socktype = ai->ai_socktype;
#ifdef SOCK_CLOEXEC
        socktype |= SOCK_CLOEXEC;
#endif
        int s = socket(ai->ai_family, socktype, ai->ai_protocol);
        if (s < 0) continue;
        (void)fcntl(s, F_SETFD, FD_CLOEXEC);

        int flags = fcntl(s, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(s, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(s, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd pf;
            pf.fd = s;
            pf.events = POLLOUT;
            int pr = poll(&pf, 1, timeout_ms);
            if (pr <= 0) {
                close(s);
                continue;
            }
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
                close(s);
                continue;
            }
            rc = 0;
        }
        if (rc == 0) {
            if (flags >= 0) (void)fcntl(s, F_SETFL, flags);
            int one = 1;
            (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            (void)kag_tcp_set_timeout(s, timeout_ms);
            fd = s;
            break;
        }
        close(s);
    }

    freeaddrinfo(res);
    return fd;
}

int kag_tcp_send_all(int fd, const void *buf, size_t len) {
    if (fd < 0 || (!buf && len > 0)) return KAG_NET_ERR;
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return KAG_NET_TIMEOUT;
            return KAG_NET_ERR;
        }
        if (n == 0) return KAG_NET_CLOSED;
        sent += (size_t)n;
    }
    return KAG_NET_OK;
}

static int recv_once_poll(int fd, uint8_t *dst, size_t cap, int timeout_ms) {
    struct pollfd pf;
    pf.fd = fd;
    pf.events = POLLIN;
    int pr;
    do {
        pr = poll(&pf, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);
    if (pr == 0) return KAG_NET_TIMEOUT;
    if (pr < 0) return KAG_NET_ERR;

    ssize_t r;
    do {
        r = recv(fd, dst, cap, 0);
    } while (r < 0 && errno == EINTR);
    if (r == 0) return KAG_NET_CLOSED;
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return KAG_NET_TIMEOUT;
        return KAG_NET_ERR;
    }
    return (int)r;
}

int kag_tcp_recv_line(int fd, kag_buf_t *rxbuf, char **line_out,
                      size_t *line_len_out, int timeout_ms) {
    if (fd < 0 || !rxbuf || !line_out) return KAG_NET_ERR;
    *line_out = NULL;
    if (line_len_out) *line_len_out = 0;

    int64_t deadline = (timeout_ms >= 0) ? (kag_monotonic_ms() + timeout_ms) : -1;

    while (true) {
        uint8_t *nl = (rxbuf->len > 0) ? (uint8_t *)memchr(rxbuf->data, '\n', rxbuf->len) : NULL;
        if (nl) {
            size_t raw_len = (size_t)(nl - rxbuf->data);
            size_t trim_len = raw_len;
            if (trim_len > 0 && rxbuf->data[trim_len - 1] == '\r') trim_len--;
            char *line = (char *)malloc(trim_len + 1);
            if (!line) return KAG_NET_ERR;
            if (trim_len > 0) memcpy(line, rxbuf->data, trim_len);
            line[trim_len] = '\0';
            kag_buf_consume(rxbuf, raw_len + 1);
            *line_out = line;
            if (line_len_out) *line_len_out = trim_len;
            return KAG_NET_OK;
        }
        if (rxbuf->len > KAG_WS_MAX_FRAME_BYTES) return KAG_NET_ERR;

        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - kag_monotonic_ms();
            if (rem <= 0) return KAG_NET_TIMEOUT;
            wait_ms = (rem > INT_MAX) ? INT_MAX : (int)rem;
        }

        uint8_t tmp[4096];
        int r = recv_once_poll(fd, tmp, sizeof(tmp), wait_ms);
        if (r < 0) return r;
        if (kag_buf_append(rxbuf, tmp, (size_t)r) != 0) return KAG_NET_ERR;
    }
}

/* ---------- HTTP/1.1 Client ---------- */

void kag_http_resp_free(kag_http_resp_t *resp) {
    if (!resp) return;
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
    resp->status = 0;
    resp->content_type[0] = '\0';
    resp->err[0] = '\0';
}

static int ci_starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static uint8_t *find_crlf2(uint8_t *buf, size_t len) {
    if (len < 4) return NULL;
    for (size_t i = 0; i + 4 <= len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static int http_recv_more(int fd, kag_buf_t *rxbuf, int64_t deadline) {
    int wait_ms = -1;
    if (deadline >= 0) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) return KAG_NET_TIMEOUT;
        wait_ms = (rem > INT_MAX) ? INT_MAX : (int)rem;
    }
    uint8_t tmp[8192];
    int r = recv_once_poll(fd, tmp, sizeof(tmp), wait_ms);
    if (r < 0) return r;
    if (kag_buf_append(rxbuf, tmp, (size_t)r) != 0) return KAG_NET_ERR;
    return r;
}

static int http_read_chunked(int fd, kag_buf_t *rxbuf, kag_buf_t *body_out,
                             size_t max_bytes, int64_t deadline) {
    while (true) {
        /* Read chunk size line terminated by \r\n. */
        uint8_t *crlf = NULL;
        while (true) {
            for (size_t i = 0; i + 1 < rxbuf->len; i++) {
                if (rxbuf->data[i] == '\r' && rxbuf->data[i + 1] == '\n') {
                    crlf = rxbuf->data + i;
                    break;
                }
            }
            if (crlf) break;
            if (rxbuf->len > 4096) return KAG_NET_ERR;
            int r = http_recv_more(fd, rxbuf, deadline);
            if (r < 0) return r;
        }
        size_t line_len = (size_t)(crlf - rxbuf->data);
        /* P2-09: Parse chunk-size strictly from rxbuf without 128B silent truncation. */
        size_t p = 0;
        size_t end_size = line_len;
        for (size_t i = 0; i < line_len; i++) {
            if (rxbuf->data[i] == ';') {
                end_size = i;
                break;
            }
        }
        while (p < end_size && (rxbuf->data[p] == ' ' || rxbuf->data[p] == '\t')) p++;
        while (end_size > p && (rxbuf->data[end_size - 1] == ' ' || rxbuf->data[end_size - 1] == '\t')) {
            end_size--;
        }
        if (p >= end_size) return KAG_NET_ERR;

        size_t chunk_sz = 0;
        for (size_t i = p; i < end_size; i++) {
            unsigned char ch = rxbuf->data[i];
            unsigned int d = 0;
            if (ch >= '0' && ch <= '9') d = (unsigned int)(ch - '0');
            else if (ch >= 'a' && ch <= 'f') d = (unsigned int)(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') d = (unsigned int)(ch - 'A' + 10);
            else return KAG_NET_ERR;
            if (chunk_sz > (SIZE_MAX - d) / 16u) return KAG_NET_ERR;
            chunk_sz = chunk_sz * 16u + d;
        }
        kag_buf_consume(rxbuf, line_len + 2);

        if (chunk_sz == 0) {
            /* Consume trailing headers until empty line \r\n (bounded & EOF-strict). */
            size_t trailer_bytes = 0;
            const size_t max_trailer_bytes = 16384u;
            while (true) {
                uint8_t *nl = NULL;
                for (size_t i = 0; i + 1 < rxbuf->len; i++) {
                    if (rxbuf->data[i] == '\r' && rxbuf->data[i + 1] == '\n') {
                        nl = rxbuf->data + i;
                        break;
                    }
                }
                if (nl) {
                    size_t tlen = (size_t)(nl - rxbuf->data);
                    /* R2-13: Account for the +2 CRLF bytes BEFORE adding so
                     * trailer_bytes can never exceed max_trailer_bytes and underflow. */
                    if (max_trailer_bytes - trailer_bytes < 2u ||
                        tlen > max_trailer_bytes - trailer_bytes - 2u) {
                        return KAG_NET_ERR;
                    }
                    trailer_bytes += tlen + 2u;
                    kag_buf_consume(rxbuf, tlen + 2u);
                    if (tlen == 0) return KAG_NET_OK;
                    continue;
                }
                if (rxbuf->len > max_trailer_bytes - trailer_bytes) return KAG_NET_ERR;
                int r = http_recv_more(fd, rxbuf, deadline);
                if (r == KAG_NET_CLOSED) return KAG_NET_ERR;
                if (r < 0) return r;
            }
        }

        if (chunk_sz > max_bytes || body_out->len > max_bytes - chunk_sz) {
            return KAG_NET_ERR;
        }

        size_t need = chunk_sz + 2u; /* data + trailing \r\n */
        while (rxbuf->len < need) {
            int r = http_recv_more(fd, rxbuf, deadline);
            if (r < 0) return r;
        }
        if (rxbuf->data[chunk_sz] != '\r' || rxbuf->data[chunk_sz + 1] != '\n') {
            return KAG_NET_ERR;
        }
        if (kag_buf_append(body_out, rxbuf->data, chunk_sz) != 0) {
            return KAG_NET_ERR;
        }
        kag_buf_consume(rxbuf, need);
    }
}

static bool http_valid_header_value(const char *s) {
    if (!s) return true;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == 0x7fu || (*p < 0x20u && *p != '\t')) {
            return false;
        }
    }
    return true;
}

static bool http_valid_token_no_space(const char *s) {
    if (!s || !s[0]) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= 0x20u || *p >= 0x7fu) return false;
    }
    return true;
}

static bool http_valid_header_name(const char *s) {
    if (!s || !s[0]) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= 0x20u || *p >= 0x7fu || *p == ':') return false;
    }
    return true;
}

static int buf_append_cstr(kag_buf_t *b, const char *s) {
    return kag_buf_append(b, s, strlen(s));
}

static bool http_header_has_token_ci(const char *val, const char *tok) {
    if (!val || !tok || !tok[0]) return false;
    size_t tlen = strlen(tok);
    const char *p = val;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == tlen) {
            bool eq = true;
            for (size_t i = 0; i < tlen; i++) {
                if (tolower((unsigned char)start[i]) != tolower((unsigned char)tok[i])) {
                    eq = false;
                    break;
                }
            }
            if (eq) return true;
        }
        if (*p == ',') p++;
    }
    return false;
}

static bool http_parse_strict_cl(const char *val, size_t *out) {
    if (!val || !out) return false;
    while (*val == ' ' || *val == '\t') val++;
    const char *end = val + strlen(val);
    while (end > val && (end[-1] == ' ' || end[-1] == '\t')) end--;
    if (val >= end) return false;
    size_t acc = 0;
    for (const char *p = val; p < end; p++) {
        if (*p < '0' || *p > '9') return false;
        unsigned int d = (unsigned int)(*p - '0');
        if (acc > (SIZE_MAX - d) / 10u) return false;
        acc = acc * 10u + d;
    }
    *out = acc;
    return true;
}

static bool http_parse_status_line(const char *hline, int *status_out) {
    if (!hline || !status_out || strncmp(hline, "HTTP/", 5) != 0) return false;
    const char *sp = strchr(hline, ' ');
    if (!sp) return false;
    while (*sp == ' ') sp++;
    if (!isdigit((unsigned char)sp[0]) || !isdigit((unsigned char)sp[1]) ||
        !isdigit((unsigned char)sp[2]) ||
        (sp[3] != '\0' && sp[3] != ' ' && sp[3] != '\t')) {
        return false;
    }
    int code = (sp[0] - '0') * 100 + (sp[1] - '0') * 10 + (sp[2] - '0');
    if (code < 100 || code > 599) return false;
    *status_out = code;
    return true;
}

/* R2-09: Strict comma-separated Transfer-Encoding parser.
 * Only supports "chunked" as the sole/final coding; rejects unknown/extra/duplicate codings. */
static bool http_parse_transfer_encoding(const char *val, bool *chunked_seen) {
    if (!val || !chunked_seen) return false;
    int tokens = 0;
    const char *p = val;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        size_t len = (size_t)(end - start);
        if (len == 0) continue;
        tokens++;
        if (len == 7 &&
            tolower((unsigned char)start[0]) == 'c' &&
            tolower((unsigned char)start[1]) == 'h' &&
            tolower((unsigned char)start[2]) == 'u' &&
            tolower((unsigned char)start[3]) == 'n' &&
            tolower((unsigned char)start[4]) == 'k' &&
            tolower((unsigned char)start[5]) == 'e' &&
            tolower((unsigned char)start[6]) == 'd') {
            if (*chunked_seen) return false; /* duplicate chunked */
            *chunked_seen = true;
        } else {
            return false; /* unsupported or invalid transfer coding */
        }
    }
    return tokens > 0;
}

/* R2-14: Validate HTTP request fields BEFORE opening any TCP socket. */
static int http_validate_req(const kag_http_req_t *req, char *err, size_t err_cap) {
    if (!req || !req->host || !req->host[0]) {
        set_net_err(err, err_cap, "missing HTTP host");
        return -1;
    }
    const char *method = (req->method && req->method[0]) ? req->method : "GET";
    const char *path = (req->path && req->path[0]) ? req->path : "/";
    if (!http_valid_token_no_space(method) ||
        !http_valid_token_no_space(path) ||
        !http_valid_token_no_space(req->host) ||
        !http_valid_header_value(req->token) ||
        !http_valid_header_value(req->content_type)) {
        set_net_err(err, err_cap, "invalid control character in HTTP request");
        return -1;
    }
    for (size_t i = 0; i < req->header_count; i++) {
        if (!req->headers || !req->headers[i].name || !req->headers[i].value) continue;
        if (!http_valid_header_name(req->headers[i].name) ||
            !http_valid_header_value(req->headers[i].value)) {
            set_net_err(err, err_cap, "invalid control character in HTTP header");
            return -1;
        }
    }
    return 0;
}

static int http_execute_on_fd(int fd, kag_buf_t *rxbuf, const kag_http_req_t *req,
                              bool keep_alive, bool *peer_close_out,
                              kag_http_resp_t *resp) {
    memset(resp, 0, sizeof(*resp));
    if (peer_close_out) *peer_close_out = !keep_alive;

    const char *method = (req->method && req->method[0]) ? req->method : "GET";
    const char *path = (req->path && req->path[0]) ? req->path : "/";
    uint16_t port = req->port ? req->port : 80;
    int timeout_ms = req->timeout_ms > 0 ? req->timeout_ms : 15000;
    size_t max_resp = req->max_resp_bytes ? req->max_resp_bytes : KAG_HTTP_DEFAULT_MAX_RESP;
    size_t content_len = req->use_body_fd ? req->body_fd_len : req->body_len;

    if (http_validate_req(req, resp->err, sizeof(resp->err)) != 0) {
        return -1;
    }

    /* P2-10: Build request line and headers dynamically (no 1024B path cap). */
    kag_buf_t hdr;
    kag_buf_init(&hdr);
    char numbuf[64];
    int ok = 0;
    ok |= buf_append_cstr(&hdr, method);
    ok |= buf_append_cstr(&hdr, " ");
    ok |= buf_append_cstr(&hdr, path);
    ok |= buf_append_cstr(&hdr, " HTTP/1.1\r\nHost: ");
    ok |= buf_append_cstr(&hdr, req->host);
    if (port != 80) {
        snprintf(numbuf, sizeof(numbuf), ":%u", (unsigned int)port);
        ok |= buf_append_cstr(&hdr, numbuf);
    }
    ok |= buf_append_cstr(&hdr, "\r\n");
    ok |= buf_append_cstr(&hdr, keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n");

    if (req->token && req->token[0]) {
        ok |= buf_append_cstr(&hdr, "Authorization: Bearer ");
        ok |= buf_append_cstr(&hdr, req->token);
        ok |= buf_append_cstr(&hdr, "\r\n");
    }

    if (req->content_type && req->content_type[0]) {
        ok |= buf_append_cstr(&hdr, "Content-Type: ");
        ok |= buf_append_cstr(&hdr, req->content_type);
        ok |= buf_append_cstr(&hdr, "\r\n");
    }

    bool has_body_method = (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0 ||
                            strcmp(method, "PATCH") == 0);
    if (content_len > 0 || has_body_method) {
        snprintf(numbuf, sizeof(numbuf), "Content-Length: %zu\r\n", content_len);
        ok |= buf_append_cstr(&hdr, numbuf);
    }

    for (size_t i = 0; i < req->header_count; i++) {
        if (!req->headers || !req->headers[i].name || !req->headers[i].value) continue;
        ok |= buf_append_cstr(&hdr, req->headers[i].name);
        ok |= buf_append_cstr(&hdr, ": ");
        ok |= buf_append_cstr(&hdr, req->headers[i].value);
        ok |= buf_append_cstr(&hdr, "\r\n");
    }

    ok |= buf_append_cstr(&hdr, "\r\n");
    if (ok != 0) {
        kag_buf_free(&hdr);
        set_net_err(resp->err, sizeof(resp->err), "out of memory");
        return -1;
    }

    int sr = kag_tcp_send_all(fd, hdr.data, hdr.len);
    kag_buf_free(&hdr);
    if (sr != KAG_NET_OK) {
        set_net_err(resp->err, sizeof(resp->err),
                    (sr == KAG_NET_TIMEOUT) ? "HTTP header send timed out"
                                            : "failed sending HTTP headers");
        return -1;
    }

    /* Send request body (in-memory or streamed from body_fd). */
    if (req->use_body_fd) {
        size_t rem = req->body_fd_len;
        uint8_t chunk[32768];
        while (rem > 0) {
            size_t want = rem < sizeof(chunk) ? rem : sizeof(chunk);
            ssize_t r = read(req->body_fd, chunk, want);
            if (r < 0) {
                if (errno == EINTR) continue;
                set_net_err(resp->err, sizeof(resp->err), "body_fd read error: %s", strerror(errno));
                return -1;
            }
            if (r == 0) {
                set_net_err(resp->err, sizeof(resp->err), "unexpected EOF on body_fd");
                return -1;
            }
            int bsr = kag_tcp_send_all(fd, chunk, (size_t)r);
            if (bsr != KAG_NET_OK) {
                set_net_err(resp->err, sizeof(resp->err),
                            (bsr == KAG_NET_TIMEOUT) ? "HTTP body send timed out"
                                                     : "failed streaming HTTP body");
                return -1;
            }
            rem -= (size_t)r;
        }
    } else if (req->body && req->body_len > 0) {
        int bsr = kag_tcp_send_all(fd, req->body, req->body_len);
        if (bsr != KAG_NET_OK) {
            set_net_err(resp->err, sizeof(resp->err),
                        (bsr == KAG_NET_TIMEOUT) ? "HTTP body send timed out"
                                                 : "failed sending HTTP body");
            return -1;
        }
    }

    /* Read response headers (R2-08: skip 1xx interim responses other than 101
     * under the same deadline so keep-alive streams stay synchronized). */
    int64_t deadline = kag_monotonic_ms() + timeout_ms;
    bool has_cl = false;
    size_t cl_val = 0;
    bool is_chunked = false;
    bool peer_close = !keep_alive;
    int interim_count = 0;

    for (;;) {
        has_cl = false;
        cl_val = 0;
        is_chunked = false;
        peer_close = !keep_alive;
        resp->status = 0;
        resp->content_type[0] = '\0';

        uint8_t *hdr_end = NULL;
        while ((hdr_end = find_crlf2(rxbuf->data, rxbuf->len)) == NULL) {
            if (rxbuf->len > KAG_HTTP_MAX_HDR_BYTES) {
                set_net_err(resp->err, sizeof(resp->err), "HTTP response headers too large");
                return -1;
            }
            int r = http_recv_more(fd, rxbuf, deadline);
            if (r == KAG_NET_TIMEOUT) {
                set_net_err(resp->err, sizeof(resp->err), "HTTP response timed out");
                return -1;
            }
            if (r < 0) {
                set_net_err(resp->err, sizeof(resp->err), "HTTP connection closed during headers");
                return -1;
            }
        }

        size_t hdr_len = (size_t)(hdr_end - rxbuf->data);
        char *hdr_str = (char *)malloc(hdr_len + 1);
        if (!hdr_str) {
            set_net_err(resp->err, sizeof(resp->err), "out of memory");
            return -1;
        }
        memcpy(hdr_str, rxbuf->data, hdr_len);
        hdr_str[hdr_len] = '\0';
        kag_buf_consume(rxbuf, hdr_len + 4);

        char *saveptr = NULL;
        char *hline = strtok_r(hdr_str, "\r\n", &saveptr);
        int parsed_status = 0;
        if (!http_parse_status_line(hline, &parsed_status)) {
            free(hdr_str);
            set_net_err(resp->err, sizeof(resp->err), "malformed HTTP status line");
            return -1;
        }
        resp->status = parsed_status;

        while ((hline = strtok_r(NULL, "\r\n", &saveptr)) != NULL) {
            char *colon = strchr(hline, ':');
            if (!colon) continue;
            char *val = colon + 1;
            while (*val == ' ' || *val == '\t') val++;
            if (ci_starts_with(hline, "content-length:")) {
                size_t v = 0;
                if (!http_parse_strict_cl(val, &v)) {
                    free(hdr_str);
                    set_net_err(resp->err, sizeof(resp->err), "malformed Content-Length header");
                    return -1;
                }
                if (has_cl && v != cl_val) {
                    free(hdr_str);
                    set_net_err(resp->err, sizeof(resp->err), "conflicting duplicate Content-Length headers");
                    return -1;
                }
                has_cl = true;
                cl_val = v;
            } else if (ci_starts_with(hline, "transfer-encoding:")) {
                if (!http_parse_transfer_encoding(val, &is_chunked)) {
                    free(hdr_str);
                    set_net_err(resp->err, sizeof(resp->err), "unsupported or malformed Transfer-Encoding");
                    return -1;
                }
            } else if (ci_starts_with(hline, "content-type:")) {
                size_t vl = strlen(val);
                if (vl >= sizeof(resp->content_type)) vl = sizeof(resp->content_type) - 1;
                memcpy(resp->content_type, val, vl);
                resp->content_type[vl] = '\0';
            } else if (ci_starts_with(hline, "connection:")) {
                if (http_header_has_token_ci(val, "close")) peer_close = true;
                else if (http_header_has_token_ci(val, "keep-alive")) peer_close = false;
            }
        }
        free(hdr_str);

        /* R2-08: Consume 1xx interim responses (100 Continue, 103 Early Hints, etc.). */
        if (resp->status >= 100 && resp->status < 200 && resp->status != 101) {
            if (++interim_count > 8) {
                set_net_err(resp->err, sizeof(resp->err), "too many 1xx interim HTTP responses");
                return -1;
            }
            continue;
        }
        /* R2-09: Reject conflicting Transfer-Encoding + Content-Length (RFC 9112 §6.3). */
        if (is_chunked && has_cl) {
            if (peer_close_out) *peer_close_out = true;
            set_net_err(resp->err, sizeof(resp->err),
                        "conflicting Transfer-Encoding and Content-Length headers");
            return -1;
        }
        break;
    }
    if (peer_close_out) *peer_close_out = peer_close;

    kag_buf_t body;
    kag_buf_init(&body);

    bool no_body = (strcmp(method, "HEAD") == 0 || resp->status == 204 ||
                    resp->status == 304 || (resp->status >= 100 && resp->status < 200));
    if (!no_body) {
        if (is_chunked) {
            int cr = http_read_chunked(fd, rxbuf, &body, max_resp, deadline);
            if (cr != KAG_NET_OK) {
                kag_buf_free(&body);
                set_net_err(resp->err, sizeof(resp->err), "chunked HTTP body decode failed");
                return -1;
            }
        } else if (has_cl) {
            if (cl_val > max_resp) {
                kag_buf_free(&body);
                set_net_err(resp->err, sizeof(resp->err),
                            "HTTP body (%zu bytes) exceeds limit (%zu)", cl_val, max_resp);
                return -1;
            }
            while (rxbuf->len < cl_val) {
                int r = http_recv_more(fd, rxbuf, deadline);
                if (r == KAG_NET_TIMEOUT) {
                    kag_buf_free(&body);
                    set_net_err(resp->err, sizeof(resp->err), "HTTP body timed out");
                    return -1;
                }
                if (r < 0) {
                    kag_buf_free(&body);
                    set_net_err(resp->err, sizeof(resp->err), "HTTP connection closed mid-body");
                    return -1;
                }
            }
            if (cl_val > 0) {
                if (kag_buf_append(&body, rxbuf->data, cl_val) != 0) {
                    kag_buf_free(&body);
                    set_net_err(resp->err, sizeof(resp->err), "out of memory");
                    return -1;
                }
                kag_buf_consume(rxbuf, cl_val);
            }
        } else {
            /* Read until EOF. */
            if (peer_close_out) *peer_close_out = true;
            if (rxbuf->len > 0) {
                if (rxbuf->len > max_resp || kag_buf_append(&body, rxbuf->data, rxbuf->len) != 0) {
                    kag_buf_free(&body);
                    set_net_err(resp->err, sizeof(resp->err), "HTTP body exceeds limit");
                    return -1;
                }
                kag_buf_clear(rxbuf);
            }
            while (true) {
                int r = http_recv_more(fd, rxbuf, deadline);
                if (r == KAG_NET_CLOSED) break;
                if (r < 0) {
                    kag_buf_free(&body);
                    set_net_err(resp->err, sizeof(resp->err), "HTTP body read error/timeout");
                    return -1;
                }
                if (body.len + rxbuf->len > max_resp) {
                    kag_buf_free(&body);
                    set_net_err(resp->err, sizeof(resp->err), "HTTP body exceeds limit");
                    return -1;
                }
                if (kag_buf_append(&body, rxbuf->data, rxbuf->len) != 0) {
                    kag_buf_free(&body);
                    set_net_err(resp->err, sizeof(resp->err), "out of memory");
                    return -1;
                }
                kag_buf_clear(rxbuf);
            }
        }
    }

    /* NUL-terminate response body for caller convenience. */
    size_t blen = body.len;
    uint8_t *out = (uint8_t *)realloc(body.data, blen + 1);
    if (!out) {
        kag_buf_free(&body);
        set_net_err(resp->err, sizeof(resp->err), "out of memory");
        return -1;
    }
    out[blen] = '\0';
    resp->body = out;
    resp->body_len = blen;
    return 0;
}

int kag_http_request(const kag_http_req_t *req, kag_http_resp_t *resp) {
    if (!req || !resp) return -1;
    memset(resp, 0, sizeof(*resp));
    /* R2-14: Validate request fields BEFORE attempting any network connection. */
    if (http_validate_req(req, resp->err, sizeof(resp->err)) != 0) return -1;
    uint16_t port = req->port ? req->port : 80;
    int timeout_ms = req->timeout_ms > 0 ? req->timeout_ms : 15000;

    int fd = kag_tcp_connect(req->host, port, timeout_ms);
    if (fd < 0) {
        set_net_err(resp->err, sizeof(resp->err), "TCP connect to %s:%u failed",
                    req->host, (unsigned int)port);
        return -1;
    }

    kag_buf_t rxbuf;
    kag_buf_init(&rxbuf);
    int rc = http_execute_on_fd(fd, &rxbuf, req, false, NULL, resp);
    kag_buf_free(&rxbuf);
    close(fd);
    return rc;
}

int kag_http_conn_open(kag_http_conn_t *conn, const char *host, uint16_t port, int timeout_ms) {
    if (!conn || !host || !host[0]) return -1;
    memset(conn, 0, sizeof(*conn));
    conn->fd = -1;
    conn->port = port ? port : 80;
    conn->timeout_ms = timeout_ms > 0 ? timeout_ms : 15000;
    size_t hl = strlen(host);
    if (hl >= sizeof(conn->host)) hl = sizeof(conn->host) - 1;
    memcpy(conn->host, host, hl);
    conn->host[hl] = '\0';
    kag_buf_init(&conn->rxbuf);
    conn->fd = kag_tcp_connect(conn->host, conn->port, conn->timeout_ms);
    return conn->fd >= 0 ? 0 : -1;
}

int kag_http_conn_request(kag_http_conn_t *conn, const kag_http_req_t *req, kag_http_resp_t *resp) {
    if (!conn || !req || !resp) return -1;
    memset(resp, 0, sizeof(*resp));
    /* R2-14: Validate request fields BEFORE reconnecting or sending on keep-alive fd. */
    if (http_validate_req(req, resp->err, sizeof(resp->err)) != 0) return -1;
    if (conn->fd < 0) {
        conn->fd = kag_tcp_connect(conn->host, conn->port, conn->timeout_ms);
        kag_buf_clear(&conn->rxbuf);
        if (conn->fd < 0) {
            set_net_err(resp->err, sizeof(resp->err), "HTTP reconnect failed");
            return -1;
        }
    }
    bool peer_close = false;
    int rc = http_execute_on_fd(conn->fd, &conn->rxbuf, req, true, &peer_close, resp);
    if (rc != 0 || peer_close) {
        close(conn->fd);
        conn->fd = -1;
        kag_buf_clear(&conn->rxbuf);
    }
    return rc;
}

void kag_http_conn_close(kag_http_conn_t *conn) {
    if (!conn) return;
    if (conn->fd >= 0) {
        close(conn->fd);
        conn->fd = -1;
    }
    kag_buf_free(&conn->rxbuf);
}

/* ---------- libcurl External HTTPS Helpers ---------- */

static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;

static void init_curl_global(void) {
    (void)curl_global_init(CURL_GLOBAL_DEFAULT);
}

typedef struct {
    kag_buf_t buf;
    size_t    max_bytes;
    bool      overflow;
} curl_sink_t;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    curl_sink_t *sink = (curl_sink_t *)userdata;
    if (nmemb > 0 && size > SIZE_MAX / nmemb) {
        sink->overflow = true;
        return 0;
    }
    size_t bytes = size * nmemb;
    if (sink->max_bytes > 0 && sink->buf.len + bytes > sink->max_bytes) {
        sink->overflow = true;
        return 0;
    }
    if (kag_buf_append(&sink->buf, ptr, bytes) != 0) {
        sink->overflow = true;
        return 0;
    }
    return bytes;
}

static int curl_finish_resp(CURL *curl, CURLcode res, curl_sink_t *sink,
                            const char *errbuf, kag_http_resp_t *resp) {
    if (res != CURLE_OK) {
        kag_buf_free(&sink->buf);
        if (sink->overflow) {
            set_net_err(resp->err, sizeof(resp->err), "response exceeded max_bytes limit");
        } else if (errbuf && errbuf[0]) {
            set_net_err(resp->err, sizeof(resp->err), "curl: %s", errbuf);
        } else {
            set_net_err(resp->err, sizeof(resp->err), "curl: %s", curl_easy_strerror(res));
        }
        return -1;
    }

    long code = 0;
    (void)curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    resp->status = (int)code;

    char *ct = NULL;
    if (curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct) == CURLE_OK && ct) {
        size_t l = strlen(ct);
        if (l >= sizeof(resp->content_type)) l = sizeof(resp->content_type) - 1;
        memcpy(resp->content_type, ct, l);
        resp->content_type[l] = '\0';
    }

    size_t blen = sink->buf.len;
    uint8_t *out = (uint8_t *)realloc(sink->buf.data, blen + 1);
    if (!out) {
        kag_buf_free(&sink->buf);
        set_net_err(resp->err, sizeof(resp->err), "out of memory");
        return -1;
    }
    out[blen] = '\0';
    resp->body = out;
    resp->body_len = blen;
    return 0;
}

static CURL *curl_prepare(const char *url, int timeout_ms, curl_sink_t *sink, char errbuf[CURL_ERROR_SIZE]) {
    pthread_once(&g_curl_once, init_curl_global);
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;
    errbuf[0] = '\0';
    long t_ms = timeout_ms > 0 ? (long)timeout_ms : 30000L;
    long ct_ms = t_ms < 10000L ? t_ms : 10000L;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, t_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, ct_ms);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "kagamian/1.0");
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, sink);
    return curl;
}

int kag_curl_get(const char *url, const char *bearer_token,
                 int timeout_ms, size_t max_bytes, kag_http_resp_t *resp) {
    if (!url || !resp) return -1;
    memset(resp, 0, sizeof(*resp));
    curl_sink_t sink;
    kag_buf_init(&sink.buf);
    sink.max_bytes = max_bytes ? max_bytes : KAG_HTTP_DEFAULT_MAX_RESP;
    sink.overflow = false;

    char errbuf[CURL_ERROR_SIZE];
    CURL *curl = curl_prepare(url, timeout_ms, &sink, errbuf);
    if (!curl) {
        set_net_err(resp->err, sizeof(resp->err), "curl_easy_init failed");
        return -1;
    }

    struct curl_slist *hdrs = NULL;
    if (bearer_token && bearer_token[0]) {
        if (!http_valid_header_value(bearer_token)) {
            curl_easy_cleanup(curl);
            kag_buf_free(&sink.buf);
            set_net_err(resp->err, sizeof(resp->err), "invalid control character in bearer token");
            return -1;
        }
        char auth[2048];
        int an = snprintf(auth, sizeof(auth), "Authorization: Bearer %s", bearer_token);
        if (an < 0 || (size_t)an >= sizeof(auth)) {
            curl_easy_cleanup(curl);
            kag_buf_free(&sink.buf);
            set_net_err(resp->err, sizeof(resp->err), "Authorization header too long");
            return -1;
        }
        hdrs = curl_slist_append(hdrs, auth);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    }

    CURLcode res = curl_easy_perform(curl);
    int rc = curl_finish_resp(curl, res, &sink, errbuf, resp);
    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return rc;
}

int kag_curl_post_json(const char *url, const char *bearer_token,
                       const char *json_body, size_t json_len,
                       int timeout_ms, kag_http_resp_t *resp) {
    if (!url || !resp) return -1;
    memset(resp, 0, sizeof(*resp));
    curl_sink_t sink;
    kag_buf_init(&sink.buf);
    sink.max_bytes = KAG_HTTP_DEFAULT_MAX_RESP;
    sink.overflow = false;

    char errbuf[CURL_ERROR_SIZE];
    CURL *curl = curl_prepare(url, timeout_ms, &sink, errbuf);
    if (!curl) {
        set_net_err(resp->err, sizeof(resp->err), "curl_easy_init failed");
        return -1;
    }

    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    if (bearer_token && bearer_token[0]) {
        if (!http_valid_header_value(bearer_token)) {
            curl_slist_free_all(hdrs);
            curl_easy_cleanup(curl);
            kag_buf_free(&sink.buf);
            set_net_err(resp->err, sizeof(resp->err), "invalid control character in bearer token");
            return -1;
        }
        char auth[2048];
        int an = snprintf(auth, sizeof(auth), "Authorization: Bearer %s", bearer_token);
        if (an < 0 || (size_t)an >= sizeof(auth)) {
            curl_slist_free_all(hdrs);
            curl_easy_cleanup(curl);
            kag_buf_free(&sink.buf);
            set_net_err(resp->err, sizeof(resp->err), "Authorization header too long");
            return -1;
        }
        hdrs = curl_slist_append(hdrs, auth);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body ? json_body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)json_len);

    CURLcode res = curl_easy_perform(curl);
    int rc = curl_finish_resp(curl, res, &sink, errbuf, resp);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return rc;
}

int kag_curl_post_multipart(const char *url, const char *bearer_token,
                            const kag_form_field_t *fields, size_t field_count,
                            const kag_form_file_t *files, size_t file_count,
                            int timeout_ms, kag_http_resp_t *resp) {
    if (!url || !resp) return -1;
    memset(resp, 0, sizeof(*resp));
    curl_sink_t sink;
    kag_buf_init(&sink.buf);
    sink.max_bytes = KAG_HTTP_DEFAULT_MAX_RESP;
    sink.overflow = false;

    char errbuf[CURL_ERROR_SIZE];
    CURL *curl = curl_prepare(url, timeout_ms, &sink, errbuf);
    if (!curl) {
        set_net_err(resp->err, sizeof(resp->err), "curl_easy_init failed");
        return -1;
    }

    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    if (bearer_token && bearer_token[0]) {
        if (!http_valid_header_value(bearer_token)) {
            curl_slist_free_all(hdrs);
            curl_easy_cleanup(curl);
            kag_buf_free(&sink.buf);
            set_net_err(resp->err, sizeof(resp->err), "invalid control character in bearer token");
            return -1;
        }
        char auth[2048];
        int an = snprintf(auth, sizeof(auth), "Authorization: Bearer %s", bearer_token);
        if (an < 0 || (size_t)an >= sizeof(auth)) {
            curl_slist_free_all(hdrs);
            curl_easy_cleanup(curl);
            kag_buf_free(&sink.buf);
            set_net_err(resp->err, sizeof(resp->err), "Authorization header too long");
            return -1;
        }
        hdrs = curl_slist_append(hdrs, auth);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

    curl_mime *mime = curl_mime_init(curl);
    if (!mime) {
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);
        set_net_err(resp->err, sizeof(resp->err), "curl_mime_init failed");
        return -1;
    }

    for (size_t i = 0; i < field_count; i++) {
        if (!fields || !fields[i].name || !fields[i].value || !fields[i].value[0]) continue;
        curl_mimepart *part = curl_mime_addpart(mime);
        curl_mime_name(part, fields[i].name);
        curl_mime_data(part, fields[i].value, CURL_ZERO_TERMINATED);
    }
    for (size_t i = 0; i < file_count; i++) {
        if (!files || !files[i].field_name) continue;
        curl_mimepart *part = curl_mime_addpart(mime);
        curl_mime_name(part, files[i].field_name);
        curl_mime_data(part, (const char *)(files[i].data ? files[i].data : (const uint8_t *)""),
                       files[i].data_len);
        if (files[i].filename) curl_mime_filename(part, files[i].filename);
        if (files[i].content_type) curl_mime_type(part, files[i].content_type);
    }
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);

    CURLcode res = curl_easy_perform(curl);
    int rc = curl_finish_resp(curl, res, &sink, errbuf, resp);
    curl_mime_free(mime);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return rc;
}

/* ---------- RFC 6455 WebSocket Client ---------- */

static int ws_init_mutex(kag_ws_t *ws) {
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) != 0) return -1;
    (void)pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    int rc = pthread_mutex_init(&ws->send_lock, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc == 0) ws->mutex_init = true;
    return rc;
}

int kag_ws_connect(kag_ws_t *ws, const char *host, uint16_t port,
                   const char *path, const char *token, int timeout_ms,
                   char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!ws || !host || !host[0]) {
        set_net_err(err, err_cap, "invalid WebSocket arguments");
        return KAG_NET_ERR;
    }
    memset(ws, 0, sizeof(*ws));
    ws->fd = -1;
    ws->timeout_ms = timeout_ms > 0 ? timeout_ms : 15000;
    kag_buf_init(&ws->rxbuf);
    kag_buf_init(&ws->frag_buf);
    if (ws_init_mutex(ws) != 0) {
        set_net_err(err, err_cap, "mutex init failed");
        return KAG_NET_ERR;
    }

    uint16_t use_port = port ? port : 80;
    const char *base_path = (path && path[0]) ? path : "/ws";

    /* P2-08: Reject CR/LF/CTL header injection in host, path, or token. */
    if (!http_valid_token_no_space(host) ||
        !http_valid_token_no_space(base_path) ||
        !http_valid_header_value(token)) {
        kag_ws_close(ws);
        set_net_err(err, err_cap, "invalid control character in WebSocket request");
        return KAG_NET_ERR;
    }

    /* Build path with ?token= when token provided and not already present. */
    char full_path[1024];
    if (token && token[0] && !strstr(base_path, "token=")) {
        char *enc = kag_url_encode(token);
        if (!enc) {
            kag_ws_close(ws);
            set_net_err(err, err_cap, "out of memory");
            return KAG_NET_ERR;
        }
        char sep = strchr(base_path, '?') ? '&' : '?';
        int n = snprintf(full_path, sizeof(full_path), "%s%ctoken=%s", base_path, sep, enc);
        free(enc);
        if (n < 0 || (size_t)n >= sizeof(full_path)) {
            kag_ws_close(ws);
            set_net_err(err, err_cap, "WebSocket path too long");
            return KAG_NET_ERR;
        }
    } else {
        size_t pl = strlen(base_path);
        if (pl >= sizeof(full_path)) {
            kag_ws_close(ws);
            set_net_err(err, err_cap, "WebSocket path too long");
            return KAG_NET_ERR;
        }
        memcpy(full_path, base_path, pl + 1);
    }

    ws->fd = kag_tcp_connect(host, use_port, ws->timeout_ms);
    if (ws->fd < 0) {
        kag_ws_close(ws);
        set_net_err(err, err_cap, "WebSocket TCP connect to %s:%u failed",
                    host, (unsigned int)use_port);
        return KAG_NET_ERR;
    }

    uint8_t nonce[16];
    if (kag_random_bytes(nonce, sizeof(nonce)) != 0) {
        kag_ws_close(ws);
        set_net_err(err, err_cap, "failed generating WebSocket key");
        return KAG_NET_ERR;
    }
    char *ws_key = kag_b64_encode(nonce, sizeof(nonce), NULL);
    if (!ws_key) {
        kag_ws_close(ws);
        set_net_err(err, err_cap, "out of memory");
        return KAG_NET_ERR;
    }

    char auth_hdr[2048];
    auth_hdr[0] = '\0';
    if (token && token[0]) {
        int an = snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", token);
        if (an < 0 || (size_t)an >= sizeof(auth_hdr)) {
            free(ws_key);
            kag_ws_close(ws);
            set_net_err(err, err_cap, "WebSocket Authorization header too long");
            return KAG_NET_ERR;
        }
    }

    char req_buf[4096];
    int req_len = snprintf(
        req_buf, sizeof(req_buf),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%u\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "%s\r\n",
        full_path, host, (unsigned int)use_port, ws_key, auth_hdr);
    if (req_len < 0 || (size_t)req_len >= sizeof(req_buf)) {
        free(ws_key);
        kag_ws_close(ws);
        set_net_err(err, err_cap, "WebSocket handshake request too large");
        return KAG_NET_ERR;
    }

    if (kag_tcp_send_all(ws->fd, req_buf, (size_t)req_len) != KAG_NET_OK) {
        free(ws_key);
        kag_ws_close(ws);
        set_net_err(err, err_cap, "failed sending WebSocket handshake");
        return KAG_NET_ERR;
    }

    /* Read handshake response, preserving any trailing frame bytes (F41). */
    int64_t deadline = kag_monotonic_ms() + ws->timeout_ms;
    uint8_t *hdr_end = NULL;
    while ((hdr_end = find_crlf2(ws->rxbuf.data, ws->rxbuf.len)) == NULL) {
        if (ws->rxbuf.len > 16384) {
            free(ws_key);
            kag_ws_close(ws);
            set_net_err(err, err_cap, "WebSocket handshake headers too large");
            return KAG_NET_ERR;
        }
        int r = http_recv_more(ws->fd, &ws->rxbuf, deadline);
        if (r == KAG_NET_TIMEOUT) {
            free(ws_key);
            kag_ws_close(ws);
            set_net_err(err, err_cap, "WebSocket handshake timed out");
            return KAG_NET_TIMEOUT;
        }
        if (r < 0) {
            free(ws_key);
            kag_ws_close(ws);
            set_net_err(err, err_cap, "WebSocket handshake closed");
            return KAG_NET_CLOSED;
        }
    }

    size_t hdr_len = (size_t)(hdr_end - ws->rxbuf.data);
    char *hdr_str = (char *)malloc(hdr_len + 1);
    if (!hdr_str) {
        free(ws_key);
        kag_ws_close(ws);
        set_net_err(err, err_cap, "out of memory");
        return KAG_NET_ERR;
    }
    memcpy(hdr_str, ws->rxbuf.data, hdr_len);
    hdr_str[hdr_len] = '\0';
    kag_buf_consume(&ws->rxbuf, hdr_len + 4);

    /* Compute expected Sec-WebSocket-Accept = Base64(SHA1(key + GUID)). */
    char key_guid[128];
    int kg_len = snprintf(key_guid, sizeof(key_guid), "%s%s", ws_key, KAG_WS_GUID);
    free(ws_key);
    uint8_t sha[20];
    kag_sha1((const uint8_t *)key_guid, (size_t)kg_len, sha);
    char *expected_accept = kag_b64_encode(sha, sizeof(sha), NULL);
    if (!expected_accept) {
        free(hdr_str);
        kag_ws_close(ws);
        set_net_err(err, err_cap, "out of memory");
        return KAG_NET_ERR;
    }

    char *saveptr = NULL;
    char *hline = strtok_r(hdr_str, "\r\n", &saveptr);
    int status = 0;
    /* R2-12: Reuse strict 3-digit HTTP status parser (rejects 101xyz). */
    if (!http_parse_status_line(hline, &status) || status != 101) {
        set_net_err(err, err_cap, "WebSocket handshake rejected: %s", hline ? hline : "(empty)");
        free(expected_accept);
        free(hdr_str);
        kag_ws_close(ws);
        return KAG_NET_ERR;
    }

    bool accept_ok = false;
    bool upgrade_ok = false;
    bool conn_ok = false;
    while ((hline = strtok_r(NULL, "\r\n", &saveptr)) != NULL) {
        if (ci_starts_with(hline, "sec-websocket-accept:")) {
            const char *val = hline + strlen("sec-websocket-accept:");
            while (*val == ' ' || *val == '\t') val++;
            size_t vl = strlen(val);
            while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) vl--;
            if (vl == strlen(expected_accept) &&
                memcmp(val, expected_accept, vl) == 0) {
                accept_ok = true;
            }
        } else if (ci_starts_with(hline, "upgrade:")) {
            const char *val = hline + strlen("upgrade:");
            if (http_header_has_token_ci(val, "websocket")) upgrade_ok = true;
        } else if (ci_starts_with(hline, "connection:")) {
            const char *val = hline + strlen("connection:");
            if (http_header_has_token_ci(val, "upgrade")) conn_ok = true;
        }
    }
    free(expected_accept);
    free(hdr_str);

    if (!accept_ok || !upgrade_ok || !conn_ok) {
        set_net_err(err, err_cap, "WebSocket handshake missing/invalid %s",
                    !accept_ok ? "Sec-WebSocket-Accept"
                               : (!upgrade_ok ? "Upgrade: websocket" : "Connection: Upgrade"));
        kag_ws_close(ws);
        return KAG_NET_ERR;
    }

    ws->connected = true;
    return KAG_NET_OK;
}

static int ws_send_locked(kag_ws_t *ws, uint8_t opcode, const uint8_t *payload, size_t len) {
    if (!ws || ws->fd < 0) return KAG_NET_ERR;
    /* P2-07: Validate payload pointer, control-frame 125B limit, and overflow ceiling. */
    if (len > 0 && !payload) return KAG_NET_ERR;
    if ((opcode & 0x0Fu) >= 0x8u && len > 125u) return KAG_NET_ERR;
    if (len > KAG_WS_MAX_FRAME_BYTES || len > SIZE_MAX - 14u) return KAG_NET_ERR;

    uint8_t mask[4];
    if (kag_random_bytes(mask, sizeof(mask)) != 0) return KAG_NET_ERR;

    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126) {
        hdr[hlen++] = (uint8_t)(0x80u | len);
    } else if (len < 65536) {
        hdr[hlen++] = (uint8_t)(0x80u | 126u);
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFFu);
        hdr[hlen++] = (uint8_t)(len & 0xFFu);
    } else {
        hdr[hlen++] = (uint8_t)(0x80u | 127u);
        uint64_t l64 = (uint64_t)len;
        for (int i = 7; i >= 0; i--) {
            hdr[hlen++] = (uint8_t)((l64 >> (i * 8)) & 0xFFu);
        }
    }
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    if (len == 0) {
        return kag_tcp_send_all(ws->fd, hdr, hlen);
    }

    uint8_t *frame = (uint8_t *)malloc(hlen + len);
    if (!frame) return KAG_NET_ERR;
    memcpy(frame, hdr, hlen);
    for (size_t i = 0; i < len; i++) {
        frame[hlen + i] = payload[i] ^ mask[i & 3u];
    }
    int rc = kag_tcp_send_all(ws->fd, frame, hlen + len);
    free(frame);
    return rc;
}

int kag_ws_send_frame(kag_ws_t *ws, uint8_t opcode, const uint8_t *payload, size_t len) {
    if (!ws || !ws->connected || ws->fd < 0) return KAG_NET_ERR;
    if (len > 0 && !payload) return KAG_NET_ERR;
    if ((opcode & 0x0Fu) >= 0x8u && len > 125u) return KAG_NET_ERR;
    if (len > KAG_WS_MAX_FRAME_BYTES || len > SIZE_MAX - 14u) return KAG_NET_ERR;
    pthread_mutex_lock(&ws->send_lock);
    int rc = ws_send_locked(ws, opcode, payload, len);
    pthread_mutex_unlock(&ws->send_lock);
    return rc;
}

int kag_ws_send_text(kag_ws_t *ws, const char *text, size_t len) {
    return kag_ws_send_frame(ws, KAG_WS_OP_TEXT, (const uint8_t *)text, len);
}

int kag_ws_send_binary(kag_ws_t *ws, const uint8_t *data, size_t len) {
    return kag_ws_send_frame(ws, KAG_WS_OP_BINARY, data, len);
}

int kag_ws_send_ping(kag_ws_t *ws, const uint8_t *data, size_t len) {
    return kag_ws_send_frame(ws, KAG_WS_OP_PING, data, len);
}

static void ws_reset_frag(kag_ws_t *ws) {
    if (!ws) return;
    ws->in_frag = false;
    ws->frag_opcode = 0;
    kag_buf_clear(&ws->frag_buf);
}

static bool ws_opcode_valid(uint8_t op) {
    return op == KAG_WS_OP_CONT || op == KAG_WS_OP_TEXT || op == KAG_WS_OP_BINARY ||
           op == KAG_WS_OP_CLOSE || op == KAG_WS_OP_PING || op == KAG_WS_OP_PONG;
}

/* R2-12: Strict RFC 3629 UTF-8 validator for WS TEXT & CLOSE reason payloads. */
static bool kag_utf8_is_valid(const uint8_t *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        if (c < 0x80u) {
            i++;
        } else if (c >= 0xC2u && c <= 0xDFu) {
            if (i + 1 >= len || (s[i + 1] & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if (c == 0xE0u) {
            if (i + 2 >= len || s[i + 1] < 0xA0u || s[i + 1] > 0xBFu ||
                (s[i + 2] & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if ((c >= 0xE1u && c <= 0xECu) || (c >= 0xEEu && c <= 0xEFu)) {
            if (i + 2 >= len || (s[i + 1] & 0xC0u) != 0x80u ||
                (s[i + 2] & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if (c == 0xEDu) {
            /* Exclude UTF-16 surrogates U+D800..U+DFFF (0xED 0xA0..0xBF). */
            if (i + 2 >= len || s[i + 1] < 0x80u || s[i + 1] > 0x9Fu ||
                (s[i + 2] & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if (c == 0xF0u) {
            if (i + 3 >= len || s[i + 1] < 0x90u || s[i + 1] > 0xBFu ||
                (s[i + 2] & 0xC0u) != 0x80u || (s[i + 3] & 0xC0u) != 0x80u) return false;
            i += 4;
        } else if (c >= 0xF1u && c <= 0xF3u) {
            if (i + 3 >= len || (s[i + 1] & 0xC0u) != 0x80u ||
                (s[i + 2] & 0xC0u) != 0x80u || (s[i + 3] & 0xC0u) != 0x80u) return false;
            i += 4;
        } else if (c == 0xF4u) {
            if (i + 3 >= len || s[i + 1] < 0x80u || s[i + 1] > 0x8Fu ||
                (s[i + 2] & 0xC0u) != 0x80u || (s[i + 3] & 0xC0u) != 0x80u) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

/* R2-12 / R3-03: RFC 6455 §7.4.1 + IANA-registered valid wire Close codes. */
static bool ws_close_code_valid(uint16_t code) {
    if (code >= 1000u && code <= 1003u) return true;
    if (code >= 1007u && code <= 1014u) return true;
    if (code >= 3000u && code <= 4999u) return true;
    return false;
}

static int ws_ensure_buf(kag_ws_t *ws, size_t need, int64_t deadline) {
    while (ws->rxbuf.len < need) {
        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - kag_monotonic_ms();
            if (rem <= 0) return KAG_NET_TIMEOUT;
            wait_ms = (rem > INT_MAX) ? INT_MAX : (int)rem;
        }
        uint8_t tmp[8192];
        int r = recv_once_poll(ws->fd, tmp, sizeof(tmp), wait_ms);
        if (r < 0) return r;
        if (kag_buf_append(&ws->rxbuf, tmp, (size_t)r) != 0) return KAG_NET_ERR;
    }
    return KAG_NET_OK;
}

int kag_ws_recv_frame(kag_ws_t *ws, uint8_t *opcode_out,
                      uint8_t **payload_out, size_t *payload_len_out,
                      int timeout_ms) {
    if (!ws || !ws->connected || ws->fd < 0 || !payload_out || !payload_len_out) {
        return KAG_NET_ERR;
    }
    *payload_out = NULL;
    *payload_len_out = 0;
    if (opcode_out) *opcode_out = 0;

    int64_t deadline = (timeout_ms >= 0) ? (kag_monotonic_ms() + timeout_ms) : -1;

    while (true) {
        /* M-3 + P2-03: Peek header/length/payload in rxbuf WITHOUT consuming until
         * the entire frame is buffered, and preserve ws->frag_* across KAG_NET_TIMEOUT. */
        int rc = ws_ensure_buf(ws, 2, deadline);
        if (rc != KAG_NET_OK) {
            if (rc != KAG_NET_TIMEOUT) ws_reset_frag(ws);
            return rc;
        }

        uint8_t b0 = ws->rxbuf.data[0];
        uint8_t b1 = ws->rxbuf.data[1];
        bool fin = (b0 & 0x80u) != 0;
        uint8_t rsv = (uint8_t)(b0 & 0x70u);
        uint8_t opcode = (uint8_t)(b0 & 0x0Fu);
        bool masked = (b1 & 0x80u) != 0;
        uint8_t plen7 = (uint8_t)(b1 & 0x7Fu);
        uint64_t plen = (uint64_t)plen7;
        size_t offset = 2;

        /* P2-05: Strict RFC 6455 frame validation before consuming or allocating. */
        if (rsv != 0 || masked || !ws_opcode_valid(opcode)) {
            ws_reset_frag(ws);
            return KAG_NET_ERR;
        }
        bool is_ctrl = (opcode >= 0x8u);
        if (is_ctrl && (!fin || plen7 > 125u)) {
            ws_reset_frag(ws);
            return KAG_NET_ERR;
        }
        if (!is_ctrl) {
            if (!ws->in_frag && opcode == KAG_WS_OP_CONT) {
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
            if (ws->in_frag && opcode != KAG_WS_OP_CONT) {
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
        }

        if (plen7 == 126u) {
            rc = ws_ensure_buf(ws, offset + 2, deadline);
            if (rc != KAG_NET_OK) {
                if (rc != KAG_NET_TIMEOUT) ws_reset_frag(ws);
                return rc;
            }
            plen = ((uint64_t)ws->rxbuf.data[offset] << 8) |
                   ((uint64_t)ws->rxbuf.data[offset + 1]);
            offset += 2;
            if (plen < 126u) {
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
        } else if (plen7 == 127u) {
            rc = ws_ensure_buf(ws, offset + 8, deadline);
            if (rc != KAG_NET_OK) {
                if (rc != KAG_NET_TIMEOUT) ws_reset_frag(ws);
                return rc;
            }
            if ((ws->rxbuf.data[offset] & 0x80u) != 0) {
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
            plen = 0;
            for (int i = 0; i < 8; i++) {
                plen = (plen << 8) | (uint64_t)ws->rxbuf.data[offset + (size_t)i];
            }
            offset += 8;
            if (plen < 65536u) {
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
        }

        if (plen > KAG_WS_MAX_FRAME_BYTES) {
            ws_reset_frag(ws);
            return KAG_NET_ERR;
        }

        size_t total = offset + (size_t)plen;
        rc = ws_ensure_buf(ws, total, deadline);
        if (rc != KAG_NET_OK) {
            if (rc != KAG_NET_TIMEOUT) ws_reset_frag(ws);
            return rc;
        }

        /* Full frame is now in rxbuf — safe to extract and consume! */
        uint8_t *pay = (uint8_t *)malloc((size_t)plen + 1);
        if (!pay) {
            ws_reset_frag(ws);
            return KAG_NET_ERR;
        }
        if (plen > 0) {
            memcpy(pay, ws->rxbuf.data + offset, (size_t)plen);
        }
        pay[plen] = '\0';
        kag_buf_consume(&ws->rxbuf, total);

        /* Control frames (may arrive interleaved between fragments). */
        if (opcode == KAG_WS_OP_PING) {
            /* Auto-PONG serialized under send_lock (R2-X1). */
            (void)kag_ws_send_frame(ws, KAG_WS_OP_PONG, pay, (size_t)plen);
            free(pay);
            continue;
        }
        if (opcode == KAG_WS_OP_PONG) {
            free(pay);
            continue;
        }
        if (opcode == KAG_WS_OP_CLOSE) {
            /* R2-12: Reject 1-byte Close payloads, invalid codes, and non-UTF-8 reasons. */
            bool close_valid = true;
            if (plen == 1u) {
                close_valid = false;
            } else if (plen >= 2u) {
                uint16_t ccode = (uint16_t)(((uint16_t)pay[0] << 8) | pay[1]);
                if (!ws_close_code_valid(ccode) ||
                    (plen > 2u && !kag_utf8_is_valid(pay + 2, (size_t)plen - 2u))) {
                    close_valid = false;
                }
            }
            free(pay);
            ws_reset_frag(ws);
            return close_valid ? KAG_NET_CLOSED : KAG_NET_ERR;
        }

        /* Data frames (single or fragmented). */
        if (!ws->in_frag) {
            if (fin) {
                if (opcode == KAG_WS_OP_TEXT && !kag_utf8_is_valid(pay, (size_t)plen)) {
                    free(pay);
                    return KAG_NET_ERR;
                }
                if (opcode_out) *opcode_out = opcode;
                *payload_out = pay;
                *payload_len_out = (size_t)plen;
                return KAG_NET_OK;
            }
            ws->in_frag = true;
            ws->frag_opcode = opcode;
            kag_buf_clear(&ws->frag_buf);
            if (kag_buf_append(&ws->frag_buf, pay, (size_t)plen) != 0) {
                free(pay);
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
            free(pay);
        } else {
            if ((size_t)plen > KAG_WS_MAX_FRAME_BYTES - ws->frag_buf.len) {
                free(pay);
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
            if (kag_buf_append(&ws->frag_buf, pay, (size_t)plen) != 0) {
                free(pay);
                ws_reset_frag(ws);
                return KAG_NET_ERR;
            }
            free(pay);
            if (fin) {
                size_t flen = ws->frag_buf.len;
                uint8_t fop = ws->frag_opcode;
                if (fop == KAG_WS_OP_TEXT && !kag_utf8_is_valid(ws->frag_buf.data, flen)) {
                    ws_reset_frag(ws);
                    return KAG_NET_ERR;
                }
                uint8_t *out = (uint8_t *)malloc(flen + 1);
                if (!out) {
                    ws_reset_frag(ws);
                    return KAG_NET_ERR;
                }
                if (flen > 0) memcpy(out, ws->frag_buf.data, flen);
                out[flen] = '\0';
                ws_reset_frag(ws);
                if (opcode_out) *opcode_out = fop;
                *payload_out = out;
                *payload_len_out = flen;
                return KAG_NET_OK;
            }
        }
    }
}

int kag_ws_recv_text(kag_ws_t *ws, char **text_out, size_t *len_out, int timeout_ms) {
    if (!text_out) return KAG_NET_ERR;
    *text_out = NULL;
    if (len_out) *len_out = 0;

    int64_t deadline = (timeout_ms >= 0) ? (kag_monotonic_ms() + timeout_ms) : -1;
    while (true) {
        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - kag_monotonic_ms();
            if (rem <= 0) return KAG_NET_TIMEOUT;
            wait_ms = (rem > INT_MAX) ? INT_MAX : (int)rem;
        }
        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rc = kag_ws_recv_frame(ws, &op, &pay, &plen, wait_ms);
        if (rc != KAG_NET_OK) return rc;
        if (op == KAG_WS_OP_TEXT) {
            *text_out = (char *)pay;
            if (len_out) *len_out = plen;
            return KAG_NET_OK;
        }
        free(pay);
    }
}

bool kag_ws_has_buffered(const kag_ws_t *ws) {
    return ws && ws->rxbuf.len > 0;
}

void kag_ws_close(kag_ws_t *ws) {
    if (!ws) return;
    if (ws->mutex_init) {
        pthread_mutex_lock(&ws->send_lock);
        if (ws->connected && ws->fd >= 0) {
            (void)ws_send_locked(ws, KAG_WS_OP_CLOSE, NULL, 0);
        }
        ws->connected = false;
        if (ws->fd >= 0) {
            close(ws->fd);
            ws->fd = -1;
        }
        pthread_mutex_unlock(&ws->send_lock);
        pthread_mutex_destroy(&ws->send_lock);
        ws->mutex_init = false;
    } else {
        ws->connected = false;
        if (ws->fd >= 0) {
            close(ws->fd);
            ws->fd = -1;
        }
    }
    kag_buf_free(&ws->rxbuf);
    ws->in_frag = false;
    ws->frag_opcode = 0;
    kag_buf_free(&ws->frag_buf);
}
