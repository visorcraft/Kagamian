/*
 * face_bench.c — Pure-C11 hardware benchmark & regression suite for the
 * Kagamian board (100% feature, JSON-schema, and safety parity with
 * tools/face_bench.py, including all 10 Round-2 Codex hardenings).
 *
 * Safety guarantees:
 *   - Always keeps the board SILENT during audio/voice/speak benchmarks by
 *     setting volume=0 and sound=false via POST /api/settings, verifying via
 *     GET /api/settings readback, and sending zero-amplitude PCM.
 *   - Captures original board settings strictly (failing loudly on any HTTP
 *     error or missing required field) and restores + readback-verifies them
 *     even on errors or SIGINT/SIGTERM (unless --no-restore is passed).
 *   - Never writes Wi-Fi SSID/saved_ssid, passwords, tokens, resolved_ip, or
 *     RFC-1918 LAN IPv4 addresses in host to saved JSON/Markdown artifacts.
 *   - Uses kag_write_file_atomic() for all output files; zero system()/popen().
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

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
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

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define BENCH_SCHEMA_VERSION        1
#define BENCH_DEFAULT_STREAM_PORT   81u
#define BENCH_DEFAULT_VOICE_PORT    82u
#define BENCH_DEFAULT_DISPLAY_PORT  83u

#define BENCH_SUITE_NET      (1u << 0)
#define BENCH_SUITE_RENDER   (1u << 1)
#define BENCH_SUITE_CAMERA   (1u << 2)
#define BENCH_SUITE_VOICE    (1u << 3)
#define BENCH_SUITE_AGENT    (1u << 4)
#define BENCH_SUITE_MEDIA    (1u << 5)
#define BENCH_SUITE_DISPLAY  (1u << 6)
#define BENCH_SUITE_ALL      (BENCH_SUITE_NET | BENCH_SUITE_RENDER | \
                              BENCH_SUITE_CAMERA | BENCH_SUITE_VOICE | \
                              BENCH_SUITE_AGENT | BENCH_SUITE_MEDIA | \
                              BENCH_SUITE_DISPLAY)

typedef struct {
    const char  *name;
    unsigned int bit;
} bench_suite_def_t;

static const bench_suite_def_t BENCH_SUITE_DEFS[] = {
    { "net",     BENCH_SUITE_NET     },
    { "render",  BENCH_SUITE_RENDER  },
    { "camera",  BENCH_SUITE_CAMERA  },
    { "voice",   BENCH_SUITE_VOICE   },
    { "agent",   BENCH_SUITE_AGENT   },
    { "media",   BENCH_SUITE_MEDIA   },
    { "display", BENCH_SUITE_DISPLAY },
};
#define BENCH_NUM_SUITES (sizeof(BENCH_SUITE_DEFS) / sizeof(BENCH_SUITE_DEFS[0]))

typedef struct {
    double fps_drop_fail_pct;
    double fps_drop_warn_pct;
    double fps_drop_vsync_fail_pct;
    double fps_drop_min_abs;
    double wifi_stream_fps_drop_fail_pct;
    double latency_reg_fail_pct;
    double latency_reg_warn_pct;
    double latency_reg_min_ms;
    double wifi_rpc_fail_floor_ms;
    double wifi_bulk_fail_floor_ms;
    double draw_us_reg_fail_pct;
    double draw_us_reg_warn_pct;
    double draw_us_min_abs;
    int    psram_leak_fail_kb;
    int    psram_leak_warn_kb;
    int    internal_leak_warn_kb;
    int    internal_leak_fail_kb;
} bench_thresholds_t;

static const bench_thresholds_t BENCH_DEFAULT_THRESHOLDS = {
    .fps_drop_fail_pct             = 15.0,
    .fps_drop_warn_pct             = 10.0,
    .fps_drop_vsync_fail_pct       = 28.0,
    .fps_drop_min_abs              = 1.0,
    .wifi_stream_fps_drop_fail_pct = 45.0,
    .latency_reg_fail_pct          = 35.0,
    .latency_reg_warn_pct          = 20.0,
    .latency_reg_min_ms            = 15.0,
    .wifi_rpc_fail_floor_ms        = 250.0,
    .wifi_bulk_fail_floor_ms       = 1500.0,
    .draw_us_reg_fail_pct          = 35.0,
    .draw_us_reg_warn_pct          = 20.0,
    .draw_us_min_abs               = 2000.0,
    .psram_leak_fail_kb            = 32,
    .psram_leak_warn_kb            = 16,
    .internal_leak_warn_kb         = 48,
    .internal_leak_fail_kb         = 96,
};

static volatile sig_atomic_t g_bench_stop = 0;

static void bench_on_signal(int signum) {
    (void)signum;
    g_bench_stop = 1;
}

/* ============================================================================
 * Utilities: clock, sleep, string builder, stats, scrub_secrets, git rev, fs
 * ============================================================================ */

static double bench_now_s(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void bench_sleep_ms(int ms) {
    if (ms <= 0) return;
    double target = bench_now_s() + (double)ms * 1e-3;
    while (!g_bench_stop) {
        double rem = target - bench_now_s();
        if (rem <= 0.0) break;
        double slice = rem > 0.05 ? 0.05 : rem;
        struct timespec req;
        req.tv_sec = (time_t)slice;
        req.tv_nsec = (long)((slice - (double)req.tv_sec) * 1e9);
        if (req.tv_nsec < 0) req.tv_nsec = 0;
        if (req.tv_nsec >= 1000000000L) {
            req.tv_sec++;
            req.tv_nsec -= 1000000000L;
        }
        (void)nanosleep(&req, NULL);
    }
}

static void bench_sleep_uninterruptible_ms(int ms) {
    if (ms <= 0) return;
    double target = bench_now_s() + (double)ms * 1e-3;
    while (true) {
        double rem = target - bench_now_s();
        if (rem <= 0.0) break;
        struct timespec req;
        req.tv_sec = (time_t)rem;
        req.tv_nsec = (long)((rem - (double)req.tv_sec) * 1e9);
        if (req.tv_nsec < 0) req.tv_nsec = 0;
        if (req.tv_nsec >= 1000000000L) {
            req.tv_sec++;
            req.tv_nsec -= 1000000000L;
        }
        (void)nanosleep(&req, NULL);
    }
}

static double bench_round_dec(double v, int decimals) {
    double scale = 1.0;
    for (int i = 0; i < decimals; i++) scale *= 10.0;
    double r = round(v * scale) / scale;
    if (r == 0.0) r = 0.0;
    return r;
}

static void bench_set_err(char *errbuf, size_t cap, const char *fmt, ...) {
    if (!errbuf || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(errbuf, cap, fmt, ap);
    va_end(ap);
}

static bool bench_str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool bench_str_starts_ci(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        s++;
        prefix++;
    }
    return true;
}

/* Dynamic string builder */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    bool   oom;
} bench_sb_t;

static void bench_sb_init(bench_sb_t *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->oom = false;
}

static void bench_sb_free(bench_sb_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->oom = false;
}

static bool bench_sb_reserve(bench_sb_t *sb, size_t extra) {
    if (sb->oom) return false;
    if (extra > SIZE_MAX - sb->len - 1) {
        sb->oom = true;
        return false;
    }
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return true;
    size_t ncap = sb->cap ? sb->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *p = (char *)realloc(sb->data, ncap);
    if (!p) {
        sb->oom = true;
        return false;
    }
    sb->data = p;
    sb->cap = ncap;
    return true;
}

static void bench_sb_puts(bench_sb_t *sb, const char *s) {
    if (!s) return;
    size_t n = strlen(s);
    if (!bench_sb_reserve(sb, n)) return;
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void bench_sb_putc(bench_sb_t *sb, char c) {
    if (!bench_sb_reserve(sb, 1)) return;
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void bench_sb_printf(bench_sb_t *sb, const char *fmt, ...) {
    if (sb->oom) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        sb->oom = true;
        return;
    }
    if (!bench_sb_reserve(sb, (size_t)need)) {
        va_end(ap2);
        return;
    }
    vsnprintf(sb->data + sb->len, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)need;
}

static char *bench_sb_detach(bench_sb_t *sb) {
    if (sb->oom) {
        bench_sb_free(sb);
        return NULL;
    }
    if (!sb->data) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    char *res = sb->data;
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    return res;
}

/* Latency statistics */
static int cmp_double_asc(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

static double bench_percentile(const double *vals, size_t n, double pct) {
    if (!vals || n == 0) return 0.0;
    if (n == 1) return vals[0];
    double *sorted = (double *)malloc(n * sizeof(double));
    if (!sorted) return vals[0];
    memcpy(sorted, vals, n * sizeof(double));
    qsort(sorted, n, sizeof(double), cmp_double_asc);
    double k = (double)(n - 1) * (pct / 100.0);
    size_t f = (size_t)floor(k);
    size_t c = (size_t)ceil(k);
    if (f >= n) f = n - 1;
    if (c >= n) c = n - 1;
    double out = (f == c) ? sorted[f] : (sorted[f] + (sorted[c] - sorted[f]) * (k - (double)f));
    free(sorted);
    return out;
}

static kag_json_t *bench_summarize_samples_ms(const double *samples, size_t n) {
    kag_json_t *obj = kag_json_object();
    if (!obj) return NULL;
    if (!samples || n == 0) {
        kag_json_obj_set_int(obj, "count", 0);
        kag_json_obj_set_num(obj, "min_ms", 0.0);
        kag_json_obj_set_num(obj, "p50_ms", 0.0);
        kag_json_obj_set_num(obj, "p95_ms", 0.0);
        kag_json_obj_set_num(obj, "p99_ms", 0.0);
        kag_json_obj_set_num(obj, "mean_ms", 0.0);
        kag_json_obj_set_num(obj, "max_ms", 0.0);
        return obj;
    }
    double min_v = samples[0];
    double max_v = samples[0];
    double sum_v = 0.0;
    for (size_t i = 0; i < n; i++) {
        if (samples[i] < min_v) min_v = samples[i];
        if (samples[i] > max_v) max_v = samples[i];
        sum_v += samples[i];
    }
    kag_json_obj_set_int(obj, "count", (int64_t)n);
    kag_json_obj_set_num(obj, "min_ms", bench_round_dec(min_v, 2));
    kag_json_obj_set_num(obj, "p50_ms", bench_round_dec(bench_percentile(samples, n, 50.0), 2));
    kag_json_obj_set_num(obj, "p95_ms", bench_round_dec(bench_percentile(samples, n, 95.0), 2));
    kag_json_obj_set_num(obj, "p99_ms", bench_round_dec(bench_percentile(samples, n, 99.0), 2));
    kag_json_obj_set_num(obj, "mean_ms", bench_round_dec(sum_v / (double)n, 2));
    kag_json_obj_set_num(obj, "max_ms", bench_round_dec(max_v, 2));
    return obj;
}

/* Secret scrubbing (exact parity + saved_ssid + RFC-1918 host redaction) */
static const char *const BENCH_SENSITIVE_KEYS[] = {
    "ssid",
    "saved_ssid",
    "password",
    "pass",
    "psk",
    "token",
    "auth_token",
    "access_token",
    "api_key",
    "secret",
    "authorization",
};

static bool bench_is_sensitive_key(const char *key) {
    if (!key) return false;
    for (size_t i = 0; i < sizeof(BENCH_SENSITIVE_KEYS) / sizeof(BENCH_SENSITIVE_KEYS[0]); i++) {
        if (bench_str_eq_ci(key, BENCH_SENSITIVE_KEYS[i])) return true;
    }
    return false;
}

static bool bench_is_rfc1918_ipv4(const char *raw) {
    if (!raw) return false;
    while (*raw && isspace((unsigned char)*raw)) raw++;
    const char *end = raw + strlen(raw);
    while (end > raw && isspace((unsigned char)end[-1])) end--;
    if (end <= raw) return false;

    int octets[4] = { 0, 0, 0, 0 };
    const char *p = raw;
    for (int part = 0; part < 4; part++) {
        if (part > 0) {
            if (p >= end || *p != '.') return false;
            p++;
        }
        int digits = 0;
        int val = 0;
        while (p < end && isdigit((unsigned char)*p)) {
            if (digits >= 3) return false;
            val = val * 10 + (*p - '0');
            digits++;
            p++;
        }
        if (digits == 0 || val > 255) return false;
        octets[part] = val;
    }
    if (p != end) return false;

    if (octets[0] == 10) return true;
    if (octets[0] == 192 && octets[1] == 168) return true;
    if (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) return true;
    return false;
}

static kag_json_t *bench_scrub_secrets(const kag_json_t *obj) {
    if (!obj) return kag_json_null();
    if (kag_json_is_object(obj)) {
        kag_json_t *out = kag_json_object();
        if (!out) return NULL;
        size_t n = kag_json_len(obj);
        for (size_t i = 0; i < n; i++) {
            const char *k = kag_json_obj_key(obj, i);
            const kag_json_t *v = kag_json_obj_val(obj, i);
            if (!k || bench_is_sensitive_key(k)) continue;
            if (bench_str_eq_ci(k, "resolved_ip") && kag_json_is_string(v)) {
                const char *s = kag_json_as_str(v, "");
                if (s[0] != '\0') {
                    kag_json_obj_set_str(out, k, "redacted");
                } else {
                    kag_json_obj_set_str(out, k, "");
                }
            } else if (bench_str_eq_ci(k, "host") && kag_json_is_string(v) &&
                       bench_is_rfc1918_ipv4(kag_json_as_str(v, ""))) {
                kag_json_obj_set_str(out, k, "redacted");
            } else {
                kag_json_t *child = bench_scrub_secrets(v);
                if (!child) {
                    kag_json_free(out);
                    return NULL;
                }
                kag_json_obj_set(out, k, child);
            }
        }
        return out;
    }
    if (kag_json_is_array(obj)) {
        kag_json_t *out = kag_json_array();
        if (!out) return NULL;
        size_t n = kag_json_len(obj);
        for (size_t i = 0; i < n; i++) {
            kag_json_t *child = bench_scrub_secrets(kag_json_arr_get(obj, i));
            if (!child) {
                kag_json_free(out);
                return NULL;
            }
            kag_json_arr_push(out, child);
        }
        return out;
    }
    return kag_json_clone(obj);
}

static void bench_utc_timestamp(char *out, size_t cap) {
    time_t now = time(NULL);
    struct tm gmt;
    if (gmtime_r(&now, &gmt) != NULL) {
        strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &gmt);
    } else {
        snprintf(out, cap, "1970-01-01T00:00:00Z");
    }
}

/* Safe subprocess runner (fork/execvp, zero system()/popen()) for git rev-parse/diff. */
static int bench_run_cmd_capture(const char *const argv[], char *out, size_t out_cap,
                                 int timeout_ms, int *exit_code_out) {
    if (out && out_cap > 0) out[0] = '\0';
    if (exit_code_out) *exit_code_out = -1;

    int pfd[2] = { -1, -1 };
    if (out && out_cap > 0) {
        if (pipe(pfd) != 0) return -1;
        (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (pfd[0] >= 0) close(pfd[0]);
        if (pfd[1] >= 0) close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (pfd[1] < 0) (void)dup2(devnull, STDOUT_FILENO);
            if (devnull > 2) close(devnull);
        }
        if (pfd[1] >= 0) {
            (void)dup2(pfd[1], STDOUT_FILENO);
            close(pfd[0]);
            close(pfd[1]);
        }
        execvp(argv[0], (char *const *)(uintptr_t)argv);
        _exit(127);
    }

    if (pfd[1] >= 0) close(pfd[1]);

    size_t pos = 0;
    double deadline = bench_now_s() + (double)(timeout_ms > 0 ? timeout_ms : 3000) * 1e-3;
    if (pfd[0] >= 0) {
        int fl = fcntl(pfd[0], F_GETFL, 0);
        if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
        while (true) {
            double rem = deadline - bench_now_s();
            if (rem <= 0.0) break;
            struct pollfd pf;
            pf.fd = pfd[0];
            pf.events = POLLIN;
            int pr = poll(&pf, 1, (int)(rem * 1000.0) + 1);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) break;
            char tmp[256];
            ssize_t r = read(pfd[0], tmp, sizeof(tmp));
            if (r > 0) {
                size_t avail = (out_cap - 1 > pos) ? (out_cap - 1 - pos) : 0;
                size_t take = (size_t)r < avail ? (size_t)r : avail;
                if (take > 0) {
                    memcpy(out + pos, tmp, take);
                    pos += take;
                    out[pos] = '\0';
                }
            } else if (r == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                break;
            }
        }
        close(pfd[0]);
    }

    int wstatus = 0;
    bool reaped = false;
    while (bench_now_s() < deadline) {
        pid_t w = waitpid(pid, &wstatus, WNOHANG);
        if (w == pid) {
            reaped = true;
            break;
        }
        if (w < 0 && errno != EINTR) break;
        bench_sleep_uninterruptible_ms(10);
    }
    if (!reaped) {
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    if (WIFEXITED(wstatus)) {
        if (exit_code_out) *exit_code_out = WEXITSTATUS(wstatus);
        return 0;
    }
    return -1;
}

static void bench_get_git_rev(char *out, size_t cap) {
    char rev[64] = { 0 };
    int ec = -1;
    const char *const argv_rev[] = { "git", "rev-parse", "--short", "HEAD", NULL };
    if (bench_run_cmd_capture(argv_rev, rev, sizeof(rev), 3000, &ec) != 0 || ec != 0) {
        snprintf(out, cap, "unknown");
        return;
    }
    size_t len = strlen(rev);
    while (len > 0 && isspace((unsigned char)rev[len - 1])) rev[--len] = '\0';
    if (len == 0) {
        snprintf(out, cap, "unknown");
        return;
    }
    int diff_ec = 0;
    const char *const argv_diff[] = { "git", "diff", "--quiet", NULL };
    bool dirty = (bench_run_cmd_capture(argv_diff, NULL, 0, 3000, &diff_ec) == 0 && diff_ec != 0);
    snprintf(out, cap, "%.50s%s", rev, dirty ? "-dirty" : "");
}

/* Create missing parent directories safely (no shell) before atomic kag_fs write. */
static int bench_mkdir_parents(const char *file_path, char *errbuf, size_t err_cap) {
    const char *slash = strrchr(file_path, '/');
    if (!slash || slash == file_path) return 0;
    size_t dlen = (size_t)(slash - file_path);
    if (dlen >= PATH_MAX) {
        bench_set_err(errbuf, err_cap, "output path too long");
        return -1;
    }
    char dir[PATH_MAX];
    memcpy(dir, file_path, dlen);
    dir[dlen] = '\0';

    for (size_t i = 1; i <= dlen; i++) {
        if (dir[i] == '/' || dir[i] == '\0') {
            char saved = dir[i];
            dir[i] = '\0';
            struct stat st;
            if (lstat(dir, &st) != 0) {
                if (errno == ENOENT) {
                    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
                        bench_set_err(errbuf, err_cap, "mkdir '%s' failed: %s",
                                      dir, strerror(errno));
                        return -1;
                    }
                } else {
                    bench_set_err(errbuf, err_cap, "lstat '%s' failed: %s",
                                  dir, strerror(errno));
                    return -1;
                }
            }
            dir[i] = saved;
        }
    }
    return 0;
}

static int bench_save_atomic(const char *path, const uint8_t *data, size_t len,
                             char *errbuf, size_t err_cap) {
    if (bench_mkdir_parents(path, errbuf, err_cap) != 0) return -1;
    return kag_write_file_atomic(path, data, len, true, errbuf, err_cap);
}

/* ============================================================================
 * Transport Layer (HTTP one-shot, HTTP keep-alive, TCP JSON-RPC, WS, Presets)
 * ============================================================================ */

typedef struct {
    char         host[256];
    char         ip[256];
    uint16_t     tcp_port;
    uint16_t     http_port;
    uint16_t     stream_port;
    uint16_t     voice_port;
    uint16_t     display_port;
    char         token[256];
    int          timeout_ms;
    kag_client_t client;
} bench_tx_t;

typedef struct {
    int64_t free_psram_kb;
    int64_t free_internal_kb;
} bench_mem_t;

typedef struct {
    bool prompt;
    bool widget;
    bool display;
    bool pip;
} bench_caps_t;

typedef struct {
    int  brightness;
    int  volume;
    bool sound;
    int  timeout_s;
    bool sleeping;
    bool hud_open;
    char pack[128];
    char mood[64];
    char profile[64];
    bool vision_enabled;
    bool vision_eye_contact;
    bool mirror;
} bench_board_state_t;

static void bench_tx_init(bench_tx_t *tx, const char *host,
                          uint16_t tcp_port, uint16_t http_port,
                          uint16_t stream_port, uint16_t voice_port,
                          uint16_t display_port, const char *token,
                          int timeout_ms) {
    memset(tx, 0, sizeof(*tx));
    snprintf(tx->host, sizeof(tx->host), "%s", (host && host[0]) ? host : KAG_DEFAULT_HOST);
    (void)kag_resolve_host(tx->host, tx->ip, sizeof(tx->ip));
    tx->tcp_port = tcp_port ? tcp_port : KAG_DEFAULT_TCP_PORT;
    tx->http_port = http_port ? http_port : KAG_DEFAULT_HTTP_PORT;
    tx->stream_port = stream_port ? stream_port : BENCH_DEFAULT_STREAM_PORT;
    tx->voice_port = voice_port ? voice_port : BENCH_DEFAULT_VOICE_PORT;
    tx->display_port = display_port ? display_port : BENCH_DEFAULT_DISPLAY_PORT;
    if (token) {
        while (*token && isspace((unsigned char)*token)) token++;
        size_t tlen = strlen(token);
        while (tlen > 0 && isspace((unsigned char)token[tlen - 1])) tlen--;
        if (tlen >= sizeof(tx->token)) tlen = sizeof(tx->token) - 1;
        memcpy(tx->token, token, tlen);
        tx->token[tlen] = '\0';
    }
    tx->timeout_ms = timeout_ms > 0 ? timeout_ms : 15000;
    kag_client_init(&tx->client, tx->ip, tx->tcp_port, tx->http_port,
                    tx->token, tx->timeout_ms);
}

static int bench_tx_http_request(const bench_tx_t *tx, const char *method,
                                 const char *path, const uint8_t *body, size_t body_len,
                                 const char *content_type, int timeout_ms,
                                 kag_http_resp_t *resp) {
    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = method;
    req.host = tx->ip;
    req.port = tx->http_port;
    req.path = path;
    req.token = tx->token[0] ? tx->token : NULL;
    req.content_type = content_type;
    req.body = body;
    req.body_len = body_len;
    req.timeout_ms = timeout_ms > 0 ? timeout_ms : tx->timeout_ms;
    return kag_http_request(&req, resp);
}

static int bench_tx_http_raw_json(const bench_tx_t *tx, const char *method,
                                  const char *path, const uint8_t *body, size_t body_len,
                                  const char *content_type, int timeout_ms,
                                  int *status_out, kag_json_t **json_out,
                                  char *errbuf, size_t err_cap) {
    if (status_out) *status_out = 0;
    if (json_out) *json_out = NULL;
    kag_http_resp_t resp;
    if (bench_tx_http_request(tx, method, path, body, body_len, content_type, timeout_ms, &resp) != 0) {
        bench_set_err(errbuf, err_cap, "%s %s transport error: %s", method, path,
                      resp.err[0] ? resp.err : "request failed");
        kag_http_resp_free(&resp);
        return -1;
    }
    if (status_out) *status_out = resp.status;
    kag_json_t *parsed = kag_json_parse((const char *)(resp.body ? resp.body : (const uint8_t *)""),
                                        resp.body_len, NULL);
    if (!parsed) {
        parsed = kag_json_object();
        if (parsed) {
            kag_json_obj_set_bool(parsed, "ok", false);
            char snippet[201];
            size_t slen = resp.body_len < 200 ? resp.body_len : 200;
            if (slen > 0 && resp.body) memcpy(snippet, resp.body, slen);
            snippet[slen] = '\0';
            kag_json_obj_set_str(parsed, "raw", snippet);
        }
    }
    kag_http_resp_free(&resp);
    if (json_out) *json_out = parsed;
    else kag_json_free(parsed);
    return 0;
}

static int bench_tx_http_json(const bench_tx_t *tx, const char *method,
                              const char *path, const kag_json_t *body_obj,
                              int timeout_ms, int *status_out, kag_json_t **json_out,
                              char *errbuf, size_t err_cap) {
    char *body_str = NULL;
    size_t body_len = 0;
    const char *ctype = NULL;
    if (body_obj) {
        body_str = kag_json_stringify(body_obj);
        if (!body_str) {
            bench_set_err(errbuf, err_cap, "out of memory serializing request JSON");
            return -1;
        }
        body_len = strlen(body_str);
        ctype = "application/json";
    }
    int rc = bench_tx_http_raw_json(tx, method, path, (const uint8_t *)body_str, body_len,
                                    ctype, timeout_ms, status_out, json_out, errbuf, err_cap);
    free(body_str);
    return rc;
}

static kag_json_t *bench_tx_require_json_ok(const bench_tx_t *tx, const char *method,
                                            const char *path, const kag_json_t *body_obj,
                                            const char *label, int timeout_ms,
                                            char *errbuf, size_t err_cap) {
    int st = 0;
    kag_json_t *data = NULL;
    const char *tag = (label && label[0]) ? label : path;
    if (bench_tx_http_json(tx, method, path, body_obj, timeout_ms, &st, &data, errbuf, err_cap) != 0) {
        return NULL;
    }
    if (st != 200 || !kag_json_is_object(data) || !kag_json_get_bool(data, "ok", false)) {
        char *dumped = kag_json_stringify(data);
        bench_set_err(errbuf, err_cap, "%s failed (status=%d): %s", tag, st,
                      dumped ? dumped : "{}");
        free(dumped);
        kag_json_free(data);
        return NULL;
    }
    return data;
}

static kag_json_t *bench_tx_get_info(const bench_tx_t *tx, char *errbuf, size_t err_cap) {
    return bench_tx_require_json_ok(tx, "GET", "/api/info", NULL, "GET /api/info", 0, errbuf, err_cap);
}

static int bench_tx_get_mem(const bench_tx_t *tx, bench_mem_t *mem, char *errbuf, size_t err_cap) {
    kag_json_t *info = bench_tx_get_info(tx, errbuf, err_cap);
    if (!info) return -1;
    mem->free_psram_kb = kag_json_get_int(info, "free_psram_kb", 0);
    mem->free_internal_kb = kag_json_get_int(info, "free_internal_kb", 0);
    kag_json_free(info);
    return 0;
}

static int bench_tx_clear_media(const bench_tx_t *tx, int *status_out, kag_json_t **json_out,
                                char *errbuf, size_t err_cap) {
    return bench_tx_http_raw_json(tx, "POST", "/api/media/clear", (const uint8_t *)"", 0,
                                  NULL, 0, status_out, json_out, errbuf, err_cap);
}

static int bench_tx_http_keepalive_json(const bench_tx_t *tx, kag_http_conn_t *conn,
                                        const char *method, const char *path,
                                        const kag_json_t *body_obj,
                                        int *status_out, kag_json_t **json_out,
                                        char *errbuf, size_t err_cap) {
    if (status_out) *status_out = 0;
    if (json_out) *json_out = NULL;

    char *body_str = NULL;
    size_t body_len = 0;
    const char *ctype = NULL;
    if (body_obj) {
        body_str = kag_json_stringify(body_obj);
        if (!body_str) {
            bench_set_err(errbuf, err_cap, "out of memory");
            return -1;
        }
        body_len = strlen(body_str);
        ctype = "application/json";
    }

    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = method;
    req.host = tx->ip;
    req.port = tx->http_port;
    req.path = path;
    req.token = tx->token[0] ? tx->token : NULL;
    req.content_type = ctype;
    req.body = (const uint8_t *)body_str;
    req.body_len = body_len;
    req.timeout_ms = tx->timeout_ms;

    kag_http_resp_t resp;
    int rc = kag_http_conn_request(conn, &req, &resp);
    if (rc != 0) {
        kag_http_resp_free(&resp);
        rc = kag_http_conn_request(conn, &req, &resp);
    }
    free(body_str);
    if (rc != 0) {
        bench_set_err(errbuf, err_cap, "HTTP keep-alive %s %s failed: %s",
                      method, path, resp.err[0] ? resp.err : "io error");
        kag_http_resp_free(&resp);
        return -1;
    }

    if (status_out) *status_out = resp.status;
    kag_json_t *parsed = kag_json_parse((const char *)(resp.body ? resp.body : (const uint8_t *)""),
                                        resp.body_len, NULL);
    if (!parsed) {
        parsed = kag_json_object();
        if (parsed) kag_json_obj_set_bool(parsed, "ok", false);
    }
    kag_http_resp_free(&resp);
    if (json_out) *json_out = parsed;
    else kag_json_free(parsed);
    return 0;
}

static int bench_tx_tcp_rpc(const bench_tx_t *tx, int fd, kag_buf_t *rxbuf,
                            const kag_json_t *payload, kag_json_t **reply_out,
                            char *errbuf, size_t err_cap) {
    if (reply_out) *reply_out = NULL;
    kag_json_t *msg = kag_json_clone(payload);
    if (!msg) {
        bench_set_err(errbuf, err_cap, "out of memory");
        return -1;
    }
    if (tx->token[0] && !kag_json_has(msg, "token")) {
        kag_json_obj_set_str(msg, "token", tx->token);
    }
    bool has_id = kag_json_has(msg, "id");
    int64_t req_id = kag_json_get_int(msg, "id", 0);

    char *s = kag_json_stringify(msg);
    kag_json_free(msg);
    if (!s) {
        bench_set_err(errbuf, err_cap, "out of memory");
        return -1;
    }
    size_t slen = strlen(s);
    char *line = (char *)malloc(slen + 2);
    if (!line) {
        free(s);
        bench_set_err(errbuf, err_cap, "out of memory");
        return -1;
    }
    memcpy(line, s, slen);
    line[slen] = '\n';
    line[slen + 1] = '\0';
    free(s);

    int sr = kag_tcp_send_all(fd, line, slen + 1);
    free(line);
    if (sr != KAG_NET_OK) {
        bench_set_err(errbuf, err_cap, "TCP send failed");
        return -1;
    }

    int64_t deadline = kag_monotonic_ms() + tx->timeout_ms;
    while (!g_bench_stop) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) {
            bench_set_err(errbuf, err_cap, "TCP RPC timed out");
            return -1;
        }
        char *rline = NULL;
        size_t rlen = 0;
        int rr = kag_tcp_recv_line(fd, rxbuf, &rline, &rlen, (int)(rem > INT_MAX ? INT_MAX : rem));
        if (rr != KAG_NET_OK) {
            bench_set_err(errbuf, err_cap, rr == KAG_NET_CLOSED ?
                          "TCP connection closed before reply" : "TCP recv failed");
            return -1;
        }
        if (rlen == 0) {
            free(rline);
            continue;
        }
        kag_json_t *obj = kag_json_parse(rline, rlen, NULL);
        free(rline);
        if (!obj) {
            bench_set_err(errbuf, err_cap, "invalid JSON from TCP peer");
            return -1;
        }
        if (kag_json_has(obj, "event") &&
            (!has_id || !kag_json_has(obj, "id") || kag_json_get_int(obj, "id", -1) != req_id)) {
            kag_json_free(obj);
            continue;
        }
        if (reply_out) *reply_out = obj;
        else kag_json_free(obj);
        return 0;
    }
    bench_set_err(errbuf, err_cap, "interrupted");
    return -1;
}

static void bench_warm_wifi(const bench_tx_t *tx) {
    int fd = kag_tcp_connect(tx->ip, tx->tcp_port, tx->timeout_ms);
    if (fd < 0) return;
    kag_buf_t rxbuf;
    kag_buf_init(&rxbuf);
    for (int id = 9901; id <= 9902; id++) {
        kag_json_t *req = kag_json_object();
        if (!req) break;
        kag_json_obj_set_str(req, "cmd", "ping");
        kag_json_obj_set_int(req, "id", id);
        kag_json_t *rep = NULL;
        (void)bench_tx_tcp_rpc(tx, fd, &rxbuf, req, &rep, NULL, 0);
        kag_json_free(rep);
        kag_json_free(req);
    }
    kag_buf_free(&rxbuf);
    close(fd);
}

static bool bench_is_dir(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool bench_find_presets_dir(char *out, size_t cap) {
    const char *env_dir = getenv("KAG_PRESETS_DIR");
    if (env_dir && bench_is_dir(env_dir)) {
        snprintf(out, cap, "%s", env_dir);
        return true;
    }
    if (bench_is_dir("presets")) {
        snprintf(out, cap, "presets");
        return true;
    }
    if (bench_is_dir("../presets")) {
        snprintf(out, cap, "../presets");
        return true;
    }
    char exe[PATH_MAX];
    ssize_t elen = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (elen > 0) {
        exe[elen] = '\0';
        for (int up = 0; up < 4; up++) {
            char *sl = strrchr(exe, '/');
            if (!sl || sl == exe) break;
            *sl = '\0';
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "%s/presets", exe);
            if (n > 0 && (size_t)n < sizeof(cand) && bench_is_dir(cand)) {
                snprintf(out, cap, "%s", cand);
                return true;
            }
        }
    }
    return false;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static bool bench_find_preset_path(const char *preset_id, char *out_path, size_t cap) {
    if (!preset_id || !preset_id[0]) return false;
    char presets_dir[PATH_MAX];
    if (!bench_find_presets_dir(presets_dir, sizeof(presets_dir))) return false;

    DIR *dp = opendir(presets_dir);
    if (!dp) return false;

    char **names = NULL;
    size_t count = 0, ncap = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        size_t l = strlen(de->d_name);
        if (l <= 5 || strcmp(de->d_name + l - 5, ".json") != 0) continue;
        if (count == ncap) {
            size_t nc = ncap ? ncap * 2 : 16;
            char **nn = (char **)realloc(names, nc * sizeof(char *));
            if (!nn) break;
            names = nn;
            ncap = nc;
        }
        char *dup = (char *)malloc(l + 1);
        if (!dup) break;
        memcpy(dup, de->d_name, l + 1);
        names[count++] = dup;
    }
    closedir(dp);

    if (count > 1) qsort(names, count, sizeof(char *), cmp_str_ptr);

    bool found = false;
    for (size_t i = 0; i < count && !found; i++) {
        char fpath[PATH_MAX];
        int n = snprintf(fpath, sizeof(fpath), "%s/%s", presets_dir, names[i]);
        if (n < 0 || (size_t)n >= sizeof(fpath)) continue;

        /* Check filename stem match */
        size_t fl = strlen(names[i]);
        char stem[256];
        size_t sl = fl > 5 ? fl - 5 : 0;
        if (sl >= sizeof(stem)) sl = sizeof(stem) - 1;
        memcpy(stem, names[i], sl);
        stem[sl] = '\0';
        if (bench_str_eq_ci(stem, preset_id)) {
            snprintf(out_path, cap, "%s", fpath);
            found = true;
            break;
        }

        uint8_t *raw = NULL;
        size_t raw_len = 0;
        if (kag_read_file(fpath, &raw, &raw_len, 256u * 1024u, NULL, 0) == 0) {
            kag_json_t *d = kag_json_parse((const char *)raw, raw_len, NULL);
            free(raw);
            if (d) {
                const char *id = kag_json_get_str(d, "id", "");
                if (id[0] && bench_str_eq_ci(id, preset_id)) {
                    snprintf(out_path, cap, "%s", fpath);
                    found = true;
                }
                kag_json_free(d);
            }
        }
    }

    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
    return found;
}

static int bench_tx_load_preset(const bench_tx_t *tx, const char *preset_id, bool persist,
                                int *status_out, kag_json_t **json_out,
                                char *errbuf, size_t err_cap) {
    char fpath[PATH_MAX];
    if (!bench_find_preset_path(preset_id, fpath, sizeof(fpath))) {
        bench_set_err(errbuf, err_cap, "preset '%s' not found in presets/", preset_id);
        return -1;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (kag_read_file(fpath, &raw, &raw_len, 256u * 1024u, errbuf, err_cap) != 0) {
        return -1;
    }
    const char *path = persist ? "/api/pack?persist=1" : "/api/pack?persist=0";
    int rc = bench_tx_http_raw_json(tx, "POST", path, raw, raw_len, "application/json",
                                    0, status_out, json_out, errbuf, err_cap);
    free(raw);
    return rc;
}

/* ============================================================================
 * Capabilities, Board State Capture & Verified Restore
 * ============================================================================ */

static void bench_detect_capabilities(const bench_tx_t *tx, const kag_json_t *info,
                                      bench_caps_t *caps) {
    memset(caps, 0, sizeof(*caps));
    int st = 0;
    kag_json_t *d = NULL;

    if (bench_tx_http_json(tx, "GET", "/api/prompt", NULL, 4000, &st, &d, NULL, 0) == 0) {
        caps->prompt = (st == 200 && kag_json_get_bool(d, "ok", true));
        kag_json_free(d);
        d = NULL;
    }
    if (bench_tx_http_json(tx, "GET", "/api/widget", NULL, 4000, &st, &d, NULL, 0) == 0) {
        caps->widget = (st == 200 && kag_json_get_bool(d, "ok", true));
        kag_json_free(d);
        d = NULL;
    }
    if (bench_tx_http_json(tx, "GET", "/api/display", NULL, 4000, &st, &d, NULL, 0) == 0) {
        caps->display = (st == 200 && kag_json_get_bool(d, "ok", true));
        kag_json_free(d);
        d = NULL;
    }
    if (!caps->display && info && kag_json_has(info, "display_port")) {
        caps->display = true;
    }

    kag_json_t *ms_req = kag_json_object();
    if (ms_req) {
        kag_json_obj_set_str(ms_req, "cmd", "media_state");
        if (bench_tx_http_json(tx, "POST", "/api/cmd", ms_req, 4000, &st, &d, NULL, 0) == 0) {
            if (st == 200 && kag_json_is_object(d) && kag_json_has(d, "pip")) {
                caps->pip = true;
            }
            kag_json_free(d);
            d = NULL;
        }
        kag_json_free(ms_req);
    }
    if (!caps->pip && caps->display) {
        caps->pip = true;
    }
}

static int bench_capture_board_state(const bench_tx_t *tx, bench_board_state_t *out,
                                     char *errbuf, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    kag_json_t *info = NULL;
    kag_json_t *settings = NULL;
    kag_json_t *vision = NULL;
    kag_json_t *agent = NULL;
    kag_json_t *pack_resp = NULL;
    int rc = -1;

    info = bench_tx_get_info(tx, errbuf, err_cap);
    if (!info) goto done;
    settings = bench_tx_require_json_ok(tx, "GET", "/api/settings", NULL, "GET /api/settings", 0, errbuf, err_cap);
    if (!settings) goto done;
    vision = bench_tx_require_json_ok(tx, "GET", "/api/vision", NULL, "GET /api/vision", 0, errbuf, err_cap);
    if (!vision) goto done;
    agent = bench_tx_require_json_ok(tx, "GET", "/api/agent", NULL, "GET /api/agent", 0, errbuf, err_cap);
    if (!agent) goto done;
    pack_resp = bench_tx_require_json_ok(tx, "GET", "/api/pack", NULL, "GET /api/pack", 0, errbuf, err_cap);
    if (!pack_resp) goto done;

    /* F-02: Validate exact JSON types and valid ranges before mutating board state. */
    const kag_json_t *v_br = kag_json_get(settings, "brightness");
    const kag_json_t *v_vol = kag_json_get(settings, "volume");
    const kag_json_t *v_snd = kag_json_get(settings, "sound");
    const kag_json_t *v_to = kag_json_get(settings, "timeout_s");
    const kag_json_t *v_slp = kag_json_get(settings, "sleeping");
    const kag_json_t *v_hud = kag_json_get(settings, "hud_open");
    if (!kag_json_is_int(v_br) || !kag_json_is_int(v_vol) ||
        !kag_json_is_bool(v_snd) || !kag_json_is_int(v_to) ||
        !kag_json_is_bool(v_slp) || !kag_json_is_bool(v_hud)) {
        bench_set_err(errbuf, err_cap, "GET /api/settings has missing or mistyped field");
        goto done;
    }
    int64_t br_i = kag_json_as_int(v_br, -1);
    int64_t vol_i = kag_json_as_int(v_vol, -1);
    int64_t to_i = kag_json_as_int(v_to, -1);
    if (br_i < 0 || br_i > 100 || vol_i < 0 || vol_i > 100 || to_i < 0 || to_i > 86400) {
        bench_set_err(errbuf, err_cap,
                      "GET /api/settings value out of range (brightness=%" PRId64 " volume=%" PRId64 " timeout_s=%" PRId64 ")",
                      br_i, vol_i, to_i);
        goto done;
    }

    const kag_json_t *v_vis_en = kag_json_get(vision, "enabled");
    const kag_json_t *v_vis_ec = kag_json_get(vision, "eye_contact");
    if (!kag_json_is_bool(v_vis_en) || !kag_json_is_bool(v_vis_ec)) {
        bench_set_err(errbuf, err_cap, "GET /api/vision missing or non-bool enabled/eye_contact");
        goto done;
    }

    kag_json_t *agent_obj = kag_json_get(agent, "agent");
    const kag_json_t *v_prof = kag_json_is_object(agent_obj) ? kag_json_get(agent_obj, "profile") : NULL;
    if (!kag_json_is_string(v_prof) || kag_json_as_str(v_prof, "")[0] == '\0') {
        bench_set_err(errbuf, err_cap, "GET /api/agent missing or non-string agent.profile");
        goto done;
    }

    const char *pack_id = NULL;
    kag_json_t *pack_obj = kag_json_get(pack_resp, "pack");
    if (kag_json_is_object(pack_obj)) {
        const kag_json_t *v_pid = kag_json_get(pack_obj, "id");
        if (v_pid && !kag_json_is_string(v_pid)) {
            bench_set_err(errbuf, err_cap, "GET /api/pack non-string pack.id");
            goto done;
        }
        pack_id = v_pid ? kag_json_as_str(v_pid, NULL) : NULL;
    }
    if (!pack_id || !pack_id[0]) {
        const kag_json_t *v_ip = kag_json_get(info, "pack");
        if (kag_json_is_string(v_ip)) pack_id = kag_json_as_str(v_ip, NULL);
    }
    if (!pack_id || !pack_id[0]) {
        bench_set_err(errbuf, err_cap, "GET /api/pack missing valid string pack.id");
        goto done;
    }

    const kag_json_t *v_mood = kag_json_get(info, "mood");
    const kag_json_t *v_mir = kag_json_get(info, "mirror");
    if (!kag_json_is_string(v_mood) || kag_json_as_str(v_mood, "")[0] == '\0' ||
        !kag_json_is_bool(v_mir)) {
        bench_set_err(errbuf, err_cap, "GET /api/info missing or mistyped mood/mirror fields");
        goto done;
    }

    out->brightness = (int)br_i;
    out->volume = (int)vol_i;
    out->sound = kag_json_as_bool(v_snd, false);
    out->timeout_s = (int)to_i;
    out->sleeping = kag_json_as_bool(v_slp, false);
    out->hud_open = kag_json_as_bool(v_hud, false);
    snprintf(out->pack, sizeof(out->pack), "%s", pack_id);
    snprintf(out->mood, sizeof(out->mood), "%s", kag_json_as_str(v_mood, "neutral"));
    snprintf(out->profile, sizeof(out->profile), "%s", kag_json_as_str(v_prof, "default"));
    out->vision_enabled = kag_json_as_bool(v_vis_en, false);
    out->vision_eye_contact = kag_json_as_bool(v_vis_ec, false);
    out->mirror = kag_json_as_bool(v_mir, false);
    rc = 0;

done:
    kag_json_free(info);
    kag_json_free(settings);
    kag_json_free(vision);
    kag_json_free(agent);
    kag_json_free(pack_resp);
    return rc;
}

static void bench_push_restore_err(kag_json_t *errors, const char *label, const char *msg) {
    if (!errors) return;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s: %s", label, (msg && msg[0]) ? msg : "failed");
    kag_json_arr_push(errors, kag_json_string(buf));
}

static void bench_restore_req_ok(const bench_tx_t *tx, const char *method, const char *path,
                                 const kag_json_t *body, const char *label, kag_json_t *errors) {
    char errbuf[256] = { 0 };
    kag_json_t *r = bench_tx_require_json_ok(tx, method, path, body, label, 0, errbuf, sizeof(errbuf));
    if (!r) bench_push_restore_err(errors, label, errbuf);
    else kag_json_free(r);
}

static bool bench_restore_board_state(const bench_tx_t *tx, const bench_board_state_t *orig,
                                      const bench_caps_t *caps, unsigned int suites_mask,
                                      kag_json_t **errors_out, bool quiet) {
    kag_json_t *errors = kag_json_array();
    if (!suites_mask) suites_mask = BENCH_SUITE_ALL;

    /* 1. Stop any active voice/PTT/playback/media/overlays BEFORE restoring volume! */
    if (suites_mask & BENCH_SUITE_VOICE) {
        kag_http_resp_t mresp;
        if (bench_tx_http_request(tx, "POST", "/api/mic/stop", (const uint8_t *)"", 0,
                                  NULL, 15000, &mresp) != 0) {
            bench_push_restore_err(errors, "mic_stop", mresp.err);
        } else if (mresp.status != 200 && mresp.status != 409) {
            char msg[256];
            snprintf(msg, sizeof(msg), "mic_stop failed (status=%d)", mresp.status);
            bench_push_restore_err(errors, "mic_stop", msg);
        }
        kag_http_resp_free(&mresp);

        kag_json_t *empty = kag_json_object();
        bench_restore_req_ok(tx, "POST", "/api/speak/stop", empty, "speak_stop", errors);
        kag_json_free(empty);
    }

    if (suites_mask & (BENCH_SUITE_RENDER | BENCH_SUITE_MEDIA)) {
        int st = 0;
        kag_json_t *r = NULL;
        char errbuf[256] = { 0 };
        if (bench_tx_clear_media(tx, &st, &r, errbuf, sizeof(errbuf)) != 0 ||
            st != 200 || !kag_json_get_bool(r, "ok", false)) {
            if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "status=%d", st);
            bench_push_restore_err(errors, "clear_media", errbuf);
        }
        kag_json_free(r);
    }

    if (suites_mask & (BENCH_SUITE_RENDER | BENCH_SUITE_AGENT)) {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_str(b, "cmd", "clear_text");
        bench_restore_req_ok(tx, "POST", "/api/cmd", b, "clear_text", errors);
        kag_json_free(b);
    }

    if ((suites_mask & BENCH_SUITE_RENDER) && caps && caps->prompt) {
        kag_json_t *b = kag_json_object();
        bench_restore_req_ok(tx, "POST", "/api/prompt/clear", b, "prompt_clear", errors);
        kag_json_free(b);
    }

    if ((suites_mask & BENCH_SUITE_RENDER) && caps && caps->widget) {
        kag_json_t *b = kag_json_object();
        bench_restore_req_ok(tx, "POST", "/api/widget/clear", b, "widget_clear", errors);
        kag_json_free(b);
    }

    if (suites_mask & BENCH_SUITE_AGENT) {
        kag_json_t *b1 = kag_json_object();
        kag_json_obj_set_str(b1, "cmd", "agents");
        kag_json_obj_set_str(b1, "action", "clear");
        bench_restore_req_ok(tx, "POST", "/api/agent", b1, "agents_clear", errors);
        kag_json_free(b1);

        kag_json_t *b2 = kag_json_object();
        kag_json_obj_set_str(b2, "cmd", "personality");
        kag_json_obj_set_str(b2, "profile", orig->profile);
        bench_restore_req_ok(tx, "POST", "/api/agent", b2, "profile", errors);
        kag_json_free(b2);
    }

    if (suites_mask & BENCH_SUITE_CAMERA) {
        kag_json_t *bm = kag_json_object();
        kag_json_obj_set_bool(bm, "enabled", orig->mirror);
        bench_restore_req_ok(tx, "POST", "/api/mirror", bm, "mirror", errors);
        kag_json_free(bm);

        kag_json_t *bv = kag_json_object();
        kag_json_obj_set_bool(bv, "enabled", orig->vision_enabled);
        kag_json_obj_set_bool(bv, "eye_contact", orig->vision_eye_contact);
        bench_restore_req_ok(tx, "POST", "/api/vision", bv, "vision", errors);
        kag_json_free(bv);
    }

    if (suites_mask & BENCH_SUITE_MEDIA) {
        char errbuf[256] = { 0 };
        kag_json_t *cur = bench_tx_get_info(tx, errbuf, sizeof(errbuf));
        if (!cur) {
            bench_push_restore_err(errors, "pack", errbuf);
        } else {
            const char *cur_pack = kag_json_get_str(cur, "pack", "");
            if (strcmp(cur_pack, orig->pack) != 0) {
                int st = 0;
                kag_json_t *pr = NULL;
                if (bench_tx_load_preset(tx, orig->pack, false, &st, &pr, errbuf, sizeof(errbuf)) != 0 ||
                    st != 200 || !kag_json_get_bool(pr, "ok", false)) {
                    if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "status=%d", st);
                    bench_push_restore_err(errors, "pack", errbuf);
                } else {
                    bench_sleep_uninterruptible_ms(150);
                }
                kag_json_free(pr);
            }
            kag_json_free(cur);
        }
    }

    if (suites_mask & BENCH_SUITE_RENDER) {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_str(b, "cmd", "stop_anim");
        bench_restore_req_ok(tx, "POST", "/api/cmd", b, "stop_anim", errors);
        kag_json_free(b);
    }

    if (suites_mask & (BENCH_SUITE_NET | BENCH_SUITE_RENDER | BENCH_SUITE_AGENT)) {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_str(b, "cmd", "mood");
        kag_json_obj_set_str(b, "face", orig->mood);
        bench_restore_req_ok(tx, "POST", "/api/cmd", b, "mood", errors);
        kag_json_free(b);
    }

    /* 2. Restore persistent settings (without forcing wake/hud). */
    {
        kag_json_t *sb = kag_json_object();
        kag_json_obj_set_int(sb, "brightness", orig->brightness);
        kag_json_obj_set_bool(sb, "sound", orig->sound);
        kag_json_obj_set_int(sb, "timeout_s", orig->timeout_s);
        if (suites_mask & BENCH_SUITE_VOICE) {
            kag_json_obj_set_int(sb, "volume", orig->volume);
        }
        bench_restore_req_ok(tx, "POST", "/api/settings", sb, "settings", errors);
        kag_json_free(sb);
    }

    /* 3. Restore captured hud_open & sleeping states LAST. */
    if (orig->sleeping) {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_bool(b, "hud", false);
        kag_json_obj_set_bool(b, "sleep", true);
        bench_restore_req_ok(tx, "POST", "/api/settings", b, "sleep_state", errors);
        kag_json_free(b);
    } else {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_bool(b, "wake", true);
        kag_json_obj_set_bool(b, "hud", orig->hud_open);
        bench_restore_req_ok(tx, "POST", "/api/settings", b, "hud_wake_state", errors);
        kag_json_free(b);
    }

    /* 4. Final readback verification of critical settings. */
    {
        char errbuf[256] = { 0 };
        kag_json_t *rb_settings = bench_tx_require_json_ok(tx, "GET", "/api/settings", NULL,
                                                           "verify_settings", 0, errbuf, sizeof(errbuf));
        kag_json_t *rb_info = rb_settings ? bench_tx_get_info(tx, errbuf, sizeof(errbuf)) : NULL;
        kag_json_t *rb_vision = rb_info ? bench_tx_require_json_ok(tx, "GET", "/api/vision", NULL,
                                                                   "verify_vision", 0, errbuf, sizeof(errbuf)) : NULL;
        bool check_agent = (suites_mask & BENCH_SUITE_AGENT) != 0;
        kag_json_t *rb_agent = (rb_vision && check_agent)
            ? bench_tx_require_json_ok(tx, "GET", "/api/agent", NULL,
                                       "verify_agent", 0, errbuf, sizeof(errbuf))
            : NULL;
        if (!rb_settings || !rb_info || !rb_vision || (check_agent && !rb_agent)) {
            bench_push_restore_err(errors, "verify", errbuf);
        } else {
            bench_sb_t mm;
            bench_sb_init(&mm);
            const char *act_pack = kag_json_get_str(rb_info, "pack", NULL);
            if (!act_pack || strcmp(act_pack, orig->pack) != 0) {
                bench_sb_printf(&mm, "%spack expected='%s' actual='%s'",
                                mm.len ? "; " : "", orig->pack, act_pack ? act_pack : "(null)");
            }
            /* F-05: Verify restored mood (when NET|RENDER|AGENT ran) and agent.profile (when AGENT ran). */
            if (suites_mask & (BENCH_SUITE_NET | BENCH_SUITE_RENDER | BENCH_SUITE_AGENT)) {
                const char *act_mood = kag_json_get_str(rb_info, "mood", NULL);
                if (!act_mood || strcmp(act_mood, orig->mood) != 0) {
                    bench_sb_printf(&mm, "%smood expected='%s' actual='%s'",
                                    mm.len ? "; " : "", orig->mood, act_mood ? act_mood : "(null)");
                }
            }
            if (check_agent && rb_agent) {
                kag_json_t *aobj = kag_json_get(rb_agent, "agent");
                const char *act_prof = kag_json_is_object(aobj)
                                           ? kag_json_get_str(aobj, "profile", NULL)
                                           : NULL;
                if (!act_prof || strcmp(act_prof, orig->profile) != 0) {
                    bench_sb_printf(&mm, "%sagent.profile expected='%s' actual='%s'",
                                    mm.len ? "; " : "", orig->profile,
                                    act_prof ? act_prof : "(null)");
                }
            }
            if (!kag_json_has(rb_settings, "brightness") ||
                kag_json_get_int(rb_settings, "brightness", -1) != orig->brightness) {
                bench_sb_printf(&mm, "%sbrightness expected=%d actual=%" PRId64,
                                mm.len ? "; " : "", orig->brightness,
                                kag_json_get_int(rb_settings, "brightness", -1));
            }
            if (!kag_json_has(rb_settings, "volume") ||
                kag_json_get_int(rb_settings, "volume", -1) != orig->volume) {
                bench_sb_printf(&mm, "%svolume expected=%d actual=%" PRId64,
                                mm.len ? "; " : "", orig->volume,
                                kag_json_get_int(rb_settings, "volume", -1));
            }
            if (!kag_json_has(rb_settings, "timeout_s") ||
                kag_json_get_int(rb_settings, "timeout_s", -1) != orig->timeout_s) {
                bench_sb_printf(&mm, "%stimeout_s expected=%d actual=%" PRId64,
                                mm.len ? "; " : "", orig->timeout_s,
                                kag_json_get_int(rb_settings, "timeout_s", -1));
            }
            if (!kag_json_has(rb_settings, "sound") ||
                kag_json_get_bool(rb_settings, "sound", !orig->sound) != orig->sound) {
                bench_sb_printf(&mm, "%ssound_auto expected=%s actual=%s",
                                mm.len ? "; " : "", orig->sound ? "true" : "false",
                                kag_json_get_bool(rb_settings, "sound", false) ? "true" : "false");
            }
            if (!kag_json_has(rb_vision, "enabled") ||
                kag_json_get_bool(rb_vision, "enabled", !orig->vision_enabled) != orig->vision_enabled) {
                bench_sb_printf(&mm, "%svision.enabled mismatch", mm.len ? "; " : "");
            }
            if (!kag_json_has(rb_vision, "eye_contact") ||
                kag_json_get_bool(rb_vision, "eye_contact", !orig->vision_eye_contact) != orig->vision_eye_contact) {
                bench_sb_printf(&mm, "%svision.eye_contact mismatch", mm.len ? "; " : "");
            }
            if (!kag_json_has(rb_info, "mirror") ||
                kag_json_get_bool(rb_info, "mirror", !orig->mirror) != orig->mirror) {
                bench_sb_printf(&mm, "%smirror mismatch", mm.len ? "; " : "");
            }
            if (!kag_json_has(rb_settings, "sleeping") ||
                kag_json_get_bool(rb_settings, "sleeping", !orig->sleeping) != orig->sleeping) {
                bench_sb_printf(&mm, "%ssleeping mismatch", mm.len ? "; " : "");
            }
            bool exp_hud = orig->sleeping ? false : orig->hud_open;
            if (!kag_json_has(rb_settings, "hud_open") ||
                kag_json_get_bool(rb_settings, "hud_open", !exp_hud) != exp_hud) {
                bench_sb_printf(&mm, "%shud_open mismatch", mm.len ? "; " : "");
            }
            if (mm.len > 0) {
                bench_push_restore_err(errors, "verify", mm.data);
            }
            bench_sb_free(&mm);
        }
        kag_json_free(rb_settings);
        kag_json_free(rb_info);
        kag_json_free(rb_vision);
        kag_json_free(rb_agent);
    }

    bool ok = (kag_json_len(errors) == 0);
    if (!ok && !quiet) {
        fprintf(stderr, "[restore] FAILED:");
        for (size_t i = 0; i < kag_json_len(errors); i++) {
            fprintf(stderr, "%s %s", i > 0 ? ";" : "",
                    kag_json_as_str(kag_json_arr_get(errors, i), ""));
        }
        fprintf(stderr, "\n");
    }
    if (errors_out) *errors_out = errors;
    else kag_json_free(errors);
    return ok;
}

/* ============================================================================
 * Suite 1: net
 * ============================================================================ */

static int bench_http_keepalive_loop(const bench_tx_t *tx, const char *method,
                                     const char *path, const kag_json_t *body_obj,
                                     int n_iters, double *samples,
                                     char *errbuf, size_t err_cap) {
    kag_http_conn_t conn;
    if (kag_http_conn_open(&conn, tx->ip, tx->http_port, tx->timeout_ms) != 0) {
        bench_set_err(errbuf, err_cap, "HTTP keep-alive connect failed for %s %s", method, path);
        return -1;
    }
    /* 1 untimed warmup */
    int st = 0;
    kag_json_t *warm = NULL;
    if (bench_tx_http_keepalive_json(tx, &conn, method, path, body_obj, &st, &warm, errbuf, err_cap) != 0) {
        kag_http_conn_close(&conn);
        return -1;
    }
    kag_json_free(warm);

    int rc = 0;
    for (int i = 0; i < n_iters; i++) {
        if (g_bench_stop) {
            bench_set_err(errbuf, err_cap, "interrupted");
            rc = -1;
            break;
        }
        double t0 = bench_now_s();
        kag_json_t *resp = NULL;
        if (bench_tx_http_keepalive_json(tx, &conn, method, path, body_obj, &st, &resp, errbuf, err_cap) != 0) {
            rc = -1;
            break;
        }
        double dt = (bench_now_s() - t0) * 1000.0;
        bool ok = (st == 200 && kag_json_get_bool(resp, "ok", false));
        kag_json_free(resp);
        if (!ok) {
            bench_set_err(errbuf, err_cap, "HTTP %s %s failed (status=%d)", method, path, st);
            rc = -1;
            break;
        }
        samples[i] = dt;
    }
    kag_http_conn_close(&conn);
    return rc;
}

static kag_json_t *bench_suite_fail(const char *msg) {
    kag_json_t *r = kag_json_object();
    if (!r) return NULL;
    kag_json_obj_set_bool(r, "ok", false);
    kag_json_obj_set_str(r, "error", (msg && msg[0]) ? msg : "suite failed");
    return r;
}

static kag_json_t *bench_net(const bench_tx_t *tx, bool quick, bool quiet) {
    int n_tcp_ping = quick ? 12 : 30;
    int n_tcp_cmd  = quick ? 6  : 15;
    int n_ws_ping  = quick ? 8  : 20;
    int n_http     = quick ? 8  : 20;
    if (!quiet) {
        printf("[net] TCP ping x%d, express/state x%d, WS ping x%d, HTTP info/cmd x%d\n",
               n_tcp_ping, n_tcp_cmd, n_ws_ping, n_http);
    }

    char errbuf[256] = { 0 };
    double ping_samples[32];
    double express_samples[20];
    double state_samples[20];
    double ws_samples[24];
    double http_info_samples[24];
    double http_cmd_samples[24];

    /* 1. Persistent TCP :5555 */
    double t_c0 = bench_now_s();
    int fd = kag_tcp_connect(tx->ip, tx->tcp_port, tx->timeout_ms);
    double tcp_connect_ms = (bench_now_s() - t_c0) * 1000.0;
    if (fd < 0) {
        return bench_suite_fail("TCP connect failed");
    }
    kag_buf_t rxbuf;
    kag_buf_init(&rxbuf);
    int tcp_ok = 0;

    /* Untimed warmup x2 */
    for (int w = 1; w <= 2 && tcp_ok == 0; w++) {
        kag_json_t *req = kag_json_object();
        kag_json_obj_set_str(req, "cmd", "ping");
        kag_json_obj_set_int(req, "id", w);
        kag_json_t *rep = NULL;
        tcp_ok = bench_tx_tcp_rpc(tx, fd, &rxbuf, req, &rep, errbuf, sizeof(errbuf));
        kag_json_free(rep);
        kag_json_free(req);
    }

    for (int i = 0; i < n_tcp_ping && tcp_ok == 0; i++) {
        kag_json_t *req = kag_json_object();
        kag_json_obj_set_str(req, "cmd", "ping");
        kag_json_obj_set_int(req, "id", 10 + i);
        kag_json_t *rep = NULL;
        double t0 = bench_now_s();
        tcp_ok = bench_tx_tcp_rpc(tx, fd, &rxbuf, req, &rep, errbuf, sizeof(errbuf));
        double dt = (bench_now_s() - t0) * 1000.0;
        if (tcp_ok == 0 && !kag_json_get_bool(rep, "ok", false)) {
            bench_set_err(errbuf, sizeof(errbuf), "TCP ping returned ok=false");
            tcp_ok = -1;
        }
        kag_json_free(rep);
        kag_json_free(req);
        ping_samples[i] = dt;
    }

    static const char *const faces[] = { "happy", "curious", "neutral" };
    for (int i = 0; i < n_tcp_cmd && tcp_ok == 0; i++) {
        kag_json_t *req = kag_json_object();
        kag_json_obj_set_str(req, "cmd", "express");
        kag_json_obj_set_str(req, "face", faces[i % 3]);
        kag_json_obj_set_num(req, "intensity", 0.7);
        kag_json_obj_set_int(req, "ms", 300);
        kag_json_obj_set_int(req, "id", 100 + i);
        kag_json_t *rep = NULL;
        double t0 = bench_now_s();
        tcp_ok = bench_tx_tcp_rpc(tx, fd, &rxbuf, req, &rep, errbuf, sizeof(errbuf));
        double dt = (bench_now_s() - t0) * 1000.0;
        if (tcp_ok == 0 && !kag_json_get_bool(rep, "ok", false)) {
            bench_set_err(errbuf, sizeof(errbuf), "TCP express returned ok=false");
            tcp_ok = -1;
        }
        kag_json_free(rep);
        kag_json_free(req);
        express_samples[i] = dt;
    }

    if (tcp_ok == 0) {
        kag_json_t *req = kag_json_object();
        kag_json_obj_set_str(req, "cmd", "mood");
        kag_json_obj_set_str(req, "face", "neutral");
        kag_json_obj_set_int(req, "id", 199);
        kag_json_t *rep = NULL;
        tcp_ok = bench_tx_tcp_rpc(tx, fd, &rxbuf, req, &rep, errbuf, sizeof(errbuf));
        kag_json_free(rep);
        kag_json_free(req);
    }

    for (int i = 0; i < n_tcp_cmd && tcp_ok == 0; i++) {
        kag_json_t *req = kag_json_object();
        kag_json_obj_set_str(req, "cmd", "state");
        kag_json_obj_set_int(req, "id", 200 + i);
        kag_json_t *rep = NULL;
        double t0 = bench_now_s();
        tcp_ok = bench_tx_tcp_rpc(tx, fd, &rxbuf, req, &rep, errbuf, sizeof(errbuf));
        double dt = (bench_now_s() - t0) * 1000.0;
        if (tcp_ok == 0 && !kag_json_get_bool(rep, "ok", false)) {
            bench_set_err(errbuf, sizeof(errbuf), "TCP state returned ok=false");
            tcp_ok = -1;
        }
        kag_json_free(rep);
        kag_json_free(req);
        state_samples[i] = dt;
    }

    kag_buf_free(&rxbuf);
    close(fd);
    if (tcp_ok != 0) return bench_suite_fail(errbuf);

    /* 2. Persistent WebSocket :80/ws ping RTT */
    kag_ws_t ws;
    double t_ws0 = bench_now_s();
    if (kag_ws_connect(&ws, tx->ip, tx->http_port, "/ws",
                       tx->token[0] ? tx->token : NULL, tx->timeout_ms,
                       errbuf, sizeof(errbuf)) != KAG_NET_OK) {
        return bench_suite_fail(errbuf);
    }
    double ws_connect_ms = (bench_now_s() - t_ws0) * 1000.0;

    int ws_ok = 0;
    for (int iter = -1; iter < n_ws_ping && ws_ok == 0; iter++) {
        if (g_bench_stop) {
            bench_set_err(errbuf, sizeof(errbuf), "interrupted");
            ws_ok = -1;
            break;
        }
        int64_t req_id = (iter < 0) ? 299 : (300 + iter);
        kag_json_t *req = kag_json_object();
        kag_json_obj_set_str(req, "cmd", "ping");
        kag_json_obj_set_int(req, "id", req_id);
        if (tx->token[0]) kag_json_obj_set_str(req, "token", tx->token);
        char *raw = kag_json_stringify(req);
        kag_json_free(req);
        if (!raw) {
            bench_set_err(errbuf, sizeof(errbuf), "out of memory");
            ws_ok = -1;
            break;
        }
        double t0 = bench_now_s();
        if (kag_ws_send_text(&ws, raw, strlen(raw)) != KAG_NET_OK) {
            free(raw);
            bench_set_err(errbuf, sizeof(errbuf), "WS send failed");
            ws_ok = -1;
            break;
        }
        free(raw);

        while (true) {
            char *txt = NULL;
            size_t tlen = 0;
            if (kag_ws_recv_text(&ws, &txt, &tlen, tx->timeout_ms) != KAG_NET_OK) {
                bench_set_err(errbuf, sizeof(errbuf), "WS recv failed");
                ws_ok = -1;
                break;
            }
            kag_json_t *obj = kag_json_parse(txt, tlen, NULL);
            free(txt);
            if (!obj) {
                bench_set_err(errbuf, sizeof(errbuf), "WS invalid JSON");
                ws_ok = -1;
                break;
            }
            if (kag_json_has(obj, "event") && kag_json_get_int(obj, "id", -1) != req_id) {
                kag_json_free(obj);
                continue;
            }
            bool ok = kag_json_get_bool(obj, "ok", false);
            kag_json_free(obj);
            if (iter >= 0 && !ok) {
                bench_set_err(errbuf, sizeof(errbuf), "WS ping returned ok=false");
                ws_ok = -1;
            }
            break;
        }
        if (ws_ok == 0 && iter >= 0) {
            ws_samples[iter] = (bench_now_s() - t0) * 1000.0;
        }
    }
    kag_ws_close(&ws);
    if (ws_ok != 0) return bench_suite_fail(errbuf);

    /* 3. HTTP keep-alive GET /api/info & POST /api/cmd */
    if (bench_http_keepalive_loop(tx, "GET", "/api/info", NULL, n_http,
                                  http_info_samples, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }
    kag_json_t *ping_body = kag_json_object();
    kag_json_obj_set_str(ping_body, "cmd", "ping");
    int cmd_rc = bench_http_keepalive_loop(tx, "POST", "/api/cmd", ping_body, n_http,
                                           http_cmd_samples, errbuf, sizeof(errbuf));
    kag_json_free(ping_body);
    if (cmd_rc != 0) return bench_suite_fail(errbuf);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", true);
    kag_json_obj_set_num(res, "tcp_connect_ms", bench_round_dec(tcp_connect_ms, 2));
    kag_json_obj_set(res, "tcp_ping", bench_summarize_samples_ms(ping_samples, (size_t)n_tcp_ping));
    kag_json_obj_set(res, "tcp_express", bench_summarize_samples_ms(express_samples, (size_t)n_tcp_cmd));
    kag_json_obj_set(res, "tcp_state", bench_summarize_samples_ms(state_samples, (size_t)n_tcp_cmd));
    kag_json_obj_set_num(res, "ws_connect_ms", bench_round_dec(ws_connect_ms, 2));
    kag_json_obj_set(res, "ws_ping", bench_summarize_samples_ms(ws_samples, (size_t)n_ws_ping));
    kag_json_obj_set(res, "http_info", bench_summarize_samples_ms(http_info_samples, (size_t)n_http));
    kag_json_obj_set(res, "http_cmd", bench_summarize_samples_ms(http_cmd_samples, (size_t)n_http));
    return res;
}

/* ============================================================================
 * Suite 2: render
 * ============================================================================ */

static void bench_normalize_say_sprite(const bench_tx_t *tx) {
    kag_json_t *say = kag_json_object();
    if (say) {
        kag_json_obj_set_str(say, "cmd", "say");
        kag_json_obj_set_str(say, "text", ".");
        kag_json_obj_set_int(say, "ms", 600);
        kag_json_obj_set_str(say, "style", "toast");
        kag_json_obj_set_bool(say, "talk", false);
        int st = 0;
        kag_json_t *r = NULL;
        (void)bench_tx_http_json(tx, "POST", "/api/cmd", say, 0, &st, &r, NULL, 0);
        kag_json_free(r);
        kag_json_free(say);
    }
    bench_sleep_ms(180);
    kag_json_t *clr = kag_json_object();
    if (clr) {
        kag_json_obj_set_str(clr, "cmd", "clear_text");
        int st = 0;
        kag_json_t *r = NULL;
        (void)bench_tx_http_json(tx, "POST", "/api/cmd", clr, 0, &st, &r, NULL, 0);
        kag_json_free(r);
        kag_json_free(clr);
    }
    bench_sleep_ms(120);
}

static kag_json_t *bench_sample_render_steady(const bench_tx_t *tx, int settle_ms,
                                              int samples, bool expect_active,
                                              char *errbuf, size_t err_cap) {
    bench_sleep_ms(settle_ms);
    for (int probe_i = 0; probe_i < 3 && !g_bench_stop; probe_i++) {
        kag_json_t *probe = bench_tx_get_info(tx, errbuf, err_cap);
        if (!probe) return NULL;
        int64_t fps_now = kag_json_get_int(probe, "fps", 0);
        int64_t max_us = kag_json_get_int(probe, "max_draw_us", 0);
        kag_json_free(probe);
        if (expect_active && (fps_now == 0 || max_us > 85000)) {
            bench_sleep_ms(1050);
            continue;
        }
        break;
    }

    double sum_fps = 0.0, sum_shown = 0.0;
    double sum_draw = 0.0, sum_show = 0.0;
    int64_t max_draw = 0;
    int64_t last_int_kb = 0, last_psram_kb = 0;
    int got = 0;

    for (int idx = 0; idx < samples; idx++) {
        if (g_bench_stop) {
            bench_set_err(errbuf, err_cap, "interrupted");
            return NULL;
        }
        if (idx > 0) bench_sleep_ms(1050);
        kag_json_t *info = bench_tx_get_info(tx, errbuf, err_cap);
        if (!info) return NULL;
        if (expect_active && kag_json_get_int(info, "fps", 0) == 0) {
            kag_json_free(info);
            bench_sleep_ms(1100);
            info = bench_tx_get_info(tx, errbuf, err_cap);
            if (!info) return NULL;
        }
        sum_fps += kag_json_get_num(info, "fps", 0.0);
        sum_shown += kag_json_get_num(info, "shown", 0.0);
        sum_draw += (double)kag_json_get_int(info, "draw_us", 0);
        int64_t md = kag_json_get_int(info, "max_draw_us", 0);
        if (md > max_draw) max_draw = md;
        sum_show += (double)kag_json_get_int(info, "show_us", 0);
        last_int_kb = kag_json_get_int(info, "free_internal_kb", 0);
        last_psram_kb = kag_json_get_int(info, "free_psram_kb", 0);
        kag_json_free(info);
        got++;
    }

    if (got <= 0) got = 1;
    kag_json_t *sc = kag_json_object();
    kag_json_obj_set_num(sc, "fps", bench_round_dec(sum_fps / (double)got, 1));
    kag_json_obj_set_num(sc, "shown", bench_round_dec(sum_shown / (double)got, 1));
    kag_json_obj_set_int(sc, "draw_us", (int64_t)llround(sum_draw / (double)got));
    kag_json_obj_set_int(sc, "max_draw_us", max_draw);
    kag_json_obj_set_int(sc, "show_us", (int64_t)llround(sum_show / (double)got));
    kag_json_obj_set_int(sc, "free_internal_kb", last_int_kb);
    kag_json_obj_set_int(sc, "free_psram_kb", last_psram_kb);
    return sc;
}

static void bench_tx_post_ignore(const bench_tx_t *tx, const char *path, const kag_json_t *body) {
    int st = 0;
    kag_json_t *r = NULL;
    (void)bench_tx_http_json(tx, "POST", path, body, 0, &st, &r, NULL, 0);
    kag_json_free(r);
}

static kag_json_t *bench_render(const bench_tx_t *tx, const bench_caps_t *caps,
                                bool quick, bool quiet) {
    int n_samples = quick ? 1 : 2;
    int settle_ms = quick ? 1250 : 1300;
    if (!quiet) {
        printf("[render] measuring steady-state FPS/draw_us/show_us (%d sample(s)/scene)\n", n_samples);
    }

    char errbuf[256] = { 0 };
    kag_json_t *scenes = kag_json_object();

    /* Clean awake state */
    {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_bool(b, "wake", true);
        kag_json_obj_set_bool(b, "hud", false);
        bench_tx_post_ignore(tx, "/api/settings", b);
        kag_json_free(b);

        b = kag_json_object();
        kag_json_obj_set_str(b, "cmd", "clear_text");
        bench_tx_post_ignore(tx, "/api/cmd", b);
        kag_json_free(b);

        b = kag_json_object();
        kag_json_obj_set_str(b, "cmd", "stop_anim");
        bench_tx_post_ignore(tx, "/api/cmd", b);
        kag_json_free(b);

        int st = 0;
        kag_json_t *r = NULL;
        (void)bench_tx_clear_media(tx, &st, &r, NULL, 0);
        kag_json_free(r);
    }

    static const char *const moods[] = { "neutral", "thinking", "love", "starstruck" };
    for (size_t i = 0; i < sizeof(moods) / sizeof(moods[0]); i++) {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_str(b, "cmd", "mood");
        kag_json_obj_set_str(b, "face", moods[i]);
        bench_tx_post_ignore(tx, "/api/cmd", b);
        kag_json_free(b);

        kag_json_t *sc = bench_sample_render_steady(tx, settle_ms, n_samples, true,
                                                    errbuf, sizeof(errbuf));
        if (!sc) {
            kag_json_free(scenes);
            return bench_suite_fail(errbuf);
        }
        kag_json_obj_set(scenes, moods[i], sc);
    }

    /* Active speech bubble with UTF-8 punctuation & emoji */
    {
        kag_json_t *m = kag_json_object();
        kag_json_obj_set_str(m, "cmd", "mood");
        kag_json_obj_set_str(m, "face", "neutral");
        bench_tx_post_ignore(tx, "/api/cmd", m);
        kag_json_free(m);

        kag_json_t *say = kag_json_object();
        kag_json_obj_set_str(say, "cmd", "say");
        kag_json_obj_set_str(say, "text",
                             "Bench \xE2\x80\x94 UTF-8: 98.6\xC2\xB0" "C \xE2\x9C\x93 \xE2\x98\x85 \xF0\x9F\x9A\x80");
        kag_json_obj_set_int(say, "ms", 15000);
        kag_json_obj_set_str(say, "style", "bubble");
        kag_json_obj_set_bool(say, "talk", true);
        bench_tx_post_ignore(tx, "/api/cmd", say);
        kag_json_free(say);

        kag_json_t *sc = bench_sample_render_steady(tx, settle_ms, n_samples, true,
                                                    errbuf, sizeof(errbuf));
        kag_json_t *clr = kag_json_object();
        kag_json_obj_set_str(clr, "cmd", "clear_text");
        bench_tx_post_ignore(tx, "/api/cmd", clr);
        kag_json_free(clr);
        if (!sc) {
            kag_json_free(scenes);
            return bench_suite_fail(errbuf);
        }
        kag_json_obj_set(scenes, "say_bubble", sc);
    }

    /* Quick Controls HUD open */
    {
        kag_json_t *on = kag_json_object();
        kag_json_obj_set_bool(on, "hud", true);
        bench_tx_post_ignore(tx, "/api/settings", on);
        kag_json_free(on);

        kag_json_t *sc = bench_sample_render_steady(tx, settle_ms, n_samples, true,
                                                    errbuf, sizeof(errbuf));
        kag_json_t *off = kag_json_object();
        kag_json_obj_set_bool(off, "hud", false);
        bench_tx_post_ignore(tx, "/api/settings", off);
        kag_json_free(off);
        if (!sc) {
            kag_json_free(scenes);
            return bench_suite_fail(errbuf);
        }
        kag_json_obj_set(scenes, "hud_open", sc);
    }

    /* Optional M19+ Interactive Prompt Card */
    if (caps && caps->prompt) {
        kag_json_t *p = kag_json_object();
        kag_json_obj_set_str(p, "id", "bench_prompt");
        kag_json_obj_set_str(p, "title", "Benchmark Prompt");
        kag_json_obj_set_str(p, "body",
                             "UTF-8 card \xE2\x80\x94 98.6\xC2\xB0" "C \xE2\x9C\x93 \xF0\x9F\x9A\x80");
        kag_json_obj_set_int(p, "timeout_ms", 15000);
        kag_json_t *btns = kag_json_array();
        const char *const bspec[3][3] = {
            { "ok", "Approve", "primary" },
            { "later", "Later", "neutral" },
            { "no", "Cancel", "danger" },
        };
        for (int i = 0; i < 3; i++) {
            kag_json_t *bt = kag_json_object();
            kag_json_obj_set_str(bt, "id", bspec[i][0]);
            kag_json_obj_set_str(bt, "label", bspec[i][1]);
            kag_json_obj_set_str(bt, "style", bspec[i][2]);
            kag_json_arr_push(btns, bt);
        }
        kag_json_obj_set(p, "buttons", btns);

        int st = 0;
        kag_json_t *rep = NULL;
        int rc = bench_tx_http_json(tx, "POST", "/api/prompt", p, 0, &st, &rep, NULL, 0);
        kag_json_free(p);
        if (rc == 0 && st == 200 && kag_json_get_bool(rep, "ok", false)) {
            kag_json_free(rep);
            kag_json_t *sc = bench_sample_render_steady(tx, settle_ms, n_samples, true,
                                                        errbuf, sizeof(errbuf));
            kag_json_t *clr = kag_json_object();
            bench_tx_post_ignore(tx, "/api/prompt/clear", clr);
            kag_json_free(clr);
            if (!sc) {
                kag_json_free(scenes);
                return bench_suite_fail(errbuf);
            }
            kag_json_obj_set(scenes, "face_prompt", sc);
        } else {
            kag_json_free(rep);
            kag_json_t *sk = kag_json_object();
            kag_json_obj_set_bool(sk, "skipped", true);
            char rsn[96];
            snprintf(rsn, sizeof(rsn), "POST /api/prompt returned %d", st);
            kag_json_obj_set_str(sk, "reason", rsn);
            kag_json_obj_set(scenes, "face_prompt", sk);
        }
    } else {
        kag_json_t *sk = kag_json_object();
        kag_json_obj_set_bool(sk, "skipped", true);
        kag_json_obj_set_str(sk, "reason", "endpoint not present on running firmware");
        kag_json_obj_set(scenes, "face_prompt", sk);
    }

    /* Optional M20+ Native Widget Card */
    if (caps && caps->widget) {
        kag_json_t *w = kag_json_object();
        kag_json_obj_set_str(w, "kind", "progress");
        kag_json_obj_set_str(w, "title", "Benchmark Progress");
        kag_json_obj_set_str(w, "subtitle", "Native widget render \xE2\x80\x94 \xE2\x9C\x93");
        kag_json_obj_set_int(w, "value", 72);
        kag_json_obj_set_int(w, "ttl_ms", 15000);
        kag_json_t *items = kag_json_array();
        kag_json_t *it1 = kag_json_object();
        kag_json_obj_set_str(it1, "label", "Network");
        kag_json_obj_set_str(it1, "value", "OK");
        kag_json_obj_set_int(it1, "status", 2);
        kag_json_arr_push(items, it1);
        kag_json_t *it2 = kag_json_object();
        kag_json_obj_set_str(it2, "label", "Render");
        kag_json_obj_set_str(it2, "value", "Active");
        kag_json_obj_set_int(it2, "status", 1);
        kag_json_arr_push(items, it2);
        kag_json_obj_set(w, "items", items);

        int st = 0;
        kag_json_t *rep = NULL;
        int rc = bench_tx_http_json(tx, "POST", "/api/widget", w, 0, &st, &rep, NULL, 0);
        kag_json_free(w);
        if (rc == 0 && st == 200 && kag_json_get_bool(rep, "ok", false)) {
            kag_json_free(rep);
            kag_json_t *sc = bench_sample_render_steady(tx, settle_ms, n_samples, true,
                                                        errbuf, sizeof(errbuf));
            kag_json_t *clr = kag_json_object();
            bench_tx_post_ignore(tx, "/api/widget/clear", clr);
            kag_json_free(clr);
            if (!sc) {
                kag_json_free(scenes);
                return bench_suite_fail(errbuf);
            }
            kag_json_obj_set(scenes, "face_widget", sc);
        } else {
            kag_json_free(rep);
            kag_json_t *sk = kag_json_object();
            kag_json_obj_set_bool(sk, "skipped", true);
            char rsn[96];
            snprintf(rsn, sizeof(rsn), "POST /api/widget returned %d", st);
            kag_json_obj_set_str(sk, "reason", rsn);
            kag_json_obj_set(scenes, "face_widget", sk);
        }
    } else {
        kag_json_t *sk = kag_json_object();
        kag_json_obj_set_bool(sk, "skipped", true);
        kag_json_obj_set_str(sk, "reason", "endpoint not present on running firmware");
        kag_json_obj_set(scenes, "face_widget", sk);
    }

    /* Sleep verification + wake latency */
    bool sleep_zero_ok = false;
    {
        kag_json_t *sl = kag_json_object();
        kag_json_obj_set_bool(sl, "sleep", true);
        bench_tx_post_ignore(tx, "/api/settings", sl);
        kag_json_free(sl);
        bench_sleep_ms(550);

        kag_json_t *sleep_info = bench_tx_get_info(tx, errbuf, sizeof(errbuf));
        if (!sleep_info) {
            kag_json_free(scenes);
            return bench_suite_fail(errbuf);
        }
        bool is_sleeping = kag_json_get_bool(sleep_info, "sleeping", false);
        int64_t sfps = kag_json_get_int(sleep_info, "fps", -1);
        int64_t sdraw = kag_json_get_int(sleep_info, "draw_us", -1);
        int64_t sshow = kag_json_get_int(sleep_info, "show_us", -1);
        sleep_zero_ok = (is_sleeping && sfps == 0 && sdraw == 0 && sshow == 0);

        kag_json_t *wk = kag_json_object();
        kag_json_obj_set_bool(wk, "wake", true);
        double t_w0 = bench_now_s();
        int st_w = 0;
        kag_json_t *wresp = NULL;
        int wrc = bench_tx_http_json(tx, "POST", "/api/settings", wk, 0, &st_w, &wresp, errbuf, sizeof(errbuf));
        double wake_cmd_ms = (bench_now_s() - t_w0) * 1000.0;
        kag_json_free(wk);
        if (wrc != 0 || st_w != 200 || !kag_json_get_bool(wresp, "ok", false)) {
            kag_json_free(wresp);
            kag_json_free(sleep_info);
            kag_json_free(scenes);
            if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "wake failed (status=%d)", st_w);
            return bench_suite_fail(errbuf);
        }
        kag_json_free(wresp);

        kag_json_t *after_wake = bench_tx_get_info(tx, errbuf, sizeof(errbuf));
        double wake_total_ms = (bench_now_s() - t_w0) * 1000.0;
        if (!after_wake) {
            kag_json_free(sleep_info);
            kag_json_free(scenes);
            return bench_suite_fail(errbuf);
        }
        bool still_sleeping = kag_json_get_bool(after_wake, "sleeping", false);
        kag_json_free(after_wake);
        if (still_sleeping) {
            kag_json_free(sleep_info);
            kag_json_free(scenes);
            return bench_suite_fail("board remained sleeping after wake");
        }

        kag_json_t *ssc = kag_json_object();
        kag_json_obj_set_bool(ssc, "sleeping", is_sleeping);
        kag_json_obj_set_int(ssc, "fps", kag_json_get_int(sleep_info, "fps", 0));
        kag_json_obj_set_int(ssc, "shown", kag_json_get_int(sleep_info, "shown", 0));
        kag_json_obj_set_int(ssc, "draw_us", kag_json_get_int(sleep_info, "draw_us", 0));
        kag_json_obj_set_int(ssc, "max_draw_us", kag_json_get_int(sleep_info, "max_draw_us", 0));
        kag_json_obj_set_int(ssc, "show_us", kag_json_get_int(sleep_info, "show_us", 0));
        kag_json_obj_set_int(ssc, "free_internal_kb", kag_json_get_int(sleep_info, "free_internal_kb", 0));
        kag_json_obj_set_int(ssc, "free_psram_kb", kag_json_get_int(sleep_info, "free_psram_kb", 0));
        kag_json_obj_set_bool(ssc, "zero_render_ok", sleep_zero_ok);
        kag_json_obj_set_num(ssc, "wake_ms", bench_round_dec(wake_cmd_ms, 2));
        kag_json_obj_set_num(ssc, "wake_verify_ms", bench_round_dec(wake_total_ms, 2));
        kag_json_obj_set(scenes, "sleep", ssc);

        if (!sleep_zero_ok) {
            snprintf(errbuf, sizeof(errbuf),
                     "sleep did not halt rendering (sleeping=%s, fps=%" PRId64
                     ", draw_us=%" PRId64 ", show_us=%" PRId64 ")",
                     is_sleeping ? "true" : "false", sfps, sdraw, sshow);
        }
        kag_json_free(sleep_info);
    }

    bench_normalize_say_sprite(tx);
    {
        kag_json_t *m = kag_json_object();
        kag_json_obj_set_str(m, "cmd", "mood");
        kag_json_obj_set_str(m, "face", "neutral");
        bench_tx_post_ignore(tx, "/api/cmd", m);
        kag_json_free(m);
    }

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", sleep_zero_ok);
    kag_json_obj_set(res, "scenes", scenes);
    if (!sleep_zero_ok) {
        kag_json_obj_set_str(res, "error", errbuf);
    }
    return res;
}

/* ============================================================================
 * Suite 3: camera
 * ============================================================================ */

typedef struct {
    size_t bytes;
    bool   valid_jpeg;
    double t_s;
} bench_mjpeg_frame_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            signaled;
    bool            stop;
} bench_ev_t;

static void bench_ev_init(bench_ev_t *ev) {
    pthread_mutex_init(&ev->mu, NULL);
    pthread_cond_init(&ev->cv, NULL);
    ev->signaled = false;
    ev->stop = false;
}

static void bench_ev_destroy(bench_ev_t *ev) {
    pthread_cond_destroy(&ev->cv);
    pthread_mutex_destroy(&ev->mu);
}

static void bench_ev_signal(bench_ev_t *ev) {
    pthread_mutex_lock(&ev->mu);
    ev->signaled = true;
    pthread_cond_broadcast(&ev->cv);
    pthread_mutex_unlock(&ev->mu);
}

static void bench_ev_stop(bench_ev_t *ev) {
    pthread_mutex_lock(&ev->mu);
    ev->stop = true;
    ev->signaled = true;
    pthread_cond_broadcast(&ev->cv);
    pthread_mutex_unlock(&ev->mu);
}

static bool bench_ev_is_stopped(bench_ev_t *ev) {
    if (!ev) return false;
    pthread_mutex_lock(&ev->mu);
    bool s = ev->stop;
    pthread_mutex_unlock(&ev->mu);
    return s;
}

static bool bench_ev_wait_ms(bench_ev_t *ev, int timeout_ms) {
    struct timespec abs_ts;
    clock_gettime(CLOCK_REALTIME, &abs_ts);
    abs_ts.tv_sec += timeout_ms / 1000;
    abs_ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (abs_ts.tv_nsec >= 1000000000L) {
        abs_ts.tv_sec++;
        abs_ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&ev->mu);
    while (!ev->signaled && !ev->stop && !g_bench_stop) {
        int rc = pthread_cond_timedwait(&ev->cv, &ev->mu, &abs_ts);
        if (rc == ETIMEDOUT) break;
    }
    bool got = ev->signaled && !ev->stop;
    pthread_mutex_unlock(&ev->mu);
    return got;
}

static uint8_t *bench_find_crlf2(uint8_t *buf, size_t len) {
    if (len < 4) return NULL;
    for (size_t i = 0; i + 4 <= len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static int bench_mjpeg_recv_chunk(int fd, kag_buf_t *buf, int timeout_ms, bench_ev_t *stop_ev) {
    double deadline = bench_now_s() + (double)timeout_ms * 1e-3;
    while (!g_bench_stop && !bench_ev_is_stopped(stop_ev)) {
        double rem = deadline - bench_now_s();
        if (rem <= 0.0) return KAG_NET_TIMEOUT;
        int wait_ms = (int)(rem * 1000.0);
        if (wait_ms > 100) wait_ms = 100;
        if (wait_ms < 1) wait_ms = 1;
        struct pollfd pf;
        pf.fd = fd;
        pf.events = POLLIN;
        int pr = poll(&pf, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return KAG_NET_ERR;
        }
        if (pr == 0) continue;
        uint8_t tmp[8192];
        ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
        if (r == 0) return KAG_NET_CLOSED;
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return KAG_NET_ERR;
        }
        if (kag_buf_append(buf, tmp, (size_t)r) != 0) return KAG_NET_ERR;
        return (int)r;
    }
    return KAG_NET_CLOSED;
}

static int bench_read_mjpeg_frames(const char *ip, uint16_t port, const char *token,
                                   int max_frames, int timeout_ms,
                                   bench_ev_t *stop_ev, bench_ev_t *first_frame_ev,
                                   bench_mjpeg_frame_t *frames_out, int *count_out,
                                   char *errbuf, size_t err_cap) {
    *count_out = 0;
    int fd = kag_tcp_connect(ip, port, timeout_ms);
    if (fd < 0) {
        bench_set_err(errbuf, err_cap, "MJPEG connect failed");
        return -1;
    }
    double t_req = bench_now_s();

    char req[2048];
    if (token && token[0]) {
        char *enc = kag_url_encode(token);
        snprintf(req, sizeof(req),
                 "GET /stream?token=%s HTTP/1.1\r\n"
                 "Host: %s:%u\r\n"
                 "Authorization: Bearer %s\r\n"
                 "Connection: close\r\n\r\n",
                 enc ? enc : token, ip, (unsigned int)port, token);
        free(enc);
    } else {
        snprintf(req, sizeof(req),
                 "GET /stream HTTP/1.1\r\n"
                 "Host: %s:%u\r\n"
                 "Connection: close\r\n\r\n",
                 ip, (unsigned int)port);
    }

    if (kag_tcp_send_all(fd, req, strlen(req)) != KAG_NET_OK) {
        close(fd);
        bench_set_err(errbuf, err_cap, "MJPEG send failed");
        return -1;
    }

    kag_buf_t buf;
    kag_buf_init(&buf);
    int rc = 0;

    uint8_t *hdr_end = NULL;
    while ((hdr_end = bench_find_crlf2(buf.data, buf.len)) == NULL) {
        if (buf.len > 16384) {
            bench_set_err(errbuf, err_cap, "MJPEG headers too large");
            rc = -1;
            break;
        }
        int rr = bench_mjpeg_recv_chunk(fd, &buf, timeout_ms, stop_ev);
        if (rr < 0) {
            bench_set_err(errbuf, err_cap, "MJPEG closed during headers");
            rc = -1;
            break;
        }
    }

    if (rc == 0) {
        size_t hlen = (size_t)(hdr_end - buf.data);
        char *hstr = (char *)malloc(hlen + 1);
        if (!hstr) {
            rc = -1;
        } else {
            memcpy(hstr, buf.data, hlen);
            hstr[hlen] = '\0';
            kag_buf_consume(&buf, hlen + 4);
            char *eol = strstr(hstr, "\r\n");
            if (eol) *eol = '\0';
            if (!strstr(hstr, "200")) {
                bench_set_err(errbuf, err_cap, "MJPEG rejected: %s", hstr);
                rc = -1;
            }
            free(hstr);
        }
    }

    while (rc == 0 && *count_out < max_frames) {
        if (g_bench_stop || bench_ev_is_stopped(stop_ev)) break;
        uint8_t *pend = NULL;
        while ((pend = bench_find_crlf2(buf.data, buf.len)) == NULL) {
            if (g_bench_stop || bench_ev_is_stopped(stop_ev)) break;
            int rr = bench_mjpeg_recv_chunk(fd, &buf, timeout_ms, stop_ev);
            if (rr == KAG_NET_CLOSED) {
                goto done;
            }
            if (rr < 0) {
                if (bench_ev_is_stopped(stop_ev)) goto done;
                bench_set_err(errbuf, err_cap, "MJPEG part header recv failed");
                rc = -1;
                goto done;
            }
        }
        if (g_bench_stop || bench_ev_is_stopped(stop_ev) || !pend) break;

        size_t phlen = (size_t)(pend - buf.data);
        char *ph = (char *)malloc(phlen + 1);
        if (!ph) {
            rc = -1;
            break;
        }
        memcpy(ph, buf.data, phlen);
        ph[phlen] = '\0';
        kag_buf_consume(&buf, phlen + 4);

        size_t clen = 0;
        char *savep = NULL;
        for (char *ln = strtok_r(ph, "\r\n", &savep); ln; ln = strtok_r(NULL, "\r\n", &savep)) {
            if (bench_str_starts_ci(ln, "content-length:")) {
                const char *v = ln + strlen("content-length:");
                while (*v == ' ' || *v == '\t') v++;
                clen = (size_t)strtoull(v, NULL, 10);
                break;
            }
        }
        free(ph);
        if (clen == 0 || clen > 4u * 1024u * 1024u) continue;

        while (buf.len < clen) {
            int rr = bench_mjpeg_recv_chunk(fd, &buf, timeout_ms, stop_ev);
            if (rr == KAG_NET_CLOSED) goto done;
            if (rr < 0) {
                if (bench_ev_is_stopped(stop_ev)) goto done;
                bench_set_err(errbuf, err_cap, "MJPEG frame body recv failed");
                rc = -1;
                goto done;
            }
        }
        int idx = *count_out;
        frames_out[idx].bytes = clen;
        frames_out[idx].valid_jpeg = kag_is_valid_jpeg(buf.data, clen);
        frames_out[idx].t_s = bench_now_s() - t_req;
        kag_buf_consume(&buf, clen);
        (*count_out)++;
        if (first_frame_ev && *count_out == 1) {
            bench_ev_signal(first_frame_ev);
        }
    }

done:
    kag_buf_free(&buf);
    close(fd);
    return rc;
}

static bool bench_wait_camera_idle(const bench_tx_t *tx, double timeout_s,
                                   bool wait_psram_settle, bool has_target_psram,
                                   int64_t target_psram_kb) {
    double deadline = bench_now_s() + timeout_s;
    bool idle_seen = false;
    while (bench_now_s() < deadline && !g_bench_stop) {
        kag_json_t *info = bench_tx_get_info(tx, NULL, 0);
        if (info) {
            kag_json_t *vis = kag_json_get(info, "vision");
            kag_json_t *cons = vis ? kag_json_get(vis, "consumers") : NULL;
            kag_json_t *priv = kag_json_get(info, "privacy");
            bool priv_cam = priv ? kag_json_get_bool(priv, "camera", false) : false;
            int64_t total_c = 0;
            if (cons) {
                total_c += kag_json_get_int(cons, "mirror", 0);
                total_c += kag_json_get_int(cons, "mjpeg", 0);
                total_c += kag_json_get_int(cons, "snapshot", 0);
                total_c += kag_json_get_int(cons, "vision", 0);
            }
            kag_json_free(info);
            if (total_c == 0 && !priv_cam) {
                idle_seen = true;
                break;
            }
        }
        bench_sleep_ms(150);
    }
    if (!idle_seen) return false;
    if (!wait_psram_settle) return true;

    int64_t prev_kb = -1;
    int stable_hits = 0;
    while (bench_now_s() < deadline && !g_bench_stop) {
        bench_sleep_ms(250);
        bench_mem_t mem;
        if (bench_tx_get_mem(tx, &mem, NULL, 0) != 0) continue;
        if (has_target_psram && (target_psram_kb - mem.free_psram_kb) <= 64) {
            return true;
        }
        if (prev_kb >= 0 && llabs(mem.free_psram_kb - prev_kb) <= 4) {
            stable_hits++;
            if (stable_hits >= 2) return true;
        } else {
            stable_hits = 0;
        }
        prev_kb = mem.free_psram_kb;
    }
    return true;
}

typedef struct {
    const bench_tx_t *tx;
    int               conc_info_n;
    bench_ev_t       *frame1_ev;
    double            latencies[16];
    int               lat_count;
    char              errors[16][160];
    int               err_count;
} bench_conc_info_ctx_t;

static void *bench_conc_info_worker(void *arg) {
    bench_conc_info_ctx_t *ctx = (bench_conc_info_ctx_t *)arg;
    if (!bench_ev_wait_ms(ctx->frame1_ev, 8000)) {
        if (!bench_ev_is_stopped(ctx->frame1_ev) && ctx->err_count < 16) {
            snprintf(ctx->errors[ctx->err_count++], sizeof(ctx->errors[0]),
                     "timed out waiting for first MJPEG frame");
        }
        return NULL;
    }
    for (int i = 0; i < ctx->conc_info_n; i++) {
        if (bench_ev_is_stopped(ctx->frame1_ev) || g_bench_stop) break;
        double ti = bench_now_s();
        int st = 0;
        kag_json_t *d = NULL;
        char ebuf[128] = { 0 };
        if (bench_tx_http_json(ctx->tx, "GET", "/api/info", NULL, 10000,
                               &st, &d, ebuf, sizeof(ebuf)) != 0) {
            if (ctx->err_count < 16) {
                snprintf(ctx->errors[ctx->err_count++], sizeof(ctx->errors[0]), "%s", ebuf);
            }
        } else if (st != 200 || !kag_json_get_bool(d, "ok", false)) {
            if (ctx->err_count < 16) {
                snprintf(ctx->errors[ctx->err_count++], sizeof(ctx->errors[0]), "status=%d", st);
            }
        } else if (ctx->lat_count < 16) {
            ctx->latencies[ctx->lat_count++] = (bench_now_s() - ti) * 1000.0;
        }
        kag_json_free(d);
    }
    return NULL;
}

typedef struct {
    const bench_tx_t   *tx;
    bench_ev_t         *stop_ev;
    bench_ev_t         *first_ev;
    bench_mjpeg_frame_t frames[24];
    int                 frame_count;
    char                errbuf[256];
} bench_multi_mjpeg_ctx_t;

static void *bench_multi_mjpeg_worker(void *arg) {
    bench_multi_mjpeg_ctx_t *ctx = (bench_multi_mjpeg_ctx_t *)arg;
    (void)bench_read_mjpeg_frames(ctx->tx->ip, ctx->tx->stream_port, ctx->tx->token,
                                  20, 1000, ctx->stop_ev, ctx->first_ev,
                                  ctx->frames, &ctx->frame_count,
                                  ctx->errbuf, sizeof(ctx->errbuf));
    return NULL;
}

static kag_json_t *bench_camera(const bench_tx_t *tx, bool quick, bool quiet) {
    int mjpeg_frames_n = quick ? 3 : 5;
    int conc_info_n    = quick ? 3 : 5;
    if (!quiet) {
        printf("[camera] cold snapshot, screenshot, MJPEG x%d + concurrent info, 4-consumer hub\n",
               mjpeg_frames_n);
    }

    char errbuf[256] = { 0 };
    {
        kag_json_t *off = kag_json_object();
        kag_json_obj_set_bool(off, "enabled", false);
        bench_tx_post_ignore(tx, "/api/mirror", off);
        bench_tx_post_ignore(tx, "/api/vision", off);
        kag_json_free(off);
    }
    bench_wait_camera_idle(tx, 4.5, false, false, 0);
    bench_warm_wifi(tx);

    bench_mem_t mem_before;
    if (bench_tx_get_mem(tx, &mem_before, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }

    /* 1. Cold GET /api/snapshot */
    double t0 = bench_now_s();
    kag_http_resp_t snap_resp;
    if (bench_tx_http_request(tx, "GET", "/api/snapshot", NULL, 0, NULL, 20000, &snap_resp) != 0) {
        snprintf(errbuf, sizeof(errbuf), "cold snapshot error: %.192s", snap_resp.err);
        kag_http_resp_free(&snap_resp);
        return bench_suite_fail(errbuf);
    }
    double cold_snap_ms = (bench_now_s() - t0) * 1000.0;
    size_t cold_snap_bytes = snap_resp.body_len;
    bool cold_ok = (snap_resp.status == 200 && kag_is_valid_jpeg(snap_resp.body, snap_resp.body_len));
    int cold_status = snap_resp.status;
    kag_http_resp_free(&snap_resp);
    if (!cold_ok) {
        snprintf(errbuf, sizeof(errbuf), "cold snapshot failed: status=%d len=%zu",
                 cold_status, cold_snap_bytes);
        return bench_suite_fail(errbuf);
    }
    bench_wait_camera_idle(tx, 4.5, false, false, 0);

    /* 2. GET /api/screenshot */
    t0 = bench_now_s();
    kag_http_resp_t shot_resp;
    if (bench_tx_http_request(tx, "GET", "/api/screenshot", NULL, 0, NULL, 15000, &shot_resp) != 0) {
        snprintf(errbuf, sizeof(errbuf), "screenshot error: %.192s", shot_resp.err);
        kag_http_resp_free(&shot_resp);
        return bench_suite_fail(errbuf);
    }
    double screenshot_ms = (bench_now_s() - t0) * 1000.0;
    size_t screenshot_bytes = shot_resp.body_len;
    bool shot_ok = (shot_resp.status == 200 && kag_is_valid_jpeg(shot_resp.body, shot_resp.body_len));
    int shot_status = shot_resp.status;
    kag_http_resp_free(&shot_resp);
    if (!shot_ok) {
        snprintf(errbuf, sizeof(errbuf), "screenshot failed: status=%d len=%zu",
                 shot_status, screenshot_bytes);
        return bench_suite_fail(errbuf);
    }

    /* 3. :81/stream MJPEG + concurrent :80 /api/info */
    bench_ev_t frame1_ev;
    bench_ev_init(&frame1_ev);
    bench_conc_info_ctx_t cctx;
    memset(&cctx, 0, sizeof(cctx));
    cctx.tx = tx;
    cctx.conc_info_n = conc_info_n;
    cctx.frame1_ev = &frame1_ev;

    pthread_t cthread;
    bool cthread_started = (pthread_create(&cthread, NULL, bench_conc_info_worker, &cctx) == 0);

    bench_mjpeg_frame_t mjpeg_frames[16];
    int mjpeg_count = 0;
    int mj_rc = bench_read_mjpeg_frames(tx->ip, tx->stream_port, tx->token,
                                        mjpeg_frames_n, 15000, NULL, &frame1_ev,
                                        mjpeg_frames, &mjpeg_count,
                                        errbuf, sizeof(errbuf));
    if (mj_rc != 0) {
        bench_ev_stop(&frame1_ev);
        if (cthread_started) pthread_join(cthread, NULL);
        bench_ev_destroy(&frame1_ev);
        return bench_suite_fail(errbuf);
    }
    bench_ev_signal(&frame1_ev);
    if (cthread_started) pthread_join(cthread, NULL);
    bench_ev_destroy(&frame1_ev);

    if (mjpeg_count < 2) {
        snprintf(errbuf, sizeof(errbuf), "MJPEG returned too few frames: %d", mjpeg_count);
        return bench_suite_fail(errbuf);
    }
    bool all_valid_jpeg = true;
    double sum_bytes = 0.0;
    for (int i = 0; i < mjpeg_count; i++) {
        if (!mjpeg_frames[i].valid_jpeg) all_valid_jpeg = false;
        sum_bytes += (double)mjpeg_frames[i].bytes;
    }
    double dt_stream = mjpeg_frames[mjpeg_count - 1].t_s - mjpeg_frames[0].t_s;
    if (dt_stream < 0.001) dt_stream = 0.001;
    double mjpeg_fps = (double)(mjpeg_count - 1) / dt_stream;

    bench_wait_camera_idle(tx, 4.5, true, true, mem_before.free_psram_kb);

    /* 4. Simultaneous 4-consumer hub test */
    bench_mem_t mem_multi_before;
    if (bench_tx_get_mem(tx, &mem_multi_before, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }

    bench_ev_t multi_stop, multi_first;
    bench_ev_init(&multi_stop);
    bench_ev_init(&multi_first);
    bench_multi_mjpeg_ctx_t mctx;
    memset(&mctx, 0, sizeof(mctx));
    mctx.tx = tx;
    mctx.stop_ev = &multi_stop;
    mctx.first_ev = &multi_first;

    pthread_t mthread;
    bool mthread_started = false;
    bool multi_failed = false;
    double warm_snap_ms = 0.0;
    size_t warm_snap_bytes = 0;
    bool privacy_cam_ok = false;
    int64_t peak_psram_kb = mem_multi_before.free_psram_kb;
    kag_json_t *consumers_peak = kag_json_object();

    {
        kag_json_t *bm = kag_json_object();
        kag_json_obj_set_bool(bm, "enabled", true);
        kag_json_t *rm = bench_tx_require_json_ok(tx, "POST", "/api/mirror", bm, "mirror start",
                                                  0, errbuf, sizeof(errbuf));
        kag_json_free(bm);
        if (!rm) {
            multi_failed = true;
        } else {
            kag_json_free(rm);
            kag_json_t *bv = kag_json_object();
            kag_json_obj_set_bool(bv, "enabled", true);
            kag_json_obj_set_bool(bv, "eye_contact", true);
            kag_json_t *rv = bench_tx_require_json_ok(tx, "POST", "/api/vision", bv, "vision start",
                                                      0, errbuf, sizeof(errbuf));
            kag_json_free(bv);
            if (!rv) {
                multi_failed = true;
            } else {
                kag_json_free(rv);
                mthread_started = (pthread_create(&mthread, NULL, bench_multi_mjpeg_worker, &mctx) == 0);
                if (!mthread_started || !bench_ev_wait_ms(&multi_first, 8000)) {
                    snprintf(errbuf, sizeof(errbuf), "concurrent MJPEG did not yield frame (%.192s)", mctx.errbuf);
                    multi_failed = true;
                } else {
                    kag_json_t *mid_info = bench_tx_get_info(tx, errbuf, sizeof(errbuf));
                    if (!mid_info) {
                        multi_failed = true;
                    } else {
                        kag_json_t *priv = kag_json_get(mid_info, "privacy");
                        privacy_cam_ok = priv ? kag_json_get_bool(priv, "camera", false) : false;
                        kag_json_t *vis = kag_json_get(mid_info, "vision");
                        kag_json_t *cp = vis ? kag_json_get(vis, "consumers") : NULL;
                        if (kag_json_is_object(cp)) {
                            kag_json_free(consumers_peak);
                            consumers_peak = kag_json_clone(cp);
                        }
                        peak_psram_kb = kag_json_get_int(mid_info, "free_psram_kb", peak_psram_kb);
                        kag_json_free(mid_info);

                        double tw0 = bench_now_s();
                        kag_http_resp_t wresp;
                        if (bench_tx_http_request(tx, "GET", "/api/snapshot", NULL, 0,
                                                  NULL, 15000, &wresp) != 0) {
                            snprintf(errbuf, sizeof(errbuf), "warm snapshot error: %.192s", wresp.err);
                            kag_http_resp_free(&wresp);
                            multi_failed = true;
                        } else {
                            warm_snap_ms = (bench_now_s() - tw0) * 1000.0;
                            warm_snap_bytes = wresp.body_len;
                            if (wresp.status != 200 || !kag_is_valid_jpeg(wresp.body, wresp.body_len)) {
                                snprintf(errbuf, sizeof(errbuf),
                                         "warm snapshot failed under 4-consumer load: status=%d len=%zu",
                                         wresp.status, warm_snap_bytes);
                                multi_failed = true;
                            }
                            kag_http_resp_free(&wresp);
                        }
                    }
                }
            }
        }
    }

    /* Always tear down 4-consumer load */
    bench_ev_stop(&multi_stop);
    if (mthread_started) pthread_join(mthread, NULL);
    bench_ev_destroy(&multi_stop);
    bench_ev_destroy(&multi_first);
    {
        kag_json_t *off = kag_json_object();
        kag_json_obj_set_bool(off, "enabled", false);
        bench_tx_post_ignore(tx, "/api/vision", off);
        bench_tx_post_ignore(tx, "/api/mirror", off);
        kag_json_free(off);
    }
    bench_wait_camera_idle(tx, 4.5, true, true, mem_before.free_psram_kb);

    if (multi_failed) {
        kag_json_free(consumers_peak);
        return bench_suite_fail(errbuf);
    }

    bench_mem_t mem_after;
    if (bench_tx_get_mem(tx, &mem_after, errbuf, sizeof(errbuf)) != 0) {
        kag_json_free(consumers_peak);
        return bench_suite_fail(errbuf);
    }

    if (cctx.lat_count < conc_info_n && cctx.err_count < 16) {
        snprintf(cctx.errors[cctx.err_count++], sizeof(cctx.errors[0]),
                 "concurrent /api/info collected %d/%d samples", cctx.lat_count, conc_info_n);
    }

    bool cam_ok = (cthread_started && cctx.err_count == 0 && cctx.lat_count >= conc_info_n &&
                   all_valid_jpeg && privacy_cam_ok);

    kag_json_t *cerr_arr = kag_json_array();
    for (int i = 0; i < cctx.err_count; i++) {
        kag_json_arr_push(cerr_arr, kag_json_string(cctx.errors[i]));
    }

    kag_json_t *mj_obj = kag_json_object();
    kag_json_obj_set_int(mj_obj, "frames", mjpeg_count);
    kag_json_obj_set_num(mj_obj, "first_frame_ms", bench_round_dec(mjpeg_frames[0].t_s * 1000.0, 2));
    kag_json_obj_set_num(mj_obj, "fps", bench_round_dec(mjpeg_fps, 2));
    kag_json_obj_set_int(mj_obj, "avg_frame_bytes", (int64_t)llround(sum_bytes / (double)mjpeg_count));
    kag_json_obj_set_bool(mj_obj, "all_valid_jpeg", all_valid_jpeg);
    kag_json_obj_set_int(mj_obj, "expected_concurrent_samples", conc_info_n);
    kag_json_obj_set_bool(mj_obj, "concurrent_worker_finished", cthread_started);
    kag_json_obj_set(mj_obj, "concurrent_info", bench_summarize_samples_ms(cctx.latencies, (size_t)cctx.lat_count));
    kag_json_obj_set(mj_obj, "concurrent_errors", cerr_arr);

    kag_json_t *mc_obj = kag_json_object();
    kag_json_obj_set_num(mc_obj, "warm_snapshot_ms", bench_round_dec(warm_snap_ms, 2));
    kag_json_obj_set_int(mc_obj, "warm_snapshot_bytes", (int64_t)warm_snap_bytes);
    kag_json_obj_set_int(mc_obj, "mjpeg_frames", mctx.frame_count);
    kag_json_obj_set_bool(mc_obj, "privacy_cam_badge", privacy_cam_ok);
    kag_json_obj_set(mc_obj, "consumers_peak", consumers_peak);
    kag_json_obj_set_int(mc_obj, "peak_free_psram_kb", peak_psram_kb);
    kag_json_obj_set_int(mc_obj, "psram_delta_kb", mem_after.free_psram_kb - mem_multi_before.free_psram_kb);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", cam_ok);
    kag_json_obj_set_num(res, "cold_snapshot_ms", bench_round_dec(cold_snap_ms, 2));
    kag_json_obj_set_int(res, "cold_snapshot_bytes", (int64_t)cold_snap_bytes);
    kag_json_obj_set_num(res, "screenshot_ms", bench_round_dec(screenshot_ms, 2));
    kag_json_obj_set_int(res, "screenshot_bytes", (int64_t)screenshot_bytes);
    kag_json_obj_set(res, "mjpeg", mj_obj);
    kag_json_obj_set(res, "multi_consumer", mc_obj);
    kag_json_obj_set_int(res, "psram_delta_kb", mem_after.free_psram_kb - mem_before.free_psram_kb);
    kag_json_obj_set_int(res, "internal_delta_kb", mem_after.free_internal_kb - mem_before.free_internal_kb);
    if (!cam_ok) {
        bench_sb_t esb;
        bench_sb_init(&esb);
        if (!cthread_started) bench_sb_puts(&esb, "concurrent /api/info worker incomplete");
        if (cctx.lat_count < conc_info_n) {
            bench_sb_printf(&esb, "%sconcurrent /api/info samples %d < %d",
                            esb.len ? "; " : "", cctx.lat_count, conc_info_n);
        }
        if (cctx.err_count > 0) {
            bench_sb_printf(&esb, "%sconcurrent errors: %s", esb.len ? "; " : "", cctx.errors[0]);
        }
        if (!all_valid_jpeg) {
            bench_sb_printf(&esb, "%sMJPEG stream contained invalid JPEG frame(s)", esb.len ? "; " : "");
        }
        if (!privacy_cam_ok) {
            bench_sb_printf(&esb, "%sprivacy CAM badge not active during 4-consumer test", esb.len ? "; " : "");
        }
        kag_json_obj_set_str(res, "error", esb.data ? esb.data : "camera check failed");
        bench_sb_free(&esb);
    }
    return res;
}

/* ============================================================================
 * Suite 4: voice (STRICTLY MUTED volume=0, sound=false!)
 * ============================================================================ */

typedef struct {
    kag_ws_t       *ws;
    int             voice_seconds;
    uint16_t        gen;
    pthread_mutex_t mu;
    bool            stop;
    int             down_frames;
    int             disconnects;
    bool            barge_sent;
    double          barge_sent_at;
    char            errors[8][160];
    int             err_count;
} bench_voice_tx_ctx_t;

static void bench_voice_add_err(bench_voice_tx_ctx_t *ctx, const char *msg) {
    pthread_mutex_lock(&ctx->mu);
    if (ctx->err_count < 8) {
        snprintf(ctx->errors[ctx->err_count++], sizeof(ctx->errors[0]), "%s", msg);
    }
    pthread_mutex_unlock(&ctx->mu);
}

static void *bench_voice_tx_thread(void *arg) {
    bench_voice_tx_ctx_t *ctx = (bench_voice_tx_ctx_t *)arg;
    uint8_t silent_pcm[KAG_VOICE_FRAME_BYTES];
    memset(silent_pcm, 0, sizeof(silent_pcm));

    double barge_at_s = (double)ctx->voice_seconds * 0.35;
    if (barge_at_s < 1.0) barge_at_s = 1.0;
    if (barge_at_s > 2.0) barge_at_s = 2.0;

    bool barge_triggered = false;
    uint16_t cur_gen = ctx->gen;
    uint16_t seq = 0;
    int paced_frames = 0;
    double t0_tx = bench_now_s();

    while (!g_bench_stop) {
        pthread_mutex_lock(&ctx->mu);
        bool stopping = ctx->stop;
        pthread_mutex_unlock(&ctx->mu);
        if (stopping) break;

        double elapsed = bench_now_s() - t0_tx;
        if (elapsed >= (double)ctx->voice_seconds) {
            pthread_mutex_lock(&ctx->mu);
            ctx->stop = true;
            pthread_mutex_unlock(&ctx->mu);
            break;
        }

        if (!barge_triggered && elapsed >= barge_at_s) {
            barge_triggered = true;
            uint16_t old_gen = cur_gen;
            uint16_t new_gen = (uint16_t)((old_gen + 1u) & 0xFFFFu);
            if (new_gen == 0) new_gen = 1;

            char bi_msg[64];
            snprintf(bi_msg, sizeof(bi_msg), "{\"type\":\"barge_in\",\"gen\":%u}",
                     (unsigned int)new_gen);

            pthread_mutex_lock(&ctx->mu);
            ctx->barge_sent = true;
            ctx->barge_sent_at = bench_now_s();
            pthread_mutex_unlock(&ctx->mu);

            if (kag_ws_send_text(ctx->ws, bi_msg, strlen(bi_msg)) != KAG_NET_OK) {
                pthread_mutex_lock(&ctx->mu);
                ctx->disconnects++;
                ctx->stop = true;
                pthread_mutex_unlock(&ctx->mu);
                bench_voice_add_err(ctx, "barge_in tx failed");
                break;
            }
            /* Send 5 stale-generation packets immediately to verify stale_dropped >= 5. */
            bool stale_err = false;
            for (int k = 0; k < 5; k++) {
                uint8_t *spkt = NULL;
                size_t slen = 0;
                uint32_t ts_ms = (uint32_t)((bench_now_s() - t0_tx) * 1000.0);
                if (kag_vcva_pack(silent_pcm, sizeof(silent_pcm), old_gen, seq, ts_ms, 0,
                                  &spkt, &slen) != 0) {
                    stale_err = true;
                    break;
                }
                seq = (uint16_t)((seq + 1u) & 0xFFFFu);
                int sr = kag_ws_send_binary(ctx->ws, spkt, slen);
                free(spkt);
                if (sr != KAG_NET_OK) {
                    stale_err = true;
                    break;
                }
                pthread_mutex_lock(&ctx->mu);
                ctx->down_frames++;
                pthread_mutex_unlock(&ctx->mu);
            }
            if (stale_err) {
                pthread_mutex_lock(&ctx->mu);
                ctx->disconnects++;
                ctx->stop = true;
                pthread_mutex_unlock(&ctx->mu);
                bench_voice_add_err(ctx, "barge_in stale tx failed");
                break;
            }
            cur_gen = new_gen;
        }

        uint8_t *pkt = NULL;
        size_t plen = 0;
        uint32_t ts_ms = (uint32_t)((bench_now_s() - t0_tx) * 1000.0);
        if (kag_vcva_pack(silent_pcm, sizeof(silent_pcm), cur_gen, seq, ts_ms, 0,
                          &pkt, &plen) != 0) {
            bench_voice_add_err(ctx, "vcva pack failed");
            break;
        }
        seq = (uint16_t)((seq + 1u) & 0xFFFFu);
        int sr = kag_ws_send_binary(ctx->ws, pkt, plen);
        free(pkt);
        if (sr != KAG_NET_OK) {
            pthread_mutex_lock(&ctx->mu);
            ctx->disconnects++;
            ctx->stop = true;
            pthread_mutex_unlock(&ctx->mu);
            bench_voice_add_err(ctx, "tx send_binary failed");
            break;
        }
        pthread_mutex_lock(&ctx->mu);
        ctx->down_frames++;
        pthread_mutex_unlock(&ctx->mu);
        paced_frames++;

        double target = t0_tx + (double)paced_frames * 0.020;
        double rem = target - bench_now_s();
        if (rem > 0.0) {
            struct timespec req;
            req.tv_sec = (time_t)rem;
            req.tv_nsec = (long)((rem - (double)req.tv_sec) * 1e9);
            (void)nanosleep(&req, NULL);
        }
    }
    return NULL;
}

static void bench_decode_pcm16_le(const uint8_t *src, int16_t *dst, size_t n_samples) {
    for (size_t i = 0; i < n_samples; i++) {
        uint16_t u = (uint16_t)((uint16_t)src[i * 2] | ((uint16_t)src[i * 2 + 1] << 8));
        dst[i] = (int16_t)u;
    }
}

/* Synthetic NLMS AEC ERLE verification using kag_nlms_aec_t (for dry-run & tests). */
static double bench_nlms_aec_self_test_erle_db(void) {
    kag_nlms_aec_t aec;
    kag_nlms_aec_init(&aec, 128, 0.35, 1e6);

    const int n_frames = 50;
    const int delay = 12;
    int16_t ref_hist[KAG_VOICE_FRAME_SAMPLES + 32];
    memset(ref_hist, 0, sizeof(ref_hist));

    uint32_t rng = 0x12345678u;
    double in_energy = 0.0;
    double out_energy = 0.0;

    for (int f = 0; f < n_frames; f++) {
        int16_t ref[KAG_VOICE_FRAME_SAMPLES];
        int16_t mic[KAG_VOICE_FRAME_SAMPLES];
        int16_t out[KAG_VOICE_FRAME_SAMPLES];

        memmove(ref_hist, ref_hist + KAG_VOICE_FRAME_SAMPLES, 32 * sizeof(int16_t));
        for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
            /* Deterministic broadband far-end excitation */
            rng = rng * 1664525u + 1013904223u;
            double s = ((double)((int32_t)(rng >> 16) - 32768) / 32768.0) * 6000.0;
            ref[i] = (int16_t)llround(s);
            ref_hist[32 + i] = ref[i];
            /* Simulated acoustic echo: 0.45 * ref[n - delay] + 0.15 * ref[n - delay - 3] */
            double echo = 0.45 * (double)ref_hist[32 + i - delay] +
                          0.15 * (double)ref_hist[32 + i - delay - 3];
            mic[i] = (int16_t)llround(echo);
        }

        kag_nlms_aec_process(&aec, mic, ref, KAG_VOICE_FRAME_SAMPLES, true, out);

        /* Measure steady-state ERLE over the final 20 frames */
        if (f >= n_frames - 20) {
            for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
                double mv = (double)mic[i];
                double ov = (double)out[i];
                in_energy += mv * mv;
                out_energy += ov * ov;
            }
        }
    }
    if (in_energy <= 1.0) return 0.0;
    return bench_round_dec(10.0 * log10(in_energy / (out_energy > 1.0 ? out_energy : 1.0)), 2);
}

static kag_json_t *bench_voice(const bench_tx_t *tx, int voice_seconds, bool quiet) {
    if (voice_seconds < 2) voice_seconds = 2;
    if (!quiet) {
        printf("[voice] MUTED (volume=0, sound=False): mic, PTT, speak/stop, duplex :%u (%ds)\n",
               (unsigned int)tx->voice_port, voice_seconds);
    }

    char errbuf[256] = { 0 };

    /* HARD SAFETY GATE: ALWAYS force volume=0, sound=false and verify BEFORE ANY audio call! */
    {
        kag_json_t *mute = kag_json_object();
        kag_json_obj_set_int(mute, "volume", 0);
        kag_json_obj_set_bool(mute, "sound", false);
        kag_json_t *sr = bench_tx_require_json_ok(tx, "POST", "/api/settings", mute,
                                                  "mute before voice", 0, errbuf, sizeof(errbuf));
        kag_json_free(mute);
        if (!sr) return bench_suite_fail(errbuf);
        kag_json_free(sr);

        kag_json_t *vr = bench_tx_require_json_ok(tx, "GET", "/api/settings", NULL,
                                                  "verify mute before voice", 0, errbuf, sizeof(errbuf));
        if (!vr) return bench_suite_fail(errbuf);
        int64_t vol = kag_json_get_int(vr, "volume", -1);
        bool snd = kag_json_get_bool(vr, "sound", true);
        kag_json_free(vr);
        if (vol != 0 || snd) {
            snprintf(errbuf, sizeof(errbuf),
                     "SAFETY ABORT: board did not confirm muted state (volume=%" PRId64 ", sound=%s)",
                     vol, snd ? "true" : "false");
            return bench_suite_fail(errbuf);
        }
    }

    bench_mem_t mem_before;
    if (bench_tx_get_mem(tx, &mem_before, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }

    /* 1. GET /api/mic?ms=300 */
    double t0 = bench_now_s();
    kag_http_resp_t mic_resp;
    if (bench_tx_http_request(tx, "GET", "/api/mic?ms=300", NULL, 0, NULL, 15000, &mic_resp) != 0) {
        snprintf(errbuf, sizeof(errbuf), "GET /api/mic?ms=300 error: %.192s", mic_resp.err);
        kag_http_resp_free(&mic_resp);
        return bench_suite_fail(errbuf);
    }
    double mic_300_ms = (bench_now_s() - t0) * 1000.0;
    size_t mic_300_bytes = mic_resp.body_len;
    bool mic_ok = (mic_resp.status == 200 && kag_is_valid_wav(mic_resp.body, mic_resp.body_len));
    int mic_st = mic_resp.status;
    kag_http_resp_free(&mic_resp);
    if (!mic_ok) {
        snprintf(errbuf, sizeof(errbuf), "GET /api/mic?ms=300 failed: status=%d bytes=%zu",
                 mic_st, mic_300_bytes);
        return bench_suite_fail(errbuf);
    }

    /* 2. PTT /api/mic/start -> 300ms -> /api/mic/stop */
    double t_ps = bench_now_s();
    kag_json_t *empty_obj = kag_json_object();
    kag_json_t *ps_r = bench_tx_require_json_ok(tx, "POST", "/api/mic/start?max_ms=3000",
                                                empty_obj, "POST /api/mic/start", 0, errbuf, sizeof(errbuf));
    double ptt_start_ms = (bench_now_s() - t_ps) * 1000.0;
    kag_json_free(empty_obj);
    if (!ps_r) return bench_suite_fail(errbuf);
    kag_json_free(ps_r);

    bench_sleep_ms(300);
    double t_pe = bench_now_s();
    kag_http_resp_t ptt_resp;
    if (bench_tx_http_request(tx, "POST", "/api/mic/stop", (const uint8_t *)"", 0,
                              NULL, 15000, &ptt_resp) != 0) {
        snprintf(errbuf, sizeof(errbuf), "POST /api/mic/stop error: %.192s", ptt_resp.err);
        kag_http_resp_free(&ptt_resp);
        return bench_suite_fail(errbuf);
    }
    double ptt_stop_ms = (bench_now_s() - t_pe) * 1000.0;
    size_t ptt_wav_bytes = ptt_resp.body_len;
    bool ptt_ok = (ptt_resp.status == 200 && kag_is_valid_wav(ptt_resp.body, ptt_resp.body_len));
    int ptt_st = ptt_resp.status;
    kag_http_resp_free(&ptt_resp);
    if (!ptt_ok) {
        snprintf(errbuf, sizeof(errbuf), "POST /api/mic/stop failed: status=%d bytes=%zu",
                 ptt_st, ptt_wav_bytes);
        return bench_suite_fail(errbuf);
    }

    /* 3. Muted POST /api/speak?async=1 (silent WAV) + /api/speak/stop */
    uint8_t *silent_wav = NULL;
    size_t silent_wav_len = 0;
    if (kag_make_silent_wav(800, 44100, &silent_wav, &silent_wav_len) != 0) {
        return bench_suite_fail("failed building silent WAV");
    }
    double t_sp = bench_now_s();
    int st_sp = 0;
    kag_json_t *sp_resp = NULL;
    int sp_rc = bench_tx_http_raw_json(tx, "POST", "/api/speak?async=1&ms=1500",
                                       silent_wav, silent_wav_len, "audio/wav", 15000,
                                       &st_sp, &sp_resp, errbuf, sizeof(errbuf));
    double speak_async_ms = (bench_now_s() - t_sp) * 1000.0;
    free(silent_wav);
    if (sp_rc != 0 || st_sp != 200 || !kag_json_get_bool(sp_resp, "ok", false)) {
        kag_json_free(sp_resp);
        if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "POST /api/speak?async=1 failed (status=%d)", st_sp);
        return bench_suite_fail(errbuf);
    }
    kag_json_free(sp_resp);

    bench_sleep_ms(120);
    double t_ss = bench_now_s();
    empty_obj = kag_json_object();
    kag_json_t *ss_r = bench_tx_require_json_ok(tx, "POST", "/api/speak/stop", empty_obj,
                                                "POST /api/speak/stop", 0, errbuf, sizeof(errbuf));
    double speak_stop_ms = (bench_now_s() - t_ss) * 1000.0;
    kag_json_free(empty_obj);
    if (!ss_r) return bench_suite_fail(errbuf);
    kag_json_free(ss_r);
    bench_sleep_ms(250);

    /* 4. Full-duplex :82/ws/voice VCVA soak + barge_in + 5 stale drops + NLMS AEC */
    bench_mem_t duplex_mem_before;
    if (bench_tx_get_mem(tx, &duplex_mem_before, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }

    kag_ws_t ws;
    if (kag_ws_connect(&ws, tx->ip, tx->voice_port, "/ws/voice",
                       tx->token[0] ? tx->token : NULL, 4000, errbuf, sizeof(errbuf)) != KAG_NET_OK) {
        return bench_suite_fail(errbuf);
    }

    char *ready_txt = NULL;
    size_t ready_len = 0;
    if (kag_ws_recv_text(&ws, &ready_txt, &ready_len, 4000) != KAG_NET_OK) {
        kag_ws_close(&ws);
        return bench_suite_fail("no /ws/voice ready greeting");
    }
    kag_json_t *ready = kag_json_parse(ready_txt, ready_len, NULL);
    free(ready_txt);
    if (!ready || strcmp(kag_json_get_str(ready, "type", ""), "ready") != 0) {
        kag_json_free(ready);
        kag_ws_close(&ws);
        return bench_suite_fail("unexpected /ws/voice greeting");
    }
    uint16_t init_gen = (uint16_t)kag_json_get_int(ready, "gen", 1);
    kag_json_free(ready);

    bench_voice_tx_ctx_t tctx;
    memset(&tctx, 0, sizeof(tctx));
    tctx.ws = &ws;
    tctx.voice_seconds = voice_seconds;
    tctx.gen = init_gen;
    pthread_mutex_init(&tctx.mu, NULL);

    int up_frames = 0;
    int ref_frames = 0;
    int play_active_frames = 0;
    bool has_barge_ack = false;
    double barge_in_ack_ms = 0.0;
    int64_t barge_in_flushed = 0;

    kag_nlms_aec_t aec;
    kag_nlms_aec_init(&aec, 128, 0.35, 1e6);
    double aec_in_e = 0.0;
    double aec_out_e = 0.0;

    double t_start = bench_now_s();
    pthread_t tx_tid;
    bool tx_started = (pthread_create(&tx_tid, NULL, bench_voice_tx_thread, &tctx) == 0);

    while (!g_bench_stop) {
        pthread_mutex_lock(&tctx.mu);
        bool stopping = tctx.stop;
        pthread_mutex_unlock(&tctx.mu);
        if (stopping) break;
        if ((bench_now_s() - t_start) >= ((double)voice_seconds + 2.5)) {
            pthread_mutex_lock(&tctx.mu);
            tctx.stop = true;
            pthread_mutex_unlock(&tctx.mu);
            break;
        }
        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rrc = kag_ws_recv_frame(&ws, &op, &pay, &plen, 250);
        if (rrc == KAG_NET_TIMEOUT) continue;
        if (rrc != KAG_NET_OK) {
            pthread_mutex_lock(&tctx.mu);
            bool already_stop = tctx.stop;
            if (!already_stop) tctx.disconnects++;
            pthread_mutex_unlock(&tctx.mu);
            if (!already_stop) bench_voice_add_err(&tctx, "rx connection closed/error");
            break;
        }
        if (op == KAG_WS_OP_BINARY) {
            kag_vcva_packet_t pkt;
            if (kag_vcva_unpack(pay, plen, &pkt, NULL, 0) == 0) {
                up_frames++;
                if (pkt.has_ref) ref_frames++;
                if (pkt.play_active) play_active_frames++;
                if (pkt.has_ref && pkt.mic_len == KAG_VOICE_FRAME_BYTES &&
                    pkt.ref_len == KAG_VOICE_FRAME_BYTES) {
                    int16_t mic_s[KAG_VOICE_FRAME_SAMPLES];
                    int16_t ref_s[KAG_VOICE_FRAME_SAMPLES];
                    int16_t out_s[KAG_VOICE_FRAME_SAMPLES];
                    bench_decode_pcm16_le(pkt.mic, mic_s, KAG_VOICE_FRAME_SAMPLES);
                    bench_decode_pcm16_le(pkt.ref, ref_s, KAG_VOICE_FRAME_SAMPLES);
                    kag_nlms_aec_process(&aec, mic_s, ref_s, KAG_VOICE_FRAME_SAMPLES,
                                         pkt.play_active, out_s);
                    if (pkt.play_active) {
                        for (size_t i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
                            aec_in_e += (double)mic_s[i] * (double)mic_s[i];
                            aec_out_e += (double)out_s[i] * (double)out_s[i];
                        }
                    }
                }
            }
        } else if (op == KAG_WS_OP_TEXT) {
            kag_json_t *msg = kag_json_parse((const char *)pay, plen, NULL);
            if (msg) {
                if (strcmp(kag_json_get_str(msg, "type", ""), "barge_in_ack") == 0) {
                    pthread_mutex_lock(&tctx.mu);
                    bool bsent = tctx.barge_sent;
                    double bts = tctx.barge_sent_at;
                    pthread_mutex_unlock(&tctx.mu);
                    if (bsent) {
                        barge_in_ack_ms = (bench_now_s() - bts) * 1000.0;
                        barge_in_flushed = kag_json_get_int(msg, "flushed", 0);
                        has_barge_ack = true;
                    }
                }
                kag_json_free(msg);
            }
        }
        free(pay);
    }

    pthread_mutex_lock(&tctx.mu);
    tctx.stop = true;
    pthread_mutex_unlock(&tctx.mu);
    if (tx_started) pthread_join(tx_tid, NULL);

    (void)kag_ws_send_text(&ws, "{\"type\":\"stop\"}", 15);
    kag_ws_close(&ws);

    double duration_s = bench_now_s() - t_start;
    if (duration_s < 0.01) duration_s = 0.01;

    int down_frames = tctx.down_frames;
    int disconnects = tctx.disconnects;
    kag_json_t *err_arr = kag_json_array();
    for (int i = 0; i < tctx.err_count; i++) {
        kag_json_arr_push(err_arr, kag_json_string(tctx.errors[i]));
    }
    pthread_mutex_destroy(&tctx.mu);

    bench_sleep_ms(450);

    int st_va = 0;
    kag_json_t *voice_after = NULL;
    (void)bench_tx_http_json(tx, "GET", "/api/voice", NULL, 0, &st_va, &voice_after, NULL, 0);
    bench_mem_t duplex_mem_after;
    if (bench_tx_get_mem(tx, &duplex_mem_after, errbuf, sizeof(errbuf)) != 0) {
        kag_json_free(voice_after);
        kag_json_free(err_arr);
        return bench_suite_fail(errbuf);
    }

    int64_t stale_dropped = voice_after ? kag_json_get_int(voice_after, "stale_dropped", 0) : 0;
    int64_t underruns     = voice_after ? kag_json_get_int(voice_after, "underruns", 0) : 0;
    int64_t overruns      = voice_after ? kag_json_get_int(voice_after, "overruns", 0) : 0;
    int64_t barge_ins     = voice_after ? kag_json_get_int(voice_after, "barge_ins", 0) : 0;
    kag_json_free(voice_after);

    int64_t duplex_psram_delta_kb = duplex_mem_after.free_psram_kb - duplex_mem_before.free_psram_kb;
    bool duplex_ok = (disconnects == 0 && up_frames > 0 && down_frames > 0 &&
                      ref_frames > 0 && has_barge_ack && stale_dropped >= 5);

    kag_json_t *dup = kag_json_object();
    kag_json_obj_set_num(dup, "duration_s", bench_round_dec(duration_s, 2));
    kag_json_obj_set_int(dup, "down_frames", down_frames);
    kag_json_obj_set_int(dup, "up_frames", up_frames);
    kag_json_obj_set_num(dup, "up_fps", bench_round_dec((double)up_frames / duration_s, 2));
    kag_json_obj_set_int(dup, "ref_frames", ref_frames);
    kag_json_obj_set_int(dup, "play_active_frames", play_active_frames);
    if (has_barge_ack) {
        kag_json_obj_set_num(dup, "barge_in_ack_ms", bench_round_dec(barge_in_ack_ms, 2));
        kag_json_obj_set_int(dup, "barge_in_flushed", barge_in_flushed);
    } else {
        kag_json_obj_set_null(dup, "barge_in_ack_ms");
        kag_json_obj_set_null(dup, "barge_in_flushed");
    }
    kag_json_obj_set_int(dup, "barge_ins", barge_ins);
    kag_json_obj_set_int(dup, "stale_dropped", stale_dropped);
    kag_json_obj_set_int(dup, "underruns", underruns);
    kag_json_obj_set_int(dup, "overruns", overruns);
    kag_json_obj_set_int(dup, "disconnects", disconnects);
    kag_json_obj_set(dup, "errors", err_arr);
    kag_json_obj_set_int(dup, "psram_delta_kb", duplex_psram_delta_kb);
    if (aec_in_e > 1e6) {
        double erle_db = 10.0 * log10(aec_in_e / (aec_out_e > 1.0 ? aec_out_e : 1.0));
        kag_json_obj_set_num(dup, "aec_erle_db", bench_round_dec(erle_db, 2));
    }

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", duplex_ok);
    kag_json_obj_set_bool(res, "muted_verified", true);
    kag_json_obj_set_num(res, "mic_300ms_latency_ms", bench_round_dec(mic_300_ms, 2));
    kag_json_obj_set_int(res, "mic_300ms_bytes", (int64_t)mic_300_bytes);
    kag_json_obj_set_num(res, "ptt_start_ms", bench_round_dec(ptt_start_ms, 2));
    kag_json_obj_set_num(res, "ptt_stop_ms", bench_round_dec(ptt_stop_ms, 2));
    kag_json_obj_set_int(res, "ptt_wav_bytes", (int64_t)ptt_wav_bytes);
    kag_json_obj_set_num(res, "speak_async_ms", bench_round_dec(speak_async_ms, 2));
    kag_json_obj_set_num(res, "speak_stop_ms", bench_round_dec(speak_stop_ms, 2));
    kag_json_obj_set(res, "duplex", dup);
    kag_json_obj_set_int(res, "psram_delta_kb", duplex_mem_after.free_psram_kb - mem_before.free_psram_kb);
    kag_json_obj_set_int(res, "internal_delta_kb", duplex_mem_after.free_internal_kb - mem_before.free_internal_kb);

    if (!duplex_ok) {
        bench_sb_t esb;
        bench_sb_init(&esb);
        if (disconnects != 0) bench_sb_printf(&esb, "disconnects=%d", disconnects);
        if (up_frames <= 0) bench_sb_printf(&esb, "%sup_frames=0", esb.len ? "; " : "");
        if (down_frames <= 0) bench_sb_printf(&esb, "%sdown_frames=0", esb.len ? "; " : "");
        if (ref_frames <= 0) bench_sb_printf(&esb, "%sref_frames=0", esb.len ? "; " : "");
        if (!has_barge_ack) bench_sb_printf(&esb, "%sno barge_in_ack", esb.len ? "; " : "");
        if (stale_dropped < 5) {
            bench_sb_printf(&esb, "%sstale_dropped=%" PRId64 "<5", esb.len ? "; " : "", stale_dropped);
        }
        kag_json_obj_set_str(res, "error", esb.len ? esb.data : "duplex check failed");
        bench_sb_free(&esb);
    }
    return res;
}

/* ============================================================================
 * Suite 5: agent
 * ============================================================================ */

static kag_json_t *bench_agent(const bench_tx_t *tx, bool quick, bool quiet) {
    int n_act  = quick ? 5 : 10;
    int n_perf = quick ? 3 : 5;
    int n_get  = quick ? 5 : 10;
    if (!quiet) {
        printf("[agent] activity x%d, preemption check, perform x%d, GET /api/agent x%d, clear\n",
               n_act, n_perf, n_get);
    }

    char errbuf[256] = { 0 };
    bench_mem_t mem_before;
    if (bench_tx_get_mem(tx, &mem_before, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }

    kag_http_conn_t conn;
    if (kag_http_conn_open(&conn, tx->ip, tx->http_port, tx->timeout_ms) != 0) {
        return bench_suite_fail("HTTP keep-alive connect failed");
    }

    double act_samples[16];
    double perf_samples[16];
    double get_samples[16];
    bool preemption_verified = false;
    double preemption_ms = 0.0;
    int64_t last_lease_count = 0;
    double clear_ms = 0.0;
    bool cleared_ok = false;
    int rc = 0;

    /* Clear agents */
    {
        kag_json_t *clr = kag_json_object();
        kag_json_obj_set_str(clr, "cmd", "agents");
        kag_json_obj_set_str(clr, "action", "clear");
        int st = 0;
        kag_json_t *r = NULL;
        (void)bench_tx_http_keepalive_json(tx, &conn, "POST", "/api/agent", clr, &st, &r, NULL, 0);
        kag_json_free(r);
        kag_json_free(clr);
    }

    static const char *const states[] = { "thinking", "working", "listening", "waiting", "success" };
    for (int i = 0; i < n_act && rc == 0; i++) {
        if (g_bench_stop) {
            bench_set_err(errbuf, sizeof(errbuf), "interrupted");
            rc = -1;
            break;
        }
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "cmd", "activity");
        kag_json_obj_set_str(body, "state", states[i % 5]);
        kag_json_obj_set_str(body, "source", "bench-act");
        kag_json_obj_set_int(body, "priority", 50);
        kag_json_obj_set_int(body, "ttl_ms", 12000);
        char detail[32];
        snprintf(detail, sizeof(detail), "step %d", i);
        kag_json_obj_set_str(body, "detail", detail);

        int st = 0;
        kag_json_t *r = NULL;
        double t0 = bench_now_s();
        rc = bench_tx_http_keepalive_json(tx, &conn, "POST", "/api/agent", body,
                                          &st, &r, errbuf, sizeof(errbuf));
        double dt = (bench_now_s() - t0) * 1000.0;
        kag_json_free(body);
        if (rc == 0 && (st != 200 || !kag_json_get_bool(r, "ok", false))) {
            snprintf(errbuf, sizeof(errbuf), "POST /api/agent activity failed (status=%d)", st);
            rc = -1;
        }
        kag_json_free(r);
        act_samples[i] = dt;
    }

    /* Preemption check: priority 80 blocks priority 40 */
    if (rc == 0) {
        kag_json_t *hi = kag_json_object();
        kag_json_obj_set_str(hi, "cmd", "activity");
        kag_json_obj_set_str(hi, "state", "working");
        kag_json_obj_set_str(hi, "source", "bench-hi");
        kag_json_obj_set_int(hi, "priority", 80);
        kag_json_obj_set_int(hi, "ttl_ms", 12000);
        int st_hi = 0;
        kag_json_t *r_hi = NULL;
        rc = bench_tx_http_keepalive_json(tx, &conn, "POST", "/api/agent", hi,
                                          &st_hi, &r_hi, errbuf, sizeof(errbuf));
        kag_json_free(hi);

        if (rc == 0) {
            kag_json_t *lo = kag_json_object();
            kag_json_obj_set_str(lo, "cmd", "activity");
            kag_json_obj_set_str(lo, "state", "thinking");
            kag_json_obj_set_str(lo, "source", "bench-lo");
            kag_json_obj_set_int(lo, "priority", 40);
            kag_json_obj_set_int(lo, "ttl_ms", 12000);
            int st_lo = 0;
            kag_json_t *r_lo = NULL;
            double tp0 = bench_now_s();
            rc = bench_tx_http_keepalive_json(tx, &conn, "POST", "/api/agent", lo,
                                              &st_lo, &r_lo, errbuf, sizeof(errbuf));
            preemption_ms = (bench_now_s() - tp0) * 1000.0;
            kag_json_free(lo);

            if (rc == 0) {
                kag_json_t *lo_applied = kag_json_get(r_lo, "applied");
                preemption_verified = (
                    st_hi == 200 && kag_json_get_bool(r_hi, "ok", false) &&
                    kag_json_get_bool(r_hi, "applied", false) &&
                    st_lo == 200 && kag_json_get_bool(r_lo, "ok", false) &&
                    kag_json_is_bool(lo_applied) && !kag_json_as_bool(lo_applied, true) &&
                    strcmp(kag_json_get_str(r_lo, "preempted_by", ""), "bench-hi") == 0
                );
            }
            kag_json_free(r_lo);
        }
        kag_json_free(r_hi);
    }

    /* Atomic perform latency */
    for (int i = 0; i < n_perf && rc == 0; i++) {
        if (g_bench_stop) {
            bench_set_err(errbuf, sizeof(errbuf), "interrupted");
            rc = -1;
            break;
        }
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "cmd", "perform");
        kag_json_obj_set_str(body, "source", "bench-perf");
        kag_json_obj_set_int(body, "priority", 90);
        kag_json_obj_set_int(body, "ttl_ms", 5000);
        kag_json_obj_set_str(body, "face", (i % 2 == 0) ? "happy" : "curious");
        kag_json_t *look = kag_json_array();
        kag_json_arr_push(look, kag_json_number((i % 2 == 0) ? 0.2 : -0.2));
        kag_json_arr_push(look, kag_json_number(0.0));
        kag_json_obj_set(body, "look", look);
        kag_json_obj_set_str(body, "detail", "bench perform");

        int st = 0;
        kag_json_t *r = NULL;
        double t0 = bench_now_s();
        rc = bench_tx_http_keepalive_json(tx, &conn, "POST", "/api/agent", body,
                                          &st, &r, errbuf, sizeof(errbuf));
        double dt = (bench_now_s() - t0) * 1000.0;
        kag_json_free(body);
        if (rc == 0 && (st != 200 || !kag_json_get_bool(r, "ok", false) ||
                        !kag_json_get_bool(r, "applied", false))) {
            snprintf(errbuf, sizeof(errbuf), "POST /api/agent perform failed (status=%d)", st);
            rc = -1;
        }
        kag_json_free(r);
        perf_samples[i] = dt;
    }

    /* GET /api/agent latency */
    for (int i = 0; i < n_get && rc == 0; i++) {
        if (g_bench_stop) {
            bench_set_err(errbuf, sizeof(errbuf), "interrupted");
            rc = -1;
            break;
        }
        int st = 0;
        kag_json_t *r = NULL;
        double t0 = bench_now_s();
        rc = bench_tx_http_keepalive_json(tx, &conn, "GET", "/api/agent", NULL,
                                          &st, &r, errbuf, sizeof(errbuf));
        double dt = (bench_now_s() - t0) * 1000.0;
        if (rc == 0 && (st != 200 || !kag_json_get_bool(r, "ok", false))) {
            snprintf(errbuf, sizeof(errbuf), "GET /api/agent failed (status=%d)", st);
            rc = -1;
        } else if (rc == 0) {
            kag_json_t *ag = kag_json_get(r, "agent");
            last_lease_count = ag ? kag_json_get_int(ag, "lease_count", 0) : 0;
        }
        kag_json_free(r);
        get_samples[i] = dt;
    }

    /* Clean agents clear */
    if (rc == 0) {
        kag_json_t *clr = kag_json_object();
        kag_json_obj_set_str(clr, "cmd", "agents");
        kag_json_obj_set_str(clr, "action", "clear");
        int st = 0;
        kag_json_t *r = NULL;
        double tc0 = bench_now_s();
        rc = bench_tx_http_keepalive_json(tx, &conn, "POST", "/api/agent", clr,
                                          &st, &r, errbuf, sizeof(errbuf));
        clear_ms = (bench_now_s() - tc0) * 1000.0;
        kag_json_free(clr);
        if (rc == 0 && (st != 200 || !kag_json_get_bool(r, "ok", false))) {
            snprintf(errbuf, sizeof(errbuf), "agents clear failed (status=%d)", st);
            rc = -1;
        }
        kag_json_free(r);

        if (rc == 0) {
            int st2 = 0;
            kag_json_t *r2 = NULL;
            if (bench_tx_http_keepalive_json(tx, &conn, "GET", "/api/agent", NULL,
                                             &st2, &r2, NULL, 0) == 0) {
                kag_json_t *ag = kag_json_get(r2, "agent");
                cleared_ok = (ag && kag_json_get_int(ag, "lease_count", -1) == 0);
                kag_json_free(r2);
            }
        }
    }

    kag_http_conn_close(&conn);
    if (rc != 0) return bench_suite_fail(errbuf);

    bench_normalize_say_sprite(tx);
    {
        kag_json_t *m = kag_json_object();
        kag_json_obj_set_str(m, "cmd", "mood");
        kag_json_obj_set_str(m, "face", "neutral");
        bench_tx_post_ignore(tx, "/api/cmd", m);
        kag_json_free(m);
    }

    bench_mem_t mem_after;
    if (bench_tx_get_mem(tx, &mem_after, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }

    bool agent_ok = preemption_verified && cleared_ok;
    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", agent_ok);
    kag_json_obj_set(res, "activity", bench_summarize_samples_ms(act_samples, (size_t)n_act));
    kag_json_obj_set_bool(res, "preemption_verified", preemption_verified);
    kag_json_obj_set_num(res, "preemption_ms", bench_round_dec(preemption_ms, 2));
    kag_json_obj_set(res, "perform", bench_summarize_samples_ms(perf_samples, (size_t)n_perf));
    kag_json_obj_set(res, "get_agent", bench_summarize_samples_ms(get_samples, (size_t)n_get));
    kag_json_obj_set_int(res, "active_leases_seen", last_lease_count);
    kag_json_obj_set_num(res, "clear_ms", bench_round_dec(clear_ms, 2));
    kag_json_obj_set_bool(res, "cleared_ok", cleared_ok);
    kag_json_obj_set_int(res, "psram_delta_kb", mem_after.free_psram_kb - mem_before.free_psram_kb);
    if (!agent_ok) {
        kag_json_obj_set_str(res, "error", !preemption_verified ?
                             (!cleared_ok ? "preemption not verified; leases not cleared" : "preemption not verified") :
                             "leases not cleared");
    }
    return res;
}

/* ============================================================================
 * Suite 6: media
 * ============================================================================ */

static kag_json_t *bench_media(const bench_tx_t *tx, const bench_caps_t *caps,
                               const char *orig_pack, bool quick, bool quiet) {
    int vcaf_frames = quick ? 4 : 8;
    if (!quiet) {
        printf("[media] ephemeral JPEG, %d-frame VCAF, PiP check, non-persisted pack swap\n",
               vcaf_frames);
    }

    char errbuf[256] = { 0 };
    {
        int st = 0;
        kag_json_t *r = NULL;
        (void)bench_tx_clear_media(tx, &st, &r, NULL, 0);
        kag_json_free(r);
    }
    bench_sleep_ms(200);
    bench_warm_wifi(tx);

    bench_mem_t mem_before;
    if (bench_tx_get_mem(tx, &mem_before, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }

    /* 1. Ephemeral JPEG upload + clear */
    uint8_t *jpeg_bytes = NULL;
    size_t jpeg_len = 0;
    if (kag_make_synthetic_jpeg(512, 288, 0, 76, &jpeg_bytes, &jpeg_len) != 0) {
        return bench_suite_fail("failed generating synthetic JPEG");
    }
    bench_mem_t mj0, mj1;
    if (bench_tx_get_mem(tx, &mj0, errbuf, sizeof(errbuf)) != 0) {
        free(jpeg_bytes);
        return bench_suite_fail(errbuf);
    }
    double t0 = bench_now_s();
    int st = 0;
    kag_json_t *r = NULL;
    int rc = bench_tx_http_raw_json(tx, "POST", "/api/media?ms=8000&caption=Bench%20JPEG&dismiss_on_touch=1",
                                    jpeg_bytes, jpeg_len, "application/octet-stream", 30000,
                                    &st, &r, errbuf, sizeof(errbuf));
    double jpeg_upload_ms = (bench_now_s() - t0) * 1000.0;
    bool ok1 = (rc == 0 && st == 200 && kag_json_get_bool(r, "ok", false));
    kag_json_free(r);
    if (!ok1) {
        free(jpeg_bytes);
        if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "JPEG upload failed (status=%d)", st);
        return bench_suite_fail(errbuf);
    }
    bench_sleep_ms(300);
    double tc0 = bench_now_s();
    rc = bench_tx_clear_media(tx, &st, &r, errbuf, sizeof(errbuf));
    double jpeg_clear_ms = (bench_now_s() - tc0) * 1000.0;
    bool okc = (rc == 0 && st == 200 && kag_json_get_bool(r, "ok", false));
    kag_json_free(r);
    if (!okc) {
        free(jpeg_bytes);
        if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "JPEG clear failed (status=%d)", st);
        return bench_suite_fail(errbuf);
    }
    bench_sleep_ms(250);
    if (bench_tx_get_mem(tx, &mj1, errbuf, sizeof(errbuf)) != 0) {
        free(jpeg_bytes);
        return bench_suite_fail(errbuf);
    }

    /* 2. Multi-frame VCAF upload + clear */
    uint8_t *vcaf_bytes = NULL;
    size_t vcaf_len = 0;
    if (kag_make_synthetic_vcaf(vcaf_frames, 320, 192, 80, 74, &vcaf_bytes, &vcaf_len) != 0) {
        free(jpeg_bytes);
        return bench_suite_fail("failed generating synthetic VCAF");
    }
    bench_mem_t mv0, mv1;
    if (bench_tx_get_mem(tx, &mv0, errbuf, sizeof(errbuf)) != 0) {
        free(vcaf_bytes);
        free(jpeg_bytes);
        return bench_suite_fail(errbuf);
    }
    t0 = bench_now_s();
    rc = bench_tx_http_raw_json(tx, "POST", "/api/media?ms=8000&caption=Bench%20VCAF&dismiss_on_touch=1",
                                vcaf_bytes, vcaf_len, "application/octet-stream", 30000,
                                &st, &r, errbuf, sizeof(errbuf));
    double vcaf_upload_ms = (bench_now_s() - t0) * 1000.0;
    ok1 = (rc == 0 && st == 200 && kag_json_get_bool(r, "ok", false));
    kag_json_free(r);
    free(vcaf_bytes);
    if (!ok1) {
        free(jpeg_bytes);
        if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "VCAF upload failed (status=%d)", st);
        return bench_suite_fail(errbuf);
    }
    bench_sleep_ms(450);
    tc0 = bench_now_s();
    rc = bench_tx_clear_media(tx, &st, &r, errbuf, sizeof(errbuf));
    double vcaf_clear_ms = (bench_now_s() - tc0) * 1000.0;
    okc = (rc == 0 && st == 200 && kag_json_get_bool(r, "ok", false));
    kag_json_free(r);
    if (!okc) {
        free(jpeg_bytes);
        if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "VCAF clear failed (status=%d)", st);
        return bench_suite_fail(errbuf);
    }
    bench_sleep_ms(250);
    if (bench_tx_get_mem(tx, &mv1, errbuf, sizeof(errbuf)) != 0) {
        free(jpeg_bytes);
        return bench_suite_fail(errbuf);
    }

    /* 3. PiP ?pip=1 (M22+ when supported) */
    kag_json_t *pip_res = kag_json_object();
    bool pip_ok = true;
    if (caps && caps->pip) {
        bench_mem_t mp0, mp1;
        if (bench_tx_get_mem(tx, &mp0, errbuf, sizeof(errbuf)) != 0) {
            free(jpeg_bytes);
            kag_json_free(pip_res);
            return bench_suite_fail(errbuf);
        }
        t0 = bench_now_s();
        int st_p = 0;
        kag_json_t *rp = NULL;
        int rc_p = bench_tx_http_raw_json(tx, "POST", "/api/media?ms=6000&pip=1&caption=Bench%20PiP&dismiss_on_touch=1",
                                          jpeg_bytes, jpeg_len, "application/octet-stream", 30000,
                                          &st_p, &rp, NULL, 0);
        double pip_upload_ms = (bench_now_s() - t0) * 1000.0;

        kag_json_t *ms_req = kag_json_object();
        kag_json_obj_set_str(ms_req, "cmd", "media_state");
        int st_ms = 0;
        kag_json_t *ms_state = NULL;
        (void)bench_tx_http_json(tx, "POST", "/api/cmd", ms_req, 0, &st_ms, &ms_state, NULL, 0);
        kag_json_free(ms_req);

        bench_sleep_ms(250);
        tc0 = bench_now_s();
        int st_pc = 0;
        kag_json_t *rpc = NULL;
        int rc_pc = bench_tx_clear_media(tx, &st_pc, &rpc, NULL, 0);
        double pip_clear_ms = (bench_now_s() - tc0) * 1000.0;
        bench_sleep_ms(250);
        (void)bench_tx_get_mem(tx, &mp1, NULL, 0);

        bool ms_pip = (st_ms == 200 && kag_json_is_object(ms_state) &&
                       kag_json_get_bool(ms_state, "ok", false) &&
                       kag_json_get_bool(ms_state, "pip", false));
        bool clear_ok = (rc_pc == 0 && st_pc == 200 && kag_json_is_object(rpc) &&
                         kag_json_get_bool(rpc, "ok", false));

        if (rc_p == 0 && st_p == 200 && kag_json_is_object(rp) && kag_json_get_bool(rp, "ok", false)) {
            bool pip_reported = (kag_json_get_bool(rp, "pip", false) || ms_pip);
            pip_ok = (pip_reported && clear_ok);
            kag_json_obj_set_bool(pip_res, "ok", pip_ok);
            kag_json_obj_set_num(pip_res, "upload_ms", bench_round_dec(pip_upload_ms, 2));
            kag_json_obj_set_num(pip_res, "clear_ms", bench_round_dec(pip_clear_ms, 2));
            kag_json_obj_set_int(pip_res, "bytes", (int64_t)jpeg_len);
            kag_json_obj_set_bool(pip_res, "pip_reported", pip_reported);
            kag_json_obj_set_int(pip_res, "psram_delta_kb", mp1.free_psram_kb - mp0.free_psram_kb);
            if (!pip_reported) {
                kag_json_obj_set_str(pip_res, "error",
                                     "POST /api/media?pip=1 succeeded but firmware did not report pip=true");
            } else if (!clear_ok) {
                char eb[128];
                snprintf(eb, sizeof(eb), "POST /api/media/clear after PiP failed (status=%d)", st_pc);
                kag_json_obj_set_str(pip_res, "error", eb);
            }
        } else {
            pip_ok = false;
            kag_json_obj_set_bool(pip_res, "ok", false);
            kag_json_obj_set_bool(pip_res, "pip_reported", false);
            char eb[128];
            snprintf(eb, sizeof(eb), "POST /api/media?pip=1 returned status=%d", st_p);
            kag_json_obj_set_str(pip_res, "error", eb);
        }
        kag_json_free(rp);
        kag_json_free(ms_state);
        kag_json_free(rpc);
    } else {
        kag_json_obj_set_bool(pip_res, "skipped", true);
        kag_json_obj_set_str(pip_res, "reason", "endpoint not present on running firmware");
    }
    free(jpeg_bytes);

    /* 4. Non-persisted pack hot-swap (R2-M8 skipped semantics preserved!) */
    kag_json_t *pack_swap_res = kag_json_object();
    const char *swap_target = bench_str_eq_ci(orig_pack, "cyberbot") ? "kosmo-bot" : "cyberbot";
    char orig_path[PATH_MAX], target_path[PATH_MAX];
    if (bench_find_preset_path(orig_pack, orig_path, sizeof(orig_path)) &&
        bench_find_preset_path(swap_target, target_path, sizeof(target_path))) {
        bench_mem_t mk0, mk1;
        if (bench_tx_get_mem(tx, &mk0, errbuf, sizeof(errbuf)) != 0) {
            kag_json_free(pip_res);
            kag_json_free(pack_swap_res);
            return bench_suite_fail(errbuf);
        }
        int st1 = 0, st2 = 0;
        kag_json_t *r1 = NULL, *r2 = NULL;
        t0 = bench_now_s();
        int rc1 = bench_tx_load_preset(tx, swap_target, false, &st1, &r1, errbuf, sizeof(errbuf));
        double swap_to_ms = (bench_now_s() - t0) * 1000.0;
        bool ok_s1 = (rc1 == 0 && st1 == 200 && kag_json_get_bool(r1, "ok", false));
        kag_json_free(r1);
        if (!ok_s1) {
            kag_json_free(pip_res);
            kag_json_free(pack_swap_res);
            if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "pack swap to %s failed (status=%d)", swap_target, st1);
            return bench_suite_fail(errbuf);
        }
        bench_sleep_ms(350);
        t0 = bench_now_s();
        int rc2 = bench_tx_load_preset(tx, orig_pack, false, &st2, &r2, errbuf, sizeof(errbuf));
        double swap_back_ms = (bench_now_s() - t0) * 1000.0;
        bool ok_s2 = (rc2 == 0 && st2 == 200 && kag_json_get_bool(r2, "ok", false));
        kag_json_free(r2);
        if (!ok_s2) {
            kag_json_free(pip_res);
            kag_json_free(pack_swap_res);
            if (!errbuf[0]) snprintf(errbuf, sizeof(errbuf), "pack swap back to %s failed (status=%d)", orig_pack, st2);
            return bench_suite_fail(errbuf);
        }
        bench_sleep_ms(250);
        if (bench_tx_get_mem(tx, &mk1, errbuf, sizeof(errbuf)) != 0) {
            kag_json_free(pip_res);
            kag_json_free(pack_swap_res);
            return bench_suite_fail(errbuf);
        }
        kag_json_obj_set_str(pack_swap_res, "target", swap_target);
        kag_json_obj_set_str(pack_swap_res, "restored", orig_pack);
        kag_json_obj_set_num(pack_swap_res, "swap_to_ms", bench_round_dec(swap_to_ms, 2));
        kag_json_obj_set_num(pack_swap_res, "swap_back_ms", bench_round_dec(swap_back_ms, 2));
        kag_json_obj_set_int(pack_swap_res, "psram_delta_kb", mk1.free_psram_kb - mk0.free_psram_kb);
    } else {
        kag_json_obj_set_bool(pack_swap_res, "skipped", true);
        char rsn[200];
        snprintf(rsn, sizeof(rsn), "preset JSON not found in presets/ for orig=%s",
                 orig_pack ? orig_pack : "");
        kag_json_obj_set_str(pack_swap_res, "reason", rsn);
    }

    bench_mem_t mem_after;
    if (bench_tx_get_mem(tx, &mem_after, errbuf, sizeof(errbuf)) != 0) {
        kag_json_free(pip_res);
        kag_json_free(pack_swap_res);
        return bench_suite_fail(errbuf);
    }

    kag_json_t *jpeg_obj = kag_json_object();
    kag_json_obj_set_int(jpeg_obj, "bytes", (int64_t)jpeg_len);
    kag_json_obj_set_num(jpeg_obj, "upload_ms", bench_round_dec(jpeg_upload_ms, 2));
    kag_json_obj_set_num(jpeg_obj, "clear_ms", bench_round_dec(jpeg_clear_ms, 2));
    kag_json_obj_set_int(jpeg_obj, "psram_delta_kb", mj1.free_psram_kb - mj0.free_psram_kb);

    kag_json_t *vcaf_obj = kag_json_object();
    kag_json_obj_set_int(vcaf_obj, "frames", vcaf_frames);
    kag_json_obj_set_int(vcaf_obj, "bytes", (int64_t)vcaf_len);
    kag_json_obj_set_num(vcaf_obj, "upload_ms", bench_round_dec(vcaf_upload_ms, 2));
    kag_json_obj_set_num(vcaf_obj, "clear_ms", bench_round_dec(vcaf_clear_ms, 2));
    kag_json_obj_set_int(vcaf_obj, "psram_delta_kb", mv1.free_psram_kb - mv0.free_psram_kb);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", pip_ok);
    kag_json_obj_set_bool(res, "pil_used", true);
    kag_json_obj_set(res, "jpeg", jpeg_obj);
    kag_json_obj_set(res, "vcaf", vcaf_obj);
    kag_json_obj_set(res, "pip", pip_res);
    kag_json_obj_set(res, "pack_swap", pack_swap_res);
    kag_json_obj_set_int(res, "psram_delta_kb", mem_after.free_psram_kb - mem_before.free_psram_kb);
    if (!pip_ok) {
        const char *pe = kag_json_get_str(pip_res, "error", "PiP media verification failed");
        kag_json_obj_set_str(res, "error", pe);
    }
    return res;
}

/* ============================================================================
 * Suite 7: display (M22 :83/ws/display + GET /api/display)
 * ============================================================================ */

static kag_json_t *bench_ws_recv_msg_type(kag_ws_t *ws, const char *expected_type,
                                          int max_msgs, int timeout_ms) {
    for (int i = 0; i < max_msgs; i++) {
        char *txt = NULL;
        size_t tlen = 0;
        if (kag_ws_recv_text(ws, &txt, &tlen, timeout_ms) != KAG_NET_OK) {
            return NULL;
        }
        kag_json_t *msg = kag_json_parse(txt, tlen, NULL);
        free(txt);
        if (!msg) continue;
        if (kag_json_is_object(msg) &&
            strcmp(kag_json_get_str(msg, "type", ""), expected_type) == 0) {
            return msg;
        }
        kag_json_free(msg);
    }
    return NULL;
}

static kag_json_t *bench_display_push_mode(kag_ws_t *ws, uint8_t **jpegs, const size_t *lens,
                                           int n_frames, bool pip_flag, const char *label,
                                           uint16_t seq_base) {
    kag_json_t *cfg = kag_json_object();
    kag_json_obj_set_str(cfg, "type", "config");
    kag_json_obj_set_bool(cfg, "pip", pip_flag);
    char cap_str[64];
    snprintf(cap_str, sizeof(cap_str), "Bench %s", label);
    kag_json_obj_set_str(cfg, "caption", cap_str);
    kag_json_obj_set_bool(cfg, "dismiss_on_touch", true);
    char *cfg_s = kag_json_stringify(cfg);
    kag_json_free(cfg);
    if (cfg_s) {
        (void)kag_ws_send_text(ws, cfg_s, strlen(cfg_s));
        free(cfg_s);
    }

    kag_json_t *ack = bench_ws_recv_msg_type(ws, "config_ack", 4, 10000);
    bool config_ack_ok = (ack != NULL &&
                          (!kag_json_has(ack, "pip") ||
                           kag_json_get_bool(ack, "pip", !pip_flag) == pip_flag));
    kag_json_free(ack);

    (void)kag_ws_send_text(ws, "{\"type\":\"ping\"}", 15);
    kag_json_t *pong_before = bench_ws_recv_msg_type(ws, "pong", 4, 10000);
    bool pre_pong_ok = (pong_before != NULL);
    int64_t frames_before = pre_pong_ok ? kag_json_get_int(pong_before, "frames", 0) : 0;
    int64_t dropped_before = pre_pong_ok ? kag_json_get_int(pong_before, "dropped", 0) : 0;
    kag_json_free(pong_before);

    double send_samples[32];
    double sum_bytes = 0.0;
    double t_all0 = bench_now_s();
    for (int i = 0; i < n_frames; i++) {
        if (g_bench_stop) break;
        uint8_t *pkt = NULL;
        size_t plen = 0;
        if (kag_vcsd_pack(jpegs[i], lens[i], pip_flag, true, (uint16_t)(seq_base + i),
                          &pkt, &plen) == 0) {
            double tf0 = bench_now_s();
            (void)kag_ws_send_binary(ws, pkt, plen);
            send_samples[i] = (bench_now_s() - tf0) * 1000.0;
            free(pkt);
        } else {
            send_samples[i] = 0.0;
        }
        sum_bytes += (double)lens[i];
    }
    (void)kag_ws_send_text(ws, "{\"type\":\"ping\"}", 15);
    kag_json_t *pong_after = bench_ws_recv_msg_type(ws, "pong", 6, 10000);
    double elapsed_s = bench_now_s() - t_all0;
    if (elapsed_s < 0.001) elapsed_s = 0.001;

    bool post_pong_ok = (pong_after != NULL);
    bool pong_ok = (pre_pong_ok && post_pong_ok);
    int64_t frames_after = post_pong_ok ? kag_json_get_int(pong_after, "frames", 0) : frames_before;
    int64_t dropped_after = post_pong_ok ? kag_json_get_int(pong_after, "dropped", 0) : dropped_before;
    double device_fps = post_pong_ok ? kag_json_get_num(pong_after, "fps", 0.0) : 0.0;
    kag_json_free(pong_after);

    int64_t delta_frames = pong_ok ? (frames_after - frames_before) : 0;
    int64_t delta_dropped = pong_ok ? (dropped_after - dropped_before) : 0;
    double submitted_fps = bench_round_dec((double)n_frames / elapsed_s, 2);
    double processed_fps = pong_ok ? bench_round_dec((double)(delta_frames > 0 ? delta_frames : 0) / elapsed_s, 2) : 0.0;
    bool mode_ok = (config_ack_ok && pong_ok && delta_frames > 0 && delta_dropped == 0);

    kag_json_t *mr = kag_json_object();
    kag_json_obj_set_bool(mr, "ok", mode_ok);
    kag_json_obj_set_bool(mr, "config_ack_ok", config_ack_ok);
    kag_json_obj_set_bool(mr, "pong_ok", pong_ok);
    kag_json_obj_set_int(mr, "frames_sent", n_frames);
    kag_json_obj_set_int(mr, "avg_frame_bytes", n_frames > 0 ? (int64_t)llround(sum_bytes / (double)n_frames) : 0);
    kag_json_obj_set_num(mr, "elapsed_s", bench_round_dec(elapsed_s, 3));
    kag_json_obj_set_num(mr, "fps", processed_fps);
    kag_json_obj_set_num(mr, "processed_fps", processed_fps);
    kag_json_obj_set_num(mr, "submitted_fps", submitted_fps);
    kag_json_obj_set(mr, "send_ms", bench_summarize_samples_ms(send_samples, (size_t)n_frames));
    kag_json_obj_set_int(mr, "frames_before", frames_before);
    kag_json_obj_set_int(mr, "dropped_before", dropped_before);
    kag_json_obj_set_int(mr, "device_frames", frames_after);
    kag_json_obj_set_int(mr, "device_dropped", dropped_after);
    kag_json_obj_set_int(mr, "delta_frames", delta_frames);
    kag_json_obj_set_int(mr, "delta_dropped", delta_dropped);
    kag_json_obj_set_num(mr, "device_fps", device_fps);

    if (!mode_ok) {
        bench_sb_t esb;
        bench_sb_init(&esb);
        if (!config_ack_ok) bench_sb_printf(&esb, "%s: missing/mismatched config_ack", label);
        if (!pre_pong_ok) bench_sb_printf(&esb, "%s%s: missing pre-run pong", esb.len ? "; " : "", label);
        if (!post_pong_ok) bench_sb_printf(&esb, "%s%s: missing post-run pong", esb.len ? "; " : "", label);
        if (pong_ok && delta_frames <= 0) {
            bench_sb_printf(&esb, "%s%s: delta_frames=%" PRId64 " <= 0",
                            esb.len ? "; " : "", label, delta_frames);
        }
        if (pong_ok && delta_dropped != 0) {
            bench_sb_printf(&esb, "%s%s: delta_dropped=%" PRId64 " != 0",
                            esb.len ? "; " : "", label, delta_dropped);
        }
        kag_json_obj_set_str(mr, "error", esb.len ? esb.data : "display mode failed");
        bench_sb_free(&esb);
    }
    return mr;
}

static kag_json_t *bench_display(const bench_tx_t *tx, const bench_caps_t *caps,
                                 bool quick, bool quiet) {
    if (!caps || !caps->display) {
        if (!quiet) printf("[display] skipped (endpoint not present on running firmware)\n");
        kag_json_t *sk = kag_json_object();
        kag_json_obj_set_bool(sk, "ok", true);
        kag_json_obj_set_bool(sk, "skipped", true);
        kag_json_obj_set_str(sk, "reason", "endpoint not present on running firmware");
        return sk;
    }

    int n_frames = quick ? 10 : 20;
    if (!quiet) {
        printf("[display] :%u/ws/display fullscreen x%d + PiP x%d\n",
               (unsigned int)tx->display_port, n_frames, n_frames);
    }

    char errbuf[256] = { 0 };
    double t_st = bench_now_s();
    int st_d = 0;
    kag_json_t *disp_info = NULL;
    if (bench_tx_http_json(tx, "GET", "/api/display", NULL, 0, &st_d, &disp_info, errbuf, sizeof(errbuf)) != 0) {
        return bench_suite_fail(errbuf);
    }
    double status_ms = (bench_now_s() - t_st) * 1000.0;
    if (st_d != 200) {
        kag_json_free(disp_info);
        kag_json_t *sk = kag_json_object();
        kag_json_obj_set_bool(sk, "ok", true);
        kag_json_obj_set_bool(sk, "skipped", true);
        kag_json_obj_set_str(sk, "reason", "endpoint not present on running firmware");
        return sk;
    }

    bench_mem_t mem_before;
    if (bench_tx_get_mem(tx, &mem_before, errbuf, sizeof(errbuf)) != 0) {
        kag_json_free(disp_info);
        return bench_suite_fail(errbuf);
    }

    uint8_t *fs_jpegs[24] = { 0 };
    size_t   fs_lens[24]  = { 0 };
    uint8_t *pp_jpegs[24] = { 0 };
    size_t   pp_lens[24]  = { 0 };
    bool gen_ok = true;
    for (int i = 0; i < n_frames; i++) {
        if (kag_make_synthetic_jpeg(640, 384, i, 72, &fs_jpegs[i], &fs_lens[i]) != 0 ||
            kag_make_synthetic_jpeg(640, 528, i + 100, 72, &pp_jpegs[i], &pp_lens[i]) != 0) {
            gen_ok = false;
            break;
        }
    }
    if (!gen_ok) {
        for (int i = 0; i < n_frames; i++) { free(fs_jpegs[i]); free(pp_jpegs[i]); }
        kag_json_free(disp_info);
        return bench_suite_fail("failed generating display test JPEGs");
    }

    kag_ws_t ws;
    if (kag_ws_connect(&ws, tx->ip, tx->display_port, "/ws/display",
                       tx->token[0] ? tx->token : NULL, 10000, errbuf, sizeof(errbuf)) != KAG_NET_OK) {
        for (int i = 0; i < n_frames; i++) { free(fs_jpegs[i]); free(pp_jpegs[i]); }
        kag_json_free(disp_info);
        return bench_suite_fail(errbuf);
    }

    kag_json_t *fs_res = NULL;
    kag_json_t *pip_res = NULL;
    char *ready_txt = NULL;
    size_t ready_len = 0;
    if (kag_ws_recv_text(&ws, &ready_txt, &ready_len, 10000) != KAG_NET_OK) {
        kag_ws_close(&ws);
        for (int i = 0; i < n_frames; i++) { free(fs_jpegs[i]); free(pp_jpegs[i]); }
        kag_json_free(disp_info);
        return bench_suite_fail("no /ws/display ready greeting");
    }
    kag_json_t *ready = kag_json_parse(ready_txt, ready_len, NULL);
    free(ready_txt);
    bool ready_ok = (ready && strcmp(kag_json_get_str(ready, "type", ""), "ready") == 0);
    kag_json_free(ready);
    if (!ready_ok) {
        kag_ws_close(&ws);
        for (int i = 0; i < n_frames; i++) { free(fs_jpegs[i]); free(pp_jpegs[i]); }
        kag_json_free(disp_info);
        return bench_suite_fail("unexpected /ws/display greeting");
    }

    fs_res = bench_display_push_mode(&ws, fs_jpegs, fs_lens, n_frames, false, "Fullscreen", 0);
    pip_res = bench_display_push_mode(&ws, pp_jpegs, pp_lens, n_frames, true, "PiP", (uint16_t)n_frames);
    (void)kag_ws_send_text(&ws, "{\"type\":\"stop\"}", 15);
    kag_ws_close(&ws);
    for (int i = 0; i < n_frames; i++) { free(fs_jpegs[i]); free(pp_jpegs[i]); }

    bench_sleep_ms(450);
    int st_after = 0;
    kag_json_t *after_disp = NULL;
    (void)bench_tx_http_json(tx, "GET", "/api/display", NULL, 0, &st_after, &after_disp, NULL, 0);
    bench_mem_t mem_after;
    if (bench_tx_get_mem(tx, &mem_after, errbuf, sizeof(errbuf)) != 0) {
        kag_json_free(after_disp);
        kag_json_free(disp_info);
        kag_json_free(fs_res);
        kag_json_free(pip_res);
        return bench_suite_fail(errbuf);
    }

    bool closed_cleanly = (st_after == 200 && kag_json_is_object(after_disp) &&
                           kag_json_get_bool(after_disp, "ok", false) &&
                           !kag_json_get_bool(after_disp, "active", false));
    kag_json_free(after_disp);

    bool fs_ok = kag_json_get_bool(fs_res, "ok", false);
    bool pip_ok = kag_json_get_bool(pip_res, "ok", false);
    bool disp_ok = (fs_ok && pip_ok && closed_cleanly);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", disp_ok);
    kag_json_obj_set_num(res, "status_ms", bench_round_dec(status_ms, 2));
    kag_json_obj_set(res, "initial_status", disp_info);
    kag_json_obj_set(res, "fullscreen", fs_res);
    kag_json_obj_set(res, "pip", pip_res);
    kag_json_obj_set_bool(res, "closed_cleanly", closed_cleanly);
    kag_json_obj_set_int(res, "psram_delta_kb", mem_after.free_psram_kb - mem_before.free_psram_kb);

    if (!disp_ok) {
        bench_sb_t esb;
        bench_sb_init(&esb);
        if (!fs_ok) bench_sb_puts(&esb, kag_json_get_str(fs_res, "error", "fullscreen mode failed"));
        if (!pip_ok) {
            bench_sb_printf(&esb, "%s%s", esb.len ? "; " : "",
                            kag_json_get_str(pip_res, "error", "pip mode failed"));
        }
        if (!closed_cleanly) {
            bench_sb_printf(&esb, "%sdisplay stream did not close cleanly (status=%d)",
                            esb.len ? "; " : "", st_after);
        }
        kag_json_obj_set_str(res, "error", esb.len ? esb.data : "display check failed");
        bench_sb_free(&esb);
    }
    return res;
}

/* ============================================================================
 * Comparison & Regression Engine (--compare) — 100% Parity + All 10 R2 Fixes
 * ============================================================================ */

typedef struct {
    char metric[128];
    char baseline[64];
    char current[64];
    char delta[128];
    char status[16];
    char note[256];
} bench_cmp_row_t;

typedef struct {
    bool               passed;
    bool               strict_net;
    int                pass_cnt;
    int                warn_cnt;
    int                fail_cnt;
    int                new_cnt;
    int                skip_cnt;
    bench_thresholds_t thresholds;
} bench_cmp_summary_t;

typedef struct {
    bench_cmp_row_t    *rows;
    size_t              count;
    size_t              cap;
    bench_cmp_summary_t summary;
} bench_cmp_result_t;

static void bench_cmp_free(bench_cmp_result_t *res) {
    if (!res) return;
    free(res->rows);
    res->rows = NULL;
    res->count = 0;
    res->cap = 0;
}

typedef enum {
    CMP_VAL_NONE = 0,
    CMP_VAL_BOOL,
    CMP_VAL_INT,
    CMP_VAL_FLOAT,
    CMP_VAL_STR,
} cmp_val_kind_t;

typedef struct {
    cmp_val_kind_t kind;
    bool           b;
    int64_t        i;
    double         f;
    const char    *s;
} cmp_val_t;

static cmp_val_t cv_none(void)          { cmp_val_t v; memset(&v, 0, sizeof(v)); v.kind = CMP_VAL_NONE; return v; }
static cmp_val_t cv_bool(bool b)        { cmp_val_t v; memset(&v, 0, sizeof(v)); v.kind = CMP_VAL_BOOL; v.b = b; return v; }
static cmp_val_t cv_int(int64_t i)      { cmp_val_t v; memset(&v, 0, sizeof(v)); v.kind = CMP_VAL_INT; v.i = i; return v; }
static cmp_val_t cv_float(double f)     { cmp_val_t v; memset(&v, 0, sizeof(v)); v.kind = CMP_VAL_FLOAT; v.f = f; return v; }
static cmp_val_t cv_str(const char *s)  { cmp_val_t v; memset(&v, 0, sizeof(v)); v.kind = CMP_VAL_STR; v.s = s ? s : ""; return v; }

static void cmp_fmt_val(cmp_val_t v, const char *unit, char *out, size_t cap) {
    const char *u = unit ? unit : "";
    switch (v.kind) {
        case CMP_VAL_NONE:  snprintf(out, cap, "n/a"); break;
        case CMP_VAL_BOOL:  snprintf(out, cap, "%s%s", v.b ? "True" : "False", u); break;
        case CMP_VAL_INT:   snprintf(out, cap, "%" PRId64 "%s", v.i, u); break;
        case CMP_VAL_FLOAT: {
            double x = fabs(v.f) < 1e-12 ? 0.0 : v.f;
            snprintf(out, cap, "%.2f%s", x, u);
            break;
        }
        case CMP_VAL_STR:   snprintf(out, cap, "%s%s", v.s, u); break;
    }
}

static bool cmp_val_is_num(cmp_val_t v) {
    return v.kind == CMP_VAL_INT || v.kind == CMP_VAL_FLOAT;
}

static void cmp_add_row(bench_cmp_result_t *res, const char *metric,
                        cmp_val_t bval, cmp_val_t cval, const char *unit,
                        const char *status, const char *note) {
    if (res->count == res->cap) {
        size_t ncap = res->cap ? res->cap * 2 : 64;
        bench_cmp_row_t *nr = (bench_cmp_row_t *)realloc(res->rows, ncap * sizeof(*nr));
        if (!nr) return;
        res->rows = nr;
        res->cap = ncap;
    }
    bench_cmp_row_t *row = &res->rows[res->count++];
    memset(row, 0, sizeof(*row));
    const char *u = unit ? unit : "";
    const char *nstr = note ? note : "";
    snprintf(row->metric, sizeof(row->metric), "%s", metric);
    cmp_fmt_val(bval, u, row->baseline, sizeof(row->baseline));
    cmp_fmt_val(cval, u, row->current, sizeof(row->current));
    snprintf(row->status, sizeof(row->status), "%s", status);
    snprintf(row->note, sizeof(row->note), "%s", nstr);

    if (cmp_val_is_num(bval) && cmp_val_is_num(cval)) {
        bool is_float = (bval.kind == CMP_VAL_FLOAT || cval.kind == CMP_VAL_FLOAT);
        double bd = (bval.kind == CMP_VAL_INT) ? (double)bval.i : bval.f;
        double cd = (cval.kind == CMP_VAL_INT) ? (double)cval.i : cval.f;
        if (is_float) {
            double diff = cd - bd;
            if (fabs(diff) < 1e-12) diff = 0.0;
            if (bd != 0.0) {
                double pct = (diff / fabs(bd)) * 100.0;
                if (fabs(pct) < 1e-12) pct = 0.0;
                snprintf(row->delta, sizeof(row->delta), "%+.2f%s (%+.1f%%)", diff, u, pct);
            } else {
                snprintf(row->delta, sizeof(row->delta), "%+.2f%s", diff, u);
            }
        } else {
            int64_t diff = cval.i - bval.i;
            if (bval.i != 0) {
                double pct = ((double)diff / fabs((double)bval.i)) * 100.0;
                if (fabs(pct) < 1e-12) pct = 0.0;
                snprintf(row->delta, sizeof(row->delta), "%+" PRId64 "%s (%+.1f%%)", diff, u, pct);
            } else {
                snprintf(row->delta, sizeof(row->delta), "%+" PRId64 "%s", diff, u);
            }
        }
    } else {
        snprintf(row->delta, sizeof(row->delta), "%s", nstr[0] ? nstr : "-");
    }
}

static bool json_opt_num(const kag_json_t *obj, const char *key, double *out) {
    kag_json_t *v = kag_json_get(obj, key);
    if (!v || !kag_json_is_number(v)) return false;
    *out = kag_json_as_num(v, 0.0);
    return true;
}

static bool json_opt_int(const kag_json_t *obj, const char *key, int64_t *out) {
    kag_json_t *v = kag_json_get(obj, key);
    if (!v || !kag_json_is_number(v)) return false;
    *out = kag_json_is_int(v) ? kag_json_as_int(v, 0) : (int64_t)llround(kag_json_as_num(v, 0.0));
    return true;
}

static bool json_obj_absent_or_skipped(const kag_json_t *obj) {
    if (!obj || !kag_json_is_object(obj) || kag_json_len(obj) == 0) return true;
    return kag_json_get_bool(obj, "skipped", false);
}

static void cmp_check_render_fps_j(bench_cmp_result_t *res, const bench_thresholds_t *th,
                                   const char *metric,
                                   const kag_json_t *b_sc, const kag_json_t *c_sc) {
    double bval = 0.0, cval = 0.0, b_draw_us = 0.0, c_draw_us = 0.0;
    bool has_b = json_opt_num(b_sc, "fps", &bval);
    bool has_c = json_opt_num(c_sc, "fps", &cval);
    bool has_bd = json_opt_num(b_sc, "draw_us", &b_draw_us);
    bool has_cd = json_opt_num(c_sc, "draw_us", &c_draw_us);
    if (!has_b || !has_c) return;
    if (bval <= 0.0) {
        cmp_add_row(res, metric, cv_float(bval), cv_float(cval), " fps", "NEW", "");
        return;
    }
    double drop = bval - cval;
    double drop_pct = (drop / bval) * 100.0;
    bool draw_regressed = true;
    if (has_bd && has_cd && b_draw_us > 0.0) {
        draw_regressed = ((c_draw_us - b_draw_us) / b_draw_us) > 0.10;
    }
    const char *st = "PASS";
    char note[128] = { 0 };
    if (drop_pct > th->fps_drop_fail_pct && drop > th->fps_drop_min_abs) {
        if (draw_regressed || drop_pct > th->fps_drop_vsync_fail_pct) {
            st = "FAIL";
            snprintf(note, sizeof(note), "FPS drop %.1f%% > %.0f%%", drop_pct, th->fps_drop_fail_pct);
        } else {
            st = "WARN";
            snprintf(note, sizeof(note), "vsync boundary jitter (%.1f%%, draw_us steady)", drop_pct);
        }
    } else if (drop_pct > th->fps_drop_warn_pct && drop > (th->fps_drop_min_abs * 0.5)) {
        st = "WARN";
        snprintf(note, sizeof(note), "FPS drop %.1f%% > %.0f%%", drop_pct, th->fps_drop_warn_pct);
    }
    cmp_add_row(res, metric, cv_float(bval), cv_float(cval), " fps", st, note);
}

static void cmp_check_stream_fps(bench_cmp_result_t *res, const bench_thresholds_t *th,
                                 bool strict_net, const char *metric,
                                 bool has_b, double bval, bool has_c, double cval,
                                 double min_floor_fps, bool wifi_bound) {
    if (!has_b || !has_c) return;
    if (bval <= 0.0) {
        cmp_add_row(res, metric, cv_float(bval), cv_float(cval), " fps", "NEW", "");
        return;
    }
    double drop = bval - cval;
    double drop_pct = (drop / bval) * 100.0;
    double fail_pct = (strict_net || !wifi_bound) ? th->fps_drop_fail_pct : th->wifi_stream_fps_drop_fail_pct;
    const char *st = "PASS";
    char note[128] = { 0 };
    if (cval < min_floor_fps || (drop_pct > fail_pct && drop > th->fps_drop_min_abs)) {
        st = "FAIL";
        snprintf(note, sizeof(note), "FPS drop %.1f%% (min %.1f fps)", drop_pct, min_floor_fps);
    } else if (drop_pct > th->fps_drop_fail_pct && drop > th->fps_drop_min_abs) {
        st = "WARN";
        snprintf(note, sizeof(note), "Wi-Fi stream jitter (%.1f%%)", drop_pct);
    } else if (drop_pct > th->fps_drop_warn_pct && drop > (th->fps_drop_min_abs * 0.5)) {
        st = "WARN";
        snprintf(note, sizeof(note), "FPS drop %.1f%%", drop_pct);
    }
    cmp_add_row(res, metric, cv_float(bval), cv_float(cval), " fps", st, note);
}

static void cmp_check_stream_fps_j(bench_cmp_result_t *res, const bench_thresholds_t *th,
                                   bool strict_net, const char *metric,
                                   const kag_json_t *bobj, const kag_json_t *cobj,
                                   const char *key, double min_floor_fps, bool wifi_bound) {
    double bval = 0.0, cval = 0.0;
    bool has_b = json_opt_num(bobj, key, &bval);
    bool has_c = json_opt_num(cobj, key, &cval);
    cmp_check_stream_fps(res, th, strict_net, metric, has_b, bval, has_c, cval,
                         min_floor_fps, wifi_bound);
}

static void cmp_check_latency_j(bench_cmp_result_t *res, const bench_thresholds_t *th,
                                bool strict_net, const char *metric,
                                const kag_json_t *bobj, const kag_json_t *cobj,
                                const char *key, const char *kind) {
    double bval = 0.0, cval = 0.0;
    bool has_b = json_opt_num(bobj, key, &bval);
    bool has_c = json_opt_num(cobj, key, &cval);
    if (!has_b || !has_c) return;
    /* F-10: Zero or non-positive baseline reports NEW rather than misleading 0% PASS. */
    if (bval <= 0.0) {
        cmp_add_row(res, metric, cv_float(bval), cv_float(cval), " ms", "NEW", "no positive baseline");
        return;
    }
    double inc = cval - bval;
    double inc_pct = (inc / bval) * 100.0;
    const char *st = "PASS";
    char note[128] = { 0 };

    if (strict_net) {
        if (inc_pct > th->latency_reg_fail_pct && inc > th->latency_reg_min_ms) {
            st = "FAIL";
            snprintf(note, sizeof(note), "+%.1fms (+%.1f%%)", inc, inc_pct);
        } else if (inc_pct > th->latency_reg_warn_pct && inc > (th->latency_reg_min_ms * 0.65)) {
            st = "WARN";
            snprintf(note, sizeof(note), "+%.1fms (+%.1f%%)", inc, inc_pct);
        }
    } else if (strcmp(kind, "p95") == 0) {
        if (inc_pct > th->latency_reg_fail_pct && inc > th->wifi_rpc_fail_floor_ms) {
            st = "WARN";
            snprintf(note, sizeof(note), "Wi-Fi tail +%.1fms", inc);
        }
    } else {
        double fail_floor = (strcmp(kind, "bulk") == 0) ? th->wifi_bulk_fail_floor_ms : th->wifi_rpc_fail_floor_ms;
        if (inc_pct > 100.0 && inc > fail_floor) {
            st = "FAIL";
            snprintf(note, sizeof(note), "severe +%.1fms (+%.1f%%)", inc, inc_pct);
        } else if (inc_pct > th->latency_reg_fail_pct && inc > th->latency_reg_min_ms) {
            st = "WARN";
            snprintf(note, sizeof(note), "+%.1fms (+%.1f%%)", inc, inc_pct);
        }
    }
    cmp_add_row(res, metric, cv_float(bval), cv_float(cval), " ms", st, note);
}

static void cmp_check_draw_us_j(bench_cmp_result_t *res, const bench_thresholds_t *th,
                                const char *metric,
                                const kag_json_t *bobj, const kag_json_t *cobj,
                                const char *key) {
    int64_t bval = 0, cval = 0;
    bool has_b = json_opt_int(bobj, key, &bval);
    bool has_c = json_opt_int(cobj, key, &cval);
    if (!has_b || !has_c) return;
    /* F-10: Zero or non-positive baseline reports NEW rather than misleading 0% PASS. */
    if (bval <= 0) {
        cmp_add_row(res, metric, cv_int(bval), cv_int(cval), " us", "NEW", "no positive baseline");
        return;
    }
    int64_t inc = cval - bval;
    double inc_pct = ((double)inc / (double)bval) * 100.0;
    const char *st = "PASS";
    char note[128] = { 0 };
    if (inc_pct > th->draw_us_reg_fail_pct && (double)inc > th->draw_us_min_abs) {
        st = "FAIL";
        snprintf(note, sizeof(note), "+%" PRId64 "us (+%.1f%%)", inc, inc_pct);
    } else if (inc_pct > th->draw_us_reg_warn_pct && (double)inc > (th->draw_us_min_abs * 0.5)) {
        st = "WARN";
        snprintf(note, sizeof(note), "+%" PRId64 "us (+%.1f%%)", inc, inc_pct);
    }
    cmp_add_row(res, metric, cv_int(bval), cv_int(cval), " us", st, note);
}

static void cmp_check_psram_delta_j(bench_cmp_result_t *res, const bench_thresholds_t *th,
                                    const char *metric,
                                    const kag_json_t *bobj, const kag_json_t *cobj,
                                    const char *key) {
    int64_t bval = 0, cval = 0;
    bool has_b = bobj ? json_opt_int(bobj, key, &bval) : false;
    bool has_c = cobj ? json_opt_int(cobj, key, &cval) : false;
    if (!has_c) return;
    int64_t leak_kb = -cval;
    const char *st = "PASS";
    char note[128] = { 0 };
    if (leak_kb > th->psram_leak_fail_kb) {
        st = "FAIL";
        snprintf(note, sizeof(note), "PSRAM leak %" PRId64 " KB > %d KB", leak_kb, th->psram_leak_fail_kb);
    } else if (leak_kb > th->psram_leak_warn_kb) {
        st = "WARN";
        snprintf(note, sizeof(note), "PSRAM leak %" PRId64 " KB > %d KB", leak_kb, th->psram_leak_warn_kb);
    } else if (!has_b) {
        snprintf(note, sizeof(note), "%+" PRId64 " KB", cval);
    }
    cmp_add_row(res, metric, has_b ? cv_int(bval) : cv_none(), cv_int(cval), " KB", st, note);
}

static void cmp_check_internal_delta_j(bench_cmp_result_t *res, const bench_thresholds_t *th,
                                       const char *metric,
                                       const kag_json_t *bobj, const kag_json_t *cobj,
                                       const char *key) {
    int64_t bval = 0, cval = 0;
    bool has_b = bobj ? json_opt_int(bobj, key, &bval) : false;
    bool has_c = cobj ? json_opt_int(cobj, key, &cval) : false;
    if (!has_c) return;
    int64_t leak_kb = -cval;
    int warn_kb = th->internal_leak_warn_kb;
    int fail_kb = th->internal_leak_fail_kb;
    const char *st = "PASS";
    char note[128] = { 0 };
    if (leak_kb > fail_kb) {
        st = "FAIL";
        snprintf(note, sizeof(note), "Internal RAM leak %" PRId64 " KB > %d KB", leak_kb, fail_kb);
    } else if (leak_kb > warn_kb) {
        st = "WARN";
        snprintf(note, sizeof(note), "Internal RAM leak %" PRId64 " KB > %d KB", leak_kb, warn_kb);
    } else if (!has_b) {
        snprintf(note, sizeof(note), "%+" PRId64 " KB", cval);
    }
    cmp_add_row(res, metric, has_b ? cv_int(bval) : cv_none(), cv_int(cval), " KB", st, note);
}

static int64_t cmp_extract_disp_delta(const kag_json_t *suite_d, const kag_json_t *mode_d,
                                      const char *mode_name, const char *delta_key,
                                      const char *cum_key) {
    int64_t v = 0;
    if (json_opt_int(mode_d, delta_key, &v)) return v;
    int64_t cur_cum = kag_json_get_int(mode_d, cum_key, 0);
    if (strcmp(mode_name, "pip") == 0 && kag_json_is_object(suite_d)) {
        kag_json_t *fs_prev = kag_json_get(suite_d, "fullscreen");
        if (kag_json_is_object(fs_prev) && kag_json_has(fs_prev, cum_key)) {
            int64_t fs_cum = kag_json_get_int(fs_prev, cum_key, 0);
            if (cur_cum >= fs_cum) return cur_cum - fs_cum;
        }
    }
    return cur_cum;
}

static void cmp_check_display_mode_health(bench_cmp_result_t *res, const char *mode_name,
                                          const kag_json_t *bs_disp, const kag_json_t *cs_disp) {
    kag_json_t *bm = kag_json_is_object(bs_disp) ? kag_json_get(bs_disp, mode_name) : NULL;
    kag_json_t *cm = kag_json_is_object(cs_disp) ? kag_json_get(cs_disp, mode_name) : NULL;
    if (!cm || !kag_json_is_object(cm) || kag_json_len(cm) == 0) return;
    bool has_b = (bm && kag_json_is_object(bm) && kag_json_len(bm) > 0);
    char mname[128];

    /* Guard explicit display.<mode>.ok == false even if display.ok was left true. */
    if (kag_json_has(cm, "ok") && !kag_json_get_bool(cm, "ok", true)) {
        snprintf(mname, sizeof(mname), "display.%s.ok", mode_name);
        cmp_add_row(res, mname, has_b ? cv_bool(true) : cv_none(), cv_bool(false), "",
                    "FAIL", kag_json_get_str(cm, "error", "display mode failed"));
    }
    if (kag_json_has(cm, "config_ack_ok")) {
        bool ack_ok = kag_json_get_bool(cm, "config_ack_ok", false);
        snprintf(mname, sizeof(mname), "display.%s.config_ack", mode_name);
        cmp_add_row(res, mname, has_b ? cv_bool(true) : cv_none(), cv_bool(ack_ok), "",
                    ack_ok ? "PASS" : "FAIL", ack_ok ? "" : "missing/mismatched config_ack");
    }
    if (kag_json_has(cm, "pong_ok")) {
        bool pong_ok = kag_json_get_bool(cm, "pong_ok", false);
        snprintf(mname, sizeof(mname), "display.%s.pong", mode_name);
        cmp_add_row(res, mname, has_b ? cv_bool(true) : cv_none(), cv_bool(pong_ok), "",
                    pong_ok ? "PASS" : "FAIL", pong_ok ? "" : "missing pong response");
    }

    int64_t d_frames = cmp_extract_disp_delta(cs_disp, cm, mode_name, "delta_frames", "device_frames");
    int64_t b_frames = has_b ? cmp_extract_disp_delta(bs_disp, bm, mode_name, "delta_frames", "device_frames") : 0;
    snprintf(mname, sizeof(mname), "display.%s.delta_frames", mode_name);
    char note[128] = { 0 };
    if (d_frames <= 0) snprintf(note, sizeof(note), "delta_frames=%" PRId64 " <= 0", d_frames);
    cmp_add_row(res, mname, has_b ? cv_int(b_frames) : cv_none(), cv_int(d_frames), "",
                d_frames > 0 ? "PASS" : "FAIL", note);

    int64_t d_dropped = cmp_extract_disp_delta(cs_disp, cm, mode_name, "delta_dropped", "device_dropped");
    int64_t b_dropped = has_b ? cmp_extract_disp_delta(bs_disp, bm, mode_name, "delta_dropped", "device_dropped") : 0;
    snprintf(mname, sizeof(mname), "display.%s.delta_dropped", mode_name);
    note[0] = '\0';
    if (d_dropped != 0) snprintf(note, sizeof(note), "dropped %" PRId64 " frame(s)", d_dropped);
    cmp_add_row(res, mname, has_b ? cv_int(b_dropped) : cv_none(), cv_int(d_dropped), "",
                d_dropped == 0 ? "PASS" : "FAIL", note);
}

static void bench_compare_reports(const kag_json_t *baseline, const kag_json_t *current,
                                  const bench_thresholds_t *thresholds_opt, bool strict_net,
                                  bench_cmp_result_t *out) {
    memset(out, 0, sizeof(*out));
    bench_thresholds_t th = thresholds_opt ? *thresholds_opt : BENCH_DEFAULT_THRESHOLDS;
    out->summary.thresholds = th;
    out->summary.strict_net = strict_net;

    kag_json_t *b_suites = kag_json_get(baseline, "suites");
    kag_json_t *c_suites = kag_json_get(current, "suites");

    if (kag_json_is_object(c_suites)) {
        size_t ns = kag_json_len(c_suites);
        for (size_t si = 0; si < ns; si++) {
            const char *sname = kag_json_obj_key(c_suites, si);
            kag_json_t *cs = kag_json_obj_val(c_suites, si);
            if (!sname || !kag_json_is_object(cs)) continue;

            kag_json_t *bs = kag_json_is_object(b_suites) ? kag_json_get(b_suites, sname) : NULL;
            if (kag_json_get_bool(cs, "skipped", false)) {
                bool b_skip = (kag_json_is_object(bs) && kag_json_get_bool(bs, "skipped", false));
                cmp_add_row(out, sname, cv_str(b_skip ? "skipped" : "-"), cv_str("skipped"),
                            "", "SKIP", kag_json_get_str(cs, "reason", ""));
                continue;
            }
            if (!kag_json_get_bool(cs, "ok", false)) {
                char mname[128];
                snprintf(mname, sizeof(mname), "%s.ok", sname);
                cmp_add_row(out, mname, cv_bool(true), cv_bool(false), "", "FAIL",
                            kag_json_get_str(cs, "error", "suite failed"));
            }

            if (json_obj_absent_or_skipped(bs)) {
                cmp_add_row(out, sname, cv_str("skipped"), cv_str("present"), "",
                            "NEW", "new suite on current firmware");
                {
                    char mname[128];
                    snprintf(mname, sizeof(mname), "%s.psram_delta_kb", sname);
                    cmp_check_psram_delta_j(out, &th, mname, NULL, cs, "psram_delta_kb");
                }
                if (strcmp(sname, "camera") == 0) {
                    kag_json_t *cmc = kag_json_get(cs, "multi_consumer");
                    if (kag_json_is_object(cmc)) {
                        cmp_check_psram_delta_j(out, &th, "camera.multi.psram_delta_kb",
                                                NULL, cmc, "psram_delta_kb");
                    }
                } else if (strcmp(sname, "voice") == 0) {
                    kag_json_t *cd = kag_json_get(cs, "duplex");
                    if (kag_json_is_object(cd)) {
                        cmp_check_psram_delta_j(out, &th, "voice.duplex.psram_delta_kb",
                                                NULL, cd, "psram_delta_kb");
                    }
                } else if (strcmp(sname, "media") == 0) {
                    static const char *const subs[] = { "jpeg", "vcaf", "pip", "pack_swap" };
                    for (size_t k = 0; k < 4; k++) {
                        kag_json_t *sub_d = kag_json_get(cs, subs[k]);
                        if (kag_json_is_object(sub_d) && !kag_json_get_bool(sub_d, "skipped", false)) {
                            char mname[128];
                            snprintf(mname, sizeof(mname), "media.%s.psram_delta_kb", subs[k]);
                            cmp_check_psram_delta_j(out, &th, mname, NULL, sub_d, "psram_delta_kb");
                        }
                    }
                    kag_json_t *cpip = kag_json_get(cs, "pip");
                    if (kag_json_is_object(cpip) && kag_json_len(cpip) > 0 &&
                        !kag_json_get_bool(cpip, "skipped", false)) {
                        bool pip_ok = kag_json_get_bool(cpip, "ok", false);
                        bool pip_rep = kag_json_get_bool(cpip, "pip_reported", false);
                        cmp_add_row(out, "media.pip.ok", cv_none(), cv_bool(pip_ok), "",
                                    pip_ok ? "PASS" : "FAIL",
                                    pip_ok ? "" : kag_json_get_str(cpip, "error", "PiP failed"));
                        cmp_add_row(out, "media.pip.pip_reported", cv_none(), cv_bool(pip_rep), "",
                                    pip_rep ? "PASS" : "FAIL",
                                    pip_rep ? "" : "firmware did not report pip=true");
                    }
                } else if (strcmp(sname, "display") == 0) {
                    cmp_check_display_mode_health(out, "fullscreen", NULL, cs);
                    cmp_check_display_mode_health(out, "pip", NULL, cs);
                }
                continue;
            }

            if (strcmp(sname, "net") == 0) {
                static const char *const nkeys[] = {
                    "tcp_ping", "tcp_express", "tcp_state", "ws_ping", "http_info", "http_cmd"
                };
                for (size_t k = 0; k < 6; k++) {
                    kag_json_t *bo = kag_json_get(bs, nkeys[k]);
                    kag_json_t *co = kag_json_get(cs, nkeys[k]);
                    char mname[128];
                    snprintf(mname, sizeof(mname), "net.%s.p50", nkeys[k]);
                    cmp_check_latency_j(out, &th, strict_net, mname, bo, co, "p50_ms", "rpc");
                    snprintf(mname, sizeof(mname), "net.%s.p95", nkeys[k]);
                    cmp_check_latency_j(out, &th, strict_net, mname, bo, co, "p95_ms", "p95");
                }
            } else if (strcmp(sname, "render") == 0) {
                kag_json_t *bsc = kag_json_get(bs, "scenes");
                kag_json_t *csc = kag_json_get(cs, "scenes");
                if (kag_json_is_object(csc)) {
                    size_t nsc = kag_json_len(csc);
                    for (size_t k = 0; k < nsc; k++) {
                        const char *sc_name = kag_json_obj_key(csc, k);
                        kag_json_t *sc = kag_json_obj_val(csc, k);
                        if (!sc_name || !kag_json_is_object(sc)) continue;
                        char mname[128];
                        if (kag_json_get_bool(sc, "skipped", false)) {
                            snprintf(mname, sizeof(mname), "render.%s", sc_name);
                            cmp_add_row(out, mname, cv_str("-"), cv_str("skipped"), "",
                                        "SKIP", kag_json_get_str(sc, "reason", ""));
                            continue;
                        }
                        if (strcmp(sc_name, "sleep") == 0) {
                            int64_t sfps = -1, sdraw = -1, sshow = -1;
                            bool zero_ok = (json_opt_int(sc, "fps", &sfps) && sfps == 0 &&
                                            json_opt_int(sc, "draw_us", &sdraw) && sdraw == 0 &&
                                            json_opt_int(sc, "show_us", &sshow) && sshow == 0);
                            cmp_add_row(out, "render.sleep.zero_render", cv_bool(true),
                                        cv_bool(zero_ok), "", zero_ok ? "PASS" : "FAIL", "");
                            kag_json_t *b_sl = kag_json_is_object(bsc) ? kag_json_get(bsc, "sleep") : NULL;
                            cmp_check_latency_j(out, &th, strict_net, "render.sleep.wake_ms",
                                                b_sl, sc, "wake_ms", "rpc");
                            continue;
                        }
                        kag_json_t *b_sc = kag_json_is_object(bsc) ? kag_json_get(bsc, sc_name) : NULL;
                        if (json_obj_absent_or_skipped(b_sc)) {
                            snprintf(mname, sizeof(mname), "render.%s.fps", sc_name);
                            double cfps = 0.0;
                            bool has_cf = json_opt_num(sc, "fps", &cfps);
                            cmp_add_row(out, mname, cv_none(),
                                        has_cf ? cv_float(cfps) : cv_none(),
                                        " fps", "NEW", "");
                            continue;
                        }
                        snprintf(mname, sizeof(mname), "render.%s.fps", sc_name);
                        cmp_check_render_fps_j(out, &th, mname, b_sc, sc);
                        snprintf(mname, sizeof(mname), "render.%s.draw_us", sc_name);
                        cmp_check_draw_us_j(out, &th, mname, b_sc, sc, "draw_us");
                    }
                }
            } else if (strcmp(sname, "camera") == 0) {
                cmp_check_latency_j(out, &th, strict_net, "camera.cold_snapshot_ms",
                                    bs, cs, "cold_snapshot_ms", "bulk");
                cmp_check_latency_j(out, &th, strict_net, "camera.screenshot_ms",
                                    bs, cs, "screenshot_ms", "bulk");
                kag_json_t *bmj = kag_json_get(bs, "mjpeg");
                kag_json_t *cmj = kag_json_get(cs, "mjpeg");
                if (kag_json_is_object(cmj) && kag_json_has(cmj, "all_valid_jpeg") &&
                    !kag_json_get_bool(cmj, "all_valid_jpeg", true)) {
                    cmp_add_row(out, "camera.mjpeg.all_valid_jpeg", cv_bool(true), cv_bool(false),
                                "", "FAIL", "invalid JPEG frame(s)");
                }
                cmp_check_stream_fps_j(out, &th, strict_net, "camera.mjpeg.fps",
                                       bmj, cmj, "fps", 1.0, true);
                kag_json_t *bci = kag_json_is_object(bmj) ? kag_json_get(bmj, "concurrent_info") : NULL;
                kag_json_t *cci = kag_json_is_object(cmj) ? kag_json_get(cmj, "concurrent_info") : NULL;
                cmp_check_latency_j(out, &th, strict_net, "camera.mjpeg.conc_info_p50",
                                    bci, cci, "p50_ms", "rpc");
                kag_json_t *bmc = kag_json_get(bs, "multi_consumer");
                kag_json_t *cmc = kag_json_get(cs, "multi_consumer");
                cmp_check_latency_j(out, &th, strict_net, "camera.multi.warm_snapshot_ms",
                                    bmc, cmc, "warm_snapshot_ms", "bulk");
                cmp_check_psram_delta_j(out, &th, "camera.psram_delta_kb",
                                        bs, cs, "psram_delta_kb");
            } else if (strcmp(sname, "voice") == 0) {
                cmp_check_latency_j(out, &th, strict_net, "voice.mic_300ms_latency_ms",
                                    bs, cs, "mic_300ms_latency_ms", "bulk");
                cmp_check_latency_j(out, &th, strict_net, "voice.ptt_stop_ms",
                                    bs, cs, "ptt_stop_ms", "bulk");
                cmp_check_latency_j(out, &th, strict_net, "voice.speak_async_ms",
                                    bs, cs, "speak_async_ms", "bulk");
                cmp_check_latency_j(out, &th, strict_net, "voice.speak_stop_ms",
                                    bs, cs, "speak_stop_ms", "bulk");
                kag_json_t *bd = kag_json_get(bs, "duplex");
                kag_json_t *cd = kag_json_get(cs, "duplex");
                cmp_check_stream_fps_j(out, &th, strict_net, "voice.duplex.up_fps",
                                       bd, cd, "up_fps", 15.0, true);
                cmp_check_latency_j(out, &th, strict_net, "voice.duplex.barge_in_ack_ms",
                                    bd, cd, "barge_in_ack_ms", "bulk");
                int64_t bdisc = kag_json_get_int(bd, "disconnects", 0);
                int64_t cdisc = kag_json_get_int(cd, "disconnects", 0);
                cmp_add_row(out, "voice.duplex.disconnects", cv_int(bdisc), cv_int(cdisc), "",
                            cdisc == 0 ? "PASS" : "FAIL", "");
                int64_t bstale = kag_json_get_int(bd, "stale_dropped", 0);
                int64_t cstale = kag_json_get_int(cd, "stale_dropped", 0);
                cmp_add_row(out, "voice.duplex.stale_dropped", cv_int(bstale), cv_int(cstale), "",
                            cstale >= 5 ? "PASS" : "FAIL", "");
                cmp_check_psram_delta_j(out, &th, "voice.duplex.psram_delta_kb",
                                        bd, cd, "psram_delta_kb");
            } else if (strcmp(sname, "agent") == 0) {
                cmp_check_latency_j(out, &th, strict_net, "agent.activity.p50",
                                    kag_json_get(bs, "activity"), kag_json_get(cs, "activity"),
                                    "p50_ms", "rpc");
                cmp_check_latency_j(out, &th, strict_net, "agent.perform.p50",
                                    kag_json_get(bs, "perform"), kag_json_get(cs, "perform"),
                                    "p50_ms", "rpc");
                cmp_check_latency_j(out, &th, strict_net, "agent.get_agent.p50",
                                    kag_json_get(bs, "get_agent"), kag_json_get(cs, "get_agent"),
                                    "p50_ms", "rpc");
                bool pre_ok = kag_json_get_bool(cs, "preemption_verified", false);
                cmp_add_row(out, "agent.preemption_verified", cv_bool(true), cv_bool(pre_ok), "",
                            pre_ok ? "PASS" : "FAIL", "");
                cmp_check_psram_delta_j(out, &th, "agent.psram_delta_kb",
                                        bs, cs, "psram_delta_kb");
            } else if (strcmp(sname, "media") == 0) {
                double cv = 0.0;
                kag_json_t *bj = kag_json_get(bs, "jpeg"), *cj = kag_json_get(cs, "jpeg");
                cmp_check_latency_j(out, &th, strict_net, "media.jpeg.upload_ms",
                                    bj, cj, "upload_ms", "bulk");
                cmp_check_psram_delta_j(out, &th, "media.jpeg.psram_delta_kb",
                                        bj, cj, "psram_delta_kb");
                kag_json_t *bv_j = kag_json_get(bs, "vcaf"), *cv_j = kag_json_get(cs, "vcaf");
                cmp_check_latency_j(out, &th, strict_net, "media.vcaf.upload_ms",
                                    bv_j, cv_j, "upload_ms", "bulk");
                cmp_check_psram_delta_j(out, &th, "media.vcaf.psram_delta_kb",
                                        bv_j, cv_j, "psram_delta_kb");

                kag_json_t *bpip = kag_json_get(bs, "pip");
                kag_json_t *cpip = kag_json_get(cs, "pip");
                if (kag_json_is_object(cpip) && kag_json_get_bool(cpip, "skipped", false)) {
                    cmp_add_row(out, "media.pip", cv_str("-"), cv_str("skipped"), "",
                                "SKIP", kag_json_get_str(cpip, "reason", ""));
                } else if ((kag_json_is_object(cpip) && kag_json_len(cpip) > 0) ||
                           kag_json_get_bool(cs, "ok", false)) {
                    bool has_bpip = !json_obj_absent_or_skipped(bpip);
                    bool pip_ok = kag_json_is_object(cpip) && kag_json_get_bool(cpip, "ok", false);
                    bool pip_rep = kag_json_is_object(cpip) && kag_json_get_bool(cpip, "pip_reported", false);
                    cmp_add_row(out, "media.pip.ok", has_bpip ? cv_bool(true) : cv_none(),
                                cv_bool(pip_ok), "", pip_ok ? "PASS" : "FAIL",
                                pip_ok ? "" : kag_json_get_str(cpip, "error", "PiP upload failed"));
                    cmp_add_row(out, "media.pip.pip_reported", has_bpip ? cv_bool(true) : cv_none(),
                                cv_bool(pip_rep), "", pip_rep ? "PASS" : "FAIL",
                                pip_rep ? "" : "firmware did not report pip=true");
                    if (!has_bpip) {
                        if (json_opt_num(cpip, "upload_ms", &cv)) {
                            cmp_add_row(out, "media.pip.upload_ms", cv_none(), cv_float(cv), " ms", "NEW", "");
                        }
                        cmp_check_psram_delta_j(out, &th, "media.pip.psram_delta_kb",
                                                NULL, cpip, "psram_delta_kb");
                    } else {
                        cmp_check_latency_j(out, &th, strict_net, "media.pip.upload_ms",
                                            bpip, cpip, "upload_ms", "bulk");
                        cmp_check_psram_delta_j(out, &th, "media.pip.psram_delta_kb",
                                                bpip, cpip, "psram_delta_kb");
                    }
                }

                kag_json_t *bps = kag_json_get(bs, "pack_swap");
                kag_json_t *cps = kag_json_get(cs, "pack_swap");
                if (kag_json_is_object(cps) && kag_json_get_bool(cps, "skipped", false)) {
                    cmp_add_row(out, "media.pack_swap", cv_str("-"), cv_str("skipped"), "",
                                "SKIP", kag_json_get_str(cps, "reason", ""));
                } else if (json_obj_absent_or_skipped(bps)) {
                    if (json_opt_num(cps, "swap_to_ms", &cv)) {
                        cmp_add_row(out, "media.pack_swap.swap_to_ms", cv_none(), cv_float(cv),
                                    " ms", "NEW", "");
                    }
                    cmp_check_psram_delta_j(out, &th, "media.pack_swap.psram_delta_kb",
                                            NULL, cps, "psram_delta_kb");
                } else {
                    cmp_check_latency_j(out, &th, strict_net, "media.pack_swap.swap_to_ms",
                                        bps, cps, "swap_to_ms", "bulk");
                    cmp_check_psram_delta_j(out, &th, "media.pack_swap.psram_delta_kb",
                                            bps, cps, "psram_delta_kb");
                }
                cmp_check_psram_delta_j(out, &th, "media.psram_delta_kb",
                                        bs, cs, "psram_delta_kb");
            } else if (strcmp(sname, "display") == 0) {
                static const char *const dmodes[] = { "fullscreen", "pip" };
                for (size_t k = 0; k < 2; k++) {
                    kag_json_t *bm = kag_json_get(bs, dmodes[k]);
                    kag_json_t *cm = kag_json_get(cs, dmodes[k]);
                    cmp_check_display_mode_health(out, dmodes[k], bs, cs);
                    double bfps = 0.0, cfps = 0.0;
                    bool has_bf = json_opt_num(bm, "processed_fps", &bfps) || json_opt_num(bm, "fps", &bfps);
                    bool has_cf = json_opt_num(cm, "processed_fps", &cfps) || json_opt_num(cm, "fps", &cfps);
                    char mname[128];
                    snprintf(mname, sizeof(mname), "display.%s.fps", dmodes[k]);
                    cmp_check_stream_fps(out, &th, strict_net, mname,
                                         has_bf, bfps, has_cf, cfps, 2.0, true);
                }
                cmp_check_psram_delta_j(out, &th, "display.psram_delta_kb",
                                        bs, cs, "psram_delta_kb");
            }
        }
    }

    /* Global memory checks */
    kag_json_t *b_mem = kag_json_get(baseline, "memory");
    kag_json_t *c_mem = kag_json_get(current, "memory");
    cmp_check_psram_delta_j(out, &th, "memory.total_psram_delta_kb",
                            b_mem, c_mem, "total_psram_delta_kb");
    cmp_check_internal_delta_j(out, &th, "memory.total_internal_delta_kb",
                               b_mem, c_mem, "total_internal_delta_kb");

    for (size_t i = 0; i < out->count; i++) {
        const char *st = out->rows[i].status;
        if (strcmp(st, "PASS") == 0) out->summary.pass_cnt++;
        else if (strcmp(st, "WARN") == 0) out->summary.warn_cnt++;
        else if (strcmp(st, "FAIL") == 0) out->summary.fail_cnt++;
        else if (strcmp(st, "NEW") == 0) out->summary.new_cnt++;
        else if (strcmp(st, "SKIP") == 0) out->summary.skip_cnt++;
    }
    out->summary.passed = (out->summary.fail_cnt == 0);
}

static char *bench_format_compare_table(const bench_cmp_result_t *cmp) {
    static const char *const cols[5] = { "Metric", "Baseline", "Current", "Delta", "Status" };
    size_t w[5];
    for (int i = 0; i < 5; i++) w[i] = strlen(cols[i]);
    for (size_t i = 0; i < cmp->count; i++) {
        const bench_cmp_row_t *r = &cmp->rows[i];
        size_t l0 = strlen(r->metric);   if (l0 > w[0]) w[0] = l0;
        size_t l1 = strlen(r->baseline); if (l1 > w[1]) w[1] = l1;
        size_t l2 = strlen(r->current);  if (l2 > w[2]) w[2] = l2;
        size_t l3 = strlen(r->delta);    if (l3 > w[3]) w[3] = l3;
        size_t l4 = strlen(r->status);   if (l4 > w[4]) w[4] = l4;
    }

    bench_sb_t sb;
    bench_sb_init(&sb);

    /* Separator helper */
    bench_sb_t sep;
    bench_sb_init(&sep);
    bench_sb_puts(&sep, "+-");
    for (int c = 0; c < 5; c++) {
        if (c > 0) bench_sb_puts(&sep, "-+-");
        for (size_t k = 0; k < w[c]; k++) bench_sb_putc(&sep, '-');
    }
    bench_sb_puts(&sep, "-+");

    bench_sb_printf(&sb, "%s\n", sep.data);
    bench_sb_printf(&sb, "| %-*s | %-*s | %-*s | %-*s | %-*s |\n",
                    (int)w[0], cols[0], (int)w[1], cols[1], (int)w[2], cols[2],
                    (int)w[3], cols[3], (int)w[4], cols[4]);
    bench_sb_printf(&sb, "%s\n", sep.data);
    for (size_t i = 0; i < cmp->count; i++) {
        const bench_cmp_row_t *r = &cmp->rows[i];
        bench_sb_printf(&sb, "| %-*s | %-*s | %-*s | %-*s | %-*s |\n",
                        (int)w[0], r->metric, (int)w[1], r->baseline,
                        (int)w[2], r->current, (int)w[3], r->delta, (int)w[4], r->status);
    }
    bench_sb_printf(&sb, "%s\n", sep.data);
    bench_sb_printf(&sb, "COMPARE RESULT: %s (PASS=%d, WARN=%d, FAIL=%d, NEW=%d, SKIP=%d)",
                    cmp->summary.passed ? "PASS" : "FAIL",
                    cmp->summary.pass_cnt, cmp->summary.warn_cnt,
                    cmp->summary.fail_cnt, cmp->summary.new_cnt, cmp->summary.skip_cnt);
    bench_sb_free(&sep);
    return bench_sb_detach(&sb);
}

/* ============================================================================
 * Markdown Report Generator & Console Summary
 * ============================================================================ */

static void fmt_opt_signed_int(const kag_json_t *obj, const char *key, char *out, size_t cap) {
    int64_t v = 0;
    if (json_opt_int(obj, key, &v)) snprintf(out, cap, "%+" PRId64, v);
    else snprintf(out, cap, "n/a");
}

static void fmt_opt_signed_kb(const kag_json_t *obj, const char *key, char *out, size_t cap) {
    int64_t v = 0;
    if (json_opt_int(obj, key, &v)) snprintf(out, cap, "%+" PRId64 " KB", v);
    else snprintf(out, cap, "n/a");
}

static void fmt_opt_num2(const kag_json_t *obj, const char *key, char *out, size_t cap) {
    double v = 0.0;
    if (json_opt_num(obj, key, &v)) snprintf(out, cap, "%.2f", v);
    else snprintf(out, cap, "n/a");
}

static void fmt_opt_num_raw(const kag_json_t *obj, const char *key, char *out, size_t cap) {
    kag_json_t *v = kag_json_get(obj, key);
    if (!v || kag_json_is_null(v)) { snprintf(out, cap, "n/a"); return; }
    if (kag_json_is_int(v)) { snprintf(out, cap, "%" PRId64, kag_json_as_int(v, 0)); return; }
    if (kag_json_is_number(v)) { snprintf(out, cap, "%.2f", kag_json_as_num(v, 0.0)); return; }
    if (kag_json_is_bool(v)) { snprintf(out, cap, "%s", kag_json_as_bool(v, false) ? "true" : "false"); return; }
    if (kag_json_is_string(v)) { snprintf(out, cap, "%s", kag_json_as_str(v, "")); return; }
    snprintf(out, cap, "n/a");
}

static char *bench_render_markdown_report(const kag_json_t *report,
                                          const bench_cmp_result_t *cmp_opt) {
    bench_sb_t sb;
    bench_sb_init(&sb);

    kag_json_t *caps = kag_json_get(report, "capabilities");
    char *caps_s = caps ? kag_json_stringify(caps) : NULL;
    char dur_s[32];
    fmt_opt_num_raw(report, "duration_s", dur_s, sizeof(dur_s));

    bench_sb_puts(&sb, "# Kagamian Hardware Benchmark Report\n\n");
    bench_sb_printf(&sb, "- **Timestamp (UTC):** `%s`\n", kag_json_get_str(report, "timestamp", "n/a"));
    bench_sb_printf(&sb, "- **Git Revision:** `%s`\n", kag_json_get_str(report, "git_rev", "n/a"));
    bench_sb_printf(&sb, "- **Mode:** `%s` (`duration_s: %ss`)\n",
                    kag_json_get_str(report, "mode", "n/a"), dur_s);
    bench_sb_printf(&sb, "- **Host:** `%s` (`%s`)\n",
                    kag_json_get_str(report, "host", "n/a"),
                    kag_json_get_str(report, "resolved_ip", "n/a"));
    bench_sb_printf(&sb, "- **Firmware:** `v%s` on `%s` (`boot_healthy: %s`, pack: `%s`)\n",
                    kag_json_get_str(report, "version", "n/a"),
                    kag_json_get_str(report, "partition", "n/a"),
                    kag_json_get_bool(report, "boot_healthy", false) ? "True" : "False",
                    kag_json_get_str(report, "pack", "n/a"));
    bench_sb_printf(&sb, "- **Capabilities:** `%s`\n\n", caps_s ? caps_s : "{}");
    free(caps_s);

    kag_json_t *restore_info = kag_json_get(report, "restore");
    if (kag_json_is_object(restore_info) && !kag_json_get_bool(restore_info, "ok", true)) {
        if (kag_json_get_bool(restore_info, "skipped", false)) {
            bench_sb_puts(&sb, "## Board Restoration\n\n- **Status:** `SKIPPED` (--no-restore)\n\n");
        } else {
            kag_json_t *errs = kag_json_get(restore_info, "errors");
            bench_sb_puts(&sb, "## Board Restoration Warning\n\n- **Status:** `FAIL` (");
            if (kag_json_is_array(errs) && kag_json_len(errs) > 0) {
                for (size_t i = 0; i < kag_json_len(errs); i++) {
                    if (i > 0) bench_sb_puts(&sb, "; ");
                    bench_sb_puts(&sb, kag_json_as_str(kag_json_arr_get(errs, i), ""));
                }
            } else {
                bench_sb_puts(&sb, "restoration failed");
            }
            bench_sb_puts(&sb, ")\n\n");
        }
    }

    kag_json_t *mem = kag_json_get(report, "memory");
    char sp[32], ep[32], dp[32], si[32], ei[32], di[32];
    fmt_opt_num_raw(mem, "start_psram_kb", sp, sizeof(sp));
    fmt_opt_num_raw(mem, "end_psram_kb", ep, sizeof(ep));
    fmt_opt_signed_int(mem, "total_psram_delta_kb", dp, sizeof(dp));
    fmt_opt_num_raw(mem, "start_internal_kb", si, sizeof(si));
    fmt_opt_num_raw(mem, "end_internal_kb", ei, sizeof(ei));
    fmt_opt_signed_int(mem, "total_internal_delta_kb", di, sizeof(di));

    bench_sb_puts(&sb, "## Global Memory Accounting\n\n");
    bench_sb_puts(&sb, "| Pool | Start (KB) | End (KB) | Delta (KB) |\n");
    bench_sb_puts(&sb, "| --- | ---: | ---: | ---: |\n");
    bench_sb_printf(&sb, "| PSRAM | %s | %s | %s |\n", sp, ep, dp);
    bench_sb_printf(&sb, "| Internal RAM | %s | %s | %s |\n\n", si, ei, di);

    kag_json_t *suites = kag_json_get(report, "suites");

    /* net */
    kag_json_t *ns = kag_json_get(suites, "net");
    if (kag_json_is_object(ns) && !kag_json_get_bool(ns, "skipped", false)) {
        bench_sb_puts(&sb, "## Suite: `net`\n\n");
        if (!kag_json_get_bool(ns, "ok", false)) {
            bench_sb_printf(&sb, "- **FAILED:** `%s`\n\n", kag_json_get_str(ns, "error", "suite failed"));
        } else {
            bench_sb_puts(&sb, "| Transport / Op | Samples | p50 (ms) | p95 (ms) | p99 (ms) | Mean (ms) |\n");
            bench_sb_puts(&sb, "| --- | ---: | ---: | ---: | ---: | ---: |\n");
            static const char *const nk[] = {
                "tcp_ping", "tcp_express", "tcp_state", "ws_ping", "http_info", "http_cmd"
            };
            for (size_t i = 0; i < 6; i++) {
                kag_json_t *d = kag_json_get(ns, nk[i]);
                char p50[32], p95[32], p99[32], mean[32];
                fmt_opt_num2(d, "p50_ms", p50, sizeof(p50));
                fmt_opt_num2(d, "p95_ms", p95, sizeof(p95));
                fmt_opt_num2(d, "p99_ms", p99, sizeof(p99));
                fmt_opt_num2(d, "mean_ms", mean, sizeof(mean));
                bench_sb_printf(&sb, "| `%s` | %" PRId64 " | %s | %s | %s | %s |\n",
                                nk[i], kag_json_get_int(d, "count", 0), p50, p95, p99, mean);
            }
            bench_sb_putc(&sb, '\n');
        }
    }

    /* render */
    kag_json_t *rs_suite = kag_json_get(suites, "render");
    if (kag_json_is_object(rs_suite) && !kag_json_get_bool(rs_suite, "skipped", false)) {
        bench_sb_puts(&sb, "## Suite: `render`\n\n");
        if (!kag_json_get_bool(rs_suite, "ok", false)) {
            bench_sb_printf(&sb, "- **FAILED:** `%s`\n\n", kag_json_get_str(rs_suite, "error", "suite failed"));
        } else {
            kag_json_t *rs = kag_json_get(rs_suite, "scenes");
            bench_sb_puts(&sb, "| Scene | FPS | Shown | Draw (us) | Max Draw (us) | Show (us) | Free PSRAM (KB) | Notes |\n");
            bench_sb_puts(&sb, "| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |\n");
            if (kag_json_is_object(rs)) {
                size_t nsc = kag_json_len(rs);
                for (size_t i = 0; i < nsc; i++) {
                    const char *sc_name = kag_json_obj_key(rs, i);
                    kag_json_t *sc = kag_json_obj_val(rs, i);
                    if (!sc_name || !kag_json_is_object(sc)) continue;
                    if (kag_json_get_bool(sc, "skipped", false)) {
                        bench_sb_printf(&sb, "| `%s` | - | - | - | - | - | - | skipped: %s |\n",
                                        sc_name, kag_json_get_str(sc, "reason", ""));
                    } else {
                        char f1[32], f2[32], f3[32], f4[32], f5[32], f6[32], note[64];
                        fmt_opt_num_raw(sc, "fps", f1, sizeof(f1));
                        fmt_opt_num_raw(sc, "shown", f2, sizeof(f2));
                        fmt_opt_num_raw(sc, "draw_us", f3, sizeof(f3));
                        fmt_opt_num_raw(sc, "max_draw_us", f4, sizeof(f4));
                        fmt_opt_num_raw(sc, "show_us", f5, sizeof(f5));
                        fmt_opt_num_raw(sc, "free_psram_kb", f6, sizeof(f6));
                        if (strcmp(sc_name, "sleep") == 0) {
                            char wk[32];
                            fmt_opt_num_raw(sc, "wake_ms", wk, sizeof(wk));
                            snprintf(note, sizeof(note), "wake=%s ms", wk);
                        } else {
                            note[0] = '\0';
                        }
                        bench_sb_printf(&sb, "| `%s` | %s | %s | %s | %s | %s | %s | %s |\n",
                                        sc_name, f1, f2, f3, f4, f5, f6, note);
                    }
                }
            }
            bench_sb_putc(&sb, '\n');
        }
    }

    /* camera */
    kag_json_t *cs = kag_json_get(suites, "camera");
    if (kag_json_is_object(cs) && !kag_json_get_bool(cs, "skipped", false)) {
        bench_sb_puts(&sb, "## Suite: `camera`\n\n");
        if (!kag_json_get_bool(cs, "ok", false)) {
            bench_sb_printf(&sb, "- **FAILED:** `%s`\n\n", kag_json_get_str(cs, "error", "suite failed"));
        } else {
            kag_json_t *mj = kag_json_get(cs, "mjpeg");
            kag_json_t *mc = kag_json_get(cs, "multi_consumer");
            kag_json_t *ci = kag_json_is_object(mj) ? kag_json_get(mj, "concurrent_info") : NULL;
            char s1[32], s2[32], s3[32], s4[32], s5[32], s6[32], s7[32], s8[32], s9[32], s10[32];
            fmt_opt_num_raw(cs, "cold_snapshot_ms", s1, sizeof(s1));
            fmt_opt_num_raw(cs, "cold_snapshot_bytes", s2, sizeof(s2));
            fmt_opt_num_raw(cs, "screenshot_ms", s3, sizeof(s3));
            fmt_opt_num_raw(cs, "screenshot_bytes", s4, sizeof(s4));
            fmt_opt_num_raw(mj, "fps", s5, sizeof(s5));
            fmt_opt_num_raw(mj, "frames", s6, sizeof(s6));
            fmt_opt_num_raw(mj, "avg_frame_bytes", s7, sizeof(s7));
            fmt_opt_num_raw(ci, "p50_ms", s8, sizeof(s8));
            fmt_opt_num_raw(mc, "warm_snapshot_ms", s9, sizeof(s9));
            fmt_opt_signed_kb(cs, "psram_delta_kb", s10, sizeof(s10));
            bench_sb_printf(&sb, "- Cold `GET /api/snapshot`: **%s ms** (%s B)\n", s1, s2);
            bench_sb_printf(&sb, "- `GET /api/screenshot`: **%s ms** (%s B)\n", s3, s4);
            bench_sb_printf(&sb, "- MJPEG `:81/stream`: **%s fps** (%s frames, avg %s B), concurrent `/api/info` p50 **%s ms**\n",
                            s5, s6, s7, s8);
            bench_sb_printf(&sb, "- 4-Consumer Hub (Mirror + Vision + MJPEG + warm Snapshot): warm snapshot **%s ms** (%" PRId64 " B), `CAM` badge `%s`, PSRAM delta **%s**\n\n",
                            s9, kag_json_get_int(mc, "warm_snapshot_bytes", 0),
                            kag_json_get_bool(mc, "privacy_cam_badge", false) ? "True" : "False", s10);
        }
    }

    /* voice */
    kag_json_t *vs = kag_json_get(suites, "voice");
    if (kag_json_is_object(vs) && !kag_json_get_bool(vs, "skipped", false)) {
        bench_sb_puts(&sb, "## Suite: `voice` (Muted `volume=0`)\n\n");
        if (!kag_json_get_bool(vs, "ok", false)) {
            bench_sb_printf(&sb, "- **FAILED:** `%s`\n\n", kag_json_get_str(vs, "error", "suite failed"));
        } else {
            kag_json_t *dp_obj = kag_json_get(vs, "duplex");
            char m1[32], m2[32], m3[32], m4[32], m5[32], m6[32], m7[32], m8[32], m9[32];
            fmt_opt_num_raw(vs, "mic_300ms_latency_ms", m1, sizeof(m1));
            fmt_opt_num_raw(vs, "ptt_start_ms", m2, sizeof(m2));
            fmt_opt_num_raw(vs, "ptt_stop_ms", m3, sizeof(m3));
            fmt_opt_num_raw(vs, "speak_async_ms", m4, sizeof(m4));
            fmt_opt_num_raw(vs, "speak_stop_ms", m5, sizeof(m5));
            fmt_opt_num_raw(dp_obj, "duration_s", m6, sizeof(m6));
            fmt_opt_num_raw(dp_obj, "up_fps", m7, sizeof(m7));
            fmt_opt_num_raw(dp_obj, "barge_in_ack_ms", m8, sizeof(m8));
            fmt_opt_signed_kb(dp_obj, "psram_delta_kb", m9, sizeof(m9));
            bench_sb_printf(&sb, "- `GET /api/mic?ms=300`: **%s ms** (%" PRId64 " B)\n",
                            m1, kag_json_get_int(vs, "mic_300ms_bytes", 0));
            bench_sb_printf(&sb, "- PTT `/api/mic/start` -> `/api/mic/stop`: start **%s ms**, stop **%s ms** (%" PRId64 " B)\n",
                            m2, m3, kag_json_get_int(vs, "ptt_wav_bytes", 0));
            bench_sb_printf(&sb, "- Muted `POST /api/speak?async=1` + `/api/speak/stop`: **%s ms** / **%s ms**\n",
                            m4, m5);
            bench_sb_printf(&sb, "- Full-Duplex `:82/ws/voice` (%ss): down=%" PRId64 ", up=%" PRId64
                            " (**%s fps**), ref=%" PRId64 ", `barge_in_ack` **%s ms**, `stale_dropped`=%" PRId64
                            ", underruns=%" PRId64 ", overruns=%" PRId64 ", disconnects=%" PRId64
                            ", PSRAM delta **%s**\n\n",
                            m6, kag_json_get_int(dp_obj, "down_frames", 0),
                            kag_json_get_int(dp_obj, "up_frames", 0), m7,
                            kag_json_get_int(dp_obj, "ref_frames", 0), m8,
                            kag_json_get_int(dp_obj, "stale_dropped", 0),
                            kag_json_get_int(dp_obj, "underruns", 0),
                            kag_json_get_int(dp_obj, "overruns", 0),
                            kag_json_get_int(dp_obj, "disconnects", 0), m9);
        }
    }

    /* agent */
    kag_json_t *ag = kag_json_get(suites, "agent");
    if (kag_json_is_object(ag) && !kag_json_get_bool(ag, "skipped", false)) {
        bench_sb_puts(&sb, "## Suite: `agent`\n\n");
        if (!kag_json_get_bool(ag, "ok", false)) {
            bench_sb_printf(&sb, "- **FAILED:** `%s`\n\n", kag_json_get_str(ag, "error", "suite failed"));
        } else {
            char a1[32], a2[32], a3[32], a4[32], a5[32];
            fmt_opt_num_raw(kag_json_get(ag, "activity"), "p50_ms", a1, sizeof(a1));
            fmt_opt_num_raw(ag, "preemption_ms", a2, sizeof(a2));
            fmt_opt_num_raw(kag_json_get(ag, "perform"), "p50_ms", a3, sizeof(a3));
            fmt_opt_num_raw(kag_json_get(ag, "get_agent"), "p50_ms", a4, sizeof(a4));
            fmt_opt_num_raw(ag, "clear_ms", a5, sizeof(a5));
            bench_sb_printf(&sb, "- `POST /api/agent` `activity` p50: **%s ms**\n", a1);
            bench_sb_printf(&sb, "- Preemption check: `%s` (**%s ms**)\n",
                            kag_json_get_bool(ag, "preemption_verified", false) ? "True" : "False", a2);
            bench_sb_printf(&sb, "- `POST /api/agent` `perform` p50: **%s ms**\n", a3);
            bench_sb_printf(&sb, "- `GET /api/agent` p50: **%s ms**, clear **%s ms**\n\n", a4, a5);
        }
    }

    /* media */
    kag_json_t *md = kag_json_get(suites, "media");
    if (kag_json_is_object(md) && !kag_json_get_bool(md, "skipped", false)) {
        bench_sb_puts(&sb, "## Suite: `media`\n\n");
        if (!kag_json_get_bool(md, "ok", false)) {
            bench_sb_printf(&sb, "- **FAILED:** `%s`\n\n", kag_json_get_str(md, "error", "suite failed"));
        } else {
            kag_json_t *jd = kag_json_get(md, "jpeg");
            kag_json_t *vd = kag_json_get(md, "vcaf");
            kag_json_t *pd = kag_json_get(md, "pip");
            kag_json_t *psd = kag_json_get(md, "pack_swap");
            char j1[32], j2[32], j3[32], v1[32], v2[32], v3[32];
            fmt_opt_num_raw(jd, "upload_ms", j1, sizeof(j1));
            fmt_opt_num_raw(jd, "clear_ms", j2, sizeof(j2));
            fmt_opt_signed_kb(jd, "psram_delta_kb", j3, sizeof(j3));
            fmt_opt_num_raw(vd, "upload_ms", v1, sizeof(v1));
            fmt_opt_num_raw(vd, "clear_ms", v2, sizeof(v2));
            fmt_opt_signed_kb(vd, "psram_delta_kb", v3, sizeof(v3));

            bench_sb_printf(&sb, "- Ephemeral JPEG (%" PRId64 " B): upload **%s ms**, clear **%s ms**, PSRAM delta **%s**\n",
                            kag_json_get_int(jd, "bytes", 0), j1, j2, j3);
            bench_sb_printf(&sb, "- Multi-frame VCAF (%" PRId64 " frames, %" PRId64 " B): upload **%s ms**, clear **%s ms**, PSRAM delta **%s**\n",
                            kag_json_get_int(vd, "frames", 0), kag_json_get_int(vd, "bytes", 0), v1, v2, v3);

            if (kag_json_is_object(pd) && kag_json_get_bool(pd, "skipped", false)) {
                bench_sb_printf(&sb, "- PiP `?pip=1`: `skipped (%s)`\n", kag_json_get_str(pd, "reason", ""));
            } else if (!kag_json_is_object(pd) || !kag_json_get_bool(pd, "ok", false)) {
                bench_sb_printf(&sb, "- PiP `?pip=1`: `FAILED (%s)`\n",
                                kag_json_get_str(pd, "error", "check failed"));
            } else {
                char pu[32];
                fmt_opt_num_raw(pd, "upload_ms", pu, sizeof(pu));
                bench_sb_printf(&sb, "- PiP `?pip=1`: `%s ms`\n", pu);
            }

            if (kag_json_is_object(psd) && kag_json_get_bool(psd, "skipped", false)) {
                bench_sb_printf(&sb, "- Non-persisted pack hot-swap: `skipped (%s)`\n\n",
                                kag_json_get_str(psd, "reason", ""));
            } else {
                char p1[32], p2[32], p3[32];
                fmt_opt_num_raw(psd, "swap_to_ms", p1, sizeof(p1));
                fmt_opt_num_raw(psd, "swap_back_ms", p2, sizeof(p2));
                fmt_opt_signed_kb(psd, "psram_delta_kb", p3, sizeof(p3));
                bench_sb_printf(&sb, "- Non-persisted pack hot-swap (`%s` -> `%s`): **%s ms** / **%s ms**, PSRAM delta **%s**\n\n",
                                kag_json_get_str(psd, "target", "n/a"),
                                kag_json_get_str(psd, "restored", "n/a"), p1, p2, p3);
            }
        }
    }

    /* display */
    kag_json_t *ds = kag_json_get(suites, "display");
    if (kag_json_is_object(ds)) {
        bench_sb_puts(&sb, "## Suite: `display`\n\n");
        if (kag_json_get_bool(ds, "skipped", false)) {
            bench_sb_printf(&sb, "- Skipped: `%s`\n\n", kag_json_get_str(ds, "reason", ""));
        } else if (!kag_json_get_bool(ds, "ok", false)) {
            bench_sb_printf(&sb, "- **FAILED:** `%s`\n\n", kag_json_get_str(ds, "error", "suite failed"));
        } else {
            kag_json_t *fs_d = kag_json_get(ds, "fullscreen");
            kag_json_t *pp_d = kag_json_get(ds, "pip");
            char f1[32], f2[32], f3[32];
            if (kag_json_has(fs_d, "processed_fps")) fmt_opt_num_raw(fs_d, "processed_fps", f1, sizeof(f1));
            else fmt_opt_num_raw(fs_d, "fps", f1, sizeof(f1));
            if (kag_json_has(pp_d, "processed_fps")) fmt_opt_num_raw(pp_d, "processed_fps", f2, sizeof(f2));
            else fmt_opt_num_raw(pp_d, "fps", f2, sizeof(f2));
            fmt_opt_signed_kb(ds, "psram_delta_kb", f3, sizeof(f3));
            bench_sb_printf(&sb, "- Fullscreen: **%s fps**, PiP: **%s fps**, PSRAM delta **%s**\n\n",
                            f1, f2, f3);
        }
    }

    if (cmp_opt && cmp_opt->count > 0) {
        bench_sb_puts(&sb, "## Regression Comparison\n\n");
        bench_sb_puts(&sb, "| Metric | Baseline | Current | Delta | Status |\n");
        bench_sb_puts(&sb, "| --- | ---: | ---: | ---: | --- |\n");
        for (size_t i = 0; i < cmp_opt->count; i++) {
            const bench_cmp_row_t *r = &cmp_opt->rows[i];
            bench_sb_printf(&sb, "| `%s` | %s | %s | %s | **%s** |\n",
                            r->metric, r->baseline, r->current, r->delta, r->status);
        }
        bench_sb_putc(&sb, '\n');
    }

    return bench_sb_detach(&sb);
}

static void bench_print_run_summary(const kag_json_t *report) {
    char dur_s[32];
    fmt_opt_num_raw(report, "duration_s", dur_s, sizeof(dur_s));
    printf("\n========================================================================\n");
    printf("Kagamian Benchmark (%s) -- %s (%s) | v%s %s | pack=%s | %ss\n",
           kag_json_get_str(report, "mode", ""),
           kag_json_get_str(report, "host", ""),
           kag_json_get_str(report, "resolved_ip", ""),
           kag_json_get_str(report, "version", ""),
           kag_json_get_str(report, "partition", ""),
           kag_json_get_str(report, "pack", ""),
           dur_s);
    printf("========================================================================\n");

    kag_json_t *mem = kag_json_get(report, "memory");
    char pd[32], id[32];
    fmt_opt_signed_kb(mem, "total_psram_delta_kb", pd, sizeof(pd));
    fmt_opt_signed_kb(mem, "total_internal_delta_kb", id, sizeof(id));
    printf("Memory: PSRAM %" PRId64 " -> %" PRId64 " KB (%s) | Internal %" PRId64 " -> %" PRId64 " KB (%s)\n",
           kag_json_get_int(mem, "start_psram_kb", 0),
           kag_json_get_int(mem, "end_psram_kb", 0), pd,
           kag_json_get_int(mem, "start_internal_kb", 0),
           kag_json_get_int(mem, "end_internal_kb", 0), id);

    kag_json_t *suites = kag_json_get(report, "suites");
    for (size_t i = 0; i < BENCH_NUM_SUITES; i++) {
        const char *sname = BENCH_SUITE_DEFS[i].name;
        kag_json_t *s = kag_json_get(suites, sname);
        if (!kag_json_is_object(s)) continue;
        if (kag_json_get_bool(s, "skipped", false)) {
            printf("  %-8s SKIPPED (%s)\n", sname, kag_json_get_str(s, "reason", ""));
            continue;
        }
        bool ok = kag_json_get_bool(s, "ok", false);
        if (!ok) {
            printf("  %-8s FAIL (%s)\n", sname, kag_json_get_str(s, "error", "check failed"));
            continue;
        }
        if (strcmp(sname, "net") == 0) {
            printf("  %-8s OK | tcp_ping p50=%.2fms ws_ping p50=%.2fms http_info p50=%.2fms http_cmd p50=%.2fms\n",
                   sname,
                   kag_json_get_num(kag_json_get(s, "tcp_ping"), "p50_ms", 0.0),
                   kag_json_get_num(kag_json_get(s, "ws_ping"), "p50_ms", 0.0),
                   kag_json_get_num(kag_json_get(s, "http_info"), "p50_ms", 0.0),
                   kag_json_get_num(kag_json_get(s, "http_cmd"), "p50_ms", 0.0));
        } else if (strcmp(sname, "render") == 0) {
            kag_json_t *sc = kag_json_get(s, "scenes");
            printf("  %-8s OK | neutral=%.1ffps thinking=%.1ffps love=%.1ffps star=%.1ffps say=%.1ffps hud=%.1ffps sleep_wake=%.2fms\n",
                   sname,
                   kag_json_get_num(kag_json_get(sc, "neutral"), "fps", 0.0),
                   kag_json_get_num(kag_json_get(sc, "thinking"), "fps", 0.0),
                   kag_json_get_num(kag_json_get(sc, "love"), "fps", 0.0),
                   kag_json_get_num(kag_json_get(sc, "starstruck"), "fps", 0.0),
                   kag_json_get_num(kag_json_get(sc, "say_bubble"), "fps", 0.0),
                   kag_json_get_num(kag_json_get(sc, "hud_open"), "fps", 0.0),
                   kag_json_get_num(kag_json_get(sc, "sleep"), "wake_ms", 0.0));
        } else if (strcmp(sname, "camera") == 0) {
            char cp[32];
            fmt_opt_signed_kb(s, "psram_delta_kb", cp, sizeof(cp));
            printf("  %-8s OK | cold_snap=%.2fms shot=%.2fms mjpeg=%.2ffps warm_snap=%.2fms psram=%s\n",
                   sname,
                   kag_json_get_num(s, "cold_snapshot_ms", 0.0),
                   kag_json_get_num(s, "screenshot_ms", 0.0),
                   kag_json_get_num(kag_json_get(s, "mjpeg"), "fps", 0.0),
                   kag_json_get_num(kag_json_get(s, "multi_consumer"), "warm_snapshot_ms", 0.0), cp);
        } else if (strcmp(sname, "voice") == 0) {
            kag_json_t *d = kag_json_get(s, "duplex");
            char vp[32], ba[32];
            fmt_opt_signed_kb(d, "psram_delta_kb", vp, sizeof(vp));
            fmt_opt_num_raw(d, "barge_in_ack_ms", ba, sizeof(ba));
            printf("  %-8s OK | mic=%.2fms duplex_up=%.2ffps ref=%" PRId64 " barge_ack=%sms stale=%" PRId64 " disc=%" PRId64 " psram=%s\n",
                   sname,
                   kag_json_get_num(s, "mic_300ms_latency_ms", 0.0),
                   kag_json_get_num(d, "up_fps", 0.0),
                   kag_json_get_int(d, "ref_frames", 0), ba,
                   kag_json_get_int(d, "stale_dropped", 0),
                   kag_json_get_int(d, "disconnects", 0), vp);
        } else if (strcmp(sname, "agent") == 0) {
            printf("  %-8s OK | act_p50=%.2fms perf_p50=%.2fms get_p50=%.2fms preempt=%s\n",
                   sname,
                   kag_json_get_num(kag_json_get(s, "activity"), "p50_ms", 0.0),
                   kag_json_get_num(kag_json_get(s, "perform"), "p50_ms", 0.0),
                   kag_json_get_num(kag_json_get(s, "get_agent"), "p50_ms", 0.0),
                   kag_json_get_bool(s, "preemption_verified", false) ? "True" : "False");
        } else if (strcmp(sname, "media") == 0) {
            kag_json_t *ps = kag_json_get(s, "pack_swap");
            char mp[32], ps_str[128];
            fmt_opt_signed_kb(s, "psram_delta_kb", mp, sizeof(mp));
            if (kag_json_is_object(ps) && kag_json_get_bool(ps, "skipped", false)) {
                snprintf(ps_str, sizeof(ps_str), "skipped(%s)", kag_json_get_str(ps, "reason", "n/a"));
            } else {
                snprintf(ps_str, sizeof(ps_str), "%.2f/%.2fms",
                         kag_json_get_num(ps, "swap_to_ms", 0.0),
                         kag_json_get_num(ps, "swap_back_ms", 0.0));
            }
            printf("  %-8s OK | jpeg=%.2fms vcaf=%.2fms pack_swap=%s psram=%s\n",
                   sname,
                   kag_json_get_num(kag_json_get(s, "jpeg"), "upload_ms", 0.0),
                   kag_json_get_num(kag_json_get(s, "vcaf"), "upload_ms", 0.0),
                   ps_str, mp);
        } else if (strcmp(sname, "display") == 0) {
            kag_json_t *fs_d = kag_json_get(s, "fullscreen");
            kag_json_t *pp_d = kag_json_get(s, "pip");
            char dp_s[32];
            fmt_opt_signed_kb(s, "psram_delta_kb", dp_s, sizeof(dp_s));
            double ffps = kag_json_has(fs_d, "processed_fps") ? kag_json_get_num(fs_d, "processed_fps", 0.0)
                                                              : kag_json_get_num(fs_d, "fps", 0.0);
            double pfps = kag_json_has(pp_d, "processed_fps") ? kag_json_get_num(pp_d, "processed_fps", 0.0)
                                                              : kag_json_get_num(pp_d, "fps", 0.0);
            printf("  %-8s OK | fs=%.2ffps pip=%.2ffps psram=%s\n", sname, ffps, pfps, dp_s);
        } else {
            printf("  %-8s OK\n", sname);
        }
    }

    kag_json_t *ri = kag_json_get(report, "restore");
    if (kag_json_is_object(ri) && !kag_json_get_bool(ri, "ok", true)) {
        if (kag_json_get_bool(ri, "skipped", false)) {
            printf("  %-8s SKIPPED (--no-restore)\n", "restore");
        } else {
            printf("  %-8s FAIL (", "restore");
            kag_json_t *errs = kag_json_get(ri, "errors");
            for (size_t i = 0; i < kag_json_len(errs); i++) {
                printf("%s%s", i > 0 ? "; " : "", kag_json_as_str(kag_json_arr_get(errs, i), ""));
            }
            printf(")\n");
        }
    }
    printf("========================================================================\n");
}

/* ============================================================================
 * CLI Parsing, --dry-run, and Main Orchestration
 * ============================================================================ */

typedef struct {
    char         host[256];
    uint16_t     tcp_port;
    uint16_t     http_port;
    uint16_t     stream_port;
    uint16_t     voice_port;
    uint16_t     display_port;
    char         token[256];
    char         suites_raw[256];
    unsigned int suites_mask;
    bool         quick;
    bool         has_voice_seconds;
    int          voice_seconds;
    char         save_path[PATH_MAX];
    char         compare_path[PATH_MAX];
    bool         strict_net;
    bool         markdown_enabled;
    char         markdown_path[PATH_MAX];
    bool         dry_run;
    bool         no_restore;
    double       timeout_s;
    bool         show_help;
} bench_cli_t;

static int bench_parse_suites(const char *raw, unsigned int *mask_out,
                              char *errbuf, size_t err_cap) {
    *mask_out = 0;
    if (!raw || !raw[0]) raw = "all";

    char copy[256];
    snprintf(copy, sizeof(copy), "%s", raw);
    char *p = copy;
    while (*p && isspace((unsigned char)*p)) p++;
    size_t len = strlen(p);
    while (len > 0 && isspace((unsigned char)p[len - 1])) p[--len] = '\0';
    if (!p[0] || bench_str_eq_ci(p, "all")) {
        *mask_out = BENCH_SUITE_ALL;
        return 0;
    }

    char *savep = NULL;
    for (char *tok = strtok_r(p, ",", &savep); tok; tok = strtok_r(NULL, ",", &savep)) {
        while (*tok && isspace((unsigned char)*tok)) tok++;
        size_t tl = strlen(tok);
        while (tl > 0 && isspace((unsigned char)tok[tl - 1])) tok[--tl] = '\0';
        if (!tok[0]) continue;
        bool matched = false;
        for (size_t i = 0; i < BENCH_NUM_SUITES; i++) {
            if (bench_str_eq_ci(tok, BENCH_SUITE_DEFS[i].name)) {
                *mask_out |= BENCH_SUITE_DEFS[i].bit;
                matched = true;
                break;
            }
        }
        if (!matched) {
            bench_set_err(errbuf, err_cap,
                          "unknown suite: %s (valid: net,render,camera,voice,agent,media,display)",
                          tok);
            return -1;
        }
    }
    if (*mask_out == 0) {
        bench_set_err(errbuf, err_cap, "no valid suites selected");
        return -1;
    }
    return 0;
}

static bool parse_u16_strict(const char *s, uint16_t *out) {
    if (!s || !s[0]) return false;
    char *ep = NULL;
    errno = 0;
    long v = strtol(s, &ep, 10);
    if (errno != 0 || ep == s || *ep != '\0' || v < 1 || v > 65535) return false;
    *out = (uint16_t)v;
    return true;
}

static bool parse_pos_int_strict(const char *s, int *out) {
    if (!s || !s[0]) return false;
    char *ep = NULL;
    errno = 0;
    long v = strtol(s, &ep, 10);
    if (errno != 0 || ep == s || *ep != '\0' || v < 1 || v > 3600) return false;
    *out = (int)v;
    return true;
}

static bool parse_pos_double_strict(const char *s, double *out) {
    if (!s || !s[0]) return false;
    char *ep = NULL;
    errno = 0;
    double v = strtod(s, &ep);
    /* P2-04: Bound positive timeout/seconds so seconds*1000 never overflows int. */
    if (errno != 0 || ep == s || *ep != '\0' || !isfinite(v) || v <= 0.0 || v > 3600.0) {
        return false;
    }
    *out = v;
    return true;
}

static void bench_print_help(FILE *fp) {
    fprintf(fp,
            "usage: face-bench [-h] [--host HOST] [--tcp-port TCP_PORT]\n"
            "                  [--http-port HTTP_PORT] [--port HTTP_PORT]\n"
            "                  [--stream-port STREAM_PORT] [--voice-port VOICE_PORT]\n"
            "                  [--display-port DISPLAY_PORT] [--token TOKEN]\n"
            "                  [--suites SUITES] [--quick] [--voice-seconds N]\n"
            "                  [--save PATH] [--compare PATH] [--strict-net]\n"
            "                  [--markdown [PATH]] [--dry-run] [--no-restore]\n"
            "                  [--timeout SECONDS]\n\n"
            "Hardware benchmark & regression suite for the Kagamian board.\n\n"
            "options:\n"
            "  -h, --help                show this help message and exit\n"
            "  --host HOST               board hostname or IP (default: kagamian.local / FACE_HOST)\n"
            "  --tcp-port PORT           TCP JSON-RPC port (default: 5555 / FACE_TCP_PORT)\n"
            "  --http-port, --port PORT  HTTP/WS API port (default: 80 / FACE_HTTP_PORT)\n"
            "  --stream-port PORT        MJPEG stream port (default: 81)\n"
            "  --voice-port PORT         duplex voice WebSocket port (default: 82)\n"
            "  --display-port PORT       display stream WebSocket port (default: 83)\n"
            "  --token TOKEN             optional Bearer access token (or FACE_TOKEN env)\n"
            "  --suites SUITES           comma-separated subset or 'all':\n"
            "                            net,render,camera,voice,agent,media,display\n"
            "  --quick                   shorter iteration counts for fast ~25s check\n"
            "  --voice-seconds N         full-duplex voice test duration in seconds\n"
            "                            (default: 10 full, 4 quick)\n"
            "  --save PATH               write scrubbed JSON results atomically to PATH\n"
            "  --compare PATH            compare current run against saved BASELINE.json\n"
            "  --strict-net              enforce strict 35%% (+15 ms) FAIL gate on latencies\n"
            "  --markdown [PATH]         render Markdown report (write to PATH or stdout)\n"
            "  --dry-run                 validate codecs, thresholds & planned matrix offline\n"
            "  --no-restore              skip board state restoration on exit\n"
            "  --timeout SECONDS         per-request timeout in seconds (default: 15.0)\n");
}

static int bench_parse_cli(int argc, char **argv, bench_cli_t *cli,
                           char *errbuf, size_t err_cap) {
    memset(cli, 0, sizeof(*cli));
    const char *env_host = getenv("FACE_HOST");
    snprintf(cli->host, sizeof(cli->host), "%s",
             (env_host && env_host[0]) ? env_host : KAG_DEFAULT_HOST);

    cli->tcp_port = KAG_DEFAULT_TCP_PORT;
    const char *env_tcp = getenv("FACE_TCP_PORT");
    if (env_tcp && env_tcp[0]) (void)parse_u16_strict(env_tcp, &cli->tcp_port);

    cli->http_port = KAG_DEFAULT_HTTP_PORT;
    const char *env_http = getenv("FACE_HTTP_PORT");
    if (env_http && env_http[0]) (void)parse_u16_strict(env_http, &cli->http_port);

    cli->stream_port = BENCH_DEFAULT_STREAM_PORT;
    cli->voice_port = BENCH_DEFAULT_VOICE_PORT;
    cli->display_port = BENCH_DEFAULT_DISPLAY_PORT;

    const char *env_tok = getenv("FACE_TOKEN");
    if (env_tok && env_tok[0]) snprintf(cli->token, sizeof(cli->token), "%s", env_tok);

    snprintf(cli->suites_raw, sizeof(cli->suites_raw), "all");
    cli->suites_mask = BENCH_SUITE_ALL;
    cli->timeout_s = 15.0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            cli->show_help = true;
            return 0;
        }
        if (strcmp(arg, "--quick") == 0)      { cli->quick = true; continue; }
        if (strcmp(arg, "--strict-net") == 0) { cli->strict_net = true; continue; }
        if (strcmp(arg, "--dry-run") == 0)    { cli->dry_run = true; continue; }
        if (strcmp(arg, "--no-restore") == 0) { cli->no_restore = true; continue; }

        /* Handle --markdown [PATH] (optional PATH!) */
        if (strcmp(arg, "--markdown") == 0) {
            cli->markdown_enabled = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                snprintf(cli->markdown_path, sizeof(cli->markdown_path), "%s", argv[++i]);
            } else {
                cli->markdown_path[0] = '\0';
            }
            continue;
        }
        if (strncmp(arg, "--markdown=", 11) == 0) {
            cli->markdown_enabled = true;
            snprintf(cli->markdown_path, sizeof(cli->markdown_path), "%s", arg + 11);
            continue;
        }

        /* Value-taking options: support both --flag val and --flag=val */
        const char *opt = arg;
        const char *val = NULL;
        char opt_name[64];
        const char *eq = strchr(arg, '=');
        if (eq) {
            size_t olen = (size_t)(eq - arg);
            if (olen >= sizeof(opt_name)) olen = sizeof(opt_name) - 1;
            memcpy(opt_name, arg, olen);
            opt_name[olen] = '\0';
            opt = opt_name;
            val = eq + 1;
        }

        if (strcmp(opt, "--host") == 0 ||
            strcmp(opt, "--tcp-port") == 0 ||
            strcmp(opt, "--http-port") == 0 ||
            strcmp(opt, "--port") == 0 ||
            strcmp(opt, "--stream-port") == 0 ||
            strcmp(opt, "--voice-port") == 0 ||
            strcmp(opt, "--display-port") == 0 ||
            strcmp(opt, "--token") == 0 ||
            strcmp(opt, "--suites") == 0 ||
            strcmp(opt, "--voice-seconds") == 0 ||
            strcmp(opt, "--save") == 0 ||
            strcmp(opt, "--compare") == 0 ||
            strcmp(opt, "--timeout") == 0) {
            if (!val) {
                if (i + 1 >= argc) {
                    bench_set_err(errbuf, err_cap, "option %s requires an argument", opt);
                    return -1;
                }
                val = argv[++i];
            }
            if (strcmp(opt, "--host") == 0) {
                snprintf(cli->host, sizeof(cli->host), "%s", val);
            } else if (strcmp(opt, "--tcp-port") == 0) {
                if (!parse_u16_strict(val, &cli->tcp_port)) {
                    bench_set_err(errbuf, err_cap, "invalid --tcp-port: %s", val);
                    return -1;
                }
            } else if (strcmp(opt, "--http-port") == 0 || strcmp(opt, "--port") == 0) {
                if (!parse_u16_strict(val, &cli->http_port)) {
                    bench_set_err(errbuf, err_cap, "invalid %s: %s", opt, val);
                    return -1;
                }
            } else if (strcmp(opt, "--stream-port") == 0) {
                if (!parse_u16_strict(val, &cli->stream_port)) {
                    bench_set_err(errbuf, err_cap, "invalid --stream-port: %s", val);
                    return -1;
                }
            } else if (strcmp(opt, "--voice-port") == 0) {
                if (!parse_u16_strict(val, &cli->voice_port)) {
                    bench_set_err(errbuf, err_cap, "invalid --voice-port: %s", val);
                    return -1;
                }
            } else if (strcmp(opt, "--display-port") == 0) {
                if (!parse_u16_strict(val, &cli->display_port)) {
                    bench_set_err(errbuf, err_cap, "invalid --display-port: %s", val);
                    return -1;
                }
            } else if (strcmp(opt, "--token") == 0) {
                snprintf(cli->token, sizeof(cli->token), "%s", val);
            } else if (strcmp(opt, "--suites") == 0) {
                snprintf(cli->suites_raw, sizeof(cli->suites_raw), "%s", val);
            } else if (strcmp(opt, "--voice-seconds") == 0) {
                if (!parse_pos_int_strict(val, &cli->voice_seconds)) {
                    bench_set_err(errbuf, err_cap, "invalid --voice-seconds: %s", val);
                    return -1;
                }
                cli->has_voice_seconds = true;
            } else if (strcmp(opt, "--save") == 0) {
                snprintf(cli->save_path, sizeof(cli->save_path), "%s", val);
            } else if (strcmp(opt, "--compare") == 0) {
                snprintf(cli->compare_path, sizeof(cli->compare_path), "%s", val);
            } else if (strcmp(opt, "--timeout") == 0) {
                if (!parse_pos_double_strict(val, &cli->timeout_s)) {
                    bench_set_err(errbuf, err_cap, "invalid --timeout: %s", val);
                    return -1;
                }
            }
            continue;
        }

        bench_set_err(errbuf, err_cap, "unrecognized argument: %s", arg);
        return -1;
    }

    if (bench_parse_suites(cli->suites_raw, &cli->suites_mask, errbuf, err_cap) != 0) {
        return -1;
    }
    if (!cli->has_voice_seconds) {
        cli->voice_seconds = cli->quick ? 4 : 10;
    }
    return 0;
}

static kag_json_t *bench_load_json_file(const char *path, char *errbuf, size_t err_cap) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (kag_read_file(path, &raw, &len, 16u * 1024u * 1024u, errbuf, err_cap) != 0) {
        return NULL;
    }
    char *perr = NULL;
    kag_json_t *obj = kag_json_parse((const char *)raw, len, &perr);
    free(raw);
    if (!obj) {
        bench_set_err(errbuf, err_cap, "invalid JSON in %s: %s", path, perr ? perr : "parse error");
        free(perr);
        return NULL;
    }
    free(perr);
    return obj;
}

static kag_json_t *bench_thresholds_to_json(const bench_thresholds_t *th) {
    kag_json_t *t = kag_json_object();
    kag_json_obj_set_num(t, "fps_drop_fail_pct", th->fps_drop_fail_pct);
    kag_json_obj_set_num(t, "fps_drop_warn_pct", th->fps_drop_warn_pct);
    kag_json_obj_set_num(t, "fps_drop_vsync_fail_pct", th->fps_drop_vsync_fail_pct);
    kag_json_obj_set_num(t, "fps_drop_min_abs", th->fps_drop_min_abs);
    kag_json_obj_set_num(t, "wifi_stream_fps_drop_fail_pct", th->wifi_stream_fps_drop_fail_pct);
    kag_json_obj_set_num(t, "latency_reg_fail_pct", th->latency_reg_fail_pct);
    kag_json_obj_set_num(t, "latency_reg_warn_pct", th->latency_reg_warn_pct);
    kag_json_obj_set_num(t, "latency_reg_min_ms", th->latency_reg_min_ms);
    kag_json_obj_set_num(t, "wifi_rpc_fail_floor_ms", th->wifi_rpc_fail_floor_ms);
    kag_json_obj_set_num(t, "wifi_bulk_fail_floor_ms", th->wifi_bulk_fail_floor_ms);
    kag_json_obj_set_num(t, "draw_us_reg_fail_pct", th->draw_us_reg_fail_pct);
    kag_json_obj_set_num(t, "draw_us_reg_warn_pct", th->draw_us_reg_warn_pct);
    kag_json_obj_set_num(t, "draw_us_min_abs", th->draw_us_min_abs);
    kag_json_obj_set_int(t, "psram_leak_fail_kb", th->psram_leak_fail_kb);
    kag_json_obj_set_int(t, "psram_leak_warn_kb", th->psram_leak_warn_kb);
    kag_json_obj_set_int(t, "internal_leak_warn_kb", th->internal_leak_warn_kb);
    kag_json_obj_set_int(t, "internal_leak_fail_kb", th->internal_leak_fail_kb);
    return t;
}

static int bench_run_dry_run(const bench_cli_t *cli) {
    char errbuf[256] = { 0 };
    uint8_t *test_jpeg = NULL, *test_vcaf = NULL, *test_wav = NULL;
    uint8_t *test_vcsd = NULL, *test_vcva = NULL;
    size_t jpeg_len = 0, vcaf_len = 0, wav_len = 0, vcsd_len = 0, vcva_len = 0;

    if (kag_make_synthetic_jpeg(256, 160, 0, 75, &test_jpeg, &jpeg_len) != 0 ||
        kag_make_synthetic_vcaf(3, 160, 112, 90, 75, &test_vcaf, &vcaf_len) != 0 ||
        kag_make_silent_wav(100, 44100, &test_wav, &wav_len) != 0 ||
        kag_vcsd_pack(test_jpeg, jpeg_len, true, true, 7, &test_vcsd, &vcsd_len) != 0) {
        fprintf(stderr, "error: dry-run media codec self-check failed\n");
        free(test_jpeg); free(test_vcaf); free(test_wav); free(test_vcsd);
        return 1;
    }
    uint8_t zero_pcm[KAG_VOICE_FRAME_BYTES];
    memset(zero_pcm, 0, sizeof(zero_pcm));
    kag_vcva_packet_t unpacked;
    memset(&unpacked, 0, sizeof(unpacked));
    if (kag_vcva_pack(zero_pcm, sizeof(zero_pcm), 1, 1, 20, 0, &test_vcva, &vcva_len) != 0 ||
        kag_vcva_unpack(test_vcva, vcva_len, &unpacked, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "error: dry-run VCVA self-check failed: %s\n", errbuf);
        free(test_jpeg); free(test_vcaf); free(test_wav); free(test_vcsd); free(test_vcva);
        return 1;
    }

    double aec_erle_db = bench_nlms_aec_self_test_erle_db();

    kag_json_t *baseline_check = NULL;
    if (cli->compare_path[0]) {
        kag_json_t *bdata = bench_load_json_file(cli->compare_path, errbuf, sizeof(errbuf));
        if (!bdata) {
            fprintf(stderr, "error: %s\n", errbuf);
            free(test_jpeg); free(test_vcaf); free(test_wav); free(test_vcsd); free(test_vcva);
            return 2;
        }
        baseline_check = kag_json_object();
        kag_json_obj_set_str(baseline_check, "path", cli->compare_path);
        kag_json_obj_set_int(baseline_check, "schema_version", kag_json_get_int(bdata, "schema_version", 0));
        kag_json_obj_set_str(baseline_check, "timestamp", kag_json_get_str(bdata, "timestamp", ""));
        kag_json_t *sp = kag_json_array();
        kag_json_t *bs = kag_json_get(bdata, "suites");
        if (kag_json_is_object(bs)) {
            size_t n = kag_json_len(bs);
            const char **keys = (const char **)malloc(n * sizeof(const char *));
            if (keys) {
                for (size_t i = 0; i < n; i++) keys[i] = kag_json_obj_key(bs, i);
                if (n > 1) qsort(keys, n, sizeof(const char *), cmp_str_ptr);
                for (size_t i = 0; i < n; i++) kag_json_arr_push(sp, kag_json_string(keys[i]));
                free(keys);
            }
        }
        kag_json_obj_set(baseline_check, "suites_present", sp);
        kag_json_free(bdata);
    }

    kag_json_t *plan = kag_json_object();
    kag_json_obj_set_bool(plan, "ok", true);
    kag_json_obj_set_bool(plan, "dry_run", true);
    kag_json_obj_set_str(plan, "host", cli->host);

    kag_json_t *ports = kag_json_object();
    kag_json_obj_set_int(ports, "tcp", cli->tcp_port);
    kag_json_obj_set_int(ports, "http", cli->http_port);
    kag_json_obj_set_int(ports, "stream", cli->stream_port);
    kag_json_obj_set_int(ports, "voice", cli->voice_port);
    kag_json_obj_set_int(ports, "display", cli->display_port);
    kag_json_obj_set(plan, "ports", ports);

    kag_json_obj_set_str(plan, "mode", cli->quick ? "quick" : "full");
    kag_json_obj_set_int(plan, "voice_seconds", cli->voice_seconds);
    kag_json_obj_set_bool(plan, "token_configured", cli->token[0] != '\0');
    kag_json_obj_set_bool(plan, "pil_available", true);

    char vcaf_magic[5] = { 0 };
    if (vcaf_len >= 4) memcpy(vcaf_magic, test_vcaf, 4);

    kag_json_t *sc = kag_json_object();
    kag_json_obj_set_bool(sc, "synthetic_jpeg_valid", kag_is_valid_jpeg(test_jpeg, jpeg_len));
    kag_json_obj_set_int(sc, "synthetic_jpeg_bytes", (int64_t)jpeg_len);
    kag_json_obj_set_int(sc, "synthetic_vcaf_bytes", (int64_t)vcaf_len);
    kag_json_obj_set_str(sc, "synthetic_vcaf_magic", vcaf_magic);
    kag_json_obj_set_bool(sc, "silent_wav_valid", kag_is_valid_wav(test_wav, wav_len));
    kag_json_obj_set_int(sc, "vcsd_frame_bytes", (int64_t)vcsd_len);
    kag_json_obj_set_int(sc, "vcva_roundtrip_seq", unpacked.seq);
    kag_json_obj_set_num(sc, "nlms_aec_erle_db", aec_erle_db);
    kag_json_obj_set(plan, "self_checks", sc);

    kag_json_t *inv = kag_json_array();
    kag_json_arr_push(inv, kag_json_string("voice suite enforces volume=0 & sound=False via /api/settings and verifies before any audio call"));
    kag_json_arr_push(inv, kag_json_string("finally: block restores original volume, sound, brightness, timeout_s, pack, mood, profile, vision, mirror, hud_open, sleeping (scoped to selected suites) and verifies via readback"));
    kag_json_arr_push(inv, kag_json_string("recursive secret scrubber strips wifi.ssid, saved_ssid, passwords, tokens, resolved_ip, and RFC-1918 host IPs from all saved artifacts"));
    kag_json_obj_set(plan, "safety_invariants", inv);

    kag_json_obj_set(plan, "thresholds", bench_thresholds_to_json(&BENCH_DEFAULT_THRESHOLDS));

    kag_json_t *mx = kag_json_object();
    {
        kag_json_t *o = kag_json_object();
        kag_json_obj_set_bool(o, "enabled", (cli->suites_mask & BENCH_SUITE_NET) != 0);
        kag_json_obj_set_int(o, "tcp_ping", cli->quick ? 12 : 30);
        kag_json_obj_set_int(o, "tcp_express_and_state", cli->quick ? 6 : 15);
        kag_json_obj_set_int(o, "ws_ping", cli->quick ? 8 : 20);
        kag_json_obj_set_int(o, "http_info_and_cmd", cli->quick ? 8 : 20);
        kag_json_obj_set(mx, "net", o);
    }
    {
        kag_json_t *o = kag_json_object();
        kag_json_obj_set_bool(o, "enabled", (cli->suites_mask & BENCH_SUITE_RENDER) != 0);
        kag_json_obj_set_int(o, "samples_per_scene", cli->quick ? 1 : 2);
        kag_json_t *scs = kag_json_array();
        static const char *const slist[] = {
            "neutral", "thinking", "love", "starstruck", "say_bubble(UTF-8)", "hud_open", "sleep+wake"
        };
        for (size_t i = 0; i < 7; i++) kag_json_arr_push(scs, kag_json_string(slist[i]));
        kag_json_obj_set(o, "scenes", scs);
        kag_json_t *ad = kag_json_array();
        kag_json_arr_push(ad, kag_json_string("face_prompt (/api/prompt)"));
        kag_json_arr_push(ad, kag_json_string("face_widget (/api/widget)"));
        kag_json_obj_set(o, "auto_detected_m19_22", ad);
        kag_json_obj_set(mx, "render", o);
    }
    {
        kag_json_t *o = kag_json_object();
        kag_json_obj_set_bool(o, "enabled", (cli->suites_mask & BENCH_SUITE_CAMERA) != 0);
        kag_json_obj_set_int(o, "mjpeg_frames", cli->quick ? 3 : 5);
        kag_json_obj_set_int(o, "concurrent_info", cli->quick ? 3 : 5);
        kag_json_obj_set_str(o, "multi_consumer", "Mirror + Vision + MJPEG + warm Snapshot + 0-leak teardown");
        kag_json_obj_set(mx, "camera", o);
    }
    {
        kag_json_t *o = kag_json_object();
        kag_json_obj_set_bool(o, "enabled", (cli->suites_mask & BENCH_SUITE_VOICE) != 0);
        kag_json_obj_set_bool(o, "muted", true);
        kag_json_obj_set_int(o, "duplex_seconds", cli->voice_seconds);
        kag_json_t *ch = kag_json_array();
        kag_json_arr_push(ch, kag_json_string("GET /api/mic?ms=300"));
        kag_json_arr_push(ch, kag_json_string("PTT start/stop"));
        kag_json_arr_push(ch, kag_json_string("muted speak?async=1 + stop"));
        kag_json_arr_push(ch, kag_json_string(":82/ws/voice duplex + barge_in + 5 stale drops"));
        kag_json_obj_set(o, "checks", ch);
        kag_json_obj_set(mx, "voice", o);
    }
    {
        kag_json_t *o = kag_json_object();
        kag_json_obj_set_bool(o, "enabled", (cli->suites_mask & BENCH_SUITE_AGENT) != 0);
        kag_json_obj_set_int(o, "activity_iters", cli->quick ? 5 : 10);
        kag_json_obj_set_int(o, "perform_iters", cli->quick ? 3 : 5);
        kag_json_obj_set_int(o, "get_iters", cli->quick ? 5 : 10);
        kag_json_obj_set_bool(o, "preemption_check", true);
        kag_json_obj_set(mx, "agent", o);
    }
    {
        kag_json_t *o = kag_json_object();
        kag_json_obj_set_bool(o, "enabled", (cli->suites_mask & BENCH_SUITE_MEDIA) != 0);
        kag_json_obj_set_int(o, "vcaf_frames", cli->quick ? 4 : 8);
        kag_json_t *ad = kag_json_array();
        kag_json_arr_push(ad, kag_json_string("?pip=1"));
        kag_json_obj_set(o, "auto_detected_m19_22", ad);
        kag_json_obj_set_str(o, "pack_swap", "cyberbot -> original (persist=0)");
        kag_json_obj_set(mx, "media", o);
    }
    {
        kag_json_t *o = kag_json_object();
        kag_json_obj_set_bool(o, "enabled", (cli->suites_mask & BENCH_SUITE_DISPLAY) != 0);
        kag_json_t *ad = kag_json_array();
        kag_json_arr_push(ad, kag_json_string("GET /api/display"));
        kag_json_arr_push(ad, kag_json_string(":83/ws/display"));
        kag_json_obj_set(o, "auto_detected_m19_22", ad);
        kag_json_obj_set_int(o, "frames_per_mode", cli->quick ? 10 : 20);
        kag_json_t *modes = kag_json_array();
        kag_json_arr_push(modes, kag_json_string("fullscreen"));
        kag_json_arr_push(modes, kag_json_string("pip"));
        kag_json_obj_set(o, "modes", modes);
        kag_json_obj_set(mx, "display", o);
    }
    kag_json_obj_set(plan, "planned_matrix", mx);

    if (baseline_check) kag_json_obj_set(plan, "compare_baseline", baseline_check);
    else kag_json_obj_set_null(plan, "compare_baseline");

    /* P2-20: Scrub dry-run plan (redacts RFC-1918 host literals). */
    kag_json_t *scrubbed_plan = bench_scrub_secrets(plan);
    kag_json_free(plan);
    char *pretty = scrubbed_plan ? kag_json_stringify_pretty(scrubbed_plan, 2) : NULL;
    kag_json_free(scrubbed_plan);
    if (pretty) {
        printf("%s\n", pretty);
        free(pretty);
    }
    free(test_jpeg); free(test_vcaf); free(test_wav); free(test_vcsd); free(test_vcva);
    return 0;
}

static int face_bench_main(int argc, char **argv) {
    char errbuf[256] = { 0 };
    bench_cli_t cli;
    if (bench_parse_cli(argc, argv, &cli, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "error: %s\n", errbuf);
        return 2;
    }
    if (cli.show_help) {
        bench_print_help(stdout);
        return 0;
    }
    if (cli.dry_run) {
        return bench_run_dry_run(&cli);
    }

    kag_json_t *baseline_data = NULL;
    if (cli.compare_path[0]) {
        baseline_data = bench_load_json_file(cli.compare_path, errbuf, sizeof(errbuf));
        if (!baseline_data) {
            fprintf(stderr, "error: %s\n", errbuf);
            return 2;
        }
    }

    g_bench_stop = 0;
    struct sigaction sa, prev_int, prev_term;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = bench_on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do NOT set SA_RESTART so blocking syscalls abort cleanly. */
    (void)sigaction(SIGINT, &sa, &prev_int);
    (void)sigaction(SIGTERM, &sa, &prev_term);
    (void)signal(SIGPIPE, SIG_IGN);

    bench_tx_t tx;
    int tx_timeout_ms = (int)llround(cli.timeout_s * 1000.0);
    if (tx_timeout_ms < 100) tx_timeout_ms = 100;
    bench_tx_init(&tx, cli.host, cli.tcp_port, cli.http_port,
                  cli.stream_port, cli.voice_port, cli.display_port,
                  cli.token, tx_timeout_ms);

    bench_board_state_t orig_state;
    bool state_captured = false;
    bench_caps_t caps;
    memset(&caps, 0, sizeof(caps));

    double t_run0 = bench_now_s();
    kag_json_t *report = NULL;
    bool run_failed = false;

    /* P2-20: Redact RFC-1918 host/IP literals in stdout startup banner. */
    const char *disp_host = bench_is_rfc1918_ipv4(tx.host) ? "redacted" : tx.host;
    const char *disp_ip = bench_is_rfc1918_ipv4(tx.ip) ? "redacted" : tx.ip;
    printf("[bench] connecting to %s (%s) ...\n", disp_host, disp_ip);
    if (bench_capture_board_state(&tx, &orig_state, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "[bench] ERROR: %s\n", errbuf);
        run_failed = true;
    } else {
        state_captured = true;
        kag_json_t *init_info = bench_tx_get_info(&tx, errbuf, sizeof(errbuf));
        if (!init_info) {
            fprintf(stderr, "[bench] ERROR: %s\n", errbuf);
            run_failed = true;
        } else {
            bench_detect_capabilities(&tx, init_info, &caps);
            kag_json_free(init_info);
        }
    }

    /* Pre-run normalization scoped strictly to selected suites. */
    if (!run_failed && !g_bench_stop) {
        if (cli.suites_mask & (BENCH_SUITE_RENDER | BENCH_SUITE_MEDIA | BENCH_SUITE_DISPLAY)) {
            kag_json_t *b = kag_json_object();
            kag_json_obj_set_bool(b, "wake", true);
            kag_json_obj_set_bool(b, "hud", false);
            kag_json_obj_set_bool(b, "sound", false);
            kag_json_t *r = bench_tx_require_json_ok(&tx, "POST", "/api/settings", b,
                                                     "pre-run settings", 0, errbuf, sizeof(errbuf));
            kag_json_free(b);
            if (!r) { fprintf(stderr, "[bench] ERROR: %s\n", errbuf); run_failed = true; }
            kag_json_free(r);
        } else if (cli.suites_mask & (BENCH_SUITE_NET | BENCH_SUITE_VOICE | BENCH_SUITE_AGENT)) {
            kag_json_t *b = kag_json_object();
            kag_json_obj_set_bool(b, "sound", false);
            kag_json_t *r = bench_tx_require_json_ok(&tx, "POST", "/api/settings", b,
                                                     "pre-run mute sound", 0, errbuf, sizeof(errbuf));
            kag_json_free(b);
            if (!r) { fprintf(stderr, "[bench] ERROR: %s\n", errbuf); run_failed = true; }
            kag_json_free(r);
        }
    }
    if (!run_failed && !g_bench_stop && (cli.suites_mask & (BENCH_SUITE_RENDER | BENCH_SUITE_MEDIA))) {
        int st = 0;
        kag_json_t *r = NULL;
        if (bench_tx_clear_media(&tx, &st, &r, errbuf, sizeof(errbuf)) != 0 ||
            st != 200 || !kag_json_get_bool(r, "ok", false)) {
            fprintf(stderr, "[bench] ERROR: pre-run clear_media failed (status=%d)\n", st);
            run_failed = true;
        }
        kag_json_free(r);
    }
    if (!run_failed && !g_bench_stop && (cli.suites_mask & BENCH_SUITE_RENDER)) {
        kag_json_t *b = kag_json_object();
        kag_json_obj_set_str(b, "cmd", "mood");
        kag_json_obj_set_str(b, "face", "neutral");
        kag_json_t *r = bench_tx_require_json_ok(&tx, "POST", "/api/cmd", b,
                                                 "pre-run mood", 0, errbuf, sizeof(errbuf));
        kag_json_free(b);
        if (!r) { fprintf(stderr, "[bench] ERROR: %s\n", errbuf); run_failed = true; }
        kag_json_free(r);
    }
    if (!run_failed && !g_bench_stop && (cli.suites_mask & (BENCH_SUITE_RENDER | BENCH_SUITE_AGENT))) {
        bench_normalize_say_sprite(&tx);
        bench_sleep_ms(250);
    }

    bench_mem_t start_mem;
    memset(&start_mem, 0, sizeof(start_mem));
    if (!run_failed && !g_bench_stop) {
        if (bench_tx_get_mem(&tx, &start_mem, errbuf, sizeof(errbuf)) != 0) {
            fprintf(stderr, "[bench] ERROR: %s\n", errbuf);
            run_failed = true;
        }
    }

    kag_json_t *suites_out = kag_json_object();
    for (size_t i = 0; i < BENCH_NUM_SUITES && !run_failed && !g_bench_stop; i++) {
        if (!(cli.suites_mask & BENCH_SUITE_DEFS[i].bit)) continue;
        const char *sname = BENCH_SUITE_DEFS[i].name;
        double st0 = bench_now_s();
        kag_json_t *sres = NULL;
        switch (BENCH_SUITE_DEFS[i].bit) {
            case BENCH_SUITE_NET:     sres = bench_net(&tx, cli.quick, false); break;
            case BENCH_SUITE_RENDER:  sres = bench_render(&tx, &caps, cli.quick, false); break;
            case BENCH_SUITE_CAMERA:  sres = bench_camera(&tx, cli.quick, false); break;
            case BENCH_SUITE_VOICE:   sres = bench_voice(&tx, cli.voice_seconds, false); break;
            case BENCH_SUITE_AGENT:   sres = bench_agent(&tx, cli.quick, false); break;
            case BENCH_SUITE_MEDIA:   sres = bench_media(&tx, &caps, orig_state.pack, cli.quick, false); break;
            case BENCH_SUITE_DISPLAY: sres = bench_display(&tx, &caps, cli.quick, false); break;
            default: break;
        }
        if (!sres) sres = bench_suite_fail("out of memory");
        if (!kag_json_get_bool(sres, "ok", false) && !kag_json_get_bool(sres, "skipped", false)) {
            fprintf(stderr, "[%s] ERROR: %s\n", sname, kag_json_get_str(sres, "error", "failed"));
        }
        kag_json_obj_set_num(sres, "elapsed_s", bench_round_dec(bench_now_s() - st0, 2));
        kag_json_obj_set(suites_out, sname, sres);
    }

    if (!run_failed && !g_bench_stop) {
        if (cli.suites_mask & (BENCH_SUITE_RENDER | BENCH_SUITE_AGENT)) {
            bench_normalize_say_sprite(&tx);
            bench_sleep_ms(250);
        }
        bench_mem_t end_mem;
        kag_json_t *end_info = bench_tx_get_info(&tx, errbuf, sizeof(errbuf));
        if (!end_info) {
            fprintf(stderr, "[bench] ERROR: %s\n", errbuf);
            run_failed = true;
        } else {
            end_mem.free_psram_kb = kag_json_get_int(end_info, "free_psram_kb", 0);
            end_mem.free_internal_kb = kag_json_get_int(end_info, "free_internal_kb", 0);
            int64_t total_psram_delta = end_mem.free_psram_kb - start_mem.free_psram_kb;
            int64_t total_internal_delta = end_mem.free_internal_kb - start_mem.free_internal_kb;

            kag_json_t *passed_arr = kag_json_array();
            kag_json_t *skipped_arr = kag_json_array();
            kag_json_t *failed_arr = kag_json_array();
            for (size_t i = 0; i < kag_json_len(suites_out); i++) {
                const char *sn = kag_json_obj_key(suites_out, i);
                kag_json_t *sv = kag_json_obj_val(suites_out, i);
                if (kag_json_get_bool(sv, "skipped", false)) {
                    kag_json_arr_push(skipped_arr, kag_json_string(sn));
                } else if (kag_json_get_bool(sv, "ok", false)) {
                    kag_json_arr_push(passed_arr, kag_json_string(sn));
                } else {
                    kag_json_arr_push(failed_arr, kag_json_string(sn));
                }
            }

            char ts_buf[32], rev_buf[64];
            bench_utc_timestamp(ts_buf, sizeof(ts_buf));
            bench_get_git_rev(rev_buf, sizeof(rev_buf));

            kag_json_t *raw_rep = kag_json_object();
            kag_json_obj_set_int(raw_rep, "schema_version", BENCH_SCHEMA_VERSION);
            kag_json_obj_set_str(raw_rep, "timestamp", ts_buf);
            kag_json_obj_set_str(raw_rep, "git_rev", rev_buf);
            kag_json_obj_set_str(raw_rep, "mode", cli.quick ? "quick" : "full");
            kag_json_obj_set_num(raw_rep, "duration_s", bench_round_dec(bench_now_s() - t_run0, 2));
            kag_json_obj_set_str(raw_rep, "host", cli.host);
            kag_json_obj_set_str(raw_rep, "resolved_ip", tx.ip);
            kag_json_obj_set_str(raw_rep, "partition", kag_json_get_str(end_info, "partition", ""));
            kag_json_obj_set_str(raw_rep, "version", kag_json_get_str(end_info, "version", ""));
            kag_json_obj_set_str(raw_rep, "pack", orig_state.pack);
            kag_json_obj_set_bool(raw_rep, "boot_healthy", kag_json_get_bool(end_info, "boot_healthy", false));

            kag_json_t *caps_j = kag_json_object();
            kag_json_obj_set_bool(caps_j, "prompt", caps.prompt);
            kag_json_obj_set_bool(caps_j, "widget", caps.widget);
            kag_json_obj_set_bool(caps_j, "display", caps.display);
            kag_json_obj_set_bool(caps_j, "pip", caps.pip);
            kag_json_obj_set(raw_rep, "capabilities", caps_j);

            kag_json_t *mem_j = kag_json_object();
            kag_json_obj_set_int(mem_j, "start_psram_kb", start_mem.free_psram_kb);
            kag_json_obj_set_int(mem_j, "end_psram_kb", end_mem.free_psram_kb);
            kag_json_obj_set_int(mem_j, "total_psram_delta_kb", total_psram_delta);
            kag_json_obj_set_int(mem_j, "start_internal_kb", start_mem.free_internal_kb);
            kag_json_obj_set_int(mem_j, "end_internal_kb", end_mem.free_internal_kb);
            kag_json_obj_set_int(mem_j, "total_internal_delta_kb", total_internal_delta);
            kag_json_obj_set(raw_rep, "memory", mem_j);

            kag_json_obj_set(raw_rep, "suites", suites_out);
            suites_out = NULL;

            bool sum_ok = (kag_json_len(failed_arr) == 0 &&
                           total_psram_delta >= -BENCH_DEFAULT_THRESHOLDS.psram_leak_fail_kb &&
                           total_internal_delta >= -BENCH_DEFAULT_THRESHOLDS.internal_leak_fail_kb);
            kag_json_t *sum_j = kag_json_object();
            kag_json_obj_set_bool(sum_j, "ok", sum_ok);
            kag_json_obj_set(sum_j, "passed_suites", passed_arr);
            kag_json_obj_set(sum_j, "skipped_suites", skipped_arr);
            kag_json_obj_set(sum_j, "failed_suites", failed_arr);
            kag_json_obj_set_int(sum_j, "total_psram_delta_kb", total_psram_delta);
            kag_json_obj_set_int(sum_j, "total_internal_delta_kb", total_internal_delta);
            kag_json_obj_set(raw_rep, "summary", sum_j);

            report = bench_scrub_secrets(raw_rep);
            kag_json_free(raw_rep);
            kag_json_free(end_info);
        }
    }
    kag_json_free(suites_out);

    /* Always restore board state (even on SIGINT/SIGTERM or suite errors!) unless --no-restore. */
    bool was_interrupted = (g_bench_stop != 0);
    bool restore_skipped = cli.no_restore;
    bool restore_attempted = false;
    bool restore_verified = false;
    kag_json_t *restore_errors = kag_json_array();
    if (state_captured && !restore_skipped) {
        restore_attempted = true;
        printf("[bench] restoring original board state ...\n");
        kag_json_free(restore_errors);
        restore_errors = NULL;
        restore_verified = bench_restore_board_state(&tx, &orig_state, &caps,
                                                     cli.suites_mask, &restore_errors, false);
    }

    (void)sigaction(SIGINT, &prev_int, NULL);
    (void)sigaction(SIGTERM, &prev_term, NULL);

    if (was_interrupted) {
        if (!state_captured) {
            fprintf(stderr, "\n[bench] interrupted before board state was captured.\n");
        } else if (restore_skipped) {
            fprintf(stderr, "\n[bench] interrupted (--no-restore set).\n");
        } else if (restore_verified) {
            fprintf(stderr, "\n[bench] interrupted (board restored and verified).\n");
        } else {
            fprintf(stderr, "\n[bench] interrupted (WARNING: board restoration FAILED).\n");
        }
        kag_json_free(restore_errors);
        kag_json_free(report);
        kag_json_free(baseline_data);
        return 130;
    }

    if (run_failed || !report) {
        if (state_captured && !restore_skipped && !restore_verified) {
            fprintf(stderr, "[bench] WARNING: board restoration also FAILED\n");
        }
        kag_json_free(restore_errors);
        kag_json_free(report);
        kag_json_free(baseline_data);
        return 1;
    }

    /* F-04: Never report restore.ok=true when --no-restore skipped restoration. */
    bool restore_ok_val = (!restore_skipped && restore_verified);
    kag_json_t *restore_obj = kag_json_object();
    kag_json_obj_set_bool(restore_obj, "ok", restore_ok_val);
    kag_json_obj_set_bool(restore_obj, "skipped", restore_skipped);
    kag_json_obj_set_bool(restore_obj, "attempted", restore_attempted);
    kag_json_obj_set(restore_obj, "errors", restore_errors);
    kag_json_obj_set(report, "restore", restore_obj);

    kag_json_t *sum_j = kag_json_get(report, "summary");
    kag_json_obj_set_bool(sum_j, "restore_ok", restore_ok_val);
    if (restore_skipped) {
        kag_json_obj_set_bool(sum_j, "restore_skipped", true);
    } else if (!restore_verified) {
        kag_json_obj_set_bool(sum_j, "ok", false);
    }

    bench_print_run_summary(report);

    int exit_code = (kag_json_get_bool(sum_j, "ok", false) && (restore_skipped || restore_verified)) ? 0 : 1;

    bench_cmp_result_t cmp_res;
    memset(&cmp_res, 0, sizeof(cmp_res));
    bool has_cmp = false;
    if (baseline_data) {
        bench_compare_reports(baseline_data, report, NULL, cli.strict_net, &cmp_res);
        has_cmp = true;
        char *tbl = bench_format_compare_table(&cmp_res);
        if (tbl) {
            printf("\n%s\n", tbl);
            free(tbl);
        }
        if (!cmp_res.summary.passed) exit_code = 1;
    }

    /* F-11: Propagate serialization / OOM failures with stderr diagnostic and exit_code=1. */
    if (cli.save_path[0]) {
        kag_json_t *scrubbed = bench_scrub_secrets(report);
        if (!scrubbed) {
            fprintf(stderr, "[bench] ERROR scrubbing JSON report (out of memory)\n");
            exit_code = 1;
        } else {
            char *pretty = kag_json_stringify_pretty(scrubbed, 2);
            kag_json_free(scrubbed);
            if (!pretty) {
                fprintf(stderr, "[bench] ERROR serializing JSON report (out of memory)\n");
                exit_code = 1;
            } else {
                size_t plen = strlen(pretty);
                char *with_nl = (char *)malloc(plen + 2);
                if (!with_nl) {
                    fprintf(stderr, "[bench] ERROR allocating JSON save buffer (out of memory)\n");
                    exit_code = 1;
                } else {
                    memcpy(with_nl, pretty, plen);
                    with_nl[plen] = '\n';
                    with_nl[plen + 1] = '\0';
                    if (bench_save_atomic(cli.save_path, (const uint8_t *)with_nl, plen + 1,
                                          errbuf, sizeof(errbuf)) != 0) {
                        fprintf(stderr, "[bench] ERROR saving JSON report: %s\n", errbuf);
                        exit_code = 1;
                    } else {
                        printf("[bench] saved JSON report -> %s\n", cli.save_path);
                    }
                    free(with_nl);
                }
                free(pretty);
            }
        }
    }

    if (cli.markdown_enabled) {
        char *md = bench_render_markdown_report(report, has_cmp ? &cmp_res : NULL);
        if (!md) {
            fprintf(stderr, "[bench] ERROR rendering Markdown report (out of memory)\n");
            exit_code = 1;
        } else {
            if (cli.markdown_path[0]) {
                if (bench_save_atomic(cli.markdown_path, (const uint8_t *)md, strlen(md),
                                      errbuf, sizeof(errbuf)) != 0) {
                    fprintf(stderr, "[bench] ERROR saving Markdown report: %s\n", errbuf);
                    exit_code = 1;
                } else {
                    printf("[bench] saved Markdown report -> %s\n", cli.markdown_path);
                }
            } else {
                printf("\n%s", md);
            }
            free(md);
        }
    }

    bench_cmp_free(&cmp_res);
    kag_json_free(report);
    kag_json_free(baseline_data);
    return exit_code;
}

#ifndef FACE_BENCH_NO_MAIN
int main(int argc, char **argv) {
    return face_bench_main(argc, argv);
}
#endif
