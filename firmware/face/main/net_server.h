/*
 * net_server: persistent Wi-Fi STA (NVS), mDNS (kagamian.local),
 * TCP JSON-lines server (:5555), HTTP + WebSocket server (:80), touch event
 * broadcast, and Wi-Fi OTA with optional rollback self-test.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define NET_HOSTNAME        "kagamian"
#define NET_TCP_PORT        5555
#define NET_HTTP_PORT       80
#define NET_STREAM_PORT     81
#define NET_VOICE_PORT      82
#define NET_DISPLAY_PORT    83
#define NET_MAX_TCP_CLIENTS 3
#define NET_MAX_WS_CLIENTS  6
#define NET_NVS_WIFI_NS     "face_wifi"
#define NET_NVS_OTA_NS      "face_ota"
#define NET_NVS_CLOCK_NS    "face_clock"
#define NET_NVS_AUTH_NS     "face_auth"

typedef struct {
    bool started;
    bool connected;
    char ssid[33];
    char ip[16];
    int rssi;
    int channel;
    char hostname[48];
    int tcp_clients;
    int ws_clients;
    bool services_running;

    /* Wired Ethernet (IP101GR RMII) */
    bool eth_started;
    bool eth_link_up;
    bool eth_connected;
    char eth_ip[16];
    int eth_speed_mbps;
    bool eth_full_duplex;

    /* SNTP / RTC clock + night-dim schedule */
    bool time_synced;
    int64_t epoch;
    char time_str[32];
    char tz[48];
    bool clock_overlay;
    bool night_enabled;
    int night_start;
    int night_end;
    int night_brightness;
} net_info_t;

typedef struct {
    char tz[48];
    bool clock_overlay;
    bool night_enabled;
    int night_start;
    int night_end;
    int night_brightness;
} net_clock_cfg_t;

/* Called early in app_main() BEFORE esp_ota_mark_app_valid_cancel_rollback().
 * Initializes NVS; if running a PENDING_VERIFY slot and NVS requests a one-shot
 * rollback test, clears the flag and restarts immediately so the bootloader
 * marks the slot aborted and rolls back to the previous valid slot. */
void net_check_ota_rollback_self_test(void);

/* Initialize netif/event loop, register touch broadcast callback, start
 * wired Ethernet (non-fatal if unplugged), load clock/night settings, and
 * spawn background Wi-Fi auto-connect if credentials are stored in NVS. */
esp_err_t net_init_and_autoconnect(void);

/* Connect to Wi-Fi (WPA2/WPA3 with WPA2-only fallback). When save_nvs is true
 * and association succeeds, stores SSID and password in NVS for auto-connect.
 * Never logs the password. */
esp_err_t net_wifi_connect(const char *ssid, const char *password, bool save_nvs);

/* Erase saved Wi-Fi credentials from NVS and disconnect. */
void net_wifi_forget(void);

/* Clock / timezone / night-mode configuration (persisted in NVS). */
void net_clock_get(net_clock_cfg_t *out);
esp_err_t net_clock_set(const net_clock_cfg_t *cfg, bool save_nvs);

/* Active reachable IP (prefers Ethernet if connected, else Wi-Fi). */
void net_get_active_ip(char *out, size_t cap);

/* Opt-in Bearer token authentication (NVS "face_auth"). Disabled by default. */
bool net_auth_is_enabled(void);
bool net_auth_verify(const char *provided);
esp_err_t net_auth_set_token(const char *token);
esp_err_t net_auth_clear(void);

typedef struct {
    bool active;
    bool ref_enabled;
    int port;
    uint16_t gen;
    uint32_t rx_frames;
    uint32_t tx_frames;
    uint32_t stale_dropped;
    uint32_t underruns;
    uint32_t overruns;
    uint32_t barge_ins;
} net_voice_stats_t;

void net_voice_get_stats(net_voice_stats_t *out);
void net_voice_abort_session(void);

/* Diagnostic helpers for the USB console. */
void net_wifi_scan(void);
void net_wifi_status(void);
void net_wifi_reset(void);
void net_get_info(net_info_t *out);
void net_print_info(void);
void net_print_eth(void);
void net_print_clock(void);

/* Priority unsolicited OS launcher events (TCP :5555 + WS /ws). */
void net_on_app_launch_event(const char *id, const char *label, const char *kind, bool running);
void net_on_app_close_event(const char *id, const char *reason);
