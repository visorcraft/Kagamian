/*
 * face_ruview.c — Pure-C11 RuView Wi-Fi CSI simulator, watcher & poke utility.
 *
 * Modes:
 *   --simulate   Stream synthetic ADR-018 raw CSI frames (UDP :5005) with
 *                configurable breathing, heart rate, person count & fall spike.
 *   --watch      Poll GET /api/ruview periodically and print live telemetry.
 *   --poke       Send bounded 10..50 Hz empty UDP datagrams to keep AP frames flowing.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "kag_client.h"
#include "kag_json.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define ADR018_MAGIC        0xC5110001u
#define ADR018_HDR_LEN      20u
#define ADR018_DEFAULT_SC   64u
#define POSE3D_MAGIC        0xC5110006u
#define POSE3D_HDR_LEN      16u
#define POSE3D_JOINTS       17u
#define POSE3D_REC_LEN      (4u + POSE3D_JOINTS * 6u) /* 106 bytes */

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool parse_double_opt(const char *s, double *out) {
    if (!s || !s[0]) return false;
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || !end || *end != '\0' || !isfinite(v)) return false;
    *out = v;
    return true;
}

static bool parse_int_opt(const char *s, int *out) {
    if (!s || !s[0]) return false;
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < -2147483647L || v > 2147483647L) return false;
    *out = (int)v;
    return true;
}

static void sleep_ms_interruptible(int ms) {
    if (ms <= 0) return;
    struct timespec req = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (!g_stop && nanosleep(&req, &req) == -1 && errno == EINTR) {}
}

static int open_udp_target(const char *host, int port, struct sockaddr_storage *addr_out,
                           socklen_t *addr_len_out) {
    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    int rc = getaddrinfo(host, port_s, &hints, &res);
    if (rc != 0 || !res) {
        fprintf(stderr, "face-ruview: resolve %s:%d failed: %s\n",
                host, port, gai_strerror(rc));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *it = res; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd >= 0) {
            if (connect(fd, it->ai_addr, it->ai_addrlen) == 0) {
                memcpy(addr_out, it->ai_addr, it->ai_addrlen);
                *addr_len_out = it->ai_addrlen;
                break;
            }
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    if (fd < 0) {
        fprintf(stderr, "face-ruview: socket() failed: %s\n", strerror(errno));
    }
    return fd;
}

static size_t build_sim_frame(uint8_t *out, uint8_t node_id, uint16_t n_sc,
                              uint32_t seq, double t_s, int persons,
                              double br_bpm, double hr_bpm, bool fall_spike,
                              uint32_t *rng) {
    wr_u32_le(out + 0, ADR018_MAGIC);
    out[4] = node_id;
    out[5] = 1u;
    wr_u16_le(out + 6, n_sc);
    wr_u32_le(out + 8, 2412u);
    wr_u32_le(out + 12, seq);
    out[16] = (uint8_t)(-52);
    out[17] = (uint8_t)(-92);
    out[18] = 1u; /* HE-SU */
    out[19] = 0u;

    const double br_hz = br_bpm / 60.0;
    const double hr_hz = hr_bpm / 60.0;
    for (uint16_t i = 0; i < n_sc; i++) {
        *rng = (*rng) * 1664525u + 1013904223u;
        double noise = ((double)((int32_t)(*rng >> 24) - 128)) * 0.002;
        double phase = 0.25 * sin((double)i * 0.13) + noise;
        double amp = 48.0 + 8.0 * cos((double)i * 0.20);
        if (fall_spike) {
            phase += ((seq & 1u) == 0u) ? 1.85 : -1.85;
            amp += 12.0;
        } else if (persons > 0) {
            for (int p = 0; p < persons && p < 4; p++) {
                uint16_t sc0 = (uint16_t)(8u + p * 14u);
                uint16_t sc1 = (uint16_t)(sc0 + 10u);
                if (i >= sc0 && i < sc1) {
                    double po = (double)p * 1.1;
                    phase += 0.36 * sin(2.0 * M_PI * br_hz * t_s + po)
                           + 0.14 * sin(2.0 * M_PI * hr_hz * t_s + po);
                    amp += 6.0 * sin(2.0 * M_PI * br_hz * t_s + po);
                }
            }
        }
        double iv = amp * cos(phase);
        double qv = amp * sin(phase);
        if (iv > 120.0) iv = 120.0;
        if (iv < -120.0) iv = -120.0;
        if (qv > 120.0) qv = 120.0;
        if (qv < -120.0) qv = -120.0;
        out[ADR018_HDR_LEN + i * 2u] = (uint8_t)(int8_t)iv;
        out[ADR018_HDR_LEN + i * 2u + 1u] = (uint8_t)(int8_t)qv;
    }
    return ADR018_HDR_LEN + (size_t)n_sc * 2u;
}

static void wr_i16_le(uint8_t *p, int16_t v) {
    wr_u16_le(p, (uint16_t)v);
}

static size_t build_pose3d_frame(uint8_t *out, uint8_t node_id, uint32_t seq,
                                 uint32_t ts_ms, int persons, double t_s,
                                 double br_bpm, bool fall_spike) {
    if (persons < 0) persons = 0;
    if (persons > 4) persons = 4;
    uint8_t flags = (persons > 0 ? 1u : 0u) | (fall_spike ? 2u : 0u);
    wr_u32_le(out + 0, POSE3D_MAGIC);
    out[4] = node_id;
    out[5] = (uint8_t)persons;
    out[6] = flags;
    out[7] = 0u;
    wr_u32_le(out + 8, seq);
    wr_u32_le(out + 12, ts_ms);

    const double br_hz = br_bpm / 60.0;
    for (int p = 0; p < persons; p++) {
        uint8_t *rec = out + POSE3D_HDR_LEN + (size_t)p * POSE3D_REC_LEN;
        bool fallen = fall_spike && (p == 0);
        rec[0] = (uint8_t)p;
        rec[1] = 92u;
        rec[2] = fallen ? 2u : 3u; /* 2=fallen, 3=walk/wave */
        rec[3] = 0u;

        double base_x = (persons == 1) ? 0.0 : ((p % 2 == 0) ? -750.0 : 750.0);
        double base_z = (persons <= 2) ? 0.0 : ((p < 2) ? -550.0 : 550.0);
        double walk_x = base_x + 280.0 * sin(t_s * 0.8 + p * 1.9);
        double walk_z = base_z + 240.0 * cos(t_s * 0.6 + p * 1.4);
        double br = 40.0 * sin(2.0 * M_PI * br_hz * t_s + p * 1.2);
        double wave = 240.0 * sin(t_s * 3.2 + p * 1.7);
        double stride = 140.0 * sin(t_s * 2.2 + p * 1.5);

        /* COCO-17 in mm (x in [-2000..2000], y in [0..2175], z in [-2000..2000]) */
        double jx[17] = {
            walk_x, walk_x - 45, walk_x + 45, walk_x - 85, walk_x + 85,
            walk_x - 220, walk_x + 220,
            walk_x - 360, walk_x + 360 + wave * 0.4,
            walk_x - 440, walk_x + 440 + wave,
            walk_x - 140, walk_x + 140,
            walk_x - 180, walk_x + 180,
            walk_x - 200, walk_x + 200
        };
        double jy[17] = {
            1560 + br * 0.3, 1595, 1595, 1560, 1560,
            1290 + br, 1290 + br,
            1020 + (p == 0 ? 180 : 0), 1080 + fabs(wave) * 1.4,
            780 + (p == 0 ? 450 + wave * 0.7 : 0), 1320 + wave * 0.9,
            840, 840,
            465, 465,
            45, 45
        };
        double jz[17] = {
            walk_z, walk_z - 50, walk_z - 50, walk_z, walk_z,
            walk_z, walk_z,
            walk_z + stride * 0.5, walk_z - stride * 0.5,
            walk_z + stride * 0.9, walk_z - 120,
            walk_z, walk_z,
            walk_z + stride * 0.6, walk_z - stride * 0.6,
            walk_z + stride, walk_z - stride
        };

        for (size_t j = 0; j < POSE3D_JOINTS; j++) {
            double x = jx[j], y = jy[j], z = jz[j];
            if (fallen) {
                double dy = y - 60.0;
                double dz = z - walk_z;
                y = 140.0 + dy * 0.1736 - dz * 0.9848;
                z = walk_z + dy * 0.9848 + dz * 0.1736 - 600.0;
            }
            if (x < -2000.0) x = -2000.0;
            if (x > 2000.0) x = 2000.0;
            if (y < 0.0) y = 0.0;
            if (y > 2175.0) y = 2175.0;
            if (z < -2000.0) z = -2000.0;
            if (z > 2000.0) z = 2000.0;
            uint8_t *jp = rec + 4u + j * 6u;
            wr_i16_le(jp + 0, (int16_t)x);
            wr_i16_le(jp + 2, (int16_t)y);
            wr_i16_le(jp + 4, (int16_t)z);
        }
    }
    return POSE3D_HDR_LEN + (size_t)persons * POSE3D_REC_LEN;
}

static void print_usage(void) {
    puts("usage: face-ruview (--simulate | --pose3d | --watch | --poke) [OPTIONS]");
    puts("");
    puts("Options:");
    puts("  --host HOST         Board hostname or IP (default: KAGAMIAN_HOST/FACE_HOST or kagamian.local)");
    puts("  --http-port PORT    HTTP port for --watch (default: 80)");
    puts("  --port PORT         UDP target port for --simulate/--pose3d/--poke (default: 5005)");
    puts("  --token TOKEN       Optional Bearer token (or FACE_TOKEN / KAGAMIAN_TOKEN)");
    puts("  --seconds SEC       Duration in seconds (default: 10)");
    puts("  --hz N              Packet rate 5..50 Hz (default: 20)");
    puts("  --persons N         Simulated person count 0..4 (default: 1)");
    puts("  --br BPM            Simulated breathing rate BPM (default: 16)");
    puts("  --hr BPM            Simulated heart rate BPM (default: 72)");
    puts("  --fall              Inject a fall acceleration spike / posture near end");
    puts("  --node-id N         Simulated ADR-018/POSE3D node_id 1..7 (default: 1)");
    puts("  --dry-run           Generate & validate frames offline without opening sockets");
    puts("  -h, --help          Show this help and exit");
}

int main(int argc, char **argv) {
    const char *host = getenv("FACE_HOST");
    if (!host || !host[0]) host = getenv("KAGAMIAN_HOST");
    if (!host || !host[0]) host = "kagamian.local";
    const char *token = getenv("FACE_TOKEN");
    if (!token || !token[0]) token = getenv("KAGAMIAN_TOKEN");

    int http_port = 80;
    int udp_port = 5005;
    double seconds = 10.0;
    int hz = 20;
    int persons = 1;
    double br_bpm = 16.0;
    double hr_bpm = 72.0;
    bool fall_mode = false;
    int node_id = 1;
    bool dry_run = false;
    bool mode_sim = false;
    bool mode_pose = false;
    bool mode_watch = false;
    bool mode_poke = false;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(a, "--simulate") == 0) {
            mode_sim = true;
        } else if (strcmp(a, "--pose3d") == 0) {
            mode_pose = true;
        } else if (strcmp(a, "--watch") == 0) {
            mode_watch = true;
        } else if (strcmp(a, "--poke") == 0) {
            mode_poke = true;
        } else if (strcmp(a, "--fall") == 0) {
            fall_mode = true;
        } else if (strcmp(a, "--dry-run") == 0) {
            dry_run = true;
        } else if (strcmp(a, "--host") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(a, "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (strcmp(a, "--http-port") == 0 && i + 1 < argc) {
            if (!parse_int_opt(argv[++i], &http_port) || http_port < 1 || http_port > 65535) {
                fprintf(stderr, "face-ruview: invalid --http-port\n");
                return 2;
            }
        } else if (strcmp(a, "--port") == 0 && i + 1 < argc) {
            if (!parse_int_opt(argv[++i], &udp_port) || udp_port < 1 || udp_port > 65535) {
                fprintf(stderr, "face-ruview: invalid --port\n");
                return 2;
            }
        } else if (strcmp(a, "--seconds") == 0 && i + 1 < argc) {
            if (!parse_double_opt(argv[++i], &seconds) || seconds <= 0.0 || seconds > 3600.0) {
                fprintf(stderr, "face-ruview: invalid --seconds\n");
                return 2;
            }
        } else if (strcmp(a, "--hz") == 0 && i + 1 < argc) {
            if (!parse_int_opt(argv[++i], &hz) || hz < 5 || hz > 50) {
                fprintf(stderr, "face-ruview: invalid --hz (5..50)\n");
                return 2;
            }
        } else if (strcmp(a, "--persons") == 0 && i + 1 < argc) {
            if (!parse_int_opt(argv[++i], &persons) || persons < 0 || persons > 4) {
                fprintf(stderr, "face-ruview: invalid --persons (0..4)\n");
                return 2;
            }
        } else if (strcmp(a, "--br") == 0 && i + 1 < argc) {
            if (!parse_double_opt(argv[++i], &br_bpm) || br_bpm < 4.0 || br_bpm > 40.0) {
                fprintf(stderr, "face-ruview: invalid --br\n");
                return 2;
            }
        } else if (strcmp(a, "--hr") == 0 && i + 1 < argc) {
            if (!parse_double_opt(argv[++i], &hr_bpm) || hr_bpm < 35.0 || hr_bpm > 180.0) {
                fprintf(stderr, "face-ruview: invalid --hr\n");
                return 2;
            }
        } else if (strcmp(a, "--node-id") == 0 && i + 1 < argc) {
            if (!parse_int_opt(argv[++i], &node_id) || node_id < 1 || node_id > 7) {
                fprintf(stderr, "face-ruview: invalid --node-id (1..7)\n");
                return 2;
            }
        } else {
            fprintf(stderr, "face-ruview: unknown or incomplete option: %s\n", a);
            return 2;
        }
    }

    int modes = (mode_sim ? 1 : 0) + (mode_pose ? 1 : 0) + (mode_watch ? 1 : 0) + (mode_poke ? 1 : 0);
    if (modes != 1) {
        fprintf(stderr, "face-ruview: specify exactly one of --simulate, --pose3d, --watch, or --poke\n");
        return 2;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART so blocking HTTP/sleep interrupts promptly */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (mode_pose) {
        int total_frames = (int)(seconds * (double)hz + 0.5);
        if (total_frames < 1) total_frames = 1;
        int interval_ms = 1000 / hz;
        uint8_t frame[POSE3D_HDR_LEN + 4u * POSE3D_REC_LEN];
        int sent = 0;

        int fd = -1;
        struct sockaddr_storage addr;
        socklen_t addr_len = 0;
        memset(&addr, 0, sizeof(addr));
        if (!dry_run) {
            fd = open_udp_target(host, udp_port, &addr, &addr_len);
            if (fd < 0) return 1;
        }

        for (int f = 0; f < total_frames && !g_stop; f++) {
            bool spike = fall_mode && (f >= total_frames - total_frames / 3);
            uint32_t ts_ms = (uint32_t)((double)f * 1000.0 / (double)hz);
            size_t flen = build_pose3d_frame(frame, (uint8_t)node_id, (uint32_t)f,
                                             ts_ms, persons, (double)f / (double)hz,
                                             br_bpm, spike);
            if (!dry_run) {
                ssize_t w = send(fd, frame, flen, 0);
                if (w < 0) {
                    fprintf(stderr, "face-ruview: pose3d send failed at frame %d: %s\n", f, strerror(errno));
                    close(fd);
                    return 1;
                }
                sleep_ms_interruptible(interval_ms);
            }
            sent++;
        }
        if (fd >= 0) close(fd);
        printf("{\"ok\":true,\"mode\":\"pose3d\",\"dry_run\":%s,\"frames\":%d,\"hz\":%d,\"persons\":%d,\"bytes_per_frame\":%zu,\"fall\":%s}\n",
               dry_run ? "true" : "false", sent, hz, persons,
               POSE3D_HDR_LEN + (size_t)persons * POSE3D_REC_LEN,
               fall_mode ? "true" : "false");
        return 0;
    }

    if (mode_sim) {
        int total_frames = (int)(seconds * (double)hz + 0.5);
        if (total_frames < 1) total_frames = 1;
        int interval_ms = 1000 / hz;
        uint8_t frame[ADR018_HDR_LEN + ADR018_DEFAULT_SC * 2u];
        uint32_t rng = 0x12345678u;
        int sent = 0;

        int fd = -1;
        struct sockaddr_storage addr;
        socklen_t addr_len = 0;
        memset(&addr, 0, sizeof(addr));
        if (!dry_run) {
            fd = open_udp_target(host, udp_port, &addr, &addr_len);
            if (fd < 0) return 1;
        }

        for (int f = 0; f < total_frames && !g_stop; f++) {
            bool spike = fall_mode && (f >= total_frames - 8 && f < total_frames - 2);
            size_t flen = build_sim_frame(frame, (uint8_t)node_id, ADR018_DEFAULT_SC,
                                          (uint32_t)f, (double)f / (double)hz,
                                          persons, br_bpm, hr_bpm, spike, &rng);
            if (!dry_run) {
                ssize_t w = send(fd, frame, flen, 0);
                if (w < 0) {
                    fprintf(stderr, "face-ruview: send failed at frame %d: %s\n", f, strerror(errno));
                    close(fd);
                    return 1;
                }
                sleep_ms_interruptible(interval_ms);
            }
            sent++;
        }
        if (fd >= 0) close(fd);
        printf("{\"ok\":true,\"mode\":\"simulate\",\"dry_run\":%s,\"frames\":%d,\"hz\":%d,\"persons\":%d,\"br\":%.1f,\"hr\":%.1f,\"fall\":%s}\n",
               dry_run ? "true" : "false", sent, hz, persons, br_bpm, hr_bpm, fall_mode ? "true" : "false");
        return 0;
    }

    if (mode_poke) {
        int total = (int)(seconds * (double)hz + 0.5);
        if (total < 1) total = 1;
        int interval_ms = 1000 / hz;
        int fd = -1;
        struct sockaddr_storage addr;
        socklen_t addr_len = 0;
        memset(&addr, 0, sizeof(addr));
        if (!dry_run) {
            fd = open_udp_target(host, udp_port, &addr, &addr_len);
            if (fd < 0) return 1;
        }
        static const uint8_t pkt[1] = { 0 };
        int sent = 0;
        for (int i = 0; i < total && !g_stop; i++) {
            if (!dry_run) {
                ssize_t w = send(fd, pkt, sizeof(pkt), 0);
                if (w < 0) {
                    fprintf(stderr, "face-ruview: poke send failed at pkt %d: %s\n", i, strerror(errno));
                    close(fd);
                    return 1;
                }
                sleep_ms_interruptible(interval_ms);
            }
            sent++;
        }
        if (fd >= 0) close(fd);
        printf("{\"ok\":true,\"mode\":\"poke\",\"dry_run\":%s,\"packets\":%d,\"hz\":%d}\n",
               dry_run ? "true" : "false", sent, hz);
        return 0;
    }

    /* --watch */
    kag_client_t cli;
    kag_client_init(&cli, host, 5555, (uint16_t)http_port, token, 5.0);
    int polls = (int)(seconds + 0.5);
    if (polls < 1) polls = 1;
    for (int i = 0; i < polls && !g_stop; i++) {
        char err[256] = { 0 };
        kag_json_t *res = kag_client_http_json(&cli, "GET", "/api/ruview", NULL, err, sizeof(err));
        if (res) {
            char *js = kag_json_stringify(res);
            if (js) {
                puts(js);
                fflush(stdout);
                free(js);
            }
            kag_json_free(res);
        } else {
            fprintf(stderr, "face-ruview: poll failed: %s\n", err[0] ? err : "error");
        }
        if (i + 1 < polls) sleep_ms_interruptible(1000);
    }
    kag_client_close(&cli);
    return 0;
}
