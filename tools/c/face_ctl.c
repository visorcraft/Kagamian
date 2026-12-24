/*
 * face_ctl.c — Pure-C11 CLI client for Kagamian over TCP, WebSocket, and HTTP.
 *
 * Full CLI & protocol parity with tools/face_ctl.py across Milestones M1..M28.
 * Built on kag_client, kag_json, kag_net, kag_media, kag_dsp, and kag_fs.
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
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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
    (void)signal(SIGPIPE, SIG_IGN);
}

/* ---------- Utility Helpers ---------- */

static const char *env_first(const char *k1, const char *k2) {
    const char *v = getenv(k1);
    if (v && v[0]) return v;
    if (k2) {
        v = getenv(k2);
        if (v && v[0]) return v;
    }
    return NULL;
}

static bool str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool ends_with_ci(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t sl = strlen(s);
    size_t sufl = strlen(suffix);
    if (sl < sufl) return false;
    return str_eq_ci(s + (sl - sufl), suffix);
}

static bool parse_int_strict(const char *s, int *out) {
    if (!s || !s[0] || !out) return false;
    while (isspace((unsigned char)*s)) s++;
    if (!*s) return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s) return false;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0' || v < INT_MIN || v > INT_MAX) return false;
    *out = (int)v;
    return true;
}

static bool parse_port_strict(const char *s, uint16_t *out) {
    int v = 0;
    if (!parse_int_strict(s, &v) || v < 1 || v > 65535) return false;
    *out = (uint16_t)v;
    return true;
}

static bool parse_double_strict(const char *s, double *out) {
    if (!s || !s[0] || !out) return false;
    while (isspace((unsigned char)*s)) s++;
    if (!*s) return false;
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || !isfinite(v)) return false;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0') return false;
    *out = v;
    return true;
}

/* P2-04: Bounded seconds-to-milliseconds conversion preventing float-to-int UB. */
static bool seconds_to_ms_bounded(double sec, double min_s, double max_s, int *out_ms) {
    if (!out_ms || !isfinite(sec) || sec < min_s || sec > max_s) return false;
    double ms_d = sec * 1000.0;
    if (!isfinite(ms_d) || ms_d < 0.0 || ms_d > (double)(INT_MAX / 2)) return false;
    *out_ms = (int)llround(ms_d);
    return true;
}

static bool parse_on_off(const char *s, int *out) {
    if (!s || !out) return false;
    if (strcmp(s, "on") == 0) {
        *out = 1;
        return true;
    }
    if (strcmp(s, "off") == 0) {
        *out = 0;
        return true;
    }
    return false;
}

static bool is_choice(const char *s, const char *const *choices) {
    if (!s) return false;
    for (size_t i = 0; choices[i]; i++) {
        if (strcmp(s, choices[i]) == 0) return true;
    }
    return false;
}

/* Match --opt value OR --opt=value. Returns:
 *   1 if matched (and sets *val_out),
 *   0 if not matched,
 *  -1 if matched but missing value. */
static int match_opt_val(const char *opt, int *idx, int argc, char **argv,
                         const char **val_out) {
    const char *arg = argv[*idx];
    size_t olen = strlen(opt);
    if (strcmp(arg, opt) == 0) {
        if (*idx + 1 >= argc) return -1;
        (*idx)++;
        *val_out = argv[*idx];
        return 1;
    }
    if (strncmp(arg, opt, olen) == 0 && arg[olen] == '=') {
        *val_out = arg + olen + 1;
        return 1;
    }
    return 0;
}

static void print_json(const kag_json_t *v, bool pretty) {
    char *s = pretty ? kag_json_stringify_pretty(v, 2) : kag_json_stringify(v);
    if (s) {
        fputs(s, stdout);
        fputc('\n', stdout);
        fflush(stdout);
        free(s);
    }
}

static int print_err(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    kag_json_t *obj = kag_json_object();
    if (obj) {
        kag_json_obj_set_bool(obj, "ok", false);
        kag_json_obj_set_str(obj, "error", msg);
        print_json(obj, true);
        kag_json_free(obj);
    } else {
        fprintf(stderr, "error: %s\n", msg);
    }
    return 1;
}

static int finish_reply(kag_json_t *reply, const char *err, bool pretty) {
    if (!reply) {
        return print_err("%s", (err && err[0]) ? err : "request failed");
    }
    bool ok = kag_json_get_bool(reply, "ok", false);
    print_json(reply, pretty);
    kag_json_free(reply);
    return ok ? 0 : 1;
}

static bool dir_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void find_presets_dir(char *out, size_t cap) {
    const char *env_dir = getenv("KAGAMIAN_PRESETS_DIR");
    if (env_dir && dir_exists(env_dir)) {
        snprintf(out, cap, "%s", env_dir);
        return;
    }
    if (dir_exists("presets")) {
        snprintf(out, cap, "presets");
        return;
    }
    char exe[1024];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            static const char *rels[] = {
                "/../../presets",
                "/../../../presets",
                "/../presets",
                "/presets",
                NULL
            };
            for (int i = 0; rels[i]; i++) {
                char cand[1200];
                snprintf(cand, sizeof(cand), "%s%s", exe, rels[i]);
                if (dir_exists(cand)) {
                    size_t clen = strlen(cand);
                    if (clen < cap) {
                        memcpy(out, cand, clen + 1);
                        return;
                    }
                }
            }
        }
    }
    snprintf(out, cap, "presets");
}

/* ---------- Global CLI Configuration ---------- */

typedef enum {
    CLI_TRANS_AUTO = 0,
    CLI_TRANS_TCP  = 1,
    CLI_TRANS_WS   = 2,
    CLI_TRANS_HTTP = 3,
} cli_transport_mode_t;

typedef struct {
    const char          *host;
    uint16_t             tcp_port;
    uint16_t             http_port;
    const char          *token;
    int                  timeout_ms;
    cli_transport_mode_t trans_mode;
    bool                 json_flag;
} cli_opts_t;

static kag_transport_t effective_rpc_transport(const cli_opts_t *opts) {
    if (opts->trans_mode == CLI_TRANS_WS)   return KAG_TRANSPORT_WS;
    if (opts->trans_mode == CLI_TRANS_HTTP) return KAG_TRANSPORT_HTTP;
    return KAG_TRANSPORT_TCP;
}

static void print_usage(void) {
    puts(
        "usage: face-ctl [GLOBAL OPTIONS] <command> [ARGS...]\n"
        "\n"
        "Control Kagamian over TCP, WebSocket, or HTTP (pure C11, M1..M28).\n"
        "\n"
        "Global options:\n"
        "  --host HOST                 Hostname or IP (env: FACE_HOST, KAGAMIAN_HOST; default: kagamian.local)\n"
        "  --port, --tcp-port PORT     TCP JSON-RPC port (default: 5555)\n"
        "  --http-port PORT            HTTP / WebSocket port (default: 80)\n"
        "  --token TOKEN               Bearer auth token (env: FACE_TOKEN, KAGAMIAN_TOKEN)\n"
        "  --transport MODE            Transport: auto|tcp|ws|http (default: auto)\n"
        "  --ws                        Shortcut for --transport ws\n"
        "  --http                      Shortcut for --transport http\n"
        "  --tcp                       Shortcut for --transport tcp\n"
        "  --timeout SECONDS           Request timeout in seconds (default: 15.0)\n"
        "  --json                      Force JSON output\n"
        "  -h, --help                  Show this help and exit\n"
        "\n"
        "Commands:\n"
        "  ping | stats | state | info | faces | blink | restart | wifi | eth | stream-url\n"
        "  express <face> [--intensity F] [--ms N] [--chime]\n"
        "  mood <face> | look <x> <y> | talk <level> | poke [x] [y] | touch [wait|x y]\n"
        "  brightness <pct> | volume <pct> | sound [on|off] | tone [hz] [ms] | chime <face> | play <wav>\n"
        "  say <text> [--ms N] [--style bubble|banner|toast] [--face F] [--no-talk]\n"
        "  clear [all|media|text] | cleartext | clearmedia | media | stopspeak | stop-speak\n"
        "  preset list | preset load <name> [--no-persist]\n"
        "  pack [info|get|load|reset] [path] [--no-persist]\n"
        "  animate <name> [--loops N] | anims | stop-anim | stopanim\n"
        "  show <src> [--ms|--duration N] [--caption T] [--after-face F] [--after-ms N]\n"
        "             [--after-say T] [--no-dismiss] [--raw] [--max-frames N] [--fps N] [--quality N] [--pip]\n"
        "  snapshot | photo [--out PATH] | screenshot [--out PATH] | mirror [on|off]\n"
        "  mic [--ms N] [--out PATH] | speak [text] [--wav PATH] [--face F] [--style S] [--ms N] [--silent]\n"
        "  ptt [--ms N] [--out PATH] [--timeout S]\n"
        "  clock [--tz TZ] [--overlay on|off] [--night on|off] [--night-start H] [--night-end H] [--night-brightness B]\n"
        "  settings | timeout <sec|off> | sleep | wake | hud [on|off]\n"
        "  sd [status|mount|unmount|ls|save_snapshot|save_screenshot|delete|load_pack] [path]\n"
        "  auth [status | set <token> | clear]\n"
        "  ota --status | ota <firmware.bin> [--rollback-test] [--no-wait]\n"
        "  vision [status|on|off] [--no-eye-contact] | voice\n"
        "  activity <state> [--source S] [--priority N] [--ttl-ms N] [--detail T]\n"
        "  perform [--source S] [--priority N] [--ttl-ms N] [--face F] [--anim A] [--look X Y] [--detail T]\n"
        "  profile [name] | agent|agents [status|clear|release] [source]\n"
        "  prompt [title|status|clear] [--body T] [--button SPEC...] [--buttons-json J]\n"
        "         [--id PID] [--timeout-ms N] [--timeout S] [--wait] [--status] [--clear]\n"
        "  widget [status|clear|progress|checklist|metrics] [title] [--subtitle T] [--value N]\n"
        "         [--item SPEC...] [--items-json J] [--ttl-ms N] [--status] [--clear]\n"
        "  display | display-stream\n"
        "  mind [status|show|patch|clear|wait] [--mode mind|swarm] [--title T] [--node SPEC...]\n"
        "       [--nodes-json J] [--edge SPEC...] [--edges-json J] [--packet SPEC...] [--packets-json J]\n"
        "       [--patch] [--wait-node ID] [--wait-action A...] [--wait-timeout S]\n"
        "  canvas [status|show|clear|export|wait] [--mode draw|annotate] [--title T] [--clear-user]\n"
        "         [--clear-ai] [--ai-strokes-json J] [--callout SPEC...] [--callouts-json J] [--wait-timeout S]\n"
        "  desk-look [--title T] [--prompt P] [--wait] [--wait-timeout S]\n"
        "  synth [status|play|stop|<motif>] [--motif M] [--ambient A] [--duration-ms N]\n"
        "        [--note SPEC...] [--notes-json J]\n"
        "  sense [status] [--room-sync on|off] [--acoustic on|off] [--gestures on|off] [--auto-pause-on-palm on|off]\n"
        "  world [status|on|off] [--active on|off] [--idle-mode sleep|world] [--scene bangkok|garden|cosmos]\n"
        "  scrapbook [list|pin|show|clear|delete|download|img] [--title T] [--note N] [--source S]\n"
        "            [--mood M] [--index N] [--id ID] [--all] [--out PATH]\n"
        "  hw [status|config|servo|aura|env] [--config-json J] [--servo-enabled on|off] [--pan-gpio N]\n"
        "     [--tilt-gpio N] [--aura-enabled on|off] [--aura-gpio N] [--led-count N] [--env-enabled on|off]\n"
        "     [--i2c-sda N] [--i2c-scl N] [--pan F] [--tilt F] [--gesture G] [--track-eyes on|off]\n"
        "     [--mode M] [--color C] [--brightness N] [--mood-sync on|off]\n"
        "  launcher [status|open|close|launch <id>|page <n>|status-msg <text>|heartbeat [--name N]|register --id ID --label L [--kind host] [--icon sparkle] [--color #A855F7] [--badge B]|remove <id>]\n"
        "  events [--seconds S]\n"
        "  raw <payload>"
    );
}

/* Parse a global flag (excluding --timeout when allow_timeout=false so subcommands
 * like ptt/prompt can use --timeout for their own wait duration).
 * Returns: 1 consumed, 0 not a global flag, -1 error (already printed). */
static int try_parse_global_opt(cli_opts_t *opts, int *idx, int argc, char **argv,
                                bool allow_timeout) {
    const char *arg = argv[*idx];
    const char *val = NULL;
    int m;

    if ((m = match_opt_val("--host", idx, argc, argv, &val)) != 0) {
        if (m < 0) { print_err("--host requires a value"); return -1; }
        opts->host = val;
        return 1;
    }
    if ((m = match_opt_val("--tcp-port", idx, argc, argv, &val)) != 0 ||
        (m = match_opt_val("--port", idx, argc, argv, &val)) != 0) {
        if (m < 0) { print_err("--port/--tcp-port requires a value"); return -1; }
        if (!parse_port_strict(val, &opts->tcp_port)) {
            print_err("invalid TCP port: %s", val);
            return -1;
        }
        return 1;
    }
    if ((m = match_opt_val("--http-port", idx, argc, argv, &val)) != 0) {
        if (m < 0) { print_err("--http-port requires a value"); return -1; }
        if (!parse_port_strict(val, &opts->http_port)) {
            print_err("invalid HTTP port: %s", val);
            return -1;
        }
        return 1;
    }
    if ((m = match_opt_val("--token", idx, argc, argv, &val)) != 0) {
        if (m < 0) { print_err("--token requires a value"); return -1; }
        opts->token = val;
        return 1;
    }
    if ((m = match_opt_val("--transport", idx, argc, argv, &val)) != 0) {
        if (m < 0) { print_err("--transport requires a value"); return -1; }
        if (strcmp(val, "auto") == 0)      opts->trans_mode = CLI_TRANS_AUTO;
        else if (strcmp(val, "tcp") == 0)  opts->trans_mode = CLI_TRANS_TCP;
        else if (strcmp(val, "ws") == 0)   opts->trans_mode = CLI_TRANS_WS;
        else if (strcmp(val, "http") == 0) opts->trans_mode = CLI_TRANS_HTTP;
        else {
            print_err("invalid --transport '%s' (expected auto|tcp|ws|http)", val);
            return -1;
        }
        return 1;
    }
    if (strcmp(arg, "--ws") == 0) {
        opts->trans_mode = CLI_TRANS_WS;
        return 1;
    }
    if (strcmp(arg, "--http") == 0) {
        opts->trans_mode = CLI_TRANS_HTTP;
        return 1;
    }
    if (strcmp(arg, "--tcp") == 0) {
        opts->trans_mode = CLI_TRANS_TCP;
        return 1;
    }
    if (strcmp(arg, "--json") == 0) {
        opts->json_flag = true;
        return 1;
    }
    if (allow_timeout && (m = match_opt_val("--timeout", idx, argc, argv, &val)) != 0) {
        if (m < 0) { print_err("--timeout requires a value"); return -1; }
        double sec = 0.0;
        int ms = 0;
        if (!parse_double_strict(val, &sec) || !seconds_to_ms_bounded(sec, 0.001, 86400.0, &ms)) {
            print_err("invalid --timeout: %s", val);
            return -1;
        }
        opts->timeout_ms = ms;
        if (opts->timeout_ms < 100) opts->timeout_ms = 100;
        return 1;
    }
    return 0;
}

/* Convert raw base64 PCM16LE reply from cmd="mic" into a WAV file written atomically. */
static int save_mic_reply_wav(const kag_json_t *reply, const char *out_path,
                              size_t *pcm_bytes_out, char *err, size_t err_cap) {
    const char *b64 = kag_json_get_str(reply, "data", NULL);
    if (!b64) {
        snprintf(err, err_cap, "mic reply missing 'data' field");
        return -1;
    }
    uint8_t *pcm = NULL;
    size_t pcm_len = 0;
    if (kag_b64_decode(b64, strlen(b64), &pcm, &pcm_len) != 0) {
        snprintf(err, err_cap, "failed to decode base64 mic PCM");
        return -1;
    }
    int64_t rate = kag_json_get_int(reply, "rate", 44100);
    int64_t channels = kag_json_get_int(reply, "channels", 1);
    if (rate <= 0) rate = 44100;
    if (channels <= 0 || channels > 2) channels = 1;

    size_t n_samples = pcm_len / 2u;
    int16_t *samples = (int16_t *)malloc((n_samples > 0 ? n_samples : 1u) * sizeof(int16_t));
    if (!samples) {
        free(pcm);
        snprintf(err, err_cap, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < n_samples; i++) {
        uint16_t u = (uint16_t)((uint16_t)pcm[i * 2u] | ((uint16_t)pcm[i * 2u + 1u] << 8));
        samples[i] = (int16_t)u;
    }
    free(pcm);

    uint8_t *wav = NULL;
    size_t wav_len = 0;
    if (kag_wav_build_pcm16(samples, n_samples, (uint32_t)rate, (uint16_t)channels,
                            &wav, &wav_len) != 0) {
        free(samples);
        snprintf(err, err_cap, "failed to encode WAV header");
        return -1;
    }
    free(samples);

    int rc = kag_write_file_atomic(out_path, wav, wav_len, true, err, err_cap);
    free(wav);
    if (rc != 0) return -1;
    if (pcm_bytes_out) *pcm_bytes_out = n_samples * 2u;
    return 0;
}

static kag_json_t *parse_json_arg(const char *s, const char *flag_name, bool expect_array) {
    char *jerr = NULL;
    kag_json_t *v = kag_json_parse_str(s, &jerr);
    if (!v) {
        print_err("invalid JSON for %s: %s", flag_name, jerr ? jerr : "parse error");
        free(jerr);
        return NULL;
    }
    free(jerr);
    if (expect_array && !kag_json_is_array(v)) {
        kag_json_free(v);
        print_err("%s must be a JSON array", flag_name);
        return NULL;
    }
    if (!expect_array && !kag_json_is_object(v)) {
        kag_json_free(v);
        print_err("%s must be a JSON object", flag_name);
        return NULL;
    }
    return v;
}

/* ---------- Subcommand Handlers ---------- */

static int cmd_simple(kag_client_t *cli, const cli_opts_t *opts, const char *cmd_name,
                      int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: face-ctl %s\n", cmd_name);
            return 0;
        }
        return print_err("unexpected argument for %s: %s", cmd_name, argv[i]);
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_simple_cmd(cli, cmd_name, effective_rpc_transport(opts),
                                            err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_info(kag_client_t *cli, int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl info");
            return 0;
        }
        return print_err("unexpected argument for info: %s", argv[i]);
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_http_info(cli, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_wifi(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl wifi [status]");
            return 0;
        }
        if (strcmp(argv[i], "status") == 0) continue;
        return print_err("unexpected argument for wifi: %s", argv[i]);
    }
    char err[256] = {0};
    kag_json_t *res = (opts->trans_mode == CLI_TRANS_TCP || opts->trans_mode == CLI_TRANS_WS)
        ? kag_client_simple_cmd(cli, "stats", effective_rpc_transport(opts), err, sizeof(err))
        : kag_client_http_info(cli, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_express(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *face = NULL;
    double intensity = 1.0;
    int ms = 0;
    bool chime = false;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl express <face> [--intensity 1.0] [--ms 0] [--chime]");
            return 0;
        }
        if ((m = match_opt_val("--intensity", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_double_strict(val, &intensity)) return print_err("invalid --intensity");
        } else if ((m = match_opt_val("--ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ms)) return print_err("invalid --ms");
        } else if (strcmp(argv[i], "--chime") == 0) {
            chime = true;
        } else if (argv[i][0] == '-') {
            return print_err("unknown express option: %s", argv[i]);
        } else if (!face) {
            face = argv[i];
        } else {
            return print_err("unexpected argument for express: %s", argv[i]);
        }
    }
    if (!face) return print_err("express requires a face name");

    char err[256] = {0};
    kag_json_t *res = kag_client_express(cli, face, intensity, ms, chime,
                                         effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_mood(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl mood <face>");
        return 0;
    }
    if (argc != 1) return print_err("mood requires exactly one face name");
    char err[256] = {0};
    kag_json_t *res = kag_client_mood(cli, argv[0], effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_look(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl look <x> <y>");
        return 0;
    }
    if (argc != 2) return print_err("look requires x and y coordinates");
    double x = 0.0, y = 0.0;
    if (!parse_double_strict(argv[0], &x) || !parse_double_strict(argv[1], &y)) {
        return print_err("look requires numeric x and y");
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_look(cli, x, y, effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_talk(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl talk <level>");
        return 0;
    }
    if (argc != 1) return print_err("talk requires level (0..1)");
    double level = 0.0;
    if (!parse_double_strict(argv[0], &level)) return print_err("invalid talk level");
    char err[256] = {0};
    kag_json_t *res = kag_client_talk(cli, level, effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_poke_or_touch(kag_client_t *cli, const cli_opts_t *opts, bool is_touch,
                             int argc, char **argv) {
    if (argc >= 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts(is_touch
             ? "usage: face-ctl touch [x [y]] | touch wait [--event any|touch|touch_hold|touch_up] [--timeout 15]"
             : "usage: face-ctl poke [x=512] [y=300]");
        return 0;
    }
    if (is_touch && argc >= 1 && strcmp(argv[0], "wait") == 0) {
        const char *ev_mode = "any";
        double timeout_s = 15.0;
        for (int i = 1; i < argc; i++) {
            const char *val = NULL;
            int m;
            if ((m = match_opt_val("--event", &i, argc, argv, &val)) != 0) {
                if (m < 0) return print_err("--event requires a value");
                static const char *const evs[] = {"any", "touch", "touch_hold", "touch_up", NULL};
                if (!is_choice(val, evs)) return print_err("invalid --event: %s", val);
                ev_mode = val;
            } else if ((m = match_opt_val("--timeout", &i, argc, argv, &val)) != 0) {
                int tmp_ms = 0;
                if (m < 0 || !parse_double_strict(val, &timeout_s) ||
                    !seconds_to_ms_bounded(timeout_s, 0.001, 86400.0, &tmp_ms)) {
                    return print_err("invalid --timeout");
                }
            } else {
                return print_err("unknown touch wait option: %s", argv[i]);
            }
        }
        int timeout_ms = 0;
        if (!seconds_to_ms_bounded(timeout_s, 0.001, 86400.0, &timeout_ms)) {
            return print_err("invalid --timeout");
        }
        char err[256] = {0};
        const char *single[1] = { ev_mode };
        kag_json_t *ev = kag_client_wait_touch_event(
            cli, strcmp(ev_mode, "any") == 0 ? NULL : single,
            strcmp(ev_mode, "any") == 0 ? 0 : 1,
            timeout_ms, err, sizeof(err));
        if (!ev) {
            if (err[0]) return print_err("%s", err);
            kag_json_t *out = kag_json_object();
            kag_json_obj_set_bool(out, "ok", false);
            kag_json_obj_set_bool(out, "timeout", true);
            print_json(out, true);
            kag_json_free(out);
            return 1;
        }
        kag_json_t *out = kag_json_object();
        kag_json_obj_set_bool(out, "ok", true);
        kag_json_obj_set(out, "touch", ev);
        print_json(out, true);
        kag_json_free(out);
        return 0;
    }

    int x = 512, y = 300;
    if (argc >= 1 && !parse_int_strict(argv[0], &x)) return print_err("invalid x coordinate");
    if (argc >= 2 && !parse_int_strict(argv[1], &y)) return print_err("invalid y coordinate");
    if (argc > 2) return print_err("too many arguments for %s", is_touch ? "touch" : "poke");

    char err[256] = {0};
    kag_json_t *res = kag_client_poke(cli, x, y, effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_brightness(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl brightness <percent>");
        return 0;
    }
    int pct = 0;
    if (argc != 1 || !parse_int_strict(argv[0], &pct)) {
        return print_err("brightness requires an integer percent");
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_brightness(cli, pct, effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_volume(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl volume <percent>");
        return 0;
    }
    int pct = 0;
    if (argc != 1 || !parse_int_strict(argv[0], &pct)) {
        return print_err("volume requires an integer percent");
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_volume(cli, pct, effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_sound(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    int enabled_opt = -1;
    if (argc == 1) {
        if (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0) {
            puts("usage: face-ctl sound [on|off]");
            return 0;
        }
        if (!parse_on_off(argv[0], &enabled_opt)) {
            return print_err("sound mode must be 'on' or 'off'");
        }
    } else if (argc > 1) {
        return print_err("too many arguments for sound");
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_sound(cli, enabled_opt, effective_rpc_transport(opts),
                                       err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_chime(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl chime <face>");
        return 0;
    }
    if (argc != 1) return print_err("chime requires a face name");
    char err[256] = {0};
    kag_json_t *res = kag_client_chime(cli, argv[0], effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_tone(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl tone [hz=440] [ms=300]");
        return 0;
    }
    int hz = 440, ms = 300;
    if (argc >= 1 && !parse_int_strict(argv[0], &hz)) return print_err("invalid tone hz");
    if (argc >= 2 && !parse_int_strict(argv[1], &ms)) return print_err("invalid tone ms");
    if (argc > 2) return print_err("too many arguments for tone");
    char err[256] = {0};
    kag_json_t *res = kag_client_tone(cli, hz, ms, effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_play(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl play <wav_path>");
        return 0;
    }
    if (argc != 1) return print_err("play requires a WAV file path");
    uint8_t *wav = NULL;
    size_t wav_len = 0;
    char err[256] = {0};
    if (kag_read_file(argv[0], &wav, &wav_len, KAG_SPEAK_MAX_BYTES, err, sizeof(err)) != 0) {
        return print_err("%s", err);
    }
    kag_json_t *res = kag_client_play_wav_bytes(cli, wav, wav_len,
                                                effective_rpc_transport(opts), err, sizeof(err));
    free(wav);
    return finish_reply(res, err, false);
}

static int cmd_say(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *text = NULL;
    int ms = 5000;
    const char *style = "bubble";
    const char *face = NULL;
    bool talk = true;
    static const char *const styles[] = {"bubble", "banner", "toast", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl say <text> [--ms 5000] [--style bubble|banner|toast] [--face NAME] [--no-talk]");
            return 0;
        }
        if ((m = match_opt_val("--ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ms)) return print_err("invalid --ms");
        } else if ((m = match_opt_val("--style", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, styles)) return print_err("invalid --style (bubble|banner|toast)");
            style = val;
        } else if ((m = match_opt_val("--face", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--face requires a value");
            face = val;
        } else if (strcmp(argv[i], "--no-talk") == 0) {
            talk = false;
        } else if (strcmp(argv[i], "--") == 0) {
            if (i + 1 < argc && !text) {
                text = argv[++i];
            } else {
                return print_err("unexpected '--' in say");
            }
        } else if (argv[i][0] == '-') {
            return print_err("unknown say option: %s", argv[i]);
        } else if (!text) {
            text = argv[i];
        } else {
            return print_err("unexpected argument for say: %s", argv[i]);
        }
    }
    if (!text) return print_err("say requires text");

    char err[256] = {0};
    kag_json_t *res = kag_client_say(cli, text, ms, style, face, talk,
                                     effective_rpc_transport(opts), err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_clear(kag_client_t *cli, const cli_opts_t *opts, const char *forced_target,
                     int argc, char **argv) {
    const char *target = forced_target ? forced_target : "all";
    if (!forced_target) {
        if (argc == 1) {
            if (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0) {
                puts("usage: face-ctl clear [all|media|text]");
                return 0;
            }
            static const char *const targets[] = {"all", "media", "text", NULL};
            if (!is_choice(argv[0], targets)) return print_err("invalid clear target: %s", argv[0]);
            target = argv[0];
        } else if (argc > 1) {
            return print_err("too many arguments for clear");
        }
    } else if (argc > 0) {
        if (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0) {
            printf("usage: face-ctl clear%s\n", forced_target);
            return 0;
        }
        return print_err("unexpected argument: %s", argv[0]);
    }

    char err[256] = {0};
    if (forced_target) {
        kag_json_t *res = (strcmp(forced_target, "media") == 0)
            ? kag_client_clear_media(cli, err, sizeof(err))
            : kag_client_clear_text(cli, effective_rpc_transport(opts), err, sizeof(err));
        return finish_reply(res, err, false);
    }

    kag_json_t *out = kag_json_object();
    if (strcmp(target, "all") == 0 || strcmp(target, "media") == 0) {
        kag_json_t *m = kag_client_clear_media(cli, err, sizeof(err));
        if (!m) {
            kag_json_free(out);
            return print_err("%s", err[0] ? err : "clear_media failed");
        }
        kag_json_obj_set(out, "media", m);
    }
    if (strcmp(target, "all") == 0 || strcmp(target, "text") == 0) {
        kag_json_t *t = kag_client_clear_text(cli, effective_rpc_transport(opts), err, sizeof(err));
        if (!t) {
            kag_json_free(out);
            return print_err("%s", err[0] ? err : "clear_text failed");
        }
        kag_json_obj_set(out, "text", t);
    }
    print_json(out, false);
    kag_json_free(out);
    return 0;
}

static int cmd_stopspeak(kag_client_t *cli, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl stop-speak");
        return 0;
    }
    if (argc > 0) return print_err("unexpected argument for stop-speak: %s", argv[0]);
    char err[256] = {0};
    kag_json_t *res = kag_client_speak_stop(cli, err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_preset(kag_client_t *cli, int argc, char **argv) {
    if (argc < 1 || strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0) {
        puts("usage: face-ctl preset list | face-ctl preset load <name> [--no-persist]");
        return (argc < 1) ? 1 : 0;
    }
    char presets_dir[1024];
    find_presets_dir(presets_dir, sizeof(presets_dir));
    char err[256] = {0};

    if (strcmp(argv[0], "list") == 0) {
        if (argc > 1) return print_err("unexpected argument for preset list: %s", argv[1]);
        kag_json_t *list = kag_client_list_presets(presets_dir, err, sizeof(err));
        if (!list) return print_err("%s", err[0] ? err : "failed listing presets");
        print_json(list, true);
        kag_json_free(list);
        return 0;
    }
    if (strcmp(argv[0], "load") == 0) {
        const char *name = NULL;
        bool persist = true;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--no-persist") == 0) persist = false;
            else if (argv[i][0] == '-') return print_err("unknown preset load option: %s", argv[i]);
            else if (!name) name = argv[i];
            else return print_err("unexpected argument: %s", argv[i]);
        }
        if (!name) return print_err("preset load requires a preset name");
        kag_json_t *res = kag_client_load_preset(cli, presets_dir, name, persist, err, sizeof(err));
        return finish_reply(res, err, true);
    }
    return print_err("unknown preset subcommand '%s' (expected list|load)", argv[0]);
}

static int cmd_pack(kag_client_t *cli, int argc, char **argv) {
    const char *action = "info";
    const char *path = NULL;
    bool persist = true;
    int pos = 0;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl pack [info|get|load|reset] [path] [--no-persist]");
            return 0;
        }
        if (strcmp(argv[i], "--no-persist") == 0) {
            persist = false;
        } else if (argv[i][0] == '-') {
            return print_err("unknown pack option: %s", argv[i]);
        } else if (pos == 0) {
            static const char *const acts[] = {"info", "get", "load", "reset", NULL};
            if (!is_choice(argv[i], acts)) return print_err("invalid pack action: %s", argv[i]);
            action = argv[i];
            pos++;
        } else if (pos == 1) {
            path = argv[i];
            pos++;
        } else {
            return print_err("unexpected argument for pack: %s", argv[i]);
        }
    }

    char err[256] = {0};
    kag_json_t *res = NULL;
    if (strcmp(action, "reset") == 0) {
        res = kag_client_reset_pack(cli, err, sizeof(err));
    } else if (strcmp(action, "load") == 0) {
        if (!path || !path[0]) return print_err("pack load requires a JSON file path");
        res = kag_client_load_pack_file(cli, path, persist, err, sizeof(err));
    } else {
        res = kag_client_get_pack(cli, err, sizeof(err));
    }
    return finish_reply(res, err, true);
}

static int cmd_animate(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *name = NULL;
    int loops = -1;
    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl animate <name> [--loops -1]");
            return 0;
        }
        if ((m = match_opt_val("--loops", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &loops)) return print_err("invalid --loops");
        } else if (argv[i][0] == '-') {
            return print_err("unknown animate option: %s", argv[i]);
        } else if (!name) {
            name = argv[i];
        } else {
            return print_err("unexpected argument for animate: %s", argv[i]);
        }
    }
    if (!name) return print_err("animate requires an animation name");
    char err[256] = {0};
    kag_json_t *res = kag_client_animate(cli, name, loops, effective_rpc_transport(opts),
                                         err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_show(kag_client_t *cli, int argc, char **argv) {
    const char *source = NULL;
    int ms = 5000;
    const char *caption = "";
    const char *after_face = "";
    int after_ms = 3500;
    const char *after_say = "";
    bool dismiss_on_touch = true;
    bool raw = false;
    int max_frames = 48;
    int fps = 12;
    int quality = 78;
    int max_w = 512;
    int max_h = 300;
    bool pip = false;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl show <source> [--ms|--duration 5000] [--caption T] [--after-face F] [--after-ms 3500] [--after-say T] [--no-dismiss] [--raw] [--max-frames 48] [--fps 12] [--quality 78] [--pip]");
            return 0;
        }
        if ((m = match_opt_val("--ms", &i, argc, argv, &val)) != 0 ||
            (m = match_opt_val("--duration", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ms)) return print_err("invalid --ms/--duration");
        } else if ((m = match_opt_val("--caption", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--caption requires a value");
            caption = val;
        } else if ((m = match_opt_val("--after-face", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--after-face requires a value");
            after_face = val;
        } else if ((m = match_opt_val("--after-ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &after_ms)) return print_err("invalid --after-ms");
        } else if ((m = match_opt_val("--after-say", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--after-say requires a value");
            after_say = val;
        } else if (strcmp(argv[i], "--no-dismiss") == 0) {
            dismiss_on_touch = false;
        } else if (strcmp(argv[i], "--raw") == 0) {
            raw = true;
        } else if ((m = match_opt_val("--max-frames", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &max_frames)) return print_err("invalid --max-frames");
        } else if ((m = match_opt_val("--fps", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &fps)) return print_err("invalid --fps");
        } else if ((m = match_opt_val("--quality", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &quality)) return print_err("invalid --quality");
        } else if ((m = match_opt_val("--max-w", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &max_w)) return print_err("invalid --max-w");
        } else if ((m = match_opt_val("--max-h", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &max_h)) return print_err("invalid --max-h");
        } else if (strcmp(argv[i], "--pip") == 0) {
            pip = true;
        } else if (argv[i][0] == '-') {
            return print_err("unknown show option: %s", argv[i]);
        } else if (!source) {
            source = argv[i];
        } else {
            return print_err("unexpected argument for show: %s", argv[i]);
        }
    }
    if (!source) return print_err("show requires a source path or URL");

    char err[256] = {0};
    kag_json_t *res = kag_client_show_media(
        cli, source, ms, caption, after_face, after_ms, after_say,
        dismiss_on_touch, raw, max_w, max_h, max_frames, fps, quality, pip,
        err, sizeof(err));
    return finish_reply(res, err, false);
}

static int cmd_capture_jpeg(kag_client_t *cli, bool is_screen, int argc, char **argv) {
    const char *out_path = is_screen ? "/tmp/face-wifi-screen.jpg" : "/tmp/face-wifi-photo.jpg";
    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: face-ctl %s [--out %s]\n",
                   is_screen ? "screenshot" : "snapshot", out_path);
            return 0;
        }
        if ((m = match_opt_val("--out", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--out requires a path");
            out_path = val;
        } else {
            return print_err("unknown option: %s", argv[i]);
        }
    }

    uint8_t *data = NULL;
    size_t len = 0;
    char err[256] = {0};
    int rc = is_screen
        ? kag_client_screenshot_jpeg(cli, &data, &len, err, sizeof(err))
        : kag_client_snapshot_jpeg(cli, &data, &len, err, sizeof(err));
    if (rc != 0) return print_err("%s", err[0] ? err : "capture failed");

    if (kag_write_file_atomic(out_path, data, len, true, err, sizeof(err)) != 0) {
        free(data);
        return print_err("%s", err[0] ? err : "atomic write failed");
    }
    free(data);

    kag_json_t *out = kag_json_object();
    kag_json_obj_set_bool(out, "ok", true);
    kag_json_obj_set_str(out, "path", out_path);
    kag_json_obj_set_int(out, "bytes", (int64_t)len);
    print_json(out, false);
    kag_json_free(out);
    return 0;
}

static int cmd_mirror(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    int enabled_opt = -1;
    if (argc == 1) {
        if (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0) {
            puts("usage: face-ctl mirror [on|off]");
            return 0;
        }
        if (!parse_on_off(argv[0], &enabled_opt)) {
            return print_err("mirror mode must be 'on' or 'off'");
        }
    } else if (argc > 1) {
        return print_err("too many arguments for mirror");
    }
    kag_transport_t tr = (opts->trans_mode == CLI_TRANS_WS)
        ? KAG_TRANSPORT_WS
        : ((opts->trans_mode == CLI_TRANS_TCP) ? KAG_TRANSPORT_TCP : KAG_TRANSPORT_HTTP);
    char err[256] = {0};
    kag_json_t *res = kag_client_mirror(cli, enabled_opt, tr, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_stream_url(const kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl stream-url");
        return 0;
    }
    if (argc > 0) return print_err("unexpected argument for stream-url: %s", argv[0]);
    char url[512];
    if (kag_client_stream_url(cli, url, sizeof(url)) != 0) {
        return print_err("failed to build stream URL");
    }
    if (opts->json_flag) {
        kag_json_t *out = kag_json_object();
        kag_json_obj_set_bool(out, "ok", true);
        kag_json_obj_set_str(out, "url", url);
        print_json(out, false);
        kag_json_free(out);
    } else {
        puts(url);
        fflush(stdout);
    }
    return 0;
}

static int cmd_mic(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    int ms = 500;
    const char *out_path = "/tmp/face-wifi-mic.wav";
    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl mic [--ms 500] [--out /tmp/face-wifi-mic.wav]");
            return 0;
        }
        if ((m = match_opt_val("--ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ms)) return print_err("invalid --ms");
        } else if ((m = match_opt_val("--out", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--out requires a path");
            out_path = val;
        } else {
            return print_err("unknown mic option: %s", argv[i]);
        }
    }

    char err[256] = {0};
    kag_json_t *reply = kag_client_mic_record(cli, ms, effective_rpc_transport(opts),
                                              err, sizeof(err));
    if (!reply) return print_err("%s", err[0] ? err : "mic record failed");
    if (!kag_json_get_bool(reply, "ok", false)) {
        print_json(reply, false);
        kag_json_free(reply);
        return 1;
    }

    size_t pcm_bytes = 0;
    if (save_mic_reply_wav(reply, out_path, &pcm_bytes, err, sizeof(err)) != 0) {
        kag_json_free(reply);
        return print_err("%s", err);
    }
    kag_json_obj_del(reply, "data");
    kag_json_obj_set_str(reply, "path", out_path);
    kag_json_obj_set_int(reply, "wav_pcm_bytes", (int64_t)pcm_bytes);
    print_json(reply, false);
    kag_json_free(reply);
    return 0;
}

static int cmd_speak(kag_client_t *cli, int argc, char **argv) {
    const char *text = "";
    const char *wav_path = "";
    const char *face = "";
    const char *style = "bubble";
    int ms = 5000;
    bool silent = false;
    static const char *const styles[] = {"bubble", "banner", "toast", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl speak [text] [--wav PATH] [--face F] [--style bubble|banner|toast] [--ms 5000] [--silent]");
            return 0;
        }
        if ((m = match_opt_val("--wav", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--wav requires a path");
            wav_path = val;
        } else if ((m = match_opt_val("--face", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--face requires a value");
            face = val;
        } else if ((m = match_opt_val("--style", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, styles)) return print_err("invalid --style");
            style = val;
        } else if ((m = match_opt_val("--ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ms)) return print_err("invalid --ms");
        } else if (strcmp(argv[i], "--silent") == 0) {
            silent = true;
        } else if (argv[i][0] == '-') {
            return print_err("unknown speak option: %s", argv[i]);
        } else if (!text[0]) {
            text = argv[i];
        } else {
            return print_err("unexpected argument for speak: %s", argv[i]);
        }
    }

    char err[256] = {0};
    kag_json_t *res = NULL;
    if (wav_path[0]) {
        uint8_t *wav = NULL;
        size_t wav_len = 0;
        if (kag_read_file(wav_path, &wav, &wav_len, KAG_SPEAK_MAX_BYTES, err, sizeof(err)) != 0) {
            return print_err("%s", err);
        }
        res = kag_client_speak_wav(cli, wav, wav_len, text, face, style, ms, false, err, sizeof(err));
        free(wav);
    } else {
        res = kag_client_speak_tts(cli, text, face, style, ms, silent, err, sizeof(err));
    }
    return finish_reply(res, err, false);
}

static int cmd_ptt(kag_client_t *cli, int argc, char **argv) {
    int ms = 2500;
    const char *out_path = "/tmp/face-ptt.wav";
    double timeout_s = 30.0;
    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl ptt [--ms 2500] [--out /tmp/face-ptt.wav] [--timeout 30.0]");
            return 0;
        }
        if ((m = match_opt_val("--ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ms)) return print_err("invalid --ms");
        } else if ((m = match_opt_val("--out", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--out requires a path");
            out_path = val;
        } else if ((m = match_opt_val("--timeout", &i, argc, argv, &val)) != 0) {
            int tmp_ms = 0;
            if (m < 0 || !parse_double_strict(val, &timeout_s) ||
                !seconds_to_ms_bounded(timeout_s, 0.001, 86400.0, &tmp_ms)) {
                return print_err("invalid --timeout");
            }
        } else {
            return print_err("unknown ptt option: %s", argv[i]);
        }
    }
    int ptt_timeout_ms = 0;
    if (!seconds_to_ms_bounded(timeout_s, 0.001, 86400.0, &ptt_timeout_ms)) {
        return print_err("invalid --timeout");
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_listen_ptt(cli, ms, out_path, ptt_timeout_ms,
                                            err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_clock(kag_client_t *cli, int argc, char **argv) {
    const char *tz = NULL;
    int overlay_opt = -1;
    int night_opt = -1;
    int night_start = -1;
    int night_end = -1;
    int night_bright = -1;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl clock [--tz TZ] [--overlay on|off] [--night on|off] [--night-start H] [--night-end H] [--night-brightness B]");
            return 0;
        }
        if ((m = match_opt_val("--tz", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--tz requires a value");
            tz = val;
        } else if ((m = match_opt_val("--overlay", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &overlay_opt)) return print_err("--overlay must be on|off");
        } else if ((m = match_opt_val("--night", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &night_opt)) return print_err("--night must be on|off");
        } else if ((m = match_opt_val("--night-start", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &night_start) || night_start < 0 || night_start > 23) {
                return print_err("invalid --night-start (0..23)");
            }
        } else if ((m = match_opt_val("--night-end", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &night_end) || night_end < 0 || night_end > 23) {
                return print_err("invalid --night-end (0..23)");
            }
        } else if ((m = match_opt_val("--night-brightness", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &night_bright) || night_bright < 0 || night_bright > 100) {
                return print_err("invalid --night-brightness (0..100)");
            }
        } else {
            return print_err("unknown clock option: %s", argv[i]);
        }
    }

    char err[256] = {0};
    bool has_set = (tz != NULL) || overlay_opt >= 0 || night_opt >= 0 ||
                   night_start >= 0 || night_end >= 0 || night_bright >= 0;
    kag_json_t *res = has_set
        ? kag_client_clock_set(cli, tz, overlay_opt, night_opt, night_start, night_end,
                               night_bright, err, sizeof(err))
        : kag_client_clock_get(cli, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_settings(kag_client_t *cli, int argc, char **argv) {
    kag_settings_req_t req;
    memset(&req, 0, sizeof(req));
    bool has_set = false;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl settings [--brightness N] [--volume N] [--sound on|off] [--timeout-s N] [--hud on|off]");
            return 0;
        }
        if ((m = match_opt_val("--brightness", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &req.brightness)) return print_err("invalid --brightness");
            req.has_brightness = true; has_set = true;
        } else if ((m = match_opt_val("--volume", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &req.volume)) return print_err("invalid --volume");
            req.has_volume = true; has_set = true;
        } else if ((m = match_opt_val("--sound", &i, argc, argv, &val)) != 0) {
            int bv = 0;
            if (m < 0 || !parse_on_off(val, &bv)) return print_err("--sound must be on|off");
            req.has_sound = true; req.sound = (bv != 0); has_set = true;
        } else if ((m = match_opt_val("--timeout-s", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &req.timeout_s)) return print_err("invalid --timeout-s");
            req.has_timeout_s = true; has_set = true;
        } else if ((m = match_opt_val("--hud", &i, argc, argv, &val)) != 0) {
            int bv = 0;
            if (m < 0 || !parse_on_off(val, &bv)) return print_err("--hud must be on|off");
            req.has_hud = true; req.hud = (bv != 0); has_set = true;
        } else {
            return print_err("unknown settings option: %s", argv[i]);
        }
    }

    char err[256] = {0};
    kag_json_t *res = has_set
        ? kag_client_settings_set(cli, &req, err, sizeof(err))
        : kag_client_settings_get(cli, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_timeout(kag_client_t *cli, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl timeout <seconds|off>");
        return 0;
    }
    if (argc != 1) return print_err("timeout requires seconds (e.g. 300) or 'off'");
    int sec = 0;
    if (str_eq_ci(argv[0], "off") || str_eq_ci(argv[0], "none") || strcmp(argv[0], "0") == 0) {
        sec = 0;
    } else if (!parse_int_strict(argv[0], &sec) || sec < 0) {
        return print_err("invalid timeout value: %s", argv[0]);
    }
    kag_settings_req_t req;
    memset(&req, 0, sizeof(req));
    req.has_timeout_s = true;
    req.timeout_s = sec;
    char err[256] = {0};
    kag_json_t *res = kag_client_settings_set(cli, &req, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_sleep_wake_hud(kag_client_t *cli, const char *which, int argc, char **argv) {
    kag_settings_req_t req;
    memset(&req, 0, sizeof(req));
    if (strcmp(which, "hud") == 0) {
        int bv = 1;
        if (argc == 1) {
            if (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0) {
                puts("usage: face-ctl hud [on|off]");
                return 0;
            }
            if (!parse_on_off(argv[0], &bv)) return print_err("hud mode must be on|off");
        } else if (argc > 1) {
            return print_err("too many arguments for hud");
        }
        req.has_hud = true;
        req.hud = (bv != 0);
    } else {
        if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
            printf("usage: face-ctl %s\n", which);
            return 0;
        }
        if (argc > 0) return print_err("unexpected argument for %s: %s", which, argv[0]);
        if (strcmp(which, "sleep") == 0) {
            req.has_sleep = true;
            req.sleep_now = true;
        } else {
            req.has_wake = true;
            req.wake_now = true;
        }
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_settings_set(cli, &req, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_sd(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *action = "status";
    const char *path = "";
    static const char *const acts[] = {
        "status", "mount", "unmount", "ls", "save_snapshot",
        "save_screenshot", "delete", "load_pack", NULL
    };
    if (argc >= 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl sd [status|mount|unmount|ls|save_snapshot|save_screenshot|delete|load_pack] [path]");
        return 0;
    }
    if (argc >= 1) {
        if (!is_choice(argv[0], acts)) return print_err("invalid sd action: %s", argv[0]);
        action = argv[0];
    }
    if (argc >= 2) path = argv[1];
    if (argc > 2) return print_err("too many arguments for sd");

    char err[256] = {0};
    kag_json_t *res = kag_client_sd(cli, action, path, effective_rpc_transport(opts),
                                    err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_auth(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc >= 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl auth [status | set <token> | clear]");
        return 0;
    }
    char err[256] = {0};
    if (argc == 0 || strcmp(argv[0], "status") == 0) {
        if (argc > 1) return print_err("unexpected argument for auth status: %s", argv[1]);
        kag_json_t *res = kag_client_simple_cmd(cli, "auth", effective_rpc_transport(opts),
                                                err, sizeof(err));
        return finish_reply(res, err, true);
    }
    if (strcmp(argv[0], "clear") == 0) {
        if (argc > 1) return print_err("unexpected argument for auth clear: %s", argv[1]);
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "token", "");
        kag_json_t *res = kag_client_http_json(cli, "POST", "/api/auth", body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    if (strcmp(argv[0], "set") == 0) {
        if (argc != 2 || !argv[1][0]) return print_err("auth set requires a non-empty token");
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "token", argv[1]);
        kag_json_t *res = kag_client_http_json(cli, "POST", "/api/auth", body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    return print_err("unknown auth action '%s' (expected status|set|clear)", argv[0]);
}

/* SAFETY: NEVER silently flash if invoked with bare 'ota'. Require either --status
 * OR an explicit .bin firmware file path. */
static int cmd_ota(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    bool status_only = false;
    bool rollback_test = false;
    bool no_wait = false;
    const char *bin_path = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl ota --status | face-ctl ota <firmware.bin> [--rollback-test] [--no-wait]");
            return 0;
        }
        if (strcmp(argv[i], "--status") == 0) {
            status_only = true;
        } else if (strcmp(argv[i], "--rollback-test") == 0) {
            rollback_test = true;
        } else if (strcmp(argv[i], "--no-wait") == 0) {
            no_wait = true;
        } else if (argv[i][0] == '-') {
            return print_err("unknown ota option: %s", argv[i]);
        } else if (!bin_path) {
            bin_path = argv[i];
        } else {
            return print_err("unexpected argument for ota: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (status_only) {
        if (bin_path) {
            return print_err("cannot specify both --status and a firmware binary path");
        }
        kag_json_t *res = kag_client_simple_cmd(cli, "ota", effective_rpc_transport(opts),
                                                err, sizeof(err));
        return finish_reply(res, err, true);
    }

    if (!bin_path || !bin_path[0]) {
        return print_err("ota requires --status or an explicit .bin firmware path (refusing to flash implicitly)");
    }
    if (!ends_with_ci(bin_path, ".bin")) {
        return print_err("ota firmware path must end with .bin: %s", bin_path);
    }

    kag_json_t *res = kag_client_upload_ota(cli, bin_path, rollback_test,
                                            no_wait ? 0 : 45000, err, sizeof(err));
    if (!res) return print_err("%s", err[0] ? err : "OTA upload failed");
    print_json(res, true);
    /* F-01 / F-03: Default missing "ok" to false and require explicit upload + overall ok. */
    kag_json_t *up = kag_json_get(res, "upload");
    bool ok = kag_json_get_bool(res, "ok", false) &&
              (up != NULL && kag_json_get_bool(up, "ok", false));
    kag_json_free(res);
    return ok ? 0 : 1;
}

static int cmd_vision(kag_client_t *cli, int argc, char **argv) {
    const char *mode = "status";
    bool eye_contact = true;
    static const char *const modes[] = {"status", "on", "off", NULL};

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl vision [status|on|off] [--no-eye-contact]");
            return 0;
        }
        if (strcmp(argv[i], "--no-eye-contact") == 0) {
            eye_contact = false;
        } else if (argv[i][0] == '-') {
            return print_err("unknown vision option: %s", argv[i]);
        } else if (is_choice(argv[i], modes)) {
            mode = argv[i];
        } else {
            return print_err("invalid vision mode: %s", argv[i]);
        }
    }

    char err[256] = {0};
    kag_json_t *res = (strcmp(mode, "status") == 0)
        ? kag_client_vision_status(cli, err, sizeof(err))
        : kag_client_vision(cli, strcmp(mode, "on") == 0 ? 1 : 0, eye_contact ? 1 : 0,
                            err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_voice(kag_client_t *cli, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl voice");
        return 0;
    }
    if (argc > 0) return print_err("unexpected argument for voice: %s", argv[0]);
    char err[256] = {0};
    kag_json_t *res = kag_client_voice_status(cli, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_activity(kag_client_t *cli, int argc, char **argv) {
    const char *state = NULL;
    const char *source = "cli";
    int priority = 50;
    int ttl_ms = 30000;
    const char *detail = "";

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl activity <state> [--source cli] [--priority 50] [--ttl-ms 30000] [--detail T]");
            return 0;
        }
        if ((m = match_opt_val("--source", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--source requires a value");
            source = val;
        } else if ((m = match_opt_val("--priority", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &priority)) return print_err("invalid --priority");
        } else if ((m = match_opt_val("--ttl-ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ttl_ms)) return print_err("invalid --ttl-ms");
        } else if ((m = match_opt_val("--detail", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--detail requires a value");
            detail = val;
        } else if (argv[i][0] == '-') {
            return print_err("unknown activity option: %s", argv[i]);
        } else if (!state) {
            state = argv[i];
        } else {
            return print_err("unexpected argument for activity: %s", argv[i]);
        }
    }
    if (!state) return print_err("activity requires a state name");
    char err[256] = {0};
    kag_json_t *res = kag_client_activity(cli, state, source, priority, ttl_ms, detail,
                                          err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_perform(kag_client_t *cli, int argc, char **argv) {
    const char *source = "cli";
    int priority = 60;
    int ttl_ms = 5000;
    const char *face = NULL;
    const char *anim = NULL;
    const char *detail = "";
    bool has_look = false;
    double look_x = 0.0, look_y = 0.0;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl perform [--source cli] [--priority 60] [--ttl-ms 5000] [--face F] [--anim A] [--look X Y] [--detail T]");
            return 0;
        }
        if ((m = match_opt_val("--source", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--source requires a value");
            source = val;
        } else if ((m = match_opt_val("--priority", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &priority)) return print_err("invalid --priority");
        } else if ((m = match_opt_val("--ttl-ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ttl_ms)) return print_err("invalid --ttl-ms");
        } else if ((m = match_opt_val("--face", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--face requires a value");
            face = val;
        } else if ((m = match_opt_val("--anim", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--anim requires a value");
            anim = val;
        } else if ((m = match_opt_val("--detail", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--detail requires a value");
            detail = val;
        } else if (strcmp(argv[i], "--look") == 0) {
            if (i + 2 >= argc || !parse_double_strict(argv[i + 1], &look_x) ||
                !parse_double_strict(argv[i + 2], &look_y)) {
                return print_err("--look requires two numbers X Y");
            }
            i += 2;
            has_look = true;
        } else {
            return print_err("unknown perform option: %s", argv[i]);
        }
    }
    char err[256] = {0};
    kag_json_t *res = kag_client_perform(cli, source, priority, ttl_ms, face, anim,
                                         has_look, look_x, look_y, detail, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_profile(kag_client_t *cli, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl profile [companion|playful|focused|zen|expressive]");
        return 0;
    }
    if (argc > 1) return print_err("too many arguments for profile");
    char err[256] = {0};
    kag_json_t *res = kag_client_personality(cli, argc == 1 ? argv[0] : NULL, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_agents(kag_client_t *cli, int argc, char **argv) {
    const char *action = "status";
    const char *source = "";
    static const char *const acts[] = {"status", "clear", "release", NULL};
    if (argc >= 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl agents [status|clear|release] [source]");
        return 0;
    }
    if (argc >= 1) {
        if (!is_choice(argv[0], acts)) return print_err("invalid agents action: %s", argv[0]);
        action = argv[0];
    }
    if (argc >= 2) source = argv[1];
    if (argc > 2) return print_err("too many arguments for agents");
    char err[256] = {0};
    kag_json_t *res = kag_client_agents(cli, action, source, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_prompt(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *title = "";
    const char *body = "";
    const char *prompt_id = "";
    const char *buttons_json = NULL;
    int timeout_ms = 30000;
    bool wait = false;
    bool status_flag = false;
    bool clear_flag = false;
    kag_json_t *btn_list = NULL;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            kag_json_free(btn_list);
            puts("usage: face-ctl prompt [title|status|clear] [--body T] [--button id:Label:style ...] [--buttons-json JSON] [--id PID] [--timeout-ms 30000] [--timeout SEC] [--wait] [--status] [--clear]");
            return 0;
        }
        if ((m = match_opt_val("--body", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(btn_list); return print_err("--body requires a value"); }
            body = val;
        } else if ((m = match_opt_val("--button", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(btn_list); return print_err("--button requires a value"); }
            if (!btn_list) btn_list = kag_json_array();
            kag_json_arr_push(btn_list, kag_json_string(val));
        } else if ((m = match_opt_val("--buttons-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(btn_list); return print_err("--buttons-json requires a value"); }
            buttons_json = val;
        } else if ((m = match_opt_val("--id", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(btn_list); return print_err("--id requires a value"); }
            prompt_id = val;
        } else if ((m = match_opt_val("--timeout-ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &timeout_ms) || timeout_ms < 0) {
                kag_json_free(btn_list);
                return print_err("invalid --timeout-ms");
            }
        } else if ((m = match_opt_val("--timeout", &i, argc, argv, &val)) != 0) {
            double sec = 0.0;
            if (m < 0 || !parse_double_strict(val, &sec) ||
                !seconds_to_ms_bounded(sec, 0.0, 86400.0, &timeout_ms)) {
                kag_json_free(btn_list);
                return print_err("invalid --timeout");
            }
        } else if (strcmp(argv[i], "--wait") == 0) {
            wait = true;
        } else if (strcmp(argv[i], "--status") == 0) {
            status_flag = true;
        } else if (strcmp(argv[i], "--clear") == 0) {
            clear_flag = true;
        } else if (argv[i][0] == '-') {
            kag_json_free(btn_list);
            return print_err("unknown prompt option: %s", argv[i]);
        } else if (!title[0]) {
            title = argv[i];
        } else {
            kag_json_free(btn_list);
            return print_err("unexpected argument for prompt: %s", argv[i]);
        }
    }

    char err[256] = {0};
    kag_json_t *res = NULL;
    bool bare = !body[0] && !btn_list && !buttons_json && !wait;

    if (status_flag || (strcmp(title, "status") == 0 && bare)) {
        kag_json_free(btn_list);
        res = kag_client_prompt_status(cli, err, sizeof(err));
        return finish_reply(res, err, true);
    }
    if (clear_flag || (strcmp(title, "clear") == 0 && bare)) {
        kag_json_free(btn_list);
        res = kag_client_prompt_clear(cli, err, sizeof(err));
        return finish_reply(res, err, true);
    }
    if (!title[0]) {
        kag_json_free(btn_list);
        return print_err("prompt requires a title, 'status', or 'clear'");
    }

    kag_json_t *buttons = btn_list;
    if (buttons_json) {
        kag_json_free(btn_list);
        buttons = parse_json_arg(buttons_json, "--buttons-json", true);
        if (!buttons) return 1;
    }

    if (wait) {
        kag_transport_t wt = (opts->trans_mode == CLI_TRANS_TCP) ? KAG_TRANSPORT_TCP : KAG_TRANSPORT_WS;
        res = kag_client_prompt_wait(cli, title, body, buttons, prompt_id, timeout_ms, wt,
                                     err, sizeof(err));
    } else {
        kag_transport_t pt = (opts->trans_mode == CLI_TRANS_WS)
            ? KAG_TRANSPORT_WS
            : ((opts->trans_mode == CLI_TRANS_TCP) ? KAG_TRANSPORT_TCP : KAG_TRANSPORT_HTTP);
        res = kag_client_prompt(cli, title, body, buttons, prompt_id, timeout_ms, pt,
                                err, sizeof(err));
    }
    kag_json_free(buttons);
    return finish_reply(res, err, true);
}

static int cmd_widget(kag_client_t *cli, int argc, char **argv) {
    const char *kind = "status";
    const char *title = "";
    const char *subtitle = "";
    int value = 0;
    int ttl_ms = 30000;
    const char *items_json = NULL;
    bool status_flag = false;
    bool clear_flag = false;
    kag_json_t *item_list = NULL;
    int pos = 0;
    static const char *const kinds[] = {"status", "clear", "progress", "checklist", "metrics", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            kag_json_free(item_list);
            puts("usage: face-ctl widget [status|clear|progress|checklist|metrics] [title] [--subtitle T] [--value 0] [--item SPEC ...] [--items-json JSON] [--ttl-ms 30000] [--status] [--clear]");
            return 0;
        }
        if ((m = match_opt_val("--subtitle", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(item_list); return print_err("--subtitle requires a value"); }
            subtitle = val;
        } else if ((m = match_opt_val("--value", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &value)) {
                kag_json_free(item_list);
                return print_err("invalid --value");
            }
        } else if ((m = match_opt_val("--item", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(item_list); return print_err("--item requires a value"); }
            if (!item_list) item_list = kag_json_array();
            kag_json_arr_push(item_list, kag_json_string(val));
        } else if ((m = match_opt_val("--items-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(item_list); return print_err("--items-json requires a value"); }
            items_json = val;
        } else if ((m = match_opt_val("--ttl-ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &ttl_ms)) {
                kag_json_free(item_list);
                return print_err("invalid --ttl-ms");
            }
        } else if (strcmp(argv[i], "--status") == 0) {
            status_flag = true;
        } else if (strcmp(argv[i], "--clear") == 0) {
            clear_flag = true;
        } else if (argv[i][0] == '-') {
            kag_json_free(item_list);
            return print_err("unknown widget option: %s", argv[i]);
        } else if (pos == 0) {
            if (!is_choice(argv[i], kinds)) {
                kag_json_free(item_list);
                return print_err("invalid widget kind: %s", argv[i]);
            }
            kind = argv[i];
            pos++;
        } else if (pos == 1) {
            title = argv[i];
            pos++;
        } else {
            kag_json_free(item_list);
            return print_err("unexpected argument for widget: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (status_flag || strcmp(kind, "status") == 0) {
        kag_json_free(item_list);
        return finish_reply(kag_client_widget_status(cli, err, sizeof(err)), err, true);
    }
    if (clear_flag || strcmp(kind, "clear") == 0) {
        kag_json_free(item_list);
        return finish_reply(kag_client_widget_clear(cli, err, sizeof(err)), err, true);
    }
    if (!title[0]) {
        kag_json_free(item_list);
        return print_err("widget %s requires a title", kind);
    }

    kag_json_t *items = item_list;
    if (items_json) {
        kag_json_free(item_list);
        items = parse_json_arg(items_json, "--items-json", true);
        if (!items) return 1;
    }

    kag_json_t *res = kag_client_widget(cli, kind, title, subtitle, value, items, ttl_ms,
                                        err, sizeof(err));
    kag_json_free(items);
    return finish_reply(res, err, true);
}

static int cmd_display_stream(kag_client_t *cli, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl display-stream");
        return 0;
    }
    if (argc > 0) return print_err("unexpected argument for display-stream: %s", argv[0]);
    char err[256] = {0};
    return finish_reply(kag_client_display_stream_status(cli, err, sizeof(err)), err, true);
}

static int cmd_mind(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *action = NULL;
    const char *mode = NULL;
    const char *title = NULL;
    kag_json_t *node_list = NULL;
    kag_json_t *edge_list = NULL;
    kag_json_t *pkt_list = NULL;
    const char *nodes_json = NULL;
    const char *edges_json = NULL;
    const char *pkts_json = NULL;
    bool patch = false;
    const char *wait_node = NULL;
    const char *wait_actions[16];
    size_t n_wait_actions = 0;
    double wait_timeout = 30.0;

    static const char *const acts[] = {"status", "show", "patch", "clear", "wait", NULL};
    static const char *const modes[] = {"mind", "swarm", NULL};
    static const char *const wacts[] = {"tap", "pin", "dismiss", "exit", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
            puts("usage: face-ctl mind [status|show|patch|clear|wait] [--mode mind|swarm] [--title T] [--node SPEC ...] [--nodes-json JSON] [--edge SPEC ...] [--edges-json JSON] [--packet SPEC ...] [--packets-json JSON] [--patch] [--wait-node ID] [--wait-action tap|pin|dismiss|exit ...] [--wait-timeout 30]");
            return 0;
        }
        if ((m = match_opt_val("--mode", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, modes)) {
                kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
                return print_err("invalid --mode (mind|swarm)");
            }
            mode = val;
        } else if ((m = match_opt_val("--title", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--title requires a value"); }
            title = val;
        } else if ((m = match_opt_val("--node", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--node requires a value"); }
            if (!node_list) node_list = kag_json_array();
            kag_json_arr_push(node_list, kag_json_string(val));
        } else if ((m = match_opt_val("--nodes-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--nodes-json requires a value"); }
            nodes_json = val;
        } else if ((m = match_opt_val("--edge", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--edge requires a value"); }
            if (!edge_list) edge_list = kag_json_array();
            kag_json_arr_push(edge_list, kag_json_string(val));
        } else if ((m = match_opt_val("--edges-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--edges-json requires a value"); }
            edges_json = val;
        } else if ((m = match_opt_val("--packet", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--packet requires a value"); }
            if (!pkt_list) pkt_list = kag_json_array();
            kag_json_arr_push(pkt_list, kag_json_string(val));
        } else if ((m = match_opt_val("--packets-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--packets-json requires a value"); }
            pkts_json = val;
        } else if (strcmp(argv[i], "--patch") == 0) {
            patch = true;
        } else if ((m = match_opt_val("--wait-node", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list); return print_err("--wait-node requires a value"); }
            wait_node = val;
        } else if ((m = match_opt_val("--wait-action", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, wacts)) {
                kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
                return print_err("invalid --wait-action");
            }
            if (n_wait_actions < 16) wait_actions[n_wait_actions++] = val;
        } else if ((m = match_opt_val("--wait-timeout", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_double_strict(val, &wait_timeout) || wait_timeout <= 0.0) {
                kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
                return print_err("invalid --wait-timeout");
            }
        } else if (argv[i][0] == '-') {
            kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
            return print_err("unknown mind option: %s", argv[i]);
        } else if (!action) {
            if (!is_choice(argv[i], acts)) {
                kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
                return print_err("invalid mind action: %s", argv[i]);
            }
            action = argv[i];
        } else {
            kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
            return print_err("unexpected argument for mind: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (action && strcmp(action, "clear") == 0) {
        kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
        return finish_reply(kag_client_mind_clear(cli, err, sizeof(err)), err, true);
    }
    if (action && strcmp(action, "wait") == 0) {
        kag_json_free(node_list); kag_json_free(edge_list); kag_json_free(pkt_list);
        int wait_ms = 0;
        if (!seconds_to_ms_bounded(wait_timeout, 0.001, 86400.0, &wait_ms)) {
            return print_err("invalid --wait-timeout");
        }
        kag_transport_t wt = (opts->trans_mode == CLI_TRANS_TCP) ? KAG_TRANSPORT_TCP : KAG_TRANSPORT_WS;
        kag_json_t *ev = kag_client_wait_mind_tap(cli, wait_ms,
                                                  wait_node, wait_actions, n_wait_actions,
                                                  wt, err, sizeof(err));
        if (!ev) {
            if (err[0]) return print_err("%s", err);
            kag_json_t *out = kag_json_object();
            kag_json_obj_set_bool(out, "ok", false);
            kag_json_obj_set_bool(out, "timeout", true);
            print_json(out, true);
            kag_json_free(out);
            return 1;
        }
        kag_json_t *out = kag_json_object();
        kag_json_obj_set_bool(out, "ok", true);
        kag_json_obj_set(out, "event", ev);
        print_json(out, true);
        kag_json_free(out);
        return 0;
    }

    kag_json_t *nodes = node_list;
    kag_json_t *edges = edge_list;
    kag_json_t *pkts = pkt_list;
    if (nodes_json) {
        kag_json_free(nodes);
        nodes = parse_json_arg(nodes_json, "--nodes-json", true);
        if (!nodes) { kag_json_free(edges); kag_json_free(pkts); return 1; }
    }
    if (edges_json) {
        kag_json_free(edges);
        edges = parse_json_arg(edges_json, "--edges-json", true);
        if (!edges) { kag_json_free(nodes); kag_json_free(pkts); return 1; }
    }
    if (pkts_json) {
        kag_json_free(pkts);
        pkts = parse_json_arg(pkts_json, "--packets-json", true);
        if (!pkts) { kag_json_free(nodes); kag_json_free(edges); return 1; }
    }

    bool has_mut = mode || title || nodes || edges || pkts || patch ||
                   (action && (strcmp(action, "show") == 0 || strcmp(action, "patch") == 0));
    kag_json_t *res = NULL;
    if ((action && strcmp(action, "status") == 0) || !has_mut) {
        res = kag_client_mind_status(cli, err, sizeof(err));
    } else {
        bool is_patch = patch || (action && strcmp(action, "patch") == 0);
        res = kag_client_mind(cli, mode, title, nodes, edges, pkts, is_patch, err, sizeof(err));
    }
    kag_json_free(nodes);
    kag_json_free(edges);
    kag_json_free(pkts);
    return finish_reply(res, err, true);
}

static int cmd_canvas(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *action = NULL;
    const char *mode = NULL;
    const char *title = NULL;
    bool clear_user = false;
    bool clear_ai = false;
    const char *ai_strokes_json = NULL;
    const char *callouts_json = NULL;
    kag_json_t *callout_list = NULL;
    double wait_timeout = 60.0;

    static const char *const acts[] = {"status", "show", "clear", "export", "wait", NULL};
    static const char *const modes[] = {"draw", "annotate", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            kag_json_free(callout_list);
            puts("usage: face-ctl canvas [status|show|clear|export|wait] [--mode draw|annotate] [--title T] [--clear-user] [--clear-ai] [--ai-strokes-json JSON] [--callout SPEC ...] [--callouts-json JSON] [--wait-timeout 60]");
            return 0;
        }
        if ((m = match_opt_val("--mode", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, modes)) { kag_json_free(callout_list); return print_err("invalid --mode (draw|annotate)"); }
            mode = val;
        } else if ((m = match_opt_val("--title", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(callout_list); return print_err("--title requires a value"); }
            title = val;
        } else if (strcmp(argv[i], "--clear-user") == 0) {
            clear_user = true;
        } else if (strcmp(argv[i], "--clear-ai") == 0) {
            clear_ai = true;
        } else if ((m = match_opt_val("--ai-strokes-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(callout_list); return print_err("--ai-strokes-json requires a value"); }
            ai_strokes_json = val;
        } else if ((m = match_opt_val("--callout", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(callout_list); return print_err("--callout requires a value"); }
            if (!callout_list) callout_list = kag_json_array();
            kag_json_arr_push(callout_list, kag_json_string(val));
        } else if ((m = match_opt_val("--callouts-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(callout_list); return print_err("--callouts-json requires a value"); }
            callouts_json = val;
        } else if ((m = match_opt_val("--wait-timeout", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_double_strict(val, &wait_timeout) || wait_timeout <= 0.0) {
                kag_json_free(callout_list);
                return print_err("invalid --wait-timeout");
            }
        } else if (argv[i][0] == '-') {
            kag_json_free(callout_list);
            return print_err("unknown canvas option: %s", argv[i]);
        } else if (!action) {
            if (!is_choice(argv[i], acts)) { kag_json_free(callout_list); return print_err("invalid canvas action: %s", argv[i]); }
            action = argv[i];
        } else {
            kag_json_free(callout_list);
            return print_err("unexpected argument for canvas: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (action && strcmp(action, "clear") == 0) {
        kag_json_free(callout_list);
        return finish_reply(kag_client_canvas_clear(cli, err, sizeof(err)), err, true);
    }
    if (action && strcmp(action, "export") == 0) {
        kag_json_free(callout_list);
        return finish_reply(kag_client_canvas_export(cli, err, sizeof(err)), err, true);
    }
    if (action && strcmp(action, "wait") == 0) {
        kag_json_free(callout_list);
        int wait_ms = 0;
        if (!seconds_to_ms_bounded(wait_timeout, 0.001, 86400.0, &wait_ms)) {
            return print_err("invalid --wait-timeout");
        }
        kag_transport_t wt = (opts->trans_mode == CLI_TRANS_TCP) ? KAG_TRANSPORT_TCP : KAG_TRANSPORT_WS;
        kag_json_t *ev = kag_client_wait_canvas_send(cli, wait_ms, wt,
                                                     err, sizeof(err));
        if (!ev) {
            if (err[0]) return print_err("%s", err);
            kag_json_t *out = kag_json_object();
            kag_json_obj_set_bool(out, "ok", false);
            kag_json_obj_set_bool(out, "timeout", true);
            print_json(out, true);
            kag_json_free(out);
            return 1;
        }
        kag_json_t *out = kag_json_object();
        kag_json_obj_set_bool(out, "ok", true);
        kag_json_obj_set(out, "event", ev);
        print_json(out, true);
        kag_json_free(out);
        return 0;
    }

    kag_json_t *ai_strokes = NULL;
    kag_json_t *callouts = callout_list;
    if (ai_strokes_json) {
        ai_strokes = parse_json_arg(ai_strokes_json, "--ai-strokes-json", true);
        if (!ai_strokes) { kag_json_free(callouts); return 1; }
    }
    if (callouts_json) {
        kag_json_free(callouts);
        callouts = parse_json_arg(callouts_json, "--callouts-json", true);
        if (!callouts) { kag_json_free(ai_strokes); return 1; }
    }

    bool has_mut = mode || title || ai_strokes || callouts || clear_user || clear_ai ||
                   (action && strcmp(action, "show") == 0);
    kag_json_t *res = NULL;
    if ((action && strcmp(action, "status") == 0) || !has_mut) {
        res = kag_client_canvas_status(cli, err, sizeof(err));
    } else {
        res = kag_client_canvas(cli, mode, title, clear_user ? 1 : -1, clear_ai ? 1 : -1,
                                ai_strokes, callouts, err, sizeof(err));
    }
    kag_json_free(ai_strokes);
    kag_json_free(callouts);
    return finish_reply(res, err, true);
}

static int cmd_desk_look(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    const char *title = "";
    const char *prompt = "";
    bool wait = false;
    double wait_timeout = 60.0;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl desk-look [--title T] [--prompt P] [--wait] [--wait-timeout 60]");
            return 0;
        }
        if ((m = match_opt_val("--title", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--title requires a value");
            title = val;
        } else if ((m = match_opt_val("--prompt", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--prompt requires a value");
            prompt = val;
        } else if (strcmp(argv[i], "--wait") == 0) {
            wait = true;
        } else if ((m = match_opt_val("--wait-timeout", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_double_strict(val, &wait_timeout) || wait_timeout <= 0.0) {
                return print_err("invalid --wait-timeout");
            }
        } else {
            return print_err("unknown desk-look option: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (!wait) {
        return finish_reply(kag_client_desk_look(cli, title, prompt, err, sizeof(err)), err, true);
    }

    int wait_ms = 0;
    if (!seconds_to_ms_bounded(wait_timeout, 0.001, 86400.0, &wait_ms)) {
        return print_err("invalid --wait-timeout");
    }

    kag_event_stream_t es;
    kag_transport_t wt = (opts->trans_mode == CLI_TRANS_TCP) ? KAG_TRANSPORT_TCP : KAG_TRANSPORT_WS;
    if (kag_client_event_stream_open(cli, &es, wt, 5000, 500, err, sizeof(err)) != KAG_NET_OK) {
        return print_err("%s", err[0] ? err : "failed opening event stream");
    }

    kag_json_t *posted = kag_client_desk_look(cli, title, prompt, err, sizeof(err));
    if (!posted || !kag_json_get_bool(posted, "ok", false)) {
        kag_client_event_stream_close(&es);
        return finish_reply(posted, err, true);
    }

    int64_t deadline = kag_monotonic_ms() + (int64_t)wait_ms;
    kag_json_t *ev = NULL;
    while (!g_stop_sig) {
        int64_t rem = deadline - kag_monotonic_ms();
        if (rem <= 0) break;
        kag_json_t *item = NULL;
        int rc = kag_client_event_stream_recv(&es, (int)(rem > 250 ? 250 : rem), &item);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        if (strcmp(kag_json_get_str(item, "event", ""), "canvas_send") == 0) {
            ev = item;
            break;
        }
        kag_json_free(item);
    }
    kag_client_event_stream_close(&es);

    kag_json_t *out = kag_json_object();
    if (!ev) {
        kag_json_obj_set_bool(out, "ok", false);
        kag_json_obj_set_bool(out, "timeout", true);
        kag_json_obj_set(out, "desk_look", posted);
        print_json(out, true);
        kag_json_free(out);
        return 1;
    }
    kag_json_obj_set_bool(out, "ok", true);
    kag_json_obj_set(out, "desk_look", posted);
    kag_json_obj_set(out, "event", ev);
    print_json(out, true);
    kag_json_free(out);
    return 0;
}

static int cmd_synth(kag_client_t *cli, int argc, char **argv) {
    const char *action = NULL;
    const char *motif = NULL;
    const char *ambient = NULL;
    int duration_ms = -1;
    kag_json_t *note_list = NULL;
    const char *notes_json = NULL;
    static const char *const ambients[] = {"none", "rain", "lofi_hum", "hearth", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            kag_json_free(note_list);
            puts("usage: face-ctl synth [status|play|stop|<motif>] [--motif M] [--ambient none|rain|lofi_hum|hearth] [--duration-ms N] [--note freq:ms[:wave[:freq_end[:amp]]] ...] [--notes-json JSON]");
            return 0;
        }
        if ((m = match_opt_val("--motif", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(note_list); return print_err("--motif requires a value"); }
            motif = val;
        } else if ((m = match_opt_val("--ambient", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, ambients)) {
                kag_json_free(note_list);
                return print_err("invalid --ambient (none|rain|lofi_hum|hearth)");
            }
            ambient = val;
        } else if ((m = match_opt_val("--duration-ms", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &duration_ms) || duration_ms < 0) {
                kag_json_free(note_list);
                return print_err("invalid --duration-ms");
            }
        } else if ((m = match_opt_val("--note", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(note_list); return print_err("--note requires a value"); }
            if (!note_list) note_list = kag_json_array();
            kag_json_arr_push(note_list, kag_json_string(val));
        } else if ((m = match_opt_val("--notes-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) { kag_json_free(note_list); return print_err("--notes-json requires a value"); }
            notes_json = val;
        } else if (argv[i][0] == '-') {
            kag_json_free(note_list);
            return print_err("unknown synth option: %s", argv[i]);
        } else if (!action) {
            action = argv[i];
        } else {
            kag_json_free(note_list);
            return print_err("unexpected argument for synth: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (action && strcmp(action, "stop") == 0) {
        kag_json_free(note_list);
        return finish_reply(kag_client_synth_stop(cli, err, sizeof(err)), err, true);
    }

    if (action && strcmp(action, "status") != 0 && strcmp(action, "play") != 0 && !motif) {
        motif = action;
    }

    kag_json_t *notes = note_list;
    if (notes_json) {
        kag_json_free(notes);
        notes = parse_json_arg(notes_json, "--notes-json", true);
        if (!notes) return 1;
    }

    bool has_play = (motif != NULL) || (ambient != NULL) || (notes != NULL);
    kag_json_t *res = NULL;
    if ((action && strcmp(action, "status") == 0) || !has_play) {
        res = kag_client_synth_status(cli, err, sizeof(err));
    } else {
        /* R2-M28-L2: kag_client_synth strictly validates <= 24 notes via kag_normalize_synth_notes. */
        res = kag_client_synth(cli, motif, ambient, duration_ms, notes, err, sizeof(err));
    }
    kag_json_free(notes);
    return finish_reply(res, err, true);
}

static int cmd_sense(kag_client_t *cli, int argc, char **argv) {
    int room_sync = -1, acoustic = -1, gestures = -1, auto_pause = -1;
    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl sense [status] [--room-sync on|off] [--acoustic on|off] [--gestures on|off] [--auto-pause-on-palm on|off]");
            return 0;
        }
        if ((m = match_opt_val("--room-sync", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &room_sync)) return print_err("--room-sync must be on|off");
        } else if ((m = match_opt_val("--acoustic", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &acoustic)) return print_err("--acoustic must be on|off");
        } else if ((m = match_opt_val("--gestures", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &gestures)) return print_err("--gestures must be on|off");
        } else if ((m = match_opt_val("--auto-pause-on-palm", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &auto_pause)) return print_err("--auto-pause-on-palm must be on|off");
        } else if (strcmp(argv[i], "status") == 0) {
            continue;
        } else {
            return print_err("unknown sense option: %s", argv[i]);
        }
    }
    char err[256] = {0};
    bool has_set = room_sync >= 0 || acoustic >= 0 || gestures >= 0 || auto_pause >= 0;
    kag_json_t *res = has_set
        ? kag_client_sense(cli, room_sync, acoustic, gestures, auto_pause, err, sizeof(err))
        : kag_client_sense_status(cli, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_world(kag_client_t *cli, int argc, char **argv) {
    const char *action = NULL;
    int active_opt = -1;
    const char *idle_mode = NULL;
    const char *scene = NULL;
    static const char *const acts[] = {"status", "on", "off", NULL};
    static const char *const imodes[] = {"sleep", "world", NULL};
    static const char *const scenes[] = {"bangkok", "garden", "cosmos", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl world [status|on|off] [--active on|off] [--idle-mode sleep|world] [--scene bangkok|garden|cosmos]");
            return 0;
        }
        if ((m = match_opt_val("--active", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &active_opt)) return print_err("--active must be on|off");
        } else if ((m = match_opt_val("--idle-mode", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, imodes)) return print_err("invalid --idle-mode (sleep|world)");
            idle_mode = val;
        } else if ((m = match_opt_val("--scene", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, scenes)) return print_err("invalid --scene (bangkok|garden|cosmos)");
            scene = val;
        } else if (argv[i][0] == '-') {
            return print_err("unknown world option: %s", argv[i]);
        } else if (!action) {
            if (!is_choice(argv[i], acts)) return print_err("invalid world action: %s", argv[i]);
            action = argv[i];
        } else {
            return print_err("unexpected argument for world: %s", argv[i]);
        }
    }

    if (active_opt < 0 && action && (strcmp(action, "on") == 0 || strcmp(action, "off") == 0)) {
        active_opt = (strcmp(action, "on") == 0) ? 1 : 0;
    }
    bool has_set = active_opt >= 0 || idle_mode != NULL || scene != NULL;
    char err[256] = {0};
    kag_json_t *res = ((action && strcmp(action, "status") == 0) || !has_set)
        ? kag_client_world_status(cli, err, sizeof(err))
        : kag_client_world(cli, active_opt, idle_mode, scene, err, sizeof(err));
    return finish_reply(res, err, true);
}

static int cmd_scrapbook(kag_client_t *cli, int argc, char **argv) {
    const char *action = "list";
    const char *title = "";
    const char *note = "";
    const char *source = "screen";
    const char *mood = NULL;
    int index_opt = -1;
    bool has_id = false;
    const char *card_id = NULL;
    bool delete_all = false;
    const char *out_path = "/tmp/face-scrapbook.jpg";
    bool got_action = false;

    static const char *const acts[] = {"list", "pin", "show", "clear", "delete", "download", "img", NULL};
    static const char *const srcs[] = {"screen", "camera", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl scrapbook [list|pin|show|clear|delete|download|img] [--title T] [--note N] [--source screen|camera] [--mood M] [--index N] [--id ID] [--all] [--out PATH]");
            return 0;
        }
        if ((m = match_opt_val("--title", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--title requires a value");
            title = val;
        } else if ((m = match_opt_val("--note", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--note requires a value");
            note = val;
        } else if ((m = match_opt_val("--source", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, srcs)) return print_err("invalid --source (screen|camera)");
            source = val;
        } else if ((m = match_opt_val("--mood", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--mood requires a value");
            mood = val;
        } else if ((m = match_opt_val("--index", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &index_opt) || index_opt < 0) {
                return print_err("invalid --index");
            }
        } else if ((m = match_opt_val("--id", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--id requires a value");
            has_id = true;
            card_id = val;
        } else if (strcmp(argv[i], "--all") == 0) {
            delete_all = true;
        } else if ((m = match_opt_val("--out", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--out requires a path");
            out_path = val;
        } else if (argv[i][0] == '-') {
            return print_err("unknown scrapbook option: %s", argv[i]);
        } else if (!got_action) {
            if (!is_choice(argv[i], acts)) return print_err("invalid scrapbook action: %s", argv[i]);
            action = argv[i];
            got_action = true;
        } else {
            return print_err("unexpected argument for scrapbook: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (strcmp(action, "list") == 0) {
        return finish_reply(kag_client_scrapbook_list(cli, err, sizeof(err)), err, true);
    }
    if (strcmp(action, "pin") == 0) {
        return finish_reply(kag_client_scrapbook_pin(cli, title, note, source, mood, err, sizeof(err)),
                            err, true);
    }
    if (strcmp(action, "show") == 0) {
        if (has_id && card_id[0] && !kag_validate_scrapbook_id(card_id, 24)) {
            return print_err("invalid scrapbook card id: '%s'", card_id);
        }
        return finish_reply(kag_client_scrapbook_show(cli, index_opt, has_id ? card_id : NULL,
                                                      err, sizeof(err)), err, true);
    }
    if (strcmp(action, "clear") == 0) {
        return finish_reply(kag_client_scrapbook_clear(cli, err, sizeof(err)), err, true);
    }
    if (strcmp(action, "delete") == 0) {
        /* M28-H1 / R2-M28-M1: reject specifying both --id (even "") and --all. */
        if (has_id && delete_all) {
            return print_err("cannot specify both --id and --all for scrapbook delete");
        }
        return finish_reply(kag_client_scrapbook_delete(cli, has_id ? card_id : NULL, delete_all,
                                                        err, sizeof(err)), err, true);
    }
    if (strcmp(action, "download") == 0 || strcmp(action, "img") == 0) {
        if (!has_id || !card_id[0]) return print_err("scrapbook download requires --id");
        if (!kag_validate_scrapbook_id(card_id, 24)) {
            return print_err("invalid scrapbook card id: '%s'", card_id);
        }
        uint8_t *jpeg = NULL;
        size_t jpeg_len = 0;
        if (kag_client_scrapbook_download(cli, card_id, &jpeg, &jpeg_len, err, sizeof(err)) != 0) {
            return print_err("%s", err[0] ? err : "scrapbook download failed");
        }
        if (kag_write_file_atomic(out_path, jpeg, jpeg_len, true, err, sizeof(err)) != 0) {
            free(jpeg);
            return print_err("%s", err[0] ? err : "atomic write failed");
        }
        free(jpeg);
        kag_json_t *out = kag_json_object();
        kag_json_obj_set_bool(out, "ok", true);
        kag_json_obj_set_str(out, "id", card_id);
        kag_json_obj_set_str(out, "path", out_path);
        kag_json_obj_set_int(out, "bytes", (int64_t)jpeg_len);
        print_json(out, true);
        kag_json_free(out);
        return 0;
    }
    return print_err("unknown scrapbook action: %s", action);
}

static int cmd_hw(kag_client_t *cli, int argc, char **argv) {
    const char *action = "status";
    bool got_action = false;
    const char *config_json = NULL;
    int servo_en = -1, pan_gpio = -1, tilt_gpio = -1;
    int aura_en = -1, aura_gpio = -1, led_count = -1;
    int env_en = -1, i2c_sda = -1, i2c_scl = -1;
    bool has_pan_gpio = false, has_tilt_gpio = false, has_aura_gpio = false;
    bool has_led_count = false, has_i2c_sda = false, has_i2c_scl = false;
    bool has_pan = false, has_tilt = false;
    double pan_deg = 0.0, tilt_deg = 0.0;
    const char *gesture = NULL;
    int track_eyes = -1;
    const char *mode = NULL;
    const char *color = NULL;
    int brightness = -1;
    int mood_sync = -1;

    static const char *const acts[] = {"status", "config", "servo", "aura", "env", NULL};
    static const char *const gests[] = {"center", "nod", "shake", "curious", "privacy_bow", NULL};
    static const char *const amodes[] = {"off", "solid", "breathe", "pulse", "mood_sync", NULL};

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl hw [status|config|servo|aura|env] [OPTIONS]");
            return 0;
        }
        if ((m = match_opt_val("--config-json", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--config-json requires a value");
            config_json = val;
        } else if ((m = match_opt_val("--servo-enabled", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &servo_en)) return print_err("--servo-enabled must be on|off");
        } else if ((m = match_opt_val("--pan-gpio", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &pan_gpio)) return print_err("invalid --pan-gpio");
            has_pan_gpio = true;
        } else if ((m = match_opt_val("--tilt-gpio", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &tilt_gpio)) return print_err("invalid --tilt-gpio");
            has_tilt_gpio = true;
        } else if ((m = match_opt_val("--aura-enabled", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &aura_en)) return print_err("--aura-enabled must be on|off");
        } else if ((m = match_opt_val("--aura-gpio", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &aura_gpio)) return print_err("invalid --aura-gpio");
            has_aura_gpio = true;
        } else if ((m = match_opt_val("--led-count", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &led_count)) return print_err("invalid --led-count");
            has_led_count = true;
        } else if ((m = match_opt_val("--env-enabled", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &env_en)) return print_err("--env-enabled must be on|off");
        } else if ((m = match_opt_val("--i2c-sda", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &i2c_sda)) return print_err("invalid --i2c-sda");
            has_i2c_sda = true;
        } else if ((m = match_opt_val("--i2c-scl", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &i2c_scl)) return print_err("invalid --i2c-scl");
            has_i2c_scl = true;
        } else if ((m = match_opt_val("--pan", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_double_strict(val, &pan_deg)) return print_err("invalid --pan");
            has_pan = true;
        } else if ((m = match_opt_val("--tilt", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_double_strict(val, &tilt_deg)) return print_err("invalid --tilt");
            has_tilt = true;
        } else if ((m = match_opt_val("--gesture", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, gests)) return print_err("invalid --gesture");
            gesture = val;
        } else if ((m = match_opt_val("--track-eyes", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &track_eyes)) return print_err("--track-eyes must be on|off");
        } else if ((m = match_opt_val("--mode", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !is_choice(val, amodes)) return print_err("invalid --mode");
            mode = val;
        } else if ((m = match_opt_val("--color", &i, argc, argv, &val)) != 0) {
            if (m < 0) return print_err("--color requires a value");
            color = val;
        } else if ((m = match_opt_val("--brightness", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &brightness)) return print_err("invalid --brightness");
        } else if ((m = match_opt_val("--mood-sync", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &mood_sync)) return print_err("--mood-sync must be on|off");
        } else if (argv[i][0] == '-') {
            return print_err("unknown hw option: %s", argv[i]);
        } else if (!got_action) {
            if (!is_choice(argv[i], acts)) return print_err("invalid hw action: %s", argv[i]);
            action = argv[i];
            got_action = true;
        } else {
            return print_err("unexpected argument for hw: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (strcmp(action, "status") == 0) {
        return finish_reply(kag_client_hw_status(cli, err, sizeof(err)), err, true);
    }
    if (strcmp(action, "env") == 0) {
        return finish_reply(kag_client_hw_env(cli, err, sizeof(err)), err, true);
    }
    if (strcmp(action, "config") == 0) {
        kag_json_t *cfg = config_json
            ? parse_json_arg(config_json, "--config-json", false)
            : kag_json_object();
        if (!cfg) return 1;
        if (servo_en >= 0)  kag_json_obj_set_bool(cfg, "servo_enabled", servo_en != 0);
        if (has_pan_gpio)   kag_json_obj_set_int(cfg, "pan_gpio", pan_gpio);
        if (has_tilt_gpio)  kag_json_obj_set_int(cfg, "tilt_gpio", tilt_gpio);
        if (aura_en >= 0)   kag_json_obj_set_bool(cfg, "aura_enabled", aura_en != 0);
        if (has_aura_gpio)  kag_json_obj_set_int(cfg, "aura_gpio", aura_gpio);
        if (has_led_count)  kag_json_obj_set_int(cfg, "led_count", led_count);
        if (env_en >= 0)    kag_json_obj_set_bool(cfg, "env_enabled", env_en != 0);
        if (has_i2c_sda)    kag_json_obj_set_int(cfg, "i2c_sda", i2c_sda);
        if (has_i2c_scl)    kag_json_obj_set_int(cfg, "i2c_scl", i2c_scl);
        kag_json_t *res = kag_client_hw_config(cli, cfg, err, sizeof(err));
        kag_json_free(cfg);
        return finish_reply(res, err, true);
    }
    if (strcmp(action, "servo") == 0) {
        return finish_reply(kag_client_hw_servo(cli, has_pan, pan_deg, has_tilt, tilt_deg,
                                                gesture, track_eyes, err, sizeof(err)),
                            err, true);
    }
    if (strcmp(action, "aura") == 0) {
        return finish_reply(kag_client_hw_aura(cli, mode, color, brightness, mood_sync,
                                               err, sizeof(err)), err, true);
    }
    return print_err("unknown hw action: %s", action);
}

static int cmd_ruview(kag_client_t *cli, int argc, char **argv) {
    const char *action = "status";
    bool got_action = false;
    int screen_opt = -1, sense_opt = -1, c6_opt = -1, udp_opt = -1;
    int promisc_opt = -1, react_opt = -1, view_3d_opt = -1, hz_opt = -1;
    bool recal = false;

    static const char *const acts[] = {"status", "on", "off", "start", "stop", "clear", "recal", NULL};
    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl ruview [status|on|off|start|stop|clear|recal] [--screen on|off] [--sensing on|off] [--c6 on|off] [--udp on|off] [--hz 5..25] [--promiscuous on|off] [--react on|off] [--view 3d|2d]");
            return 0;
        }
        if ((m = match_opt_val("--screen", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &screen_opt)) return print_err("invalid --screen (on|off)");
        } else if ((m = match_opt_val("--sensing", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &sense_opt)) return print_err("invalid --sensing (on|off)");
        } else if ((m = match_opt_val("--c6", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &c6_opt)) return print_err("invalid --c6 (on|off)");
        } else if ((m = match_opt_val("--udp", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &udp_opt)) return print_err("invalid --udp (on|off)");
        } else if ((m = match_opt_val("--promiscuous", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &promisc_opt)) return print_err("invalid --promiscuous (on|off)");
        } else if ((m = match_opt_val("--react", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_on_off(val, &react_opt)) return print_err("invalid --react (on|off)");
        } else if ((m = match_opt_val("--view", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !val) return print_err("invalid --view (3d|2d)");
            if (strcmp(val, "3d") == 0 || strcmp(val, "3D") == 0) view_3d_opt = 1;
            else if (strcmp(val, "2d") == 0 || strcmp(val, "2D") == 0) view_3d_opt = 0;
            else return print_err("invalid --view (3d|2d)");
        } else if ((m = match_opt_val("--hz", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_int_strict(val, &hz_opt) || hz_opt < 5 || hz_opt > 25) {
                return print_err("invalid --hz (5..25)");
            }
        } else if (argv[i][0] == '-') {
            return print_err("unknown ruview option: %s", argv[i]);
        } else if (!got_action) {
            if (!is_choice(argv[i], acts)) return print_err("invalid ruview action: %s", argv[i]);
            action = argv[i];
            got_action = true;
        } else {
            return print_err("unexpected argument for ruview: %s", argv[i]);
        }
    }

    char err[256] = {0};
    if (strcmp(action, "clear") == 0) {
        return finish_reply(kag_client_ruview_clear(cli, sense_opt != 0, err, sizeof(err)), err, true);
    }
    if (strcmp(action, "off") == 0) {
        if (screen_opt < 0) screen_opt = 0;
        if (sense_opt < 0) sense_opt = 0;
    } else if (strcmp(action, "on") == 0) {
        if (screen_opt < 0) screen_opt = 1;
        if (sense_opt < 0) sense_opt = 1;
    } else if (strcmp(action, "start") == 0) {
        if (sense_opt < 0) sense_opt = 1;
    } else if (strcmp(action, "stop") == 0) {
        if (sense_opt < 0) sense_opt = 0;
    } else if (strcmp(action, "recal") == 0) {
        recal = true;
    }

    bool has_mut = (screen_opt >= 0 || sense_opt >= 0 || c6_opt >= 0 || udp_opt >= 0 ||
                    promisc_opt >= 0 || react_opt >= 0 || view_3d_opt >= 0 || hz_opt >= 0 || recal);
    if (!has_mut) {
        return finish_reply(kag_client_ruview_status(cli, err, sizeof(err)), err, true);
    }
    kag_json_t *body = kag_json_object();
    if (screen_opt >= 0) kag_json_obj_set_bool(body, "active", screen_opt != 0);
    if (sense_opt >= 0) kag_json_obj_set_bool(body, "sensing", sense_opt != 0);
    if (c6_opt >= 0) kag_json_obj_set_bool(body, "c6_csi", c6_opt != 0);
    if (udp_opt >= 0) kag_json_obj_set_bool(body, "udp", udp_opt != 0);
    if (promisc_opt >= 0) kag_json_obj_set_bool(body, "promiscuous", promisc_opt != 0);
    if (react_opt >= 0) kag_json_obj_set_bool(body, "react_face", react_opt != 0);
    if (view_3d_opt >= 0) kag_json_obj_set_bool(body, "view_3d", view_3d_opt != 0);
    if (hz_opt >= 0) kag_json_obj_set_int(body, "hz", hz_opt);
    if (recal) kag_json_obj_set_bool(body, "recalibrate", true);
    kag_json_t *res = kag_client_ruview_set(cli, body, err, sizeof(err));
    kag_json_free(body);
    return finish_reply(res, err, true);
}

static int cmd_launcher(kag_client_t *cli, int argc, char **argv) {
    const char *usage =
        "usage: face-ctl launcher [status|open|close|launch <id>|page <n>|status-msg <text>|heartbeat [--name N]|register --id ID --label L [--kind host] [--icon sparkle] [--color #A855F7] [--badge B]|remove <id>]";
    if (argc > 0 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts(usage);
        return 0;
    }

    const char *action = (argc > 0) ? argv[0] : "status";
    char err[256] = { 0 };

    if (strcmp(action, "status") == 0) {
        if (argc > 1) return print_err("unexpected argument for launcher status: %s", argv[1]);
        return finish_reply(kag_client_launcher_status(cli, err, sizeof(err)), err, true);
    }
    if (strcmp(action, "open") == 0 || strcmp(action, "close") == 0) {
        if (argc > 1) return print_err("unexpected argument for launcher %s: %s", action, argv[1]);
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_bool(body, "open", strcmp(action, "open") == 0);
        kag_json_t *res = kag_client_launcher_set(cli, body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    if (strcmp(action, "launch") == 0) {
        if (argc < 2) return print_err("launcher launch requires an app id");
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "launch", argv[1]);
        kag_json_t *res = kag_client_launcher_set(cli, body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    if (strcmp(action, "page") == 0) {
        int page = 0;
        if (argc < 2 || !parse_int_strict(argv[1], &page) || page < 0) {
            return print_err("launcher page requires a non-negative integer");
        }
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_int(body, "page", page);
        kag_json_t *res = kag_client_launcher_set(cli, body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    if (strcmp(action, "status-msg") == 0) {
        if (argc < 2) return print_err("launcher status-msg requires text");
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "status", argv[1]);
        kag_json_t *res = kag_client_launcher_set(cli, body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    if (strcmp(action, "heartbeat") == 0) {
        const char *name = NULL;
        for (int i = 1; i < argc; i++) {
            const char *val = NULL;
            int m;
            if ((m = match_opt_val("--name", &i, argc, argv, &val)) != 0) {
                if (m < 0 || val == NULL) return print_err("invalid --name");
                name = val;
            } else {
                return print_err("unknown launcher heartbeat option: %s", argv[i]);
            }
        }
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_bool(body, "heartbeat", true);
        if (name != NULL) kag_json_obj_set_str(body, "host_name", name);
        kag_json_t *res = kag_client_launcher_app(cli, body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    if (strcmp(action, "register") == 0) {
        const char *id = NULL, *label = NULL, *kind = "host", *icon = "sparkle";
        const char *color = NULL, *badge = NULL;
        for (int i = 1; i < argc; i++) {
            const char *val = NULL;
            int m;
            if ((m = match_opt_val("--id", &i, argc, argv, &val)) != 0) {
                if (m < 0 || val == NULL) return print_err("invalid --id");
                id = val;
            } else if ((m = match_opt_val("--label", &i, argc, argv, &val)) != 0) {
                if (m < 0 || val == NULL) return print_err("invalid --label");
                label = val;
            } else if ((m = match_opt_val("--kind", &i, argc, argv, &val)) != 0) {
                if (m < 0 || val == NULL) return print_err("invalid --kind");
                kind = val;
            } else if ((m = match_opt_val("--icon", &i, argc, argv, &val)) != 0) {
                if (m < 0 || val == NULL) return print_err("invalid --icon");
                icon = val;
            } else if ((m = match_opt_val("--color", &i, argc, argv, &val)) != 0) {
                if (m < 0 || val == NULL) return print_err("invalid --color");
                color = val;
            } else if ((m = match_opt_val("--badge", &i, argc, argv, &val)) != 0) {
                if (m < 0 || val == NULL) return print_err("invalid --badge");
                badge = val;
            } else {
                return print_err("unknown launcher register option: %s", argv[i]);
            }
        }
        if (id == NULL || label == NULL) return print_err("launcher register requires --id and --label");
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "id", id);
        kag_json_obj_set_str(body, "label", label);
        kag_json_obj_set_str(body, "kind", kind);
        kag_json_obj_set_str(body, "icon", icon);
        if (color != NULL) kag_json_obj_set_str(body, "color", color);
        if (badge != NULL) kag_json_obj_set_str(body, "badge", badge);
        kag_json_t *res = kag_client_launcher_app(cli, body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    if (strcmp(action, "remove") == 0) {
        if (argc < 2) return print_err("launcher remove requires an app id");
        kag_json_t *body = kag_json_object();
        kag_json_obj_set_str(body, "id", argv[1]);
        kag_json_obj_set_bool(body, "remove", true);
        kag_json_t *res = kag_client_launcher_app(cli, body, err, sizeof(err));
        kag_json_free(body);
        return finish_reply(res, err, true);
    }
    return print_err("unknown launcher action: %s\n%s", action, usage);
}

static int cmd_c6_ota(kag_client_t *cli, int argc, char **argv) {
    bool status_only = false;
    const char *bin_path = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl c6-ota (--status | <network_adapter.bin>)");
            return 0;
        } else if (strcmp(argv[i], "--status") == 0) {
            status_only = true;
        } else if (argv[i][0] == '-') {
            return print_err("unknown c6-ota option: %s", argv[i]);
        } else if (!bin_path) {
            bin_path = argv[i];
        } else {
            return print_err("unexpected argument for c6-ota: %s", argv[i]);
        }
    }
    char err[256] = {0};
    if (status_only || !bin_path) {
        if (!status_only && !bin_path) return print_err("c6-ota requires --status or <firmware.bin>");
        return finish_reply(kag_client_c6_ota_status(cli, err, sizeof(err)), err, true);
    }
    return finish_reply(kag_client_c6_ota_upload(cli, bin_path, 50000, err, sizeof(err)), err, true);
}

static int cmd_events(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    double seconds = 0.0;
    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: face-ctl events [--seconds 0.0]");
            return 0;
        }
        if ((m = match_opt_val("--seconds", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_double_strict(val, &seconds) || seconds < 0.0) {
                return print_err("invalid --seconds");
            }
        } else {
            return print_err("unknown events option: %s", argv[i]);
        }
    }

    char err[256] = {0};
    kag_event_stream_t es;
    kag_transport_t et = (opts->trans_mode == CLI_TRANS_TCP) ? KAG_TRANSPORT_TCP : KAG_TRANSPORT_WS;
    if (kag_client_event_stream_open(cli, &es, et, 5000, 200, err, sizeof(err)) != KAG_NET_OK) {
        return print_err("%s", err[0] ? err : "failed opening event stream");
    }

    int dur_ms = 0;
    if (seconds > 0.0 && !seconds_to_ms_bounded(seconds, 0.0, 86400.0, &dur_ms)) {
        kag_client_event_stream_close(&es);
        return print_err("invalid --seconds");
    }
    int64_t deadline = (seconds > 0.0) ? (kag_monotonic_ms() + (int64_t)dur_ms) : -1;
    while (!g_stop_sig) {
        int slice_ms = 200;
        if (deadline >= 0) {
            int64_t rem = deadline - kag_monotonic_ms();
            if (rem <= 0) break;
            if (rem < slice_ms) slice_ms = (int)rem;
        }
        kag_json_t *ev = NULL;
        int rc = kag_client_event_stream_recv(&es, slice_ms, &ev);
        if (rc == KAG_NET_TIMEOUT) continue;
        if (rc != KAG_NET_OK) break;
        print_json(ev, false);
        kag_json_free(ev);
    }

    kag_client_event_stream_close(&es);
    return 0;
}

static int cmd_raw(kag_client_t *cli, const cli_opts_t *opts, int argc, char **argv) {
    if (argc == 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        puts("usage: face-ctl raw <payload>");
        return 0;
    }
    if (argc != 1) return print_err("raw requires exactly one payload argument");

    char err[256] = {0};
    kag_transport_t tr = effective_rpc_transport(opts);
    kag_json_t *parsed = kag_json_parse_str(argv[0], NULL);
    kag_json_t *res = NULL;
    if (parsed && kag_json_is_object(parsed)) {
        res = kag_client_send(cli, parsed, tr, err, sizeof(err));
        kag_json_free(parsed);
    } else {
        kag_json_free(parsed);
        if (tr == KAG_TRANSPORT_TCP) {
            res = kag_client_send_tcp_raw(cli, argv[0], err, sizeof(err));
        } else {
            return print_err("raw plain-text payload requires TCP transport (pass JSON object for WS/HTTP)");
        }
    }
    return finish_reply(res, err, false);
}

/* ---------- Main Entry Point ---------- */

int main(int argc, char **argv) {
    install_signal_handlers();

    cli_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.host = env_first("FACE_HOST", "KAGAMIAN_HOST");
    if (!opts.host) opts.host = KAG_DEFAULT_HOST;

    const char *env_tcp = env_first("FACE_TCP_PORT", "KAGAMIAN_TCP_PORT");
    opts.tcp_port = KAG_DEFAULT_TCP_PORT;
    if (env_tcp) (void)parse_port_strict(env_tcp, &opts.tcp_port);

    const char *env_http = env_first("FACE_HTTP_PORT", "KAGAMIAN_HTTP_PORT");
    opts.http_port = KAG_DEFAULT_HTTP_PORT;
    if (env_http) (void)parse_port_strict(env_http, &opts.http_port);

    opts.token = env_first("FACE_TOKEN", "KAGAMIAN_TOKEN");
    if (!opts.token) opts.token = "";
    opts.timeout_ms = 15000;
    opts.trans_mode = CLI_TRANS_AUTO;

    int cmd_idx = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        }
        int r = try_parse_global_opt(&opts, &i, argc, argv, true);
        if (r < 0) return 1;
        if (r > 0) continue;
        if (argv[i][0] == '-') {
            return print_err("unknown global option: %s", argv[i]);
        }
        cmd_idx = i;
        break;
    }

    if (cmd_idx < 0) {
        print_usage();
        return 1;
    }

    const char *cmd = argv[cmd_idx];

    /* Extract trailing global options (like --host/--token/--json) mixed after subcommand,
     * preserving subcommand args cleanly in sub_argv. */
    char **sub_argv = (char **)calloc((size_t)(argc - cmd_idx), sizeof(char *));
    if (!sub_argv) return print_err("out of memory");
    int sub_argc = 0;

    bool sub_uses_timeout = (strcmp(cmd, "ptt") == 0 || strcmp(cmd, "prompt") == 0 ||
                             strcmp(cmd, "touch") == 0);
    for (int i = cmd_idx + 1; i < argc; i++) {
        int r = try_parse_global_opt(&opts, &i, argc, argv, !sub_uses_timeout);
        if (r < 0) {
            free(sub_argv);
            return 1;
        }
        if (r > 0) continue;
        sub_argv[sub_argc++] = argv[i];
    }

    kag_client_t cli;
    kag_client_init(&cli, opts.host, opts.tcp_port, opts.http_port, opts.token, opts.timeout_ms);

    int rc = 1;
    if (strcmp(cmd, "ping") == 0 || strcmp(cmd, "stats") == 0 ||
        strcmp(cmd, "state") == 0 || strcmp(cmd, "faces") == 0 ||
        strcmp(cmd, "blink") == 0 || strcmp(cmd, "restart") == 0) {
        rc = cmd_simple(&cli, &opts, cmd, sub_argc, sub_argv);
    } else if (strcmp(cmd, "info") == 0) {
        rc = cmd_info(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "wifi") == 0) {
        rc = cmd_wifi(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "eth") == 0) {
        char err[256] = {0};
        if (sub_argc == 1 && (strcmp(sub_argv[0], "-h") == 0 || strcmp(sub_argv[0], "--help") == 0)) {
            puts("usage: face-ctl eth");
            rc = 0;
        } else if (sub_argc > 0) {
            rc = print_err("unexpected argument for eth: %s", sub_argv[0]);
        } else {
            rc = finish_reply(kag_client_eth_status(&cli, effective_rpc_transport(&opts),
                                                    err, sizeof(err)), err, true);
        }
    } else if (strcmp(cmd, "express") == 0) {
        rc = cmd_express(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "mood") == 0) {
        rc = cmd_mood(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "look") == 0) {
        rc = cmd_look(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "talk") == 0) {
        rc = cmd_talk(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "poke") == 0) {
        rc = cmd_poke_or_touch(&cli, &opts, false, sub_argc, sub_argv);
    } else if (strcmp(cmd, "touch") == 0) {
        rc = cmd_poke_or_touch(&cli, &opts, true, sub_argc, sub_argv);
    } else if (strcmp(cmd, "brightness") == 0) {
        rc = cmd_brightness(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "volume") == 0) {
        rc = cmd_volume(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "sound") == 0) {
        rc = cmd_sound(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "chime") == 0) {
        rc = cmd_chime(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "tone") == 0) {
        rc = cmd_tone(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "play") == 0) {
        rc = cmd_play(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "say") == 0) {
        rc = cmd_say(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "clear") == 0) {
        rc = cmd_clear(&cli, &opts, NULL, sub_argc, sub_argv);
    } else if (strcmp(cmd, "cleartext") == 0 || strcmp(cmd, "clear-text") == 0) {
        rc = cmd_clear(&cli, &opts, "text", sub_argc, sub_argv);
    } else if (strcmp(cmd, "clearmedia") == 0 || strcmp(cmd, "clear-media") == 0) {
        rc = cmd_clear(&cli, &opts, "media", sub_argc, sub_argv);
    } else if (strcmp(cmd, "media") == 0) {
        char err[256] = {0};
        if (sub_argc == 1 && (strcmp(sub_argv[0], "-h") == 0 || strcmp(sub_argv[0], "--help") == 0)) {
            puts("usage: face-ctl media");
            rc = 0;
        } else if (sub_argc > 0) {
            rc = print_err("unexpected argument for media: %s", sub_argv[0]);
        } else {
            kag_json_t *res = kag_client_media_state(&cli, effective_rpc_transport(&opts),
                                                     err, sizeof(err));
            if (!res) rc = print_err("%s", err[0] ? err : "media_state failed");
            else { print_json(res, false); kag_json_free(res); rc = 0; }
        }
    } else if (strcmp(cmd, "stopspeak") == 0 || strcmp(cmd, "stop-speak") == 0) {
        rc = cmd_stopspeak(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "preset") == 0) {
        rc = cmd_preset(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "pack") == 0) {
        rc = cmd_pack(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "animate") == 0) {
        rc = cmd_animate(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "anims") == 0) {
        char err[256] = {0};
        if (sub_argc == 1 && (strcmp(sub_argv[0], "-h") == 0 || strcmp(sub_argv[0], "--help") == 0)) {
            puts("usage: face-ctl anims");
            rc = 0;
        } else if (sub_argc > 0) {
            rc = print_err("unexpected argument for anims: %s", sub_argv[0]);
        } else {
            rc = finish_reply(kag_client_animations(&cli, effective_rpc_transport(&opts),
                                                    err, sizeof(err)), err, true);
        }
    } else if (strcmp(cmd, "stop-anim") == 0 || strcmp(cmd, "stopanim") == 0) {
        char err[256] = {0};
        if (sub_argc == 1 && (strcmp(sub_argv[0], "-h") == 0 || strcmp(sub_argv[0], "--help") == 0)) {
            puts("usage: face-ctl stop-anim");
            rc = 0;
        } else if (sub_argc > 0) {
            rc = print_err("unexpected argument for stop-anim: %s", sub_argv[0]);
        } else {
            rc = finish_reply(kag_client_stop_anim(&cli, effective_rpc_transport(&opts),
                                                   err, sizeof(err)), err, false);
        }
    } else if (strcmp(cmd, "show") == 0) {
        rc = cmd_show(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "snapshot") == 0 || strcmp(cmd, "photo") == 0) {
        rc = cmd_capture_jpeg(&cli, false, sub_argc, sub_argv);
    } else if (strcmp(cmd, "screenshot") == 0) {
        rc = cmd_capture_jpeg(&cli, true, sub_argc, sub_argv);
    } else if (strcmp(cmd, "mirror") == 0) {
        rc = cmd_mirror(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "stream-url") == 0) {
        rc = cmd_stream_url(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "mic") == 0) {
        rc = cmd_mic(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "speak") == 0) {
        rc = cmd_speak(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "ptt") == 0) {
        rc = cmd_ptt(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "clock") == 0) {
        rc = cmd_clock(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "settings") == 0) {
        rc = cmd_settings(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "timeout") == 0) {
        rc = cmd_timeout(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "sleep") == 0 || strcmp(cmd, "wake") == 0 || strcmp(cmd, "hud") == 0) {
        rc = cmd_sleep_wake_hud(&cli, cmd, sub_argc, sub_argv);
    } else if (strcmp(cmd, "sd") == 0) {
        rc = cmd_sd(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "auth") == 0) {
        rc = cmd_auth(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "ota") == 0) {
        rc = cmd_ota(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "vision") == 0) {
        rc = cmd_vision(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "voice") == 0) {
        rc = cmd_voice(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "activity") == 0) {
        rc = cmd_activity(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "perform") == 0) {
        rc = cmd_perform(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "profile") == 0) {
        rc = cmd_profile(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "agents") == 0 || strcmp(cmd, "agent") == 0) {
        rc = cmd_agents(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "prompt") == 0) {
        rc = cmd_prompt(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "widget") == 0) {
        rc = cmd_widget(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "display-stream") == 0 || strcmp(cmd, "display") == 0) {
        rc = cmd_display_stream(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "mind") == 0) {
        rc = cmd_mind(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "canvas") == 0) {
        rc = cmd_canvas(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "desk-look") == 0) {
        rc = cmd_desk_look(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "synth") == 0) {
        rc = cmd_synth(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "sense") == 0) {
        rc = cmd_sense(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "world") == 0) {
        rc = cmd_world(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "scrapbook") == 0) {
        rc = cmd_scrapbook(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "hw") == 0) {
        rc = cmd_hw(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "ruview") == 0) {
        rc = cmd_ruview(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "launcher") == 0) {
        rc = cmd_launcher(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "c6-ota") == 0) {
        rc = cmd_c6_ota(&cli, sub_argc, sub_argv);
    } else if (strcmp(cmd, "events") == 0) {
        rc = cmd_events(&cli, &opts, sub_argc, sub_argv);
    } else if (strcmp(cmd, "raw") == 0) {
        rc = cmd_raw(&cli, &opts, sub_argc, sub_argv);
    } else {
        rc = print_err("unknown command: %s (run with --help)", cmd);
    }

    kag_client_close(&cli);
    free(sub_argv);
    return rc;
}
