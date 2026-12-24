/*
 * face_voice.c — Pure-C11 push-to-talk & full-duplex conversational voice
 * companion for Kagamian (:80/ws and :82/ws/voice).
 *
 * Parity replacement for tools/face_voice.py + tools/face_voice_dsp.py on top
 * of tools/c/kag_*.{h,c}.
 *
 * Safety & correctness guarantees:
 *   - M-26: zero shell injection (strict fork/execvp argv splitting, no system/popen);
 *           tap-toggle pause always bumps gen and syncs board active_gen.
 *   - M-27: clean EOF/socket/pipe teardown and zero FD leaks across threads.
 *   - M-28: espeak-ng --stdout -- <text> | ffmpeg pipeline with "--" flag guard
 *           and clean SIGTERM -> SIGKILL + waitpid reaping.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_client.h"
#include "kag_dsp.h"
#include "kag_fs.h"
#include "kag_json.h"
#include "kag_net.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VOICE_DEFAULT_SYSTEM_PROMPT \
    "You are Kosmo, a friendly expressive desktop robot face. " \
    "Reply in 1-2 short, natural spoken sentences (under 35 words)."

typedef struct {
    char     host[256];
    uint16_t http_port;
    uint16_t voice_port;
    char     token[256];

    bool     duplex;
    bool     chat;
    char     tts_test[1024];
    double   soak_seconds;
    int      mic_ms;

    char     stt_backend[32];
    char     stt_url[512];
    char     stt_model[256];
    char     stt_api_key[256];
    char     stt_lang[32];
    char     asr_cmd[1024];

    char     llm_url[512];
    char     llm_model[128];
    char     llm_api_key[256];
    char     system_prompt[1024];

    char     tts_cmd[1024];
    char     voice_name[64];
    bool     no_aec;

    char     handler[1024];
    bool     echo_test;

    char     wake_word[128];
    double   followup_seconds;
    bool     tap_toggle;

    bool     once;
    bool     dry_run;
    bool     json_out;
} voice_opts_t;

static volatile sig_atomic_t g_sig_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_sig_stop = 1;
}

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_sec(double s) {
    if (s <= 0.0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    nanosleep(&ts, NULL);
}

static struct timespec mono_deadline_from_now(double delta_s) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (delta_s > 0.0) {
        time_t sec = (time_t)delta_s;
        long nsec = (long)((delta_s - (double)sec) * 1e9);
        ts.tv_sec += sec;
        ts.tv_nsec += nsec;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
    }
    return ts;
}

static int init_mono_cond(pthread_cond_t *cv) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) return -1;
    (void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    int rc = pthread_cond_init(cv, &attr);
    pthread_condattr_destroy(&attr);
    return rc;
}

static char *trim_inplace(char *s) {
    if (!s) return s;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static const char *first_nonempty(const char *a, const char *b, const char *c) {
    if (a && a[0]) return a;
    if (b && b[0]) return b;
    if (c && c[0]) return c;
    return "";
}

/* ============================================================================
 * Safe POSIX PATH lookup, shlex-style argv splitting & fork/execvp (M-26/M-27)
 * ============================================================================ */

static bool find_in_path(const char *bin, char *out_path, size_t cap) {
    if (!bin || !bin[0]) return false;
    if (strchr(bin, '/')) {
        struct stat st;
        if (stat(bin, &st) == 0 && S_ISREG(st.st_mode) && access(bin, X_OK) == 0) {
            if (out_path && cap > 0) snprintf(out_path, cap, "%s", bin);
            return true;
        }
        return false;
    }
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/usr/bin:/bin";
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        char cand[512];
        int n = (dlen == 0)
                ? snprintf(cand, sizeof(cand), "./%s", bin)
                : snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, bin);
        if (n > 0 && (size_t)n < sizeof(cand)) {
            struct stat st;
            if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) && access(cand, X_OK) == 0) {
                if (out_path && cap > 0) snprintf(out_path, cap, "%s", cand);
                return true;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static void free_argv(char **argv) {
    if (!argv) return;
    for (size_t i = 0; argv[i]; i++) free(argv[i]);
    free(argv);
}

/* M-26: Safe POSIX shell-like tokenizer (NO shell execution). */
static int split_cmd_argv(const char *cmd, char ***out_argv, int *out_argc,
                          char *err, size_t err_cap) {
    *out_argv = NULL;
    if (out_argc) *out_argc = 0;
    if (err && err_cap > 0) err[0] = '\0';
    if (!cmd) return 0;

    char **argv = NULL;
    size_t argc = 0;
    size_t cap = 0;

    const char *p = cmd;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;

        kag_buf_t tok;
        kag_buf_init(&tok);
        bool in_sq = false;
        bool in_dq = false;

        while (*p) {
            char ch = *p;
            if (in_sq) {
                if (ch == '\'') {
                    in_sq = false;
                } else {
                    if (kag_buf_append(&tok, &ch, 1) != 0) {
                        kag_buf_free(&tok); free_argv(argv);
                        snprintf(err, err_cap, "out of memory");
                        return -1;
                    }
                }
                p++;
            } else if (in_dq) {
                if (ch == '"') {
                    in_dq = false;
                    p++;
                } else if (ch == '\\' && (p[1] == '"' || p[1] == '\\' || p[1] == '$' || p[1] == '`')) {
                    p++;
                    if (kag_buf_append(&tok, p, 1) != 0) {
                        kag_buf_free(&tok); free_argv(argv);
                        snprintf(err, err_cap, "out of memory");
                        return -1;
                    }
                    p++;
                } else {
                    if (kag_buf_append(&tok, &ch, 1) != 0) {
                        kag_buf_free(&tok); free_argv(argv);
                        snprintf(err, err_cap, "out of memory");
                        return -1;
                    }
                    p++;
                }
            } else {
                if (isspace((unsigned char)ch)) break;
                if (ch == '\'') {
                    in_sq = true;
                    p++;
                } else if (ch == '"') {
                    in_dq = true;
                    p++;
                } else if (ch == '\\') {
                    p++;
                    if (!*p) {
                        kag_buf_free(&tok); free_argv(argv);
                        snprintf(err, err_cap, "trailing backslash in command");
                        return -1;
                    }
                    if (kag_buf_append(&tok, p, 1) != 0) {
                        kag_buf_free(&tok); free_argv(argv);
                        snprintf(err, err_cap, "out of memory");
                        return -1;
                    }
                    p++;
                } else {
                    if (kag_buf_append(&tok, &ch, 1) != 0) {
                        kag_buf_free(&tok); free_argv(argv);
                        snprintf(err, err_cap, "out of memory");
                        return -1;
                    }
                    p++;
                }
            }
        }

        if (in_sq || in_dq) {
            kag_buf_free(&tok);
            free_argv(argv);
            snprintf(err, err_cap, "unclosed quote in command template");
            return -1;
        }

        char nul = '\0';
        if (kag_buf_append(&tok, &nul, 1) != 0) {
            kag_buf_free(&tok);
            free_argv(argv);
            snprintf(err, err_cap, "out of memory");
            return -1;
        }

        if (argc + 2 > cap) {
            size_t ncap = cap ? cap * 2 : 8;
            char **na = (char **)realloc(argv, ncap * sizeof(char *));
            if (!na) {
                kag_buf_free(&tok);
                free_argv(argv);
                snprintf(err, err_cap, "out of memory");
                return -1;
            }
            argv = na;
            cap = ncap;
        }
        argv[argc++] = (char *)tok.data;
        argv[argc] = NULL;
    }

    *out_argv = argv;
    if (out_argc) *out_argc = (int)argc;
    return 0;
}

static int validate_cmd_template(const char *cmd, char *resolved_out, size_t resolved_cap,
                                 char *err, size_t err_cap) {
    if (resolved_out && resolved_cap > 0) resolved_out[0] = '\0';
    if (err && err_cap > 0) err[0] = '\0';
    if (!cmd) return 0;

    const char *p = cmd;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return 0;

    char **argv = NULL;
    int argc = 0;
    if (split_cmd_argv(cmd, &argv, &argc, err, err_cap) != 0) return -1;
    if (argc == 0) {
        free_argv(argv);
        snprintf(err, err_cap, "command template is empty");
        return -1;
    }
    char resolved[512];
    if (!find_in_path(argv[0], resolved, sizeof(resolved))) {
        snprintf(err, err_cap, "binary not found or not executable: %s", argv[0]);
        free_argv(argv);
        return -1;
    }
    if (resolved_out && resolved_cap > 0) {
        snprintf(resolved_out, resolved_cap, "%s", resolved);
    }
    free_argv(argv);
    return 0;
}

static char *replace_placeholder(const char *src, const char *needle, const char *val) {
    if (!src) return dup_str("");
    if (!needle || !needle[0]) return dup_str(src);
    if (!val) val = "";
    size_t nlen = strlen(needle);
    size_t vlen = strlen(val);

    kag_buf_t out;
    kag_buf_init(&out);
    const char *p = src;
    while (*p) {
        const char *hit = strstr(p, needle);
        if (!hit) {
            if (kag_buf_append(&out, p, strlen(p)) != 0) {
                kag_buf_free(&out);
                return NULL;
            }
            break;
        }
        if (hit > p && kag_buf_append(&out, p, (size_t)(hit - p)) != 0) {
            kag_buf_free(&out);
            return NULL;
        }
        if (vlen > 0 && kag_buf_append(&out, val, vlen) != 0) {
            kag_buf_free(&out);
            return NULL;
        }
        p = hit + nlen;
    }
    char nul = '\0';
    if (kag_buf_append(&out, &nul, 1) != 0) {
        kag_buf_free(&out);
        return NULL;
    }
    return (char *)out.data;
}

static char **substitute_argv_tpl(const char *cmd, const char *in_wav,
                                  const char *out_wav, const char *text,
                                  bool *did_sub_in_wav, bool *did_sub_text,
                                  char *err, size_t err_cap) {
    char **raw = NULL;
    int argc = 0;
    if (split_cmd_argv(cmd, &raw, &argc, err, err_cap) != 0 || argc == 0) {
        free_argv(raw);
        return NULL;
    }
    if (did_sub_in_wav) *did_sub_in_wav = false;
    if (did_sub_text) *did_sub_text = false;

    char **out = (char **)calloc((size_t)argc + 2, sizeof(char *));
    if (!out) {
        free_argv(raw);
        return NULL;
    }
    for (int i = 0; i < argc; i++) {
        if (did_sub_in_wav && strstr(raw[i], "{in_wav}")) *did_sub_in_wav = true;
        if (did_sub_text && strstr(raw[i], "{text}")) *did_sub_text = true;
        char *s1 = replace_placeholder(raw[i], "{in_wav}", in_wav ? in_wav : "");
        char *s2 = replace_placeholder(s1, "{out_wav}", out_wav ? out_wav : "");
        char *s3 = replace_placeholder(s2, "{text}", text ? text : "");
        free(s1);
        free(s2);
        if (!s3) {
            free_argv(out);
            free_argv(raw);
            return NULL;
        }
        out[i] = s3;
    }
    free_argv(raw);
    return out;
}

static pid_t waitpid_eintr_v(pid_t pid, int *status, int options) {
    pid_t w;
    do {
        w = waitpid(pid, status, options);
    } while (w < 0 && errno == EINTR);
    return w;
}

static int make_cloexec_pipe_v(int pfd[2]) {
    if (pipe(pfd) != 0) return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

static void reap_child_clean(pid_t pid) {
    if (pid <= 0) return;
    int status = 0;
    pid_t w = waitpid_eintr_v(pid, &status, WNOHANG);
    if (w == pid || (w < 0 && errno == ECHILD)) return;
    (void)kill(pid, SIGTERM);
    for (int i = 0; i < 25; i++) {
        w = waitpid_eintr_v(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) return;
        sleep_sec(0.01);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid_eintr_v(pid, &status, 0);
}

/* M-26/M-27: Run argv via fork/execvp with optional stdin bytes and stdout/stderr capture. */
static int run_exec_io(char *const argv[], const uint8_t *stdin_data, size_t stdin_len,
                       int timeout_ms, uint8_t **out_stdout, size_t *out_stdout_len,
                       char **out_stderr, int *out_exit_code,
                       char *err, size_t err_cap) {
    if (out_stdout) *out_stdout = NULL;
    if (out_stdout_len) *out_stdout_len = 0;
    if (out_stderr) *out_stderr = NULL;
    if (out_exit_code) *out_exit_code = -1;
    if (err && err_cap > 0) err[0] = '\0';

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};

    if (stdin_data && stdin_len > 0) {
        if (make_cloexec_pipe_v(in_pipe) != 0) {
            snprintf(err, err_cap, "pipe(stdin) failed: %s", strerror(errno));
            return -1;
        }
    }
    if (make_cloexec_pipe_v(out_pipe) != 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        snprintf(err, err_cap, "pipe(stdout) failed: %s", strerror(errno));
        return -1;
    }
    if (make_cloexec_pipe_v(err_pipe) != 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        close(out_pipe[0]); close(out_pipe[1]);
        snprintf(err, err_cap, "pipe(stderr) failed: %s", strerror(errno));
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        snprintf(err, err_cap, "fork failed: %s", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        if (in_pipe[0] >= 0) {
            close(in_pipe[1]);
            dup2(in_pipe[0], STDIN_FILENO);
            close(in_pipe[0]);
        } else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        }
        close(out_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(out_pipe[1]);

        close(err_pipe[0]);
        dup2(err_pipe[1], STDERR_FILENO);
        close(err_pipe[1]);

        execvp(argv[0], argv);
        _exit(127);
    }

    if (in_pipe[0] >= 0) close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);

    int wfd = in_pipe[1];
    int rfd_out = out_pipe[0];
    int rfd_err = err_pipe[0];

    if (wfd >= 0) fcntl(wfd, F_SETFL, O_NONBLOCK);
    fcntl(rfd_out, F_SETFL, O_NONBLOCK);
    fcntl(rfd_err, F_SETFL, O_NONBLOCK);

    kag_buf_t bo, be;
    kag_buf_init(&bo);
    kag_buf_init(&be);
    size_t in_off = 0;
    int64_t deadline = kag_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 60000);
    bool timed_out = false;
    bool mem_err = false;

    while (wfd >= 0 || rfd_out >= 0 || rfd_err >= 0) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) {
            timed_out = true;
            break;
        }
        if (g_sig_stop) {
            timed_out = true;
            break;
        }
        struct pollfd pfds[3];
        int nfds = 0;
        int idx_in = -1, idx_out = -1, idx_err = -1;
        if (wfd >= 0) {
            idx_in = nfds;
            pfds[nfds].fd = wfd;
            pfds[nfds].events = POLLOUT;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (rfd_out >= 0) {
            idx_out = nfds;
            pfds[nfds].fd = rfd_out;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (rfd_err >= 0) {
            idx_err = nfds;
            pfds[nfds].fd = rfd_err;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int wait_ms = (rem > 100) ? 100 : (int)rem;
        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t nw = write(wfd, stdin_data + in_off, stdin_len - in_off);
            if (nw > 0) {
                in_off += (size_t)nw;
                if (in_off >= stdin_len) {
                    close(wfd);
                    wfd = -1;
                }
            } else if (nw < 0 && errno != EAGAIN && errno != EINTR) {
                close(wfd);
                wfd = -1;
            }
        }
        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t tmp[8192];
            ssize_t nr = read(rfd_out, tmp, sizeof(tmp));
            if (nr > 0) {
                if (bo.len + (size_t)nr <= 16u * 1024u * 1024u) {
                    if (kag_buf_append(&bo, tmp, (size_t)nr) != 0) mem_err = true;
                }
            } else if (nr == 0 || (nr < 0 && errno != EAGAIN && errno != EINTR)) {
                close(rfd_out);
                rfd_out = -1;
            }
        }
        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t tmp[4096];
            ssize_t nr = read(rfd_err, tmp, sizeof(tmp));
            if (nr > 0) {
                if (be.len + (size_t)nr <= 256u * 1024u) {
                    if (kag_buf_append(&be, tmp, (size_t)nr) != 0) mem_err = true;
                }
            } else if (nr == 0 || (nr < 0 && errno != EAGAIN && errno != EINTR)) {
                close(rfd_err);
                rfd_err = -1;
            }
        }
        if (mem_err) break;
    }

    if (wfd >= 0) close(wfd);
    if (rfd_out >= 0) close(rfd_out);
    if (rfd_err >= 0) close(rfd_err);

    /* P2-02: Enforce monotonic deadline even after child closes pipes. */
    int status = 0;
    pid_t wr = 0;
    if (!timed_out && !mem_err) {
        while (true) {
            wr = waitpid_eintr_v(pid, &status, WNOHANG);
            if (wr == pid) break;
            if (wr < 0 && errno == ECHILD) break;
            if (g_sig_stop || kag_monotonic_ms() >= deadline) {
                timed_out = true;
                break;
            }
            sleep_sec(0.01);
        }
    }
    if (timed_out || mem_err) {
        reap_child_clean(pid);
        kag_buf_free(&bo);
        kag_buf_free(&be);
        snprintf(err, err_cap, "%s", mem_err ? "out of memory" : "subprocess timed out");
        return -1;
    }

    int code = (wr == pid && WIFEXITED(status)) ? WEXITSTATUS(status) : 128;
    if (out_exit_code) *out_exit_code = code;

    char nul = '\0';
    (void)kag_buf_append(&bo, &nul, 1);
    (void)kag_buf_append(&be, &nul, 1);

    if (out_stdout) {
        *out_stdout = bo.data;
        if (out_stdout_len) *out_stdout_len = bo.len > 0 ? bo.len - 1 : 0;
    } else {
        kag_buf_free(&bo);
    }
    if (out_stderr) {
        *out_stderr = (char *)be.data;
    } else {
        kag_buf_free(&be);
    }
    return 0;
}

/* ============================================================================
 * Voice TTS Stream Wrapper (supports default M-28 espeak-ng, --voice, --tts-cmd)
 * ============================================================================ */

typedef struct {
    bool             use_kag_tts;
    kag_tts_stream_t kag_ts;
    bool             use_custom_pipe;
    pid_t            p1;
    pid_t            p2;
    int              out_fd;
    uint8_t         *mem_pcm;
    size_t           mem_len;
    size_t           mem_off;
} voice_tts_t;

static int wav_to_pcm16_16k(const uint8_t *wav, size_t wav_len,
                            uint8_t **out_pcm, size_t *out_len,
                            char *err, size_t err_cap) {
    *out_pcm = NULL;
    *out_len = 0;

    int16_t *samples = NULL;
    size_t n_samples = 0;
    uint32_t rate = 0;
    uint16_t ch = 0;
    if (kag_wav_parse_pcm16(wav, wav_len, &samples, &n_samples, &rate, &ch, NULL, 0) == 0 &&
        rate == KAG_VOICE_SAMPLE_RATE && ch == 1) {
        *out_pcm = (uint8_t *)samples;
        *out_len = n_samples * 2u;
        return 0;
    }
    free(samples);

    /* Resample via fork/execvp ffmpeg (zero shell). */
    char *const argv[] = {
        (char *)"ffmpeg", (char *)"-loglevel", (char *)"error",
        (char *)"-i", (char *)"pipe:0",
        (char *)"-f", (char *)"s16le", (char *)"-ac", (char *)"1",
        (char *)"-ar", (char *)"16000", (char *)"pipe:1", NULL
    };
    int code = -1;
    char *stderr_s = NULL;
    int rc = run_exec_io(argv, wav, wav_len, 15000, out_pcm, out_len, &stderr_s, &code, err, err_cap);
    free(stderr_s);
    if (rc != 0 || code != 0) {
        free(*out_pcm);
        *out_pcm = NULL;
        *out_len = 0;
        if (!err[0]) snprintf(err, err_cap, "ffmpeg WAV conversion failed (exit %d)", code);
        return -1;
    }
    return 0;
}

static int voice_tts_open(voice_tts_t *vt, const voice_opts_t *opts, const char *text,
                          char *err, size_t err_cap) {
    memset(vt, 0, sizeof(*vt));
    vt->p1 = -1;
    vt->p2 = -1;
    vt->out_fd = -1;
    if (err && err_cap > 0) err[0] = '\0';
    if (!text || !text[0]) {
        snprintf(err, err_cap, "empty TTS text");
        return -1;
    }

    /* Path 1: Custom --tts-cmd (fork/execvp, zero shell injection). */
    if (opts && opts->tts_cmd[0]) {
        char pdir[256], rhex[17], out_wav[512];
        bool uses_out_wav = (strstr(opts->tts_cmd, "{out_wav}") != NULL);
        out_wav[0] = '\0';
        if (uses_out_wav) {
            if (kag_private_dir(NULL, "kagamian-voice", pdir, sizeof(pdir)) != 0 ||
                kag_random_hex(rhex, 8) != 0) {
                snprintf(err, err_cap, "failed creating private dir for --tts-cmd");
                return -1;
            }
            snprintf(out_wav, sizeof(out_wav), "%s/tts-%s.wav", pdir, rhex);
        }
        bool did_text = false;
        char **argv = substitute_argv_tpl(opts->tts_cmd, "", out_wav, text,
                                          NULL, &did_text, err, err_cap);
        if (!argv) return -1;
        if (!did_text) {
            int argc = 0;
            while (argv[argc]) argc++;
            argv[argc] = dup_str(text);
            argv[argc + 1] = NULL;
        }
        uint8_t *so = NULL;
        size_t so_len = 0;
        char *se = NULL;
        int code = -1;
        int rc = run_exec_io(argv, NULL, 0, 30000, &so, &so_len, &se, &code, err, err_cap);
        free_argv(argv);
        if (rc != 0 || code != 0) {
            if (se && se[0]) snprintf(err, err_cap, "--tts-cmd failed (%d): %s", code, se);
            else if (!err[0]) snprintf(err, err_cap, "--tts-cmd failed (exit %d)", code);
            free(so);
            free(se);
            if (out_wav[0]) unlink(out_wav);
            return -1;
        }
        free(se);

        uint8_t *raw = so;
        size_t raw_len = so_len;
        if (uses_out_wav) {
            free(so);
            raw = NULL;
            raw_len = 0;
            int rrc = kag_read_file(out_wav, &raw, &raw_len, 8u * 1024u * 1024u, err, err_cap);
            unlink(out_wav);
            if (rrc != 0) return -1;
        }

        if (kag_is_valid_wav(raw, raw_len)) {
            int wrc = wav_to_pcm16_16k(raw, raw_len, &vt->mem_pcm, &vt->mem_len, err, err_cap);
            free(raw);
            return wrc;
        }
        vt->mem_pcm = raw;
        vt->mem_len = raw_len;
        return 0;
    }

    /* Path 2: Custom --voice NAME with espeak-ng -v <voice> --stdout -- <text> | ffmpeg (M-28). */
    if (opts && opts->voice_name[0] && opts->voice_name[0] != '-') {
        char espeak_bin[512], ffmpeg_bin[512];
        if (!find_in_path("espeak-ng", espeak_bin, sizeof(espeak_bin)) &&
            !find_in_path("espeak", espeak_bin, sizeof(espeak_bin))) {
            snprintf(err, err_cap, "espeak-ng/espeak not found in PATH");
            return -1;
        }
        if (!find_in_path("ffmpeg", ffmpeg_bin, sizeof(ffmpeg_bin))) {
            snprintf(err, err_cap, "ffmpeg not found in PATH");
            return -1;
        }
        int p12[2] = {-1, -1}, p2p[2] = {-1, -1};
        if (make_cloexec_pipe_v(p12) != 0) return -1;
        if (make_cloexec_pipe_v(p2p) != 0) { close(p12[0]); close(p12[1]); return -1; }
        pid_t p1 = fork();
        if (p1 < 0) {
            close(p12[0]); close(p12[1]); close(p2p[0]); close(p2p[1]);
            return -1;
        }
        if (p1 == 0) {
            close(p12[0]); close(p2p[0]); close(p2p[1]);
            dup2(p12[1], STDOUT_FILENO);
            close(p12[1]);
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
            char *const argv1[] = {
                espeak_bin, (char *)"-v", (char *)opts->voice_name,
                (char *)"--stdout", (char *)"--", (char *)text, NULL
            };
            execv(espeak_bin, argv1);
            _exit(127);
        }
        close(p12[1]);
        pid_t p2 = fork();
        if (p2 < 0) {
            close(p12[0]); close(p2p[0]); close(p2p[1]);
            (void)kill(p1, SIGKILL);
            (void)waitpid_eintr_v(p1, NULL, 0);
            return -1;
        }
        if (p2 == 0) {
            close(p2p[0]);
            dup2(p12[0], STDIN_FILENO);
            close(p12[0]);
            dup2(p2p[1], STDOUT_FILENO);
            close(p2p[1]);
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
            char *const argv2[] = {
                ffmpeg_bin, (char *)"-loglevel", (char *)"error",
                (char *)"-i", (char *)"pipe:0",
                (char *)"-f", (char *)"s16le", (char *)"-ac", (char *)"1",
                (char *)"-ar", (char *)"16000", (char *)"pipe:1", NULL
            };
            execv(ffmpeg_bin, argv2);
            _exit(127);
        }
        close(p12[0]);
        close(p2p[1]);
        vt->use_custom_pipe = true;
        vt->p1 = p1;
        vt->p2 = p2;
        vt->out_fd = p2p[0];
        return 0;
    }

    /* Path 3: Default kag_tts_stream_open (M-28 hardened espeak-ng -- <text> | ffmpeg). */
    if (kag_tts_stream_open(&vt->kag_ts, text, KAG_VOICE_SAMPLE_RATE,
                            KAG_VOICE_FRAME_SAMPLES, err, err_cap) != 0) {
        return -1;
    }
    vt->use_kag_tts = true;
    return 0;
}

/* P2-02: Cancellation & deadline-aware TTS frame reader using short poll() slices. */
static ssize_t voice_tts_read_frame_ex(voice_tts_t *vt, int16_t out[KAG_VOICE_FRAME_SAMPLES],
                                       int timeout_ms, kag_cancel_fn cancel_fn, void *cancel_ctx) {
    if (vt->use_kag_tts) {
        return kag_tts_stream_read_frame_ex(&vt->kag_ts, out, KAG_VOICE_FRAME_SAMPLES,
                                            timeout_ms, cancel_fn, cancel_ctx);
    }
    if (vt->use_custom_pipe) {
        int eff_ms = (timeout_ms > 0) ? timeout_ms : 15000;
        int64_t deadline = kag_monotonic_ms() + (int64_t)eff_ms;
        uint8_t *dst = (uint8_t *)out;
        size_t got = 0;
        while (got < KAG_VOICE_FRAME_BYTES) {
            if (cancel_fn && cancel_fn(cancel_ctx)) return -1;
            int64_t rem = deadline - kag_monotonic_ms();
            if (rem <= 0) return -1;
            int slice = (rem > 50) ? 50 : (int)rem;
            struct pollfd pf;
            pf.fd = vt->out_fd;
            pf.events = POLLIN;
            pf.revents = 0;
            int pr = poll(&pf, 1, slice);
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (pr == 0) continue;
            ssize_t r = read(vt->out_fd, dst + got, KAG_VOICE_FRAME_BYTES - got);
            if (r < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (r == 0) break;
            got += (size_t)r;
        }
        if (got == 0) return 0;
        if (got < KAG_VOICE_FRAME_BYTES) memset(dst + got, 0, KAG_VOICE_FRAME_BYTES - got);
        return KAG_VOICE_FRAME_SAMPLES;
    }
    if (vt->mem_pcm && vt->mem_off < vt->mem_len) {
        if (cancel_fn && cancel_fn(cancel_ctx)) return -1;
        size_t rem = vt->mem_len - vt->mem_off;
        size_t take = rem < KAG_VOICE_FRAME_BYTES ? rem : KAG_VOICE_FRAME_BYTES;
        memcpy(out, vt->mem_pcm + vt->mem_off, take);
        if (take < KAG_VOICE_FRAME_BYTES) {
            memset(((uint8_t *)out) + take, 0, KAG_VOICE_FRAME_BYTES - take);
        }
        vt->mem_off += take;
        return KAG_VOICE_FRAME_SAMPLES;
    }
    return 0;
}

static bool voice_sig_cancel(void *ctx) {
    (void)ctx;
    return g_sig_stop != 0;
}

static ssize_t voice_tts_read_frame(voice_tts_t *vt, int16_t out[KAG_VOICE_FRAME_SAMPLES]) {
    return voice_tts_read_frame_ex(vt, out, 15000, voice_sig_cancel, NULL);
}

static void voice_tts_close(voice_tts_t *vt) {
    if (!vt) return;
    if (vt->use_kag_tts) {
        kag_tts_stream_close(&vt->kag_ts);
        vt->use_kag_tts = false;
    }
    if (vt->use_custom_pipe) {
        if (vt->out_fd >= 0) { close(vt->out_fd); vt->out_fd = -1; }
        if (vt->p2 > 0) { reap_child_clean(vt->p2); vt->p2 = -1; }
        if (vt->p1 > 0) { reap_child_clean(vt->p1); vt->p1 = -1; }
        vt->use_custom_pipe = false;
    }
    free(vt->mem_pcm);
    vt->mem_pcm = NULL;
    vt->mem_len = 0;
    vt->mem_off = 0;
}

/* ============================================================================
 * STT & LLM Clients (libcurl HTTP multipart/JSON + local fork/execvp)
 * ============================================================================ */

static const char *stt_resolve_backend(const voice_opts_t *opts) {
    if (strcmp(opts->stt_backend, "whisper-cli") == 0 ||
        strcmp(opts->stt_backend, "http") == 0 ||
        strcmp(opts->stt_backend, "cmd") == 0) {
        return opts->stt_backend;
    }
    if (opts->asr_cmd[0]) return "cmd";
    if (opts->stt_url[0]) return "http";
    if (find_in_path("whisper-cli", NULL, 0) || find_in_path("whisper", NULL, 0)) {
        return "whisper-cli";
    }
    if (opts->stt_api_key[0]) return "http";
    return "none";
}

static const char *stt_effective_url(const voice_opts_t *opts) {
    return opts->stt_url[0] ? opts->stt_url : "https://api.openai.com/v1/audio/transcriptions";
}

static bool llm_is_configured(const voice_opts_t *opts) {
    return opts->llm_url[0] != '\0' || opts->llm_api_key[0] != '\0';
}

static const char *llm_effective_url(const voice_opts_t *opts) {
    return opts->llm_url[0] ? opts->llm_url : "https://api.openai.com/v1/chat/completions";
}

static int stt_transcribe(const voice_opts_t *opts, const uint8_t *wav_bytes, size_t wav_len,
                          const char *existing_wav_path, char **out_text,
                          char *err, size_t err_cap) {
    *out_text = NULL;
    if (err && err_cap > 0) err[0] = '\0';
    const char *backend = stt_resolve_backend(opts);

    if (strcmp(backend, "http") == 0) {
        kag_form_field_t fields[2];
        size_t nf = 0;
        fields[nf].name = "model";
        fields[nf].value = opts->stt_model[0] ? opts->stt_model : "whisper-1";
        nf++;
        if (opts->stt_lang[0]) {
            fields[nf].name = "language";
            fields[nf].value = opts->stt_lang;
            nf++;
        }
        kag_form_file_t f = {
            "file", "utterance.wav", "audio/wav", wav_bytes, wav_len
        };
        kag_http_resp_t resp;
        if (kag_curl_post_multipart(stt_effective_url(opts),
                                    opts->stt_api_key[0] ? opts->stt_api_key : NULL,
                                    fields, nf, &f, 1, 30000, &resp) != 0) {
            snprintf(err, err_cap, "STT HTTP failed: %.200s", resp.err);
            kag_http_resp_free(&resp);
            return -1;
        }
        if (resp.status < 200 || resp.status >= 300) {
            snprintf(err, err_cap, "STT HTTP %d: %.*s", resp.status,
                     (int)(resp.body_len < 160 ? resp.body_len : 160),
                     resp.body ? (const char *)resp.body : "");
            kag_http_resp_free(&resp);
            return -1;
        }
        kag_json_t *obj = kag_json_parse((const char *)resp.body, resp.body_len, NULL);
        if (obj && kag_json_is_object(obj)) {
            const char *t = kag_json_get_str(obj, "text", NULL);
            if (!t) t = kag_json_get_str(obj, "transcript", "");
            char *res = dup_str(t);
            kag_json_free(obj);
            kag_http_resp_free(&resp);
            if (res) trim_inplace(res);
            *out_text = res;
            return res ? 0 : -1;
        }
        kag_json_free(obj);
        char *raw = dup_str(resp.body ? (const char *)resp.body : "");
        kag_http_resp_free(&resp);
        if (raw) trim_inplace(raw);
        *out_text = raw;
        return raw ? 0 : -1;
    }

    if (strcmp(backend, "cmd") == 0 || strcmp(backend, "whisper-cli") == 0) {
        char tmp_wav[512] = {0};
        const char *wav_path = existing_wav_path;
        if (!wav_path || !wav_path[0]) {
            char pdir[256], rhex[17];
            if (kag_private_dir(NULL, "kagamian-voice", pdir, sizeof(pdir)) != 0 ||
                kag_random_hex(rhex, 8) != 0) {
                snprintf(err, err_cap, "failed creating private temp dir");
                return -1;
            }
            snprintf(tmp_wav, sizeof(tmp_wav), "%s/stt-%s.wav", pdir, rhex);
            if (kag_write_file_private(tmp_wav, wav_bytes, wav_len, false, err, err_cap) != 0) {
                return -1;
            }
            wav_path = tmp_wav;
        }

        uint8_t *so = NULL;
        size_t so_len = 0;
        char *se = NULL;
        int code = -1;
        int rc = -1;

        if (strcmp(backend, "cmd") == 0) {
            if (!opts->asr_cmd[0]) {
                if (tmp_wav[0]) unlink(tmp_wav);
                snprintf(err, err_cap, "--stt cmd requires --asr-cmd");
                return -1;
            }
            bool did_sub = false;
            char **argv = substitute_argv_tpl(opts->asr_cmd, wav_path, "", "",
                                              &did_sub, NULL, err, err_cap);
            if (!argv) {
                if (tmp_wav[0]) unlink(tmp_wav);
                return -1;
            }
            if (!did_sub) {
                int argc = 0;
                while (argv[argc]) argc++;
                argv[argc] = dup_str(wav_path);
                argv[argc + 1] = NULL;
            }
            rc = run_exec_io(argv, NULL, 0, 60000, &so, &so_len, &se, &code, err, err_cap);
            free_argv(argv);
        } else {
            char wbin[512];
            if (find_in_path("whisper-cli", wbin, sizeof(wbin))) {
                char *argv[12];
                int argc = 0;
                argv[argc++] = wbin;
                argv[argc++] = (char *)"-f";
                argv[argc++] = (char *)wav_path;
                argv[argc++] = (char *)"-nt";
                const char *mp = first_nonempty(opts->stt_model, getenv("WHISPER_MODEL"), "");
                if (mp[0] && strcmp(mp, "whisper-1") != 0) {
                    argv[argc++] = (char *)"-m";
                    argv[argc++] = (char *)mp;
                }
                if (opts->stt_lang[0]) {
                    argv[argc++] = (char *)"-l";
                    argv[argc++] = (char *)opts->stt_lang;
                }
                argv[argc] = NULL;
                rc = run_exec_io(argv, NULL, 0, 60000, &so, &so_len, &se, &code, err, err_cap);
            } else if (find_in_path("whisper", wbin, sizeof(wbin))) {
                char pdir[256], rhex[17], odir[512];
                if (kag_private_dir(NULL, "kagamian-voice", pdir, sizeof(pdir)) != 0 ||
                    kag_random_hex(rhex, 8) != 0) {
                    if (tmp_wav[0]) unlink(tmp_wav);
                    return -1;
                }
                snprintf(odir, sizeof(odir), "%s/wh-%s", pdir, rhex);
                (void)mkdir(odir, 0700);
                char *argv[12];
                int argc = 0;
                argv[argc++] = wbin;
                argv[argc++] = (char *)wav_path;
                argv[argc++] = (char *)"--output_format";
                argv[argc++] = (char *)"txt";
                argv[argc++] = (char *)"--output_dir";
                argv[argc++] = odir;
                if (opts->stt_model[0] && strcmp(opts->stt_model, "whisper-1") != 0) {
                    argv[argc++] = (char *)"--model";
                    argv[argc++] = (char *)opts->stt_model;
                }
                if (opts->stt_lang[0]) {
                    argv[argc++] = (char *)"--language";
                    argv[argc++] = (char *)opts->stt_lang;
                }
                argv[argc] = NULL;
                rc = run_exec_io(argv, NULL, 0, 60000, &so, &so_len, &se, &code, err, err_cap);
                /* Check generated .txt file if present */
                const char *base = strrchr(wav_path, '/');
                base = base ? base + 1 : wav_path;
                char stem[256];
                snprintf(stem, sizeof(stem), "%.255s", base);
                char *dot = strrchr(stem, '.');
                if (dot) *dot = '\0';
                char txtp[800];
                snprintf(txtp, sizeof(txtp), "%s/%s.txt", odir, stem);
                uint8_t *tbytes = NULL;
                size_t tlen = 0;
                if (rc == 0 && code == 0 &&
                    kag_read_file(txtp, &tbytes, &tlen, 1024 * 1024, NULL, 0) == 0) {
                    free(so);
                    so = tbytes;
                    so_len = tlen;
                }
                (void)unlink(txtp);
                (void)rmdir(odir);
            } else {
                snprintf(err, err_cap, "neither whisper-cli nor whisper found in PATH");
            }
        }

        if (tmp_wav[0]) unlink(tmp_wav);
        if (rc != 0 || code != 0) {
            if (se && se[0]) snprintf(err, err_cap, "STT failed (%d): %s", code, se);
            else if (!err[0]) snprintf(err, err_cap, "STT failed (exit %d)", code);
            free(so);
            free(se);
            return -1;
        }
        free(se);
        char *res = (char *)so;
        if (res) trim_inplace(res);
        *out_text = res;
        return 0;
    }

    snprintf(err, err_cap, "no STT backend configured");
    return -1;
}

typedef struct {
    kag_json_t *history;
    int         max_history;
} llm_state_t;

static void llm_state_init(llm_state_t *st) {
    st->history = kag_json_array();
    st->max_history = 10;
}

static void llm_state_free(llm_state_t *st) {
    kag_json_free(st->history);
    st->history = NULL;
}

static int llm_reply(const voice_opts_t *opts, llm_state_t *st,
                     const char *user_text, char **out_reply,
                     char *err, size_t err_cap) {
    *out_reply = NULL;
    if (err && err_cap > 0) err[0] = '\0';
    if (!user_text || !user_text[0]) {
        *out_reply = dup_str("");
        return 0;
    }

    kag_json_t *msgs = kag_json_array();
    if (opts->system_prompt[0]) {
        kag_json_t *sm = kag_json_object();
        kag_json_obj_set_str(sm, "role", "system");
        kag_json_obj_set_str(sm, "content", opts->system_prompt);
        kag_json_arr_push(msgs, sm);
    }
    if (st && st->history) {
        size_t hn = kag_json_len(st->history);
        size_t max_m = (size_t)(st->max_history * 2);
        size_t start = (hn > max_m) ? (hn - max_m) : 0;
        for (size_t i = start; i < hn; i++) {
            kag_json_arr_push(msgs, kag_json_clone(kag_json_arr_get(st->history, i)));
        }
    }
    kag_json_t *um = kag_json_object();
    kag_json_obj_set_str(um, "role", "user");
    kag_json_obj_set_str(um, "content", user_text);
    kag_json_arr_push(msgs, um);

    kag_json_t *req = kag_json_object();
    kag_json_obj_set_str(req, "model", opts->llm_model[0] ? opts->llm_model : "gpt-4o-mini");
    kag_json_obj_set(req, "messages", msgs);
    kag_json_obj_set_num(req, "temperature", 0.7);
    kag_json_obj_set_int(req, "max_tokens", 160);
    kag_json_obj_set_bool(req, "stream", false);

    char *body = kag_json_stringify(req);
    kag_json_free(req);
    if (!body) {
        snprintf(err, err_cap, "out of memory");
        return -1;
    }

    kag_http_resp_t resp;
    if (kag_curl_post_json(llm_effective_url(opts),
                           opts->llm_api_key[0] ? opts->llm_api_key : NULL,
                           body, strlen(body), 30000, &resp) != 0) {
        free(body);
        snprintf(err, err_cap, "LLM HTTP failed: %.200s", resp.err);
        kag_http_resp_free(&resp);
        return -1;
    }
    free(body);

    if (resp.status < 200 || resp.status >= 300) {
        snprintf(err, err_cap, "LLM HTTP %d: %.*s", resp.status,
                 (int)(resp.body_len < 160 ? resp.body_len : 160),
                 resp.body ? (const char *)resp.body : "");
        kag_http_resp_free(&resp);
        return -1;
    }

    kag_json_t *parsed = kag_json_parse((const char *)resp.body, resp.body_len, NULL);
    if (!parsed || !kag_json_is_object(parsed)) {
        kag_json_free(parsed);
        snprintf(err, err_cap, "invalid LLM JSON response");
        kag_http_resp_free(&resp);
        return -1;
    }
    kag_http_resp_free(&resp);

    const char *ans = NULL;
    kag_json_t *choices = kag_json_get(parsed, "choices");
    if (kag_json_is_array(choices) && kag_json_len(choices) > 0) {
        kag_json_t *c0 = kag_json_arr_get(choices, 0);
        kag_json_t *msg = kag_json_get(c0, "message");
        if (kag_json_is_object(msg)) {
            ans = kag_json_get_str(msg, "content", NULL);
        }
        if (!ans) ans = kag_json_get_str(c0, "text", NULL);
    }
    if (!ans) {
        kag_json_t *msg = kag_json_get(parsed, "message");
        if (kag_json_is_object(msg)) ans = kag_json_get_str(msg, "content", NULL);
    }
    if (!ans) ans = kag_json_get_str(parsed, "response", NULL);

    if (!ans) {
        kag_json_free(parsed);
        snprintf(err, err_cap, "unexpected LLM response format");
        return -1;
    }

    char *reply = dup_str(ans);
    kag_json_free(parsed);
    if (!reply) return -1;
    trim_inplace(reply);

    if (st && st->history && st->max_history > 0) {
        kag_json_t *hu = kag_json_object();
        kag_json_obj_set_str(hu, "role", "user");
        kag_json_obj_set_str(hu, "content", user_text);
        kag_json_arr_push(st->history, hu);
        kag_json_t *ha = kag_json_object();
        kag_json_obj_set_str(ha, "role", "assistant");
        kag_json_obj_set_str(ha, "content", reply);
        kag_json_arr_push(st->history, ha);
    }

    *out_reply = reply;
    return 0;
}

/* ============================================================================
 * Safe Board Helpers
 * ============================================================================ */

static void safe_say(kag_client_t *c, const char *text, int ms,
                     const char *style, const char *face, bool talk) {
    char err[128];
    char trunc[181];
    kag_utf8_truncate(text ? text : "", 180, trunc, sizeof(trunc));
    kag_json_t *r = kag_client_say(c, trunc, ms, style, face, talk,
                                   KAG_TRANSPORT_HTTP, err, sizeof(err));
    kag_json_free(r);
}

static void safe_activity(kag_client_t *c, const char *state, int ttl_ms) {
    char err[128];
    kag_json_t *r = kag_client_activity(c, state, "voice", 85, ttl_ms, "", err, sizeof(err));
    kag_json_free(r);
}

/* ============================================================================
 * Conversational Turn Processing (WAV -> STT -> WakeGate -> LLM/Handler/Echo)
 * ============================================================================ */

typedef struct {
    bool     ok;
    bool     ignored;
    char     reason[64];
    char    *transcript;
    char    *reply_text;
    uint8_t *reply_pcm;
    size_t   reply_pcm_len;
    uint8_t *reply_wav;
    size_t   reply_wav_len;
} chat_turn_result_t;

static void chat_turn_result_free(chat_turn_result_t *r) {
    if (!r) return;
    free(r->transcript);
    free(r->reply_text);
    free(r->reply_pcm);
    free(r->reply_wav);
    memset(r, 0, sizeof(*r));
}

static int process_chat_turn(const voice_opts_t *opts, llm_state_t *llm,
                             kag_wake_gate_t *wake_gate,
                             const uint8_t *pcm16, size_t pcm16_len,
                             chat_turn_result_t *out, char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    if (err && err_cap > 0) err[0] = '\0';

    uint8_t *wav_bytes = NULL;
    size_t wav_len = 0;
    if (kag_wav_build_pcm16((const int16_t *)pcm16, pcm16_len / 2u,
                            KAG_VOICE_SAMPLE_RATE, 1, &wav_bytes, &wav_len) != 0) {
        snprintf(err, err_cap, "failed building WAV from utterance PCM");
        return -1;
    }

    const char *stt_be = stt_resolve_backend(opts);

    /* Path 1: --handler */
    if (opts->handler[0]) {
        char pdir[256], rhex[17], in_wav[512], out_wav[512];
        if (kag_private_dir(NULL, "kagamian-voice", pdir, sizeof(pdir)) != 0 ||
            kag_random_hex(rhex, 8) != 0) {
            free(wav_bytes);
            snprintf(err, err_cap, "failed creating private temp dir");
            return -1;
        }
        snprintf(in_wav, sizeof(in_wav), "%s/chat-in-%s.wav", pdir, rhex);
        snprintf(out_wav, sizeof(out_wav), "%s/chat-out-%s.wav", pdir, rhex);
        if (kag_write_file_private(in_wav, wav_bytes, wav_len, false, err, err_cap) != 0) {
            free(wav_bytes);
            return -1;
        }
        char *transcript = NULL;
        if (strcmp(stt_be, "none") != 0) {
            char stt_err[128];
            if (stt_transcribe(opts, wav_bytes, wav_len, in_wav, &transcript,
                               stt_err, sizeof(stt_err)) != 0) {
                free(transcript);
                transcript = NULL;
            }
        }
        free(wav_bytes);

        const char *prompt_text = transcript ? transcript : "";
        char wake_rem[512] = {0};
        if (wake_gate && wake_gate->token_count > 0 && transcript && transcript[0]) {
            kag_wake_result_t wr = kag_wake_gate_check(wake_gate, transcript, -1.0);
            if (!wr.matched) {
                unlink(in_wav);
                out->ok = true;
                out->ignored = true;
                snprintf(out->reason, sizeof(out->reason), "wake_word_miss");
                out->transcript = transcript;
                return 0;
            }
            snprintf(wake_rem, sizeof(wake_rem), "%s", wr.text);
            prompt_text = wake_rem;
        }

        char **argv = substitute_argv_tpl(opts->handler, in_wav, out_wav, prompt_text,
                                          NULL, NULL, err, err_cap);
        if (!argv) {
            unlink(in_wav);
            free(transcript);
            return -1;
        }
        uint8_t *so = NULL;
        size_t so_len = 0;
        char *se = NULL;
        int code = -1;
        int rc = run_exec_io(argv, NULL, 0, 60000, &so, &so_len, &se, &code, err, err_cap);
        free_argv(argv);
        unlink(in_wav);
        if (rc != 0 || code != 0) {
            if (se && se[0]) snprintf(err, err_cap, "handler failed (%d): %s", code, se);
            else if (!err[0]) snprintf(err, err_cap, "handler failed (exit %d)", code);
            free(so); free(se); free(transcript);
            unlink(out_wav);
            return -1;
        }
        free(se);
        char *reply_text = (char *)so;
        if (reply_text) trim_inplace(reply_text);

        uint8_t *rw = NULL;
        size_t rw_len = 0;
        struct stat st;
        if (stat(out_wav, &st) == 0 && st.st_size > 44) {
            (void)kag_read_file(out_wav, &rw, &rw_len, 4u * 1024u * 1024u, NULL, 0);
        }
        unlink(out_wav);

        out->ok = true;
        out->ignored = false;
        snprintf(out->reason, sizeof(out->reason), "handler");
        out->transcript = transcript;
        out->reply_text = reply_text;
        out->reply_wav = rw;
        out->reply_wav_len = rw_len;
        return 0;
    }

    /* Path 2: --echo-test with no STT */
    if (opts->echo_test && strcmp(stt_be, "none") == 0) {
        free(wav_bytes);
        uint8_t *pcm_copy = (uint8_t *)malloc(pcm16_len > 0 ? pcm16_len : 1);
        if (!pcm_copy) {
            snprintf(err, err_cap, "out of memory");
            return -1;
        }
        memcpy(pcm_copy, pcm16, pcm16_len);
        out->ok = true;
        out->ignored = false;
        snprintf(out->reason, sizeof(out->reason), "echo_pcm");
        out->reply_text = dup_str("Echo test!");
        out->reply_pcm = pcm_copy;
        out->reply_pcm_len = pcm16_len;
        return 0;
    }

    /* Path 3: STT -> wake-word -> echo/LLM/transcript */
    if (strcmp(stt_be, "none") == 0) {
        free(wav_bytes);
        snprintf(err, err_cap, "no STT backend configured");
        return -1;
    }

    char *transcript = NULL;
    int s_rc = stt_transcribe(opts, wav_bytes, wav_len, NULL, &transcript, err, err_cap);
    free(wav_bytes);
    if (s_rc != 0) return -1;
    if (!transcript || !transcript[0]) {
        free(transcript);
        out->ok = true;
        out->ignored = true;
        snprintf(out->reason, sizeof(out->reason), "empty_transcript");
        return 0;
    }

    const char *prompt_text = transcript;
    char wake_rem[512] = {0};
    if (wake_gate && wake_gate->token_count > 0) {
        kag_wake_result_t wr = kag_wake_gate_check(wake_gate, transcript, -1.0);
        if (!wr.matched) {
            out->ok = true;
            out->ignored = true;
            snprintf(out->reason, sizeof(out->reason), "wake_word_miss");
            out->transcript = transcript;
            return 0;
        }
        if (wr.activated_only) {
            out->ok = true;
            out->ignored = false;
            snprintf(out->reason, sizeof(out->reason), "wake_ack");
            out->transcript = transcript;
            out->reply_text = dup_str("Yes?");
            return 0;
        }
        snprintf(wake_rem, sizeof(wake_rem), "%s", wr.text);
        prompt_text = wake_rem;
    }

    out->ok = true;
    out->ignored = false;
    out->transcript = transcript;

    if (opts->echo_test) {
        size_t n = strlen(prompt_text) + 16;
        out->reply_text = (char *)malloc(n);
        if (out->reply_text) snprintf(out->reply_text, n, "You said: %s", prompt_text);
        snprintf(out->reason, sizeof(out->reason), "echo_text");
    } else if (llm_is_configured(opts)) {
        if (llm_reply(opts, llm, prompt_text, &out->reply_text, err, err_cap) != 0) {
            chat_turn_result_free(out);
            return -1;
        }
        snprintf(out->reason, sizeof(out->reason), "llm");
    } else {
        size_t n = strlen(prompt_text) + 16;
        out->reply_text = (char *)malloc(n);
        if (out->reply_text) snprintf(out->reply_text, n, "I heard: %s", prompt_text);
        snprintf(out->reason, sizeof(out->reason), "transcript_only");
    }
    return 0;
}

/* ============================================================================
 * Mode 0: --dry-run (Config Validation + Offline DSP & VCVA Pipeline Self-Test)
 * ============================================================================ */

static kag_json_t *run_dsp_selftest(const voice_opts_t *opts, bool *all_ok) {
    bool vcva_ok = false;
    bool aec_ok = false;
    bool vad_ok = false;
    bool seg_ok = false;
    bool wake_ok = false;
    double erle_db = 0.0;
    size_t utt_bytes = 0;
    char err[128];

    /* 1. VCVA round-trip + M-6 truncated rejection */
    {
        uint8_t raw[KAG_VOICE_FRAME_BYTES * 2];
        for (size_t i = 0; i < sizeof(raw); i++) raw[i] = (uint8_t)((i * 7 + 1) & 0xFF);
        uint8_t *pkt = NULL;
        size_t plen = 0;
        kag_vcva_packet_t vp;
        uint8_t flags = KAG_VCVA_FLAG_UPLINK | KAG_VCVA_FLAG_HAS_REF | KAG_VCVA_FLAG_PLAY_ACTIVE;
        if (kag_vcva_pack(raw, sizeof(raw), 5, 42, 12345, flags, &pkt, &plen) == 0 &&
            kag_vcva_unpack(pkt, plen, &vp, err, sizeof(err)) == 0 &&
            vp.gen == 5 && vp.seq == 42 && vp.ts_ms == 12345 &&
            vp.has_ref && vp.play_active && vp.mic_len == 640 && vp.ref_len == 640 &&
            memcmp(vp.mic, raw, 640) == 0 && memcmp(vp.ref, raw + 640, 640) == 0 &&
            kag_vcva_unpack(pkt, KAG_VCVA_HDR_SIZE + 640, &vp, err, sizeof(err)) != 0) {
            vcva_ok = true;
        }
        free(pkt);
    }

    /* 2. 128-tap NLMS AEC convergence test (ERLE > 40 dB) */
    {
        kag_nlms_aec_t aec;
        kag_nlms_aec_init(&aec, 128, 0.35, 1e6);
        const int n_frames = 120;
        const int total_s = n_frames * KAG_VOICE_FRAME_SAMPLES;
        int16_t *ref_s = (int16_t *)calloc((size_t)total_s, sizeof(int16_t));
        int16_t *mic_s = (int16_t *)calloc((size_t)total_s, sizeof(int16_t));
        int16_t *out_s = (int16_t *)calloc((size_t)total_s, sizeof(int16_t));
        if (ref_s && mic_s && out_s) {
            uint32_t rng = 0x13579BDFu;
            for (int i = 0; i < total_s; i++) {
                rng = rng * 1664525u + 1013904223u;
                ref_s[i] = (int16_t)(((int32_t)(rng >> 16) - 32768) / 3);
            }
            for (int i = 0; i < total_s; i++) {
                double e = 0.0;
                if (i >= 8)  e += 0.55 * (double)ref_s[i - 8];
                if (i >= 22) e -= 0.25 * (double)ref_s[i - 22];
                if (i >= 51) e += 0.12 * (double)ref_s[i - 51];
                mic_s[i] = (int16_t)llround(e);
            }
            for (int f = 0; f < n_frames; f++) {
                size_t off = (size_t)f * KAG_VOICE_FRAME_SAMPLES;
                kag_nlms_aec_process(&aec, mic_s + off, ref_s + off,
                                     KAG_VOICE_FRAME_SAMPLES, true, out_s + off);
            }
            double mp = 0.0, rp = 0.0;
            for (int i = (n_frames - 25) * KAG_VOICE_FRAME_SAMPLES; i < total_s; i++) {
                mp += (double)mic_s[i] * (double)mic_s[i];
                rp += (double)out_s[i] * (double)out_s[i];
            }
            erle_db = 10.0 * log10((mp + 1e-9) / (rp + 1e-9));
            aec_ok = (erle_db > 40.0);
        }
        free(ref_s);
        free(mic_s);
        free(out_s);
    }

    /* 3. VAD + UtteranceSegmenter (200 ms pre-roll) */
    {
        kag_segmenter_t seg;
        if (kag_segmenter_init(&seg, KAG_VOICE_SAMPLE_RATE, KAG_VOICE_FRAME_SAMPLES,
                               200, 240, 15000) == 0) {
            int16_t quiet[KAG_VOICE_FRAME_SAMPLES];
            int16_t speech[KAG_VOICE_FRAME_SAMPLES];
            memset(quiet, 0, sizeof(quiet));
            for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
                speech[i] = (int16_t)(9000.0 * sin(2.0 * 3.1415926535 * 950.0 * (double)i / 16000.0));
            }
            bool saw_start = false, saw_end = false;
            for (int f = 0; f < 12; f++) {
                kag_seg_result_t sr;
                kag_segmenter_process(&seg, quiet, KAG_VOICE_FRAME_SAMPLES, false, &sr);
                free(sr.utterance);
            }
            for (int f = 0; f < 18; f++) {
                kag_seg_result_t sr;
                kag_segmenter_process(&seg, speech, KAG_VOICE_FRAME_SAMPLES, false, &sr);
                if (sr.vad.started) saw_start = true;
                free(sr.utterance);
            }
            for (int f = 0; f < 22; f++) {
                kag_seg_result_t sr;
                kag_segmenter_process(&seg, quiet, KAG_VOICE_FRAME_SAMPLES, false, &sr);
                if (sr.vad.ended) saw_end = true;
                if (sr.utterance) {
                    utt_bytes = sr.utterance_len;
                    free(sr.utterance);
                }
            }
            vad_ok = (saw_start && saw_end);
            seg_ok = (utt_bytes >= 20u * KAG_VOICE_FRAME_BYTES);
            kag_segmenter_free(&seg);
        }
    }

    /* 4. WakeWordGate */
    {
        kag_wake_gate_t wg;
        const char *ww = opts->wake_word[0] ? opts->wake_word : "hey kosmo";
        kag_wake_gate_init(&wg, ww, opts->followup_seconds);
        char phrase[256];
        snprintf(phrase, sizeof(phrase), "%s, what time is it?", ww);
        kag_wake_result_t r1 = kag_wake_gate_check(&wg, "unrelated chatter", 10.0);
        kag_wake_result_t r2 = kag_wake_gate_check(&wg, phrase, 11.0);
        kag_wake_result_t r3 = kag_wake_gate_check(&wg, "follow up question", 15.0);
        kag_wake_result_t r4 = kag_wake_gate_check(&wg, "expired", 15.0 + opts->followup_seconds + 2.0);
        wake_ok = (!r1.matched && r2.matched && r2.wake_hit &&
                   r3.matched && r3.in_followup && !r4.matched);
    }

    *all_ok = (vcva_ok && aec_ok && vad_ok && seg_ok && wake_ok);

    kag_json_t *j = kag_json_object();
    kag_json_obj_set_bool(j, "ok", *all_ok);
    kag_json_obj_set_bool(j, "vcva_ok", vcva_ok);
    kag_json_obj_set_bool(j, "aec_ok", aec_ok);
    kag_json_obj_set_num(j, "aec_erle_db", floor(erle_db * 10.0 + 0.5) / 10.0);
    kag_json_obj_set_bool(j, "vad_ok", vad_ok);
    kag_json_obj_set_bool(j, "segmenter_ok", seg_ok);
    kag_json_obj_set_int(j, "utterance_bytes", (int64_t)utt_bytes);
    kag_json_obj_set_bool(j, "wake_gate_ok", wake_ok);
    return j;
}

static int run_dry_run(const voice_opts_t *opts) {
    int mic_ms = opts->mic_ms;
    if (mic_ms < 500) mic_ms = 500;
    if (mic_ms > 10000) mic_ms = 10000;

    char handler_bin[512] = {0}, handler_err[256] = {0};
    bool handler_ok = (validate_cmd_template(opts->handler, handler_bin, sizeof(handler_bin),
                                             handler_err, sizeof(handler_err)) == 0);
    char asr_err[256] = {0};
    bool asr_ok = (validate_cmd_template(opts->asr_cmd, NULL, 0, asr_err, sizeof(asr_err)) == 0);
    char tts_err[256] = {0};
    bool tts_cmd_ok = (validate_cmd_template(opts->tts_cmd, NULL, 0, tts_err, sizeof(tts_err)) == 0);

    char resolved_ip[64] = {0};
    (void)kag_resolve_host(opts->host, resolved_ip, sizeof(resolved_ip));

    const char *mode = "listen-only";
    if (opts->duplex && opts->tts_test[0]) mode = "duplex-tts-test";
    else if (opts->duplex && opts->chat) mode = "duplex-chat";
    else if (opts->duplex) mode = "duplex";
    else if (opts->echo_test) mode = "echo-test";
    else if (opts->handler[0]) mode = "handler";

    bool dsp_ok = false;
    kag_json_t *dsp_rep = run_dsp_selftest(opts, &dsp_ok);

    kag_json_t *tts_preview = NULL;
    bool tts_test_ok = true;
    if (opts->tts_test[0]) {
        voice_tts_t vt;
        char terr[256] = {0};
        int frames = 0;
        bool tts_read_err = false;
        if (voice_tts_open(&vt, opts, opts->tts_test, terr, sizeof(terr)) == 0) {
            int16_t fbuf[KAG_VOICE_FRAME_SAMPLES];
            for (;;) {
                ssize_t got = voice_tts_read_frame(&vt, fbuf);
                if (got > 0) {
                    frames++;
                    continue;
                }
                if (got < 0) tts_read_err = true;
                break;
            }
            voice_tts_close(&vt);
        } else {
            tts_read_err = true;
        }
        tts_preview = kag_json_object();
        kag_json_obj_set_str(tts_preview, "text", opts->tts_test);
        kag_json_obj_set_int(tts_preview, "frames", frames);
        kag_json_obj_set_int(tts_preview, "duration_ms", frames * 20);
        kag_json_obj_set_int(tts_preview, "bytes_per_frame", frames > 0 ? KAG_VOICE_FRAME_BYTES : 0);
        kag_json_obj_set_bool(tts_preview, "tts_error", tts_read_err);
        if (tts_read_err || g_sig_stop || frames == 0) tts_test_ok = false;
    }

    bool ok = handler_ok && asr_ok && tts_cmd_ok && dsp_ok && tts_test_ok;

    kag_json_t *rep = kag_json_object();
    kag_json_obj_set_bool(rep, "ok", ok);
    kag_json_obj_set_bool(rep, "dry_run", true);
    kag_json_obj_set_str(rep, "mode", mode);
    kag_json_obj_set_str(rep, "host", opts->host);
    kag_json_obj_set_str(rep, "resolved_host", resolved_ip);
    kag_json_obj_set_int(rep, "http_port", opts->http_port);
    kag_json_obj_set_int(rep, "voice_port", opts->voice_port);

    char urlbuf[384];
    snprintf(urlbuf, sizeof(urlbuf), "ws://%s:%u/ws", opts->host, (unsigned int)opts->http_port);
    kag_json_obj_set_str(rep, "ws_url", urlbuf);
    snprintf(urlbuf, sizeof(urlbuf), "ws://%s:%u/ws/voice", opts->host, (unsigned int)opts->voice_port);
    kag_json_obj_set_str(rep, "voice_ws_url", urlbuf);
    snprintf(urlbuf, sizeof(urlbuf), "http://%s:%u/api/mic/start?max_ms=%d",
             opts->host, (unsigned int)opts->http_port, mic_ms);
    kag_json_obj_set_str(rep, "mic_start_url", urlbuf);
    snprintf(urlbuf, sizeof(urlbuf), "http://%s:%u/api/mic/stop", opts->host, (unsigned int)opts->http_port);
    kag_json_obj_set_str(rep, "mic_stop_url", urlbuf);
    snprintf(urlbuf, sizeof(urlbuf), "http://%s:%u/api/speak?async=1", opts->host, (unsigned int)opts->http_port);
    kag_json_obj_set_str(rep, "speak_url", urlbuf);

    kag_json_obj_set_num(rep, "soak_seconds", opts->soak_seconds);
    kag_json_obj_set_int(rep, "mic_ms", mic_ms);
    kag_json_obj_set_bool(rep, "once", opts->once);
    kag_json_obj_set_bool(rep, "no_aec", opts->no_aec);
    kag_json_obj_set_bool(rep, "token_configured", opts->token[0] != '\0');
    if (opts->handler[0]) {
        kag_json_obj_set_bool(rep, "handler_ok", handler_ok);
        if (handler_bin[0]) kag_json_obj_set_str(rep, "handler_bin", handler_bin);
        else kag_json_obj_set_null(rep, "handler_bin");
        if (handler_err[0]) kag_json_obj_set_str(rep, "handler_error", handler_err);
        else kag_json_obj_set_null(rep, "handler_error");
    } else {
        kag_json_obj_set_null(rep, "handler_ok");
        kag_json_obj_set_null(rep, "handler_bin");
        kag_json_obj_set_null(rep, "handler_error");
    }

    const char *stt_be = stt_resolve_backend(opts);
    kag_json_t *chat = kag_json_object();
    kag_json_obj_set_bool(chat, "enabled", opts->chat);
    kag_json_obj_set_int(chat, "preroll_ms", 200);
    kag_json_obj_set_str(chat, "stt_requested", opts->stt_backend);
    kag_json_obj_set_str(chat, "stt_resolved", stt_be);
    if (strcmp(stt_be, "http") == 0) kag_json_obj_set_str(chat, "stt_url", stt_effective_url(opts));
    else if (opts->stt_url[0]) kag_json_obj_set_str(chat, "stt_url", opts->stt_url);
    else kag_json_obj_set_null(chat, "stt_url");
    kag_json_obj_set_str(chat, "stt_model", opts->stt_model[0] ? opts->stt_model : "whisper-1");
    kag_json_obj_set_bool(chat, "stt_api_key_set", opts->stt_api_key[0] != '\0');
    if (asr_err[0]) kag_json_obj_set_str(chat, "asr_cmd_error", asr_err);
    else kag_json_obj_set_null(chat, "asr_cmd_error");
    kag_json_obj_set_bool(chat, "llm_configured", llm_is_configured(opts));
    if (llm_is_configured(opts)) kag_json_obj_set_str(chat, "llm_url", llm_effective_url(opts));
    else kag_json_obj_set_null(chat, "llm_url");
    kag_json_obj_set_str(chat, "llm_model", opts->llm_model);
    kag_json_obj_set_bool(chat, "llm_api_key_set", opts->llm_api_key[0] != '\0');
    if (opts->wake_word[0]) kag_json_obj_set_str(chat, "wake_word", opts->wake_word);
    else kag_json_obj_set_null(chat, "wake_word");
    kag_json_obj_set_num(chat, "followup_seconds", opts->followup_seconds);
    kag_json_obj_set_bool(chat, "tap_toggle", opts->tap_toggle);
    kag_json_obj_set_bool(chat, "echo_test", opts->echo_test);
    kag_json_obj_set(rep, "chat", chat);

    if (tts_preview) kag_json_obj_set(rep, "tts_test", tts_preview);
    else kag_json_obj_set_null(rep, "tts_test");

    kag_json_obj_set(rep, "dsp_selftest", dsp_rep);

    kag_json_t *bins = kag_json_object();
    char bp[512];
    kag_json_t *bstt = kag_json_object();
    if (find_in_path("whisper-cli", bp, sizeof(bp))) kag_json_obj_set_str(bstt, "whisper-cli", bp);
    else kag_json_obj_set_null(bstt, "whisper-cli");
    if (find_in_path("whisper", bp, sizeof(bp))) kag_json_obj_set_str(bstt, "whisper", bp);
    else kag_json_obj_set_null(bstt, "whisper");
    kag_json_obj_set(bins, "stt", bstt);

    kag_json_t *btts = kag_json_object();
    if (find_in_path("espeak-ng", bp, sizeof(bp))) kag_json_obj_set_str(btts, "espeak-ng", bp);
    else kag_json_obj_set_null(btts, "espeak-ng");
    if (find_in_path("espeak", bp, sizeof(bp))) kag_json_obj_set_str(btts, "espeak", bp);
    else kag_json_obj_set_null(btts, "espeak");
    if (find_in_path("piper", bp, sizeof(bp))) kag_json_obj_set_str(btts, "piper", bp);
    else kag_json_obj_set_null(btts, "piper");
    kag_json_obj_set(bins, "tts", btts);

    kag_json_t *bmed = kag_json_object();
    if (find_in_path("ffmpeg", bp, sizeof(bp))) kag_json_obj_set_str(bmed, "ffmpeg", bp);
    else kag_json_obj_set_null(bmed, "ffmpeg");
    kag_json_obj_set(bins, "media", bmed);
    kag_json_obj_set(rep, "optional_binaries", bins);

    char *out_s = kag_json_stringify_pretty(rep, 2);
    kag_json_free(rep);
    if (out_s) {
        printf("%s\n", out_s);
        free(out_s);
    }
    return ok ? 0 : 1;
}

/* ============================================================================
 * Mode 1: Push-to-Talk Loop (:80/ws touch_hold / touch_up)
 * ============================================================================ */

static void handle_ptt_turn(const voice_opts_t *opts, kag_client_t *client,
                            llm_state_t *llm, const uint8_t *wav_bytes, size_t wav_len) {
    char err[256];
    if (opts->echo_test) {
        kag_json_t *r = kag_client_speak_wav(client, wav_bytes, wav_len,
                                             "Echo test!", "happy", "bubble", 3500, true,
                                             err, sizeof(err));
        kag_json_free(r);
        return;
    }

    if (!opts->handler[0]) {
        if (strcmp(stt_resolve_backend(opts), "none") != 0) {
            char *transcript = NULL;
            if (stt_transcribe(opts, wav_bytes, wav_len, NULL, &transcript, err, sizeof(err)) == 0 &&
                transcript && transcript[0]) {
                char *reply = NULL;
                if (llm_is_configured(opts) &&
                    llm_reply(opts, llm, transcript, &reply, err, sizeof(err)) == 0 &&
                    reply && reply[0]) {
                    kag_json_t *sr = kag_client_speak_tts(client, reply, "happy", "bubble",
                                                          5000, false, err, sizeof(err));
                    kag_json_free(sr);
                } else {
                    safe_say(client, transcript, 4000, "bubble", "happy", true);
                }
                free(reply);
                free(transcript);
                return;
            }
            free(transcript);
        }
        safe_say(client, "Heard you! (no --handler)", 3000, "toast", "happy", false);
        return;
    }

    safe_say(client, "Thinking...", 8000, "toast", "thinking", false);

    char pdir[256], rhex[17], in_wav[512], out_wav[512];
    if (kag_private_dir(NULL, "kagamian-voice", pdir, sizeof(pdir)) != 0 ||
        kag_random_hex(rhex, 8) != 0) {
        safe_say(client, "Handler error", 2500, "toast", "sad", false);
        return;
    }
    snprintf(in_wav, sizeof(in_wav), "%s/ptt-in-%s.wav", pdir, rhex);
    snprintf(out_wav, sizeof(out_wav), "%s/ptt-out-%s.wav", pdir, rhex);
    if (kag_write_file_private(in_wav, wav_bytes, wav_len, false, err, sizeof(err)) != 0) {
        safe_say(client, "Handler error", 2500, "toast", "sad", false);
        return;
    }

    char **argv = substitute_argv_tpl(opts->handler, in_wav, out_wav, "", NULL, NULL, err, sizeof(err));
    if (!argv) {
        unlink(in_wav);
        safe_say(client, "Handler error", 2500, "toast", "sad", false);
        return;
    }

    uint8_t *so = NULL;
    size_t so_len = 0;
    char *se = NULL;
    int code = -1;
    int rc = run_exec_io(argv, NULL, 0, 60000, &so, &so_len, &se, &code, err, sizeof(err));
    free_argv(argv);
    unlink(in_wav);

    if (rc != 0 || code != 0) {
        fprintf(stderr, "[face_voice] handler failed (%d): %s\n", code, se ? se : err);
        free(so); free(se);
        unlink(out_wav);
        safe_say(client, "Handler error", 2500, "toast", "sad", false);
        return;
    }
    free(se);

    char *reply = (char *)so;
    if (reply) trim_inplace(reply);
    char reply_trunc[181];
    kag_utf8_truncate(reply ? reply : "", 180, reply_trunc, sizeof(reply_trunc));
    free(reply);

    struct stat st;
    if (stat(out_wav, &st) == 0 && st.st_size > 44) {
        uint8_t *ow = NULL;
        size_t ow_len = 0;
        if (kag_read_file(out_wav, &ow, &ow_len, KAG_SPEAK_MAX_BYTES, NULL, 0) == 0) {
            kag_json_t *sr = kag_client_speak_wav(client, ow, ow_len,
                                                  reply_trunc[0] ? reply_trunc : "Reply",
                                                  "happy", "bubble", 5000, true, err, sizeof(err));
            kag_json_free(sr);
            free(ow);
        }
    } else if (reply_trunc[0]) {
        safe_say(client, reply_trunc, 5000, "bubble", "happy", true);
    } else {
        safe_say(client, "Done!", 2000, "toast", "neutral", false);
    }
    unlink(out_wav);
}

static int run_ptt_loop(const voice_opts_t *opts) {
    char err[256];
    if (opts->handler[0] && validate_cmd_template(opts->handler, NULL, 0, err, sizeof(err)) != 0) {
        fprintf(stderr, "[face_voice] error: %s\n", err);
        return 1;
    }

    kag_client_t client;
    kag_client_init(&client, opts->host, KAG_DEFAULT_TCP_PORT, opts->http_port, opts->token, 20000);
    llm_state_t llm;
    llm_state_init(&llm);

    double backoff = 2.0;
    int exit_rc = 0;

    while (!g_sig_stop) {
        kag_ws_t ws;
        memset(&ws, 0, sizeof(ws));
        ws.fd = -1;
        if (kag_ws_connect(&ws, opts->host, opts->http_port, "/ws",
                           opts->token[0] ? opts->token : NULL, 3000, err, sizeof(err)) != KAG_NET_OK) {
            fprintf(stderr, "[face_voice] WebSocket connect failed: %s\n", err);
            if (opts->once) { exit_rc = 1; break; }
            sleep_sec(backoff);
            backoff = backoff * 1.5;
            if (backoff > 15.0) backoff = 15.0;
            continue;
        }
        backoff = 2.0;
        bool in_hold = false;

        while (!g_sig_stop) {
            char *raw = NULL;
            size_t rlen = 0;
            int rc = kag_ws_recv_text(&ws, &raw, &rlen, 250);
            if (rc == KAG_NET_TIMEOUT) continue;
            if (rc != KAG_NET_OK) break;

            kag_json_t *ev = kag_json_parse(raw, rlen, NULL);
            free(raw);
            if (!ev) continue;
            const char *ev_name = kag_json_get_str(ev, "event", "");

            if (strcmp(ev_name, "touch_hold") == 0 && !in_hold) {
                kag_json_t *sr = kag_client_speak_stop(&client, err, sizeof(err));
                kag_json_free(sr);
                kag_json_t *mr = kag_client_mic_start(&client, opts->mic_ms, err, sizeof(err));
                if (mr && kag_json_get_bool(mr, "ok", false)) {
                    in_hold = true;
                    safe_say(&client, "Listening...", opts->mic_ms + 1000, "toast", "curious", false);
                } else {
                    safe_say(&client, "Mic busy", 2000, "toast", "sad", false);
                }
                kag_json_free(mr);
            } else if (strcmp(ev_name, "touch_up") == 0 && in_hold) {
                in_hold = false;
                uint8_t *wav = NULL;
                size_t wav_len = 0;
                if (kag_client_mic_stop(&client, &wav, &wav_len, err, sizeof(err)) == 0 &&
                    kag_is_valid_wav(wav, wav_len)) {
                    handle_ptt_turn(opts, &client, &llm, wav, wav_len);
                } else {
                    safe_say(&client, "Mic error", 2000, "toast", "sad", false);
                }
                free(wav);
                if (opts->once) {
                    kag_json_free(ev);
                    kag_ws_close(&ws);
                    llm_state_free(&llm);
                    kag_client_close(&client);
                    return 0;
                }
            }
            kag_json_free(ev);
        }

        if (in_hold) {
            uint8_t *wav = NULL;
            size_t wav_len = 0;
            if (kag_client_mic_stop(&client, &wav, &wav_len, err, sizeof(err)) == 0) free(wav);
        }
        kag_ws_close(&ws);
        if (opts->once) { exit_rc = 1; break; }
        if (!g_sig_stop) {
            sleep_sec(backoff);
            backoff = backoff * 1.5;
            if (backoff > 15.0) backoff = 15.0;
        }
    }

    llm_state_free(&llm);
    kag_client_close(&client);
    return exit_rc;
}

/* ============================================================================
 * Mode 2: Full-Duplex --tts-test (:82/ws/voice)
 * ============================================================================ */

typedef struct {
    kag_ws_t    *ws;
    atomic_bool *stop;
    atomic_int   up_frames;
    atomic_int   ref_frames;
    atomic_int   play_active_frames;
    atomic_int   disconnects;
} tts_rx_ctx_t;

static void *tts_rx_thread(void *arg) {
    tts_rx_ctx_t *ctx = (tts_rx_ctx_t *)arg;
    while (!atomic_load(ctx->stop) && !g_sig_stop) {
        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rc = kag_ws_recv_frame(ctx->ws, &op, &pay, &plen, 100);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) {
            if (!atomic_load(ctx->stop) && !g_sig_stop) {
                atomic_fetch_add(&ctx->disconnects, 1);
            }
            break;
        }
        if (op == KAG_WS_OP_BINARY) {
            kag_vcva_packet_t pkt;
            if (kag_vcva_unpack(pay, plen, &pkt, NULL, 0) == 0) {
                atomic_fetch_add(&ctx->up_frames, 1);
                if (pkt.has_ref) atomic_fetch_add(&ctx->ref_frames, 1);
                if (pkt.play_active) atomic_fetch_add(&ctx->play_active_frames, 1);
            }
        }
        free(pay);
    }
    return NULL;
}

static int run_duplex_tts_test(const voice_opts_t *opts) {
    char err[256];
    kag_client_t client;
    kag_client_init(&client, opts->host, KAG_DEFAULT_TCP_PORT, opts->http_port, opts->token, 15000);

    kag_ws_t ws;
    memset(&ws, 0, sizeof(ws));
    ws.fd = -1;
    if (kag_ws_connect(&ws, opts->host, opts->voice_port, "/ws/voice",
                       opts->token[0] ? opts->token : NULL, 3000, err, sizeof(err)) != KAG_NET_OK) {
        fprintf(stderr, "[face_voice] voice WS connect failed: %s\n", err);
        kag_client_close(&client);
        return 1;
    }

    char *ready_raw = NULL;
    size_t ready_len = 0;
    if (kag_ws_recv_text(&ws, &ready_raw, &ready_len, 3000) != KAG_NET_OK) {
        kag_ws_close(&ws);
        kag_client_close(&client);
        fprintf(stderr, "[face_voice] failed reading voice ready handshake\n");
        return 1;
    }
    kag_json_t *ready = kag_json_parse(ready_raw, ready_len, NULL);
    free(ready_raw);
    if (!ready || strcmp(kag_json_get_str(ready, "type", ""), "ready") != 0) {
        kag_json_free(ready);
        kag_ws_close(&ws);
        kag_client_close(&client);
        fprintf(stderr, "[face_voice] unexpected voice ready handshake\n");
        return 1;
    }
    uint16_t gen = (uint16_t)kag_json_get_int(ready, "gen", 1);
    if (gen == 0) gen = 1;
    kag_json_free(ready);

    atomic_bool stop = false;
    tts_rx_ctx_t rx_ctx;
    memset(&rx_ctx, 0, sizeof(rx_ctx));
    rx_ctx.ws = &ws;
    rx_ctx.stop = &stop;

    pthread_t rx_thr;
    /* P2-15: Treat required RX thread creation failure as fatal init failure. */
    if (pthread_create(&rx_thr, NULL, tts_rx_thread, &rx_ctx) != 0) {
        kag_ws_close(&ws);
        kag_client_close(&client);
        fprintf(stderr, "[face_voice] failed creating duplex RX thread\n");
        return 1;
    }

    int est_ms = (int)strlen(opts->tts_test) * 90 + 1800;
    if (est_ms < 4000) est_ms = 4000;
    if (est_ms > 30000) est_ms = 30000;
    safe_activity(&client, "speaking", est_ms + 3000);
    safe_say(&client, opts->tts_test, est_ms, "bubble", "happy", false);

    double t0 = mono_sec();
    uint16_t seq = 0;
    int down_frames = 0;
    bool tts_open_ok = false;
    bool tts_read_err = false;
    bool pack_err = false;

    voice_tts_t vt;
    if (voice_tts_open(&vt, opts, opts->tts_test, err, sizeof(err)) == 0) {
        tts_open_ok = true;
        int16_t fbuf[KAG_VOICE_FRAME_SAMPLES];
        while (!g_sig_stop) {
            ssize_t got = voice_tts_read_frame_ex(&vt, fbuf, 15000, voice_sig_cancel, NULL);
            if (got == 0) break;
            if (got < 0) {
                tts_read_err = true;
                break;
            }
            uint32_t ts_ms = (uint32_t)((mono_sec() - t0) * 1000.0);
            uint8_t *pkt = NULL;
            size_t plen = 0;
            if (kag_vcva_pack((const uint8_t *)fbuf, KAG_VOICE_FRAME_BYTES,
                              gen, seq, ts_ms, 0, &pkt, &plen) != 0) {
                pack_err = true;
                break;
            }
            seq = (uint16_t)(seq + 1);
            int src = kag_ws_send_binary(&ws, pkt, plen);
            free(pkt);
            if (src != KAG_NET_OK) {
                atomic_fetch_add(&rx_ctx.disconnects, 1);
                break;
            }
            down_frames++;
            double target = t0 + (double)down_frames * 0.020;
            double rem = target - mono_sec();
            if (rem > 0.0) sleep_sec(rem);
        }
        voice_tts_close(&vt);
    } else {
        fprintf(stderr, "[face_voice] TTS open failed: %s\n", err);
    }

    if (!g_sig_stop) sleep_sec(0.25);
    atomic_store(&stop, true);
    pthread_join(rx_thr, NULL);

    safe_activity(&client, "idle", 0);
    kag_client_close(&client);
    const char *stop_msg = "{\"type\":\"stop\"}";
    (void)kag_ws_send_text(&ws, stop_msg, strlen(stop_msg));
    kag_ws_close(&ws);

    double dur = mono_sec() - t0;
    int disconnects = atomic_load(&rx_ctx.disconnects);
    /* R2-04: Require clean TTS open+EOF, no timeout/read/pack error, and no stop signal. */
    bool tts_error = (!tts_open_ok || tts_read_err || pack_err);
    bool ok = (!tts_error && !g_sig_stop && disconnects == 0 && down_frames > 0);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", ok);
    kag_json_obj_set_str(res, "mode", "duplex-tts-test");
    kag_json_obj_set_str(res, "text", opts->tts_test);
    kag_json_obj_set_int(res, "gen", gen);
    kag_json_obj_set_int(res, "down_frames", down_frames);
    kag_json_obj_set_int(res, "up_frames", atomic_load(&rx_ctx.up_frames));
    kag_json_obj_set_int(res, "ref_frames", atomic_load(&rx_ctx.ref_frames));
    kag_json_obj_set_int(res, "play_active_frames", atomic_load(&rx_ctx.play_active_frames));
    kag_json_obj_set_int(res, "disconnects", disconnects);
    kag_json_obj_set_bool(res, "tts_error", tts_error);
    if (tts_error) {
        kag_json_obj_set_str(res, "error",
                             !tts_open_ok ? (err[0] ? err : "TTS open failed")
                                          : (tts_read_err ? "TTS read timed out or failed"
                                                          : "VCVA pack failed"));
    }
    kag_json_obj_set_num(res, "duration_s", floor(dur * 100.0 + 0.5) / 100.0);

    char *out_s = kag_json_stringify_pretty(res, 2);
    kag_json_free(res);
    if (out_s) {
        printf("%s\n", out_s);
        free(out_s);
    }
    return ok ? 0 : 1;
}

/* ============================================================================
 * Mode 3: Full-Duplex Soak / Monitor (:82/ws/voice)
 * ============================================================================ */

typedef struct {
    kag_ws_t     *ws;
    double        soak_seconds;
    atomic_uint   gen;
    atomic_bool   stop;
    atomic_int    down_frames;
    atomic_int    disconnects;
} soak_ctx_t;

static void *soak_tx_thread(void *arg) {
    soak_ctx_t *ctx = (soak_ctx_t *)arg;
    uint16_t seq = 0;
    double t0 = mono_sec();
    double phase = 0.0;
    const double step = 2.0 * 3.14159265358979323846 * 440.0 / (double)KAG_VOICE_SAMPLE_RATE;

    int16_t pcm[KAG_VOICE_FRAME_SAMPLES];
    while (!atomic_load(&ctx->stop) && !g_sig_stop) {
        if (ctx->soak_seconds > 0.0 && (mono_sec() - t0) >= ctx->soak_seconds) {
            atomic_store(&ctx->stop, true);
            break;
        }
        for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
            pcm[i] = (int16_t)(sin(phase) * 3000.0);
            phase += step;
            if (phase > 2.0 * 3.14159265358979323846) phase -= 2.0 * 3.14159265358979323846;
        }
        uint16_t g = (uint16_t)atomic_load(&ctx->gen);
        uint32_t ts_ms = (uint32_t)((mono_sec() - t0) * 1000.0);
        uint8_t *pkt = NULL;
        size_t plen = 0;
        if (kag_vcva_pack((const uint8_t *)pcm, sizeof(pcm), g, seq, ts_ms, 0, &pkt, &plen) != 0) {
            break;
        }
        seq = (uint16_t)(seq + 1);
        int rc = kag_ws_send_binary(ctx->ws, pkt, plen);
        free(pkt);
        if (rc != KAG_NET_OK) {
            atomic_fetch_add(&ctx->disconnects, 1);
            atomic_store(&ctx->stop, true);
            break;
        }
        int sent = atomic_fetch_add(&ctx->down_frames, 1) + 1;
        double target = t0 + (double)sent * 0.020;
        double rem = target - mono_sec();
        if (rem > 0.0) sleep_sec(rem);
    }
    return NULL;
}

static int run_duplex_soak(const voice_opts_t *opts) {
    char err[256];
    kag_client_t client;
    kag_client_init(&client, opts->host, KAG_DEFAULT_TCP_PORT, opts->http_port, opts->token, 15000);

    kag_ws_t ws;
    memset(&ws, 0, sizeof(ws));
    ws.fd = -1;
    if (kag_ws_connect(&ws, opts->host, opts->voice_port, "/ws/voice",
                       opts->token[0] ? opts->token : NULL, 3000, err, sizeof(err)) != KAG_NET_OK) {
        fprintf(stderr, "[face_voice] voice WS connect failed: %s\n", err);
        kag_client_close(&client);
        return 1;
    }

    char *ready_raw = NULL;
    size_t ready_len = 0;
    if (kag_ws_recv_text(&ws, &ready_raw, &ready_len, 3000) != KAG_NET_OK) {
        kag_ws_close(&ws);
        kag_client_close(&client);
        fprintf(stderr, "[face_voice] failed reading voice ready handshake\n");
        return 1;
    }
    kag_json_t *ready = kag_json_parse(ready_raw, ready_len, NULL);
    free(ready_raw);
    if (!ready || strcmp(kag_json_get_str(ready, "type", ""), "ready") != 0) {
        kag_json_free(ready);
        kag_ws_close(&ws);
        kag_client_close(&client);
        fprintf(stderr, "[face_voice] unexpected voice ready handshake\n");
        return 1;
    }
    uint16_t init_gen = (uint16_t)kag_json_get_int(ready, "gen", 1);
    if (init_gen == 0) init_gen = 1;
    kag_json_free(ready);

    soak_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ws = &ws;
    ctx.soak_seconds = opts->soak_seconds;
    atomic_init(&ctx.gen, init_gen);
    atomic_init(&ctx.stop, false);
    atomic_init(&ctx.down_frames, 0);
    atomic_init(&ctx.disconnects, 0);

    pthread_t tx_thr;
    bool tx_started = false;
    if (opts->soak_seconds > 0.0) {
        /* P2-15: Required soak TX thread failure must fail cleanly. */
        if (pthread_create(&tx_thr, NULL, soak_tx_thread, &ctx) != 0) {
            kag_ws_close(&ws);
            kag_client_close(&client);
            fprintf(stderr, "[face_voice] failed creating duplex soak TX thread\n");
            return 1;
        }
        tx_started = true;
    }

    /* P2-04: Bounded seconds-to-ms conversion preventing float-to-int UB. */
    double soak_clamped = opts->soak_seconds;
    if (!isfinite(soak_clamped) || soak_clamped < 0.0) soak_clamped = 0.0;
    if (soak_clamped > 86400.0) soak_clamped = 86400.0;
    int act_ttl = (int)llround(soak_clamped * 1000.0) + 5000;
    if (act_ttl < 10000) act_ttl = 10000;
    safe_activity(&client, "listening", act_ttl);

    kag_nlms_aec_t aec;
    kag_nlms_aec_init(&aec, 128, 0.35, 1e6);
    kag_vad_t vad;
    kag_vad_init(&vad, 3, 18, 160.0);

    int up_frames = 0, ref_frames = 0, play_active_frames = 0;
    int vad_onsets = 0, barge_ins = 0;
    double t_start = mono_sec();

    while (!atomic_load(&ctx.stop) && !g_sig_stop) {
        if (opts->soak_seconds > 0.0 && (mono_sec() - t_start) >= (opts->soak_seconds + 2.0)) {
            break;
        }
        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rc = kag_ws_recv_frame(&ws, &op, &pay, &plen, 100);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) {
            if (!atomic_load(&ctx.stop) && !g_sig_stop) {
                atomic_fetch_add(&ctx.disconnects, 1);
            }
            break;
        }
        if (op == KAG_WS_OP_BINARY) {
            kag_vcva_packet_t pkt;
            if (kag_vcva_unpack(pay, plen, &pkt, NULL, 0) == 0 &&
                pkt.mic_len == KAG_VOICE_FRAME_BYTES) {
                up_frames++;
                if (pkt.has_ref) ref_frames++;
                if (pkt.play_active) play_active_frames++;

                int16_t mic_s[KAG_VOICE_FRAME_SAMPLES];
                int16_t ref_s[KAG_VOICE_FRAME_SAMPLES];
                int16_t clean_s[KAG_VOICE_FRAME_SAMPLES];
                memcpy(mic_s, pkt.mic, KAG_VOICE_FRAME_BYTES);
                if (!opts->no_aec && pkt.has_ref && pkt.ref_len == KAG_VOICE_FRAME_BYTES) {
                    memcpy(ref_s, pkt.ref, KAG_VOICE_FRAME_BYTES);
                    kag_nlms_aec_process(&aec, mic_s, ref_s, KAG_VOICE_FRAME_SAMPLES,
                                         pkt.play_active, clean_s);
                } else {
                    memcpy(clean_s, mic_s, KAG_VOICE_FRAME_BYTES);
                }
                kag_vad_result_t vr = kag_vad_process(&vad, clean_s, KAG_VOICE_FRAME_SAMPLES,
                                                      pkt.play_active);
                if (vr.started) {
                    vad_onsets++;
                    if (opts->soak_seconds <= 0.0 && pkt.play_active) {
                        unsigned int cur = atomic_load(&ctx.gen);
                        unsigned int nxt = ((cur + 1u) & 0xFFFFu);
                        if (nxt == 0) nxt = 1;
                        atomic_store(&ctx.gen, nxt);
                        barge_ins++;
                        char bmsg[64];
                        snprintf(bmsg, sizeof(bmsg), "{\"type\":\"barge_in\",\"gen\":%u}", nxt);
                        (void)kag_ws_send_text(&ws, bmsg, strlen(bmsg));
                    }
                }
            }
        }
        free(pay);
    }

    atomic_store(&ctx.stop, true);
    if (tx_started) pthread_join(tx_thr, NULL);

    safe_activity(&client, "idle", 0);
    kag_client_close(&client);
    const char *stop_msg = "{\"type\":\"stop\"}";
    (void)kag_ws_send_text(&ws, stop_msg, strlen(stop_msg));
    kag_ws_close(&ws);

    double dur = mono_sec() - t_start;
    int disconnects = atomic_load(&ctx.disconnects);
    int down_frames = atomic_load(&ctx.down_frames);
    bool ok = (disconnects == 0 && up_frames > 0);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", ok);
    kag_json_obj_set_str(res, "mode", "duplex");
    kag_json_obj_set_int(res, "up_frames", up_frames);
    kag_json_obj_set_int(res, "down_frames", down_frames);
    kag_json_obj_set_int(res, "ref_frames", ref_frames);
    kag_json_obj_set_int(res, "play_active_frames", play_active_frames);
    kag_json_obj_set_int(res, "barge_ins", barge_ins);
    kag_json_obj_set_int(res, "vad_onsets", vad_onsets);
    kag_json_obj_set_int(res, "disconnects", disconnects);
    kag_json_obj_set_num(res, "duration_s", floor(dur * 100.0 + 0.5) / 100.0);

    char *out_s = kag_json_stringify_pretty(res, 2);
    kag_json_free(res);
    if (out_s) {
        printf("%s\n", out_s);
        free(out_s);
    }
    return ok ? 0 : 1;
}

/* ============================================================================
 * Mode 4: Full-Duplex Conversational Chat (--duplex --chat)
 * ============================================================================ */

typedef struct {
    const voice_opts_t *opts;
    kag_client_t        client;
    kag_ws_t           *ws;
    kag_wake_gate_t     wake_gate;
    llm_state_t         llm;

    atomic_uint         gen;
    atomic_bool         stop;
    atomic_bool         tts_active;
    atomic_bool         listening;
    atomic_bool         reset_segmenter;

    pthread_mutex_t     mu;
    pthread_cond_t      cancel_cv;
    pthread_cond_t      turn_cv;

    uint16_t            seq;
    bool                has_turn;
    uint8_t            *turn_pcm;
    size_t              turn_pcm_len;
    uint16_t            turn_gen;

    int                 up_frames;
    int                 down_frames;
    int                 ref_frames;
    int                 play_active_frames;
    int                 vad_onsets;
    int                 utterances;
    int                 turns;
    int                 wake_ignored;
    int                 barge_ins;
    int                 tap_toggles;
    int                 disconnects;
} chat_ctx_t;

static uint16_t chat_bump_gen(chat_ctx_t *ctx, bool notify_board, bool count_barge_in) {
    pthread_mutex_lock(&ctx->mu);
    unsigned int cur = atomic_load(&ctx->gen);
    unsigned int nxt = (cur + 1u) & 0xFFFFu;
    if (nxt == 0) nxt = 1;
    atomic_store(&ctx->gen, nxt);
    if (ctx->has_turn) {
        free(ctx->turn_pcm);
        ctx->turn_pcm = NULL;
        ctx->turn_pcm_len = 0;
        ctx->has_turn = false;
    }
    if (notify_board && count_barge_in) ctx->barge_ins++;
    pthread_cond_broadcast(&ctx->cancel_cv);
    pthread_mutex_unlock(&ctx->mu);

    if (notify_board) {
        char bmsg[64];
        snprintf(bmsg, sizeof(bmsg), "{\"type\":\"barge_in\",\"gen\":%u}", nxt);
        (void)kag_ws_send_text(ctx->ws, bmsg, strlen(bmsg));
    }
    return (uint16_t)nxt;
}

static bool chat_wait_paced(chat_ctx_t *ctx, double rem_s, uint16_t local_gen) {
    if (rem_s <= 0.0) return false;
    struct timespec dl = mono_deadline_from_now(rem_s);
    pthread_mutex_lock(&ctx->mu);
    while (!atomic_load(&ctx->stop) && !g_sig_stop &&
           atomic_load(&ctx->gen) == local_gen) {
        int rc = pthread_cond_timedwait(&ctx->cancel_cv, &ctx->mu, &dl);
        if (rc == ETIMEDOUT) break;
    }
    bool aborted = atomic_load(&ctx->stop) || g_sig_stop ||
                   (atomic_load(&ctx->gen) != local_gen);
    pthread_mutex_unlock(&ctx->mu);
    return aborted;
}

static bool chat_stream_pcm_down(chat_ctx_t *ctx, const uint8_t *pcm, size_t pcm_len,
                                 uint16_t local_gen) {
    if (atomic_load(&ctx->gen) != local_gen || atomic_load(&ctx->stop) || g_sig_stop) {
        return true;
    }
    atomic_store(&ctx->tts_active, true);
    bool aborted = false;
    int sent = 0;
    double t0 = mono_sec();

    for (size_t off = 0; off < pcm_len; off += KAG_VOICE_FRAME_BYTES) {
        if (atomic_load(&ctx->stop) || g_sig_stop || atomic_load(&ctx->gen) != local_gen) {
            aborted = true;
            break;
        }
        uint8_t chunk[KAG_VOICE_FRAME_BYTES];
        size_t take = (pcm_len - off < KAG_VOICE_FRAME_BYTES) ? (pcm_len - off) : KAG_VOICE_FRAME_BYTES;
        memcpy(chunk, pcm + off, take);
        if (take < KAG_VOICE_FRAME_BYTES) memset(chunk + take, 0, KAG_VOICE_FRAME_BYTES - take);

        pthread_mutex_lock(&ctx->mu);
        uint16_t seq = ctx->seq++;
        pthread_mutex_unlock(&ctx->mu);

        uint32_t ts_ms = (uint32_t)((mono_sec() - t0) * 1000.0);
        uint8_t *pkt = NULL;
        size_t plen = 0;
        if (kag_vcva_pack(chunk, KAG_VOICE_FRAME_BYTES, local_gen, seq, ts_ms, 0, &pkt, &plen) != 0) {
            aborted = true;
            break;
        }
        int rc = kag_ws_send_binary(ctx->ws, pkt, plen);
        free(pkt);
        if (rc != KAG_NET_OK) {
            pthread_mutex_lock(&ctx->mu);
            ctx->disconnects++;
            pthread_mutex_unlock(&ctx->mu);
            atomic_store(&ctx->stop, true);
            aborted = true;
            break;
        }
        sent++;
        pthread_mutex_lock(&ctx->mu);
        ctx->down_frames++;
        pthread_mutex_unlock(&ctx->mu);

        double rem = (t0 + (double)sent * 0.020) - mono_sec();
        if (rem > 0.0 && chat_wait_paced(ctx, rem, local_gen)) {
            aborted = true;
            break;
        }
    }

    atomic_store(&ctx->tts_active, false);
    return aborted;
}

typedef struct {
    chat_ctx_t *ctx;
    uint16_t    local_gen;
} chat_tts_cancel_t;

static bool chat_tts_cancelled(void *p) {
    const chat_tts_cancel_t *c = (const chat_tts_cancel_t *)p;
    return g_sig_stop != 0 || atomic_load(&c->ctx->stop) ||
           atomic_load(&c->ctx->gen) != c->local_gen;
}

static bool chat_stream_tts_down(chat_ctx_t *ctx, const char *text, uint16_t local_gen) {
    if (atomic_load(&ctx->gen) != local_gen || atomic_load(&ctx->stop) || g_sig_stop) {
        return true;
    }
    voice_tts_t vt;
    char err[256];
    if (voice_tts_open(&vt, ctx->opts, text, err, sizeof(err)) != 0) {
        return false;
    }

    atomic_store(&ctx->tts_active, true);
    bool aborted = false;
    int sent = 0;
    double t0 = mono_sec();
    int16_t fbuf[KAG_VOICE_FRAME_SAMPLES];
    chat_tts_cancel_t cancel_arg = { ctx, local_gen };

    while (!atomic_load(&ctx->stop) && !g_sig_stop && atomic_load(&ctx->gen) == local_gen) {
        ssize_t got = voice_tts_read_frame_ex(&vt, fbuf, 15000, chat_tts_cancelled, &cancel_arg);
        if (got < 0) {
            aborted = true;
            break;
        }
        if (got == 0) break;

        pthread_mutex_lock(&ctx->mu);
        uint16_t seq = ctx->seq++;
        pthread_mutex_unlock(&ctx->mu);

        uint32_t ts_ms = (uint32_t)((mono_sec() - t0) * 1000.0);
        uint8_t *pkt = NULL;
        size_t plen = 0;
        if (kag_vcva_pack((const uint8_t *)fbuf, KAG_VOICE_FRAME_BYTES,
                          local_gen, seq, ts_ms, 0, &pkt, &plen) != 0) {
            aborted = true;
            break;
        }
        int rc = kag_ws_send_binary(ctx->ws, pkt, plen);
        free(pkt);
        if (rc != KAG_NET_OK) {
            pthread_mutex_lock(&ctx->mu);
            ctx->disconnects++;
            pthread_mutex_unlock(&ctx->mu);
            atomic_store(&ctx->stop, true);
            aborted = true;
            break;
        }
        sent++;
        pthread_mutex_lock(&ctx->mu);
        ctx->down_frames++;
        pthread_mutex_unlock(&ctx->mu);

        double rem = (t0 + (double)sent * 0.020) - mono_sec();
        if (rem > 0.0 && chat_wait_paced(ctx, rem, local_gen)) {
            aborted = true;
            break;
        }
    }

    voice_tts_close(&vt);
    atomic_store(&ctx->tts_active, false);
    return aborted;
}

static void *chat_turn_worker(void *arg) {
    chat_ctx_t *ctx = (chat_ctx_t *)arg;
    kag_client_t wclient;
    kag_client_init(&wclient, ctx->opts->host, KAG_DEFAULT_TCP_PORT,
                    ctx->opts->http_port, ctx->opts->token, 20000);
    while (!atomic_load(&ctx->stop) && !g_sig_stop) {
        uint8_t *utt = NULL;
        size_t utt_len = 0;
        uint16_t tgen = 0;

        pthread_mutex_lock(&ctx->mu);
        while (!ctx->has_turn && !atomic_load(&ctx->stop) && !g_sig_stop) {
            struct timespec dl = mono_deadline_from_now(0.15);
            int rc = pthread_cond_timedwait(&ctx->turn_cv, &ctx->mu, &dl);
            if (rc == ETIMEDOUT) break;
        }
        if (ctx->has_turn) {
            utt = ctx->turn_pcm;
            utt_len = ctx->turn_pcm_len;
            tgen = ctx->turn_gen;
            ctx->turn_pcm = NULL;
            ctx->turn_pcm_len = 0;
            ctx->has_turn = false;
        }
        pthread_mutex_unlock(&ctx->mu);

        if (!utt) continue;
        if (atomic_load(&ctx->stop) || g_sig_stop ||
            atomic_load(&ctx->gen) != tgen || !atomic_load(&ctx->listening)) {
            free(utt);
            continue;
        }

        safe_activity(&wclient, "thinking", 20000);
        chat_turn_result_t tr;
        char err[256];
        int rc = process_chat_turn(ctx->opts, &ctx->llm, &ctx->wake_gate,
                                   utt, utt_len, &tr, err, sizeof(err));
        free(utt);

        if (rc != 0) {
            fprintf(stderr, "[face_voice] turn error: %s\n", err);
            if (atomic_load(&ctx->gen) == tgen && atomic_load(&ctx->listening) &&
                !atomic_load(&ctx->stop) && !g_sig_stop) {
                safe_say(&wclient, "Voice error", 2500, "toast", "sad", false);
                safe_activity(&wclient, "listening", 30000);
            }
            continue;
        }

        if (tr.ignored) {
            if (strcmp(tr.reason, "wake_word_miss") == 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->wake_ignored++;
                pthread_mutex_unlock(&ctx->mu);
            }
            chat_turn_result_free(&tr);
            if (atomic_load(&ctx->gen) == tgen && atomic_load(&ctx->listening) &&
                !atomic_load(&ctx->stop) && !g_sig_stop) {
                safe_activity(&wclient, "listening", 30000);
            }
            continue;
        }

        if (atomic_load(&ctx->gen) != tgen || !atomic_load(&ctx->listening) ||
            atomic_load(&ctx->stop) || g_sig_stop) {
            chat_turn_result_free(&tr);
            continue;
        }

        pthread_mutex_lock(&ctx->mu);
        ctx->turns++;
        pthread_mutex_unlock(&ctx->mu);

        const char *reply = tr.reply_text ? tr.reply_text : "";
        int est_ms = (int)strlen(reply) * 85 + 1800;
        if (est_ms < 4000) est_ms = 4000;
        if (est_ms > 25000) est_ms = 25000;

        safe_activity(&wclient, "speaking", est_ms + 3000);
        if (reply[0]) {
            safe_say(&wclient, reply, est_ms, "bubble", "happy", false);
        }

        bool aborted = false;
        if (tr.reply_pcm && tr.reply_pcm_len > 0) {
            aborted = chat_stream_pcm_down(ctx, tr.reply_pcm, tr.reply_pcm_len, tgen);
        } else if (tr.reply_wav && tr.reply_wav_len > 0) {
            uint8_t *rpcm = NULL;
            size_t rpcm_len = 0;
            if (wav_to_pcm16_16k(tr.reply_wav, tr.reply_wav_len, &rpcm, &rpcm_len, err, sizeof(err)) == 0) {
                aborted = chat_stream_pcm_down(ctx, rpcm, rpcm_len, tgen);
                free(rpcm);
            }
        } else if (reply[0]) {
            aborted = chat_stream_tts_down(ctx, reply, tgen);
        }

        chat_turn_result_free(&tr);

        if (!aborted) {
            kag_wake_gate_touch(&ctx->wake_gate, -1.0);
            if (atomic_load(&ctx->gen) == tgen && atomic_load(&ctx->listening) &&
                !atomic_load(&ctx->stop) && !g_sig_stop) {
                safe_activity(&wclient, "listening", 30000);
            }
        }

        if (ctx->opts->once) {
            atomic_store(&ctx->stop, true);
            break;
        }
    }
    kag_client_close(&wclient);
    return NULL;
}

static void *chat_tap_toggle_worker(void *arg) {
    chat_ctx_t *ctx = (chat_ctx_t *)arg;
    kag_client_t tclient;
    kag_client_init(&tclient, ctx->opts->host, KAG_DEFAULT_TCP_PORT,
                    ctx->opts->http_port, ctx->opts->token, 20000);
    double backoff = 1.5;
    while (!atomic_load(&ctx->stop) && !g_sig_stop) {
        kag_ws_t cws;
        memset(&cws, 0, sizeof(cws));
        cws.fd = -1;
        char err[128];
        if (kag_ws_connect(&cws, ctx->opts->host, ctx->opts->http_port, "/ws",
                           ctx->opts->token[0] ? ctx->opts->token : NULL,
                           1500, err, sizeof(err)) == KAG_NET_OK) {
            backoff = 1.5;
            while (!atomic_load(&ctx->stop) && !g_sig_stop) {
                char *raw = NULL;
                size_t rlen = 0;
                int rc = kag_ws_recv_text(&cws, &raw, &rlen, 200);
                if (rc == KAG_NET_TIMEOUT) continue;
                if (rc != KAG_NET_OK) break;
                kag_json_t *ev = kag_json_parse(raw, rlen, NULL);
                free(raw);
                if (!ev) continue;
                if (strcmp(kag_json_get_str(ev, "event", ""), "touch") == 0) {
                    bool was_listening = atomic_load(&ctx->listening);
                    bool now_listening = !was_listening;
                    atomic_store(&ctx->listening, now_listening);
                    atomic_store(&ctx->reset_segmenter, true);
                    bool was_speaking = atomic_load(&ctx->tts_active);
                    pthread_mutex_lock(&ctx->mu);
                    ctx->tap_toggles++;
                    pthread_mutex_unlock(&ctx->mu);
                    if (!now_listening) {
                        /* M-26: always bump gen on pause (even during STT/LLM)
                         * and sync board active_gen so future turns stay aligned. */
                        chat_bump_gen(ctx, true, was_speaking);
                        safe_activity(&tclient, "idle", 0);
                        safe_say(&tclient, "Voice paused (tap to resume)",
                                 2200, "toast", "neutral", false);
                    } else {
                        safe_activity(&tclient, "listening", 30000);
                        safe_say(&tclient, "Voice listening",
                                 2200, "toast", "curious", false);
                    }
                }
                kag_json_free(ev);
            }
            kag_ws_close(&cws);
        }
        double end_t = mono_sec() + backoff;
        while (mono_sec() < end_t && !atomic_load(&ctx->stop) && !g_sig_stop) {
            sleep_sec(0.1);
        }
        backoff *= 1.5;
        if (backoff > 10.0) backoff = 10.0;
    }
    kag_client_close(&tclient);
    return NULL;
}

static int run_duplex_chat(const voice_opts_t *opts) {
    char err[256];
    if (opts->handler[0] && validate_cmd_template(opts->handler, NULL, 0, err, sizeof(err)) != 0) {
        fprintf(stderr, "[face_voice] error: %s\n", err);
        return 1;
    }
    if (!opts->handler[0] && !opts->echo_test && strcmp(stt_resolve_backend(opts), "none") == 0) {
        fprintf(stderr, "[face_voice] error: --duplex --chat needs an STT backend, --handler, or --echo-test\n");
        return 1;
    }

    kag_ws_t ws;
    memset(&ws, 0, sizeof(ws));
    ws.fd = -1;
    if (kag_ws_connect(&ws, opts->host, opts->voice_port, "/ws/voice",
                       opts->token[0] ? opts->token : NULL, 3000, err, sizeof(err)) != KAG_NET_OK) {
        fprintf(stderr, "[face_voice] voice WS connect failed: %s\n", err);
        return 1;
    }

    char *ready_raw = NULL;
    size_t ready_len = 0;
    if (kag_ws_recv_text(&ws, &ready_raw, &ready_len, 3000) != KAG_NET_OK) {
        kag_ws_close(&ws);
        fprintf(stderr, "[face_voice] failed reading voice ready handshake\n");
        return 1;
    }
    kag_json_t *ready = kag_json_parse(ready_raw, ready_len, NULL);
    free(ready_raw);
    if (!ready || strcmp(kag_json_get_str(ready, "type", ""), "ready") != 0) {
        kag_json_free(ready);
        kag_ws_close(&ws);
        fprintf(stderr, "[face_voice] unexpected voice ready handshake\n");
        return 1;
    }
    uint16_t init_gen = (uint16_t)kag_json_get_int(ready, "gen", 1);
    if (init_gen == 0) init_gen = 1;
    kag_json_free(ready);

    chat_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.opts = opts;
    ctx.ws = &ws;
    kag_client_init(&ctx.client, opts->host, KAG_DEFAULT_TCP_PORT, opts->http_port, opts->token, 20000);
    kag_wake_gate_init(&ctx.wake_gate, opts->wake_word, opts->followup_seconds);
    llm_state_init(&ctx.llm);
    atomic_init(&ctx.gen, init_gen);
    atomic_init(&ctx.stop, false);
    atomic_init(&ctx.tts_active, false);
    atomic_init(&ctx.listening, true);
    atomic_init(&ctx.reset_segmenter, false);
    pthread_mutex_init(&ctx.mu, NULL);
    init_mono_cond(&ctx.cancel_cv);
    init_mono_cond(&ctx.turn_cv);

    /* P2-15: Fail init cleanly if required worker or tap-toggle thread fails to start. */
    pthread_t worker_thr, tap_thr;
    bool worker_started = false;
    bool tap_started = false;
    if (pthread_create(&worker_thr, NULL, chat_turn_worker, &ctx) != 0) {
        fprintf(stderr, "[face_voice] failed creating chat worker thread\n");
        kag_client_close(&ctx.client);
        llm_state_free(&ctx.llm);
        kag_ws_close(&ws);
        pthread_cond_destroy(&ctx.cancel_cv);
        pthread_cond_destroy(&ctx.turn_cv);
        pthread_mutex_destroy(&ctx.mu);
        return 1;
    }
    worker_started = true;
    if (opts->tap_toggle) {
        if (pthread_create(&tap_thr, NULL, chat_tap_toggle_worker, &ctx) != 0) {
            fprintf(stderr, "[face_voice] failed creating tap-toggle thread\n");
            atomic_store(&ctx.stop, true);
            pthread_mutex_lock(&ctx.mu);
            pthread_cond_broadcast(&ctx.cancel_cv);
            pthread_cond_broadcast(&ctx.turn_cv);
            pthread_mutex_unlock(&ctx.mu);
            pthread_join(worker_thr, NULL);
            kag_client_close(&ctx.client);
            llm_state_free(&ctx.llm);
            kag_ws_close(&ws);
            pthread_cond_destroy(&ctx.cancel_cv);
            pthread_cond_destroy(&ctx.turn_cv);
            pthread_mutex_destroy(&ctx.mu);
            return 1;
        }
        tap_started = true;
    }

    kag_nlms_aec_t aec;
    kag_nlms_aec_init(&aec, 128, 0.35, 1e6);
    kag_segmenter_t seg;
    if (kag_segmenter_init(&seg, KAG_VOICE_SAMPLE_RATE, KAG_VOICE_FRAME_SAMPLES,
                           200, 240, 15000) != 0) {
        atomic_store(&ctx.stop, true);
    }

    safe_activity(&ctx.client, "listening", 30000);
    double t_start = mono_sec();
    double last_lease = t_start;

    while (!atomic_load(&ctx.stop) && !g_sig_stop) {
        double now = mono_sec();
        if (opts->soak_seconds > 0.0 && (now - t_start) >= opts->soak_seconds) {
            atomic_store(&ctx.stop, true);
            break;
        }
        if ((now - last_lease) >= 18.0) {
            if (atomic_load(&ctx.listening) && !atomic_load(&ctx.tts_active)) {
                safe_activity(&ctx.client, "listening", 30000);
            }
            last_lease = now;
        }

        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int rc = kag_ws_recv_frame(&ws, &op, &pay, &plen, 100);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) {
            if (!atomic_load(&ctx.stop) && !g_sig_stop) {
                pthread_mutex_lock(&ctx.mu);
                ctx.disconnects++;
                pthread_mutex_unlock(&ctx.mu);
            }
            break;
        }
        if (op != KAG_WS_OP_BINARY) {
            free(pay);
            continue;
        }

        kag_vcva_packet_t pkt;
        if (kag_vcva_unpack(pay, plen, &pkt, NULL, 0) != 0 ||
            pkt.mic_len != KAG_VOICE_FRAME_BYTES) {
            free(pay);
            continue;
        }

        ctx.up_frames++;
        if (pkt.has_ref) ctx.ref_frames++;
        if (pkt.play_active) ctx.play_active_frames++;

        int16_t mic_s[KAG_VOICE_FRAME_SAMPLES];
        int16_t ref_s[KAG_VOICE_FRAME_SAMPLES];
        int16_t clean_s[KAG_VOICE_FRAME_SAMPLES];
        memcpy(mic_s, pkt.mic, KAG_VOICE_FRAME_BYTES);
        if (!opts->no_aec && pkt.has_ref && pkt.ref_len == KAG_VOICE_FRAME_BYTES) {
            memcpy(ref_s, pkt.ref, KAG_VOICE_FRAME_BYTES);
            kag_nlms_aec_process(&aec, mic_s, ref_s, KAG_VOICE_FRAME_SAMPLES,
                                 pkt.play_active, clean_s);
        } else {
            memcpy(clean_s, mic_s, KAG_VOICE_FRAME_BYTES);
        }
        free(pay);

        if (atomic_exchange(&ctx.reset_segmenter, false)) {
            kag_segmenter_reset(&seg);
        }
        if (!atomic_load(&ctx.listening)) continue;

        kag_seg_result_t sr;
        if (kag_segmenter_process(&seg, clean_s, KAG_VOICE_FRAME_SAMPLES,
                                  pkt.play_active, &sr) != 0) {
            continue;
        }
        if (sr.vad.started) {
            ctx.vad_onsets++;
            if (pkt.play_active || atomic_load(&ctx.tts_active)) {
                chat_bump_gen(&ctx, true, true);
            }
        }
        if (sr.utterance) {
            ctx.utterances++;
            uint16_t cur_gen = (uint16_t)atomic_load(&ctx.gen);
            pthread_mutex_lock(&ctx.mu);
            free(ctx.turn_pcm);
            ctx.turn_pcm = sr.utterance;
            ctx.turn_pcm_len = sr.utterance_len;
            ctx.turn_gen = cur_gen;
            ctx.has_turn = true;
            pthread_cond_signal(&ctx.turn_cv);
            pthread_mutex_unlock(&ctx.mu);
        }
    }

    atomic_store(&ctx.stop, true);
    pthread_mutex_lock(&ctx.mu);
    pthread_cond_broadcast(&ctx.cancel_cv);
    pthread_cond_broadcast(&ctx.turn_cv);
    pthread_mutex_unlock(&ctx.mu);

    if (worker_started) pthread_join(worker_thr, NULL);
    if (tap_started) pthread_join(tap_thr, NULL);

    kag_segmenter_free(&seg);
    free(ctx.turn_pcm);
    ctx.turn_pcm = NULL;
    llm_state_free(&ctx.llm);

    safe_activity(&ctx.client, "idle", 0);
    kag_client_close(&ctx.client);
    const char *stop_msg = "{\"type\":\"stop\"}";
    (void)kag_ws_send_text(&ws, stop_msg, strlen(stop_msg));
    kag_ws_close(&ws);

    pthread_cond_destroy(&ctx.cancel_cv);
    pthread_cond_destroy(&ctx.turn_cv);
    pthread_mutex_destroy(&ctx.mu);

    double dur = mono_sec() - t_start;
    bool ok = (ctx.disconnects == 0 && ctx.up_frames > 0);

    kag_json_t *res = kag_json_object();
    kag_json_obj_set_bool(res, "ok", ok);
    kag_json_obj_set_str(res, "mode", "duplex-chat");
    kag_json_obj_set_int(res, "up_frames", ctx.up_frames);
    kag_json_obj_set_int(res, "down_frames", ctx.down_frames);
    kag_json_obj_set_int(res, "ref_frames", ctx.ref_frames);
    kag_json_obj_set_int(res, "play_active_frames", ctx.play_active_frames);
    kag_json_obj_set_int(res, "vad_onsets", ctx.vad_onsets);
    kag_json_obj_set_int(res, "utterances", ctx.utterances);
    kag_json_obj_set_int(res, "turns", ctx.turns);
    kag_json_obj_set_int(res, "wake_ignored", ctx.wake_ignored);
    kag_json_obj_set_int(res, "barge_ins", ctx.barge_ins);
    kag_json_obj_set_int(res, "tap_toggles", ctx.tap_toggles);
    kag_json_obj_set_int(res, "disconnects", ctx.disconnects);
    kag_json_obj_set_num(res, "duration_s", floor(dur * 100.0 + 0.5) / 100.0);

    char *out_s = kag_json_stringify_pretty(res, 2);
    kag_json_free(res);
    if (out_s) {
        printf("%s\n", out_s);
        free(out_s);
    }
    return ok ? 0 : 1;
}

static void print_usage(FILE *fp) {
    fprintf(fp,
        "Usage: face-voice [OPTIONS]\n"
        "\n"
        "Push-to-talk and full-duplex conversational voice companion for Kagamian.\n"
        "\n"
        "Options:\n"
        "  --host HOST              Board hostname or IP (default: FACE_HOST or %s)\n"
        "  --port, --http-port N    Board HTTP/WS port (default: %u)\n"
        "  --voice-port N           Full-duplex voice WS port (default: %u)\n"
        "  --token TOKEN            Optional Bearer token (or FACE_TOKEN env)\n"
        "  --duplex                 Use full-duplex binary WS :82/ws/voice with AEC + VAD\n"
        "  --chat                   With --duplex, run VAD -> STT -> LLM -> streaming TTS loop\n"
        "  --tts-test TEXT          With --duplex, stream live TTS 20 ms PCM16 frames and exit\n"
        "  --soak-seconds N         With --duplex, run bidirectional soak test for N seconds\n"
        "  --mic-ms N               Max PTT recording duration in ms, 500..10000 (default: 8000)\n"
        "  --stt MODE               STT backend: auto|whisper-cli|http|cmd (default: auto)\n"
        "  --stt-url, --whisper-url URL     OpenAI-compatible /v1/audio/transcriptions URL\n"
        "  --stt-model, --whisper-model M   STT model name or whisper.cpp model path\n"
        "  --stt-api-key, --whisper-key K   API key for HTTP STT\n"
        "  --stt-lang CODE          Optional ISO-639-1 language code for STT\n"
        "  --asr-cmd CMD            Custom STT command template using {in_wav}\n"
        "  --llm-url URL            OpenAI-compatible /v1/chat/completions URL\n"
        "  --llm-model MODEL        LLM model name (default: gpt-4o-mini)\n"
        "  --llm-api-key, --llm-key KEY     API key for LLM endpoint\n"
        "  --system-prompt TEXT     System prompt for conversational LLM replies\n"
        "  --tts-cmd CMD            Custom TTS command template ({text}, optional {out_wav})\n"
        "  --voice NAME             Optional espeak-ng voice name\n"
        "  --no-aec                 Disable 128-tap NLMS acoustic echo cancellation\n"
        "  --handler CMD            Command template using {in_wav}, {out_wav}, {text}\n"
        "  --echo-test              Echo recorded audio/transcript back to the board\n"
        "  --wake-word PHRASE       Optional wake phrase with timed follow-up window\n"
        "  --followup-seconds SEC   Follow-up window duration after wake word (default: 15)\n"
        "  --tap-toggle             Subscribe to /ws touch events to toggle listening\n"
        "  --once                   Handle a single turn and exit\n"
        "  --dry-run                Validate config + run offline DSP & VCVA self-test\n"
        "  --json                   Emit JSON report (default)\n"
        "  -h, --help               Show this help message and exit\n",
        KAG_DEFAULT_HOST, (unsigned int)KAG_DEFAULT_HTTP_PORT,
        (unsigned int)KAG_DEFAULT_VOICE_PORT);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    voice_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    snprintf(opts.host, sizeof(opts.host), "%s",
             first_nonempty(getenv("FACE_HOST"), KAG_DEFAULT_HOST, ""));
    opts.http_port = KAG_DEFAULT_HTTP_PORT;
    opts.voice_port = KAG_DEFAULT_VOICE_PORT;
    snprintf(opts.token, sizeof(opts.token), "%s",
             first_nonempty(getenv("FACE_TOKEN"), "", ""));
    opts.mic_ms = 8000;
    snprintf(opts.stt_backend, sizeof(opts.stt_backend), "auto");
    snprintf(opts.stt_url, sizeof(opts.stt_url), "%s",
             first_nonempty(getenv("STT_URL"), getenv("WHISPER_URL"), ""));
    snprintf(opts.stt_model, sizeof(opts.stt_model), "%s",
             first_nonempty(getenv("STT_MODEL"), getenv("WHISPER_MODEL"), "whisper-1"));
    snprintf(opts.stt_api_key, sizeof(opts.stt_api_key), "%s",
             first_nonempty(getenv("STT_API_KEY"), getenv("WHISPER_API_KEY"), getenv("OPENAI_API_KEY")));
    snprintf(opts.llm_url, sizeof(opts.llm_url), "%s",
             first_nonempty(getenv("LLM_URL"), "", ""));
    snprintf(opts.llm_model, sizeof(opts.llm_model), "%s",
             first_nonempty(getenv("LLM_MODEL"), "gpt-4o-mini", ""));
    snprintf(opts.llm_api_key, sizeof(opts.llm_api_key), "%s",
             first_nonempty(getenv("LLM_API_KEY"), getenv("OPENAI_API_KEY"), ""));
    snprintf(opts.system_prompt, sizeof(opts.system_prompt), "%s", VOICE_DEFAULT_SYSTEM_PROMPT);
    opts.followup_seconds = 15.0;
    opts.json_out = true;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--host") == 0 && i + 1 < argc) {
            snprintf(opts.host, sizeof(opts.host), "%s", argv[++i]);
        } else if ((strcmp(arg, "--port") == 0 || strcmp(arg, "--http-port") == 0) && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p <= 0 || p > 65535) { fprintf(stderr, "face-voice: invalid --port\n"); return 2; }
            opts.http_port = (uint16_t)p;
        } else if (strcmp(arg, "--voice-port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p <= 0 || p > 65535) { fprintf(stderr, "face-voice: invalid --voice-port\n"); return 2; }
            opts.voice_port = (uint16_t)p;
        } else if (strcmp(arg, "--token") == 0 && i + 1 < argc) {
            snprintf(opts.token, sizeof(opts.token), "%s", argv[++i]);
        } else if (strcmp(arg, "--duplex") == 0) {
            opts.duplex = true;
        } else if (strcmp(arg, "--chat") == 0) {
            opts.chat = true;
        } else if (strcmp(arg, "--tts-test") == 0 && i + 1 < argc) {
            snprintf(opts.tts_test, sizeof(opts.tts_test), "%s", argv[++i]);
        } else if (strcmp(arg, "--soak-seconds") == 0 && i + 1 < argc) {
            const char *sv = argv[++i];
            char *ep = NULL;
            errno = 0;
            double v = strtod(sv, &ep);
            if (errno != 0 || ep == sv || *ep != '\0' || !isfinite(v) || v < 0.0 || v > 86400.0) {
                fprintf(stderr, "face-voice: invalid --soak-seconds '%s'\n", sv);
                return 2;
            }
            opts.soak_seconds = v;
        } else if (strcmp(arg, "--mic-ms") == 0 && i + 1 < argc) {
            opts.mic_ms = atoi(argv[++i]);
        } else if (strcmp(arg, "--stt") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "auto") != 0 && strcmp(v, "whisper-cli") != 0 &&
                strcmp(v, "http") != 0 && strcmp(v, "cmd") != 0) {
                fprintf(stderr, "face-voice: invalid --stt '%s'\n", v);
                return 2;
            }
            snprintf(opts.stt_backend, sizeof(opts.stt_backend), "%s", v);
        } else if ((strcmp(arg, "--stt-url") == 0 || strcmp(arg, "--whisper-url") == 0) && i + 1 < argc) {
            snprintf(opts.stt_url, sizeof(opts.stt_url), "%s", argv[++i]);
        } else if ((strcmp(arg, "--stt-model") == 0 || strcmp(arg, "--whisper-model") == 0) && i + 1 < argc) {
            snprintf(opts.stt_model, sizeof(opts.stt_model), "%s", argv[++i]);
        } else if ((strcmp(arg, "--stt-api-key") == 0 || strcmp(arg, "--whisper-key") == 0) && i + 1 < argc) {
            snprintf(opts.stt_api_key, sizeof(opts.stt_api_key), "%s", argv[++i]);
        } else if (strcmp(arg, "--stt-lang") == 0 && i + 1 < argc) {
            snprintf(opts.stt_lang, sizeof(opts.stt_lang), "%s", argv[++i]);
        } else if (strcmp(arg, "--asr-cmd") == 0 && i + 1 < argc) {
            snprintf(opts.asr_cmd, sizeof(opts.asr_cmd), "%s", argv[++i]);
        } else if (strcmp(arg, "--llm-url") == 0 && i + 1 < argc) {
            snprintf(opts.llm_url, sizeof(opts.llm_url), "%s", argv[++i]);
        } else if (strcmp(arg, "--llm-model") == 0 && i + 1 < argc) {
            snprintf(opts.llm_model, sizeof(opts.llm_model), "%s", argv[++i]);
        } else if ((strcmp(arg, "--llm-api-key") == 0 || strcmp(arg, "--llm-key") == 0) && i + 1 < argc) {
            snprintf(opts.llm_api_key, sizeof(opts.llm_api_key), "%s", argv[++i]);
        } else if (strcmp(arg, "--system-prompt") == 0 && i + 1 < argc) {
            snprintf(opts.system_prompt, sizeof(opts.system_prompt), "%s", argv[++i]);
        } else if (strcmp(arg, "--tts-cmd") == 0 && i + 1 < argc) {
            snprintf(opts.tts_cmd, sizeof(opts.tts_cmd), "%s", argv[++i]);
        } else if (strcmp(arg, "--voice") == 0 && i + 1 < argc) {
            snprintf(opts.voice_name, sizeof(opts.voice_name), "%s", argv[++i]);
        } else if (strcmp(arg, "--no-aec") == 0) {
            opts.no_aec = true;
        } else if (strcmp(arg, "--handler") == 0 && i + 1 < argc) {
            snprintf(opts.handler, sizeof(opts.handler), "%s", argv[++i]);
        } else if (strcmp(arg, "--echo-test") == 0) {
            opts.echo_test = true;
        } else if (strcmp(arg, "--wake-word") == 0 && i + 1 < argc) {
            snprintf(opts.wake_word, sizeof(opts.wake_word), "%s", argv[++i]);
        } else if (strcmp(arg, "--followup-seconds") == 0 && i + 1 < argc) {
            const char *sv = argv[++i];
            char *ep = NULL;
            errno = 0;
            double v = strtod(sv, &ep);
            if (errno != 0 || ep == sv || *ep != '\0' || !isfinite(v) || v < 0.0 || v > 86400.0) {
                fprintf(stderr, "face-voice: invalid --followup-seconds '%s'\n", sv);
                return 2;
            }
            opts.followup_seconds = v;
        } else if (strcmp(arg, "--tap-toggle") == 0) {
            opts.tap_toggle = true;
        } else if (strcmp(arg, "--once") == 0) {
            opts.once = true;
        } else if (strcmp(arg, "--dry-run") == 0) {
            opts.dry_run = true;
        } else if (strcmp(arg, "--json") == 0) {
            opts.json_out = true;
        } else {
            fprintf(stderr, "face-voice: unknown or incomplete option '%s'\n", arg);
            print_usage(stderr);
            return 2;
        }
    }

    if (opts.dry_run) return run_dry_run(&opts);
    if (opts.duplex) {
        if (opts.tts_test[0]) return run_duplex_tts_test(&opts);
        if (opts.chat) return run_duplex_chat(&opts);
        return run_duplex_soak(&opts);
    }
    return run_ptt_loop(&opts);
}
