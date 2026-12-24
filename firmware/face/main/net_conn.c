/*
 * net_conn.c: NVS, Wi-Fi (ESP-Hosted, WIFI_PS_NONE), IP101GR RMII Ethernet,
 * SNTP/RTC clock & night-dim schedule, mDNS, OTA rollback self-test, and
 * opt-in constant-time Bearer token auth.
 */
#include "net_internal.h"
#include "ruview_bridge.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>

#include "driver/gpio.h"
#include "display_stream.h"
#include "esp_eth.h"
#include "esp_eth_netif_glue.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "ext_rtc.h"
#include "face_app.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdns.h"
#include "media_player.h"
#include "nvs.h"
#include "nvs_flash.h"

#define TAG "net"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static bool s_nvs_ready;
static bool s_wifi_started;
static bool s_wifi_handlers_registered;
static bool s_auto_reconnect;
static volatile bool s_connecting;
static volatile bool s_wifi_connected;
static bool s_http_started;
static bool s_tcp_started;
static bool s_mjpeg_started;
static bool s_voice_started;
static bool s_display_started;
static bool s_mdns_started;
static bool s_sntp_started;
static bool s_net_loop_ready;

static esp_netif_t *s_sta_netif;
static EventGroupHandle_t s_wifi_events;
static esp_netif_ip_info_t s_wifi_ip;
static int s_wifi_disconnect_reason;
static int s_wifi_retries;
static int s_wifi_rssi;
static char s_wifi_ssid[33];
static char s_saved_ssid[33];
static esp_timer_handle_t s_reconnect_timer;
static bool s_rssi_task_started;
static volatile int64_t s_pending_rtc_sync_epoch;
static bool s_rtc_synced_once;

static bool s_eth_started;
static volatile bool s_eth_link_up;
static volatile bool s_eth_connected;
static esp_eth_handle_t s_eth_handle;
static esp_netif_t *s_eth_netif;
static esp_netif_ip_info_t s_eth_ip;
static int s_eth_speed_mbps;
static bool s_eth_full_duplex;

static net_clock_cfg_t s_clock_cfg = {
    .tz = "UTC0",
    .clock_overlay = false,
    .night_enabled = false,
    .night_start = 23,
    .night_end = 7,
    .night_brightness = 18,
};

static portMUX_TYPE s_auth_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_auth_token[96];
static bool s_auth_enabled;
static bool s_auth_fail_closed;
static uint32_t s_auth_gen = 1u;

static void net_start_sntp(void);

esp_err_t net_ensure_nvs(void)
{
    if (s_nvs_ready) {
        return ESP_OK;
    }
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err == ESP_OK) {
        s_nvs_ready = true;
    }
    return err;
}

static void delayed_restart_task(void *arg)
{
    const uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(delay_ms ? delay_ms : 250));
    esp_restart();
}

void net_schedule_restart(uint32_t delay_ms)
{
    xTaskCreatePinnedToCore(delayed_restart_task, "restart", 2048,
                            (void *)(uintptr_t)delay_ms, 5, NULL, 0);
}

void net_url_decode(char *dst, size_t cap, const char *src)
{
    if (cap == 0) return;
    size_t w = 0;
    for (const char *p = src; *p != '\0' && w + 1 < cap; p++) {
        if (*p == '+') {
            dst[w++] = ' ';
        } else if (*p == '%' && p[1] && p[2]) {
            char hex[3] = { p[1], p[2], '\0' };
            char *ep = NULL;
            const long v = strtol(hex, &ep, 16);
            if (ep == hex + 2 && v >= 0 && v <= 255) {
                dst[w++] = (char)v;
                p += 2;
            } else {
                dst[w++] = *p;
            }
        } else {
            dst[w++] = *p;
        }
    }
    dst[w] = '\0';
}

/* Shared bounded HTTP header reader with total deadline (M-4). */
bool net_read_http_headers(int fd, char *buf, size_t cap, int64_t deadline_ms)
{
    if (buf == NULL || cap < 16u) return false;
    buf[0] = '\0';
    size_t total = 0;
    const int64_t deadline_us = esp_timer_get_time() + (deadline_ms > 0 ? deadline_ms : 2000LL) * 1000LL;
    while (total + 1u < cap) {
        if (esp_timer_get_time() >= deadline_us) {
            return false;
        }
        const ssize_t n = recv(fd, buf + total, cap - 1u - total, 0);
        if (n > 0) {
            total += (size_t)n;
            buf[total] = '\0';
            if (strstr(buf, "\r\n\r\n") != NULL) {
                return true;
            }
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            continue;
        }
        return false;
    }
    return strstr(buf, "\r\n\r\n") != NULL;
}

bool net_extract_http_header(const char *req, const char *name, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return false;
    out[0] = '\0';
    if (req == NULL || name == NULL) return false;
    const size_t nlen = strlen(name);
    const char *p = req;
    while (*p != '\0') {
        const char *line_end = strstr(p, "\r\n");
        const size_t llen = line_end ? (size_t)(line_end - p) : strlen(p);
        if (llen == 0) break;
        if (llen > nlen + 1u && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1u;
            const char *end = p + llen;
            while (v < end && (*v == ' ' || *v == '\t')) v++;
            while (end > v && (end[-1] == ' ' || end[-1] == '\t')) end--;
            size_t vlen = (size_t)(end - v);
            if (vlen >= cap) vlen = cap - 1u;
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return true;
        }
        if (!line_end) break;
        p = line_end + 2;
    }
    return false;
}

bool net_extract_query_param(const char *req, const char *key, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return false;
    out[0] = '\0';
    if (req == NULL || key == NULL || key[0] == '\0') return false;
    const char *line_end = strstr(req, "\r\n");
    const char *sp1 = strchr(req, ' ');
    if (sp1 == NULL || (line_end != NULL && sp1 >= line_end)) return false;
    const char *sp2 = strchr(sp1 + 1, ' ');
    const char *uri_end = (sp2 != NULL && (line_end == NULL || sp2 < line_end)) ? sp2 : line_end;
    const char *q = strchr(sp1 + 1, '?');
    if (q == NULL || (uri_end != NULL && q >= uri_end)) return false;

    const size_t klen = strlen(key);
    const char *p = q + 1;
    while (*p != '\0' && (uri_end == NULL || p < uri_end)) {
        const char *amp = p;
        while (*amp != '\0' && *amp != '&' && (uri_end == NULL || amp < uri_end)) {
            amp++;
        }
        if ((size_t)(amp - p) > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *val = p + klen + 1;
            size_t vlen = (size_t)(amp - val);
            char raw[96];
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1u;
            memcpy(raw, val, vlen);
            raw[vlen] = '\0';
            net_url_decode(out, cap, raw);
            memset(raw, 0, sizeof(raw));
            return true;
        }
        if (*amp != '&') break;
        p = amp + 1;
    }
    return false;
}

bool net_check_raw_req_auth(const char *req)
{
    if (!net_auth_is_enabled()) return true;
    char hdr[160];
    if (net_extract_http_header(req, "Authorization", hdr, sizeof(hdr)) &&
        strncasecmp(hdr, "Bearer ", 7) == 0) {
        const bool ok = net_auth_verify(hdr + 7);
        memset(hdr, 0, sizeof(hdr));
        return ok;
    }
    if (net_extract_http_header(req, "X-Face-Token", hdr, sizeof(hdr))) {
        const bool ok = net_auth_verify(hdr);
        memset(hdr, 0, sizeof(hdr));
        return ok;
    }
    char tok[96];
    if (net_extract_query_param(req, "token", tok, sizeof(tok))) {
        const bool ok = net_auth_verify(tok);
        memset(tok, 0, sizeof(tok));
        return ok;
    }
    return false;
}

void net_mark_tcp_stopped(void)     { s_tcp_started = false; }
void net_mark_mjpeg_stopped(void)   { s_mjpeg_started = false; }
void net_mark_voice_stopped(void)   { s_voice_started = false; }
void net_mark_display_stopped(void) { s_display_started = false; }

/* ---- Opt-in Bearer token auth (constant-time compare) ---- */

static void auth_fail_closed_locked(void)
{
    memset(s_auth_token, 0, sizeof(s_auth_token));
    s_auth_enabled = true;
    s_auth_fail_closed = true;
    if (++s_auth_gen == 0u) s_auth_gen = 1u;
}

static void load_auth_nvs(void)
{
    const esp_err_t nerr = net_ensure_nvs();
    if (nerr != ESP_OK) {
        ESP_LOGE(TAG, "NVS unavailable during auth load (%s); failing closed", esp_err_to_name(nerr));
        portENTER_CRITICAL(&s_auth_mux);
        auth_fail_closed_locked();
        portEXIT_CRITICAL(&s_auth_mux);
        return;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NET_NVS_AUTH_NS, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return; /* First boot / never configured: auth remains off. */
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(%s) failed (%s); failing closed", NET_NVS_AUTH_NS, esp_err_to_name(err));
        portENTER_CRITICAL(&s_auth_mux);
        auth_fail_closed_locked();
        portEXIT_CRITICAL(&s_auth_mux);
        return;
    }
    char tok[96] = { 0 };
    size_t tlen = sizeof(tok);
    err = nvs_get_str(h, "token", tok, &tlen);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return; /* Explicitly cleared / unconfigured. */
    }
    if (err != ESP_OK || tok[0] == '\0') {
        ESP_LOGE(TAG, "nvs_get_str(token) failed (%s); failing closed", esp_err_to_name(err));
        memset(tok, 0, sizeof(tok));
        portENTER_CRITICAL(&s_auth_mux);
        auth_fail_closed_locked();
        portEXIT_CRITICAL(&s_auth_mux);
        return;
    }
    portENTER_CRITICAL(&s_auth_mux);
    snprintf(s_auth_token, sizeof(s_auth_token), "%s", tok);
    s_auth_enabled = true;
    s_auth_fail_closed = false;
    if (++s_auth_gen == 0u) s_auth_gen = 1u;
    portEXIT_CRITICAL(&s_auth_mux);
    memset(tok, 0, sizeof(tok));
    ESP_LOGI(TAG, "access token auth enabled");
}

bool net_auth_is_enabled(void)
{
    bool en;
    portENTER_CRITICAL(&s_auth_mux);
    en = s_auth_enabled;
    portEXIT_CRITICAL(&s_auth_mux);
    return en;
}

uint32_t net_auth_generation(void)
{
    uint32_t g;
    portENTER_CRITICAL(&s_auth_mux);
    g = s_auth_gen;
    portEXIT_CRITICAL(&s_auth_mux);
    return g;
}

bool net_auth_verify_gen(const char *provided, uint32_t *gen_out)
{
    char expected[96];
    bool en;
    bool fail_closed;
    uint32_t gen;
    portENTER_CRITICAL(&s_auth_mux);
    en = s_auth_enabled;
    fail_closed = s_auth_fail_closed;
    gen = s_auth_gen;
    memcpy(expected, s_auth_token, sizeof(expected));
    portEXIT_CRITICAL(&s_auth_mux);

    if (gen_out != NULL) *gen_out = gen;
    if (!en) {
        memset(expected, 0, sizeof(expected));
        return true;
    }
    if (fail_closed || provided == NULL) {
        memset(expected, 0, sizeof(expected));
        return false;
    }
    const size_t elen = strlen(expected);
    const size_t plen = strlen(provided);
    volatile uint8_t diff = (elen == plen) ? 0u : 1u;
    const size_t n = (elen < plen) ? elen : plen;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(expected[i] ^ provided[i]);
    }
    memset(expected, 0, sizeof(expected));
    return diff == 0u;
}

bool net_auth_verify(const char *provided)
{
    return net_auth_verify_gen(provided, NULL);
}

esp_err_t net_auth_set_token(const char *token)
{
    if (token == NULL || token[0] == '\0') {
        return net_auth_clear();
    }
    const size_t len = strlen(token);
    if (len < 4 || len >= sizeof(s_auth_token)) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t nerr = net_ensure_nvs();
    if (nerr != ESP_OK) {
        return nerr;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NET_NVS_AUTH_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, "token", token);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;

    portENTER_CRITICAL(&s_auth_mux);
    snprintf(s_auth_token, sizeof(s_auth_token), "%s", token);
    s_auth_enabled = true;
    s_auth_fail_closed = false;
    if (++s_auth_gen == 0u) s_auth_gen = 1u;
    portEXIT_CRITICAL(&s_auth_mux);
    /* Abort any pre-existing unauthenticated/old-token streaming sessions (R2-H1). */
    net_voice_abort_session();
    display_stream_close();
    ESP_LOGI(TAG, "access token updated (auth enabled)");
    return ESP_OK;
}

esp_err_t net_auth_clear(void)
{
    esp_err_t err = net_ensure_nvs();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "net_auth_clear: NVS unavailable (%s)", esp_err_to_name(err));
        return err;
    }
    nvs_handle_t h;
    err = nvs_open(NET_NVS_AUTH_NS, NVS_READWRITE, &h);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "net_auth_clear: nvs_open failed (%s)", esp_err_to_name(err));
        return err;
    }
    if (err == ESP_OK) {
        esp_err_t eerr = nvs_erase_key(h, "token");
        if (eerr != ESP_OK && eerr != ESP_ERR_NVS_NOT_FOUND) {
            nvs_close(h);
            ESP_LOGE(TAG, "net_auth_clear: nvs_erase_key failed (%s)", esp_err_to_name(eerr));
            return eerr;
        }
        if (eerr == ESP_OK) {
            esp_err_t cerr = nvs_commit(h);
            if (cerr != ESP_OK) {
                nvs_close(h);
                ESP_LOGE(TAG, "net_auth_clear: nvs_commit failed (%s)", esp_err_to_name(cerr));
                return cerr;
            }
        }
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_auth_mux);
    memset(s_auth_token, 0, sizeof(s_auth_token));
    s_auth_enabled = false;
    s_auth_fail_closed = false;
    if (++s_auth_gen == 0u) s_auth_gen = 1u;
    portEXIT_CRITICAL(&s_auth_mux);
    ESP_LOGI(TAG, "access token cleared (auth disabled)");
    return ESP_OK;
}

void net_check_ota_rollback_self_test(void)
{
    if (net_ensure_nvs() != ESP_OK) {
        return;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (running == NULL || esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NET_NVS_OTA_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    uint8_t flag = 0;
    const esp_err_t err = nvs_get_u8(h, "rollback_test", &flag);
    if (err == ESP_OK && flag == 1) {
        nvs_erase_key(h, "rollback_test");
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGW(TAG, "OTA rollback self-test armed on %s (PENDING_VERIFY); restarting unconfirmed to trigger rollback",
                 running->label);
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }
    nvs_close(h);
}

static const char *wifi_authmode_name(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN: return "open";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-ENT";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    case WIFI_AUTH_WAPI_PSK: return "WAPI";
    case WIFI_AUTH_OWE: return "OWE";
    default: return "other";
    }
}

static void push_net_status_to_face(void)
{
    char wifi_ip[16] = { 0 };
    char eth_ip[16] = { 0 };
    const char *ssid = "";
    int rssi = 0;

    if (s_wifi_connected) {
        snprintf(wifi_ip, sizeof(wifi_ip), IPSTR, IP2STR(&s_wifi_ip.ip));
        ssid = (s_wifi_ssid[0] != '\0') ? s_wifi_ssid : s_saved_ssid;
        rssi = s_wifi_rssi;
    }
    if (s_eth_connected) {
        snprintf(eth_ip, sizeof(eth_ip), IPSTR, IP2STR(&s_eth_ip.ip));
    }
    face_app_set_net_status(s_wifi_connected, rssi, ssid, wifi_ip,
                            s_eth_connected, eth_ip);
}

static void refresh_wifi_ap_cache(void)
{
    if (!s_wifi_connected) {
        s_wifi_rssi = 0;
        s_wifi_ssid[0] = '\0';
        return;
    }
    wifi_ap_record_t ap = { 0 };
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        s_wifi_rssi = ap.rssi;
        snprintf(s_wifi_ssid, sizeof(s_wifi_ssid), "%s", (const char *)ap.ssid);
    }
}

static void net_rssi_task(void *arg)
{
    (void)arg;
    int ticks = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        int64_t pending = s_pending_rtc_sync_epoch;
        if (pending > 1700000000LL) {
            s_pending_rtc_sync_epoch = 0;
            if (ext_rtc_write_epoch(pending) == ESP_OK) {
                s_rtc_synced_once = true;
            }
        } else if (!s_rtc_synced_once) {
            const int64_t now = (int64_t)time(NULL);
            if (now > 1700000000LL && ext_rtc_write_epoch(now) == ESP_OK) {
                s_rtc_synced_once = true;
            }
        }
        if (++ticks >= 10) {
            ticks = 0;
            if (s_wifi_connected) {
                refresh_wifi_ap_cache();
                push_net_status_to_face();
            }
        }
    }
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (s_auto_reconnect && !s_wifi_connected && !s_connecting && s_wifi_started) {
        ESP_LOGI(TAG, "auto-reconnecting to Wi-Fi");
        esp_wifi_connect();
    }
}

static void schedule_reconnect(void)
{
    if (!s_auto_reconnect || s_connecting) {
        return;
    }
    if (s_reconnect_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = reconnect_timer_cb,
            .name = "wifi_reconn",
        };
        if (esp_timer_create(&args, &s_reconnect_timer) != ESP_OK) {
            return;
        }
    }
    esp_timer_stop(s_reconnect_timer);
    esp_timer_start_once(s_reconnect_timer, 3000000ULL);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
        const wifi_event_sta_connected_t *event = (const wifi_event_sta_connected_t *)data;
        if (event != NULL) {
            ESP_LOGI(TAG, "wifi associated on ch %u (auth %s)", (unsigned)event->channel,
                     wifi_authmode_name(event->authmode));
        }
    } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = (const wifi_event_sta_disconnected_t *)data;
        s_wifi_disconnect_reason = event ? event->reason : -1;
        s_wifi_connected = false;
        s_wifi_rssi = 0;
        s_wifi_ssid[0] = '\0';
        push_net_status_to_face();
        ESP_LOGW(TAG, "wifi disconnected (reason %d)", s_wifi_disconnect_reason);
        if (s_connecting) {
            if (s_wifi_retries < 1) {
                s_wifi_retries++;
                esp_wifi_connect();
            } else if (s_wifi_events != NULL) {
                xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
            }
        } else {
            schedule_reconnect();
        }
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
        if (event != NULL) {
            s_wifi_ip = event->ip_info;
        }
        s_wifi_connected = true;
        s_wifi_retries = 0;
        refresh_wifi_ap_cache();
        push_net_status_to_face();
        if (s_wifi_events != NULL) {
            xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        }
        net_start_sntp();
        net_services_start();
    }
}

static void eth_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *data)
{
    (void)arg;
    if (base == ETH_EVENT) {
        esp_eth_handle_t h = *(esp_eth_handle_t *)data;
        if (event_id == ETHERNET_EVENT_CONNECTED) {
            s_eth_link_up = true;
            eth_speed_t spd = ETH_SPEED_100M;
            eth_duplex_t dup = ETH_DUPLEX_FULL;
            if (esp_eth_ioctl(h, ETH_CMD_G_SPEED, &spd) == ESP_OK) {
                s_eth_speed_mbps = (spd == ETH_SPEED_10M) ? 10 : (spd == ETH_SPEED_100M ? 100 : 1000);
            }
            if (esp_eth_ioctl(h, ETH_CMD_G_DUPLEX_MODE, &dup) == ESP_OK) {
                s_eth_full_duplex = (dup == ETH_DUPLEX_FULL);
            }
            ESP_LOGI(TAG, "Ethernet link UP (%d Mbps %s)", s_eth_speed_mbps,
                     s_eth_full_duplex ? "full" : "half");
        } else if (event_id == ETHERNET_EVENT_DISCONNECTED) {
            s_eth_link_up = false;
            s_eth_connected = false;
            memset(&s_eth_ip, 0, sizeof(s_eth_ip));
            push_net_status_to_face();
            ESP_LOGI(TAG, "Ethernet link DOWN");
        }
    } else if (base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
        if (event != NULL) {
            s_eth_ip = event->ip_info;
        }
        s_eth_connected = true;
        push_net_status_to_face();
        ESP_LOGI(TAG, "Ethernet got IP: " IPSTR, IP2STR(&s_eth_ip.ip));
        net_start_sntp();
        net_services_start();
    }
}

static esp_err_t ensure_net_loop(void)
{
    if (s_net_loop_ready) {
        return ESP_OK;
    }
    esp_err_t err = net_ensure_nvs();
    if (err != ESP_OK) return err;
    if ((err = esp_netif_init()) != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    if ((err = esp_event_loop_create_default()) != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    s_net_loop_ready = true;
    return ESP_OK;
}

static void init_ethernet(void)
{
    if (s_eth_started) {
        return;
    }
    if (ensure_net_loop() != ESP_OK) {
        return;
    }
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = -1;
    phy_cfg.reset_gpio_num = 51; /* ESP32-P4X-Function-EV-Board IP101GR reset */

    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);
    if (mac == NULL) {
        ESP_LOGW(TAG, "Ethernet MAC init failed");
        return;
    }
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);
    if (phy == NULL) {
        ESP_LOGW(TAG, "Ethernet PHY init failed");
        mac->del(mac);
        return;
    }
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    if (esp_eth_driver_install(&eth_cfg, &s_eth_handle) != ESP_OK) {
        ESP_LOGW(TAG, "Ethernet driver install failed (PHY not responding?)");
        mac->del(mac);
        phy->del(phy);
        return;
    }
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&cfg);
    if (s_eth_netif == NULL) {
        ESP_LOGW(TAG, "Ethernet netif alloc failed");
        return;
    }
    esp_netif_set_hostname(s_eth_netif, NET_HOSTNAME);
    if (esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(s_eth_handle)) != ESP_OK) {
        ESP_LOGW(TAG, "Ethernet netif attach failed");
        return;
    }
    esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &eth_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &eth_event_handler, NULL);
    if (esp_eth_start(s_eth_handle) != ESP_OK) {
        ESP_LOGW(TAG, "Ethernet start failed");
        return;
    }
    s_eth_started = true;
    ESP_LOGI(TAG, "Ethernet IP101GR RMII started (waiting for cable/link)");
}

static void apply_clock_cfg(void)
{
    if (s_clock_cfg.tz[0] != '\0') {
        setenv("TZ", s_clock_cfg.tz, 1);
        tzset();
    }
    face_app_set_clock_config(s_clock_cfg.clock_overlay, s_clock_cfg.night_enabled,
                              s_clock_cfg.night_start, s_clock_cfg.night_end,
                              s_clock_cfg.night_brightness);
}

static void load_clock_nvs(void)
{
    if (net_ensure_nvs() != ESP_OK) return;
    nvs_handle_t h;
    if (nvs_open(NET_NVS_CLOCK_NS, NVS_READONLY, &h) != ESP_OK) {
        apply_clock_cfg();
        return;
    }
    size_t tz_len = sizeof(s_clock_cfg.tz);
    (void)nvs_get_str(h, "tz", s_clock_cfg.tz, &tz_len);
    uint8_t ov = 0, ne = 0;
    int32_t ns = 23, nend = 7, nb = 18;
    if (nvs_get_u8(h, "overlay", &ov) == ESP_OK) s_clock_cfg.clock_overlay = (ov != 0);
    if (nvs_get_u8(h, "night_en", &ne) == ESP_OK) s_clock_cfg.night_enabled = (ne != 0);
    if (nvs_get_i32(h, "night_st", &ns) == ESP_OK) s_clock_cfg.night_start = (int)ns;
    if (nvs_get_i32(h, "night_ed", &nend) == ESP_OK) s_clock_cfg.night_end = (int)nend;
    if (nvs_get_i32(h, "night_bl", &nb) == ESP_OK) s_clock_cfg.night_brightness = (int)nb;
    nvs_close(h);
    apply_clock_cfg();
}

void net_clock_get(net_clock_cfg_t *out)
{
    if (out != NULL) *out = s_clock_cfg;
}

esp_err_t net_clock_set(const net_clock_cfg_t *cfg, bool save_nvs)
{
    if (cfg == NULL) return ESP_ERR_INVALID_ARG;
    s_clock_cfg = *cfg;
    if (s_clock_cfg.tz[0] == '\0') {
        snprintf(s_clock_cfg.tz, sizeof(s_clock_cfg.tz), "UTC0");
    }
    if (s_clock_cfg.night_start < 0) s_clock_cfg.night_start = 0;
    if (s_clock_cfg.night_start > 23) s_clock_cfg.night_start = 23;
    if (s_clock_cfg.night_end < 0) s_clock_cfg.night_end = 0;
    if (s_clock_cfg.night_end > 23) s_clock_cfg.night_end = 23;
    if (s_clock_cfg.night_brightness < 5) s_clock_cfg.night_brightness = 5;
    if (s_clock_cfg.night_brightness > 100) s_clock_cfg.night_brightness = 100;
    apply_clock_cfg();

    if (save_nvs && net_ensure_nvs() == ESP_OK) {
        nvs_handle_t h;
        if (nvs_open(NET_NVS_CLOCK_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "tz", s_clock_cfg.tz);
            nvs_set_u8(h, "overlay", s_clock_cfg.clock_overlay ? 1 : 0);
            nvs_set_u8(h, "night_en", s_clock_cfg.night_enabled ? 1 : 0);
            nvs_set_i32(h, "night_st", s_clock_cfg.night_start);
            nvs_set_i32(h, "night_ed", s_clock_cfg.night_end);
            nvs_set_i32(h, "night_bl", s_clock_cfg.night_brightness);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    return ESP_OK;
}

static void on_sntp_time_sync(struct timeval *tv)
{
    if (tv != NULL && tv->tv_sec > 1700000000LL) {
        s_pending_rtc_sync_epoch = (int64_t)tv->tv_sec;
    }
}

static void net_start_sntp(void)
{
    if (s_sntp_started) return;
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.sync_cb = on_sntp_time_sync;
    if (esp_netif_sntp_init(&cfg) == ESP_OK) {
        s_sntp_started = true;
        ESP_LOGI(TAG, "SNTP time sync started (tz=%s)", s_clock_cfg.tz);
    }
}

static void start_mdns(void)
{
    if (s_mdns_started) {
        return;
    }
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mdns_init failed");
        return;
    }
    mdns_hostname_set(NET_HOSTNAME);
    mdns_instance_name_set("Kagamian");
    mdns_service_add(NULL, "_kagamian", "_tcp", NET_TCP_PORT, NULL, 0);
    mdns_service_add(NULL, "_http", "_tcp", NET_HTTP_PORT, NULL, 0);
    mdns_txt_item_t ws_txt[] = { { "path", "/ws" } };
    mdns_service_add(NULL, "_ws", "_tcp", NET_HTTP_PORT, ws_txt, 1);
    s_mdns_started = true;
    ESP_LOGI(TAG, "mDNS started: %s.local", NET_HOSTNAME);
}

void net_get_active_ip(char *out, size_t cap)
{
    if (out == NULL || cap == 0) return;
    if (s_eth_connected) {
        snprintf(out, cap, IPSTR, IP2STR(&s_eth_ip.ip));
    } else if (s_wifi_connected) {
        snprintf(out, cap, IPSTR, IP2STR(&s_wifi_ip.ip));
    } else {
        snprintf(out, cap, "%s.local", NET_HOSTNAME);
    }
}

static esp_err_t wifi_start(void)
{
    if (s_wifi_started) {
        return ESP_OK;
    }
    esp_err_t err = ensure_net_loop();
    if (err != ESP_OK) {
        return err;
    }
    if (s_wifi_events == NULL) {
        s_wifi_events = xEventGroupCreate();
        if (s_wifi_events == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_wifi_handlers_registered) {
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);
        s_wifi_handlers_registered = true;
    }
    if (s_sta_netif == NULL) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        if (s_sta_netif != NULL) {
            esp_netif_set_hostname(s_sta_netif, NET_HOSTNAME);
        }
    }
    const wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&config)) != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    if ((err = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    if ((err = esp_wifi_start()) != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    s_wifi_started = true;
    return ESP_OK;
}

static esp_err_t save_wifi_nvs(const char *ssid, const char *password)
{
    if (net_ensure_nvs() != ESP_OK) {
        return ESP_FAIL;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NET_NVS_WIFI_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "ssid", ssid ? ssid : "");
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", password ? password : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static bool load_wifi_nvs(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap)
{
    if (net_ensure_nvs() != ESP_OK) {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NET_NVS_WIFI_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t slen = ssid_cap;
    size_t plen = pass_cap;
    const esp_err_t es = nvs_get_str(h, "ssid", ssid, &slen);
    const esp_err_t ep = nvs_get_str(h, "pass", pass, &plen);
    nvs_close(h);
    if (ep != ESP_OK) {
        pass[0] = '\0';
    }
    return es == ESP_OK && ssid[0] != '\0';
}

static EventBits_t wifi_try_connect(const char *ssid, const char *password, bool allow_wpa3)
{
    wifi_config_t cfg = { 0 };
    snprintf((char *)cfg.sta.ssid, sizeof(cfg.sta.ssid), "%s", ssid ? ssid : "");
    snprintf((char *)cfg.sta.password, sizeof(cfg.sta.password), "%s", password ? password : "");
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    if (password && password[0]) {
        cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        if (allow_wpa3) {
            cfg.sta.pmf_cfg.capable = true;
            cfg.sta.pmf_cfg.required = false;
            cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        } else {
            cfg.sta.pmf_cfg.capable = false;
            cfg.sta.pmf_cfg.required = false;
            cfg.sta.disable_wpa3_compatible_mode = 1;
        }
    } else {
        cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }

    if (s_wifi_connected) {
        esp_wifi_disconnect();
        s_wifi_connected = false;
    }
    s_wifi_disconnect_reason = 0;
    s_wifi_retries = 0;
    s_connecting = true;
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        s_connecting = false;
        printf("wifi: config failed: %s\n", esp_err_to_name(err));
        return WIFI_FAIL_BIT;
    }
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        s_connecting = false;
        printf("wifi: connect failed: %s\n", esp_err_to_name(err));
        return WIFI_FAIL_BIT;
    }
    const EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                                 pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
    s_connecting = false;
    return bits;
}

esp_err_t net_wifi_connect(const char *ssid, const char *password, bool save_nvs)
{
    const esp_err_t started = wifi_start();
    if (started != ESP_OK) {
        printf("wifi: could not start: %s\n", esp_err_to_name(started));
        return started;
    }
    const bool has_pass = (password != NULL && password[0] != '\0');
    EventBits_t bits = wifi_try_connect(ssid, password, has_pass);
    if (!(bits & WIFI_CONNECTED_BIT) && has_pass) {
        printf("wifi: WPA2/WPA3 attempt failed (reason %d); retrying WPA2-only...\n",
               s_wifi_disconnect_reason);
        bits = wifi_try_connect(ssid, password, false);
    }
    if (bits & WIFI_CONNECTED_BIT) {
        snprintf(s_saved_ssid, sizeof(s_saved_ssid), "%s", ssid ? ssid : "");
        s_auto_reconnect = true;
        if (save_nvs) {
            if (save_wifi_nvs(ssid, password) == ESP_OK) {
                ESP_LOGI(TAG, "saved Wi-Fi credentials to NVS");
            }
        }
        printf("wifi: connected to %s, ip " IPSTR ", netmask " IPSTR ", gw " IPSTR "\n",
               ssid, IP2STR(&s_wifi_ip.ip), IP2STR(&s_wifi_ip.netmask), IP2STR(&s_wifi_ip.gw));
        return ESP_OK;
    }
    if (bits & WIFI_FAIL_BIT) {
        printf("wifi: connection failed (reason %d)\n", s_wifi_disconnect_reason);
        return ESP_FAIL;
    }
    printf("wifi: connection timed out\n");
    return ESP_ERR_TIMEOUT;
}

void net_wifi_forget(void)
{
    s_auto_reconnect = false;
    s_saved_ssid[0] = '\0';
    if (s_reconnect_timer != NULL) {
        esp_timer_stop(s_reconnect_timer);
    }
    if (net_ensure_nvs() == ESP_OK) {
        nvs_handle_t h;
        if (nvs_open(NET_NVS_WIFI_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_all(h);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    if (s_wifi_started) {
        esp_wifi_disconnect();
        s_wifi_connected = false;
        s_wifi_rssi = 0;
        s_wifi_ssid[0] = '\0';
    }
    push_net_status_to_face();
    puts("wifi: saved credentials erased");
}

void net_wifi_status(void)
{
    if (!s_wifi_started) {
        puts("wifi: not started");
        return;
    }
    if (!s_wifi_connected) {
        printf("wifi: started, not connected (last reason %d)\n", s_wifi_disconnect_reason);
        return;
    }
    wifi_ap_record_t ap = { 0 };
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        printf("wifi: connected to %s (%d dBm, ch %d), ip " IPSTR "\n",
               (const char *)ap.ssid, ap.rssi, ap.primary, IP2STR(&s_wifi_ip.ip));
    } else {
        printf("wifi: connected, ip " IPSTR "\n", IP2STR(&s_wifi_ip.ip));
    }
}

void net_wifi_scan(void)
{
    const esp_err_t started = wifi_start();
    if (started != ESP_OK) {
        printf("wifi: could not start: %s\n", esp_err_to_name(started));
        return;
    }
    wifi_scan_config_t scan = { .show_hidden = true };
    const esp_err_t scanned = esp_wifi_scan_start(&scan, true);
    if (scanned != ESP_OK) {
        printf("wifi: scan failed: %s\n", esp_err_to_name(scanned));
        return;
    }
    uint16_t found = 0;
    esp_wifi_scan_get_ap_num(&found);
    printf("wifi: %u network(s) found\n", (unsigned)found);
    uint16_t show = (found > 20) ? 20 : found;
    if (show == 0) {
        return;
    }
    wifi_ap_record_t *records = calloc(show, sizeof(*records));
    if (records == NULL) {
        return;
    }
    esp_wifi_scan_get_ap_records(&show, records);
    for (uint16_t i = 0; i < show; i++) {
        printf("  %-32s %4d dBm  ch %2d  %-9s %02x:%02x:%02x:%02x:%02x:%02x\n",
               (const char *)records[i].ssid, records[i].rssi, records[i].primary,
               wifi_authmode_name(records[i].authmode), records[i].bssid[0], records[i].bssid[1],
               records[i].bssid[2], records[i].bssid[3], records[i].bssid[4], records[i].bssid[5]);
    }
    free(records);
}

void net_wifi_reset(void)
{
    const gpio_config_t reset_pin = {
        .pin_bit_mask = 1ULL << 54,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&reset_pin) != ESP_OK) {
        return;
    }
    gpio_set_level(54, 0);
    vTaskDelay(pdMS_TO_TICKS(500));
    gpio_set_level(54, 1);
    vTaskDelay(pdMS_TO_TICKS(3000));
}

void net_get_info(net_info_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->started = s_wifi_started;
    out->connected = s_wifi_connected;
    out->services_running = s_http_started && s_tcp_started && s_mjpeg_started &&
                            s_voice_started && s_display_started;
    out->tcp_clients = net_tcp_client_count();
    out->ws_clients = net_ws_client_count();
    snprintf(out->hostname, sizeof(out->hostname), "%s.local", NET_HOSTNAME);
    if (s_wifi_connected) {
        snprintf(out->ip, sizeof(out->ip), IPSTR, IP2STR(&s_wifi_ip.ip));
        wifi_ap_record_t ap = { 0 };
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            snprintf(out->ssid, sizeof(out->ssid), "%s", (const char *)ap.ssid);
            out->rssi = ap.rssi;
            out->channel = ap.primary;
        } else {
            snprintf(out->ssid, sizeof(out->ssid), "%s", s_saved_ssid);
        }
    }
    out->eth_started = s_eth_started;
    out->eth_link_up = s_eth_link_up;
    out->eth_connected = s_eth_connected;
    out->eth_speed_mbps = s_eth_speed_mbps;
    out->eth_full_duplex = s_eth_full_duplex;
    if (s_eth_connected) {
        snprintf(out->eth_ip, sizeof(out->eth_ip), IPSTR, IP2STR(&s_eth_ip.ip));
    }
    time_t now = time(NULL);
    out->epoch = (int64_t)now;
    out->time_synced = (now > 1700000000);
    if (out->time_synced) {
        struct tm tm_info;
        if (localtime_r(&now, &tm_info) != NULL) {
            strftime(out->time_str, sizeof(out->time_str), "%Y-%m-%d %H:%M:%S", &tm_info);
        }
    }
    snprintf(out->tz, sizeof(out->tz), "%s", s_clock_cfg.tz);
    out->clock_overlay = s_clock_cfg.clock_overlay;
    out->night_enabled = s_clock_cfg.night_enabled;
    out->night_start = s_clock_cfg.night_start;
    out->night_end = s_clock_cfg.night_end;
    out->night_brightness = s_clock_cfg.night_brightness;
}

void net_print_eth(void)
{
    net_info_t ni;
    net_get_info(&ni);
    printf("eth: started=%s link=%s connected=%s ip=%s speed=%dMbps %s\n",
           ni.eth_started ? "yes" : "no",
           ni.eth_link_up ? "up" : "down",
           ni.eth_connected ? "yes" : "no",
           ni.eth_ip[0] ? ni.eth_ip : "-",
           ni.eth_speed_mbps,
           ni.eth_full_duplex ? "full" : "half");
}

void net_print_clock(void)
{
    net_info_t ni;
    net_get_info(&ni);
    printf("clock: synced=%s time=%s tz=%s overlay=%s night=%s (%02d:00..%02d:00 @ %d%%)\n",
           ni.time_synced ? "yes" : "no",
           ni.time_str[0] ? ni.time_str : "-",
           ni.tz,
           ni.clock_overlay ? "on" : "off",
           ni.night_enabled ? "on" : "off",
           ni.night_start, ni.night_end, ni.night_brightness);
}

void net_print_info(void)
{
    net_info_t ni;
    net_get_info(&ni);
    printf("net: wifi %s, hostname %s, auth %s\n",
           ni.connected ? "connected" : "disconnected",
           ni.hostname,
           net_auth_is_enabled() ? "enabled" : "disabled");
    if (ni.connected) {
        printf("  ssid %s, ip %s, rssi %d dBm, ch %d\n", ni.ssid, ni.ip, ni.rssi, ni.channel);
    }
    printf("  services %s: TCP :%d (%d client(s)), HTTP/WS :%d (%d ws client(s)), MJPEG :%d, Voice :%d, Display :%d\n",
           ni.services_running ? "running" : "partial/stopped",
           NET_TCP_PORT, ni.tcp_clients, NET_HTTP_PORT, ni.ws_clients,
           NET_STREAM_PORT, NET_VOICE_PORT, NET_DISPLAY_PORT);
}

void net_services_start(void)
{
    start_mdns();
    if (!s_http_started) {
        if (net_http_start() == ESP_OK) {
            s_http_started = true;
            net_ws_set_httpd(net_http_handle());
        } else {
            ESP_LOGE(TAG, "HTTP server start failed (will retry on next IP event)");
        }
    }
    if (!s_tcp_started) {
        if (net_stream_start_tcp() == ESP_OK) {
            s_tcp_started = true;
        } else {
            ESP_LOGE(TAG, "TCP server start failed");
        }
    }
    if (!s_mjpeg_started) {
        if (net_stream_start_mjpeg() == ESP_OK) {
            s_mjpeg_started = true;
        } else {
            ESP_LOGE(TAG, "MJPEG server start failed");
        }
    }
    if (!s_voice_started) {
        if (net_voice_start() == ESP_OK) {
            s_voice_started = true;
        } else {
            ESP_LOGE(TAG, "Voice WS server start failed");
        }
    }
    if (!s_display_started) {
        if (net_display_start() == ESP_OK) {
            s_display_started = true;
        } else {
            ESP_LOGE(TAG, "Display WS server start failed");
        }
    }
    ruview_bridge_on_wifi_up();
}

static void wifi_autoconnect_task(void *arg)
{
    (void)arg;
    char ssid[33] = { 0 };
    char pass[65] = { 0 };
    if (load_wifi_nvs(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGI(TAG, "auto-connecting to saved Wi-Fi network");
        net_wifi_connect(ssid, pass, false);
    }
    memset(pass, 0, sizeof(pass));
    vTaskDelete(NULL);
}

esp_err_t net_init_and_autoconnect(void)
{
    (void)net_stream_init();
    face_app_set_touch_event_callback(net_on_touch_event);
    face_app_set_presence_callback(net_on_presence_event);
    face_app_set_prompt_reply_callback(net_on_prompt_reply);
    face_app_set_attention_callback(net_on_attention_event);
    face_app_set_mind_tap_callback(net_on_mind_tap_event);
    face_app_set_canvas_send_callback(net_on_canvas_send_event);
    face_app_set_sense_callback(net_on_sense_event);
    face_app_set_ruview_callback(net_on_ruview_event);
    (void)ruview_bridge_init();
    media_player_set_done_callback(net_on_media_done);
    load_auth_nvs();
    load_clock_nvs();
    init_ethernet();
    push_net_status_to_face();
    if (!s_rssi_task_started) {
        if (xTaskCreatePinnedToCoreWithCaps(net_rssi_task, "net_rssi", 4096, NULL,
                                            2, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
            s_rssi_task_started = true;
        } else {
            ESP_LOGW(TAG, "net_rssi task create failed");
        }
    }

    char ssid[33] = { 0 };
    char pass[65] = { 0 };
    const bool have_creds = load_wifi_nvs(ssid, sizeof(ssid), pass, sizeof(pass));
    memset(pass, 0, sizeof(pass));
    if (have_creds) {
        xTaskCreatePinnedToCore(wifi_autoconnect_task, "wifi_auto", 6144, NULL, 4, NULL, 0);
    }
    return ESP_OK;
}
