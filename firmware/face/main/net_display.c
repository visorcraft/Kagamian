/*
 * net_display.c: dedicated inbound display streaming WebSocket server on
 * :83/ws/display.
 *
 * Uses ESP-IDF v6.1 PSA Crypto SHA-1 (psa/crypto.h) + mbedtls/base64.h for the
 * RFC 6455 handshake, supports optional Bearer / X-Face-Token / ?token= auth,
 * immediately rejects a 2nd concurrent client with 409 Conflict via select(),
 * parses raw JPEG and 12-byte VCSD binary frames in PSRAM, and cleanly notifies
 * the client with {"type":"dismissed"} if dismissed by touch on the board.
 */
#include "display_stream.h"
#include "net_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "psa/crypto.h"

#ifndef NET_DISPLAY_PORT
#define NET_DISPLAY_PORT 83
#endif

#define TAG "net_display"
#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
#define VCSD_HDR_LEN 12u
#define DISPLAY_MAX_WS_PAYLOAD (DISPLAY_STREAM_MAX_JPEG_BYTES + VCSD_HDR_LEN)
#define FRAME_READ_TIMEOUT_US (2500000LL)

static bool s_started;
/* Kept in BSS (never on FreeRTOS task stack). */
static char s_http_req[1024];

static bool send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool ws_send_server(int fd, uint8_t opcode, const uint8_t *payload, size_t len)
{
    uint8_t hdr[10];
    size_t hlen = 0;
    hdr[0] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126u) {
        hdr[1] = (uint8_t)len;
        hlen = 2u;
    } else if (len < 65536u) {
        hdr[1] = 126u;
        hdr[2] = (uint8_t)((len >> 8) & 0xFFu);
        hdr[3] = (uint8_t)(len & 0xFFu);
        hlen = 4u;
    } else {
        return false;
    }
    if (!send_all(fd, hdr, hlen)) return false;
    if (len > 0 && !send_all(fd, payload, len)) return false;
    return true;
}

static bool ws_send_text(int fd, const char *txt)
{
    return ws_send_server(fd, 0x1u, (const uint8_t *)txt, strlen(txt));
}

static bool compute_ws_accept(const char *req, char *accept_out, size_t cap)
{
    char key[96];
    if (!net_extract_http_header(req, "Sec-WebSocket-Key", key, sizeof(key)) || key[0] == '\0') {
        return false;
    }
    char concat[160];
    const int clen = snprintf(concat, sizeof(concat), "%s%s", key, WS_GUID);
    if (clen <= 0 || (size_t)clen >= sizeof(concat)) {
        return false;
    }
    uint8_t digest[20];
    size_t dlen = 0;
    if (psa_hash_compute(PSA_ALG_SHA_1, (const uint8_t *)concat, (size_t)clen,
                         digest, sizeof(digest), &dlen) != PSA_SUCCESS || dlen != 20u) {
        return false;
    }
    unsigned char accept_b64[40];
    size_t alen = 0;
    if (mbedtls_base64_encode(accept_b64, sizeof(accept_b64), &alen, digest, dlen) != 0) {
        return false;
    }
    accept_b64[alen] = '\0';
    if (alen + 1u > cap) {
        return false;
    }
    memcpy(accept_out, accept_b64, alen + 1u);
    return true;
}

/* Top-level JSON object key lookup (immune to matching keys inside string values). */
static const char *json_find_value(const char *json, const char *key)
{
    if (json == NULL || key == NULL) return NULL;
    const size_t klen = strlen(key);
    const char *p = json;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '{') return NULL;
    p++;

    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') p++;
        if (*p == '}' || *p == '\0') break;
        if (*p != '"') return NULL;
        const char *ks = ++p;
        while (*p != '\0' && *p != '"') {
            if (*p == '\\' && p[1] != '\0') p += 2;
            else p++;
        }
        const size_t len = (size_t)(p - ks);
        if (*p != '"') return NULL;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') return NULL;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (len == klen && memcmp(ks, key, klen) == 0) {
            return p;
        }
        /* Skip current value */
        if (*p == '"') {
            p++;
            while (*p != '\0' && *p != '"') {
                if (*p == '\\' && p[1] != '\0') p += 2;
                else p++;
            }
            if (*p == '"') p++;
        } else if (*p == '{' || *p == '[') {
            int sub = 1;
            p++;
            while (*p != '\0' && sub > 0) {
                if (*p == '"') {
                    p++;
                    while (*p != '\0' && *p != '"') {
                        if (*p == '\\' && p[1] != '\0') p += 2;
                        else p++;
                    }
                    if (*p == '"') p++;
                } else {
                    if (*p == '{' || *p == '[') sub++;
                    else if (*p == '}' || *p == ']') sub--;
                    p++;
                }
            }
        } else {
            while (*p != '\0' && *p != ',' && *p != '}' &&
                   *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
                p++;
            }
        }
    }
    return NULL;
}

static bool json_get_bool(const char *json, const char *key, bool *out)
{
    const char *v = json_find_value(json, key);
    if (v == NULL) return false;
    if (strncmp(v, "true", 4) == 0 &&
        (v[4] == '\0' || v[4] == ',' || v[4] == '}' || v[4] == ' ' || v[4] == '\t' || v[4] == '\r' || v[4] == '\n')) {
        *out = true;
        return true;
    }
    if (strncmp(v, "false", 5) == 0 &&
        (v[5] == '\0' || v[5] == ',' || v[5] == '}' || v[5] == ' ' || v[5] == '\t' || v[5] == '\r' || v[5] == '\n')) {
        *out = false;
        return true;
    }
    return false;
}

static int hex_val(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static bool parse_hex4(const char *s, uint32_t *out)
{
    uint32_t val = 0;
    for (int i = 0; i < 4; i++) {
        const int d = hex_val(s[i]);
        if (d < 0) return false;
        val = (val << 4) | (uint32_t)d;
    }
    *out = val;
    return true;
}

static void append_utf8_cp(char *out, size_t cap, size_t *w, uint32_t cp)
{
    char tmp[4];
    size_t n = 0;
    if (cp < 0x80u) {
        tmp[0] = (char)cp;
        n = 1u;
    } else if (cp < 0x800u) {
        tmp[0] = (char)(0xC0u | (cp >> 6));
        tmp[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2u;
    } else if (cp < 0x10000u) {
        tmp[0] = (char)(0xE0u | (cp >> 12));
        tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3u;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (char)(0xF0u | (cp >> 18));
        tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4u;
    } else {
        return;
    }
    if (*w + n < cap) {
        memcpy(out + *w, tmp, n);
        *w += n;
    }
}

static bool json_get_string(const char *json, const char *key, char *out, size_t cap)
{
    if (cap == 0) return false;
    const char *v = json_find_value(json, key);
    if (v == NULL || *v != '"') return false;
    v++;
    size_t w = 0;
    while (*v != '\0' && *v != '"') {
        const unsigned char b = (unsigned char)*v;
        if (b == '\\' && v[1] != '\0') {
            v++;
            const char esc = *v++;
            if (esc == 'u') {
                uint32_t cp = 0;
                if (v[0] && v[1] && v[2] && v[3] && parse_hex4(v, &cp)) {
                    v += 4;
                    if (cp >= 0xD800u && cp <= 0xDBFFu &&
                        v[0] == '\\' && v[1] == 'u' &&
                        v[2] && v[3] && v[4] && v[5]) {
                        uint32_t lo = 0;
                        if (parse_hex4(v + 2, &lo) && lo >= 0xDC00u && lo <= 0xDFFFu) {
                            v += 6;
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                        }
                    }
                    append_utf8_cp(out, cap, &w, cp);
                }
            } else {
                char c;
                switch (esc) {
                case '"':  c = '"'; break;
                case '\\': c = '\\'; break;
                case '/':  c = '/'; break;
                case 'n':
                case 'r':
                case 't':  c = ' '; break;
                default:   c = esc; break;
                }
                if (w + 1u < cap) out[w++] = c;
            }
        } else if (b < 0x80u) {
            v++;
            if (w + 1u < cap) out[w++] = (char)b;
        } else {
            /* Copy complete multi-byte UTF-8 sequence atomically. */
            size_t slen = 1u;
            if ((b & 0xE0u) == 0xC0u) slen = 2u;
            else if ((b & 0xF0u) == 0xE0u) slen = 3u;
            else if ((b & 0xF8u) == 0xF0u) slen = 4u;
            size_t avail = 1u;
            while (avail < slen && v[avail] != '\0' && ((unsigned char)v[avail] & 0xC0u) == 0x80u) {
                avail++;
            }
            if (w + avail < cap) {
                memcpy(out + w, v, avail);
                w += avail;
            }
            v += avail;
        }
    }
    out[w] = '\0';
    return (*v == '"');
}

/* Read exact bytes with short socket timeout, aborting immediately if the
 * stream was dismissed on the board or if the peer stalls mid-frame. */
static bool recv_exact_active(int fd, uint8_t *dst, size_t len, bool *dismissed_out)
{
    size_t got = 0;
    const int64_t deadline = esp_timer_get_time() + FRAME_READ_TIMEOUT_US;
    while (got < len) {
        if (!display_stream_is_active()) {
            if (dismissed_out) *dismissed_out = true;
            return false;
        }
        const ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (esp_timer_get_time() >= deadline) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

typedef struct {
    int fd;
    uint8_t *rx_buf;
    uint8_t frag_opcode;
    size_t frag_len;
} disp_session_t;

static void close_session(disp_session_t *sess, bool notify_dismissed)
{
    if (sess->fd >= 0) {
        if (notify_dismissed) {
            (void)ws_send_text(sess->fd, "{\"type\":\"dismissed\"}");
            (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
        }
        close(sess->fd);
        sess->fd = -1;
    }
    if (sess->rx_buf != NULL) {
        free(sess->rx_buf);
        sess->rx_buf = NULL;
    }
    sess->frag_opcode = 0;
    sess->frag_len = 0;
    display_stream_close();
    ESP_LOGI(TAG, "display stream session closed%s", notify_dismissed ? " (dismissed)" : "");
}

/* Returns false when the session should terminate. */
static bool handle_text_message(disp_session_t *sess, const char *txt)
{
    char msg_type[24] = { 0 };
    if (!json_get_string(txt, "type", msg_type, sizeof(msg_type))) {
        return true;
    }

    if (strcmp(msg_type, "config") == 0) {
        display_stream_stats_t st;
        display_stream_get_stats(&st);
        bool pip = st.pip;
        bool dismiss = st.dismiss_on_touch;
        char caption[128] = { 0 };
        (void)json_get_bool(txt, "pip", &pip);
        (void)json_get_bool(txt, "dismiss_on_touch", &dismiss);
        const bool has_caption = json_get_string(txt, "caption", caption, sizeof(caption));
        display_stream_configure(pip, dismiss, has_caption ? caption : NULL);

        char ack[96];
        snprintf(ack, sizeof(ack), "{\"type\":\"config_ack\",\"pip\":%s}",
                 pip ? "true" : "false");
        return ws_send_text(sess->fd, ack);
    }

    if (strcmp(msg_type, "ping") == 0) {
        display_stream_stats_t st;
        display_stream_get_stats(&st);
        char pong[128];
        snprintf(pong, sizeof(pong),
                 "{\"type\":\"pong\",\"frames\":%" PRIu32 ",\"dropped\":%" PRIu32 ",\"fps\":%d}",
                 st.frames, st.dropped, st.fps);
        return ws_send_text(sess->fd, pong);
    }

    if (strcmp(msg_type, "stop") == 0) {
        (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
        return false;
    }

    return true;
}

static bool handle_binary_message(const uint8_t *payload, size_t plen, bool *dismissed_out)
{
    if (plen >= 2u && payload[0] == 0xFFu && payload[1] == 0xD8u) {
        const esp_err_t err = display_stream_push_jpeg(payload, plen, false, false, false);
        if (err == ESP_ERR_INVALID_STATE && !display_stream_is_active()) {
            if (dismissed_out) *dismissed_out = true;
            return false;
        }
        return true;
    }

    if (plen >= VCSD_HDR_LEN && memcmp(payload, "VCSD", 4) == 0 && payload[4] == 1u) {
        const uint8_t flags = payload[5];
        const uint16_t seq = (uint16_t)((uint16_t)payload[6] | ((uint16_t)payload[7] << 8));
        const uint32_t jlen = (uint32_t)payload[8] |
                              ((uint32_t)payload[9] << 8) |
                              ((uint32_t)payload[10] << 16) |
                              ((uint32_t)payload[11] << 24);
        (void)seq;
        if (jlen > 0u && jlen <= DISPLAY_STREAM_MAX_JPEG_BYTES &&
            (size_t)jlen == (plen - VCSD_HDR_LEN)) {
            const bool pip = (flags & 0x01u) != 0;
            const bool dismiss = (flags & 0x02u) != 0;
            const esp_err_t err = display_stream_push_jpeg(payload + VCSD_HDR_LEN,
                                                           (size_t)jlen,
                                                           true, pip, dismiss);
            if (err == ESP_ERR_INVALID_STATE && !display_stream_is_active()) {
                if (dismissed_out) *dismissed_out = true;
                return false;
            }
        }
    }
    return true;
}

/* Process one incoming RFC 6455 frame on sess->fd. Returns false to close. */
static bool process_one_ws_frame(disp_session_t *sess, bool *dismissed_out)
{
    uint8_t fh[2];
    if (!recv_exact_active(sess->fd, fh, 2u, dismissed_out)) {
        return false;
    }
    const bool fin = (fh[0] & 0x80u) != 0;
    const uint8_t opcode = fh[0] & 0x0Fu;
    const bool masked = (fh[1] & 0x80u) != 0;
    size_t plen = fh[1] & 0x7Fu;

    if (plen == 126u) {
        uint8_t ext[2];
        if (!recv_exact_active(sess->fd, ext, 2u, dismissed_out)) return false;
        plen = ((size_t)ext[0] << 8) | (size_t)ext[1];
    } else if (plen == 127u) {
        uint8_t ext[8];
        if (!recv_exact_active(sess->fd, ext, 8u, dismissed_out)) return false;
        if (ext[0] != 0 || ext[1] != 0 || ext[2] != 0 || ext[3] != 0) {
            (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
            return false;
        }
        plen = ((size_t)ext[4] << 24) | ((size_t)ext[5] << 16) |
               ((size_t)ext[6] << 8) | (size_t)ext[7];
    }

    uint8_t mask[4] = { 0 };
    if (masked && !recv_exact_active(sess->fd, mask, 4u, dismissed_out)) {
        return false;
    }

    /* RFC 6455 control frames (may be interleaved inside fragmented data frames). */
    if (opcode >= 0x8u) {
        if (!fin || plen > 125u) {
            (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
            return false;
        }
        uint8_t ctrl[126];
        if (plen > 0 && !recv_exact_active(sess->fd, ctrl, plen, dismissed_out)) {
            return false;
        }
        if (masked) {
            for (size_t i = 0; i < plen; i++) ctrl[i] ^= mask[i & 3u];
        }
        if (opcode == 0x8u) { /* CLOSE */
            (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
            return false;
        }
        if (opcode == 0x9u) { /* PING */
            return ws_send_server(sess->fd, 0xAu, ctrl, plen);
        }
        return true; /* PONG or reserved control */
    }

    /* Data frames: text (0x1), binary (0x2), continuation (0x0). */
    if (opcode == 0x0u) {
        if (sess->frag_opcode == 0) {
            (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
            return false;
        }
    } else if (opcode == 0x1u || opcode == 0x2u) {
        sess->frag_opcode = opcode;
        sess->frag_len = 0;
    } else {
        (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
        return false;
    }

    if (plen > DISPLAY_MAX_WS_PAYLOAD - sess->frag_len) {
        ESP_LOGW(TAG, "WS frame too large (%u B); closing", (unsigned)(sess->frag_len + plen));
        (void)ws_send_server(sess->fd, 0x8u, NULL, 0);
        return false;
    }

    uint8_t *dst = sess->rx_buf + sess->frag_len;
    if (plen > 0 && !recv_exact_active(sess->fd, dst, plen, dismissed_out)) {
        return false;
    }
    if (masked) {
        for (size_t i = 0; i < plen; i++) dst[i] ^= mask[i & 3u];
    }
    sess->frag_len += plen;

    if (!fin) {
        return true;
    }

    const uint8_t msg_op = sess->frag_opcode;
    const size_t msg_len = sess->frag_len;
    sess->rx_buf[msg_len] = '\0';
    sess->frag_opcode = 0;
    sess->frag_len = 0;

    if (msg_op == 0x1u) {
        return handle_text_message(sess, (const char *)sess->rx_buf);
    }
    return handle_binary_message(sess->rx_buf, msg_len, dismissed_out);
}

static void handle_incoming_connection(int nfd, disp_session_t *sess)
{
    int nodelay = 1;
    setsockopt(nfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    /* Use short handshake timeout while a session is already active so a
     * slow 2nd client cannot stall the live streamer. */
    struct timeval rtv = {
        .tv_sec = (sess->fd >= 0) ? 0 : 2,
        .tv_usec = (sess->fd >= 0) ? 300000 : 0,
    };
    struct timeval stv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(nfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    setsockopt(nfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    memset(s_http_req, 0, sizeof(s_http_req));
    const int64_t hdr_deadline = (sess->fd >= 0) ? 500 : 2000;
    if (!net_read_http_headers(nfd, s_http_req, sizeof(s_http_req), hdr_deadline)) {
        close(nfd);
        return;
    }

    const bool valid_path = (strncmp(s_http_req, "GET /ws/display ", 16) == 0 ||
                             strncmp(s_http_req, "GET /ws/display?", 16) == 0 ||
                             strncmp(s_http_req, "GET / ", 6) == 0 ||
                             strncmp(s_http_req, "GET /?", 6) == 0);
    if (!valid_path) {
        static const char not_found[] = "HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\nnot found\n";
        (void)send_all(nfd, not_found, sizeof(not_found) - 1u);
        close(nfd);
        return;
    }

    if (!net_check_raw_req_auth(s_http_req)) {
        static const char unauth[] = "HTTP/1.1 401 Unauthorized\r\nConnection: close\r\n\r\nunauthorized\n";
        (void)send_all(nfd, unauth, sizeof(unauth) - 1u);
        close(nfd);
        return;
    }

    if (sess->fd >= 0 || display_stream_is_active()) {
        static const char busy[] = "HTTP/1.1 409 Conflict\r\nConnection: close\r\n\r\ndisplay stream active\n";
        (void)send_all(nfd, busy, sizeof(busy) - 1u);
        close(nfd);
        return;
    }

    char accept_b64[48];
    if (!compute_ws_accept(s_http_req, accept_b64, sizeof(accept_b64))) {
        static const char bad[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\nws handshake failed\n";
        (void)send_all(nfd, bad, sizeof(bad) - 1u);
        close(nfd);
        return;
    }

    /* Optional initial query params (?pip=1, ?dismiss=0). */
    bool init_pip = false;
    bool init_dismiss = true;
    char qval[16];
    if (net_extract_query_param(s_http_req, "pip", qval, sizeof(qval))) {
        init_pip = (strcmp(qval, "1") == 0 || strcasecmp(qval, "true") == 0);
    }
    if (net_extract_query_param(s_http_req, "dismiss", qval, sizeof(qval))) {
        init_dismiss = !(strcmp(qval, "0") == 0 || strcasecmp(qval, "false") == 0);
    }

    uint8_t *rx_buf = heap_caps_malloc(DISPLAY_MAX_WS_PAYLOAD + 1u,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rx_buf == NULL) {
        static const char oom[] = "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\nout of memory\n";
        (void)send_all(nfd, oom, sizeof(oom) - 1u);
        close(nfd);
        return;
    }

    const esp_err_t oerr = display_stream_open(init_pip, init_dismiss);
    if (oerr != ESP_OK) {
        free(rx_buf);
        if (oerr == ESP_ERR_INVALID_STATE) {
            static const char busy[] = "HTTP/1.1 409 Conflict\r\nConnection: close\r\n\r\ndisplay stream active\n";
            (void)send_all(nfd, busy, sizeof(busy) - 1u);
        } else {
            static const char fail[] = "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\ndisplay stream unavailable\n";
            (void)send_all(nfd, fail, sizeof(fail) - 1u);
        }
        close(nfd);
        return;
    }

    char resp[256];
    const int rlen = snprintf(resp, sizeof(resp),
                              "HTTP/1.1 101 Switching Protocols\r\n"
                              "Upgrade: websocket\r\n"
                              "Connection: Upgrade\r\n"
                              "Sec-WebSocket-Accept: %s\r\n\r\n",
                              accept_b64);
    if (rlen <= 0 || !send_all(nfd, resp, (size_t)rlen)) {
        free(rx_buf);
        display_stream_close();
        close(nfd);
        return;
    }

    static const char k_ready[] =
        "{\"type\":\"ready\",\"width\":1024,\"height\":600,\"pip_w\":656,\"pip_h\":540,\"max_jpeg_bytes\":262144}";
    if (!ws_send_text(nfd, k_ready)) {
        free(rx_buf);
        display_stream_close();
        close(nfd);
        return;
    }

    /* Short recv timeout for responsive touch-dismissal detection. */
    struct timeval poll_tv = { .tv_sec = 0, .tv_usec = 50000 };
    setsockopt(nfd, SOL_SOCKET, SO_RCVTIMEO, &poll_tv, sizeof(poll_tv));

    sess->fd = nfd;
    sess->rx_buf = rx_buf;
    sess->frag_opcode = 0;
    sess->frag_len = 0;
    ESP_LOGI(TAG, "display stream session started on :%d/ws/display", NET_DISPLAY_PORT);
}

static void display_server_task(void *arg)
{
    (void)arg;
    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "display socket() failed");
        s_started = false;
        net_mark_display_stopped();
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(NET_DISPLAY_PORT),
    };
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 4) != 0) {
        ESP_LOGE(TAG, "display bind/listen on :%d failed", NET_DISPLAY_PORT);
        close(listen_fd);
        s_started = false;
        net_mark_display_stopped();
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "display stream WS server listening on :%d/ws/display", NET_DISPLAY_PORT);

    disp_session_t sess = {
        .fd = -1,
        .rx_buf = NULL,
        .frag_opcode = 0,
        .frag_len = 0,
    };

    while (true) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        int max_fd = listen_fd;
        if (sess.fd >= 0) {
            FD_SET(sess.fd, &rfds);
            if (sess.fd > max_fd) max_fd = sess.fd;
        }

        struct timeval tv = {
            .tv_sec = (sess.fd >= 0) ? 0 : 1,
            .tv_usec = (sess.fd >= 0) ? 50000 : 0,
        };
        const int rc = select(max_fd + 1, &rfds, NULL, NULL, &tv);

        /* Check touch dismissal promptly even when idle between frames. */
        if (sess.fd >= 0 && !display_stream_is_active()) {
            close_session(&sess, true);
            continue;
        }
        if (rc <= 0) {
            continue;
        }

        if (FD_ISSET(listen_fd, &rfds)) {
            struct sockaddr_in caddr;
            socklen_t clen = sizeof(caddr);
            int nfd = accept(listen_fd, (struct sockaddr *)&caddr, &clen);
            if (nfd >= 0) {
                handle_incoming_connection(nfd, &sess);
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
        }

        if (sess.fd >= 0 && FD_ISSET(sess.fd, &rfds)) {
            bool dismissed = false;
            if (!process_one_ws_frame(&sess, &dismissed)) {
                close_session(&sess, dismissed || !display_stream_is_active());
            }
        }
    }
}

esp_err_t net_display_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_started = true;
    if (xTaskCreatePinnedToCore(display_server_task, "disp_srv", 8192, NULL, 4, NULL, 0) != pdPASS) {
        s_started = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
