/*
 * test_serial.c — CLI and real-PTY end-to-end test suite for serial-capture
 * and face-cmd.
 *
 * Pure POSIX C11 (uses posix_openpt/grantpt/unlockpt/ptsname — zero external
 * library dependencies).
 *
 * Usage:
 *   ./test_serial [path/to/serial-capture] [path/to/face-cmd]
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static const char *g_sc_bin = "./serial-capture";
static const char *g_fc_bin = "./face-cmd";

static int g_passed = 0;
static int g_failed = 0;

static double monotonic_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0.0;
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_ms(int ms) {
    if (ms <= 0) {
        return;
    }
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) != 0 && errno == EINTR) {
    }
}

/* ---------- Dynamic buffer helper for test captures ---------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} tbuf_t;

static void tbuf_init(tbuf_t *b) {
    b->data = (char *)malloc(256);
    if (b->data != NULL) {
        b->data[0] = '\0';
        b->cap = 256;
    } else {
        b->cap = 0;
    }
    b->len = 0;
}

static void tbuf_free(tbuf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void tbuf_append(tbuf_t *b, const char *src, size_t n) {
    if (n == 0) {
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t new_cap = (b->cap == 0) ? 256 : b->cap;
        while (new_cap < b->len + n + 1) {
            new_cap *= 2;
        }
        char *p = (char *)realloc(b->data, new_cap);
        if (p == NULL) {
            abort();
        }
        b->data = p;
        b->cap = new_cap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
}

/* ---------- PTY & subprocess harness ---------- */

typedef struct {
    int master_fd;
    char slave_path[128];
} pty_pair_t;

static bool pty_open_pair(pty_pair_t *p) {
    memset(p, 0, sizeof(*p));
    p->master_fd = -1;

    int mfd = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (mfd < 0) {
        perror("posix_openpt");
        return false;
    }
    if (grantpt(mfd) != 0 || unlockpt(mfd) != 0) {
        perror("grantpt/unlockpt");
        (void)close(mfd);
        return false;
    }
    char *sname = ptsname(mfd);
    if (sname == NULL || strlen(sname) >= sizeof(p->slave_path)) {
        (void)close(mfd);
        return false;
    }
    strcpy(p->slave_path, sname);

    int fl = fcntl(mfd, F_GETFL);
    if (fl >= 0) {
        (void)fcntl(mfd, F_SETFL, fl | O_NONBLOCK);
    }

    p->master_fd = mfd;
    return true;
}

static void pty_set_raw(const pty_pair_t *p) {
    int sfd = open(p->slave_path, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (sfd < 0) {
        return;
    }
    struct termios tio;
    if (tcgetattr(sfd, &tio) == 0) {
        tio.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP |
                                   INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY);
        tio.c_oflag &= ~(tcflag_t)(OPOST);
        tio.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
        tio.c_cflag &= ~(tcflag_t)(CSIZE | PARENB | PARODD | CSTOPB);
        tio.c_cflag |= (tcflag_t)(CS8 | CREAD | CLOCAL);
        (void)tcsetattr(sfd, TCSANOW, &tio);
    }
    (void)close(sfd);
}

static void pty_close_master(pty_pair_t *p) {
    if (p->master_fd >= 0) {
        (void)close(p->master_fd);
        p->master_fd = -1;
    }
}

typedef struct {
    pid_t pid;
    int out_fd;
    int err_fd;
    tbuf_t out;
    tbuf_t err;
    int wait_status;
    bool reaped;
} proc_t;

static bool proc_spawn(proc_t *pr, char *const argv[]) {
    memset(pr, 0, sizeof(*pr));
    pr->pid = -1;
    pr->out_fd = -1;
    pr->err_fd = -1;
    tbuf_init(&pr->out);
    tbuf_init(&pr->err);

    int out_pipe[2];
    int err_pipe[2];
    if (pipe(out_pipe) != 0) {
        tbuf_free(&pr->out);
        tbuf_free(&pr->err);
        return false;
    }
    if (pipe(err_pipe) != 0) {
        (void)close(out_pipe[0]);
        (void)close(out_pipe[1]);
        tbuf_free(&pr->out);
        tbuf_free(&pr->err);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        (void)close(out_pipe[0]);
        (void)close(out_pipe[1]);
        (void)close(err_pipe[0]);
        (void)close(err_pipe[1]);
        tbuf_free(&pr->out);
        tbuf_free(&pr->err);
        return false;
    }

    if (pid == 0) {
        (void)close(out_pipe[0]);
        (void)close(err_pipe[0]);
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(err_pipe[1], STDERR_FILENO);
        (void)close(out_pipe[1]);
        (void)close(err_pipe[1]);
        execv(argv[0], argv);
        _exit(127);
    }

    (void)close(out_pipe[1]);
    (void)close(err_pipe[1]);
    int fl1 = fcntl(out_pipe[0], F_GETFL);
    if (fl1 >= 0) {
        (void)fcntl(out_pipe[0], F_SETFL, fl1 | O_NONBLOCK | O_CLOEXEC);
    }
    int fl2 = fcntl(err_pipe[0], F_GETFL);
    if (fl2 >= 0) {
        (void)fcntl(err_pipe[0], F_SETFL, fl2 | O_NONBLOCK | O_CLOEXEC);
    }

    pr->pid = pid;
    pr->out_fd = out_pipe[0];
    pr->err_fd = err_pipe[0];
    return true;
}

static void proc_drain_nonblock(proc_t *pr) {
    char tmp[4096];
    if (pr->out_fd >= 0) {
        for (;;) {
            ssize_t n = read(pr->out_fd, tmp, sizeof(tmp));
            if (n > 0) {
                tbuf_append(&pr->out, tmp, (size_t)n);
            } else if (n == 0) {
                (void)close(pr->out_fd);
                pr->out_fd = -1;
                break;
            } else {
                break;
            }
        }
    }
    if (pr->err_fd >= 0) {
        for (;;) {
            ssize_t n = read(pr->err_fd, tmp, sizeof(tmp));
            if (n > 0) {
                tbuf_append(&pr->err, tmp, (size_t)n);
            } else if (n == 0) {
                (void)close(pr->err_fd);
                pr->err_fd = -1;
                break;
            } else {
                break;
            }
        }
    }
}

static bool proc_wait_timeout(proc_t *pr, double timeout_sec) {
    double deadline = monotonic_sec() + timeout_sec;
    while (!pr->reaped || pr->out_fd >= 0 || pr->err_fd >= 0) {
        proc_drain_nonblock(pr);
        if (!pr->reaped) {
            pid_t r = waitpid(pr->pid, &pr->wait_status, WNOHANG);
            if (r == pr->pid) {
                pr->reaped = true;
                proc_drain_nonblock(pr);
                if (pr->out_fd < 0 && pr->err_fd < 0) {
                    break;
                }
            }
        }
        if (pr->reaped && pr->out_fd < 0 && pr->err_fd < 0) {
            break;
        }
        double now = monotonic_sec();
        if (now >= deadline) {
            if (!pr->reaped) {
                (void)kill(pr->pid, SIGKILL);
                (void)waitpid(pr->pid, &pr->wait_status, 0);
                pr->reaped = true;
            }
            proc_drain_nonblock(pr);
            return false;
        }
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        if (pr->out_fd >= 0) {
            pfds[nfds].fd = pr->out_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (pr->err_fd >= 0) {
            pfds[nfds].fd = pr->err_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (nfds > 0) {
            (void)poll(pfds, nfds, 20);
        } else {
            sleep_ms(10);
        }
    }
    return true;
}

static int proc_exit_code(const proc_t *pr) {
    if (!pr->reaped || !WIFEXITED(pr->wait_status)) {
        return -1;
    }
    return WEXITSTATUS(pr->wait_status);
}

static void proc_cleanup(proc_t *pr) {
    if (!pr->reaped && pr->pid > 0) {
        (void)kill(pr->pid, SIGKILL);
        (void)waitpid(pr->pid, &pr->wait_status, 0);
        pr->reaped = true;
    }
    if (pr->out_fd >= 0) {
        (void)close(pr->out_fd);
        pr->out_fd = -1;
    }
    if (pr->err_fd >= 0) {
        (void)close(pr->err_fd);
        pr->err_fd = -1;
    }
    tbuf_free(&pr->out);
    tbuf_free(&pr->err);
}

static bool pty_write_all(int mfd, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0;
    double deadline = monotonic_sec() + 3.0;
    while (off < len) {
        ssize_t n = write(mfd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            if (monotonic_sec() >= deadline) {
                return false;
            }
            struct pollfd pfd;
            pfd.fd = mfd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            (void)poll(&pfd, 1, 20);
        } else {
            return false;
        }
    }
    return true;
}

static bool pty_write_str(int mfd, const char *s) {
    return pty_write_all(mfd, s, strlen(s));
}

/* Read from PTY master into rx until needle appears (draining child stdout/stderr too). */
static bool pty_read_until(int mfd, proc_t *pr, tbuf_t *rx, const char *needle, double timeout_sec) {
    double deadline = monotonic_sec() + timeout_sec;
    char tmp[1024];
    while (strstr(rx->data, needle) == NULL) {
        proc_drain_nonblock(pr);
        if (monotonic_sec() >= deadline) {
            return false;
        }
        struct pollfd pfd;
        pfd.fd = mfd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, 20);
        if (r > 0 && (pfd.revents & POLLIN)) {
            for (;;) {
                ssize_t n = read(mfd, tmp, sizeof(tmp));
                if (n > 0) {
                    tbuf_append(rx, tmp, (size_t)n);
                } else {
                    break;
                }
            }
        }
    }
    return true;
}

static bool read_file_bytes(const char *path, tbuf_t *out) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }
    char tmp[4096];
    for (;;) {
        size_t got = fread(tmp, 1, sizeof(tmp), fp);
        if (got > 0) {
            tbuf_append(out, tmp, got);
        }
        if (got < sizeof(tmp)) {
            bool ok = !ferror(fp);
            (void)fclose(fp);
            return ok;
        }
    }
}

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void check_result(const char *name, bool cond, const char *detail) {
    if (cond) {
        g_passed++;
        printf("  [PASS] %s\n", name);
    } else {
        g_failed++;
        fprintf(stderr, "  [FAIL] %s: %s\n", name, detail ? detail : "assertion failed");
    }
}

/* ---------- Helper to run simple CLI invocations ---------- */

static bool run_cli(char *const argv[], int expected_rc,
                    const char *out_substr, const char *err_substr,
                    char *fail_buf, size_t fail_cap) {
    proc_t pr;
    if (!proc_spawn(&pr, argv)) {
        snprintf(fail_buf, fail_cap, "spawn failed");
        return false;
    }
    bool done = proc_wait_timeout(&pr, 5.0);
    int rc = proc_exit_code(&pr);
    bool ok = done && (rc == expected_rc);
    if (!ok) {
        snprintf(fail_buf, fail_cap, "done=%d rc=%d (expected %d) out='%s' err='%s'",
                 (int)done, rc, expected_rc, pr.out.data, pr.err.data);
    } else if (out_substr != NULL && strstr(pr.out.data, out_substr) == NULL) {
        ok = false;
        snprintf(fail_buf, fail_cap, "stdout missing '%s', got '%s'", out_substr, pr.out.data);
    } else if (err_substr != NULL && strstr(pr.err.data, err_substr) == NULL) {
        ok = false;
        snprintf(fail_buf, fail_cap, "stderr missing '%s', got '%s'", err_substr, pr.err.data);
    }
    proc_cleanup(&pr);
    return ok;
}

/* ---------- Suite A: serial-capture CLI tests ---------- */

static void test_serial_capture_cli(void) {
    char msg[512];

    {
        char *argv[] = { (char *)g_sc_bin, "--help", NULL };
        bool ok = run_cli(argv, 0, "--no-reset", NULL, msg, sizeof(msg));
        check_result("sc_help_long", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "-h", NULL };
        bool ok = run_cli(argv, 0, "--baud", NULL, msg, sizeof(msg));
        check_result("sc_help_short", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "--unknown-flag", NULL };
        bool ok = run_cli(argv, 2, NULL, "unrecognized", msg, sizeof(msg));
        check_result("sc_unknown_flag", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "--port", NULL };
        bool ok = run_cli(argv, 2, NULL, "expected one argument", msg, sizeof(msg));
        check_result("sc_missing_port_val", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "--seconds", "notanumber", NULL };
        bool ok = run_cli(argv, 2, NULL, "invalid float", msg, sizeof(msg));
        check_result("sc_bad_seconds_str", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "--seconds=-2.5", NULL };
        bool ok = run_cli(argv, 2, NULL, "invalid float", msg, sizeof(msg));
        check_result("sc_bad_seconds_neg", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "--baud", "12345", NULL };
        bool ok = run_cli(argv, 2, NULL, "baud", msg, sizeof(msg));
        check_result("sc_bad_baud", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "unexpected_positional", NULL };
        bool ok = run_cli(argv, 2, NULL, "unrecognized", msg, sizeof(msg));
        check_result("sc_unexpected_pos", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "--port", "/dev/kag_no_such_tty_999",
                         "--no-reset", "--seconds", "0.1", NULL };
        bool ok = run_cli(argv, 1, NULL, "Could not open", msg, sizeof(msg));
        check_result("sc_nonexistent_port", ok, msg);
    }
    {
        char *argv[] = { (char *)g_sc_bin, "--port", "/dev/null",
                         "--no-reset", "--seconds", "0.1", NULL };
        bool ok = run_cli(argv, 1, NULL, "Could not open", msg, sizeof(msg));
        check_result("sc_non_tty_port", ok, msg);
    }
}

/* ---------- Suite B: serial-capture PTY end-to-end tests ---------- */

static void test_serial_capture_pty(void) {
    char msg[512];

    /* 11. Basic PTY capture + raw termios verification + split UTF-8 + invalid UTF-8 replacement */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            /* Intentionally start PTY in cooked/echo/2-stop/parity mode to verify raw setup! */
            int sfd = open(pty.slave_path, O_RDWR | O_NOCTTY | O_CLOEXEC);
            if (sfd >= 0) {
                struct termios cooked;
                if (tcgetattr(sfd, &cooked) == 0) {
                    cooked.c_lflag |= (ICANON | ECHO);
                    cooked.c_oflag |= OPOST;
                    cooked.c_cflag |= (PARENB | CSTOPB);
                    (void)tcsetattr(sfd, TCSANOW, &cooked);
                }
                (void)close(sfd);
            }

            char *argv[] = { (char *)g_sc_bin, "--port", pty.slave_path,
                             "--baud=921600", "--no-reset", "--seconds=0.45", NULL };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                /* Wait until serial-capture opens & configures raw 8N1 mode. */
                bool raw_verified = false;
                double wait_end = monotonic_sec() + 1.5;
                while (monotonic_sec() < wait_end) {
                    struct termios cur;
                    if (tcgetattr(pty.master_fd, &cur) == 0) {
                        if ((cur.c_lflag & (ICANON | ECHO)) == 0 &&
                            (cur.c_oflag & OPOST) == 0 &&
                            (cur.c_cflag & (CSIZE | PARENB | CSTOPB)) == CS8) {
                            raw_verified = true;
                            break;
                        }
                    }
                    sleep_ms(10);
                }

                /* Write UTF-8 with split 4-byte emoji (U+1F680 = F0 9F 9A 80) + invalid 0xFF byte. */
                const uint8_t part1[] = { 'h', 'e', 'l', 'l', 'o', ' ', 0xC3, 0xA9, ' ', 0xF0, 0x9F };
                const uint8_t part2[] = { 0x9A, 0x80, ' ', 0xFF, '\n' };
                (void)pty_write_all(pty.master_fd, part1, sizeof(part1));
                sleep_ms(40);
                (void)pty_write_all(pty.master_fd, part2, sizeof(part2));

                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                const char expected[] = "hello \xC3\xA9 \xF0\x9F\x9A\x80 \xEF\xBF\xBD\n";
                ok = raw_verified && done && rc == 0 &&
                     pr.out.len == sizeof(expected) - 1 &&
                     memcmp(pr.out.data, expected, sizeof(expected) - 1) == 0 &&
                     pr.err.len == 0;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "raw=%d done=%d rc=%d out_len=%zu err='%s'",
                             (int)raw_verified, (int)done, rc, pr.out.len, pr.err.data);
                }
                proc_cleanup(&pr);
            } else {
                snprintf(msg, sizeof(msg), "spawn failed");
            }
            pty_close_master(&pty);
        } else {
            snprintf(msg, sizeof(msg), "pty_open_pair failed");
        }
        check_result("sc_pty_no_reset_raw_termios_and_utf8", ok, msg);
    }

    /* 12. SIGTERM clean graceful shutdown + flushed stdout */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = { (char *)g_sc_bin, "--port", pty.slave_path,
                             "--no-reset", "--seconds", "30", NULL };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                sleep_ms(60);
                (void)pty_write_str(pty.master_fd, "line-before-sigterm\n");
                double wait_end = monotonic_sec() + 2.0;
                while (strstr(pr.out.data, "line-before-sigterm\n") == NULL &&
                       monotonic_sec() < wait_end) {
                    proc_drain_nonblock(&pr);
                    sleep_ms(10);
                }
                double t0 = monotonic_sec();
                (void)kill(pr.pid, SIGTERM);
                bool done = proc_wait_timeout(&pr, 2.0);
                double dt = monotonic_sec() - t0;
                int rc = proc_exit_code(&pr);
                ok = done && rc == 0 && dt < 1.5 &&
                     strstr(pr.out.data, "line-before-sigterm\n") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "done=%d rc=%d dt=%.2fs out='%s' err='%s'",
                             (int)done, rc, dt, pr.out.data, pr.err.data);
                }
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("sc_pty_sigterm_graceful", ok, msg);
    }

    /* 13. SIGINT clean graceful shutdown */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = { (char *)g_sc_bin, "--port", pty.slave_path,
                             "--no-reset", "--seconds", "30", NULL };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                sleep_ms(60);
                (void)pty_write_str(pty.master_fd, "line-before-sigint\n");
                double wait_end = monotonic_sec() + 2.0;
                while (strstr(pr.out.data, "line-before-sigint\n") == NULL &&
                       monotonic_sec() < wait_end) {
                    proc_drain_nonblock(&pr);
                    sleep_ms(10);
                }
                (void)kill(pr.pid, SIGINT);
                bool done = proc_wait_timeout(&pr, 2.0);
                int rc = proc_exit_code(&pr);
                ok = done && rc == 0 && strstr(pr.out.data, "line-before-sigint\n") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "done=%d rc=%d out='%s'", (int)done, rc, pr.out.data);
                }
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("sc_pty_sigint_graceful", ok, msg);
    }

    /* 14. Default reset mode flushes stale pre-reset bytes and captures fresh boot lines */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = { (char *)g_sc_bin, "--port", pty.slave_path,
                             "--seconds", "0.5", NULL };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                /* Write stale output during initial 500ms settle before tcflush(TCIFLUSH). */
                sleep_ms(100);
                (void)pty_write_str(pty.master_fd, "STALE_PRE_RESET\n");
                /* Wait past full 1.0s restart sequence, then write post-reset boot line. */
                sleep_ms(1050);
                (void)pty_write_str(pty.master_fd, "FRESH_BOOT_LINE\n");

                bool done = proc_wait_timeout(&pr, 4.0);
                int rc = proc_exit_code(&pr);
                ok = done && rc == 0 &&
                     strstr(pr.out.data, "FRESH_BOOT_LINE\n") != NULL &&
                     strstr(pr.out.data, "STALE_PRE_RESET") == NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "done=%d rc=%d out='%s' err='%s'",
                             (int)done, rc, pr.out.data, pr.err.data);
                }
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("sc_pty_reset_flushes_stale", ok, msg);
    }
}

/* ---------- Suite C: face-cmd CLI tests ---------- */

static void test_face_cmd_cli(void) {
    char msg[512];

    {
        char *argv[] = { (char *)g_fc_bin, "--help", NULL };
        bool ok = run_cli(argv, 0, "playwav:PATH", NULL, msg, sizeof(msg));
        check_result("fc_help_long", ok, msg);
    }
    {
        char *argv[] = { (char *)g_fc_bin, "-h", NULL };
        bool ok = run_cli(argv, 0, "--photo", NULL, msg, sizeof(msg));
        check_result("fc_help_short", ok, msg);
    }
    {
        char *argv[] = { (char *)g_fc_bin, "--bogus-flag", NULL };
        bool ok = run_cli(argv, 2, NULL, "unrecognized", msg, sizeof(msg));
        check_result("fc_unknown_flag", ok, msg);
    }
    {
        char *argv[] = { (char *)g_fc_bin, "--out", NULL };
        bool ok = run_cli(argv, 2, NULL, "expected one argument", msg, sizeof(msg));
        check_result("fc_missing_out_val", ok, msg);
    }
    {
        char *argv[] = { (char *)g_fc_bin, "--seconds", "nan", NULL };
        bool ok = run_cli(argv, 2, NULL, "invalid float", msg, sizeof(msg));
        check_result("fc_bad_seconds_nan", ok, msg);
    }
    {
        char *argv[] = { (char *)g_fc_bin, "--baud=999", NULL };
        bool ok = run_cli(argv, 2, NULL, "baud", msg, sizeof(msg));
        check_result("fc_bad_baud", ok, msg);
    }
    {
        char *argv[] = { (char *)g_fc_bin, "--no-reset", "pause:xyz", NULL };
        bool ok = run_cli(argv, 2, NULL, "pause", msg, sizeof(msg));
        check_result("fc_bad_pause_cmd", ok, msg);
    }
    {
        char *argv[] = { (char *)g_fc_bin, "--port", "/dev/kag_no_such_tty_999",
                         "--no-reset", NULL };
        bool ok = run_cli(argv, 2, NULL, "Could not open", msg, sizeof(msg));
        check_result("fc_nonexistent_port_rc2", ok, msg);
    }
}

/* ---------- Suite D: face-cmd PTY end-to-end tests ---------- */

static void test_face_cmd_pty(void) {
    char msg[512];
    char tmpdir_tpl[] = "/tmp/test_serial_XXXXXX";
    char *tmpdir = mkdtemp(tmpdir_tpl);
    if (tmpdir == NULL) {
        check_result("fc_mkdtemp", false, strerror(errno));
        return;
    }

    /* 23. --no-reset interleaved options + JSON command + ESP-IDF log filtering + CRLF strip */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "faces", "state",
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds=0.25",
                "{\"cmd\":\"ping\"}",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got_cmds = pty_read_until(pty.master_fd, &pr, &rx, "{\"cmd\":\"ping\"}\n", 2.0);
                if (got_cmds) {
                    (void)pty_write_str(pty.master_fd,
                                        "I (100) wifi: noisy hidden log\r\n"
                                        "W (101) main: hidden warning\r\n"
                                        "I (102) face: visible face info\r\n"
                                        "E (103) drv: visible error\r\n"
                                        "neutral happy surprised\r\n"
                                        "{\"ok\":true}\r\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                ok = got_cmds && done && rc == 0 &&
                     strcmp(rx.data, "faces\nstate\n{\"cmd\":\"ping\"}\n") == 0 &&
                     strstr(pr.out.data, "I (102) face: visible face info\n") != NULL &&
                     strstr(pr.out.data, "E (103) drv: visible error\n") != NULL &&
                     strstr(pr.out.data, "neutral happy surprised\n") != NULL &&
                     strstr(pr.out.data, "{\"ok\":true}\n") != NULL &&
                     strstr(pr.out.data, "noisy hidden") == NULL &&
                     strstr(pr.out.data, "hidden warning") == NULL &&
                     strchr(pr.out.data, '\r') == NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d rx='%s' out='%s' err='%s'",
                             (int)got_cmds, (int)done, rc, rx.data, pr.out.data, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("fc_pty_no_reset_interleaved_json_and_filter", ok, msg);
    }

    /* 24. Reset mode waits for "face ready" + pause:SECONDS timing */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--seconds", "0.25",
                "face happy", "pause:0.18", "fps",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                /* Wait past reset sequence (~0.8s), then announce ready. */
                sleep_ms(950);
                (void)pty_write_str(pty.master_fd,
                                    "I (50) boot: booting\n"
                                    "face ready. Type help for commands.\n");

                tbuf_t rx;
                tbuf_init(&rx);
                bool got_first = pty_read_until(pty.master_fd, &pr, &rx, "face happy\n", 2.0);
                double t_first = monotonic_sec();
                bool got_second = false;
                double dt = 0.0;
                if (got_first) {
                    (void)pty_write_str(pty.master_fd, "face: happy\n");
                    got_second = pty_read_until(pty.master_fd, &pr, &rx, "fps\n", 2.0);
                    dt = monotonic_sec() - t_first;
                    if (got_second) {
                        (void)pty_write_str(pty.master_fd, "fps: 60\n");
                    }
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                ok = got_first && got_second && dt >= 0.14 && done && rc == 0 &&
                     strstr(pr.out.data, "face ready") != NULL &&
                     strstr(pr.out.data, "face: happy\n") != NULL &&
                     strstr(pr.out.data, "fps: 60\n") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "first=%d second=%d dt=%.3fs done=%d rc=%d out='%s' err='%s'",
                             (int)got_first, (int)got_second, dt, (int)done, rc, pr.out.data, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("fc_pty_reset_face_ready_and_pause", ok, msg);
    }

    /* 25. SHOT (x2 numbering), PHOTO, and MIC WAV capture */
    {
        char out_path[256], out2_path[256], photo_path[256], mic_path[256];
        snprintf(out_path, sizeof(out_path), "%s/screen.jpg", tmpdir);
        snprintf(out2_path, sizeof(out2_path), "%s/screen-2.jpg", tmpdir);
        snprintf(photo_path, sizeof(photo_path), "%s/cam.jpg", tmpdir);
        snprintf(mic_path, sizeof(mic_path), "%s/rec.wav", tmpdir);

        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds", "0.25",
                "--out", out_path,
                "--photo", photo_path,
                "--mic", mic_path,
                "capture_all",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "capture_all\n", 2.0);
                if (got) {
                    /*
                     * Shot 1: bytes FF D8 FF E0 00 -> base64 "/9j/4AA="
                     * Shot 2: bytes "ABCD"         -> base64 "QUJDRA=="
                     * Photo 1: bytes "PHOTO1"      -> base64 "UEhPVE8x"
                     * Mic 1: bytes 01 02 03 04 05 06 07 08 -> base64 "AQIDBAUGBwg="
                     */
                    (void)pty_write_str(pty.master_fd,
                                        "SHOT_BEGIN 5\r\n"
                                        "  /9j/\r\n"
                                        "4AA=  \r\n"
                                        "SHOT_END\r\n"
                                        "SHOT_BEGIN 4\n"
                                        "QUJDRA==\n"
                                        "SHOT_END\n"
                                        "PHOTO_BEGIN 6\n"
                                        "UEhPVE8x\n"
                                        "PHOTO_END\n"
                                        "MIC_BEGIN 8\n"
                                        "AQIDBAUGBwg=\n"
                                        "MIC_END\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);

                tbuf_t f_s1, f_s2, f_ph, f_mic;
                tbuf_init(&f_s1);
                tbuf_init(&f_s2);
                tbuf_init(&f_ph);
                tbuf_init(&f_mic);
                bool rd_ok = read_file_bytes(out_path, &f_s1) &&
                             read_file_bytes(out2_path, &f_s2) &&
                             read_file_bytes(photo_path, &f_ph) &&
                             read_file_bytes(mic_path, &f_mic);

                const uint8_t exp_s1[5] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00 };
                const uint8_t exp_pcm[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

                bool wav_ok = false;
                if (rd_ok && f_mic.len == 44 + 8) {
                    const uint8_t *w = (const uint8_t *)f_mic.data;
                    wav_ok = memcmp(w + 0, "RIFF", 4) == 0 &&
                             get_le32(w + 4) == 36u + 8u &&
                             memcmp(w + 8, "WAVE", 4) == 0 &&
                             memcmp(w + 12, "fmt ", 4) == 0 &&
                             get_le32(w + 16) == 16u &&
                             get_le16(w + 20) == 1u &&
                             get_le16(w + 22) == 1u &&
                             get_le32(w + 24) == 44100u &&
                             get_le32(w + 28) == 88200u &&
                             get_le16(w + 32) == 2u &&
                             get_le16(w + 34) == 16u &&
                             memcmp(w + 36, "data", 4) == 0 &&
                             get_le32(w + 40) == 8u &&
                             memcmp(w + 44, exp_pcm, 8) == 0;
                }

                ok = got && done && rc == 0 && rd_ok && wav_ok &&
                     f_s1.len == 5 && memcmp(f_s1.data, exp_s1, 5) == 0 &&
                     f_s2.len == 4 && memcmp(f_s2.data, "ABCD", 4) == 0 &&
                     f_ph.len == 6 && memcmp(f_ph.data, "PHOTO1", 6) == 0 &&
                     strstr(pr.out.data, "[screenshot saved:") != NULL &&
                     strstr(pr.out.data, "[photo saved:") != NULL &&
                     strstr(pr.out.data, "[mic saved:") != NULL &&
                     strstr(pr.out.data, "QUJDRA==") == NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d rd=%d wav=%d out='%s' err='%s'",
                             (int)got, (int)done, rc, (int)rd_ok, (int)wav_ok, pr.out.data, pr.err.data);
                }

                tbuf_free(&f_s1);
                tbuf_free(&f_s2);
                tbuf_free(&f_ph);
                tbuf_free(&f_mic);
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        (void)unlink(out_path);
        (void)unlink(out2_path);
        (void)unlink(photo_path);
        (void)unlink(mic_path);
        check_result("fc_pty_shot_photo_mic_wav_and_numbering", ok, msg);
    }

    /* 26. Damaged base64 diagnostic, .b64 dump, exit code 1, and counter rollback */
    {
        char dmg_path[256], b64_path[264];
        snprintf(dmg_path, sizeof(dmg_path), "%s/dmg.jpg", tmpdir);
        snprintf(b64_path, sizeof(b64_path), "%s/dmg.jpg.b64", tmpdir);

        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds", "0.25",
                "--out", dmg_path,
                "get_shots",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "get_shots\n", 2.0);
                if (got) {
                    (void)pty_write_str(pty.master_fd,
                                        "SHOT_BEGIN 10\n"
                                        "NOT!!VALID\n"
                                        "SHOT_END\n"
                                        "SHOT_BEGIN 5\n"
                                        "SGVsbG8=\n"
                                        "SHOT_END\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);

                tbuf_t f_b64, f_good;
                tbuf_init(&f_b64);
                tbuf_init(&f_good);
                bool rd_ok = read_file_bytes(b64_path, &f_b64) &&
                             read_file_bytes(dmg_path, &f_good);

                ok = got && done && rc == 1 && rd_ok &&
                     strcmp(f_b64.data, "NOT!!VALID") == 0 &&
                     strcmp(f_good.data, "Hello") == 0 &&
                     strstr(pr.out.data, "[screenshot damaged:") != NULL &&
                     strstr(pr.out.data, "unexpected line: NOT!!VALID") != NULL &&
                     strstr(pr.out.data, "[screenshot saved:") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "done=%d rc=%d rd=%d out='%s' err='%s'",
                             (int)done, rc, (int)rd_ok, pr.out.data, pr.err.data);
                }
                tbuf_free(&f_b64);
                tbuf_free(&f_good);
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        (void)unlink(dmg_path);
        (void)unlink(b64_path);
        check_result("fc_pty_damaged_b64_rollback", ok, msg);
    }

    /* 27. playwav:PATH chunked 120-char streaming + missing playwav file propagation */
    {
        char wav_in[256], play_arg[280];
        snprintf(wav_in, sizeof(wav_in), "%s/tone.pcm", tmpdir);
        snprintf(play_arg, sizeof(play_arg), "playwav:%s", wav_in);

        /* Write 600 deterministic bytes -> 800 base64 chars -> 7 lines (6*120 + 80). */
        uint8_t sample[600];
        for (size_t i = 0; i < sizeof(sample); ++i) {
            sample[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
        }
        FILE *fp = fopen(wav_in, "wb");
        bool wrote_in = (fp != NULL && fwrite(sample, 1, sizeof(sample), fp) == sizeof(sample) && fclose(fp) == 0);

        pty_pair_t pty;
        bool ok = wrote_in && pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds", "0.25",
                play_arg,
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "PLAY_END\n", 3.0);
                if (got) {
                    (void)pty_write_str(pty.master_fd, "playwav: ok\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);

                /* Verify header "playwav 600\n", max 120 chars per b64 line, and total 800 b64 chars. */
                bool proto_ok = false;
                if (got && strncmp(rx.data, "playwav 600\n", 12) == 0) {
                    const char *p = rx.data + 12;
                    size_t total_b64 = 0;
                    size_t line_count = 0;
                    bool lines_ok = true;
                    while (*p != '\0') {
                        const char *nl = strchr(p, '\n');
                        if (nl == NULL) {
                            lines_ok = false;
                            break;
                        }
                        size_t llen = (size_t)(nl - p);
                        if (llen == 8 && memcmp(p, "PLAY_END", 8) == 0) {
                            proto_ok = lines_ok && total_b64 == 800 && line_count == 7;
                            break;
                        }
                        if (llen == 0 || llen > 120) {
                            lines_ok = false;
                            break;
                        }
                        total_b64 += llen;
                        line_count++;
                        p = nl + 1;
                    }
                }

                ok = got && done && rc == 0 && proto_ok &&
                     strstr(pr.out.data, "playwav: ok\n") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d proto=%d out='%s' err='%s'",
                             (int)got, (int)done, rc, (int)proto_ok, pr.out.data, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        (void)unlink(wav_in);
        check_result("fc_pty_playwav_streaming", ok, msg);
    }

    /* 27b. Missing playwav file sets exit code 1 but continues sending subsequent commands */
    {
        char missing_arg[280];
        snprintf(missing_arg, sizeof(missing_arg), "playwav:%s/missing.wav", tmpdir);

        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds", "0.2",
                missing_arg, "state",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "state\n", 2.0);
                if (got) {
                    (void)pty_write_str(pty.master_fd, "face: neutral\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                ok = got && done && rc == 1 &&
                     strstr(pr.err.data, "Could not read") != NULL &&
                     strstr(pr.out.data, "face: neutral\n") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d out='%s' err='%s'",
                             (int)got, (int)done, rc, pr.out.data, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("fc_pty_playwav_missing_continues_with_rc1", ok, msg);
    }

    /* 28a. Board never announces "face ready" -> stderr message + exit code 1 */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--seconds", "0.2",
                "state",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                sleep_ms(950);
                (void)pty_write_str(pty.master_fd, "I (1) boot: silent firmware\n");
                sleep_ms(50);
                pty_close_master(&pty); /* Trigger EOF/POLLHUP cleanly. */
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                ok = done && rc == 1 &&
                     strstr(pr.err.data, "The board did not announce itself") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "done=%d rc=%d out='%s' err='%s'",
                             (int)done, rc, pr.out.data, pr.err.data);
                }
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("fc_pty_no_announce_error", ok, msg);
    }

    /* 28b. Incomplete SHOT_BEGIN transfer -> stderr message + exit code 1 */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds", "0.2",
                "shot",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "shot\n", 2.0);
                if (got) {
                    (void)pty_write_str(pty.master_fd, "SHOT_BEGIN 100\nSGVsbG8=\n");
                    sleep_ms(50);
                    pty_close_master(&pty); /* Disconnect mid-block. */
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                ok = got && done && rc == 1 &&
                     strstr(pr.err.data, "Incomplete shot transfer") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d out='%s' err='%s'",
                             (int)got, (int)done, rc, pr.out.data, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("fc_pty_incomplete_block_error", ok, msg);
    }

    /* 29. SIGTERM clean exit (128 + SIGTERM = 143, 0 leaks under ASan/LSan) */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds", "30",
                "state",
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "state\n", 2.0);
                if (got) {
                    (void)pty_write_str(pty.master_fd, "face: neutral\n");
                    sleep_ms(40);
                    (void)kill(pr.pid, SIGTERM);
                }
                bool done = proc_wait_timeout(&pr, 2.0);
                int rc = proc_exit_code(&pr);
                ok = got && done && rc == (128 + SIGTERM);
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d err='%s'",
                             (int)got, (int)done, rc, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("fc_pty_sigterm_clean_exit", ok, msg);
    }

    /* 30. Large dynamic command (> 2 KB JSON) and '--' option terminator */
    {
        char big_cmd[2200];
        memset(big_cmd, 'x', 2048);
        big_cmd[2048] = '\0';
        char json_cmd[2250];
        snprintf(json_cmd, sizeof(json_cmd), "{\"pad\":\"%s\"}", big_cmd);

        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = {
                (char *)g_fc_bin,
                "--port", pty.slave_path,
                "--no-reset",
                "--seconds", "0.2",
                "--",
                "-dash-cmd",
                json_cmd,
                NULL
            };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "\"}\n", 2.0);
                if (got) {
                    (void)pty_write_str(pty.master_fd, "large_ok\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                const char *pfx = "-dash-cmd\n{\"pad\":\"";
                ok = got && done && rc == 0 &&
                     strncmp(rx.data, pfx, strlen(pfx)) == 0 &&
                     rx.len == strlen("-dash-cmd\n") + strlen(json_cmd) + 1 &&
                     strstr(pr.out.data, "large_ok\n") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d rx_len=%zu out='%s' err='%s'",
                             (int)got, (int)done, rc, rx.len, pr.out.data, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        check_result("fc_pty_long_json_and_dashdash", ok, msg);
    }

    /* 31. F-06: serial-capture and face-cmd restore original termios on exit */
    {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            struct termios orig;
            int sfd = open(pty.slave_path, O_RDWR | O_NOCTTY);
            ok = (sfd >= 0 && tcgetattr(sfd, &orig) == 0);
            if (ok) {
                orig.c_lflag |= (tcflag_t)(ICANON | ECHO);
                orig.c_oflag |= (tcflag_t)OPOST;
                ok = (tcsetattr(sfd, TCSANOW, &orig) == 0 && tcgetattr(sfd, &orig) == 0);
            }
            if (sfd >= 0) close(sfd);

            if (ok) {
                char *av_sc[] = { (char *)g_sc_bin, "--port", pty.slave_path,
                                  "--no-reset", "--seconds", "0.1", NULL };
                proc_t pr;
                ok = proc_spawn(&pr, av_sc) && proc_wait_timeout(&pr, 3.0) &&
                     proc_exit_code(&pr) == 0;
                proc_cleanup(&pr);

                struct termios after_sc;
                int s2 = open(pty.slave_path, O_RDWR | O_NOCTTY);
                ok = ok && (s2 >= 0 && tcgetattr(s2, &after_sc) == 0 &&
                            ((after_sc.c_lflag & (ICANON | ECHO)) == (orig.c_lflag & (ICANON | ECHO))) &&
                            ((after_sc.c_oflag & OPOST) == (orig.c_oflag & OPOST)));
                if (s2 >= 0) close(s2);

                char *av_fc[] = { (char *)g_fc_bin, "--port", pty.slave_path,
                                  "--no-reset", "--seconds", "0.1", "state", NULL };
                ok = ok && proc_spawn(&pr, av_fc) && proc_wait_timeout(&pr, 3.0);
                proc_cleanup(&pr);

                struct termios after_fc;
                int s3 = open(pty.slave_path, O_RDWR | O_NOCTTY);
                ok = ok && (s3 >= 0 && tcgetattr(s3, &after_fc) == 0 &&
                            ((after_fc.c_lflag & (ICANON | ECHO)) == (orig.c_lflag & (ICANON | ECHO))) &&
                            ((after_fc.c_oflag & OPOST) == (orig.c_oflag & OPOST)));
                if (s3 >= 0) close(s3);
            }
            pty_close_master(&pty);
        }
        check_result("f06_termios_restored_on_exit", ok, msg);
    }

    /* 32. P2-01: face-cmd refuses symlink target and writes regular captures with mode 0600 */
    {
        char victim[256], sym_out[256], priv_out[256];
        snprintf(victim, sizeof(victim), "%s/victim.txt", tmpdir);
        snprintf(sym_out, sizeof(sym_out), "%s/sym-shot.jpg", tmpdir);
        snprintf(priv_out, sizeof(priv_out), "%s/priv-shot.jpg", tmpdir);
        FILE *vf = fopen(victim, "wb");
        if (vf) { fputs("DO_NOT_TOUCH", vf); fclose(vf); }
        (void)unlink(sym_out);
        (void)unlink(priv_out);
        bool ok = (symlink(victim, sym_out) == 0);

        if (ok) {
            pty_pair_t pty;
            ok = pty_open_pair(&pty);
            if (ok) {
                pty_set_raw(&pty);
                char *argv[] = { (char *)g_fc_bin, "--port", pty.slave_path,
                                 "--no-reset", "--seconds", "0.2",
                                 "--out", sym_out, "shot", NULL };
                proc_t pr;
                ok = proc_spawn(&pr, argv);
                if (ok) {
                    tbuf_t rx;
                    tbuf_init(&rx);
                    bool got = pty_read_until(pty.master_fd, &pr, &rx, "shot\n", 2.0);
                    if (got) {
                        (void)pty_write_str(pty.master_fd, "SHOT_BEGIN 3\nQUJD\nSHOT_END\n");
                    }
                    bool done = proc_wait_timeout(&pr, 3.0);
                    int rc = proc_exit_code(&pr);
                    /* Victim must remain untouched and face-cmd must exit non-zero */
                    char vbuf[32] = {0};
                    FILE *rv = fopen(victim, "rb");
                    size_t vn = rv ? fread(vbuf, 1, sizeof(vbuf) - 1, rv) : 0;
                    if (rv) fclose(rv);
                    ok = got && done && rc != 0 && vn == 12 && strcmp(vbuf, "DO_NOT_TOUCH") == 0;
                    if (!ok) {
                        snprintf(msg, sizeof(msg), "symlink test: got=%d done=%d rc=%d victim='%s'",
                                 (int)got, (int)done, rc, vbuf);
                    }
                    tbuf_free(&rx);
                    proc_cleanup(&pr);
                }
                pty_close_master(&pty);
            }
        }
        if (ok) {
            pty_pair_t pty;
            ok = pty_open_pair(&pty);
            if (ok) {
                pty_set_raw(&pty);
                char *argv[] = { (char *)g_fc_bin, "--port", pty.slave_path,
                                 "--no-reset", "--seconds", "0.2",
                                 "--out", priv_out, "shot", NULL };
                proc_t pr;
                ok = proc_spawn(&pr, argv);
                if (ok) {
                    tbuf_t rx;
                    tbuf_init(&rx);
                    bool got = pty_read_until(pty.master_fd, &pr, &rx, "shot\n", 2.0);
                    if (got) {
                        (void)pty_write_str(pty.master_fd, "SHOT_BEGIN 3\nQUJD\nSHOT_END\n");
                    }
                    bool done = proc_wait_timeout(&pr, 3.0);
                    int rc = proc_exit_code(&pr);
                    struct stat st;
                    ok = got && done && rc == 0 && stat(priv_out, &st) == 0 &&
                         ((st.st_mode & 0777) == 0600);
                    if (!ok) {
                        snprintf(msg, sizeof(msg), "0600 test: got=%d done=%d rc=%d mode=%o",
                                 (int)got, (int)done, rc, (unsigned)(st.st_mode & 0777));
                    }
                    tbuf_free(&rx);
                    proc_cleanup(&pr);
                }
                pty_close_master(&pty);
            }
        }
        (void)unlink(sym_out);
        (void)unlink(victim);
        (void)unlink(priv_out);
        check_result("p2_01_symlink_rejected_and_0600_mode", ok, msg);
    }

    /* 33. P2-18: Reject non-zero trailing base64 pad bits ("AB==" has low 4 bits = 1) */
    {
        char bad_out[256], bad_b64[264];
        snprintf(bad_out, sizeof(bad_out), "%s/padbits.jpg", tmpdir);
        snprintf(bad_b64, sizeof(bad_b64), "%s.b64", bad_out);
        (void)unlink(bad_out);
        (void)unlink(bad_b64);
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = { (char *)g_fc_bin, "--port", pty.slave_path,
                             "--no-reset", "--seconds", "0.2",
                             "--out", bad_out, "shot", NULL };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "shot\n", 2.0);
                if (got) {
                    (void)pty_write_str(pty.master_fd, "SHOT_BEGIN 1\nAB==\nSHOT_END\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                struct stat st;
                ok = got && done && rc != 0 && stat(bad_out, &st) != 0 &&
                     strstr(pr.out.data, "pad bits") != NULL;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d out='%s'",
                             (int)got, (int)done, rc, pr.out.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        (void)unlink(bad_out);
        (void)unlink(bad_b64);
        check_result("p2_18_reject_nonzero_b64_pad_bits", ok, msg);
    }

    /* 34. P2-17: Reject odd-byte MIC PCM buffer when writing 16-bit WAV */
    {
        char odd_mic[256];
        snprintf(odd_mic, sizeof(odd_mic), "%s/odd.wav", tmpdir);
        (void)unlink(odd_mic);
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            pty_set_raw(&pty);
            char *argv[] = { (char *)g_fc_bin, "--port", pty.slave_path,
                             "--no-reset", "--seconds", "0.2",
                             "--mic", odd_mic, "mic", NULL };
            proc_t pr;
            ok = proc_spawn(&pr, argv);
            if (ok) {
                tbuf_t rx;
                tbuf_init(&rx);
                bool got = pty_read_until(pty.master_fd, &pr, &rx, "mic\n", 2.0);
                if (got) {
                    /* "QUJD" decodes to 3 bytes (odd for 16-bit PCM) */
                    (void)pty_write_str(pty.master_fd, "MIC_BEGIN 3\nQUJD\nMIC_END\n");
                }
                bool done = proc_wait_timeout(&pr, 3.0);
                int rc = proc_exit_code(&pr);
                struct stat st;
                ok = got && done && rc != 0 && stat(odd_mic, &st) != 0;
                if (!ok) {
                    snprintf(msg, sizeof(msg), "got=%d done=%d rc=%d err='%s'",
                             (int)got, (int)done, rc, pr.err.data);
                }
                tbuf_free(&rx);
                proc_cleanup(&pr);
            }
            pty_close_master(&pty);
        }
        (void)unlink(odd_mic);
        check_result("p2_17_reject_odd_pcm_wav", ok, msg);
    }

    /* 35. R2-05 / R3-06: SIGPIPE on closed stdout pipe after entering raw mode exits 0 and restores termios (serial-capture & face-cmd) */
    for (int which = 0; which < 2; which++) {
        pty_pair_t pty;
        bool ok = pty_open_pair(&pty);
        if (ok) {
            struct termios before_tio;
            int s0 = open(pty.slave_path, O_RDWR | O_NOCTTY);
            ok = (s0 >= 0 && tcgetattr(s0, &before_tio) == 0);
            if (ok) {
                before_tio.c_lflag |= (tcflag_t)(ECHO | ICANON);
                ok = (tcsetattr(s0, TCSANOW, &before_tio) == 0);
            }
            if (s0 >= 0) close(s0);
            if (ok) {
                int ppipe[2];
                ok = (pipe(ppipe) == 0);
                if (ok) {
                    pid_t pid = fork();
                    if (pid == 0) {
                        close(ppipe[0]);
                        dup2(ppipe[1], STDOUT_FILENO);
                        close(ppipe[1]);
                        if (which == 0) {
                            char *argv[] = { (char *)g_sc_bin, "--port", pty.slave_path,
                                             "--no-reset", "--seconds", "5", NULL };
                            execv(g_sc_bin, argv);
                        } else {
                            char *argv[] = { (char *)g_fc_bin, "--port", pty.slave_path,
                                             "--no-reset", "--seconds", "0.3", "state", NULL };
                            execv(g_fc_bin, argv);
                        }
                        _exit(127);
                    } else if (pid > 0) {
                        close(ppipe[1]);
                        /* Wait until child actually enters raw mode (ECHO cleared) BEFORE closing pipe */
                        bool entered_raw = false;
                        for (int k = 0; k < 40; k++) {
                            struct termios cur;
                            int sc = open(pty.slave_path, O_RDWR | O_NOCTTY);
                            if (sc >= 0) {
                                if (tcgetattr(sc, &cur) == 0 && (cur.c_lflag & (ECHO | ICANON)) == 0) {
                                    entered_raw = true;
                                }
                                close(sc);
                            }
                            if (entered_raw) break;
                            sleep_ms(25);
                        }
                        /* Read first echoed output line so we know child is running, then close read end */
                        (void)pty_write_str(pty.master_fd, "first line ok\n");
                        char first_buf[64];
                        struct pollfd rp = { ppipe[0], POLLIN, 0 };
                        bool got_first = (poll(&rp, 1, 1000) > 0 && read(ppipe[0], first_buf, sizeof(first_buf)) > 0);
                        close(ppipe[0]); /* Now break pipe -> next write triggers EPIPE/SIGPIPE */
                        (void)pty_write_str(pty.master_fd, "second line hits broken pipe\n");
                        int status = 0;
                        bool reaped = false;
                        for (int k = 0; k < 40; k++) {
                            pid_t w = waitpid(pid, &status, WNOHANG);
                            if (w == pid) { reaped = true; break; }
                            sleep_ms(50);
                        }
                        if (!reaped) {
                            (void)kill(pid, SIGKILL);
                            (void)waitpid(pid, &status, 0);
                        }
                        struct termios after_tio;
                        memset(&after_tio, 0, sizeof(after_tio));
                        int s1 = open(pty.slave_path, O_RDWR | O_NOCTTY);
                        bool got_after = (s1 >= 0 && tcgetattr(s1, &after_tio) == 0);
                        if (s1 >= 0) close(s1);
                        ok = entered_raw && got_first && reaped &&
                             WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
                             got_after &&
                             (after_tio.c_lflag & ECHO) != 0 &&
                             (after_tio.c_lflag & ICANON) != 0;
                        if (!ok) {
                            snprintf(msg, sizeof(msg),
                                     "raw=%d first=%d reaped=%d exited=%d code=%d lflag=0x%lx",
                                     (int)entered_raw, (int)got_first, (int)reaped,
                                     (int)WIFEXITED(status),
                                     WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                                     (unsigned long)after_tio.c_lflag);
                        }
                    } else {
                        close(ppipe[0]);
                        close(ppipe[1]);
                        ok = false;
                    }
                }
            }
            pty_close_master(&pty);
        }
        check_result(which == 0 ? "r2_05_sc_sigpipe_restores_termios"
                                : "r2_05_fc_sigpipe_restores_termios",
                     ok, msg);
    }

    (void)rmdir(tmpdir);
}

int main(int argc, char **argv) {
    if (argc >= 2 && argv[1] != NULL && argv[1][0] != '\0') {
        g_sc_bin = argv[1];
    }
    if (argc >= 3 && argv[2] != NULL && argv[2][0] != '\0') {
        g_fc_bin = argv[2];
    }

    printf("Testing serial-capture (%s) and face-cmd (%s)\n", g_sc_bin, g_fc_bin);
    test_serial_capture_cli();
    test_serial_capture_pty();
    test_face_cmd_cli();
    test_face_cmd_pty();

    printf("\nSummary: %d passed, %d failed\n", g_passed, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
