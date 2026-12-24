/*
 * face_cmd.c — Send commands to the face firmware over USB serial and show answers.
 *
 * Pure POSIX C11 replacement for tools/face_cmd.py (zero external library
 * dependencies).
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "kag_fs.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT "/dev/ttyACM0"
#define DEFAULT_BAUD 115200L
#define DEFAULT_OUT "/tmp/face-screen.jpg"
#define DEFAULT_PHOTO "/tmp/face-photo.jpg"
#define DEFAULT_MIC "/tmp/face-mic.wav"
#define DEFAULT_SECONDS 3.0

#define WRITE_TIMEOUT_MS 2000
#define MAX_BUFFER_BYTES (64u * 1024u * 1024u)

static volatile sig_atomic_t g_stop_sig = 0;

static void handle_stop_signal(int sig) {
    g_stop_sig = sig;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    /* R2-05: Ignore SIGPIPE so piped stdout EPIPE exits via termios restore. */
    (void)signal(SIGPIPE, SIG_IGN);
}

static double monotonic_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0.0;
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_ms_interruptible(int64_t ms) {
    if (ms <= 0 || g_stop_sig) {
        return;
    }
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000);
    req.tv_nsec = (long)((ms % 1000) * 1000000L);
    while (!g_stop_sig) {
        struct timespec rem;
        if (nanosleep(&req, &rem) == 0) {
            break;
        }
        if (errno != EINTR) {
            break;
        }
        req = rem;
    }
}

/* ---------- Dynamic bounds-checked byte buffer ---------- */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} buf_t;

static void buf_init(buf_t *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_free(buf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_clear(buf_t *b) {
    b->len = 0;
}

static bool buf_reserve(buf_t *b, size_t extra, size_t max_cap) {
    if (extra > max_cap || b->len > max_cap - extra) {
        return false;
    }
    size_t need = b->len + extra;
    if (need <= b->cap) {
        return true;
    }
    size_t new_cap = (b->cap == 0) ? 256 : b->cap;
    while (new_cap < need) {
        if (new_cap > max_cap / 2) {
            new_cap = max_cap;
            break;
        }
        new_cap *= 2;
    }
    if (new_cap < need) {
        return false;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, new_cap);
    if (p == NULL) {
        return false;
    }
    b->data = p;
    b->cap = new_cap;
    return true;
}

static bool buf_append(buf_t *b, const void *src, size_t n, size_t max_cap) {
    if (n == 0) {
        return true;
    }
    if (!buf_reserve(b, n, max_cap)) {
        return false;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

static bool buf_append_byte(buf_t *b, uint8_t c, size_t max_cap) {
    if (!buf_reserve(b, 1, max_cap)) {
        return false;
    }
    b->data[b->len++] = c;
    return true;
}

/* ---------- Serial port configuration & I/O ---------- */

static bool baud_to_speed(long baud, speed_t *out_speed) {
    switch (baud) {
    case 50: *out_speed = B50; return true;
    case 75: *out_speed = B75; return true;
    case 110: *out_speed = B110; return true;
    case 134: *out_speed = B134; return true;
    case 150: *out_speed = B150; return true;
    case 200: *out_speed = B200; return true;
    case 300: *out_speed = B300; return true;
    case 600: *out_speed = B600; return true;
    case 1200: *out_speed = B1200; return true;
    case 1800: *out_speed = B1800; return true;
    case 2400: *out_speed = B2400; return true;
    case 4800: *out_speed = B4800; return true;
    case 9600: *out_speed = B9600; return true;
    case 19200: *out_speed = B19200; return true;
    case 38400: *out_speed = B38400; return true;
    case 57600: *out_speed = B57600; return true;
    case 115200: *out_speed = B115200; return true;
#ifdef B230400
    case 230400: *out_speed = B230400; return true;
#endif
#ifdef B460800
    case 460800: *out_speed = B460800; return true;
#endif
#ifdef B500000
    case 500000: *out_speed = B500000; return true;
#endif
#ifdef B576000
    case 576000: *out_speed = B576000; return true;
#endif
#ifdef B921600
    case 921600: *out_speed = B921600; return true;
#endif
#ifdef B1000000
    case 1000000: *out_speed = B1000000; return true;
#endif
#ifdef B1152000
    case 1152000: *out_speed = B1152000; return true;
#endif
#ifdef B1500000
    case 1500000: *out_speed = B1500000; return true;
#endif
#ifdef B2000000
    case 2000000: *out_speed = B2000000; return true;
#endif
#ifdef B2500000
    case 2500000: *out_speed = B2500000; return true;
#endif
#ifdef B3000000
    case 3000000: *out_speed = B3000000; return true;
#endif
#ifdef B3500000
    case 3500000: *out_speed = B3500000; return true;
#endif
#ifdef B4000000
    case 4000000: *out_speed = B4000000; return true;
#endif
    default:
        return false;
    }
}

static int configure_raw_serial(int fd, speed_t speed,
                                struct termios *orig_out, bool *saved_out) {
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        return -1;
    }
    if (orig_out && saved_out) {
        *orig_out = tio;
        *saved_out = true;
    }

    tio.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP |
                               INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY);
    tio.c_oflag &= ~(tcflag_t)(OPOST);
    tio.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tio.c_cflag &= ~(tcflag_t)(CSIZE | PARENB | PARODD | CSTOPB);
#ifdef CRTSCTS
    tio.c_cflag &= ~(tcflag_t)CRTSCTS;
#endif
    tio.c_cflag |= (tcflag_t)(CS8 | CREAD | CLOCAL);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;

    if (cfsetispeed(&tio, speed) != 0 || cfsetospeed(&tio, speed) != 0) {
        return -1;
    }
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        return -1;
    }
    return 0;
}

static int set_modem_lines(int fd, int set_mask, int clear_mask) {
    int bits = 0;
    if (ioctl(fd, TIOCMGET, &bits) != 0) {
        if (errno == ENOTTY || errno == EINVAL || errno == EOPNOTSUPP) {
            return 0;
        }
        return -1;
    }
    bits |= set_mask;
    bits &= ~clear_mask;
    if (ioctl(fd, TIOCMSET, &bits) != 0) {
        if (errno == ENOTTY || errno == EINVAL || errno == EOPNOTSUPP) {
            return 0;
        }
        return -1;
    }
    return 0;
}

/*
 * Reset sequence matching tools/face_cmd.py:
 *   sleep 0.3s + flush input -> DTR=0, RTS=0 (0.1s) -> RTS=1 (0.2s)
 *   -> RTS=0 (0.2s) -> DTR=1 (board takes input only when DTR is asserted).
 */
static void reset_board(int fd) {
    sleep_ms_interruptible(300);
    if (g_stop_sig) {
        return;
    }
    (void)tcflush(fd, TCIFLUSH);

    (void)set_modem_lines(fd, 0, TIOCM_DTR | TIOCM_RTS);
    sleep_ms_interruptible(100);
    if (g_stop_sig) {
        return;
    }
    (void)set_modem_lines(fd, TIOCM_RTS, 0);
    sleep_ms_interruptible(200);
    if (g_stop_sig) {
        return;
    }
    (void)set_modem_lines(fd, 0, TIOCM_RTS);
    sleep_ms_interruptible(200);
    if (g_stop_sig) {
        return;
    }
    (void)set_modem_lines(fd, TIOCM_DTR, 0);
}

static bool serial_send_all(int fd, const uint8_t *data, size_t len) {
    size_t total = 0;
    double last_progress = monotonic_sec();

    while (total < len) {
        if (g_stop_sig) {
            fprintf(stderr, "Could not send to the board: interrupted\n");
            return false;
        }
        ssize_t sent = write(fd, data + total, len - total);
        if (sent > 0) {
            total += (size_t)sent;
            last_progress = monotonic_sec();
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent == 0 || (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            double elapsed_ms = (monotonic_sec() - last_progress) * 1000.0;
            if (elapsed_ms >= (double)WRITE_TIMEOUT_MS) {
                fprintf(stderr, "Could not send to the board: write timed out\n");
                return false;
            }
            int wait_ms = (int)((double)WRITE_TIMEOUT_MS - elapsed_ms);
            if (wait_ms > 50) {
                wait_ms = 50;
            }
            if (wait_ms < 1) {
                wait_ms = 1;
            }
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, wait_ms);
            if (pr < 0 && errno != EINTR) {
                fprintf(stderr, "Could not send to the board: %s\n", strerror(errno));
                return false;
            }
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                fprintf(stderr, "Could not send to the board: port disconnected\n");
                return false;
            }
            continue;
        }
        fprintf(stderr, "Could not send to the board: %s\n", strerror(errno));
        return false;
    }
    return true;
}

/* ---------- UTF-8 line sanitization & binary-safe search ---------- */

static bool utf8_sanitize_line(const uint8_t *in, size_t in_len, buf_t *out) {
    static const uint8_t fffd[3] = { 0xEF, 0xBF, 0xBD };
    buf_clear(out);

    size_t i = 0;
    while (i < in_len) {
        uint8_t b = in[i];
        if (b < 0x80) {
            if (!buf_append_byte(out, b, MAX_BUFFER_BYTES)) {
                return false;
            }
            i += 1;
        } else if (b >= 0xC2 && b <= 0xDF && i + 1 < in_len &&
                   (in[i + 1] & 0xC0) == 0x80) {
            if (!buf_append(out, in + i, 2, MAX_BUFFER_BYTES)) {
                return false;
            }
            i += 2;
        } else if (b >= 0xE0 && b <= 0xEF) {
            uint8_t lo = (b == 0xE0) ? 0xA0 : 0x80;
            uint8_t hi = (b == 0xED) ? 0x9F : 0xBF;
            if (i + 2 < in_len &&
                in[i + 1] >= lo && in[i + 1] <= hi &&
                (in[i + 2] & 0xC0) == 0x80) {
                if (!buf_append(out, in + i, 3, MAX_BUFFER_BYTES)) {
                    return false;
                }
                i += 3;
            } else {
                if (!buf_append(out, fffd, 3, MAX_BUFFER_BYTES)) {
                    return false;
                }
                if (i + 1 < in_len && in[i + 1] >= lo && in[i + 1] <= hi) {
                    i += 2; /* Maximal subpart of ill-formed 3-byte sequence. */
                } else {
                    i += 1;
                }
            }
        } else if (b >= 0xF0 && b <= 0xF4) {
            uint8_t lo = (b == 0xF0) ? 0x90 : 0x80;
            uint8_t hi = (b == 0xF4) ? 0x8F : 0xBF;
            if (i + 3 < in_len &&
                in[i + 1] >= lo && in[i + 1] <= hi &&
                (in[i + 2] & 0xC0) == 0x80 &&
                (in[i + 3] & 0xC0) == 0x80) {
                if (!buf_append(out, in + i, 4, MAX_BUFFER_BYTES)) {
                    return false;
                }
                i += 4;
            } else {
                if (!buf_append(out, fffd, 3, MAX_BUFFER_BYTES)) {
                    return false;
                }
                if (i + 1 < in_len && in[i + 1] >= lo && in[i + 1] <= hi) {
                    if (i + 2 < in_len && (in[i + 2] & 0xC0) == 0x80) {
                        i += 3;
                    } else {
                        i += 2;
                    }
                } else {
                    i += 1;
                }
            }
        } else {
            if (!buf_append(out, fffd, 3, MAX_BUFFER_BYTES)) {
                return false;
            }
            i += 1;
        }
    }

    /* Strip trailing '\r' characters (matches Python .rstrip("\r")). */
    while (out->len > 0 && out->data[out->len - 1] == '\r') {
        out->len -= 1;
    }
    /* NUL-terminate for convenience (without counting NUL in out->len). */
    if (!buf_reserve(out, 1, MAX_BUFFER_BYTES)) {
        return false;
    }
    out->data[out->len] = '\0';
    return true;
}

static bool bytes_start_with(const uint8_t *buf, size_t len, const char *prefix) {
    size_t plen = strlen(prefix);
    if (plen == 0) {
        return true;
    }
    return len >= plen && memcmp(buf, prefix, plen) == 0;
}

static bool bytes_contain(const uint8_t *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return true;
    }
    if (hay_len < nlen) {
        return false;
    }
    size_t limit = hay_len - nlen;
    for (size_t i = 0; i <= limit; ++i) {
        if (hay[i] == (uint8_t)needle[0] && memcmp(hay + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

/* ---------- Strict Base64 encode & decode ---------- */

static const char B64_ENC[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static bool b64_encode(const uint8_t *in, size_t in_len, buf_t *out) {
    buf_clear(out);
    if (in_len == 0) {
        return true;
    }
    if (in_len > (MAX_BUFFER_BYTES / 4u) * 3u) {
        return false;
    }
    size_t out_len = ((in_len + 2u) / 3u) * 4u;
    if (!buf_reserve(out, out_len, MAX_BUFFER_BYTES)) {
        return false;
    }

    size_t i = 0;
    size_t o = 0;
    while (i + 3 <= in_len) {
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((uint32_t)in[i + 1] << 8) |
                     (uint32_t)in[i + 2];
        out->data[o++] = (uint8_t)B64_ENC[(v >> 18) & 0x3Fu];
        out->data[o++] = (uint8_t)B64_ENC[(v >> 12) & 0x3Fu];
        out->data[o++] = (uint8_t)B64_ENC[(v >> 6) & 0x3Fu];
        out->data[o++] = (uint8_t)B64_ENC[v & 0x3Fu];
        i += 3;
    }
    size_t rem = in_len - i;
    if (rem == 1) {
        uint32_t v = (uint32_t)in[i] << 16;
        out->data[o++] = (uint8_t)B64_ENC[(v >> 18) & 0x3Fu];
        out->data[o++] = (uint8_t)B64_ENC[(v >> 12) & 0x3Fu];
        out->data[o++] = '=';
        out->data[o++] = '=';
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out->data[o++] = (uint8_t)B64_ENC[(v >> 18) & 0x3Fu];
        out->data[o++] = (uint8_t)B64_ENC[(v >> 12) & 0x3Fu];
        out->data[o++] = (uint8_t)B64_ENC[(v >> 6) & 0x3Fu];
        out->data[o++] = '=';
    }
    out->len = o;
    return true;
}

static int b64_char_val(uint8_t c) {
    if (c >= 'A' && c <= 'Z') {
        return (int)(c - 'A');
    }
    if (c >= 'a' && c <= 'z') {
        return (int)(c - 'a') + 26;
    }
    if (c >= '0' && c <= '9') {
        return (int)(c - '0') + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static bool b64_decode_strict(const uint8_t *in, size_t in_len, buf_t *out, const char **err_out) {
    buf_clear(out);
    if (in_len == 0) {
        return true;
    }
    if ((in_len % 4u) != 0) {
        *err_out = "Incorrect padding";
        return false;
    }

    size_t max_out = (in_len / 4u) * 3u;
    if (!buf_reserve(out, max_out, MAX_BUFFER_BYTES)) {
        *err_out = "Out of memory";
        return false;
    }

    size_t o = 0;
    for (size_t i = 0; i < in_len; i += 4) {
        uint8_t c0 = in[i];
        uint8_t c1 = in[i + 1];
        uint8_t c2 = in[i + 2];
        uint8_t c3 = in[i + 3];
        bool is_last = (i + 4 == in_len);

        int v0 = b64_char_val(c0);
        int v1 = b64_char_val(c1);
        if (v0 < 0 || v1 < 0) {
            *err_out = (c0 == '=' || c1 == '=') ? "Invalid padding" : "Non-base64 digit found";
            return false;
        }

        if (c2 == '=' && c3 == '=') {
            if (!is_last) {
                *err_out = "Excess data after padding";
                return false;
            }
            /* P2-18: Reject non-canonical non-zero trailing pad bits (RFC 4648 §3.5). */
            if ((v1 & 0x0F) != 0) {
                *err_out = "Non-zero trailing base64 pad bits";
                return false;
            }
            uint32_t v = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12);
            out->data[o++] = (uint8_t)((v >> 16) & 0xFFu);
        } else if (c2 == '=') {
            *err_out = "Invalid padding";
            return false;
        } else if (c3 == '=') {
            int v2 = b64_char_val(c2);
            if (v2 < 0) {
                *err_out = "Non-base64 digit found";
                return false;
            }
            if (!is_last) {
                *err_out = "Excess data after padding";
                return false;
            }
            /* P2-18: Reject non-canonical non-zero trailing pad bits (RFC 4648 §3.5). */
            if ((v2 & 0x03) != 0) {
                *err_out = "Non-zero trailing base64 pad bits";
                return false;
            }
            uint32_t v = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) | ((uint32_t)v2 << 6);
            out->data[o++] = (uint8_t)((v >> 16) & 0xFFu);
            out->data[o++] = (uint8_t)((v >> 8) & 0xFFu);
        } else {
            int v2 = b64_char_val(c2);
            int v3 = b64_char_val(c3);
            if (v2 < 0 || v3 < 0) {
                *err_out = "Non-base64 digit found";
                return false;
            }
            uint32_t v = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) |
                         ((uint32_t)v2 << 6) | (uint32_t)v3;
            out->data[o++] = (uint8_t)((v >> 16) & 0xFFu);
            out->data[o++] = (uint8_t)((v >> 8) & 0xFFu);
            out->data[o++] = (uint8_t)(v & 0xFFu);
        }
    }

    out->len = o;
    return true;
}

/* ---------- Path numbering & file I/O (raw + WAV) ---------- */

/*
 * Matches Python's next_numbered_path(base_path, number) using os.path.splitext.
 * Caller must free() the returned string.
 */
static char *make_numbered_path(const char *base_path, int number) {
    size_t blen = strlen(base_path);
    if (number <= 1) {
        char *copy = (char *)malloc(blen + 1);
        if (copy != NULL) {
            memcpy(copy, base_path, blen + 1);
        }
        return copy;
    }

    const char *slash = strrchr(base_path, '/');
    const char *base = (slash != NULL) ? (slash + 1) : base_path;

    /* Skip leading dots on basename (os.path.splitext treats ".hidden" as no ext). */
    const char *non_dot = base;
    while (*non_dot == '.') {
        non_dot++;
    }
    const char *dot = NULL;
    if (*non_dot != '\0') {
        dot = strrchr(non_dot, '.');
    }

    size_t root_len = (dot != NULL) ? (size_t)(dot - base_path) : blen;
    const char *ext = (dot != NULL) ? dot : "";
    size_t ext_len = strlen(ext);

    char numbuf[32];
    int nlen = snprintf(numbuf, sizeof(numbuf), "-%d", number);
    if (nlen < 0) {
        return NULL;
    }

    size_t total = root_len + (size_t)nlen + ext_len + 1;
    char *out = (char *)malloc(total);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, base_path, root_len);
    memcpy(out + root_len, numbuf, (size_t)nlen);
    memcpy(out + root_len + (size_t)nlen, ext, ext_len + 1);
    return out;
}

/* P2-01: Safe O_NOFOLLOW + 0600 atomic temp+rename write via pure-POSIX kag_fs. */
static bool write_all_file(const char *path, const uint8_t *data, size_t len) {
    char err[256] = {0};
    if (kag_write_file_atomic(path, data, len, true, err, sizeof(err)) != 0) {
        return false;
    }
    return true;
}

static void put_le16(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool write_wav_mono_16_44100(const char *path, const uint8_t *pcm, size_t pcm_len) {
    /* P2-17: Reject odd-length 16-bit PCM buffers and RIFF size overflow. */
    if ((pcm_len % 2u) != 0) {
        errno = EINVAL;
        return false;
    }
    if (pcm_len > (size_t)(UINT32_MAX - 44u)) {
        errno = EFBIG;
        return false;
    }
    uint32_t data_size = (uint32_t)pcm_len;
    uint32_t riff_size = 36u + data_size;

    uint8_t *wav = (uint8_t *)malloc(44u + pcm_len);
    if (wav == NULL) {
        errno = ENOMEM;
        return false;
    }
    memcpy(wav + 0, "RIFF", 4);
    put_le32(wav + 4, riff_size);
    memcpy(wav + 8, "WAVE", 4);
    memcpy(wav + 12, "fmt ", 4);
    put_le32(wav + 16, 16u);     /* PCM fmt chunk size */
    put_le16(wav + 20, 1u);      /* AudioFormat = PCM */
    put_le16(wav + 22, 1u);      /* NumChannels = 1 */
    put_le32(wav + 24, 44100u);  /* SampleRate = 44100 */
    put_le32(wav + 28, 88200u);  /* ByteRate = 44100 * 1 * 2 */
    put_le16(wav + 32, 2u);      /* BlockAlign = 1 * 2 */
    put_le16(wav + 34, 16u);     /* BitsPerSample = 16 */
    memcpy(wav + 36, "data", 4);
    put_le32(wav + 40, data_size);
    if (pcm_len > 0) {
        memcpy(wav + 44, pcm, pcm_len);
    }

    bool ok = write_all_file(path, wav, 44u + pcm_len);
    int saved_errno = errno;
    free(wav);
    errno = saved_errno;
    return ok;
}

static bool read_entire_file(const char *path, buf_t *out) {
    buf_clear(out);
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }
    uint8_t tmp[8192];
    for (;;) {
        size_t got = fread(tmp, 1, sizeof(tmp), fp);
        if (got > 0) {
            if (!buf_append(out, tmp, got, MAX_BUFFER_BYTES)) {
                (void)fclose(fp);
                errno = ENOMEM;
                return false;
            }
        }
        if (got < sizeof(tmp)) {
            if (ferror(fp)) {
                int saved_errno = errno ? errno : EIO;
                (void)fclose(fp);
                errno = saved_errno;
                return false;
            }
            break;
        }
    }
    (void)fclose(fp);
    return true;
}

/* ---------- Block transfer tracking & diagnostics ---------- */

typedef enum {
    BLOCK_NONE = 0,
    BLOCK_SHOT,
    BLOCK_PHOTO,
    BLOCK_MIC
} block_kind_t;

static const char *block_kind_name(block_kind_t k) {
    switch (k) {
    case BLOCK_SHOT: return "shot";
    case BLOCK_PHOTO: return "photo";
    case BLOCK_MIC: return "mic";
    default: return "unknown";
    }
}

static const char *block_end_marker(block_kind_t k) {
    switch (k) {
    case BLOCK_SHOT: return "SHOT_END";
    case BLOCK_PHOTO: return "PHOTO_END";
    case BLOCK_MIC: return "MIC_END";
    default: return "";
    }
}

typedef struct {
    size_t line_len;
    size_t count;
} len_hist_entry_t;

typedef struct {
    size_t total_lines;
    len_hist_entry_t *hist;
    size_t hist_len;
    size_t hist_cap;
    size_t bad_count;
    char bad_samples[3][101];
} block_stats_t;

static void block_stats_init(block_stats_t *st) {
    memset(st, 0, sizeof(*st));
}

static void block_stats_reset(block_stats_t *st) {
    st->total_lines = 0;
    st->hist_len = 0;
    st->bad_count = 0;
    memset(st->bad_samples, 0, sizeof(st->bad_samples));
}

static void block_stats_free(block_stats_t *st) {
    free(st->hist);
    memset(st, 0, sizeof(*st));
}

static void block_stats_record_line(block_stats_t *st, const uint8_t *line, size_t len) {
    st->total_lines += 1;

    bool found = false;
    for (size_t i = 0; i < st->hist_len; ++i) {
        if (st->hist[i].line_len == len) {
            st->hist[i].count += 1;
            found = true;
            break;
        }
    }
    if (!found) {
        if (st->hist_len == st->hist_cap) {
            size_t new_cap = (st->hist_cap == 0) ? 16 : st->hist_cap * 2;
            len_hist_entry_t *p = (len_hist_entry_t *)realloc(
                st->hist, new_cap * sizeof(len_hist_entry_t));
            if (p != NULL) {
                st->hist = p;
                st->hist_cap = new_cap;
            }
        }
        if (st->hist_len < st->hist_cap) {
            st->hist[st->hist_len].line_len = len;
            st->hist[st->hist_len].count = 1;
            st->hist_len += 1;
        }
    }

    /* Check if line has characters outside A-Za-z0-9+/ (matches face_cmd.py). */
    bool has_other = false;
    for (size_t i = 0; i < len; ++i) {
        if (b64_char_val(line[i]) < 0) {
            has_other = true;
            break;
        }
    }
    if (has_other) {
        if (st->bad_count < 3) {
            size_t copy_len = (len < 100) ? len : 100;
            for (size_t i = 0; i < copy_len; ++i) {
                st->bad_samples[st->bad_count][i] = (line[i] == '\0') ? '?' : (char)line[i];
            }
            st->bad_samples[st->bad_count][copy_len] = '\0';
        }
        st->bad_count += 1;
    }
}

static int cmp_hist_entry(const void *a, const void *b) {
    const len_hist_entry_t *ea = (const len_hist_entry_t *)a;
    const len_hist_entry_t *eb = (const len_hist_entry_t *)b;
    if (ea->line_len < eb->line_len) {
        return -1;
    }
    if (ea->line_len > eb->line_len) {
        return 1;
    }
    return 0;
}

static bool is_ascii_space(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* ---------- Command runner & session state ---------- */

typedef struct {
    int fd;
    const char *out_path;
    const char *photo_path;
    const char *mic_path;
    bool no_reset;
    double seconds;
    const char **commands;
    size_t num_commands;

    buf_t pending;
    size_t pending_pos;
    buf_t line_buf;

    block_kind_t block_kind;
    buf_t block_data;
    block_stats_t block_stats;

    int shot_number;
    int photo_number;
    int mic_number;
    bool started;
    int status;
    double idle_since;
    double deadline;
} session_t;

static void bump_deadline(session_t *s, double target) {
    if (target > s->deadline) {
        s->deadline = target;
    }
}

/* Returns false if the peer disconnected/errored (stop polling). */
static bool drain_into_pending(session_t *s, int wait_ms) {
    struct pollfd pfd;
    pfd.fd = s->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int pr = poll(&pfd, 1, wait_ms);
    if (pr < 0) {
        return (errno == EINTR);
    }
    if (pr == 0) {
        return true;
    }
    if (pfd.revents & POLLIN) {
        uint8_t chunk[4096];
        for (;;) {
            ssize_t nread = read(s->fd, chunk, sizeof(chunk));
            if (nread > 0) {
                if (!buf_append(&s->pending, chunk, (size_t)nread, MAX_BUFFER_BYTES)) {
                    s->status = 1;
                    return false;
                }
                s->idle_since = monotonic_sec();
            } else if (nread == 0) {
                return false;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    if (g_stop_sig) {
                        return false;
                    }
                    continue;
                }
                return false;
            }
        }
    }
    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
        return false;
    }
    return true;
}

static void sleep_while_draining(session_t *s, double delay_sec) {
    double end_time = monotonic_sec() + delay_sec;
    while (!g_stop_sig) {
        double now = monotonic_sec();
        if (now >= end_time) {
            break;
        }
        double rem_ms = (end_time - now) * 1000.0;
        int wait_ms = (rem_ms > 50.0) ? 50 : ((rem_ms < 1.0) ? 1 : (int)rem_ms);
        if (!drain_into_pending(s, wait_ms)) {
            break;
        }
    }
}

static bool parse_nonneg_double(const char *str, double *out) {
    if (str == NULL || *str == '\0') {
        return false;
    }
    if (is_ascii_space((uint8_t)*str)) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    double val = strtod(str, &end);
    if (end == str || *end != '\0' || errno == ERANGE || !isfinite(val) || val < 0.0) {
        return false;
    }
    *out = val;
    return true;
}

static bool parse_baud(const char *str, speed_t *out_speed) {
    if (str == NULL || *str < '0' || *str > '9') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long val = strtol(str, &end, 10);
    if (end == str || *end != '\0' || errno != 0 || val <= 0) {
        return false;
    }
    return baud_to_speed(val, out_speed);
}

static bool send_commands(session_t *s) {
    bool ok = true;
    buf_t raw_file;
    buf_t b64_buf;
    buf_t tx_buf;
    buf_init(&raw_file);
    buf_init(&b64_buf);
    buf_init(&tx_buf);

    for (size_t idx = 0; idx < s->num_commands; ++idx) {
        if (g_stop_sig) {
            ok = false;
            break;
        }
        const char *cmd = s->commands[idx];

        if (strncmp(cmd, "pause:", 6) == 0) {
            double delay = 0.0;
            if (!parse_nonneg_double(cmd + 6, &delay)) {
                fprintf(stderr, "Invalid pause duration: %s\n", cmd);
                ok = false;
                continue;
            }
            double now = monotonic_sec();
            double extra = (s->seconds + 12.0 > 15.0) ? (s->seconds + 12.0) : 15.0;
            bump_deadline(s, now + delay + extra);
            sleep_while_draining(s, delay);
            s->idle_since = monotonic_sec();
            continue;
        }

        if (strncmp(cmd, "playwav:", 8) == 0) {
            const char *wav_path = cmd + 8;
            if (!read_entire_file(wav_path, &raw_file)) {
                fprintf(stderr, "Could not read %s: %s\n", wav_path, strerror(errno));
                ok = false;
                continue;
            }
            if (!b64_encode(raw_file.data, raw_file.len, &b64_buf)) {
                fprintf(stderr, "Could not encode %s: file too large or out of memory\n", wav_path);
                ok = false;
                continue;
            }
            double now = monotonic_sec();
            bump_deadline(s, now + 20.0 + (double)b64_buf.len / 20000.0);

            char header[64];
            int hlen = snprintf(header, sizeof(header), "playwav %zu\n", raw_file.len);
            if (hlen < 0 || !serial_send_all(s->fd, (const uint8_t *)header, (size_t)hlen)) {
                ok = false;
                goto cleanup;
            }

            uint8_t line_chunk[121];
            for (size_t off = 0; off < b64_buf.len; off += 120) {
                size_t clen = b64_buf.len - off;
                if (clen > 120) {
                    clen = 120;
                }
                memcpy(line_chunk, b64_buf.data + off, clen);
                line_chunk[clen] = '\n';
                if (!serial_send_all(s->fd, line_chunk, clen + 1)) {
                    ok = false;
                    goto cleanup;
                }
                if (((off / 120u) % 4u) == 3u) {
                    sleep_ms_interruptible(5);
                }
            }

            static const uint8_t play_end[] = "PLAY_END\n";
            if (!serial_send_all(s->fd, play_end, sizeof(play_end) - 1)) {
                ok = false;
                goto cleanup;
            }
            s->idle_since = monotonic_sec();
            continue;
        }

        size_t clen = strlen(cmd);
        buf_clear(&tx_buf);
        if (!buf_append(&tx_buf, cmd, clen, MAX_BUFFER_BYTES) ||
            !buf_append_byte(&tx_buf, '\n', MAX_BUFFER_BYTES)) {
            fprintf(stderr, "Could not send to the board: out of memory\n");
            ok = false;
            goto cleanup;
        }
        if (!serial_send_all(s->fd, tx_buf.data, tx_buf.len)) {
            ok = false;
            goto cleanup;
        }
        double now = monotonic_sec();
        double extra = (s->seconds + 12.0 > 15.0) ? (s->seconds + 12.0) : 15.0;
        bump_deadline(s, now + extra);
        s->idle_since = now;
    }

cleanup:
    buf_free(&raw_file);
    buf_free(&b64_buf);
    buf_free(&tx_buf);
    return ok;
}

static void finish_block(session_t *s) {
    block_kind_t kind = s->block_kind;
    s->block_kind = BLOCK_NONE;

    const char *base_path = NULL;
    const char *label = NULL;
    int num = 0;

    if (kind == BLOCK_SHOT) {
        s->shot_number += 1;
        num = s->shot_number;
        base_path = s->out_path;
        label = "screenshot";
    } else if (kind == BLOCK_PHOTO) {
        s->photo_number += 1;
        num = s->photo_number;
        base_path = s->photo_path;
        label = "photo";
    } else {
        s->mic_number += 1;
        num = s->mic_number;
        base_path = s->mic_path;
        label = "mic";
    }

    char *path = make_numbered_path(base_path, num);
    if (path == NULL) {
        fprintf(stderr, "Out of memory creating output path\n");
        s->status = 1;
        block_stats_reset(&s->block_stats);
        buf_clear(&s->block_data);
        return;
    }

    buf_t payload;
    buf_init(&payload);
    const char *b64_err = NULL;

    if (!b64_decode_strict(s->block_data.data, s->block_data.len, &payload, &b64_err)) {
        size_t plen = strlen(path);
        char *b64_path = (char *)malloc(plen + 5);
        if (b64_path != NULL) {
            memcpy(b64_path, path, plen);
            memcpy(b64_path + plen, ".b64", 5);
            (void)write_all_file(b64_path, s->block_data.data, s->block_data.len);
        }

        if (s->block_stats.hist_len > 1) {
            qsort(s->block_stats.hist, s->block_stats.hist_len,
                  sizeof(len_hist_entry_t), cmp_hist_entry);
        }

        printf("[%s damaged: %s; %zu characters in %zu lines, line lengths [",
               label, b64_err, s->block_data.len, s->block_stats.total_lines);
        size_t show_hist = (s->block_stats.hist_len < 6) ? s->block_stats.hist_len : 6;
        for (size_t i = 0; i < show_hist; ++i) {
            if (i > 0) {
                printf(", ");
            }
            printf("(%zu, %zu)", s->block_stats.hist[i].line_len, s->block_stats.hist[i].count);
        }
        printf("], %zu lines with other characters; saved as %s.b64]\n",
               s->block_stats.bad_count, path);

        size_t show_bad = (s->block_stats.bad_count < 3) ? s->block_stats.bad_count : 3;
        for (size_t i = 0; i < show_bad; ++i) {
            printf("   unexpected line: %s\n", s->block_stats.bad_samples[i]);
        }
        (void)fflush(stdout);

        free(b64_path);
        s->status = 1;
        if (kind == BLOCK_SHOT) {
            s->shot_number -= 1;
        } else if (kind == BLOCK_PHOTO) {
            s->photo_number -= 1;
        } else {
            s->mic_number -= 1;
        }
    } else if (kind == BLOCK_MIC) {
        if (!write_wav_mono_16_44100(path, payload.data, payload.len)) {
            fprintf(stderr, "Could not write %s: %s\n", path, strerror(errno));
            s->status = 1;
        } else {
            double secs = (double)payload.len / (44100.0 * 2.0);
            printf("[mic saved: %s, %zu bytes, %.2f s]\n", path, payload.len, secs);
            (void)fflush(stdout);
        }
    } else {
        if (!write_all_file(path, payload.data, payload.len)) {
            fprintf(stderr, "Could not write %s: %s\n", path, strerror(errno));
            s->status = 1;
        } else {
            printf("[%s saved: %s, %zu bytes]\n", label, path, payload.len);
            (void)fflush(stdout);
        }
    }

    buf_free(&payload);
    free(path);
    block_stats_reset(&s->block_stats);
    buf_clear(&s->block_data);
}

static void process_line(session_t *s, const uint8_t *line, size_t len) {
    if (s->block_kind == BLOCK_NONE) {
        if (bytes_start_with(line, len, "SHOT_BEGIN")) {
            s->block_kind = BLOCK_SHOT;
            buf_clear(&s->block_data);
            block_stats_reset(&s->block_stats);
            bump_deadline(s, monotonic_sec() + 20.0);
            return;
        }
        if (bytes_start_with(line, len, "PHOTO_BEGIN")) {
            s->block_kind = BLOCK_PHOTO;
            buf_clear(&s->block_data);
            block_stats_reset(&s->block_stats);
            bump_deadline(s, monotonic_sec() + 25.0);
            return;
        }
        if (bytes_start_with(line, len, "MIC_BEGIN")) {
            s->block_kind = BLOCK_MIC;
            buf_clear(&s->block_data);
            block_stats_reset(&s->block_stats);
            bump_deadline(s, monotonic_sec() + 25.0);
            return;
        }

        bool is_esp_log = bytes_start_with(line, len, "I (") ||
                          bytes_start_with(line, len, "W (") ||
                          bytes_start_with(line, len, "E (");
        if (!is_esp_log ||
            bytes_contain(line, len, "face:") ||
            bytes_contain(line, len, "E (")) {
            if (len > 0) {
                (void)fwrite(line, 1, len, stdout);
            }
            (void)fputc('\n', stdout);
            (void)fflush(stdout);
        }

        if (!s->started && bytes_contain(line, len, "face ready")) {
            s->started = true;
            if (!send_commands(s)) {
                s->status = 1;
            }
        }
        return;
    }

    const char *end_marker = block_end_marker(s->block_kind);
    if (bytes_start_with(line, len, end_marker)) {
        finish_block(s);
        return;
    }

    /* Strip leading/trailing whitespace before appending to block_data. */
    size_t start = 0;
    while (start < len && is_ascii_space(line[start])) {
        start++;
    }
    size_t stop = len;
    while (stop > start && is_ascii_space(line[stop - 1])) {
        stop--;
    }
    if (stop > start) {
        if (!buf_append(&s->block_data, line + start, stop - start, MAX_BUFFER_BYTES)) {
            fprintf(stderr, "Block transfer exceeded maximum buffer size\n");
            s->status = 1;
            s->block_kind = BLOCK_NONE;
            buf_clear(&s->block_data);
            block_stats_reset(&s->block_stats);
            return;
        }
    }
    block_stats_record_line(&s->block_stats, line, len);
}

static void process_pending_lines(session_t *s) {
    while (!g_stop_sig) {
        size_t avail = s->pending.len - s->pending_pos;
        if (avail == 0) {
            break;
        }
        uint8_t *nl = (uint8_t *)memchr(s->pending.data + s->pending_pos, '\n', avail);
        if (nl == NULL) {
            break;
        }
        size_t raw_len = (size_t)(nl - (s->pending.data + s->pending_pos));
        if (!utf8_sanitize_line(s->pending.data + s->pending_pos, raw_len, &s->line_buf)) {
            fprintf(stderr, "Out of memory processing serial line\n");
            s->status = 1;
            return;
        }
        s->pending_pos += raw_len + 1;

        /* Compact pending buffer before process_line (which may append to pending). */
        if (s->pending_pos == s->pending.len) {
            s->pending.len = 0;
            s->pending_pos = 0;
        } else if (s->pending_pos >= 65536) {
            size_t rest = s->pending.len - s->pending_pos;
            memmove(s->pending.data, s->pending.data + s->pending_pos, rest);
            s->pending.len = rest;
            s->pending_pos = 0;
        }

        process_line(s, s->line_buf.data, s->line_buf.len);
    }

    if (s->pending_pos > 0) {
        size_t rest = s->pending.len - s->pending_pos;
        if (rest > 0) {
            memmove(s->pending.data, s->pending.data + s->pending_pos, rest);
        }
        s->pending.len = rest;
        s->pending_pos = 0;
    }
}

/* ---------- CLI argument parsing ---------- */

static void print_usage(FILE *stream, const char *prog) {
    fprintf(stream,
            "usage: %s [-h] [--port PATH] [--baud N] [--out PATH] [--photo PATH]\n"
            "          [--mic PATH] [--no-reset] [--seconds N] [commands ...]\n"
            "\n"
            "Send commands to the face firmware.\n"
            "\n"
            "positional arguments:\n"
            "  commands      commands; pause:SECONDS, playwav:PATH\n"
            "\n"
            "options:\n"
            "  -h, --help    show this help message and exit\n"
            "  --port PATH   serial port (default: %s)\n"
            "  --baud N      serial baud rate (default: %ld)\n"
            "  --out PATH    where to save screenshots (default: %s)\n"
            "  --photo PATH  where to save camera photos (default: %s)\n"
            "  --mic PATH    where to save microphone recordings (default: %s)\n"
            "  --no-reset    do not restart the board\n"
            "  --seconds N   seconds of silence before stopping (default: %.0f)\n",
            prog, DEFAULT_PORT, DEFAULT_BAUD, DEFAULT_OUT,
            DEFAULT_PHOTO, DEFAULT_MIC, DEFAULT_SECONDS);
}

static bool match_opt_value(int argc, char **argv, int *idx, const char *name, const char **out_val) {
    const char *arg = argv[*idx];
    size_t nlen = strlen(name);
    if (strcmp(arg, name) == 0) {
        if (*idx + 1 >= argc) {
            fprintf(stderr, "error: argument %s: expected one argument\n", name);
            return false;
        }
        *idx += 1;
        *out_val = argv[*idx];
        return true;
    }
    if (strncmp(arg, name, nlen) == 0 && arg[nlen] == '=') {
        *out_val = arg + nlen + 1;
        return true;
    }
    return false;
}

int main(int argc, char **argv) {
    const char *prog = (argc > 0 && argv[0] != NULL) ? argv[0] : "face-cmd";
    const char *port = DEFAULT_PORT;
    speed_t speed = B115200;
    const char *out_path = DEFAULT_OUT;
    const char *photo_path = DEFAULT_PHOTO;
    const char *mic_path = DEFAULT_MIC;
    bool no_reset = false;
    double seconds = DEFAULT_SECONDS;

    const char **commands = NULL;
    size_t num_commands = 0;
    size_t cap_commands = 0;
    bool end_of_opts = false;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        const char *val = NULL;

        if (!end_of_opts && strcmp(arg, "--") == 0) {
            end_of_opts = true;
            continue;
        }
        if (!end_of_opts && (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)) {
            free(commands);
            print_usage(stdout, prog);
            return 0;
        }
        if (!end_of_opts && strcmp(arg, "--no-reset") == 0) {
            no_reset = true;
            continue;
        }
        if (!end_of_opts && (strcmp(arg, "--port") == 0 || strncmp(arg, "--port=", 7) == 0)) {
            if (!match_opt_value(argc, argv, &i, "--port", &val) || *val == '\0') {
                if (val != NULL && *val == '\0') {
                    fprintf(stderr, "error: argument --port: empty path\n");
                }
                free(commands);
                return 2;
            }
            port = val;
            continue;
        }
        if (!end_of_opts && (strcmp(arg, "--baud") == 0 || strncmp(arg, "--baud=", 7) == 0)) {
            if (!match_opt_value(argc, argv, &i, "--baud", &val)) {
                free(commands);
                return 2;
            }
            if (!parse_baud(val, &speed)) {
                fprintf(stderr, "error: argument --baud: invalid or unsupported baud rate: '%s'\n", val);
                free(commands);
                return 2;
            }
            continue;
        }
        if (!end_of_opts && (strcmp(arg, "--out") == 0 || strncmp(arg, "--out=", 6) == 0)) {
            if (!match_opt_value(argc, argv, &i, "--out", &val) || *val == '\0') {
                if (val != NULL && *val == '\0') {
                    fprintf(stderr, "error: argument --out: empty path\n");
                }
                free(commands);
                return 2;
            }
            out_path = val;
            continue;
        }
        if (!end_of_opts && (strcmp(arg, "--photo") == 0 || strncmp(arg, "--photo=", 8) == 0)) {
            if (!match_opt_value(argc, argv, &i, "--photo", &val) || *val == '\0') {
                if (val != NULL && *val == '\0') {
                    fprintf(stderr, "error: argument --photo: empty path\n");
                }
                free(commands);
                return 2;
            }
            photo_path = val;
            continue;
        }
        if (!end_of_opts && (strcmp(arg, "--mic") == 0 || strncmp(arg, "--mic=", 6) == 0)) {
            if (!match_opt_value(argc, argv, &i, "--mic", &val) || *val == '\0') {
                if (val != NULL && *val == '\0') {
                    fprintf(stderr, "error: argument --mic: empty path\n");
                }
                free(commands);
                return 2;
            }
            mic_path = val;
            continue;
        }
        if (!end_of_opts && (strcmp(arg, "--seconds") == 0 || strncmp(arg, "--seconds=", 10) == 0)) {
            if (!match_opt_value(argc, argv, &i, "--seconds", &val)) {
                free(commands);
                return 2;
            }
            if (!parse_nonneg_double(val, &seconds)) {
                fprintf(stderr, "error: argument --seconds: invalid float value: '%s'\n", val);
                free(commands);
                return 2;
            }
            continue;
        }
        if (!end_of_opts && arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "error: unrecognized arguments: %s\n", arg);
            print_usage(stderr, prog);
            free(commands);
            return 2;
        }

        if (strncmp(arg, "pause:", 6) == 0) {
            double check_delay = 0.0;
            if (!parse_nonneg_double(arg + 6, &check_delay)) {
                fprintf(stderr, "error: invalid pause duration: '%s'\n", arg);
                free(commands);
                return 2;
            }
        }

        if (num_commands == cap_commands) {
            size_t new_cap = (cap_commands == 0) ? 16 : cap_commands * 2;
            const char **p = (const char **)realloc(commands, new_cap * sizeof(const char *));
            if (p == NULL) {
                fprintf(stderr, "error: out of memory\n");
                free(commands);
                return 2;
            }
            commands = p;
            cap_commands = new_cap;
        }
        commands[num_commands++] = arg;
    }

    install_signal_handlers();

    int fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "Could not open %s: %s\n", port, strerror(errno));
        free(commands);
        return 2;
    }

    struct termios orig_tio;
    bool tio_saved = false;
    if (configure_raw_serial(fd, speed, &orig_tio, &tio_saved) != 0) {
        fprintf(stderr, "Could not open %s: %s\n", port, strerror(errno));
        if (tio_saved) (void)tcsetattr(fd, TCSANOW, &orig_tio);
        (void)close(fd);
        free(commands);
        return 2;
    }

    session_t sess;
    memset(&sess, 0, sizeof(sess));
    sess.fd = fd;
    sess.out_path = out_path;
    sess.photo_path = photo_path;
    sess.mic_path = mic_path;
    sess.no_reset = no_reset;
    sess.seconds = seconds;
    sess.commands = commands;
    sess.num_commands = num_commands;
    buf_init(&sess.pending);
    buf_init(&sess.line_buf);
    buf_init(&sess.block_data);
    block_stats_init(&sess.block_stats);

    if (!no_reset) {
        reset_board(fd);
    }

    double start_now = monotonic_sec();
    sess.idle_since = start_now;
    double init_window = (seconds + 15.0 > 25.0) ? (seconds + 15.0) : 25.0;
    sess.deadline = start_now + init_window;

    if (!g_stop_sig && no_reset) {
        drain_into_pending(&sess, 0);
        process_pending_lines(&sess);
        if (!sess.started && !g_stop_sig) {
            sess.started = true;
            if (!send_commands(&sess)) {
                sess.status = 1;
            }
            process_pending_lines(&sess);
        }
    }

    uint8_t chunk[4096];
    while (!g_stop_sig) {
        double now = monotonic_sec();
        if (now >= sess.deadline) {
            break;
        }
        if (sess.started && sess.block_kind == BLOCK_NONE &&
            (now - sess.idle_since) > sess.seconds) {
            break;
        }

        double wait_sec = sess.deadline - now;
        if (sess.started && sess.block_kind == BLOCK_NONE) {
            double idle_rem = sess.seconds - (now - sess.idle_since);
            if (idle_rem < wait_sec) {
                wait_sec = idle_rem;
            }
        }
        int wait_ms = 100;
        if (wait_sec * 1000.0 < (double)wait_ms) {
            wait_ms = (wait_sec <= 0.0) ? 1 : (int)(wait_sec * 1000.0) + 1;
        }

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue;
        }

        bool eof_or_err = false;
        if (pfd.revents & POLLIN) {
            for (;;) {
                ssize_t nread = read(fd, chunk, sizeof(chunk));
                if (nread > 0) {
                    sess.idle_since = monotonic_sec();
                    if (!buf_append(&sess.pending, chunk, (size_t)nread, MAX_BUFFER_BYTES)) {
                        fprintf(stderr, "Incoming serial buffer exceeded limit\n");
                        sess.status = 1;
                        eof_or_err = true;
                        break;
                    }
                } else if (nread == 0) {
                    eof_or_err = true;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == EINTR) {
                        if (g_stop_sig) {
                            break;
                        }
                        continue;
                    }
                    eof_or_err = true;
                    break;
                }
            }
            process_pending_lines(&sess);
        }

        if (eof_or_err || (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            break;
        }
    }

    int final_status = sess.status;
    if (g_stop_sig) {
        final_status = 128 + (int)g_stop_sig;
    } else {
        if (sess.block_kind != BLOCK_NONE) {
            fprintf(stderr, "Incomplete %s transfer when deadline expired.\n",
                    block_kind_name(sess.block_kind));
            final_status = 1;
        }
        if (!sess.started) {
            fprintf(stderr, "The board did not announce itself. Is the face firmware on it?\n");
            final_status = 1;
        }
    }

    block_stats_free(&sess.block_stats);
    buf_free(&sess.block_data);
    buf_free(&sess.line_buf);
    buf_free(&sess.pending);
    if (tio_saved) {
        (void)tcsetattr(fd, TCSANOW, &orig_tio);
    }
    (void)close(fd);
    free(commands);
    (void)fflush(stdout);
    (void)fflush(stderr);
    return final_status;
}
