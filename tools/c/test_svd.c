/*
 * test_svd.c — Comprehensive offline + loopback mock HTTP/WS test suite for:
 *   - face-stream (tools/c/face_stream.c)
 *   - face-voice  (tools/c/face_voice.c)
 *   - face-desk   (tools/c/face_desk.c)
 *
 * Locates compiled binaries via KAG_BIN_DIR env var, optional CLI args, or
 * dirname(argv[0]). Runs cleanly under both -O2 and ASan/UBSan/LSan.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_client.h"
#include "kag_dsp.h"
#include "kag_fs.h"
#include "kag_json.h"
#include "kag_media.h"
#include "kag_net.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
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

static char g_bin_stream[512];
static char g_bin_voice[512];
static char g_bin_desk[512];
static char g_bin_os[512];

static void rm_rf_dir(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        (void)unlink(path);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s/%s", path, ent->d_name);
        struct stat st;
        if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
            rm_rf_dir(sub);
        } else {
            (void)unlink(sub);
        }
    }
    closedir(d);
    (void)rmdir(path);
}

/* ============================================================================
 * Subprocess Runner (fork/execv, non-blocking poll capture, clean reaping)
 * ============================================================================ */

static int run_bin(char *const argv[], int timeout_ms, int *exit_code,
                   char **stdout_out, char **stderr_out) {
    if (exit_code) *exit_code = -1;
    if (stdout_out) *stdout_out = NULL;
    if (stderr_out) *stderr_out = NULL;

    int op[2], ep[2];
    if (pipe(op) != 0) return -1;
    if (pipe(ep) != 0) { close(op[0]); close(op[1]); return -1; }

    pid_t pid = fork();
    if (pid < 0) {
        close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);
        return -1;
    }
    if (pid == 0) {
        close(op[0]); dup2(op[1], STDOUT_FILENO); close(op[1]);
        close(ep[0]); dup2(ep[1], STDERR_FILENO); close(ep[1]);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        execv(argv[0], argv);
        _exit(127);
    }

    close(op[1]);
    close(ep[1]);
    int rfd_o = op[0], rfd_e = ep[0];
    fcntl(rfd_o, F_SETFL, O_NONBLOCK);
    fcntl(rfd_e, F_SETFL, O_NONBLOCK);

    kag_buf_t bo, be;
    kag_buf_init(&bo);
    kag_buf_init(&be);
    int64_t deadline = kag_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 20000);
    bool timed_out = false;

    while (rfd_o >= 0 || rfd_e >= 0) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) { timed_out = true; break; }
        struct pollfd pfds[2];
        int nfds = 0, io = -1, ie = -1;
        if (rfd_o >= 0) { io = nfds; pfds[nfds].fd = rfd_o; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        if (rfd_e >= 0) { ie = nfds; pfds[nfds].fd = rfd_e; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        int pr = poll(pfds, (nfds_t)nfds, rem > 100 ? 100 : (int)rem);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr == 0) continue;

        if (io >= 0 && (pfds[io].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t tmp[4096];
            ssize_t r = read(rfd_o, tmp, sizeof(tmp));
            if (r > 0) (void)kag_buf_append(&bo, tmp, (size_t)r);
            else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { close(rfd_o); rfd_o = -1; }
        }
        if (ie >= 0 && (pfds[ie].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t tmp[4096];
            ssize_t r = read(rfd_e, tmp, sizeof(tmp));
            if (r > 0) (void)kag_buf_append(&be, tmp, (size_t)r);
            else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { close(rfd_e); rfd_e = -1; }
        }
    }
    if (rfd_o >= 0) close(rfd_o);
    if (rfd_e >= 0) close(rfd_e);

    int status = 0;
    if (timed_out) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        kag_buf_free(&bo);
        kag_buf_free(&be);
        return -1;
    }
    while (waitpid(pid, &status, 0) < 0) { if (errno != EINTR) break; }
    if (exit_code) *exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;

    char nul = '\0';
    (void)kag_buf_append(&bo, &nul, 1);
    (void)kag_buf_append(&be, &nul, 1);
    if (stdout_out) *stdout_out = (char *)bo.data; else kag_buf_free(&bo);
    if (stderr_out) *stderr_out = (char *)be.data; else kag_buf_free(&be);
    return 0;
}

/* ============================================================================
 * Shared POSIX Loopback Socket & RFC 6455 Server Helpers
 * ============================================================================ */

static int make_listen_sock(uint16_t *port_out) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 16) != 0) {
        close(fd);
        return -1;
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
        close(fd);
        return -1;
    }
    *port_out = ntohs(addr.sin_port);
    return fd;
}

static int accept_with_timeout(int lfd, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = lfd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return -1;
    return accept(lfd, NULL, NULL);
}

static int ws_server_handshake(int cfd, kag_buf_t *rx, char **hdr_out) {
    *hdr_out = NULL;
    uint8_t tmp[2048];
    int64_t dl = kag_monotonic_ms() + 4000;
    ssize_t hdr_pos = -1;
    while (hdr_pos < 0 && kag_monotonic_ms() < dl) {
        struct pollfd pfd = { cfd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 200);
        if (pr <= 0) continue;
        ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
        if (r <= 0) return -1;
        if (kag_buf_append(rx, tmp, (size_t)r) != 0) return -1;
        for (size_t i = 0; i + 4 <= rx->len; i++) {
            if (memcmp(rx->data + i, "\r\n\r\n", 4) == 0) {
                hdr_pos = (ssize_t)i;
                break;
            }
        }
    }
    if (hdr_pos < 0) return -1;

    char *hdr = (char *)malloc((size_t)hdr_pos + 1);
    if (!hdr) return -1;
    memcpy(hdr, rx->data, (size_t)hdr_pos);
    hdr[hdr_pos] = '\0';
    kag_buf_consume(rx, (size_t)hdr_pos + 4);

    const char *kp = strstr(hdr, "Sec-WebSocket-Key:");
    if (!kp) { free(hdr); return -1; }
    kp += strlen("Sec-WebSocket-Key:");
    while (*kp == ' ') kp++;
    char key[128] = {0};
    size_t ki = 0;
    while (kp[ki] && kp[ki] != '\r' && kp[ki] != '\n' && ki + 1 < sizeof(key)) {
        key[ki] = kp[ki];
        ki++;
    }
    key[ki] = '\0';

    char kg[200];
    int kglen = snprintf(kg, sizeof(kg), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    uint8_t sha[20];
    kag_sha1((const uint8_t *)kg, (size_t)kglen, sha);
    char *acc = kag_b64_encode(sha, 20, NULL);
    if (!acc) { free(hdr); return -1; }

    char resp[512];
    int rlen = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 101 Switching Protocols\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: %s\r\n\r\n", acc);
    free(acc);
    if (kag_tcp_send_all(cfd, resp, (size_t)rlen) != KAG_NET_OK) {
        free(hdr);
        return -1;
    }
    *hdr_out = hdr;
    return 0;
}

static int ws_server_send(int cfd, uint8_t opcode, const uint8_t *pay, size_t plen) {
    uint8_t hdr[10];
    size_t hlen = 0;
    hdr[0] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (plen < 126) {
        hdr[1] = (uint8_t)plen;
        hlen = 2;
    } else if (plen <= 65535) {
        hdr[1] = 126u;
        hdr[2] = (uint8_t)(plen >> 8);
        hdr[3] = (uint8_t)(plen & 0xFFu);
        hlen = 4;
    } else {
        hdr[1] = 127u;
        uint64_t l64 = (uint64_t)plen;
        for (int i = 0; i < 8; i++) hdr[2 + i] = (uint8_t)((l64 >> ((7 - i) * 8)) & 0xFFu);
        hlen = 10;
    }
    if (kag_tcp_send_all(cfd, hdr, hlen) != KAG_NET_OK) return -1;
    if (plen > 0 && kag_tcp_send_all(cfd, pay, plen) != KAG_NET_OK) return -1;
    return 0;
}

/* Returns 1 on frame, 0 on timeout, -1 on EOF/error/close. */
static int ws_server_recv(int cfd, kag_buf_t *rx, uint8_t *op_out,
                          uint8_t **pay_out, size_t *plen_out, int timeout_ms) {
    *pay_out = NULL;
    *plen_out = 0;
    int64_t dl = kag_monotonic_ms() + timeout_ms;

    while (true) {
        if (rx->len >= 2) {
            uint8_t b0 = rx->data[0];
            uint8_t b1 = rx->data[1];
            uint8_t op = (uint8_t)(b0 & 0x0Fu);
            bool masked = (b1 & 0x80u) != 0;
            uint64_t plen = (uint64_t)(b1 & 0x7Fu);
            size_t off = 2;
            bool have_hdr = true;
            if (plen == 126u) {
                if (rx->len < off + 2) have_hdr = false;
                else { plen = ((uint64_t)rx->data[off] << 8) | rx->data[off + 1]; off += 2; }
            } else if (plen == 127u) {
                if (rx->len < off + 8) have_hdr = false;
                else {
                    plen = 0;
                    for (int i = 0; i < 8; i++) plen = (plen << 8) | rx->data[off + (size_t)i];
                    off += 8;
                }
            }
            if (have_hdr) {
                size_t total = off + (masked ? 4u : 0u) + (size_t)plen;
                if (rx->len >= total) {
                    uint8_t mask[4] = {0};
                    if (masked) { memcpy(mask, rx->data + off, 4); off += 4; }
                    uint8_t *pay = (uint8_t *)malloc((size_t)plen + 1);
                    if (!pay) return -1;
                    if (plen > 0) {
                        memcpy(pay, rx->data + off, (size_t)plen);
                        if (masked) {
                            for (size_t i = 0; i < (size_t)plen; i++) pay[i] ^= mask[i & 3u];
                        }
                    }
                    pay[plen] = '\0';
                    kag_buf_consume(rx, total);
                    if (op == KAG_WS_OP_CLOSE) { free(pay); return -1; }
                    *op_out = op;
                    *pay_out = pay;
                    *plen_out = (size_t)plen;
                    return 1;
                }
            }
        }
        int64_t rem = dl - kag_monotonic_ms();
        if (rem <= 0) return 0;
        struct pollfd pfd = { cfd, POLLIN, 0 };
        int pr = poll(&pfd, 1, rem > 100 ? 100 : (int)rem);
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        if (pr == 0) continue;
        uint8_t tmp[8192];
        ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
        if (r <= 0) return -1;
        if (kag_buf_append(rx, tmp, (size_t)r) != 0) return -1;
    }
}

/* ============================================================================
 * 1. face-stream Test Suite (CLI, dry-run, JPEG/GIF image, live :83 VCSD WS)
 * ============================================================================ */

typedef struct {
    int  lfd;
    bool dismiss_after_2;
    bool saw_token;
    bool saw_config_pip;
    bool saw_stop;
    int  valid_vcsd_frames;
    bool seq_monotonic;
    bool decoded_pip_size_ok;
} mock_display_t;

static void *mock_display_server(void *arg) {
    mock_display_t *st = (mock_display_t *)arg;
    int cfd = accept_with_timeout(st->lfd, 8000);
    if (cfd < 0) return NULL;

    kag_buf_t rx;
    kag_buf_init(&rx);
    char *hdr = NULL;
    if (ws_server_handshake(cfd, &rx, &hdr) != 0) {
        kag_buf_free(&rx);
        close(cfd);
        return NULL;
    }
    st->saw_token = (strstr(hdr, "token=stream-tok") != NULL &&
                     strstr(hdr, "Authorization: Bearer stream-tok") != NULL);
    free(hdr);

    const char *ready = "{\"type\":\"ready\",\"max_jpeg_bytes\":262144}";
    (void)ws_server_send(cfd, KAG_WS_OP_TEXT, (const uint8_t *)ready, strlen(ready));

    st->seq_monotonic = true;
    uint16_t expected_seq = 0;

    int64_t dl = kag_monotonic_ms() + 10000;
    while (kag_monotonic_ms() < dl) {
        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rc = ws_server_recv(cfd, &rx, &op, &pay, &plen, 200);
        if (rc == 0) continue;
        if (rc < 0) break;

        if (op == KAG_WS_OP_TEXT) {
            kag_json_t *j = kag_json_parse((const char *)pay, plen, NULL);
            if (j) {
                const char *tp = kag_json_get_str(j, "type", "");
                if (strcmp(tp, "config") == 0) {
                    st->saw_config_pip = (kag_json_get_bool(j, "pip", false) &&
                                          strcmp(kag_json_get_str(j, "caption", ""), "Mock PiP") == 0);
                } else if (strcmp(tp, "stop") == 0) {
                    st->saw_stop = true;
                    kag_json_free(j);
                    free(pay);
                    break;
                }
                kag_json_free(j);
            }
        } else if (op == KAG_WS_OP_BINARY) {
            kag_vcsd_frame_t vf;
            if (kag_vcsd_unpack(pay, plen, &vf, NULL, 0) == 0 &&
                vf.pip == true && vf.dismiss_on_touch == true &&
                kag_is_valid_jpeg(vf.jpeg, vf.jpeg_len)) {
                if (vf.seq != expected_seq) st->seq_monotonic = false;
                expected_seq++;
                if (st->valid_vcsd_frames == 0) {
                    uint8_t *rgb = NULL;
                    int dw = 0, dh = 0;
                    if (kag_jpeg_decode_rgb24(vf.jpeg, vf.jpeg_len, &rgb, &dw, &dh) == 0) {
                        st->decoded_pip_size_ok = (dw == 656 && dh == 540);
                        free(rgb);
                    }
                }
                st->valid_vcsd_frames++;
                if (st->dismiss_after_2 && st->valid_vcsd_frames == 2) {
                    const char *dm = "{\"type\":\"dismissed\"}";
                    (void)ws_server_send(cfd, KAG_WS_OP_TEXT, (const uint8_t *)dm, strlen(dm));
                }
            }
        }
        free(pay);
    }

    kag_buf_free(&rx);
    close(cfd);
    return NULL;
}

static int write_tiny_gif(const char *path) {
    /* Minimal valid 2-frame 4x4 GIF89a */
    kag_buf_t b;
    kag_buf_init(&b);
    const uint8_t hdr[] = {
        'G','I','F','8','9','a', 4,0, 4,0, 0x91,0,0,
        0x10,0x20,0x30, 0xE0,0x40,0x40, 0x40,0xE0,0x40, 0x40,0x40,0xE0
    };
    kag_buf_append(&b, hdr, sizeof(hdr));
    for (int f = 0; f < 2; f++) {
        const uint8_t gce[8] = { 0x21,0xF9,0x04,0x04, 10,0, 0,0 };
        const uint8_t id[10] = { 0x2C, 0,0,0,0, 4,0,4,0, 0 };
        kag_buf_append(&b, gce, sizeof(gce));
        kag_buf_append(&b, id, sizeof(id));
        uint8_t mcs = 8;
        kag_buf_append(&b, &mcs, 1);
        uint8_t lzw[21]; memset(lzw, 0, sizeof(lzw));
        uint32_t codes[18];
        codes[0] = 256;
        for (int p = 0; p < 16; p++) codes[1 + p] = (uint32_t)(f & 3);
        codes[17] = 257;
        int bp = 0;
        for (int c = 0; c < 18; c++) {
            for (int bit = 0; bit < 9; bit++) {
                if ((codes[c] >> bit) & 1u) lzw[bp >> 3] |= (uint8_t)(1u << (bp & 7));
                bp++;
            }
        }
        uint8_t sz = (uint8_t)sizeof(lzw), zero = 0;
        kag_buf_append(&b, &sz, 1);
        kag_buf_append(&b, lzw, sizeof(lzw));
        kag_buf_append(&b, &zero, 1);
    }
    uint8_t tr = 0x3Bu;
    kag_buf_append(&b, &tr, 1);
    int rc = kag_write_file_atomic(path, b.data, b.len, true, NULL, 0);
    kag_buf_free(&b);
    return rc;
}

static void test_face_stream(void) {
    printf("[test] face-stream...\n");
    int ec = -1;
    char *so = NULL, *se = NULL;

    /* 1. --help */
    char *av_help[] = { g_bin_stream, (char *)"--help", NULL };
    CHECK(run_bin(av_help, 5000, &ec, &so, &se) == 0 && ec == 0 &&
          so && strstr(so, "--demo") != NULL && strstr(so, "--pip") != NULL &&
          strstr(so, "--max-frames") != NULL,
          "face-stream --help exits 0 with expected flags");
    free(so); free(se);

    /* 2. --dry-run (--demo --pip --max-frames 5) */
    char *av_dry[] = {
        g_bin_stream, (char *)"--demo", (char *)"--pip",
        (char *)"--max-frames", (char *)"5", (char *)"--dry-run", NULL
    };
    CHECK(run_bin(av_dry, 15000, &ec, &so, &se) == 0 && ec == 0,
          "face-stream --demo --pip --max-frames 5 --dry-run exits 0 (err=%s)", se ? se : "");
    kag_json_t *dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_bool(dj, "dry_run", false) &&
          kag_json_get_bool(dj, "pip", false) &&
          kag_json_get_int(dj, "frames", 0) == 5 &&
          kag_json_get_int(dj, "vcsd_header_bytes", 0) == 12 &&
          kag_json_get_int(dj, "avg_jpeg_bytes", 0) > 1000,
          "face-stream --dry-run JSON report valid");
    kag_json_free(dj);
    free(so); free(se);

    /* 3. --image JPEG (libjpeg path: small 1:1 AND large downscaled letterbox) & GIF (ffmpeg path) --dry-run */
    char tmp_jpg[128], tmp_big_jpg[128], tmp_gif[128];
    snprintf(tmp_jpg, sizeof(tmp_jpg), "/tmp/svd-img-%lu.jpg", (unsigned long)getpid());
    snprintf(tmp_big_jpg, sizeof(tmp_big_jpg), "/tmp/svd-big-%lu.jpg", (unsigned long)getpid());
    snprintf(tmp_gif, sizeof(tmp_gif), "/tmp/svd-img-%lu.gif", (unsigned long)getpid());
    uint8_t *sjpg = NULL;
    size_t sjpg_len = 0;
    CHECK(kag_make_synthetic_jpeg(160, 96, 1, 80, &sjpg, &sjpg_len) == 0 &&
          kag_write_file_atomic(tmp_jpg, sjpg, sjpg_len, true, NULL, 0) == 0,
          "created test JPEG for face-stream --image");
    free(sjpg);

    char *av_img[] = {
        g_bin_stream, (char *)"--image", tmp_jpg,
        (char *)"--max-frames", (char *)"3", (char *)"--dry-run", NULL
    };
    CHECK(run_bin(av_img, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-stream --image JPEG --dry-run exits 0 (err=%s)", se ? se : "");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) && kag_json_get_int(dj, "frames", 0) == 3,
          "face-stream --image JPEG produced 3 VCSD frames");
    kag_json_free(dj);
    free(so); free(se);

    /* Large JPEG (> 1024x600) exercises fixed-point bilinear letterbox resizer */
    sjpg = NULL; sjpg_len = 0;
    CHECK(kag_make_synthetic_jpeg(1280, 800, 2, 80, &sjpg, &sjpg_len) == 0 &&
          kag_write_file_atomic(tmp_big_jpg, sjpg, sjpg_len, true, NULL, 0) == 0,
          "created 1280x800 test JPEG for fixed-point letterbox test");
    free(sjpg);
    char *av_big_img[] = {
        g_bin_stream, (char *)"--image", tmp_big_jpg, (char *)"--pip",
        (char *)"--max-frames", (char *)"2", (char *)"--dry-run", NULL
    };
    CHECK(run_bin(av_big_img, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-stream --image 1280x800 --pip --dry-run exits 0 (err=%s)", se ? se : "");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_int(dj, "frames", 0) == 2 &&
          kag_json_get_int(dj, "avg_jpeg_bytes", 0) > 500,
          "face-stream --image 1280x800 downscaled cleanly to PiP VCSD frames");
    kag_json_free(dj);
    free(so); free(se);
    unlink(tmp_big_jpg);

    /* 3a. L10: Direct RGB pixel verification of fixed-point kag_fit_rgb24_letterbox() */
    {
        /* Constant color (checks channel order, active box bounds, and #10141E backdrop) */
        const int csw = 127, csh = 73, ctw = 64, cth = 48;
        uint8_t *csrc = (uint8_t *)malloc((size_t)csw * (size_t)csh * 3u);
        uint8_t *cdst = (uint8_t *)malloc((size_t)ctw * (size_t)cth * 3u);
        for (size_t i = 0; i < (size_t)csw * (size_t)csh; i++) {
            csrc[i * 3 + 0] = 0xD1u;
            csrc[i * 3 + 1] = 0x7Au;
            csrc[i * 3 + 2] = 0x29u;
        }
        kag_fit_rgb24_letterbox(csrc, csw, csh, cdst, ctw, cth);
        /* scale = min(64/127, 48/73) = 64/127 -> nw=64, nh=round(73*64/127)=37, ox=0, oy=5 */
        bool const_ok = true;
        for (int y = 0; y < cth && const_ok; y++) {
            for (int x = 0; x < ctw; x++) {
                const uint8_t *p = cdst + ((size_t)y * (size_t)ctw + (size_t)x) * 3u;
                bool inside = (y >= 5 && y < 5 + 37);
                uint8_t er = inside ? 0xD1u : 16u;
                uint8_t eg = inside ? 0x7Au : 20u;
                uint8_t eb = inside ? 0x29u : 30u;
                if (p[0] != er || p[1] != eg || p[2] != eb) {
                    const_ok = false;
                    break;
                }
            }
        }
        CHECK(const_ok, "L10 fixed-point letterbox preserves exact RGB channels and #10141E bars");
        free(csrc);
        free(cdst);

        /* Odd-dimension gradient & corners vs exact floating-point bilinear reference */
        const int gsw = 313, gsh = 197, gtw = 101, gth = 71;
        uint8_t *gsrc = (uint8_t *)malloc((size_t)gsw * (size_t)gsh * 3u);
        uint8_t *gdst = (uint8_t *)malloc((size_t)gtw * (size_t)gth * 3u);
        for (int y = 0; y < gsh; y++) {
            for (int x = 0; x < gsw; x++) {
                uint8_t *p = gsrc + ((size_t)y * (size_t)gsw + (size_t)x) * 3u;
                p[0] = (uint8_t)((x * 255) / (gsw - 1));
                p[1] = (uint8_t)((y * 255) / (gsh - 1));
                p[2] = (uint8_t)(((x + y) * 255) / (gsw + gsh - 2));
            }
        }
        kag_fit_rgb24_letterbox(gsrc, gsw, gsh, gdst, gtw, gth);
        double sc = (double)gtw / (double)gsw;
        double sy = (double)gth / (double)gsh;
        if (sy < sc) sc = sy;
        int nw = (int)llround((double)gsw * sc);
        int nh = (int)llround((double)gsh * sc);
        int ox = (gtw - nw) / 2;
        int oy = (gth - nh) / 2;
        int max_err = 0;
        for (int y = 0; y < nh; y++) {
            double fy = (double)y * (double)(gsh - 1) / (double)(nh - 1);
            int iy0 = (int)fy;
            int iy1 = (iy0 + 1 < gsh) ? (iy0 + 1) : iy0;
            double wy = fy - (double)iy0;
            for (int x = 0; x < nw; x++) {
                double fx = (double)x * (double)(gsw - 1) / (double)(nw - 1);
                int ix0 = (int)fx;
                int ix1 = (ix0 + 1 < gsw) ? (ix0 + 1) : ix0;
                double wx = fx - (double)ix0;
                const uint8_t *dp = gdst + ((size_t)(oy + y) * (size_t)gtw + (size_t)(ox + x)) * 3u;
                for (int ch = 0; ch < 3; ch++) {
                    double v00 = gsrc[((size_t)iy0 * (size_t)gsw + (size_t)ix0) * 3u + (size_t)ch];
                    double v10 = gsrc[((size_t)iy0 * (size_t)gsw + (size_t)ix1) * 3u + (size_t)ch];
                    double v01 = gsrc[((size_t)iy1 * (size_t)gsw + (size_t)ix0) * 3u + (size_t)ch];
                    double v11 = gsrc[((size_t)iy1 * (size_t)gsw + (size_t)ix1) * 3u + (size_t)ch];
                    double refv = (v00 * (1.0 - wx) + v10 * wx) * (1.0 - wy) +
                                  (v01 * (1.0 - wx) + v11 * wx) * wy;
                    int d = (int)dp[ch] - (int)llround(refv);
                    if (d < 0) d = -d;
                    if (d > max_err) max_err = d;
                }
            }
        }
        /* Exact corner checks (top-left = (0,0,0), bottom-right = (255,255,255)) */
        const uint8_t *tl = gdst + ((size_t)oy * (size_t)gtw + (size_t)ox) * 3u;
        const uint8_t *br = gdst + ((size_t)(oy + nh - 1) * (size_t)gtw + (size_t)(ox + nw - 1)) * 3u;
        CHECK(max_err <= 1 &&
              tl[0] == 0 && tl[1] == 0 && tl[2] == 0 &&
              br[0] == 255 && br[1] == 255 && br[2] == 255,
              "L10 fixed-point odd-dim gradient matches float bilinear within 1 LSB (max_err=%d)",
              max_err);
        free(gsrc);
        free(gdst);

        /* Degenerate 1x1, 1x17, 17x1 edge cases & 1:1 copy fast path */
        uint8_t px1[3] = { 42, 128, 220 };
        uint8_t out1[32 * 24 * 3];
        kag_fit_rgb24_letterbox(px1, 1, 1, out1, 32, 24);
        const uint8_t *c1 = out1 + ((size_t)11 * 32u + 15u) * 3u;
        CHECK(c1[0] == 42 && c1[1] == 128 && c1[2] == 220,
              "L10 1x1 letterbox places exact pixel centered with no OOB");

        uint8_t strip[17 * 3];
        for (int i = 0; i < 17; i++) {
            strip[i * 3 + 0] = (uint8_t)(i * 15);
            strip[i * 3 + 1] = (uint8_t)(240 - i * 15);
            strip[i * 3 + 2] = 99u;
        }
        uint8_t out_v[16 * 10 * 3];
        uint8_t out_h[10 * 16 * 3];
        kag_fit_rgb24_letterbox(strip, 1, 17, out_v, 16, 10);
        kag_fit_rgb24_letterbox(strip, 17, 1, out_h, 10, 16);
        /* 1x17 -> 1x10 centered at x=7, y=0..9; top=(0,240,99), bottom=(240,0,99) */
        const uint8_t *vt = out_v + ((size_t)0 * 16u + 7u) * 3u;
        const uint8_t *vb = out_v + ((size_t)9 * 16u + 7u) * 3u;
        /* 17x1 -> 10x1 centered at x=0..9, y=7; left=(0,240,99), right=(240,0,99) */
        const uint8_t *hl = out_h + ((size_t)7 * 10u + 0u) * 3u;
        const uint8_t *hr = out_h + ((size_t)7 * 10u + 9u) * 3u;
        CHECK(vt[0] == 0 && vt[1] == 240 && vt[2] == 99 &&
              vb[0] == 240 && vb[1] == 0 && vb[2] == 99 &&
              hl[0] == 0 && hl[1] == 240 && hl[2] == 99 &&
              hr[0] == 240 && hr[1] == 0 && hr[2] == 99,
              "L10 1x17 and 17x1 edge strips scale cleanly without OOB");
    }

    CHECK(write_tiny_gif(tmp_gif) == 0, "created test GIF for face-stream --image");
    char *av_gif[] = {
        g_bin_stream, (char *)"--image", tmp_gif, (char *)"--pip",
        (char *)"--max-frames", (char *)"3", (char *)"--dry-run", NULL
    };
    CHECK(run_bin(av_gif, 15000, &ec, &so, &se) == 0 && ec == 0,
          "face-stream --image GIF --dry-run exits 0 (err=%s)", se ? se : "");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) && kag_json_get_int(dj, "frames", 0) == 3,
          "face-stream --image GIF produced 3 VCSD frames via ffmpeg");
    kag_json_free(dj);
    free(so); free(se);
    unlink(tmp_jpg);
    unlink(tmp_gif);

    /* 3b. --video PATH via fork/execvp ffmpeg MJPEG pipe */
    char tmp_vid[128];
    snprintf(tmp_vid, sizeof(tmp_vid), "/tmp/svd-vid-%lu.mp4", (unsigned long)getpid());
    char *av_mkvid[] = {
        (char *)"/usr/bin/ffmpeg", (char *)"-loglevel", (char *)"error",
        (char *)"-f", (char *)"lavfi", (char *)"-i", (char *)"testsrc=duration=0.6:size=160x120:rate=10",
        (char *)"-pix_fmt", (char *)"yuv420p", (char *)"-y", tmp_vid, NULL
    };
    if (access("/usr/bin/ffmpeg", X_OK) == 0 &&
        run_bin(av_mkvid, 15000, &ec, &so, &se) == 0 && ec == 0) {
        free(so); free(se);
        char *av_vid[] = {
            g_bin_stream, (char *)"--video", tmp_vid,
            (char *)"--fps", (char *)"10", (char *)"--max-frames", (char *)"4",
            (char *)"--dry-run", NULL
        };
        CHECK(run_bin(av_vid, 15000, &ec, &so, &se) == 0 && ec == 0,
              "face-stream --video MP4 --dry-run exits 0 (err=%s)", se ? se : "");
        dj = so ? kag_json_parse_str(so, NULL) : NULL;
        CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
              strcmp(kag_json_get_str(dj, "mode", ""), "video") == 0 &&
              kag_json_get_int(dj, "frames", 0) == 4 &&
              kag_json_get_int(dj, "avg_jpeg_bytes", 0) > 500,
              "face-stream --video MP4 extracted 4 valid VCSD JPEG frames cleanly");
        kag_json_free(dj);
        free(so); free(se);
        unlink(tmp_vid);
    } else {
        free(so); free(se);
    }

    /* 4. Live mock :83/ws/display (--demo --pip --max-frames 5) */
    uint16_t port = 0;
    int lfd = make_listen_sock(&port);
    CHECK(lfd >= 0, "bound mock :83 display WS server on port %u", port);
    mock_display_t md;
    memset(&md, 0, sizeof(md));
    md.lfd = lfd;
    pthread_t thr;
    pthread_create(&thr, NULL, mock_display_server, &md);

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%u", (unsigned int)port);
    char *av_live[] = {
        g_bin_stream, (char *)"--host", (char *)"127.0.0.1", (char *)"--port", port_s,
        (char *)"--token", (char *)"stream-tok",
        (char *)"--demo", (char *)"--pip", (char *)"--caption", (char *)"Mock PiP",
        (char *)"--fps", (char *)"30", (char *)"--max-frames", (char *)"5", NULL
    };
    CHECK(run_bin(av_live, 15000, &ec, &so, &se) == 0 && ec == 0,
          "face-stream live mock WS exits 0 (err=%s)", se ? se : "");
    pthread_join(thr, NULL);
    close(lfd);

    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_int(dj, "frames_sent", 0) == 5 &&
          !kag_json_get_bool(dj, "dismissed", true),
          "face-stream live JSON confirms 5 frames_sent");
    kag_json_free(dj);
    free(so); free(se);

    CHECK(md.saw_token, "mock :83 verified ?token= and Bearer auth");
    CHECK(md.saw_config_pip, "mock :83 verified initial config pip=true caption='Mock PiP'");
    CHECK_EQ_INT(md.valid_vcsd_frames, 5, "mock :83 verified all 5 VCSD JPEG frames");
    CHECK(md.seq_monotonic, "mock :83 verified sequential VCSD seq 0..4");
    CHECK(md.decoded_pip_size_ok, "mock :83 decoded VCSD JPEG to exact 656x540 PiP size");
    CHECK(md.saw_stop, "mock :83 received clean stop message");

    /* 5. Live mock :83 tap-to-dismiss stops stream promptly */
    lfd = make_listen_sock(&port);
    memset(&md, 0, sizeof(md));
    md.lfd = lfd;
    md.dismiss_after_2 = true;
    pthread_create(&thr, NULL, mock_display_server, &md);
    snprintf(port_s, sizeof(port_s), "%u", (unsigned int)port);
    char *av_dis[] = {
        g_bin_stream, (char *)"--host", (char *)"127.0.0.1", (char *)"--port", port_s,
        (char *)"--token", (char *)"stream-tok",
        (char *)"--demo", (char *)"--pip", (char *)"--caption", (char *)"Mock PiP",
        (char *)"--fps", (char *)"10", (char *)"--max-frames", (char *)"30", NULL
    };
    CHECK(run_bin(av_dis, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-stream dismiss test exits 0");
    pthread_join(thr, NULL);
    close(lfd);
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "dismissed", false) &&
          kag_json_get_int(dj, "frames_sent", 99) < 10,
          "face-stream stopped early on server dismissed event");
    kag_json_free(dj);
    free(so); free(se);
}

/* ============================================================================
 * 2. face-voice Test Suite (CLI, dry-run DSP, mock :82 soak, TTS, Whisper+LLM)
 * ============================================================================ */

typedef struct {
    int         lfd;
    atomic_bool stop;
    bool        saw_agent_speaking;
    bool        saw_agent_idle;
    bool        saw_say;
    bool        saw_whisper_wav;
    bool        saw_llm_prompt;
    bool        saw_ptt_speak_stop;
    bool        saw_ptt_mic_start;
    bool        saw_ptt_mic_stop;
    bool        saw_ptt_speak_wav;
    bool        inject_shell_whisper;
    bool        ptt_thr_started;
    pthread_t   ptt_thr;
} mock_voice_http_t;

typedef struct {
    int cfd;
} ptt_ws_arg_t;

static void *ptt_ws_pusher(void *arg) {
    ptt_ws_arg_t *a = (ptt_ws_arg_t *)arg;
    int cfd = a->cfd;
    free(a);
    const char *hold = "{\"event\":\"touch_hold\"}";
    const char *up = "{\"event\":\"touch_up\"}";
    (void)ws_server_send(cfd, KAG_WS_OP_TEXT, (const uint8_t *)hold, strlen(hold));
    struct timespec ts = {0, 120000000L};
    nanosleep(&ts, NULL);
    (void)ws_server_send(cfd, KAG_WS_OP_TEXT, (const uint8_t *)up, strlen(up));
    ts.tv_nsec = 250000000L;
    nanosleep(&ts, NULL);
    close(cfd);
    return NULL;
}

static void *mock_voice_http_server(void *arg) {
    mock_voice_http_t *st = (mock_voice_http_t *)arg;
    while (!atomic_load(&st->stop)) {
        int cfd = accept_with_timeout(st->lfd, 150);
        if (cfd < 0) continue;

        kag_buf_t rx;
        kag_buf_init(&rx);
        uint8_t tmp[4096];
        ssize_t hend = -1;
        int64_t dl = kag_monotonic_ms() + 3000;
        while (hend < 0 && kag_monotonic_ms() < dl) {
            struct pollfd pfd = { cfd, POLLIN, 0 };
            if (poll(&pfd, 1, 150) <= 0) continue;
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
            for (size_t i = 0; i + 4 <= rx.len; i++) {
                if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) { hend = (ssize_t)i; break; }
            }
        }
        if (hend < 0) { kag_buf_free(&rx); close(cfd); continue; }

        char *hdr = (char *)malloc((size_t)hend + 1);
        memcpy(hdr, rx.data, (size_t)hend);
        hdr[hend] = '\0';

        /* Handle WebSocket upgrade for PTT /ws */
        if (strstr(hdr, "GET /ws") != NULL && strstr(hdr, "Sec-WebSocket-Key:") != NULL) {
            const char *kp = strstr(hdr, "Sec-WebSocket-Key:") + strlen("Sec-WebSocket-Key:");
            while (*kp == ' ') kp++;
            char key[128] = {0};
            size_t ki = 0;
            while (kp[ki] && kp[ki] != '\r' && kp[ki] != '\n' && ki + 1 < sizeof(key)) {
                key[ki] = kp[ki]; ki++;
            }
            char kg[200];
            int kglen = snprintf(kg, sizeof(kg), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
            uint8_t sha[20];
            kag_sha1((const uint8_t *)kg, (size_t)kglen, sha);
            char *acc = kag_b64_encode(sha, 20, NULL);
            char hs[512];
            int hslen = snprintf(hs, sizeof(hs),
                                 "HTTP/1.1 101 Switching Protocols\r\n"
                                 "Upgrade: websocket\r\n"
                                 "Connection: Upgrade\r\n"
                                 "Sec-WebSocket-Accept: %s\r\n\r\n", acc ? acc : "");
            free(acc);
            (void)kag_tcp_send_all(cfd, hs, (size_t)hslen);
            free(hdr);
            kag_buf_free(&rx);
            ptt_ws_arg_t *wa = (ptt_ws_arg_t *)malloc(sizeof(*wa));
            if (wa && !st->ptt_thr_started) {
                wa->cfd = cfd;
                if (pthread_create(&st->ptt_thr, NULL, ptt_ws_pusher, wa) == 0) {
                    st->ptt_thr_started = true;
                } else {
                    free(wa);
                    close(cfd);
                }
            } else {
                free(wa);
                close(cfd);
            }
            continue;
        }

        size_t cl = 0;
        const char *clp = strstr(hdr, "Content-Length:");
        if (!clp) clp = strstr(hdr, "content-length:");
        if (clp) cl = (size_t)strtoull(clp + 15, NULL, 10);
        size_t boff = (size_t)hend + 4;
        while (rx.len < boff + cl && kag_monotonic_ms() < dl) {
            struct pollfd pfd = { cfd, POLLIN, 0 };
            if (poll(&pfd, 1, 150) <= 0) continue;
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
        }
        const uint8_t *body = rx.data + boff;
        size_t blen = rx.len >= boff ? rx.len - boff : 0;

        const char *j = "{\"ok\":true}";
        if (strstr(hdr, "POST /api/mic/stop")) {
            st->saw_ptt_mic_stop = true;
            uint8_t *wav = NULL;
            size_t wlen = 0;
            if (kag_make_silent_wav(200, 16000, &wav, &wlen) == 0) {
                char resp[512];
                snprintf(resp, sizeof(resp),
                         "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\n"
                         "Content-Length: %zu\r\nConnection: close\r\n\r\n", wlen);
                (void)kag_tcp_send_all(cfd, resp, strlen(resp));
                (void)kag_tcp_send_all(cfd, wav, wlen);
                free(wav);
                free(hdr);
                kag_buf_free(&rx);
                close(cfd);
                continue;
            }
        } else if (strstr(hdr, "POST /api/speak/stop")) {
            st->saw_ptt_speak_stop = true;
        } else if (strstr(hdr, "POST /api/mic/start")) {
            st->saw_ptt_mic_start = true;
        } else if (strstr(hdr, "POST /api/speak?")) {
            if (kag_is_valid_wav(body, blen)) st->saw_ptt_speak_wav = true;
        } else if (strstr(hdr, "POST /v1/audio/transcriptions")) {
            for (size_t i = 0; i + 12 <= blen; i++) {
                if (memcmp(body + i, "RIFF", 4) == 0 && memcmp(body + i + 8, "WAVE", 4) == 0) {
                    st->saw_whisper_wav = true;
                    break;
                }
            }
            j = st->inject_shell_whisper
                ? "{\"text\":\"hi; touch /tmp/svd-m26-pwn\"}"
                : "{\"text\":\"what is the weather\"}";
        } else if (strstr(hdr, "POST /v1/chat/completions")) {
            char *bstr = (char *)malloc(blen + 1);
            memcpy(bstr, body, blen);
            bstr[blen] = '\0';
            if (strstr(bstr, "what is the weather") != NULL) st->saw_llm_prompt = true;
            free(bstr);
            j = "{\"choices\":[{\"message\":{\"content\":\"Sunny and twenty two degrees today!\"}}]}";
        } else if (strstr(hdr, "POST /api/agent")) {
            kag_json_t *p = kag_json_parse((const char *)body, blen, NULL);
            if (p) {
                const char *s = kag_json_get_str(p, "state", "");
                if (strcmp(s, "speaking") == 0) st->saw_agent_speaking = true;
                if (strcmp(s, "idle") == 0) st->saw_agent_idle = true;
                kag_json_free(p);
            }
        } else if (strstr(hdr, "POST /api/cmd")) {
            kag_json_t *p = kag_json_parse((const char *)body, blen, NULL);
            if (p && strcmp(kag_json_get_str(p, "cmd", ""), "say") == 0) {
                st->saw_say = true;
            }
            kag_json_free(p);
        }

        char resp[1024];
        snprintf(resp, sizeof(resp),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                 "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                 strlen(j), j);
        (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        free(hdr);
        kag_buf_free(&rx);
        close(cfd);
    }
    if (st->ptt_thr_started) {
        pthread_join(st->ptt_thr, NULL);
        st->ptt_thr_started = false;
    }
    return NULL;
}

typedef enum {
    VMODE_SOAK = 0,
    VMODE_TTS,
    VMODE_CHAT_BARGE
} mock_voice_mode_t;

typedef struct {
    int               lfd;
    mock_voice_mode_t mode;
    uint16_t          init_gen;
    int               valid_down_frames;
    int               nonzero_down_frames;
    bool              seq_ok;
    bool              gen_ok;
    bool              saw_barge_in;
    uint16_t          barge_in_gen;
    bool              saw_stop;
} mock_voice_ws_t;

static void send_uplink_vcva(int cfd, uint16_t gen, uint16_t seq, bool play_active,
                             const int16_t mic[KAG_VOICE_FRAME_SAMPLES],
                             const int16_t ref[KAG_VOICE_FRAME_SAMPLES]) {
    uint8_t combined[KAG_VOICE_FRAME_BYTES * 2];
    memcpy(combined, mic, KAG_VOICE_FRAME_BYTES);
    memcpy(combined + KAG_VOICE_FRAME_BYTES, ref, KAG_VOICE_FRAME_BYTES);
    uint8_t flags = (uint8_t)(KAG_VCVA_FLAG_UPLINK | KAG_VCVA_FLAG_HAS_REF |
                              (play_active ? KAG_VCVA_FLAG_PLAY_ACTIVE : 0u));
    uint8_t *pkt = NULL;
    size_t plen = 0;
    if (kag_vcva_pack(combined, sizeof(combined), gen, seq, (uint32_t)seq * 20u, flags, &pkt, &plen) == 0) {
        (void)ws_server_send(cfd, KAG_WS_OP_BINARY, pkt, plen);
        free(pkt);
    }
}

static void *mock_voice_ws_server(void *arg) {
    mock_voice_ws_t *st = (mock_voice_ws_t *)arg;
    int cfd = accept_with_timeout(st->lfd, 8000);
    if (cfd < 0) return NULL;

    kag_buf_t rx;
    kag_buf_init(&rx);
    char *hdr = NULL;
    if (ws_server_handshake(cfd, &rx, &hdr) != 0) {
        kag_buf_free(&rx);
        close(cfd);
        return NULL;
    }
    free(hdr);

    char ready[64];
    snprintf(ready, sizeof(ready), "{\"type\":\"ready\",\"gen\":%u}", (unsigned int)st->init_gen);
    (void)ws_server_send(cfd, KAG_WS_OP_TEXT, (const uint8_t *)ready, strlen(ready));

    st->seq_ok = true;
    st->gen_ok = true;
    uint16_t exp_seq = 0;

    int16_t quiet[KAG_VOICE_FRAME_SAMPLES];
    int16_t speech[KAG_VOICE_FRAME_SAMPLES];
    memset(quiet, 0, sizeof(quiet));
    for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
        speech[i] = (int16_t)(10000.0 * sin(2.0 * 3.1415926535 * 900.0 * (double)i / 16000.0));
    }

    uint16_t up_seq = 0;
    if (st->mode == VMODE_CHAT_BARGE) {
        /* Stream a clean utterance (quiet -> speech -> quiet hangover) to trigger STT+LLM+TTS! */
        for (int i = 0; i < 12; i++) send_uplink_vcva(cfd, st->init_gen, up_seq++, false, quiet, quiet);
        for (int i = 0; i < 18; i++) send_uplink_vcva(cfd, st->init_gen, up_seq++, false, speech, quiet);
        for (int i = 0; i < 24; i++) send_uplink_vcva(cfd, st->init_gen, up_seq++, false, quiet, quiet);
    }

    bool injected_barge = false;
    int64_t dl = kag_monotonic_ms() + 12000;
    int64_t next_up_ms = kag_monotonic_ms();

    while (kag_monotonic_ms() < dl) {
        if ((st->mode == VMODE_SOAK || st->mode == VMODE_TTS) &&
            kag_monotonic_ms() >= next_up_ms && up_seq < 80) {
            send_uplink_vcva(cfd, st->init_gen, up_seq++, st->mode == VMODE_SOAK, quiet, quiet);
            next_up_ms += 20;
        }

        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rc = ws_server_recv(cfd, &rx, &op, &pay, &plen, 20);
        if (rc == 0) continue;
        if (rc < 0) break;

        if (op == KAG_WS_OP_TEXT) {
            kag_json_t *j = kag_json_parse((const char *)pay, plen, NULL);
            if (j) {
                const char *tp = kag_json_get_str(j, "type", "");
                if (strcmp(tp, "barge_in") == 0) {
                    st->saw_barge_in = true;
                    st->barge_in_gen = (uint16_t)kag_json_get_int(j, "gen", 0);
                } else if (strcmp(tp, "stop") == 0) {
                    st->saw_stop = true;
                    kag_json_free(j);
                    free(pay);
                    break;
                }
                kag_json_free(j);
            }
        } else if (op == KAG_WS_OP_BINARY) {
            kag_vcva_packet_t vp;
            if (kag_vcva_unpack(pay, plen, &vp, NULL, 0) == 0 &&
                vp.mic_len == KAG_VOICE_FRAME_BYTES) {
                if (vp.gen != st->init_gen) st->gen_ok = false;
                if (vp.seq != exp_seq) st->seq_ok = false;
                exp_seq = (uint16_t)(exp_seq + 1);
                st->valid_down_frames++;

                const int16_t *s = (const int16_t *)vp.mic;
                for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
                    if (s[i] != 0) { st->nonzero_down_frames++; break; }
                }

                if (st->mode == VMODE_CHAT_BARGE && !injected_barge && st->valid_down_frames >= 3) {
                    injected_barge = true;
                    /* Inject loud near-end speech during playback -> triggers instant barge-in! */
                    for (int k = 0; k < 6; k++) {
                        send_uplink_vcva(cfd, st->init_gen, up_seq++, true, speech, quiet);
                    }
                }
            }
        }
        free(pay);
    }

    kag_buf_free(&rx);
    close(cfd);
    return NULL;
}

static void test_face_voice(void) {
    printf("[test] face-voice...\n");
    int ec = -1;
    char *so = NULL, *se = NULL;

    /* 1. --help */
    char *av_help[] = { g_bin_voice, (char *)"--help", NULL };
    CHECK(run_bin(av_help, 5000, &ec, &so, &se) == 0 && ec == 0 &&
          so && strstr(so, "--duplex") != NULL && strstr(so, "--whisper-url") != NULL &&
          strstr(so, "--llm-url") != NULL && strstr(so, "--no-aec") != NULL,
          "face-voice --help exits 0 with expected flags");
    free(so); free(se);

    /* 2. --dry-run (offline DSP + VCVA pipeline self-test) */
    char *av_dry[] = { g_bin_voice, (char *)"--dry-run", NULL };
    CHECK(run_bin(av_dry, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-voice --dry-run exits 0 (err=%s)", se ? se : "");
    kag_json_t *dj = so ? kag_json_parse_str(so, NULL) : NULL;
    kag_json_t *dsp = dj ? kag_json_get(dj, "dsp_selftest") : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_bool(dj, "dry_run", false) &&
          dsp && kag_json_get_bool(dsp, "ok", false) &&
          kag_json_get_bool(dsp, "vcva_ok", false) &&
          kag_json_get_num(dsp, "aec_erle_db", 0.0) > 40.0 &&
          kag_json_get_bool(dsp, "vad_ok", false) &&
          kag_json_get_bool(dsp, "segmenter_ok", false) &&
          kag_json_get_bool(dsp, "wake_gate_ok", false),
          "face-voice --dry-run DSP & VCVA self-test 100%% PASS");
    kag_json_free(dj);
    free(so); free(se);

    /* 3. M-28 leading-dash TTS guard + invalid handler quoting rejection */
    char *av_m28[] = {
        g_bin_voice, (char *)"--duplex", (char *)"--tts-test", (char *)"-5 degrees",
        (char *)"--dry-run", NULL
    };
    CHECK(run_bin(av_m28, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-voice M-28 --tts-test '-5 degrees' --dry-run exits 0");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_int(kag_json_get(dj, "tts_test"), "frames", 0) >= 10,
          "face-voice M-28 synthesized >=10 frames for '-5 degrees'");
    kag_json_free(dj);
    free(so); free(se);

    char *av_badh[] = {
        g_bin_voice, (char *)"--handler", (char *)"'unclosed quote", (char *)"--dry-run", NULL
    };
    CHECK(run_bin(av_badh, 5000, &ec, &so, &se) == 0 && ec != 0,
          "face-voice rejects malformed --handler quoting");
    free(so); free(se);

    /* Spin up shared mock HTTP server (board + Whisper + LLM) for live voice tests */
    uint16_t hport = 0;
    int hfd = make_listen_sock(&hport);
    CHECK(hfd >= 0, "bound mock voice HTTP server on port %u", hport);
    mock_voice_http_t mh;
    memset(&mh, 0, sizeof(mh));
    mh.lfd = hfd;
    atomic_init(&mh.stop, false);
    pthread_t hthr;
    pthread_create(&hthr, NULL, mock_voice_http_server, &mh);

    char hport_s[16], vport_s[16];
    snprintf(hport_s, sizeof(hport_s), "%u", (unsigned int)hport);

    /* 4. Live mock :82/ws/voice --duplex --soak-seconds 1 */
    uint16_t vport = 0;
    int vfd = make_listen_sock(&vport);
    mock_voice_ws_t mv;
    memset(&mv, 0, sizeof(mv));
    mv.lfd = vfd;
    mv.mode = VMODE_SOAK;
    mv.init_gen = 1;
    pthread_t vthr;
    pthread_create(&vthr, NULL, mock_voice_ws_server, &mv);
    snprintf(vport_s, sizeof(vport_s), "%u", (unsigned int)vport);

    char *av_soak[] = {
        g_bin_voice, (char *)"--host", (char *)"127.0.0.1",
        (char *)"--port", hport_s, (char *)"--voice-port", vport_s,
        (char *)"--duplex", (char *)"--soak-seconds", (char *)"1", NULL
    };
    CHECK(run_bin(av_soak, 12000, &ec, &so, &se) == 0 && ec == 0,
          "face-voice --duplex --soak-seconds 1 exits 0 (err=%s)", se ? se : "");
    pthread_join(vthr, NULL);
    close(vfd);
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_int(dj, "down_frames", 0) >= 20 &&
          kag_json_get_int(dj, "up_frames", 0) >= 10 &&
          kag_json_get_int(dj, "disconnects", 1) == 0,
          "face-voice soak JSON confirms bidirectional TX/RX with 0 disconnects");
    kag_json_free(dj);
    free(so); free(se);
    CHECK(mv.valid_down_frames >= 20 && mv.nonzero_down_frames >= 20 &&
          mv.seq_ok && mv.gen_ok && mv.saw_stop,
          "mock :82 verified >=20 valid non-zero sequential VCVA soak frames + stop");

    /* 5. Live mock :82/ws/voice --duplex --tts-test "hello" */
    vfd = make_listen_sock(&vport);
    memset(&mv, 0, sizeof(mv));
    mv.lfd = vfd;
    mv.mode = VMODE_TTS;
    mv.init_gen = 3;
    pthread_create(&vthr, NULL, mock_voice_ws_server, &mv);
    snprintf(vport_s, sizeof(vport_s), "%u", (unsigned int)vport);

    char *av_tts[] = {
        g_bin_voice, (char *)"--host", (char *)"127.0.0.1",
        (char *)"--port", hport_s, (char *)"--voice-port", vport_s,
        (char *)"--duplex", (char *)"--tts-test", (char *)"hello", NULL
    };
    CHECK(run_bin(av_tts, 12000, &ec, &so, &se) == 0 && ec == 0,
          "face-voice --duplex --tts-test 'hello' exits 0 (err=%s)", se ? se : "");
    pthread_join(vthr, NULL);
    close(vfd);
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_int(dj, "down_frames", 0) >= 10 &&
          kag_json_get_int(dj, "gen", 0) == 3,
          "face-voice tts-test JSON confirms gen=3 & >=10 frames");
    kag_json_free(dj);
    free(so); free(se);
    CHECK(mv.valid_down_frames >= 10 && mv.nonzero_down_frames >= 5 &&
          mv.seq_ok && mv.gen_ok && mv.saw_stop,
          "mock :82 verified VCVA TTS frames, gen=3, seq monotonic, non-zero audio");

    /* 6. Live mock Whisper + LLM + --duplex --chat + instant barge-in gen bump! */
    vfd = make_listen_sock(&vport);
    memset(&mv, 0, sizeof(mv));
    mv.lfd = vfd;
    mv.mode = VMODE_CHAT_BARGE;
    mv.init_gen = 7;
    pthread_create(&vthr, NULL, mock_voice_ws_server, &mv);
    snprintf(vport_s, sizeof(vport_s), "%u", (unsigned int)vport);

    char stt_url[128], llm_url[128];
    snprintf(stt_url, sizeof(stt_url), "http://127.0.0.1:%u/v1/audio/transcriptions", (unsigned int)hport);
    snprintf(llm_url, sizeof(llm_url), "http://127.0.0.1:%u/v1/chat/completions", (unsigned int)hport);

    char *av_chat[] = {
        g_bin_voice, (char *)"--host", (char *)"127.0.0.1",
        (char *)"--port", hport_s, (char *)"--voice-port", vport_s,
        (char *)"--duplex", (char *)"--chat", (char *)"--once",
        (char *)"--whisper-url", stt_url, (char *)"--whisper-key", (char *)"wk",
        (char *)"--llm-url", llm_url, (char *)"--llm-key", (char *)"lk",
        (char *)"--soak-seconds", (char *)"6", NULL
    };
    CHECK(run_bin(av_chat, 15000, &ec, &so, &se) == 0 && ec == 0,
          "face-voice --duplex --chat mock Whisper+LLM+barge-in exits 0 (err=%s)", se ? se : "");
    pthread_join(vthr, NULL);
    close(vfd);

    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_int(dj, "turns", 0) >= 1 &&
          kag_json_get_int(dj, "barge_ins", 0) >= 1 &&
          kag_json_get_int(dj, "down_frames", 0) >= 3,
          "face-voice chat JSON confirms turns>=1, barge_ins>=1, down_frames>=3");
    CHECK(mv.saw_barge_in && mv.barge_in_gen == 8,
          "mock :82 verified instant barge-in gen bump 7 -> 8");
    kag_json_free(dj);
    free(so); free(se);

    /* 7. M-26 zero shell injection in --handler (fork/execvp never interprets ';') */
    unlink("/tmp/svd-m26-pwn");
    mh.inject_shell_whisper = true;
    vfd = make_listen_sock(&vport);
    memset(&mv, 0, sizeof(mv));
    mv.lfd = vfd;
    mv.mode = VMODE_CHAT_BARGE;
    mv.init_gen = 9;
    pthread_create(&vthr, NULL, mock_voice_ws_server, &mv);
    snprintf(vport_s, sizeof(vport_s), "%u", (unsigned int)vport);

    char *av_m26[] = {
        g_bin_voice, (char *)"--host", (char *)"127.0.0.1",
        (char *)"--port", hport_s, (char *)"--voice-port", vport_s,
        (char *)"--duplex", (char *)"--chat", (char *)"--once", (char *)"--no-aec",
        (char *)"--whisper-url", stt_url,
        (char *)"--handler", (char *)"echo ok {text}",
        (char *)"--soak-seconds", (char *)"6", NULL
    };
    CHECK(run_bin(av_m26, 15000, &ec, &so, &se) == 0 && ec == 0,
          "face-voice M-26 --handler test exits 0 (err=%s)", se ? se : "");
    pthread_join(vthr, NULL);
    close(vfd);
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) && kag_json_get_int(dj, "turns", 0) >= 1,
          "face-voice M-26 --handler completed turn");
    CHECK(access("/tmp/svd-m26-pwn", F_OK) != 0,
          "M-26 verified zero shell injection via --handler {text}");
    kag_json_free(dj);
    free(so); free(se);
    mh.inject_shell_whisper = false;

    /* 8. Push-to-talk (PTT) mode end-to-end (--echo-test --once over /ws) */
    char *av_ptt[] = {
        g_bin_voice, (char *)"--host", (char *)"127.0.0.1",
        (char *)"--port", hport_s, (char *)"--echo-test", (char *)"--once", NULL
    };
    CHECK(run_bin(av_ptt, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-voice PTT --echo-test --once exits 0 (err=%s)", se ? se : "");
    free(so); free(se);

    atomic_store(&mh.stop, true);
    pthread_join(hthr, NULL);
    close(hfd);

    CHECK(mh.saw_ptt_speak_stop && mh.saw_ptt_mic_start &&
          mh.saw_ptt_mic_stop && mh.saw_ptt_speak_wav,
          "mock board verified full PTT cycle (speak/stop -> mic/start -> mic/stop -> speak WAV)");
    CHECK(mh.saw_whisper_wav, "mock Whisper endpoint received valid multipart RIFF/WAVE upload");
    CHECK(mh.saw_llm_prompt, "mock LLM endpoint received transcribed prompt 'what is the weather'");
    CHECK(mh.saw_agent_speaking && mh.saw_agent_idle && mh.saw_say,
          "mock board verified speaking/idle activity & say bubble");
    CHECK(mv.saw_barge_in && mv.barge_in_gen == 10,
          "mock :82 verified instant barge-in gen bump");
}

/* ============================================================================
 * 3. face-desk Test Suite (CLI, dry-run, 0700/0600 perms, look/vision/sketch/watch)
 * ============================================================================ */

typedef struct {
    int         lfd;
    atomic_bool stop;
    uint8_t    *jpg_a;
    size_t      jpg_a_len;
    uint8_t    *jpg_b;
    size_t      jpg_b_len;
    int         snap_calls;

    bool        saw_desk_look;
    bool        saw_canvas_callouts;
    bool        saw_vision_scaled_circle;
    bool        saw_vision_auth;
    bool        saw_vision_b64_data_url;
    bool        saw_sketch_ai_strokes;
    bool        saw_watch_express;
    bool        saw_watch_say;
    bool        saw_watch_synth_warn;
} mock_desk_http_t;

static void *mock_desk_http_server(void *arg) {
    mock_desk_http_t *st = (mock_desk_http_t *)arg;
    while (!atomic_load(&st->stop)) {
        int cfd = accept_with_timeout(st->lfd, 150);
        if (cfd < 0) continue;

        kag_buf_t rx;
        kag_buf_init(&rx);
        uint8_t tmp[4096];
        ssize_t hend = -1;
        int64_t dl = kag_monotonic_ms() + 3000;
        while (hend < 0 && kag_monotonic_ms() < dl) {
            struct pollfd pfd = { cfd, POLLIN, 0 };
            if (poll(&pfd, 1, 150) <= 0) continue;
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
            for (size_t i = 0; i + 4 <= rx.len; i++) {
                if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) { hend = (ssize_t)i; break; }
            }
        }
        if (hend < 0) { kag_buf_free(&rx); close(cfd); continue; }

        char *hdr = (char *)malloc((size_t)hend + 1);
        memcpy(hdr, rx.data, (size_t)hend);
        hdr[hend] = '\0';

        size_t cl = 0;
        const char *clp = strstr(hdr, "Content-Length:");
        if (!clp) clp = strstr(hdr, "content-length:");
        if (clp) cl = (size_t)strtoull(clp + 15, NULL, 10);
        size_t boff = (size_t)hend + 4;
        while (rx.len < boff + cl && kag_monotonic_ms() < dl) {
            struct pollfd pfd = { cfd, POLLIN, 0 };
            if (poll(&pfd, 1, 150) <= 0) continue;
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
        }
        const uint8_t *body = rx.data + boff;
        size_t blen = rx.len >= boff ? rx.len - boff : 0;

        char resp[1024];
        if (strstr(hdr, "GET /api/screenshot")) {
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n", st->jpg_a_len);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
            (void)kag_tcp_send_all(cfd, st->jpg_a, st->jpg_a_len);
        } else if (strstr(hdr, "GET /api/snapshot")) {
            st->snap_calls++;
            const uint8_t *img = (st->snap_calls <= 2) ? st->jpg_a : st->jpg_b;
            size_t ilen = (st->snap_calls <= 2) ? st->jpg_a_len : st->jpg_b_len;
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n", ilen);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
            (void)kag_tcp_send_all(cfd, img, ilen);
        } else if (strstr(hdr, "GET /api/canvas/export")) {
            const char *j = "{\"ok\":true,\"mode\":\"annotate\",\"user_strokes\":["
                            "{\"color\":\"#f59e0b\",\"width\":5,\"points\":[[200,150],[360,290]]}]}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /v1/chat/completions")) {
            if (strstr(hdr, "Authorization: Bearer vis-key") != NULL) st->saw_vision_auth = true;
            char *bstr = (char *)malloc(blen + 1);
            memcpy(bstr, body, blen);
            bstr[blen] = '\0';
            if (strstr(bstr, "data:image/jpeg;base64,") != NULL) st->saw_vision_b64_data_url = true;
            free(bstr);
            const char *j =
                "{\"choices\":[{\"message\":{\"content\":\"```json\\n"
                "{\\\"caption\\\":\\\"Found chip U1\\\",\\\"face\\\":\\\"curious\\\","
                "\\\"callouts\\\":[{\\\"kind\\\":\\\"ring\\\",\\\"x\\\":0.5,\\\"y\\\":0.5,"
                "\\\"r\\\":0.1,\\\"color\\\":\\\"amber\\\",\\\"label\\\":\\\"Chip U1\\\"}]}\\n```\"}}]}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else {
            kag_json_t *p = kag_json_parse((const char *)body, blen, NULL);
            if (strstr(hdr, "POST /api/desk/look")) {
                st->saw_desk_look = true;
            } else if (strstr(hdr, "POST /api/canvas") && p) {
                kag_json_t *co = kag_json_get(p, "callouts");
                if (kag_json_is_array(co) && kag_json_len(co) > 0) {
                    st->saw_canvas_callouts = true;
                    kag_json_t *c0 = kag_json_arr_get(co, 0);
                    if (strcmp(kag_json_get_str(c0, "kind", ""), "circle") == 0 &&
                        kag_json_get_int(c0, "x", 0) == 512 &&
                        kag_json_get_int(c0, "y", 0) == 300 &&
                        kag_json_get_int(c0, "r", 0) == 60 &&
                        strcmp(kag_json_get_str(c0, "color", ""), "#f59e0b") == 0) {
                        st->saw_vision_scaled_circle = true;
                    }
                }
                kag_json_t *as = kag_json_get(p, "ai_strokes");
                if (kag_json_is_array(as) && kag_json_len(as) >= 2) {
                    st->saw_sketch_ai_strokes = true;
                }
            } else if (strstr(hdr, "POST /api/cmd") && p) {
                const char *cmd = kag_json_get_str(p, "cmd", "");
                if (strcmp(cmd, "express") == 0) st->saw_watch_express = true;
                if (strcmp(cmd, "say") == 0) st->saw_watch_say = true;
            } else if (strstr(hdr, "POST /api/synth") && p) {
                if (strcmp(kag_json_get_str(p, "motif", ""), "warning") == 0) {
                    st->saw_watch_synth_warn = true;
                }
            }
            kag_json_free(p);

            const char *j = "{\"ok\":true}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        }

        free(hdr);
        kag_buf_free(&rx);
        close(cfd);
    }
    return NULL;
}

static void test_face_desk(void) {
    printf("[test] face-desk...\n");
    int ec = -1;
    char *so = NULL, *se = NULL;

    char root[256];
    char rhex[9];
    (void)kag_random_hex(rhex, 4);
    snprintf(root, sizeof(root), "/tmp/svd-desk-%lu-%s", (unsigned long)getpid(), rhex);
    CHECK(mkdir(root, 0700) == 0, "created temp root for face-desk tests");

    char save_dir[320];
    snprintf(save_dir, sizeof(save_dir), "%s/priv", root);

    /* 1. --help */
    char *av_help[] = { g_bin_desk, (char *)"--help", NULL };
    CHECK(run_bin(av_help, 5000, &ec, &so, &se) == 0 && ec == 0 &&
          so && strstr(so, "--look") != NULL && strstr(so, "--sketch") != NULL &&
          strstr(so, "--watch") != NULL && strstr(so, "--save-dir") != NULL &&
          strstr(so, "--max-checks") != NULL,
          "face-desk --help exits 0 with expected flags");
    free(so); free(se);

    /* 2. --dry-run (look, sketch, watch) + 0700/0600 verification */
    char *av_dlook[] = {
        g_bin_desk, (char *)"--look", (char *)"--dry-run", (char *)"--save-dir", save_dir, NULL
    };
    CHECK(run_bin(av_dlook, 8000, &ec, &so, &se) == 0 && ec == 0,
          "face-desk --look --dry-run exits 0 (err=%s)", se ? se : "");
    kag_json_t *dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) && kag_json_get_bool(dj, "dry_run", false),
          "face-desk --look --dry-run JSON ok");
    struct stat st;
    CHECK(lstat(save_dir, &st) == 0 && (st.st_mode & 07777) == 0700,
          "R2-M28-M7 save-dir created with exact 0700 permissions");
    const char *imp = dj ? kag_json_get_str(dj, "image_path", "") : "";
    const char *stp = dj ? kag_json_get_str(dj, "strokes_path", "") : "";
    CHECK(imp[0] && lstat(imp, &st) == 0 && (st.st_mode & 07777) == 0600,
          "R2-M28-M6 saved JPEG has exact 0600 permissions");
    CHECK(stp[0] && lstat(stp, &st) == 0 && (st.st_mode & 07777) == 0600,
          "R2-M28-M6 saved strokes JSON has exact 0600 permissions");
    kag_json_free(dj);
    free(so); free(se);

    /* R2-M28-M7: pre-existing loose 0755 directory MUST be rejected without chmod */
    char loose_dir[320];
    snprintf(loose_dir, sizeof(loose_dir), "%s/loose755", root);
    CHECK(mkdir(loose_dir, 0755) == 0 && chmod(loose_dir, 0755) == 0, "created loose 0755 dir");
    char *av_loose[] = {
        g_bin_desk, (char *)"--look", (char *)"--dry-run", (char *)"--save-dir", loose_dir, NULL
    };
    CHECK(run_bin(av_loose, 5000, &ec, &so, &se) == 0 && ec != 0,
          "R2-M28-M7 face-desk rejects pre-existing 0755 save-dir");
    CHECK(lstat(loose_dir, &st) == 0 && (st.st_mode & 07777) == 0755,
          "R2-M28-M7 face-desk did NOT silently chmod pre-existing 0755 save-dir");
    free(so); free(se);

    /* 2b. --handler fork/execvp JSON output test */
    char *av_dhand[] = {
        g_bin_desk, (char *)"--look", (char *)"--dry-run", (char *)"--save-dir", save_dir,
        (char *)"--handler",
        (char *)"printf '{\"caption\":\"Handler OK\",\"face\":\"happy\",\"callouts\":[{\"kind\":\"pin\",\"x\":100,\"y\":200,\"label\":\"H1\"}]}'",
        NULL
    };
    CHECK(run_bin(av_dhand, 8000, &ec, &so, &se) == 0 && ec == 0,
          "face-desk --look --handler --dry-run exits 0 (err=%s)", se ? se : "");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    kag_json_t *hand_a = dj ? kag_json_get(dj, "analysis") : NULL;
    kag_json_t *hco = hand_a ? kag_json_arr_get(kag_json_get(hand_a, "callouts"), 0) : NULL;
    CHECK(hand_a && strcmp(kag_json_get_str(hand_a, "caption", ""), "Handler OK") == 0 &&
          hco && kag_json_get_int(hco, "x", 0) == 100 && kag_json_get_int(hco, "y", 0) == 200,
          "face-desk --handler parsed structured callouts & caption");
    kag_json_free(dj);
    free(so); free(se);

    /* Watch --dry-run checks steady==0 and changed>0.25 */
    char *av_dwatch[] = {
        g_bin_desk, (char *)"--watch", (char *)"--dry-run", (char *)"--save-dir", save_dir, NULL
    };
    CHECK(run_bin(av_dwatch, 8000, &ec, &so, &se) == 0 && ec == 0,
          "face-desk --watch --dry-run exits 0");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    kag_json_t *wsc = dj ? kag_json_get(dj, "scores") : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_bool(dj, "triggered", false) &&
          wsc && kag_json_get_num(wsc, "steady", 1.0) == 0.0 &&
          kag_json_get_num(wsc, "changed", 0.0) > 0.25,
          "face-desk --watch --dry-run frame-diff scores valid");
    kag_json_free(dj);
    free(so); free(se);

    /* 3. Live mock HTTP tests (--look heuristic, --look Vision API, --sketch, --watch) */
    uint16_t hport = 0;
    int hfd = make_listen_sock(&hport);
    CHECK(hfd >= 0, "bound mock desk HTTP server on port %u", hport);

    mock_desk_http_t md;
    memset(&md, 0, sizeof(md));
    md.lfd = hfd;
    atomic_init(&md.stop, false);
    CHECK(kag_make_synthetic_jpeg(160, 96, 0, 80, &md.jpg_a, &md.jpg_a_len) == 0,
          "generated synthetic JPEG A for mock desk server");
    /* Generate strongly different inverted JPEG B */
    uint8_t *rgba = NULL;
    int wa = 0, ha = 0;
    CHECK(kag_jpeg_decode_rgb24(md.jpg_a, md.jpg_a_len, &rgba, &wa, &ha) == 0,
          "decoded JPEG A to build inverted JPEG B");
    for (size_t i = 0; i < (size_t)wa * (size_t)ha * 3u; i++) rgba[i] = (uint8_t)(255 - rgba[i]);
    CHECK(kag_jpeg_encode_rgb24(rgba, wa, ha, 80, &md.jpg_b, &md.jpg_b_len) == 0,
          "encoded inverted JPEG B for mock watch diff trigger");
    free(rgba);

    pthread_t hthr;
    pthread_create(&hthr, NULL, mock_desk_http_server, &md);

    char hport_s[16];
    snprintf(hport_s, sizeof(hport_s), "%u", (unsigned int)hport);

    /* 3a. Live --look --no-wait --save-dir <new-dir> (built-in libjpeg heuristic) */
    char live_dir[320];
    snprintf(live_dir, sizeof(live_dir), "%s/live_priv", root);
    char *av_look[] = {
        g_bin_desk, (char *)"--host", (char *)"127.0.0.1", (char *)"--port", hport_s,
        (char *)"--look", (char *)"--no-wait", (char *)"--save-dir", live_dir, NULL
    };
    CHECK(run_bin(av_look, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-desk live --look --no-wait exits 0 (err=%s)", se ? se : "");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_int(dj, "image_bytes", 0) == (int64_t)md.jpg_a_len,
          "face-desk live --look JSON confirms screenshot fetch & callout POST");
    CHECK(lstat(live_dir, &st) == 0 && (st.st_mode & 07777) == 0700,
          "face-desk live --look save-dir has exact 0700 perms");
    imp = dj ? kag_json_get_str(dj, "image_path", "") : "";
    CHECK(imp[0] && lstat(imp, &st) == 0 && (st.st_mode & 07777) == 0600,
          "face-desk live --look saved JPEG has exact 0600 perms");
    kag_json_free(dj);
    free(so); free(se);
    CHECK(md.saw_desk_look && md.saw_canvas_callouts,
          "mock board verified POST /api/desk/look and POST /api/canvas callouts");

    /* 3b. Live --look --no-wait with mock Vision API (base64 data URL + 0..1 scaling!) */
    char vurl[128];
    snprintf(vurl, sizeof(vurl), "http://127.0.0.1:%u/v1/chat/completions", (unsigned int)hport);
    char *av_vis[] = {
        g_bin_desk, (char *)"--host", (char *)"127.0.0.1", (char *)"--port", hport_s,
        (char *)"--look", (char *)"--no-wait", (char *)"--save-dir", live_dir,
        (char *)"--vision-url", vurl, (char *)"--vision-key", (char *)"vis-key", NULL
    };
    CHECK(run_bin(av_vis, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-desk live --look --vision-url exits 0 (err=%s)", se ? se : "");
    kag_json_free(so ? kag_json_parse_str(so, NULL) : NULL);
    free(so); free(se);
    CHECK(md.saw_vision_auth && md.saw_vision_b64_data_url && md.saw_vision_scaled_circle,
          "mock Vision API verified Bearer auth, base64 JPEG data URL, and scaled circle callout");

    /* 3c. Live --sketch --no-wait --rounds 1 */
    char *av_sketch[] = {
        g_bin_desk, (char *)"--host", (char *)"127.0.0.1", (char *)"--port", hport_s,
        (char *)"--sketch", (char *)"--no-wait", (char *)"--rounds", (char *)"1",
        (char *)"--save-dir", live_dir, NULL
    };
    CHECK(run_bin(av_sketch, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-desk live --sketch exits 0 (err=%s)", se ? se : "");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_len(kag_json_get(dj, "turns")) == 1,
          "face-desk live --sketch completed 1 round");
    kag_json_free(dj);
    free(so); free(se);
    CHECK(md.saw_sketch_ai_strokes, "mock board verified --sketch POSTed animated ai_strokes");

    /* 3d. Live --watch bounded diff-trigger test (--max-checks 3) */
    char *av_watch[] = {
        g_bin_desk, (char *)"--host", (char *)"127.0.0.1", (char *)"--port", hport_s,
        (char *)"--watch", (char *)"--interval", (char *)"0.05",
        (char *)"--threshold", (char *)"0.15", (char *)"--max-checks", (char *)"3",
        (char *)"--goal", (char *)"Check print", (char *)"--save-dir", live_dir, NULL
    };
    CHECK(run_bin(av_watch, 10000, &ec, &so, &se) == 0 && ec == 0,
          "face-desk live --watch --max-checks 3 exits 0 (err=%s)", se ? se : "");
    dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_int(dj, "polls", 0) == 3 &&
          kag_json_len(kag_json_get(dj, "alerts")) == 1,
          "face-desk live --watch ran 3 polls and fired exactly 1 alert on frame change");
    kag_json_free(dj);
    free(so); free(se);
    CHECK(md.saw_watch_express && md.saw_watch_say && md.saw_watch_synth_warn,
          "mock board verified --watch fired express + say + synth warning motif");

    /* 3e. P2-02: Handler closing stdout/stderr early then sleeping must still be reaped at deadline */
    {
        char *av_hang[] = {
            g_bin_desk, (char *)"--host", (char *)"127.0.0.1", (char *)"--port", hport_s,
            (char *)"--look", (char *)"--no-wait", (char *)"--save-dir", live_dir,
            (char *)"--handler", (char *)"sh -c 'exec >/dev/null 2>&1; sleep 5'",
            (char *)"--handler-timeout", (char *)"0.3", NULL
        };
        int64_t t0 = kag_monotonic_ms();
        int rrc = run_bin(av_hang, 4000, &ec, &so, &se);
        int64_t elapsed = kag_monotonic_ms() - t0;
        CHECK(rrc == 0 && ec != 0 && elapsed < 2500,
              "P2-02 face-desk reaped handler that closed pipes early (ec=%d elapsed=%lldms)",
              ec, (long long)elapsed);
        free(so); free(se);
    }

    /* 3f. P2-04: Overflow/NaN numeric CLI flags cleanly rejected (exit 2) */
    {
        char *av_d1[] = { g_bin_desk, (char *)"--look", (char *)"--timeout", (char *)"1e30", NULL };
        CHECK(run_bin(av_d1, 3000, &ec, &so, &se) == 0 && ec == 2,
              "P2-04 face-desk rejects --timeout 1e30 (ec=%d)", ec);
        free(so); free(se);

        char *av_d2[] = { g_bin_desk, (char *)"--look", (char *)"--interval", (char *)"bad", NULL };
        CHECK(run_bin(av_d2, 3000, &ec, &so, &se) == 0 && ec == 2,
              "P2-04 face-desk rejects --interval bad (ec=%d)", ec);
        free(so); free(se);

        char *av_v1[] = { g_bin_voice, (char *)"--dry-run", (char *)"--soak-seconds", (char *)"1e30", NULL };
        CHECK(run_bin(av_v1, 3000, &ec, &so, &se) == 0 && ec == 2,
              "P2-04 face-voice rejects --soak-seconds 1e30 (ec=%d)", ec);
        free(so); free(se);

        char *av_v2[] = { g_bin_voice, (char *)"--dry-run", (char *)"--followup-seconds", (char *)"nan", NULL };
        CHECK(run_bin(av_v2, 3000, &ec, &so, &se) == 0 && ec == 2,
              "P2-04 face-voice rejects --followup-seconds nan (ec=%d)", ec);
        free(so); free(se);

        /* R2-10: face-stream rejects non-finite/out-of-range --fps/--seconds/--timeout */
        char *av_s1[] = { g_bin_stream, (char *)"--demo", (char *)"--fps", (char *)"NaN", NULL };
        CHECK(run_bin(av_s1, 3000, &ec, &so, &se) == 0 && ec == 2,
              "R2-10 face-stream rejects --fps NaN (ec=%d)", ec);
        free(so); free(se);

        char *av_s2[] = { g_bin_stream, (char *)"--demo", (char *)"--seconds", (char *)"inf", NULL };
        CHECK(run_bin(av_s2, 3000, &ec, &so, &se) == 0 && ec == 2,
              "R2-10 face-stream rejects --seconds inf (ec=%d)", ec);
        free(so); free(se);

        char *av_s3[] = { g_bin_stream, (char *)"--demo", (char *)"--timeout", (char *)"1e30", NULL };
        CHECK(run_bin(av_s3, 3000, &ec, &so, &se) == 0 && ec == 2,
              "R2-10 face-stream rejects --timeout 1e30 (ec=%d)", ec);
        free(so); free(se);

        /* R3-04: face-stream preserves --fps 0.2 instead of overriding to 1.0 */
        char *av_s4[] = { g_bin_stream, (char *)"--demo", (char *)"--dry-run", (char *)"--fps", (char *)"0.2",
                          (char *)"--max-frames", (char *)"1", (char *)"--json", NULL };
        int s4rc = run_bin(av_s4, 3000, &ec, &so, &se);
        kag_json_t *s4j = so ? kag_json_parse_str(so, NULL) : NULL;
        CHECK(s4rc == 0 && ec == 0 && s4j != NULL &&
              fabs(kag_json_get_num(s4j, "fps", 0.0) - 0.2) < 1e-6,
              "R3-04 face-stream preserves --fps 0.2 (got %.3f)",
              s4j ? kag_json_get_num(s4j, "fps", 0.0) : -1.0);
        kag_json_free(s4j);
        free(so); free(se);

        /* R2-04: face-voice --dry-run --tts-test with failing --tts-cmd exits 1 & tts_error:true */
        char *av_v3[] = { g_bin_voice, (char *)"--dry-run", (char *)"--tts-test", (char *)"hi",
                          (char *)"--tts-cmd", (char *)"/bin/false", NULL };
        int v3rc = run_bin(av_v3, 4000, &ec, &so, &se);
        kag_json_t *v3j = so ? kag_json_parse_str(so, NULL) : NULL;
        kag_json_t *tp = v3j ? kag_json_get(v3j, "tts_test") : NULL;
        CHECK(v3rc == 0 && ec == 1 && v3j != NULL &&
              !kag_json_get_bool(v3j, "ok", true) &&
              tp != NULL && kag_json_get_bool(tp, "tts_error", false),
              "R2-04 face-voice failing --tts-test exits 1 with ok=false & tts_error=true (ec=%d)", ec);
        kag_json_free(v3j);
        free(so); free(se);
    }

    atomic_store(&md.stop, true);
    pthread_join(hthr, NULL);
    close(hfd);
    free(md.jpg_a);
    free(md.jpg_b);
    rm_rf_dir(root);
}

static void test_face_os(void) {
    printf("[test] face-os...\n");
    int ec = -1;
    char *so = NULL, *se = NULL;

    char *av_help[] = { g_bin_os, (char *)"--help", NULL };
    CHECK(run_bin(av_help, 5000, &ec, &so, &se) == 0 && ec == 0 &&
          so && strstr(so, "--host") != NULL && strstr(so, "--tcp-port") != NULL &&
          strstr(so, "--dry-run") != NULL && strstr(so, "--app") != NULL,
          "face-os --help exits 0 with expected flags");
    free(so); free(se);

    char *av_dry[] = {
        g_bin_os, (char *)"--dry-run", (char *)"--host-name", (char *)"lab-host",
        (char *)"--app", (char *)"notes:Notes:terminal:#38BDF8:echo hi", NULL
    };
    CHECK(run_bin(av_dry, 5000, &ec, &so, &se) == 0 && ec == 0,
          "face-os --dry-run exits 0 (err=%s)", se ? se : "");
    kag_json_t *dj = so ? kag_json_parse_str(so, NULL) : NULL;
    CHECK(dj != NULL && kag_json_get_bool(dj, "ok", false) &&
          kag_json_get_bool(dj, "dry_run", false) &&
          strcmp(kag_json_get_str(dj, "host_name", ""), "lab-host") == 0,
          "face-os --dry-run prints structured JSON config");
    kag_json_t *apps = dj ? kag_json_get(dj, "apps") : NULL;
    CHECK(apps != NULL && kag_json_is_array(apps) && kag_json_len(apps) == 2,
          "face-os --dry-run lists next_pack plus one custom app");
    kag_json_free(dj);
    free(so); free(se);

    char *av_bad[] = { g_bin_os, (char *)"--dry-run", (char *)"--app", (char *)"broken", NULL };
    CHECK(run_bin(av_bad, 5000, &ec, &so, &se) == 0 && ec != 0,
          "face-os --dry-run rejects invalid --app");
    free(so); free(se);
}

static void resolve_binaries(int argc, char **argv) {
    const char *env_dir = getenv("KAG_BIN_DIR");
    if (argc >= 4) {
        snprintf(g_bin_stream, sizeof(g_bin_stream), "%s", argv[1]);
        snprintf(g_bin_voice, sizeof(g_bin_voice), "%s", argv[2]);
        snprintf(g_bin_desk, sizeof(g_bin_desk), "%s", argv[3]);
        if (argc >= 5) {
            snprintf(g_bin_os, sizeof(g_bin_os), "%s", argv[4]);
        } else {
            const char *slash = strrchr(argv[1], '/');
            if (slash) {
                size_t dl = (size_t)(slash - argv[1]);
                if (dl >= sizeof(g_bin_os) - 9) dl = sizeof(g_bin_os) - 9;
                memcpy(g_bin_os, argv[1], dl);
                g_bin_os[dl] = '\0';
                snprintf(g_bin_os + dl, sizeof(g_bin_os) - dl, "/face-os");
            } else {
                snprintf(g_bin_os, sizeof(g_bin_os), "face-os");
            }
        }
        return;
    }
    char dir[400] = {0};
    if (argc == 2) {
        snprintf(dir, sizeof(dir), "%s", argv[1]);
    } else if (env_dir && env_dir[0]) {
        snprintf(dir, sizeof(dir), "%s", env_dir);
    } else {
        const char *slash = strrchr(argv[0], '/');
        if (slash) {
            size_t dl = (size_t)(slash - argv[0]);
            if (dl >= sizeof(dir)) dl = sizeof(dir) - 1;
            memcpy(dir, argv[0], dl);
            dir[dl] = '\0';
        } else {
            snprintf(dir, sizeof(dir), ".");
        }
    }
    snprintf(g_bin_stream, sizeof(g_bin_stream), "%s/face-stream", dir);
    snprintf(g_bin_voice, sizeof(g_bin_voice), "%s/face-voice", dir);
    snprintf(g_bin_desk, sizeof(g_bin_desk), "%s/face-desk", dir);
    snprintf(g_bin_os, sizeof(g_bin_os), "%s/face-os", dir);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    resolve_binaries(argc, argv);

    printf("test_svd binaries:\n  stream=%s\n  voice =%s\n  desk  =%s\n  os    =%s\n",
           g_bin_stream, g_bin_voice, g_bin_desk, g_bin_os);

    test_face_stream();
    test_face_voice();
    test_face_desk();
    test_face_os();

    printf("\n=== test_svd: %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
