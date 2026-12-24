/*
 * net_voice.c: dedicated full-duplex binary WebSocket voice server on :82/ws/voice.
 *
 * Uses ESP-IDF v6.1 PSA Crypto SHA-1 (psa/crypto.h) for the RFC 6455 handshake.
 * Runs separate Core-0 RX/TX tasks for simultaneous ES8311 I2S microphone
 * streaming (16 kHz PCM16 + aligned playback reference) and jitter-buffered
 * downlink playback with generation-tagged barge-in.
 */
#include "net_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_voice.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "psa/crypto.h"

#define TAG "net_voice"
#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
#define VOICE_MAX_WS_PAYLOAD 4096

typedef struct {
    int fd;
    volatile bool stop;
    bool ref_enabled;
    volatile bool play_active;
    uint32_t barge_ins;
    uint16_t up_seq;
    SemaphoreHandle_t state_lock;
    SemaphoreHandle_t ws_tx_lock;
    SemaphoreHandle_t tx_done_sem;
    SemaphoreHandle_t rx_done_sem;
    face_voice_jitter_t jb;
    face_voice_up_t up;
    face_voice_down_t dn;
    face_voice_ref_ring_t ref;
    /* Keep large audio scratch buffers in PSRAM session struct, never on stack. */
    int16_t tx_pcm16[FACE_VOICE_FRAME_SAMPLES];
    int16_t tx_pcm44[1024];
    int16_t rx_mic44[256];
    int16_t rx_mic16[FACE_VOICE_FRAME_SAMPLES * 2];
    int16_t rx_ref16[FACE_VOICE_FRAME_SAMPLES];
    uint8_t up_pkt[FACE_VOICE_HDR_SIZE + FACE_VOICE_FRAME_SAMPLES * 2 * sizeof(int16_t)];
} voice_session_t;

static portMUX_TYPE s_vstats_mux = portMUX_INITIALIZER_UNLOCKED;
static net_voice_stats_t s_vstats = { .port = NET_VOICE_PORT, .ref_enabled = true };
static voice_session_t *s_active_session;
static SemaphoreHandle_t s_voice_fd_lock;
static int s_active_fd = -1;
static bool s_voice_busy;

static bool ensure_voice_fd_lock(void)
{
    if (s_voice_fd_lock != NULL) return true;
    SemaphoreHandle_t h = xSemaphoreCreateMutex();
    if (h == NULL) return false;
    portENTER_CRITICAL(&s_vstats_mux);
    if (s_voice_fd_lock == NULL) {
        s_voice_fd_lock = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_vstats_mux);
    if (h != NULL) vSemaphoreDelete(h);
    return s_voice_fd_lock != NULL;
}

void net_voice_get_stats(net_voice_stats_t *out)
{
    if (out == NULL) return;
    portENTER_CRITICAL(&s_vstats_mux);
    *out = s_vstats;
    portEXIT_CRITICAL(&s_vstats_mux);
}

void net_voice_abort_session(void)
{
    portENTER_CRITICAL(&s_vstats_mux);
    if (s_active_session != NULL) {
        s_active_session->stop = true;
    }
    portEXIT_CRITICAL(&s_vstats_mux);
    /* Serialize shutdown() with close(cfd) under task-context mutex so a stale
     * abort can never act on a recycled lwIP socket descriptor (R2-M2). */
    if (s_voice_fd_lock != NULL) {
        xSemaphoreTake(s_voice_fd_lock, portMAX_DELAY);
        if (s_active_fd >= 0) {
            (void)shutdown(s_active_fd, SHUT_RDWR);
        }
        xSemaphoreGive(s_voice_fd_lock);
    }
}

/* Snapshot jb/ref_enabled under s->state_lock BEFORE entering critical section (M-7). */
static void sync_stats_from_session(voice_session_t *s, bool active)
{
    net_voice_stats_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.port = NET_VOICE_PORT;
    snap.active = active;
    if (s != NULL && s->state_lock != NULL) {
        xSemaphoreTake(s->state_lock, portMAX_DELAY);
        snap.ref_enabled = s->ref_enabled;
        snap.gen = s->jb.active_gen;
        snap.rx_frames = s->jb.rx_frames;
        snap.tx_frames = s->jb.tx_frames;
        snap.stale_dropped = s->jb.stale_dropped;
        snap.underruns = s->jb.underruns;
        snap.overruns = s->jb.overruns;
        snap.barge_ins = s->barge_ins;
        xSemaphoreGive(s->state_lock);
    }
    portENTER_CRITICAL(&s_vstats_mux);
    s_vstats = snap;
    portEXIT_CRITICAL(&s_vstats_mux);
}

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

static bool recv_exact_poll(int fd, uint8_t *dst, size_t len, volatile bool *stop_flag)
{
    size_t got = 0;
    while (got < len && !(*stop_flag)) {
        const ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0) return false;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            continue;
        }
        return false;
    }
    return got == len;
}

static bool ws_send_server(voice_session_t *s, uint8_t opcode, const uint8_t *payload, size_t len)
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
    xSemaphoreTake(s->ws_tx_lock, portMAX_DELAY);
    bool ok = send_all(s->fd, hdr, hlen);
    if (ok && len > 0) {
        ok = send_all(s->fd, payload, len);
    }
    xSemaphoreGive(s->ws_tx_lock);
    return ok;
}

static bool ws_send_text(voice_session_t *s, const char *txt)
{
    return ws_send_server(s, 0x1u, (const uint8_t *)txt, strlen(txt));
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
                         digest, sizeof(digest), &dlen) != PSA_SUCCESS || dlen != 20) {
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

static void voice_tx_task(void *arg)
{
    voice_session_t *s = (voice_session_t *)arg;

    while (!s->stop) {
        bool play_active = false;
        int got = 0;
        xSemaphoreTake(s->state_lock, portMAX_DELAY);
        got = face_voice_jitter_pop(&s->jb, s->tx_pcm16, &play_active);
        s->play_active = play_active;
        if (play_active) {
            face_voice_ref_push(&s->ref, s->tx_pcm16);
        } else {
            face_voice_ref_clear(&s->ref);
        }
        xSemaphoreGive(s->state_lock);

        if (play_active) {
            const size_t n44 = face_voice_up_process(&s->up, s->tx_pcm16, FACE_VOICE_FRAME_SAMPLES,
                                                     s->tx_pcm44, 1024);
            audio_notify_level(got ? face_voice_rms_level(s->tx_pcm16, FACE_VOICE_FRAME_SAMPLES) : 0.0f);
            if (n44 > 0) {
                if (audio_duplex_write_44k(s->tx_pcm44, n44) != ESP_OK) {
                    s->stop = true;
                    break;
                }
            }
        } else {
            audio_notify_level(0.0f);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    audio_notify_level(0.0f);
    xSemaphoreGive(s->tx_done_sem);
    vTaskDelete(NULL);
}

static void voice_rx_task(void *arg)
{
    voice_session_t *s = (voice_session_t *)arg;
    int slot_hint = -1;
    bool first = true;

    while (!s->stop) {
        if (audio_duplex_read_44k(s->rx_mic44, 256, &slot_hint) != ESP_OK) {
            s->stop = true;
            break;
        }
        if (first) {
            first = false;
            continue;
        }
        const size_t n16 = face_voice_down_push(&s->dn, s->rx_mic44, 256,
                                                s->rx_mic16, FACE_VOICE_FRAME_SAMPLES * 2);
        const size_t frames = n16 / FACE_VOICE_FRAME_SAMPLES;
        for (size_t f = 0; f < frames && !s->stop; f++) {
            uint8_t flags = FACE_VOICE_FLAG_UPLINK;
            bool has_ref = false;
            uint16_t gen = 1;
            xSemaphoreTake(s->state_lock, portMAX_DELAY);
            gen = s->jb.active_gen;
            if (s->play_active) flags |= FACE_VOICE_FLAG_PLAY_ACTIVE;
            if (s->ref_enabled && face_voice_ref_pop(&s->ref, s->rx_ref16)) {
                has_ref = true;
                flags |= FACE_VOICE_FLAG_HAS_REF;
            }
            xSemaphoreGive(s->state_lock);

            face_voice_hdr_t hdr = {
                .version = 1,
                .flags = flags,
                .gen = gen,
                .seq = s->up_seq++,
                .ts_ms = (uint32_t)(esp_timer_get_time() / 1000LL),
            };
            face_voice_hdr_pack(s->up_pkt, &hdr);
            size_t payload_bytes = FACE_VOICE_HDR_SIZE;
            memcpy(s->up_pkt + payload_bytes, s->rx_mic16 + f * FACE_VOICE_FRAME_SAMPLES,
                   FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
            payload_bytes += FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t);
            if (has_ref) {
                memcpy(s->up_pkt + payload_bytes, s->rx_ref16,
                       FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t));
                payload_bytes += FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t);
            }
            if (!ws_send_server(s, 0x2u, s->up_pkt, payload_bytes)) {
                s->stop = true;
                break;
            }
        }
    }
    xSemaphoreGive(s->rx_done_sem);
    vTaskDelete(NULL);
}

static uint16_t parse_u16_field(const char *txt, const char *key, uint16_t def)
{
    const char *p = strstr(txt, key);
    if (!p) return def;
    p += strlen(key);
    while (*p == ' ' || *p == ':' || *p == '"') p++;
    const long v = strtol(p, NULL, 10);
    if (v <= 0 || v > 65535) return def;
    return (uint16_t)v;
}

static void handle_text_ctrl(voice_session_t *s, const char *txt)
{
    if (strstr(txt, "\"barge_in\"") != NULL || strstr(txt, "\"flush\"") != NULL) {
        xSemaphoreTake(s->state_lock, portMAX_DELAY);
        const uint16_t cur = s->jb.active_gen;
        const uint16_t nxt = parse_u16_field(txt, "\"gen\"", (uint16_t)(cur + 1u));
        const uint32_t flushed = face_voice_jitter_barge_in(&s->jb, nxt);
        face_voice_ref_clear(&s->ref);
        s->barge_ins++;
        xSemaphoreGive(s->state_lock);

        char ack[128];
        snprintf(ack, sizeof(ack),
                 "{\"type\":\"barge_in_ack\",\"gen\":%u,\"flushed\":%u}",
                 (unsigned)nxt, (unsigned)flushed);
        (void)ws_send_text(s, ack);
        sync_stats_from_session(s, true);
    } else if (strstr(txt, "\"config\"") != NULL) {
        bool ref_en = true;
        xSemaphoreTake(s->state_lock, portMAX_DELAY);
        if (strstr(txt, "\"ref\":false") != NULL || strstr(txt, "\"ref\": false") != NULL) {
            s->ref_enabled = false;
        } else if (strstr(txt, "\"ref\":true") != NULL || strstr(txt, "\"ref\": true") != NULL) {
            s->ref_enabled = true;
        }
        ref_en = s->ref_enabled;
        xSemaphoreGive(s->state_lock);
        char ack[128];
        snprintf(ack, sizeof(ack), "{\"type\":\"config_ack\",\"ref\":%s}",
                 ref_en ? "true" : "false");
        (void)ws_send_text(s, ack);
        sync_stats_from_session(s, true);
    } else if (strstr(txt, "\"ping\"") != NULL) {
        (void)ws_send_text(s, "{\"type\":\"pong\"}");
    } else if (strstr(txt, "\"stop\"") != NULL) {
        s->stop = true;
    }
}

static void wait_worker_exit(SemaphoreHandle_t sem, const char *name)
{
    while (xSemaphoreTake(sem, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "waiting for %s teardown...", name);
    }
}

/* Caller already opened audio_duplex_open() and completed HTTP 101 upgrade (M-5). */
static void handle_voice_client(int cfd)
{
    voice_session_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s == NULL) {
        audio_duplex_close();
        close(cfd);
        return;
    }
    s->fd = cfd;
    s->ref_enabled = true;
    s->state_lock = xSemaphoreCreateMutex();
    s->ws_tx_lock = xSemaphoreCreateMutex();
    s->tx_done_sem = xSemaphoreCreateBinary();
    s->rx_done_sem = xSemaphoreCreateBinary();
    if (!s->state_lock || !s->ws_tx_lock || !s->tx_done_sem || !s->rx_done_sem) {
        if (s->state_lock) vSemaphoreDelete(s->state_lock);
        if (s->ws_tx_lock) vSemaphoreDelete(s->ws_tx_lock);
        if (s->tx_done_sem) vSemaphoreDelete(s->tx_done_sem);
        if (s->rx_done_sem) vSemaphoreDelete(s->rx_done_sem);
        free(s);
        audio_duplex_close();
        close(cfd);
        return;
    }
    if (!ensure_voice_fd_lock()) {
        vSemaphoreDelete(s->state_lock);
        vSemaphoreDelete(s->ws_tx_lock);
        vSemaphoreDelete(s->tx_done_sem);
        vSemaphoreDelete(s->rx_done_sem);
        free(s);
        audio_duplex_close();
        close(cfd);
        return;
    }
    face_voice_jitter_init(&s->jb, 1u);
    face_voice_up_init(&s->up);
    face_voice_down_init(&s->dn);
    face_voice_ref_init(&s->ref);

    xSemaphoreTake(s_voice_fd_lock, portMAX_DELAY);
    s_active_fd = cfd;
    xSemaphoreGive(s_voice_fd_lock);
    portENTER_CRITICAL(&s_vstats_mux);
    s_active_session = s;
    portEXIT_CRITICAL(&s_vstats_mux);
    sync_stats_from_session(s, true);

    bool tx_ok = false;
    bool rx_ok = false;
    static const char ready[] =
        "{\"type\":\"ready\",\"sample_rate\":16000,\"frame_ms\":20,\"ref\":true,\"gen\":1}";
    if (!ws_send_text(s, ready)) {
        goto teardown;
    }

    tx_ok = (xTaskCreatePinnedToCore(voice_tx_task, "voice_tx", 8192, s, 4, NULL, 0) == pdPASS);
    rx_ok = (xTaskCreatePinnedToCore(voice_rx_task, "voice_rx", 8192, s, 4, NULL, 0) == pdPASS);
    if (!tx_ok || !rx_ok) {
        s->stop = true;
        (void)shutdown(cfd, SHUT_RDWR);
        goto teardown;
    }

    ESP_LOGI(TAG, "full-duplex voice session started on :%d", NET_VOICE_PORT);
    uint8_t *rx_payload = heap_caps_malloc(VOICE_MAX_WS_PAYLOAD + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rx_payload == NULL) rx_payload = malloc(VOICE_MAX_WS_PAYLOAD + 1);
    if (rx_payload != NULL) {
        while (!s->stop) {
            uint8_t fh[2];
            if (!recv_exact_poll(cfd, fh, 2, &s->stop)) {
                break;
            }
            const bool fin = (fh[0] & 0x80u) != 0;
            const uint8_t opcode = fh[0] & 0x0Fu;
            const bool masked = (fh[1] & 0x80u) != 0;
            size_t plen = fh[1] & 0x7Fu;
            /* Reject fragmented or continuation frames cleanly (M-6). */
            if (!fin || opcode == 0x0u) {
                (void)ws_send_server(s, 0x8u, NULL, 0);
                break;
            }
            if (opcode >= 0x8u && plen > 125u) {
                (void)ws_send_server(s, 0x8u, NULL, 0);
                break;
            }
            if (plen == 126u) {
                uint8_t ext[2];
                if (!recv_exact_poll(cfd, ext, 2, &s->stop)) break;
                plen = ((size_t)ext[0] << 8) | (size_t)ext[1];
            } else if (plen == 127u) {
                (void)ws_send_server(s, 0x8u, NULL, 0);
                break; /* unsupported jumbo frame */
            }
            if (plen > VOICE_MAX_WS_PAYLOAD) {
                (void)ws_send_server(s, 0x8u, NULL, 0);
                break;
            }
            uint8_t mask[4] = { 0 };
            if (masked && !recv_exact_poll(cfd, mask, 4, &s->stop)) break;
            if (plen > 0 && !recv_exact_poll(cfd, rx_payload, plen, &s->stop)) break;
            if (masked) {
                for (size_t i = 0; i < plen; i++) rx_payload[i] ^= mask[i & 3u];
            }
            rx_payload[plen] = '\0';

            if (opcode == 0x8u) { /* CLOSE */
                (void)ws_send_server(s, 0x8u, NULL, 0);
                break;
            } else if (opcode == 0x9u) { /* PING */
                (void)ws_send_server(s, 0xAu, rx_payload, plen);
            } else if (opcode == 0x1u) { /* TEXT control */
                handle_text_ctrl(s, (const char *)rx_payload);
            } else if (opcode == 0x2u) { /* BINARY VCVA PCM16 */
                face_voice_hdr_t vh;
                if (face_voice_hdr_unpack(rx_payload, plen, &vh) == 0 &&
                    plen > FACE_VOICE_HDR_SIZE) {
                    const size_t pcm_bytes = plen - FACE_VOICE_HDR_SIZE;
                    /* Strict length check BEFORE mutating BARGE_IN or jitter state (M-6). */
                    if ((pcm_bytes % sizeof(int16_t)) == 0 &&
                        pcm_bytes <= FACE_VOICE_FRAME_SAMPLES * sizeof(int16_t)) {
                        const size_t samples = pcm_bytes / sizeof(int16_t);
                        xSemaphoreTake(s->state_lock, portMAX_DELAY);
                        if (vh.flags & FACE_VOICE_FLAG_BARGE_IN) {
                            (void)face_voice_jitter_barge_in(&s->jb, vh.gen);
                            face_voice_ref_clear(&s->ref);
                            s->barge_ins++;
                        }
                        (void)face_voice_jitter_push(&s->jb, vh.gen,
                                                     (const int16_t *)(rx_payload + FACE_VOICE_HDR_SIZE),
                                                     samples);
                        xSemaphoreGive(s->state_lock);
                        sync_stats_from_session(s, true);
                    }
                }
            }
        }
        free(rx_payload);
    }

teardown:
    /* Unblock any in-flight send()/recv() BEFORE joining both tasks (C-2, R2-M2). */
    s->stop = true;
    xSemaphoreTake(s_voice_fd_lock, portMAX_DELAY);
    (void)shutdown(cfd, SHUT_RDWR);
    xSemaphoreGive(s_voice_fd_lock);
    if (tx_ok) wait_worker_exit(s->tx_done_sem, "voice_tx");
    if (rx_ok) wait_worker_exit(s->rx_done_sem, "voice_rx");

    portENTER_CRITICAL(&s_vstats_mux);
    if (s_active_session == s) {
        s_active_session = NULL;
    }
    portEXIT_CRITICAL(&s_vstats_mux);

    sync_stats_from_session(s, false);
    audio_duplex_close();
    xSemaphoreTake(s_voice_fd_lock, portMAX_DELAY);
    if (s_active_fd == cfd) {
        s_active_fd = -1;
    }
    close(cfd);
    xSemaphoreGive(s_voice_fd_lock);
    vSemaphoreDelete(s->state_lock);
    vSemaphoreDelete(s->ws_tx_lock);
    vSemaphoreDelete(s->tx_done_sem);
    vSemaphoreDelete(s->rx_done_sem);
    free(s);
    ESP_LOGI(TAG, "full-duplex voice session closed");
}

static void voice_server_task(void *arg)
{
    (void)arg;
    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "voice socket() failed");
        net_mark_voice_stopped();
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(NET_VOICE_PORT),
    };
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 2) != 0) {
        ESP_LOGE(TAG, "voice bind/listen on :%d failed", NET_VOICE_PORT);
        close(listen_fd);
        net_mark_voice_stopped();
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "full-duplex voice WS server listening on :%d/ws/voice", NET_VOICE_PORT);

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
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        struct timeval rtv = { .tv_sec = 2, .tv_usec = 0 };
        struct timeval stv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

        char req[1024];
        if (!net_read_http_headers(cfd, req, sizeof(req), 2000)) {
            close(cfd);
            continue;
        }

        if (strncmp(req, "GET /ws/voice ", 14) != 0 &&
            strncmp(req, "GET /ws/voice?", 14) != 0 &&
            strncmp(req, "GET / ", 6) != 0 &&
            strncmp(req, "GET /?", 6) != 0) {
            static const char bad[] = "HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\nnot found\n";
            (void)send_all(cfd, bad, sizeof(bad) - 1);
            close(cfd);
            continue;
        }
        if (!net_check_raw_req_auth(req)) {
            static const char unauth[] = "HTTP/1.1 401 Unauthorized\r\nConnection: close\r\n\r\nunauthorized\n";
            (void)send_all(cfd, unauth, sizeof(unauth) - 1);
            close(cfd);
            continue;
        }
        char accept_b64[48];
        if (!compute_ws_accept(req, accept_b64, sizeof(accept_b64))) {
            static const char bad[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\nws handshake failed\n";
            (void)send_all(cfd, bad, sizeof(bad) - 1);
            close(cfd);
            continue;
        }

        /* Acquire busy flag + audio_duplex_open() BEFORE sending HTTP 101 (M-5). */
        bool busy = false;
        portENTER_CRITICAL(&s_vstats_mux);
        if (s_voice_busy) {
            busy = true;
        } else {
            s_voice_busy = true;
        }
        portEXIT_CRITICAL(&s_vstats_mux);

        if (busy || audio_duplex_open() != ESP_OK) {
            if (!busy) {
                portENTER_CRITICAL(&s_vstats_mux);
                s_voice_busy = false;
                portEXIT_CRITICAL(&s_vstats_mux);
            }
            static const char conflict[] = "HTTP/1.1 409 Conflict\r\nConnection: close\r\n\r\naudio busy\n";
            (void)send_all(cfd, conflict, sizeof(conflict) - 1);
            close(cfd);
            continue;
        }

        char resp[256];
        const int rlen = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 101 Switching Protocols\r\n"
                                  "Upgrade: websocket\r\n"
                                  "Connection: Upgrade\r\n"
                                  "Sec-WebSocket-Accept: %s\r\n\r\n",
                                  accept_b64);
        if (rlen <= 0 || !send_all(cfd, resp, (size_t)rlen)) {
            audio_duplex_close();
            portENTER_CRITICAL(&s_vstats_mux);
            s_voice_busy = false;
            portEXIT_CRITICAL(&s_vstats_mux);
            close(cfd);
            continue;
        }

        /* Short recv timeout so RX loop checks s->stop responsively. */
        struct timeval poll_tv = { .tv_sec = 0, .tv_usec = 100000 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &poll_tv, sizeof(poll_tv));
        handle_voice_client(cfd);

        portENTER_CRITICAL(&s_vstats_mux);
        s_voice_busy = false;
        portEXIT_CRITICAL(&s_vstats_mux);
    }
}

esp_err_t net_voice_start(void)
{
    return (xTaskCreatePinnedToCore(voice_server_task, "voice_srv", 8192, NULL, 4, NULL, 0) == pdPASS)
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
