/*
 * face_os.c — Pure-C11 Kagamian OS host companion daemon.
 *
 * Heartbeats the on-device app launcher, registers host apps, and listens on
 * TCP :5555 for app_launch events so Voice Chat, Live Stream, Desk Look,
 * Next Face, Glass Mind, and custom --app commands can run on this computer.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_client.h"
#include "kag_json.h"
#include "kag_net.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FACE_OS_MAX_CUSTOM 4
#define FACE_OS_MAX_MANAGED 8
#define FACE_OS_HEARTBEAT_MS 8000

typedef struct {
    char id[24];
    char label[16];
    char icon[16];
    char color[16];
    char cmd[256];
} custom_app_t;

typedef struct {
    char id[24];
    pid_t pid;
    bool used;
} managed_child_t;

typedef struct {
    char host[256];
    uint16_t http_port;
    uint16_t tcp_port;
    char token[256];
    char host_name[64];
    bool demo;
    bool once;
    bool dry_run;
    int timeout_s;
    custom_app_t apps[FACE_OS_MAX_CUSTOM];
    int app_count;
} face_os_cfg_t;

static volatile sig_atomic_t g_stop_sig = 0;
static managed_child_t g_children[FACE_OS_MAX_MANAGED];
static char g_bin_dir[PATH_MAX];
static int g_pack_idx = 0;

static const char *const k_presets[] = {
    "classic", "kosmo-bot", "neon-fox", "mochi-cat", "cyberbot", "retro-crt", "slime-spirit"
};
static const size_t k_preset_count = sizeof(k_presets) / sizeof(k_presets[0]);

static void handle_stop_signal(int sig)
{
    g_stop_sig = sig;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)signal(SIGPIPE, SIG_IGN);
}

static void print_help(void)
{
    puts("usage: face-os [OPTIONS]\n"
         "\n"
         "Kagamian OS host companion daemon (pure C11).\n"
         "Heartbeats the on-device launcher and handles host app launches.\n"
         "\n"
         "Options:\n"
         "  --host HOST              Board hostname or IP (default: kagamian.local)\n"
         "  --port PORT              HTTP port (default: 80)\n"
         "  --tcp-port PORT          TCP JSON event port (default: 5555)\n"
         "  --token TOK              Optional Bearer / TCP auth token\n"
         "  --host-name NAME         Companion name shown on the launcher\n"
         "  --demo                   Use demo/tts-test child commands\n"
         "  --once                   Heartbeat + register apps, then exit\n"
         "  --timeout SEC            Stop after SEC seconds (0 = run until signal)\n"
         "  --dry-run                Validate config and print JSON, no network\n"
         "  --app ID:LABEL:ICON:COLOR:CMD\n"
         "                           Register a custom host app (repeatable, max 4)\n"
         "  -h, --help               Show this help and exit");
}

static bool parse_u16(const char *s, uint16_t *out)
{
    if (s == NULL || s[0] == '\0' || out == NULL) return false;
    char *end = NULL;
    errno = 0;
    const long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < 1 || v > 65535) return false;
    *out = (uint16_t)v;
    return true;
}

static bool parse_int_nonneg(const char *s, int *out)
{
    if (s == NULL || s[0] == '\0' || out == NULL) return false;
    char *end = NULL;
    errno = 0;
    const long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < 0 || v > 86400) return false;
    *out = (int)v;
    return true;
}

static bool copy_field(char *dst, size_t cap, const char *src, size_t n)
{
    if (dst == NULL || cap == 0 || src == NULL) return false;
    if (n == 0 || n >= cap) return false;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return true;
}

static bool parse_custom_app(const char *spec, custom_app_t *out)
{
    if (spec == NULL || out == NULL) return false;
    memset(out, 0, sizeof(*out));
    const char *p = spec;
    const char *c1 = strchr(p, ':');
    if (c1 == NULL) return false;
    const char *c2 = strchr(c1 + 1, ':');
    if (c2 == NULL) return false;
    const char *c3 = strchr(c2 + 1, ':');
    if (c3 == NULL) return false;
    const char *c4 = strchr(c3 + 1, ':');
    if (c4 == NULL) return false;
    if (!copy_field(out->id, sizeof(out->id), p, (size_t)(c1 - p))) return false;
    if (!copy_field(out->label, sizeof(out->label), c1 + 1, (size_t)(c2 - c1 - 1))) return false;
    if (!copy_field(out->icon, sizeof(out->icon), c2 + 1, (size_t)(c3 - c2 - 1))) return false;
    if (!copy_field(out->color, sizeof(out->color), c3 + 1, (size_t)(c4 - c3 - 1))) return false;
    if (c4[1] == '\0') return false;
    snprintf(out->cmd, sizeof(out->cmd), "%s", c4 + 1);
    return out->id[0] != '\0' && out->label[0] != '\0' && out->cmd[0] != '\0';
}

static void default_host_name(char *out, size_t cap)
{
    if (out == NULL || cap == 0) return;
    out[0] = '\0';
    if (gethostname(out, cap) != 0 || out[0] == '\0') {
        snprintf(out, cap, "host");
    }
    out[cap - 1] = '\0';
}

static void resolve_bin_dir(const char *argv0)
{
    g_bin_dir[0] = '\0';
    char self[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n > 0) {
        self[n] = '\0';
        char *slash = strrchr(self, '/');
        if (slash != NULL) {
            *slash = '\0';
            snprintf(g_bin_dir, sizeof(g_bin_dir), "%s", self);
            return;
        }
    }
    if (argv0 != NULL) {
        const char *slash = strrchr(argv0, '/');
        if (slash != NULL) {
            const size_t len = (size_t)(slash - argv0);
            if (len > 0 && len < sizeof(g_bin_dir)) {
                memcpy(g_bin_dir, argv0, len);
                g_bin_dir[len] = '\0';
                return;
            }
        }
    }
    snprintf(g_bin_dir, sizeof(g_bin_dir), "tools/bin");
}

static void sibling_bin(const char *name, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", g_bin_dir[0] ? g_bin_dir : "tools/bin", name);
}

static int print_dry_run(const face_os_cfg_t *cfg)
{
    kag_json_t *root = kag_json_object();
    if (root == NULL) return 1;
    kag_json_obj_set_bool(root, "ok", true);
    kag_json_obj_set_bool(root, "dry_run", true);
    kag_json_obj_set_str(root, "host", cfg->host);
    kag_json_obj_set_int(root, "port", cfg->http_port);
    kag_json_obj_set_int(root, "tcp_port", cfg->tcp_port);
    kag_json_obj_set_str(root, "host_name", cfg->host_name);
    kag_json_obj_set_bool(root, "demo", cfg->demo);
    kag_json_obj_set_bool(root, "once", cfg->once);
    kag_json_obj_set_int(root, "timeout_s", cfg->timeout_s);
    kag_json_t *apps = kag_json_array();
    kag_json_t *next = kag_json_object();
    kag_json_obj_set_str(next, "id", "next_pack");
    kag_json_obj_set_str(next, "label", "Next Face");
    kag_json_obj_set_str(next, "icon", "sparkle");
    kag_json_obj_set_str(next, "color", "#A855F7");
    kag_json_obj_set_str(next, "kind", "host");
    kag_json_arr_push(apps, next);
    for (int i = 0; i < cfg->app_count; i++) {
        kag_json_t *a = kag_json_object();
        kag_json_obj_set_str(a, "id", cfg->apps[i].id);
        kag_json_obj_set_str(a, "label", cfg->apps[i].label);
        kag_json_obj_set_str(a, "icon", cfg->apps[i].icon);
        kag_json_obj_set_str(a, "color", cfg->apps[i].color);
        kag_json_obj_set_str(a, "cmd", cfg->apps[i].cmd);
        kag_json_obj_set_str(a, "kind", "host");
        kag_json_arr_push(apps, a);
    }
    kag_json_obj_set(root, "apps", apps);
    char *s = kag_json_stringify(root);
    kag_json_free(root);
    if (s == NULL) return 1;
    puts(s);
    free(s);
    return 0;
}

static kag_json_t *post_app(kag_client_t *cli, kag_json_t *body)
{
    char err[256] = { 0 };
    kag_json_t *res = kag_client_launcher_app(cli, body, err, sizeof(err));
    if (res == NULL && !g_stop_sig) {
        struct timespec ts = { 0, 150000000L };
        nanosleep(&ts, NULL);
        memset(err, 0, sizeof(err));
        res = kag_client_launcher_app(cli, body, err, sizeof(err));
    }
    if (res == NULL && !g_stop_sig) {
        fprintf(stderr, "face-os: launcher app update failed: %s\n", err[0] ? err : "unknown");
    }
    return res;
}

static void set_status_toast(kag_client_t *cli, const char *msg)
{
    kag_json_t *body = kag_json_object();
    if (body == NULL) return;
    kag_json_obj_set_str(body, "status", msg ? msg : "");
    char err[256] = { 0 };
    kag_json_t *res = kag_client_launcher_set(cli, body, err, sizeof(err));
    kag_json_free(body);
    kag_json_free(res);
}

static void set_app_running(kag_client_t *cli, const char *id, bool running, const char *badge)
{
    kag_json_t *body = kag_json_object();
    if (body == NULL) return;
    kag_json_obj_set_str(body, "id", id);
    kag_json_obj_set_bool(body, "running", running);
    kag_json_obj_set_str(body, "badge", badge ? badge : "");
    kag_json_t *res = post_app(cli, body);
    kag_json_free(body);
    kag_json_free(res);
}

static bool send_heartbeat(kag_client_t *cli, const char *host_name)
{
    kag_json_t *body = kag_json_object();
    if (body == NULL) return false;
    kag_json_obj_set_bool(body, "heartbeat", true);
    kag_json_obj_set_str(body, "host_name", host_name);
    kag_json_t *res = post_app(cli, body);
    kag_json_free(body);
    const bool ok = (res != NULL && kag_json_get_bool(res, "ok", false));
    kag_json_free(res);
    return ok;
}

static bool register_host_app(kag_client_t *cli, const char *id, const char *label,
                              const char *icon, const char *color)
{
    kag_json_t *body = kag_json_object();
    if (body == NULL) return false;
    kag_json_obj_set_str(body, "id", id);
    kag_json_obj_set_str(body, "label", label);
    kag_json_obj_set_str(body, "icon", icon);
    kag_json_obj_set_str(body, "color", color);
    kag_json_obj_set_str(body, "kind", "host");
    kag_json_obj_set_bool(body, "running", false);
    kag_json_t *res = post_app(cli, body);
    kag_json_free(body);
    const bool ok = (res != NULL && kag_json_get_bool(res, "ok", false));
    kag_json_free(res);
    return ok;
}

static managed_child_t *find_child(const char *id)
{
    for (int i = 0; i < FACE_OS_MAX_MANAGED; i++) {
        if (g_children[i].used && strcmp(g_children[i].id, id) == 0) return &g_children[i];
    }
    return NULL;
}

static managed_child_t *alloc_child_slot(void)
{
    for (int i = 0; i < FACE_OS_MAX_MANAGED; i++) {
        if (!g_children[i].used) return &g_children[i];
    }
    return NULL;
}

static void stop_child(managed_child_t *ch)
{
    if (ch == NULL || !ch->used) return;
    if (ch->pid > 0) {
        (void)kill(ch->pid, SIGTERM);
        for (int i = 0; i < 20; i++) {
            int st = 0;
            const pid_t r = waitpid(ch->pid, &st, WNOHANG);
            if (r == ch->pid || (r < 0 && errno == ECHILD)) break;
            struct timespec ts = { 0, 50000000L };
            nanosleep(&ts, NULL);
        }
        (void)kill(ch->pid, SIGKILL);
        (void)waitpid(ch->pid, NULL, 0);
    }
    ch->used = false;
    ch->pid = -1;
    ch->id[0] = '\0';
}

static void stop_all_children(void)
{
    for (int i = 0; i < FACE_OS_MAX_MANAGED; i++) {
        if (g_children[i].used) stop_child(&g_children[i]);
    }
}

static pid_t spawn_argv(char *const argv[])
{
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGTERM, SIG_DFL);
        execvp(argv[0], argv);
        _exit(127);
    }
    return pid;
}

static pid_t spawn_shell(const char *cmd)
{
    char *argv[] = { (char *)"/bin/sh", (char *)"-c", (char *)cmd, NULL };
    return spawn_argv(argv);
}

static bool start_managed(kag_client_t *cli, const char *id, char *const argv[], const char *shell_cmd)
{
    managed_child_t *existing = find_child(id);
    if (existing != NULL) {
        stop_child(existing);
        set_app_running(cli, id, false, "");
        set_status_toast(cli, "Stopped");
        return true;
    }
    managed_child_t *slot = alloc_child_slot();
    if (slot == NULL) {
        set_status_toast(cli, "Too many host apps");
        return false;
    }
    const pid_t pid = (shell_cmd != NULL) ? spawn_shell(shell_cmd) : spawn_argv(argv);
    if (pid < 0) {
        set_status_toast(cli, "Launch failed");
        return false;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->pid = pid;
    snprintf(slot->id, sizeof(slot->id), "%s", id);
    set_app_running(cli, id, true, "LIVE");
    set_status_toast(cli, "Running");
    return true;
}

static void reap_children(kag_client_t *cli)
{
    for (int i = 0; i < FACE_OS_MAX_MANAGED; i++) {
        if (!g_children[i].used || g_children[i].pid <= 0) continue;
        int st = 0;
        const pid_t r = waitpid(g_children[i].pid, &st, WNOHANG);
        if (r == g_children[i].pid || (r < 0 && errno == ECHILD)) {
            char id[24];
            memcpy(id, g_children[i].id, sizeof(id));
            id[sizeof(id) - 1] = '\0';
            g_children[i].used = false;
            g_children[i].pid = -1;
            set_app_running(cli, id, false, "");
        }
    }
}

static void run_quick_argv(char *const argv[])
{
    const pid_t pid = spawn_argv(argv);
    if (pid < 0) return;
    managed_child_t *slot = alloc_child_slot();
    if (slot == NULL) {
        (void)waitpid(pid, NULL, 0);
        return;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->pid = pid;
    snprintf(slot->id, sizeof(slot->id), "quick");
}

static void handle_launch(kag_client_t *cli, face_os_cfg_t *cfg, const char *id)
{
    if (id == NULL || id[0] == '\0') return;

    if (strcmp(id, "voice_chat") == 0) {
        char bin[PATH_MAX];
        sibling_bin("face-voice", bin, sizeof(bin));
        if (cfg->demo) {
            char *argv[] = { bin, (char *)"--host", cfg->host, (char *)"--tts-test", NULL };
            (void)start_managed(cli, id, argv, NULL);
        } else {
            char *argv[] = { bin, (char *)"--host", cfg->host, (char *)"--duplex",
                             (char *)"--chat", NULL };
            (void)start_managed(cli, id, argv, NULL);
        }
        return;
    }
    if (strcmp(id, "screen_stream") == 0) {
        char bin[PATH_MAX];
        sibling_bin("face-stream", bin, sizeof(bin));
        char *argv[] = { bin, (char *)"--host", cfg->host, (char *)"--demo",
                         (char *)"--pip", (char *)"--seconds", (char *)"12", NULL };
        (void)start_managed(cli, id, argv, NULL);
        return;
    }
    if (strcmp(id, "desk_look") == 0) {
        char bin[PATH_MAX];
        sibling_bin("face-desk", bin, sizeof(bin));
        char *argv[] = { bin, (char *)"--host", cfg->host, (char *)"--look",
                         (char *)"--no-wait", NULL };
        run_quick_argv(argv);
        set_status_toast(cli, "Desk Look");
        return;
    }
    if (strcmp(id, "next_pack") == 0) {
        char bin[PATH_MAX];
        sibling_bin("face-ctl", bin, sizeof(bin));
        const char *preset = k_presets[g_pack_idx % (int)k_preset_count];
        g_pack_idx++;
        char *argv[] = { bin, (char *)"--host", cfg->host, (char *)"preset",
                         (char *)"load", (char *)preset, NULL };
        run_quick_argv(argv);
        set_app_running(cli, "next_pack", false, preset);
        set_status_toast(cli, preset);
        return;
    }
    if (strcmp(id, "mind") == 0) {
        kag_json_t *nodes = kag_json_array();
        kag_json_t *n0 = kag_json_object();
        kag_json_obj_set_str(n0, "id", "host");
        kag_json_obj_set_str(n0, "label", cfg->host_name);
        kag_json_obj_set_str(n0, "kind", "agent");
        kag_json_obj_set_str(n0, "state", "working");
        kag_json_obj_set_str(n0, "subtitle", "face-os");
        kag_json_arr_push(nodes, n0);
        kag_json_t *n1 = kag_json_object();
        kag_json_obj_set_str(n1, "id", "link");
        kag_json_obj_set_str(n1, "label", "Launcher");
        kag_json_obj_set_str(n1, "kind", "file");
        kag_json_obj_set_str(n1, "state", "active");
        kag_json_arr_push(nodes, n1);
        kag_json_t *edges = kag_json_array();
        kag_json_t *e0 = kag_json_object();
        kag_json_obj_set_str(e0, "from", "host");
        kag_json_obj_set_str(e0, "to", "link");
        kag_json_obj_set_str(e0, "kind", "link");
        kag_json_arr_push(edges, e0);
        char err[256] = { 0 };
        kag_json_t *res = kag_client_mind(cli, "mind", "Host Status", nodes, edges, NULL, false,
                                          err, sizeof(err));
        kag_json_free(nodes);
        kag_json_free(edges);
        kag_json_free(res);
        set_status_toast(cli, "Glass Mind");
        return;
    }

    for (int i = 0; i < cfg->app_count; i++) {
        if (strcmp(cfg->apps[i].id, id) == 0) {
            (void)start_managed(cli, id, NULL, cfg->apps[i].cmd);
            return;
        }
    }
}

static int parse_args(int argc, char **argv, face_os_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->host, sizeof(cfg->host), "%s", KAG_DEFAULT_HOST);
    cfg->http_port = (uint16_t)KAG_DEFAULT_HTTP_PORT;
    cfg->tcp_port = (uint16_t)KAG_DEFAULT_TCP_PORT;
    default_host_name(cfg->host_name, sizeof(cfg->host_name));

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_help();
            return 1;
        }
        if (strcmp(a, "--demo") == 0) {
            cfg->demo = true;
            continue;
        }
        if (strcmp(a, "--once") == 0) {
            cfg->once = true;
            continue;
        }
        if (strcmp(a, "--dry-run") == 0) {
            cfg->dry_run = true;
            continue;
        }
        if (i + 1 >= argc && (strcmp(a, "--host") == 0 || strcmp(a, "--port") == 0 ||
                              strcmp(a, "--tcp-port") == 0 || strcmp(a, "--token") == 0 ||
                              strcmp(a, "--host-name") == 0 || strcmp(a, "--timeout") == 0 ||
                              strcmp(a, "--app") == 0)) {
            fprintf(stderr, "face-os: missing value for %s\n", a);
            return -1;
        }
        if (strcmp(a, "--host") == 0) {
            snprintf(cfg->host, sizeof(cfg->host), "%s", argv[++i]);
        } else if (strcmp(a, "--port") == 0) {
            if (!parse_u16(argv[++i], &cfg->http_port)) {
                fprintf(stderr, "face-os: invalid --port\n");
                return -1;
            }
        } else if (strcmp(a, "--tcp-port") == 0) {
            if (!parse_u16(argv[++i], &cfg->tcp_port)) {
                fprintf(stderr, "face-os: invalid --tcp-port\n");
                return -1;
            }
        } else if (strcmp(a, "--token") == 0) {
            snprintf(cfg->token, sizeof(cfg->token), "%s", argv[++i]);
        } else if (strcmp(a, "--host-name") == 0) {
            snprintf(cfg->host_name, sizeof(cfg->host_name), "%s", argv[++i]);
        } else if (strcmp(a, "--timeout") == 0) {
            if (!parse_int_nonneg(argv[++i], &cfg->timeout_s)) {
                fprintf(stderr, "face-os: invalid --timeout\n");
                return -1;
            }
        } else if (strcmp(a, "--app") == 0) {
            if (cfg->app_count >= FACE_OS_MAX_CUSTOM) {
                fprintf(stderr, "face-os: at most %d --app entries\n", FACE_OS_MAX_CUSTOM);
                return -1;
            }
            if (!parse_custom_app(argv[++i], &cfg->apps[cfg->app_count])) {
                fprintf(stderr, "face-os: invalid --app (want ID:LABEL:ICON:COLOR:CMD)\n");
                return -1;
            }
            cfg->app_count++;
        } else {
            fprintf(stderr, "face-os: unknown option: %s\n", a);
            return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    face_os_cfg_t cfg;
    const int pr = parse_args(argc, argv, &cfg);
    if (pr > 0) return 0;
    if (pr < 0) return 2;

    resolve_bin_dir(argv[0]);
    if (cfg.dry_run) return print_dry_run(&cfg);

    install_signals();

    kag_client_t cli;
    kag_client_init(&cli, cfg.host, cfg.tcp_port, cfg.http_port,
                    cfg.token[0] ? cfg.token : NULL, 8000);

    if (!send_heartbeat(&cli, cfg.host_name)) {
        fprintf(stderr, "face-os: initial heartbeat failed\n");
        kag_client_close(&cli);
        return 1;
    }
    (void)register_host_app(&cli, "next_pack", "Next Face", "sparkle", "#A855F7");
    for (int i = 0; i < cfg.app_count; i++) {
        (void)register_host_app(&cli, cfg.apps[i].id, cfg.apps[i].label,
                                cfg.apps[i].icon, cfg.apps[i].color);
    }

    if (cfg.once && cfg.timeout_s <= 0) {
        kag_client_close(&cli);
        return 0;
    }

    kag_event_stream_t es;
    memset(&es, 0, sizeof(es));
    es.tcp_fd = -1;
    bool stream_open = false;
    char err[256] = { 0 };
    if (kag_client_event_stream_open(&cli, &es, KAG_TRANSPORT_TCP, 5000, 250,
                                     err, sizeof(err)) == KAG_NET_OK) {
        stream_open = true;
    } else {
        fprintf(stderr, "face-os: TCP event connect failed: %s\n", err[0] ? err : "unknown");
    }

    const int64_t start_ms = kag_monotonic_ms();
    int64_t last_hb = start_ms;
    int64_t last_reconnect = start_ms;

    while (!g_stop_sig) {
        const int64_t now = kag_monotonic_ms();
        if (cfg.timeout_s > 0 && (now - start_ms) >= (int64_t)cfg.timeout_s * 1000) break;

        if ((now - last_hb) >= FACE_OS_HEARTBEAT_MS) {
            (void)send_heartbeat(&cli, cfg.host_name);
            last_hb = now;
        }

        reap_children(&cli);

        if (!stream_open && (now - last_reconnect) >= 1000) {
            memset(err, 0, sizeof(err));
            if (kag_client_event_stream_open(&cli, &es, KAG_TRANSPORT_TCP, 3000, 250,
                                             err, sizeof(err)) == KAG_NET_OK) {
                stream_open = true;
            }
            last_reconnect = now;
        }

        if (stream_open) {
            kag_json_t *ev = NULL;
            const int rc = kag_client_event_stream_recv(&es, 250, &ev);
            if (rc == KAG_NET_OK && ev != NULL) {
                const char *ename = kag_json_get_str(ev, "event", "");
                if (strcmp(ename, "app_launch") == 0) {
                    handle_launch(&cli, &cfg, kag_json_get_str(ev, "id", ""));
                }
                kag_json_free(ev);
            } else if (rc != KAG_NET_TIMEOUT && rc != KAG_NET_OK) {
                kag_client_event_stream_close(&es);
                stream_open = false;
                last_reconnect = now;
            }
        } else {
            struct timespec ts = { 0, 200000000L };
            nanosleep(&ts, NULL);
        }
    }

    stop_all_children();
    if (stream_open) kag_client_event_stream_close(&es);
    kag_client_close(&cli);
    return 0;
}
