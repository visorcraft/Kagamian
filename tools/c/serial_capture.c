/*
 * serial_capture.c — Restart the ESP32-P4 board and print its USB serial output.
 *
 * Pure POSIX C11 replacement for tools/serial-capture.py (zero external library
 * dependencies).
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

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
#define DEFAULT_SECONDS 15.0

static volatile sig_atomic_t g_stop = 0;

static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do not set SA_RESTART so poll()/nanosleep() return EINTR. */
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
    if (ms <= 0 || g_stop) {
        return;
    }
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000);
    req.tv_nsec = (long)((ms % 1000) * 1000000L);
    while (!g_stop) {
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
            return 0; /* Virtual PTY or port without modem control lines. */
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
 * Hold the chip in reset for a moment, then let it start normally.
 * Mirrors tools/serial-capture.py (esptool sequence):
 *   sleep 0.5s + flush input -> DTR=0, RTS=0 (0.1s) -> RTS=1 (0.2s) -> RTS=0 (0.2s)
 */
static void restart_board(int fd) {
    sleep_ms_interruptible(500);
    if (g_stop) {
        return;
    }
    (void)tcflush(fd, TCIFLUSH);

    (void)set_modem_lines(fd, 0, TIOCM_DTR | TIOCM_RTS);
    sleep_ms_interruptible(100);
    if (g_stop) {
        return;
    }
    (void)set_modem_lines(fd, TIOCM_RTS, 0);
    sleep_ms_interruptible(200);
    if (g_stop) {
        return;
    }
    (void)set_modem_lines(fd, 0, TIOCM_RTS);
    sleep_ms_interruptible(200);
}

/* Streaming RFC 3629 UTF-8 sanitizer (replaces invalid sequences with U+FFFD). */
typedef struct {
    uint8_t buf[4];
    size_t len;
    size_t need;
    uint8_t min_second;
    uint8_t max_second;
} utf8_stream_t;

static void utf8_emit_fffd(FILE *out) {
    static const uint8_t fffd[3] = { 0xEF, 0xBF, 0xBD };
    (void)fwrite(fffd, 1, sizeof(fffd), out);
}

static void utf8_stream_write(utf8_stream_t *st, const uint8_t *data, size_t n, FILE *out) {
    for (size_t i = 0; i < n; ++i) {
        uint8_t b = data[i];
    reprocess:
        if (st->need == 0) {
            if (b < 0x80) {
                (void)fputc((int)b, out);
            } else if (b >= 0xC2 && b <= 0xDF) {
                st->buf[0] = b;
                st->len = 1;
                st->need = 2;
                st->min_second = 0x80;
                st->max_second = 0xBF;
            } else if (b == 0xE0) {
                st->buf[0] = b;
                st->len = 1;
                st->need = 3;
                st->min_second = 0xA0;
                st->max_second = 0xBF;
            } else if ((b >= 0xE1 && b <= 0xEC) || (b >= 0xEE && b <= 0xEF)) {
                st->buf[0] = b;
                st->len = 1;
                st->need = 3;
                st->min_second = 0x80;
                st->max_second = 0xBF;
            } else if (b == 0xED) {
                st->buf[0] = b;
                st->len = 1;
                st->need = 3;
                st->min_second = 0x80;
                st->max_second = 0x9F;
            } else if (b == 0xF0) {
                st->buf[0] = b;
                st->len = 1;
                st->need = 4;
                st->min_second = 0x90;
                st->max_second = 0xBF;
            } else if (b >= 0xF1 && b <= 0xF3) {
                st->buf[0] = b;
                st->len = 1;
                st->need = 4;
                st->min_second = 0x80;
                st->max_second = 0xBF;
            } else if (b == 0xF4) {
                st->buf[0] = b;
                st->len = 1;
                st->need = 4;
                st->min_second = 0x80;
                st->max_second = 0x8F;
            } else {
                utf8_emit_fffd(out);
            }
        } else {
            uint8_t lo = (st->len == 1) ? st->min_second : 0x80;
            uint8_t hi = (st->len == 1) ? st->max_second : 0xBF;
            if (b >= lo && b <= hi) {
                st->buf[st->len++] = b;
                if (st->len == st->need) {
                    (void)fwrite(st->buf, 1, st->len, out);
                    st->len = 0;
                    st->need = 0;
                }
            } else {
                utf8_emit_fffd(out);
                st->len = 0;
                st->need = 0;
                goto reprocess;
            }
        }
    }
}

static void utf8_stream_flush(utf8_stream_t *st, FILE *out) {
    if (st->len > 0) {
        utf8_emit_fffd(out);
        st->len = 0;
        st->need = 0;
    }
}

static bool parse_nonneg_double(const char *s, double *out) {
    if (s == NULL || *s == '\0') {
        return false;
    }
    if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    double val = strtod(s, &end);
    if (end == s || *end != '\0' || errno == ERANGE || !isfinite(val) || val < 0.0) {
        return false;
    }
    *out = val;
    return true;
}

static bool parse_baud(const char *s, speed_t *out_speed) {
    if (s == NULL || *s < '0' || *s > '9') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long val = strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno != 0 || val <= 0) {
        return false;
    }
    return baud_to_speed(val, out_speed);
}

static void print_usage(FILE *stream, const char *prog) {
    fprintf(stream,
            "usage: %s [-h] [--port PATH] [--baud N] [--seconds N] [--no-reset]\n"
            "\n"
            "Restart the board and print its output.\n"
            "\n"
            "options:\n"
            "  -h, --help     show this help message and exit\n"
            "  --port PATH    serial port (default: %s)\n"
            "  --baud N       serial baud rate (default: %ld)\n"
            "  --seconds N    seconds to listen (default: %.0f)\n"
            "  --no-reset     do not restart the board first\n",
            prog, DEFAULT_PORT, DEFAULT_BAUD, DEFAULT_SECONDS);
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
    const char *prog = (argc > 0 && argv[0] != NULL) ? argv[0] : "serial-capture";
    const char *port = DEFAULT_PORT;
    speed_t speed = B115200;
    double seconds = DEFAULT_SECONDS;
    bool no_reset = false;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        const char *val = NULL;

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout, prog);
            return 0;
        } else if (strcmp(arg, "--no-reset") == 0) {
            no_reset = true;
        } else if (strcmp(arg, "--port") == 0 || strncmp(arg, "--port=", 7) == 0) {
            if (!match_opt_value(argc, argv, &i, "--port", &val) || *val == '\0') {
                if (val != NULL && *val == '\0') {
                    fprintf(stderr, "error: argument --port: empty path\n");
                }
                return 2;
            }
            port = val;
        } else if (strcmp(arg, "--baud") == 0 || strncmp(arg, "--baud=", 7) == 0) {
            if (!match_opt_value(argc, argv, &i, "--baud", &val)) {
                return 2;
            }
            if (!parse_baud(val, &speed)) {
                fprintf(stderr, "error: argument --baud: invalid or unsupported baud rate: '%s'\n", val);
                return 2;
            }
        } else if (strcmp(arg, "--seconds") == 0 || strncmp(arg, "--seconds=", 10) == 0) {
            if (!match_opt_value(argc, argv, &i, "--seconds", &val)) {
                return 2;
            }
            if (!parse_nonneg_double(val, &seconds)) {
                fprintf(stderr, "error: argument --seconds: invalid float value: '%s'\n", val);
                return 2;
            }
        } else {
            fprintf(stderr, "error: unrecognized arguments: %s\n", arg);
            print_usage(stderr, prog);
            return 2;
        }
    }

    install_signal_handlers();

    int fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "Could not open %s: %s\n", port, strerror(errno));
        return 1;
    }

    struct termios orig_tio;
    bool tio_saved = false;
    if (configure_raw_serial(fd, speed, &orig_tio, &tio_saved) != 0) {
        fprintf(stderr, "Could not open %s: %s\n", port, strerror(errno));
        if (tio_saved) (void)tcsetattr(fd, TCSANOW, &orig_tio);
        (void)close(fd);
        return 1;
    }

    if (!no_reset) {
        restart_board(fd);
    }

    utf8_stream_t utf8;
    memset(&utf8, 0, sizeof(utf8));

    double deadline = monotonic_sec() + seconds;
    uint8_t chunk[4096];

    while (!g_stop) {
        double now = monotonic_sec();
        if (now >= deadline) {
            break;
        }
        double rem_ms_d = (deadline - now) * 1000.0;
        int timeout_ms = 200;
        if (rem_ms_d < (double)timeout_ms) {
            timeout_ms = (rem_ms_d < 1.0) ? 1 : (int)rem_ms_d;
        }

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue;
        }

        if (pfd.revents & POLLIN) {
            for (;;) {
                ssize_t nread = read(fd, chunk, sizeof(chunk));
                if (nread > 0) {
                    utf8_stream_write(&utf8, chunk, (size_t)nread, stdout);
                    if (fflush(stdout) != 0) {
                        g_stop = 1;
                        break;
                    }
                } else if (nread == 0) {
                    goto done;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == EINTR) {
                        if (g_stop) {
                            goto done;
                        }
                        continue;
                    }
                    goto done;
                }
            }
        }

        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            break;
        }
    }

done:
    utf8_stream_flush(&utf8, stdout);
    (void)fflush(stdout);
    if (tio_saved) {
        (void)tcsetattr(fd, TCSANOW, &orig_tio);
    }
    (void)close(fd);
    return 0;
}
