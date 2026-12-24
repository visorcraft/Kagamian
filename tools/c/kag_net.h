/*
 * kag_net.h — Pure-C SHA-1, Base64, URL encoding, host resolution (.local),
 * POSIX TCP client, HTTP/1.1 client (Content-Length + chunked + streaming upload),
 * libcurl HTTPS JSON/multipart/GET helpers, and RFC 6455 WebSocket client with
 * timeout-safe peek framing (M-3) and send_lock serialization (R2-X1).
 */
#ifndef KAG_NET_H
#define KAG_NET_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KAG_NET_OK      0
#define KAG_NET_ERR    -1
#define KAG_NET_TIMEOUT -2
#define KAG_NET_CLOSED  -3

#define KAG_WS_OP_CONT   0x0u
#define KAG_WS_OP_TEXT   0x1u
#define KAG_WS_OP_BINARY 0x2u
#define KAG_WS_OP_CLOSE  0x8u
#define KAG_WS_OP_PING   0x9u
#define KAG_WS_OP_PONG   0xAu

/* Dynamic growable byte buffer used for buffered TCP/WS reads. */
typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} kag_buf_t;

void kag_buf_init(kag_buf_t *b);
void kag_buf_free(kag_buf_t *b);
void kag_buf_clear(kag_buf_t *b);
int  kag_buf_append(kag_buf_t *b, const void *src, size_t n);
void kag_buf_consume(kag_buf_t *b, size_t n);

/* Monotonic clock in milliseconds. */
int64_t kag_monotonic_ms(void);

/* Pure-C FIPS 180-4 SHA-1. */
void kag_sha1(const uint8_t *data, size_t len, uint8_t digest[20]);

/* Base64 encode/decode (caller frees returned buffer). */
char *kag_b64_encode(const uint8_t *data, size_t len, size_t *out_len);
int   kag_b64_decode(const char *src, size_t src_len, uint8_t **out_data, size_t *out_len);

/* RFC 3986 percent-encoding (caller frees returned string). */
char *kag_url_encode(const char *s);

/* Resolve hostname to IPv4 (falls back to avahi-resolve for *.local).
 * Returns 0 on resolution success, -1 on failure (still copies host into ip_out). */
int kag_resolve_host(const char *host, char *ip_out, size_t cap);

/* POSIX TCP helpers. */
int kag_tcp_connect(const char *host, uint16_t port, int timeout_ms);
int kag_tcp_set_timeout(int fd, int timeout_ms);
int kag_tcp_send_all(int fd, const void *buf, size_t len);

/* Read one '\n'-delimited line (stripping trailing \r\n) from fd using rxbuf.
 * Caller frees *line_out on KAG_NET_OK. Returns KAG_NET_OK, KAG_NET_TIMEOUT,
 * KAG_NET_CLOSED, or KAG_NET_ERR. */
int kag_tcp_recv_line(int fd, kag_buf_t *rxbuf, char **line_out,
                      size_t *line_len_out, int timeout_ms);

/* ---------- HTTP/1.1 Client ---------- */

typedef struct {
    const char *name;
    const char *value;
} kag_http_header_t;

typedef struct {
    const char              *method;         /* "GET", "POST", "DELETE", etc. */
    const char              *host;
    uint16_t                 port;           /* default 80 if 0 */
    const char              *path;           /* e.g. "/api/info" */
    const char              *token;          /* optional Bearer token */
    const char              *content_type;   /* optional Content-Type */
    const kag_http_header_t *headers;        /* optional extra headers */
    size_t                   header_count;
    const uint8_t           *body;           /* optional in-memory body */
    size_t                   body_len;
    bool                     use_body_fd;    /* true to stream from body_fd */
    int                      body_fd;        /* open readable fd when use_body_fd=true */
    size_t                   body_fd_len;    /* exact bytes to stream from body_fd */
    int                      timeout_ms;     /* <= 0 -> 15000 ms */
    size_t                   max_resp_bytes; /* 0 -> 16 MiB */
} kag_http_req_t;

typedef struct {
    int      status;
    char     content_type[128];
    uint8_t *body;      /* NUL-terminated at body[body_len], caller frees via kag_http_resp_free */
    size_t   body_len;
    char     err[256];
} kag_http_resp_t;

void kag_http_resp_free(kag_http_resp_t *resp);

/* One-shot HTTP/1.1 request (Connection: close). Returns 0 on HTTP response received
 * (even non-2xx; check resp->status), or -1 on transport/parse error. */
int kag_http_request(const kag_http_req_t *req, kag_http_resp_t *resp);

/* Persistent keep-alive HTTP/1.1 connection (useful for benchmarks). */
typedef struct {
    int       fd;
    char      host[256];
    uint16_t  port;
    int       timeout_ms;
    kag_buf_t rxbuf;
} kag_http_conn_t;

int  kag_http_conn_open(kag_http_conn_t *conn, const char *host, uint16_t port, int timeout_ms);
int  kag_http_conn_request(kag_http_conn_t *conn, const kag_http_req_t *req, kag_http_resp_t *resp);
void kag_http_conn_close(kag_http_conn_t *conn);

/* ---------- libcurl External HTTPS Helpers ---------- */

typedef struct {
    const char *name;
    const char *value;
} kag_form_field_t;

typedef struct {
    const char    *field_name;
    const char    *filename;
    const char    *content_type;
    const uint8_t *data;
    size_t         data_len;
} kag_form_file_t;

int kag_curl_get(const char *url, const char *bearer_token,
                 int timeout_ms, size_t max_bytes, kag_http_resp_t *resp);

int kag_curl_post_json(const char *url, const char *bearer_token,
                       const char *json_body, size_t json_len,
                       int timeout_ms, kag_http_resp_t *resp);

int kag_curl_post_multipart(const char *url, const char *bearer_token,
                            const kag_form_field_t *fields, size_t field_count,
                            const kag_form_file_t *files, size_t file_count,
                            int timeout_ms, kag_http_resp_t *resp);

/* ---------- RFC 6455 WebSocket Client ---------- */

typedef struct {
    int             fd;
    bool            connected;
    bool            mutex_init;
    int             timeout_ms;
    pthread_mutex_t send_lock;
    kag_buf_t       rxbuf;
    /* P2-03: Persistent fragmented message state preserved across KAG_NET_TIMEOUT. */
    bool            in_frag;
    uint8_t         frag_opcode;
    kag_buf_t       frag_buf;
} kag_ws_t;

/* Connect RFC 6455 WebSocket to ws://<host>:<port><path> (appends ?token= and
 * sets Authorization: Bearer header when token is non-empty). */
int  kag_ws_connect(kag_ws_t *ws, const char *host, uint16_t port,
                    const char *path, const char *token, int timeout_ms,
                    char *err, size_t err_cap);

int  kag_ws_send_frame(kag_ws_t *ws, uint8_t opcode, const uint8_t *payload, size_t len);
int  kag_ws_send_text(kag_ws_t *ws, const char *text, size_t len);
int  kag_ws_send_binary(kag_ws_t *ws, const uint8_t *data, size_t len);
int  kag_ws_send_ping(kag_ws_t *ws, const uint8_t *data, size_t len);

/* Receive next data frame (TEXT or BINARY). Auto-replies to PING with PONG
 * under send_lock (R2-X1), ignores PONG, returns KAG_NET_CLOSED on CLOSE.
 * Timeout-safe peek framing (M-3): never consumes bytes from rxbuf until the
 * entire frame is buffered, so KAG_NET_TIMEOUT never desyncs framing.
 * Caller frees *payload_out on KAG_NET_OK (always NUL-terminated at payload_len). */
int  kag_ws_recv_frame(kag_ws_t *ws, uint8_t *opcode_out,
                       uint8_t **payload_out, size_t *payload_len_out,
                       int timeout_ms);

/* Convenience wrapper returning next TEXT frame (skips BINARY frames). */
int  kag_ws_recv_text(kag_ws_t *ws, char **text_out, size_t *len_out, int timeout_ms);

bool kag_ws_has_buffered(const kag_ws_t *ws);
void kag_ws_close(kag_ws_t *ws);

#ifdef __cplusplus
}
#endif

#endif /* KAG_NET_H */
