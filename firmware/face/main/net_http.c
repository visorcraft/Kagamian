/*
 * net_http.c: HTTP + WebSocket server (:80), embedded dashboard, bounded
 * body reader, opt-in Bearer auth, strict typed request parsers, PTT mic
 * start/stop endpoints, interruptible async speech, and animated PSRAM OTA.
 */
#include "net_internal.h"

#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "audio.h"
#include "battery.h"
#include "camera.h"
#include "cmd_dispatch.h"
#include "display.h"
#include "display_stream.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "ext_rtc.h"
#include "face_app.h"
#include "face_pack.h"
#include "face_proto.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "media_player.h"
#include "nvs.h"
#include "pack_storage.h"
#include "sd_storage.h"

#define TAG "net_http"

extern const char _binary_index_html_start[];
extern const char _binary_index_html_end[];

#define HTTP_ASYNC_QUEUE_DEPTH  2
#define HTTP_ASYNC_STACK_BYTES  12288

typedef enum {
    HTTP_ASYNC_SNAPSHOT = 1,
    HTTP_ASYNC_SCREENSHOT,
    HTTP_ASYNC_MIC,
} http_async_kind_t;

typedef struct {
    http_async_kind_t kind;
    httpd_req_t *req;
    int mic_ms;
} http_async_job_t;

static httpd_handle_t s_httpd;
static bool s_http_ready;
static portMUX_TYPE s_async_mux = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t s_async_queue;
static TaskHandle_t s_async_task;
static SemaphoreHandle_t s_async_done_sem;
static int s_async_inflight;
static bool s_async_stopping;

static esp_err_t send_json_err(httpd_req_t *req, const char *status, const char *msg);

static esp_err_t http_open_cb(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    int one = 1;
    (void)setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return ESP_OK;
}

static esp_err_t run_snapshot_async(httpd_req_t *req)
{
    int width = 1288, height = 728;
    uint8_t *jpeg = NULL;
    size_t jpeg_bytes = 0;
    const esp_err_t err = camera_take_jpeg(&jpeg, &jpeg_bytes, &width, &height);
    if (err == ESP_ERR_INVALID_STATE) {
        free(jpeg);
        return send_json_err(req, "409 Conflict", "camera busy");
    }
    if (err != ESP_OK || jpeg == NULL) {
        free(jpeg);
        return send_json_err(req, "500 Internal Server Error", "camera failed");
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_send(req, (const char *)jpeg, (ssize_t)jpeg_bytes);
    free(jpeg);
    return sret;
}

static esp_err_t run_screenshot_async(httpd_req_t *req)
{
    uint8_t *jpeg = NULL;
    size_t jpeg_bytes = 0;
    const esp_err_t err = display_screenshot_jpeg(&jpeg, &jpeg_bytes);
    if (err != ESP_OK || jpeg == NULL) {
        free(jpeg);
        return send_json_err(req, "500 Internal Server Error", "screenshot failed");
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_send(req, (const char *)jpeg, (ssize_t)jpeg_bytes);
    free(jpeg);
    return sret;
}

static esp_err_t run_mic_wav_async(httpd_req_t *req, int ms)
{
    const size_t count = (size_t)((int64_t)AUDIO_SAMPLE_RATE * ms / 1000);
    const size_t pcm_bytes = count * sizeof(int16_t);
    uint8_t *wav = heap_caps_malloc(44u + pcm_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (wav == NULL) {
        return send_json_err(req, "500 Internal Server Error", "oom");
    }

    esp_err_t err = audio_init();
    if (err == ESP_OK) err = audio_microphone_init();
    if (err == ESP_OK) err = audio_record((int16_t *)(wav + 44), count);
    if (err != ESP_OK) {
        free(wav);
        return send_json_err(req, "500 Internal Server Error", "mic failed");
    }

    const uint32_t riff_sz = (uint32_t)(36u + pcm_bytes);
    const uint32_t fmt_sz = 16u, sr = AUDIO_SAMPLE_RATE, br = AUDIO_SAMPLE_RATE * 2u, data_sz = (uint32_t)pcm_bytes;
    const uint16_t pcm_fmt = 1u, ch = 1u, align = 2u, bits = 16u;
    memcpy(wav + 0, "RIFF", 4);
    memcpy(wav + 4, &riff_sz, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    memcpy(wav + 16, &fmt_sz, 4);
    memcpy(wav + 20, &pcm_fmt, 2);
    memcpy(wav + 22, &ch, 2);
    memcpy(wav + 24, &sr, 4);
    memcpy(wav + 28, &br, 4);
    memcpy(wav + 32, &align, 2);
    memcpy(wav + 34, &bits, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &data_sz, 4);

    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_send(req, (const char *)wav, (ssize_t)(44u + pcm_bytes));
    free(wav);
    return sret;
}

static void http_async_complete_req(httpd_req_t *req, esp_err_t sret)
{
    if (req == NULL) return;
    if (sret != ESP_OK) {
        /* Promptly tear down half-written/errored keep-alive sockets on httpd task
         * once ownership is relinquished via httpd_req_async_handler_complete(). */
        const int fd = httpd_req_to_sockfd(req);
        if (fd >= 0) {
            (void)shutdown(fd, SHUT_RDWR);
        }
    }
    if (httpd_req_async_handler_complete(req) != ESP_OK) {
        ESP_LOGW(TAG, "httpd_req_async_handler_complete failed");
    }
}

static void http_async_worker_task(void *arg)
{
    (void)arg;
    while (true) {
        http_async_job_t job;
        if (xQueueReceive(s_async_queue, &job, pdMS_TO_TICKS(50)) != pdTRUE) {
            bool should_exit = false;
            portENTER_CRITICAL(&s_async_mux);
            should_exit = s_async_stopping && (s_async_inflight == 0);
            portEXIT_CRITICAL(&s_async_mux);
            if (should_exit) {
                break;
            }
            continue;
        }

        bool stopping = false;
        portENTER_CRITICAL(&s_async_mux);
        stopping = s_async_stopping;
        portEXIT_CRITICAL(&s_async_mux);

        esp_err_t sret = ESP_OK;
        if (stopping) {
            sret = send_json_err(job.req, "503 Service Unavailable", "server stopping");
        } else {
            switch (job.kind) {
            case HTTP_ASYNC_SNAPSHOT:
                sret = run_snapshot_async(job.req);
                break;
            case HTTP_ASYNC_SCREENSHOT:
                sret = run_screenshot_async(job.req);
                break;
            case HTTP_ASYNC_MIC:
                sret = run_mic_wav_async(job.req, job.mic_ms);
                break;
            default:
                sret = send_json_err(job.req, "500 Internal Server Error", "invalid async job");
                break;
            }
        }
        /* ALWAYS complete async request on every exit path so sockets never leak. */
        http_async_complete_req(job.req, sret);

        portENTER_CRITICAL(&s_async_mux);
        if (s_async_inflight > 0) {
            s_async_inflight--;
        }
        portEXIT_CRITICAL(&s_async_mux);
    }

    if (s_async_done_sem != NULL) {
        xSemaphoreGive(s_async_done_sem);
    }
    vTaskSuspend(NULL);
}

static esp_err_t http_async_start(void)
{
    bool stopping = false;
    portENTER_CRITICAL(&s_async_mux);
    stopping = s_async_stopping;
    portEXIT_CRITICAL(&s_async_mux);
    if (s_async_task != NULL) {
        return stopping ? ESP_ERR_INVALID_STATE : ESP_OK;
    }
    portENTER_CRITICAL(&s_async_mux);
    s_async_stopping = false;
    s_async_inflight = 0;
    portEXIT_CRITICAL(&s_async_mux);

    s_async_queue = xQueueCreate(HTTP_ASYNC_QUEUE_DEPTH, sizeof(http_async_job_t));
    s_async_done_sem = xSemaphoreCreateBinary();
    if (s_async_queue == NULL || s_async_done_sem == NULL) {
        if (s_async_queue != NULL) {
            vQueueDelete(s_async_queue);
            s_async_queue = NULL;
        }
        if (s_async_done_sem != NULL) {
            vSemaphoreDelete(s_async_done_sem);
            s_async_done_sem = NULL;
        }
        return ESP_ERR_NO_MEM;
    }

    /* Place the 12 KB async worker stack in PSRAM to conserve internal SRAM;
     * priority 4 < httpd (5) so fast :80 control routes preempt immediately. */
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        http_async_worker_task, "http_async", HTTP_ASYNC_STACK_BYTES,
        NULL, 4, &s_async_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCoreWithCaps(
            http_async_worker_task, "http_async", HTTP_ASYNC_STACK_BYTES,
            NULL, 4, &s_async_task, 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (ok != pdPASS) {
        s_async_task = NULL;
        vQueueDelete(s_async_queue);
        s_async_queue = NULL;
        vSemaphoreDelete(s_async_done_sem);
        s_async_done_sem = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t http_async_stop(void)
{
    portENTER_CRITICAL(&s_async_mux);
    s_async_stopping = true;
    portEXIT_CRITICAL(&s_async_mux);

    if (s_async_task != NULL && s_async_done_sem != NULL) {
        /* Covers worst-case active /api/mic?ms=3000 + 15s send + queued 503 15s send. */
        if (xSemaphoreTake(s_async_done_sem, pdMS_TO_TICKS(35000)) == pdTRUE) {
            vTaskDeleteWithCaps(s_async_task);
            s_async_task = NULL;
        } else {
            ESP_LOGE(TAG, "http_async worker shutdown timeout");
            return ESP_ERR_TIMEOUT;
        }
    }

    QueueHandle_t q = NULL;
    portENTER_CRITICAL(&s_async_mux);
    q = s_async_queue;
    s_async_queue = NULL;
    s_async_inflight = 0;
    s_async_stopping = false;
    portEXIT_CRITICAL(&s_async_mux);

    if (q != NULL) {
        http_async_job_t leftover;
        while (xQueueReceive(q, &leftover, 0) == pdTRUE) {
            const esp_err_t sret = send_json_err(leftover.req, "503 Service Unavailable", "server stopping");
            http_async_complete_req(leftover.req, sret);
        }
        vQueueDelete(q);
    }
    if (s_async_done_sem != NULL) {
        vSemaphoreDelete(s_async_done_sem);
        s_async_done_sem = NULL;
    }
    return ESP_OK;
}

static esp_err_t http_async_enqueue(httpd_req_t *req, http_async_kind_t kind, int mic_ms)
{
    QueueHandle_t q = NULL;
    portENTER_CRITICAL(&s_async_mux);
    if (s_async_stopping || s_async_queue == NULL || s_async_inflight >= HTTP_ASYNC_QUEUE_DEPTH) {
        portEXIT_CRITICAL(&s_async_mux);
        return send_json_err(req, "503 Service Unavailable", "busy");
    }
    q = s_async_queue;
    s_async_inflight++;
    portEXIT_CRITICAL(&s_async_mux);

    httpd_req_t *async_req = NULL;
    const esp_err_t err = httpd_req_async_handler_begin(req, &async_req);
    if (err != ESP_OK || async_req == NULL) {
        portENTER_CRITICAL(&s_async_mux);
        if (s_async_inflight > 0) s_async_inflight--;
        portEXIT_CRITICAL(&s_async_mux);
        return send_json_err(req, "500 Internal Server Error", "async begin failed");
    }

    /* Even if net_http_stop() starts concurrently right here, s_async_inflight > 0
     * keeps the worker alive and q valid so the worker pops this job, responds 503,
     * and calls httpd_req_async_handler_complete() off the httpd task. */
    http_async_job_t job = {
        .kind = kind,
        .req = async_req,
        .mic_ms = mic_ms,
    };

    if (xQueueSend(q, &job, 0) != pdTRUE) {
        const esp_err_t sret = send_json_err(async_req, "503 Service Unavailable", "busy");
        http_async_complete_req(async_req, sret);
        portENTER_CRITICAL(&s_async_mux);
        if (s_async_inflight > 0) s_async_inflight--;
        portEXIT_CRITICAL(&s_async_mux);
        return ESP_OK;
    }
    return ESP_OK;
}

httpd_handle_t net_http_handle(void)
{
    return s_httpd;
}

void net_http_get_query_decoded(const char *query, const char *key,
                                char *dst, size_t cap)
{
    dst[0] = '\0';
    if (query == NULL || query[0] == '\0') return;
    char raw[320];
    if (httpd_query_key_value(query, key, raw, sizeof(raw)) == ESP_OK) {
        net_url_decode(dst, cap, raw);
    }
}

bool net_http_check_auth_gen(httpd_req_t *req, uint32_t *gen_out)
{
    if (!net_auth_is_enabled()) {
        if (gen_out != NULL) *gen_out = net_auth_generation();
        return true;
    }
    char hdr[160] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK) {
        if (strncasecmp(hdr, "Bearer ", 7) == 0) {
            const bool ok = net_auth_verify_gen(hdr + 7, gen_out);
            memset(hdr, 0, sizeof(hdr));
            return ok;
        }
    }
    if (httpd_req_get_hdr_value_str(req, "X-Face-Token", hdr, sizeof(hdr)) == ESP_OK) {
        const bool ok = net_auth_verify_gen(hdr, gen_out);
        memset(hdr, 0, sizeof(hdr));
        return ok;
    }
    char query[256] = { 0 };
    char tok[96] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "token", tok, sizeof(tok));
        if (tok[0] != '\0') {
            const bool ok = net_auth_verify_gen(tok, gen_out);
            memset(tok, 0, sizeof(tok));
            return ok;
        }
    }
    if (gen_out != NULL) *gen_out = 0u;
    return false;
}

bool net_http_check_auth(httpd_req_t *req)
{
    return net_http_check_auth_gen(req, NULL);
}

esp_err_t net_http_send_unauthorized(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer realm=\"kagamian\"");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"unauthorized\"}\n");
}

uint8_t *net_http_recv_body_psram(httpd_req_t *req, size_t max_bytes, size_t *out_len,
                                  int64_t deadline_ms)
{
    const size_t total = req->content_len;
    if (total == 0 || total > max_bytes) {
        return NULL;
    }
    /* Always allocate total + 1 and NUL-terminate (F04). */
    uint8_t *buf = heap_caps_malloc(total + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(total + 1);
    }
    if (buf == NULL) return NULL;

    const int64_t deadline_us = esp_timer_get_time() + deadline_ms * 1000LL;
    size_t got = 0;
    size_t since_yield = 0;
    int timeouts = 0;
    while (got < total) {
        if (esp_timer_get_time() >= deadline_us) {
            free(buf);
            return NULL;
        }
        const size_t want = (total - got < 4096) ? (total - got) : 4096;
        const int n = httpd_req_recv(req, (char *)(buf + got), want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 5) continue;
            free(buf);
            return NULL;
        }
        if (n <= 0) {
            free(buf);
            return NULL;
        }
        timeouts = 0;
        got += (size_t)n;
        since_yield += (size_t)n;
        if (since_yield >= 32768) {
            since_yield = 0;
            vTaskDelay(1);
        }
    }
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

static uint8_t *recv_body_psram(httpd_req_t *req, size_t max_bytes, size_t *out_len,
                                int64_t deadline_ms)
{
    return net_http_recv_body_psram(req, max_bytes, out_len, deadline_ms);
}

esp_err_t net_http_send_json_err(httpd_req_t *req, const char *status, const char *msg)
{
    char esc[192], resp[256];
    face_proto_json_escape(esc, sizeof(esc), msg ? msg : "error");
    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}\n", esc);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t send_json_err(httpd_req_t *req, const char *status, const char *msg)
{
    return net_http_send_json_err(req, status, msg);
}

void net_http_drain_small_body(httpd_req_t *req)
{
    size_t rem = req->content_len;
    if (rem == 0 || rem > 512) return;
    char sink[64];
    while (rem > 0) {
        const size_t want = (rem < sizeof(sink)) ? rem : sizeof(sink);
        const int n = httpd_req_recv(req, sink, want);
        if (n <= 0) break;
        rem -= (size_t)n;
    }
}

static void drain_small_body(httpd_req_t *req)
{
    net_http_drain_small_body(req);
}

/* ---- WebSocket ---- */

static esp_err_t ws_post_handshake_cb(httpd_req_t *req)
{
    uint32_t auth_gen = 0u;
    if (!net_http_check_auth_gen(req, &auth_gen)) {
        return ESP_FAIL;
    }
    if (!net_ws_register_fd_gen(httpd_req_to_sockfd(req), auth_gen)) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    const int fd = httpd_req_to_sockfd(req);
    /* Authenticate once at handshake via ws_post_handshake_cb; on subsequent WS
     * data frames HTTP headers are absent, so check fd registration and close
     * with a WS Close frame rather than sending HTTP 401 over WS (M-2, M-9). */
    if (!net_ws_is_registered(fd)) {
        if (net_auth_is_enabled() || !net_ws_register_fd(fd)) {
            uint8_t close_code[2] = { 0x03u, 0xF0u }; /* 1008 Policy Violation */
            httpd_ws_frame_t cf = {
                .final = true,
                .type = HTTPD_WS_TYPE_CLOSE,
                .payload = close_code,
                .len = sizeof(close_code),
            };
            (void)httpd_ws_send_frame(req, &cf);
            return ESP_FAIL;
        }
    }
    httpd_ws_frame_t pkt = { 0 };
    esp_err_t ret = httpd_ws_recv_frame(req, &pkt, 0);
    if (ret != ESP_OK) return ret;
    if (pkt.len > WS_MAX_FRAME_CAP) return ESP_ERR_INVALID_SIZE;

    uint8_t *buf = NULL;
    if (pkt.len > 0) {
        buf = heap_caps_malloc(pkt.len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) buf = malloc(pkt.len + 1);
        if (buf == NULL) return ESP_ERR_NO_MEM;
        pkt.payload = buf;
        ret = httpd_ws_recv_frame(req, &pkt, pkt.len);
        if (ret != ESP_OK) {
            free(buf);
            return ret;
        }
        buf[pkt.len] = '\0';
    }

    if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
        net_ws_unregister_fd(httpd_req_to_sockfd(req));
        free(buf);
        return ESP_OK;
    }
    if (pkt.type == HTTPD_WS_TYPE_PING) {
        httpd_ws_frame_t pong = {
            .final = true,
            .type = HTTPD_WS_TYPE_PONG,
            .payload = buf,
            .len = pkt.len,
        };
        ret = httpd_ws_send_frame(req, &pong);
        free(buf);
        return ret;
    }
    if (pkt.type == HTTPD_WS_TYPE_TEXT) {
        bool should_reboot = false;
        char *reply = cmd_dispatch_json((const char *)(buf ? buf : (const uint8_t *)""),
                                        pkt.len, &should_reboot);
        free(buf);
        if (reply != NULL) {
            size_t rlen = strlen(reply);
            while (rlen > 0 && (reply[rlen - 1] == '\n' || reply[rlen - 1] == '\r')) rlen--;
            httpd_ws_frame_t resp = {
                .final = true,
                .type = HTTPD_WS_TYPE_TEXT,
                .payload = (uint8_t *)reply,
                .len = rlen,
            };
            ret = httpd_ws_send_frame(req, &resp);
            free(reply);
            if (should_reboot) net_schedule_restart(250);
            return ret;
        }
        return ESP_ERR_NO_MEM;
    }
    free(buf);
    return ESP_OK;
}

/* ---- Core pages & info ---- */

static esp_err_t index_handler(httpd_req_t *req)
{
    const size_t len = (size_t)(_binary_index_html_end - _binary_index_html_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, _binary_index_html_start, (ssize_t)len);
}

static esp_err_t info_handler(httpd_req_t *req)
{
    /* When auth is enabled and caller is unauthenticated, return only minimal
     * discovery metadata (no Wi-Fi SSID, prompt, widget, agent, or presence). (R2-H2) */
    if (net_auth_is_enabled() && !net_http_check_auth(req)) {
        const esp_app_desc_t *desc = esp_app_get_description();
        const esp_partition_t *run_part = esp_ota_get_running_partition();
        char esc_ver[64], esc_part[48], resp[256];
        face_proto_json_escape(esc_ver, sizeof(esc_ver), desc ? desc->version : "?");
        face_proto_json_escape(esc_part, sizeof(esc_part), run_part ? run_part->label : "?");
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"version\":\"%s\",\"partition\":\"%s\""
                 ",\"auth_enabled\":true,\"boot_healthy\":%s}\n",
                 esc_ver, esc_part, face_app_is_healthy() ? "true" : "false");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_sendstr(req, resp);
    }
    bool unused = false;
    static const char q[] = "{\"cmd\":\"stats\"}";
    char *reply = cmd_dispatch_json(q, sizeof(q) - 1, &unused);
    if (reply == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, reply, HTTPD_RESP_USE_STRLEN);
    free(reply);
    return err;
}

static esp_err_t auth_post_handler(httpd_req_t *req)
{
    if (net_auth_is_enabled() && !net_http_check_auth(req)) {
        return net_http_send_unauthorized(req);
    }
    size_t len = 0;
    uint8_t *body = recv_body_psram(req, 512, &len, 10000);
    if (body == NULL) {
        return send_json_err(req, "400 Bad Request", "invalid body");
    }
    face_cmd_t cmd;
    if (face_proto_parse((const char *)body, len, &cmd) != 0) {
        /* Also allow bare {"token":"..."} without "cmd", skipping leading whitespace (X-2). */
        const char *p = (const char *)body;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        char wrapped[640];
        const int wn = snprintf(wrapped, sizeof(wrapped), "{\"cmd\":\"auth\",%s",
                                (*p == '{') ? (p + 1) : "");
        if (wn <= 0 || (size_t)wn >= sizeof(wrapped) ||
            face_proto_parse(wrapped, (size_t)wn, &cmd) != 0) {
            free(body);
            return send_json_err(req, "400 Bad Request", "invalid auth json");
        }
    }
    free(body);
    if (!cmd.has_token) {
        return send_json_err(req, "400 Bad Request", "missing token field");
    }
    esp_err_t err = (cmd.token[0] == '\0') ? net_auth_clear() : net_auth_set_token(cmd.token);
    if (err != ESP_OK) {
        if (err == ESP_ERR_INVALID_ARG) {
            return send_json_err(req, "400 Bad Request", "token must be empty (clear) or 4..95 chars");
        }
        return send_json_err(req, "500 Internal Server Error", "auth persistence failed");
    }
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"auth_enabled\":%s}\n",
             net_auth_is_enabled() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t cmd_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = recv_body_psram(req, WS_MAX_FRAME_CAP, &len, 20000);
    if (body == NULL) {
        return send_json_err(req, "400 Bad Request", "invalid content length or receive timeout");
    }
    bool should_reboot = false;
    char *reply = cmd_dispatch_json((const char *)body, len, &should_reboot);
    free(body);
    if (reply == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, reply, HTTPD_RESP_USE_STRLEN);
    free(reply);
    if (should_reboot) net_schedule_restart(250);
    return err;
}

static esp_err_t snapshot_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    return http_async_enqueue(req, HTTP_ASYNC_SNAPSHOT, 0);
}

static esp_err_t screenshot_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    return http_async_enqueue(req, HTTP_ASYNC_SCREENSHOT, 0);
}

/* ---- Animated 3-phase PSRAM-buffered OTA ---- */

static esp_err_t ota_upload_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (update_part == NULL) {
        return send_json_err(req, "500 Internal Server Error", "no update partition");
    }
    const size_t total = req->content_len;
    if (total == 0 || total > update_part->size) {
        return send_json_err(req, "400 Bad Request", "invalid firmware size");
    }

    bool rollback_test = false;
    char query[96];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[16];
        if (httpd_query_key_value(query, "rollback_test", val, sizeof(val)) == ESP_OK &&
            strcmp(val, "1") == 0) {
            rollback_test = true;
        }
    }

    ESP_LOGI(TAG, "OTA upload started -> %s (%u bytes, rollback_test=%d)",
             update_part->label, (unsigned)total, rollback_test ? 1 : 0);

    face_app_flush_prefs();
    (void)face_app_set_mirror(false);
    display_stream_close();
    media_player_clear("ota");
    face_app_clear_all_overlays();
    face_app_set_ota_progress(true, 0, "Downloading update... 0%");

    uint8_t *fw_buf = NULL;
    if (total <= 6u * 1024u * 1024u) {
        fw_buf = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    esp_ota_handle_t ota_handle = 0;
    bool ota_begun = false;
    esp_err_t err = ESP_OK;
    size_t received = 0;
    int last_pct = -1;
    const int64_t deadline_us = esp_timer_get_time() + 180000000LL;

    if (fw_buf != NULL) {
        size_t since_yield = 0;
        int timeouts = 0;
        while (received < total) {
            if (esp_timer_get_time() >= deadline_us) {
                err = ESP_ERR_TIMEOUT;
                break;
            }
            const size_t want = (total - received < 16384) ? (total - received) : 16384;
            const int n = httpd_req_recv(req, (char *)(fw_buf + received), want);
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++timeouts <= 5) continue;
                err = ESP_ERR_TIMEOUT;
                break;
            }
            if (n <= 0) {
                err = ESP_FAIL;
                break;
            }
            timeouts = 0;
            if (received == 0 && fw_buf[0] != 0xE9) {
                err = ESP_ERR_OTA_VALIDATE_FAILED;
                break;
            }
            received += (size_t)n;
            const int pct = (int)((received * 100u) / total);
            if (pct != last_pct && (pct == 100 || pct - last_pct >= 2)) {
                last_pct = pct;
                char msg[64];
                snprintf(msg, sizeof(msg), "Downloading update... %d%%", pct);
                face_app_set_ota_progress(true, pct, msg);
            }
            since_yield += (size_t)n;
            if (since_yield >= 32768) {
                since_yield = 0;
                vTaskDelay(1);
            }
        }
        if (err == ESP_OK) {
            face_app_set_ota_progress(true, 100, "Installing to flash... hold tight!");
            vTaskDelay(pdMS_TO_TICKS(450));
            (void)display_brightness(0);

            err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
            if (err == ESP_OK) {
                ota_begun = true;
                size_t wrote = 0;
                while (wrote < received) {
                    const size_t step = (received - wrote < 32768) ? (received - wrote) : 32768;
                    err = esp_ota_write(ota_handle, fw_buf + wrote, step);
                    if (err != ESP_OK) break;
                    wrote += step;
                    vTaskDelay(1);
                }
            }
        }
        free(fw_buf);
    } else {
        uint8_t *chunk = malloc(4096);
        if (chunk == NULL) {
            face_app_set_ota_progress(false, 0, "");
            return send_json_err(req, "500 Internal Server Error", "oom");
        }
        (void)display_brightness(0);
        err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
        if (err == ESP_OK) {
            ota_begun = true;
            size_t since_yield = 0;
            int timeouts = 0;
            while (received < total) {
                if (esp_timer_get_time() >= deadline_us) {
                    err = ESP_ERR_TIMEOUT;
                    break;
                }
                const size_t want = (total - received < 4096) ? (total - received) : 4096;
                const int n = httpd_req_recv(req, (char *)chunk, want);
                if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                    if (++timeouts <= 3) continue;
                    err = ESP_ERR_TIMEOUT;
                    break;
                }
                if (n <= 0) {
                    err = ESP_FAIL;
                    break;
                }
                timeouts = 0;
                if (received == 0 && chunk[0] != 0xE9) {
                    err = ESP_ERR_OTA_VALIDATE_FAILED;
                    break;
                }
                err = esp_ota_write(ota_handle, chunk, (size_t)n);
                if (err != ESP_OK) break;
                received += (size_t)n;
                since_yield += (size_t)n;
                if (since_yield >= 16384) {
                    since_yield = 0;
                    vTaskDelay(1);
                }
            }
        }
        free(chunk);
    }

    if (err != ESP_OK) {
        if (ota_begun) esp_ota_abort(ota_handle);
        face_app_set_ota_progress(false, 0, "");
        (void)display_brightness(face_app_get_day_brightness());
        return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        face_app_set_ota_progress(false, 0, "");
        (void)display_brightness(face_app_get_day_brightness());
        return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        face_app_set_ota_progress(false, 0, "");
        (void)display_brightness(face_app_get_day_brightness());
        return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    if (rollback_test && net_ensure_nvs() == ESP_OK) {
        nvs_handle_t h;
        if (nvs_open(NET_NVS_OTA_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u8(h, "rollback_test", 1);
            nvs_commit(h);
            nvs_close(h);
        }
    }

    (void)display_brightness(face_app_get_day_brightness());
    face_app_set_ota_progress(true, 100, "Update complete! Rebooting...");

    char resp[192];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"partition\":\"%s\",\"bytes\":%u,\"rollback_test\":%s,\"rebooting\":true}\n",
             update_part->label, (unsigned)received, rollback_test ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    const esp_err_t sret = httpd_resp_sendstr(req, resp);
    ESP_LOGI(TAG, "OTA complete -> %s (%u bytes); rebooting", update_part->label, (unsigned)received);
    net_schedule_restart(1100);
    return sret;
}

/* ---- Ephemeral media, mic & speech ---- */

static esp_err_t media_upload_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    face_app_wake();
    size_t len = 0;
    uint8_t *data = recv_body_psram(req, MEDIA_MAX_BYTES, &len, 30000);
    if (data == NULL) {
        return send_json_err(req, "400 Bad Request", "invalid media size or receive error");
    }
    char query[640] = { 0 };
    (void)httpd_req_get_url_query_str(req, query, sizeof(query));
    char tmp[32], caption[220] = { 0 }, after_face[24] = { 0 }, after_say[220] = { 0 };
    uint32_t ms = 5000, after_ms = 3500;
    bool dismiss_on_touch = true;
    bool pip = false;

    net_http_get_query_decoded(query, "ms", tmp, sizeof(tmp));
    if (tmp[0]) ms = (uint32_t)atoi(tmp);
    net_http_get_query_decoded(query, "caption", caption, sizeof(caption));
    net_http_get_query_decoded(query, "after_face", after_face, sizeof(after_face));
    net_http_get_query_decoded(query, "after_ms", tmp, sizeof(tmp));
    if (tmp[0]) after_ms = (uint32_t)atoi(tmp);
    net_http_get_query_decoded(query, "after_say", after_say, sizeof(after_say));
    net_http_get_query_decoded(query, "dismiss_on_touch", tmp, sizeof(tmp));
    if (strcmp(tmp, "0") == 0 || strcmp(tmp, "false") == 0) dismiss_on_touch = false;
    net_http_get_query_decoded(query, "pip", tmp, sizeof(tmp));
    if (strcmp(tmp, "1") == 0 || strcmp(tmp, "true") == 0) pip = true;

    const esp_err_t err = media_player_show_ex(data, len, ms, caption, after_face,
                                               after_ms, after_say, dismiss_on_touch, pip);
    if (err != ESP_OK) {
        free(data);
        return send_json_err(req, "400 Bad Request", esp_err_to_name(err));
    }
    media_state_t st;
    media_player_get_state(&st);
    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"kind\":\"%s\",\"pip\":%s,\"width\":%d,\"height\":%d"
             ",\"frames\":%d,\"ms\":%" PRIu32 ",\"psram_bytes\":%u}\n",
             st.kind, st.pip ? "true" : "false", st.width, st.height, st.frame_count,
             st.remaining_ms, (unsigned)st.psram_bytes);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t media_clear_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    media_player_clear("cleared");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

static esp_err_t mic_wav_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[256] = { 0 }, tmp[16] = { 0 };
    int ms = 500;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "ms", tmp, sizeof(tmp));
        if (tmp[0]) ms = atoi(tmp);
    }
    if (ms < 50) ms = 50;
    if (ms > 3000) ms = 3000;
    return http_async_enqueue(req, HTTP_ASYNC_MIC, ms);
}

static esp_err_t mic_start_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[64] = { 0 }, tmp[16] = { 0 };
    uint32_t max_ms = 10000;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "max_ms", tmp, sizeof(tmp));
        if (tmp[0]) max_ms = (uint32_t)atoi(tmp);
    }
    const esp_err_t err = audio_rec_start(max_ms);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_err(req, "409 Conflict", "recording already active");
    }
    if (err != ESP_OK) {
        return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"recording\":true}\n");
}

static esp_err_t mic_stop_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    uint8_t *wav = NULL;
    size_t wav_bytes = 0;
    const esp_err_t err = audio_rec_stop(&wav, &wav_bytes);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_err(req, "409 Conflict", "no active recording");
    }
    if (err != ESP_OK || wav == NULL) {
        free(wav);
        return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_send(req, (const char *)wav, (ssize_t)wav_bytes);
    free(wav);
    return sret;
}

static esp_err_t speak_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    face_app_wake();
    char query[512] = { 0 }, text[220] = { 0 }, face_name[24] = { 0 }, style_name[16] = "bubble", tmp[16] = { 0 };
    uint32_t ms = 5000;
    /* Default async=true so single-threaded httpd stays responsive for /api/speak/stop (M-11). */
    bool run_async = true;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "text", text, sizeof(text));
        net_http_get_query_decoded(query, "face", face_name, sizeof(face_name));
        net_http_get_query_decoded(query, "style", tmp, sizeof(tmp));
        if (tmp[0]) snprintf(style_name, sizeof(style_name), "%s", tmp);
        net_http_get_query_decoded(query, "ms", tmp, sizeof(tmp));
        if (tmp[0]) ms = (uint32_t)atoi(tmp);
        net_http_get_query_decoded(query, "async", tmp, sizeof(tmp));
        if (strcmp(tmp, "0") == 0 || strcmp(tmp, "false") == 0) run_async = false;
        else if (strcmp(tmp, "1") == 0 || strcmp(tmp, "true") == 0) run_async = true;
        net_http_get_query_decoded(query, "sync", tmp, sizeof(tmp));
        if (strcmp(tmp, "1") == 0 || strcmp(tmp, "true") == 0) run_async = false;
    }
    size_t len = 0;
    uint8_t *wav = NULL;
    if (req->content_len > 0) {
        wav = recv_body_psram(req, 512 * 1024, &len, 20000);
        if (wav == NULL) {
            return send_json_err(req, "400 Bad Request", "invalid wav body (max 512 KB)");
        }
    }
    if (text[0] != '\0') {
        face_app_say(text, ms, face_text_style_from_name(style_name),
                     face_name[0] ? face_name : NULL, wav == NULL);
    } else if (face_name[0] != '\0') {
        (void)face_app_express(face_name, 1.0f, ms, false);
    }
    esp_err_t aerr = ESP_OK;
    if (wav != NULL && len > 0) {
        if (run_async) {
            aerr = audio_play_wav_async(wav, len);
            if (aerr != ESP_OK) free(wav);
        } else {
            aerr = audio_init();
            if (aerr == ESP_OK) aerr = audio_play_wav(wav, len);
            free(wav);
        }
    }
    if (aerr != ESP_OK) {
        const char *st = (aerr == ESP_ERR_INVALID_STATE) ? "409 Conflict"
                         : (aerr == ESP_ERR_INVALID_ARG || aerr == ESP_ERR_NOT_SUPPORTED)
                               ? "400 Bad Request"
                               : "500 Internal Server Error";
        return send_json_err(req, st, esp_err_to_name(aerr));
    }
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"wav_bytes\":%u,\"async\":%s}\n",
             (unsigned)len, run_async ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t speak_stop_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    drain_small_body(req);
    audio_stop_playback();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"stopped\":true}\n");
}

/* ---- MicroSD ---- */

static esp_err_t sd_status_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[160] = { 0 }, dir[128] = "/";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char tmp[128];
        net_http_get_query_decoded(query, "dir", tmp, sizeof(tmp));
        if (tmp[0]) snprintf(dir, sizeof(dir), "%s", tmp);
    }
    sd_info_t info;
    sd_get_info(&info);
    char *list = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *resp = heap_caps_malloc(4352, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (list == NULL || resp == NULL) {
        free(list);
        free(resp);
        return send_json_err(req, "500 Internal Server Error", "oom");
    }
    if (info.mounted) {
        (void)sd_list_json(dir, list, 4096);
    } else {
        snprintf(list, 4096, "[]");
    }
    char esc_name[48];
    face_proto_json_escape(esc_name, sizeof(esc_name), info.name);
    snprintf(resp, 4352,
             "{\"ok\":true,\"mounted\":%s,\"name\":\"%s\",\"total_mb\":%" PRIu32
             ",\"free_mb\":%" PRIu32 ",\"entries\":%s}\n",
             info.mounted ? "true" : "false", esc_name, info.total_mb, info.free_mb, list);
    free(list);
    httpd_resp_set_type(req, "application/json");
    const esp_err_t sret = httpd_resp_sendstr(req, resp);
    free(resp);
    return sret;
}

static esp_err_t sd_file_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[192] = { 0 }, rel[128] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "path", rel, sizeof(rel));
    }
    uint8_t *data = NULL;
    size_t len = 0;
    const esp_err_t err = sd_read_file(rel, &data, &len);
    if (err != ESP_OK || data == NULL) {
        return send_json_err(req, (err == ESP_ERR_NOT_FOUND) ? "404 Not Found" : "400 Bad Request", "read failed");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    const esp_err_t sret = httpd_resp_send(req, (const char *)data, (ssize_t)len);
    free(data);
    return sret;
}

static esp_err_t sd_file_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[192] = { 0 }, rel[128] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "path", rel, sizeof(rel));
    }
    size_t len = 0;
    uint8_t *data = recv_body_psram(req, MEDIA_MAX_BYTES, &len, 30000);
    if (data == NULL) return send_json_err(req, "400 Bad Request", "invalid body");
    const esp_err_t err = sd_write_file(rel, data, len);
    free(data);
    if (err != ESP_OK) return send_json_err(req, "400 Bad Request", "write failed");
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"bytes\":%u}\n", (unsigned)len);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t sd_file_del_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[192] = { 0 }, rel[128] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "path", rel, sizeof(rel));
    }
    if (sd_delete_file(rel) != ESP_OK) return send_json_err(req, "404 Not Found", "delete failed");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

static esp_err_t sd_play_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[256] = { 0 }, rel[128] = { 0 }, tmp[32] = { 0 };
    uint32_t ms = 5000;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "path", rel, sizeof(rel));
        net_http_get_query_decoded(query, "ms", tmp, sizeof(tmp));
        if (tmp[0]) ms = (uint32_t)atoi(tmp);
    }
    uint8_t *data = NULL;
    size_t len = 0;
    esp_err_t err = sd_read_file(rel, &data, &len);
    if (err != ESP_OK || data == NULL) return send_json_err(req, "404 Not Found", "file not found");
    err = media_player_show(data, len, ms, "", "", 0, "", true);
    if (err != ESP_OK) {
        free(data);
        return send_json_err(req, "400 Bad Request", "unsupported media");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

static esp_err_t sd_load_pack_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char query[256] = { 0 }, rel[128] = { 0 }, tmp[16] = { 0 };
    bool persist = true;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "path", rel, sizeof(rel));
        net_http_get_query_decoded(query, "persist", tmp, sizeof(tmp));
        if (strcmp(tmp, "0") == 0 || strcmp(tmp, "false") == 0) persist = false;
    }
    uint8_t *data = NULL;
    size_t len = 0;
    if (sd_read_file(rel, &data, &len) != ESP_OK || data == NULL) {
        return send_json_err(req, "404 Not Found", "pack file not found on SD");
    }
    char ebuf[128] = { 0 };
    const int rc = face_app_apply_pack_json((const char *)data, len, persist, ebuf, sizeof(ebuf));
    free(data);
    if (rc != 0) return send_json_err(req, "400 Bad Request", ebuf);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

/* ---- Packs ---- */

static esp_err_t pack_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *sum = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *resp = heap_caps_malloc(2560, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (sum == NULL || resp == NULL) {
        free(sum);
        free(resp);
        return send_json_err(req, "500 Internal Server Error", "oom");
    }
    if (face_app_get_pack_summary(sum, 2048) < 0) snprintf(sum, 2048, "{}");
    pack_storage_info_t pi;
    pack_storage_stats(&pi);
    snprintf(resp, 2560,
             "{\"ok\":true,\"pack\":%s,\"persisted\":%s,\"saved_bytes\":%" PRIu32
             ",\"storage_mounted\":%s,\"storage_used\":%" PRIu32 ",\"storage_total\":%" PRIu32 "}\n",
             sum, pi.has_saved ? "true" : "false", pi.saved_bytes,
             pi.mounted ? "true" : "false", pi.used_bytes, pi.total_bytes);
    free(sum);
    httpd_resp_set_type(req, "application/json");
    const esp_err_t sret = httpd_resp_sendstr(req, resp);
    free(resp);
    return sret;
}

static esp_err_t pack_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *data = recv_body_psram(req, FACE_PACK_MAX_JSON, &len, 15000);
    if (data == NULL) return send_json_err(req, "400 Bad Request", "invalid pack size (max 48 KB)");
    char query[128] = { 0 }, tmp[16] = { 0 };
    bool persist = true;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        net_http_get_query_decoded(query, "persist", tmp, sizeof(tmp));
        if (strcmp(tmp, "0") == 0 || strcmp(tmp, "false") == 0) persist = false;
    }
    char err[128] = { 0 };
    const int rc = face_app_apply_pack_json((const char *)data, len, persist, err, sizeof(err));
    free(data);
    if (rc != 0) return send_json_err(req, "400 Bad Request", err);
    return pack_get_handler(req);
}

static esp_err_t pack_reset_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    if (face_app_reset_pack() != 0) {
        return send_json_err(req, "500 Internal Server Error", "failed to clear saved pack");
    }
    return pack_get_handler(req);
}

/* ---- Clock, Stream redirect, Mirror & Settings (strict typed decoders) ---- */

static esp_err_t battery_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    battery_sample_now();
    ext_rtc_info_t rinfo;
    ext_rtc_get_info(&rinfo);
    if (rinfo.present) {
        (void)ext_rtc_read_epoch(NULL, NULL);
    }
    battery_info_t bi;
    battery_get_info(&bi);
    char resp[512];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"present\":%s,\"voltage_mv\":%d,\"instant_mv\":%d,\"percent\":%d"
             ",\"charging\":%s,\"raw\":%d,\"adc_mv\":%d,\"cali\":%s"
             ",\"rtc_retained\":%s,\"boot_epoch\":%" PRId64
             ",\"rtc\":{\"present\":%s,\"chip\":\"%s\",\"addr\":\"0x%02x\""
             ",\"vlf\":%s,\"epoch\":%" PRId64 "}}\n",
             bi.present ? "true" : "false", bi.voltage_mv, bi.instant_mv, bi.percent,
             bi.charging ? "true" : "false", bi.raw, bi.adc_mv,
             bi.cali_ok ? "true" : "false",
             bi.rtc_retained_at_boot ? "true" : "false", bi.boot_epoch,
             bi.rtc_present ? "true" : "false",
             bi.rtc_chip[0] ? bi.rtc_chip : "none",
             bi.rtc_addr,
             bi.rtc_vlf ? "true" : "false",
             bi.rtc_epoch);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t i2c_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char resp[640];
    (void)ext_rtc_i2c_scan_json(resp, sizeof(resp));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t clock_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    net_info_t ni;
    net_get_info(&ni);
    char esc_tz[96], resp[320];
    face_proto_json_escape(esc_tz, sizeof(esc_tz), ni.tz);
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"synced\":%s,\"epoch\":%" PRId64 ",\"time\":\"%s\""
             ",\"tz\":\"%s\",\"overlay\":%s,\"night_enabled\":%s"
             ",\"night_start\":%d,\"night_end\":%d,\"night_brightness\":%d}\n",
             ni.time_synced ? "true" : "false", ni.epoch, ni.time_str,
             esc_tz, ni.clock_overlay ? "true" : "false",
             ni.night_enabled ? "true" : "false",
             ni.night_start, ni.night_end, ni.night_brightness);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t clock_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = recv_body_psram(req, 1024, &len, 10000);
    if (body == NULL) {
        return send_json_err(req, "400 Bad Request", "invalid body");
    }
    face_cmd_t cmd;
    char ebuf[96] = { 0 };
    if (face_proto_parse_clock((const char *)body, len, &cmd, ebuf, sizeof(ebuf)) != 0) {
        free(body);
        return send_json_err(req, "400 Bad Request", ebuf);
    }
    free(body);

    net_clock_cfg_t cfg;
    net_clock_get(&cfg);
    if (cmd.tz[0] != '\0') snprintf(cfg.tz, sizeof(cfg.tz), "%s", cmd.tz);
    if (cmd.has_show_clock) cfg.clock_overlay = cmd.show_clock;
    if (cmd.has_night_enabled) cfg.night_enabled = cmd.night_enabled;
    if (cmd.has_night_start) cfg.night_start = cmd.night_start;
    if (cmd.has_night_end) cfg.night_end = cmd.night_end;
    if (cmd.has_night_brightness) cfg.night_brightness = cmd.night_brightness;
    (void)net_clock_set(&cfg, true);
    return clock_get_handler(req);
}

static esp_err_t stream_redirect_handler(httpd_req_t *req)
{
    /* Redirect to the same host/interface the client arrived on (F40). */
    char host[96] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK && host[0] != '\0') {
        char *colon = strchr(host, ':');
        if (colon != NULL) *colon = '\0';
    } else {
        struct sockaddr_in saddr;
        socklen_t slen = sizeof(saddr);
        if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&saddr, &slen) == 0 &&
            saddr.sin_family == AF_INET) {
            inet_ntop(AF_INET, &saddr.sin_addr, host, sizeof(host));
        } else {
            net_get_active_ip(host, sizeof(host));
        }
    }
    char loc[128];
    snprintf(loc, sizeof(loc), "http://%s:%d/stream", host, NET_STREAM_PORT);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", loc);
    return httpd_resp_sendstr(req, "redirecting to MJPEG stream\n");
}

static esp_err_t mirror_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    bool has_enabled = false;
    bool enabled = false;
    if (req->content_len > 0) {
        size_t len = 0;
        uint8_t *body = recv_body_psram(req, 1024, &len, 10000);
        if (body == NULL) {
            return send_json_err(req, "400 Bad Request", "invalid body");
        }
        char ebuf[96] = { 0 };
        const int rc = face_proto_parse_mirror((const char *)body, len, &has_enabled,
                                               &enabled, ebuf, sizeof(ebuf));
        free(body);
        if (rc != 0) {
            return send_json_err(req, "400 Bad Request", ebuf);
        }
    }
    const bool target = has_enabled ? enabled : !face_app_is_mirror();
    const esp_err_t err = face_app_set_mirror(target);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (err != ESP_OK) {
        httpd_resp_set_status(req, (err == ESP_ERR_INVALID_STATE) ? "409 Conflict" : "500 Internal Server Error");
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\",\"mirror\":%s}\n",
                 esp_err_to_name(err), face_app_is_mirror() ? "true" : "false");
        return httpd_resp_sendstr(req, resp);
    }
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"mirror\":%s}\n",
             face_app_is_mirror() ? "true" : "false");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    face_app_stats_t st;
    face_app_get_stats(&st);
    char resp[288];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"brightness\":%d,\"volume\":%d,\"sound\":%s"
             ",\"timeout_s\":%" PRIu32 ",\"sleeping\":%s,\"hud_open\":%s,\"auth_enabled\":%s}\n",
             st.brightness, st.volume, st.sound_enabled ? "true" : "false",
             st.timeout_s, st.sleeping ? "true" : "false", st.hud_open ? "true" : "false",
             net_auth_is_enabled() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t settings_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = recv_body_psram(req, 4096, &len, 10000);
    if (body == NULL) {
        return send_json_err(req, "400 Bad Request", "invalid body");
    }
    face_settings_patch_t patch;
    char ebuf[96] = { 0 };
    if (face_proto_parse_settings((const char *)body, len, &patch, ebuf, sizeof(ebuf)) != 0) {
        free(body);
        return send_json_err(req, "400 Bad Request", ebuf);
    }
    free(body);

    /* Apply hardware-checked volume BEFORE committing prefs so codec failure
     * returns HTTP 500 without falsely persisting the volume (R2-M3). */
    if (patch.has_volume) {
        esp_err_t aerr = audio_init();
        if (aerr == ESP_OK) {
            aerr = audio_set_volume(patch.volume);
        }
        if (aerr != ESP_OK) {
            return send_json_err(req, "500 Internal Server Error", "audio volume set failed");
        }
    }

    /* Apply validated patch atomically (F04, F20). */
    if (patch.has_brightness) {
        face_app_set_day_brightness(patch.brightness);
        if (!face_app_is_sleeping()) (void)display_brightness(patch.brightness);
    }
    if (patch.has_volume) {
        face_app_set_volume_pref(patch.volume, true);
    }
    if (patch.has_timeout_s) {
        face_app_set_screen_timeout(patch.timeout_s, true);
    }
    if (patch.has_sound) {
        face_app_set_sound_pref(patch.sound, true);
    }
    if (patch.has_hud) {
        face_app_set_hud_open(patch.hud_open);
    }
    if (patch.has_sleep) {
        if (patch.sleep_now) face_app_sleep();
        else face_app_wake();
    }
    if (patch.has_wake && patch.wake_now) {
        face_app_wake();
    }
    return settings_get_handler(req);
}

static esp_err_t vision_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    bool en = false, ec = false, pres = false;
    float vx = 0.0f, vy = 0.0f, vc = 0.0f;
    face_app_get_vision(&en, &ec, &pres, &vx, &vy, &vc);
    camera_consumers_t cc;
    camera_get_consumers(&cc);
    uint32_t attn_count = 0;
    char last_attn[16] = { 0 }, esc_attn[32];
    camera_vision_get_attention_stats(&attn_count, last_attn, sizeof(last_attn));
    face_proto_json_escape(esc_attn, sizeof(esc_attn), last_attn);
    char resp[320];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"enabled\":%s,\"eye_contact\":%s,\"present\":%s"
             ",\"x\":%.3f,\"y\":%.3f,\"confidence\":%.2f"
             ",\"attention_count\":%" PRIu32 ",\"last_attention\":\"%s\""
             ",\"consumers\":{\"mirror\":%d,\"mjpeg\":%d,\"snapshot\":%d,\"vision\":%d}}\n",
             en ? "true" : "false", ec ? "true" : "false", pres ? "true" : "false",
             vx, vy, vc, attn_count, esc_attn, cc.mirror, cc.mjpeg, cc.snapshot, cc.vision);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t vision_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    bool he = false, en = false, hc = false, ec = false;
    if (req->content_len > 0) {
        size_t len = 0;
        uint8_t *body = recv_body_psram(req, 512, &len, 10000);
        if (body == NULL) return send_json_err(req, "400 Bad Request", "invalid body");
        char ebuf[96] = { 0 };
        const int rc = face_proto_parse_vision((const char *)body, len, &he, &en, &hc, &ec, ebuf, sizeof(ebuf));
        free(body);
        if (rc != 0) return send_json_err(req, "400 Bad Request", ebuf);
    }
    bool cur_en = false, cur_ec = false;
    face_app_get_vision(&cur_en, &cur_ec, NULL, NULL, NULL, NULL);
    /* Only toggle enabled when neither enabled nor eye_contact was provided (I-5). */
    const bool target = he ? en : (hc ? cur_en : !cur_en);
    const esp_err_t err = face_app_set_vision(target, ec, hc);
    if (err != ESP_OK) return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    return vision_get_handler(req);
}

static esp_err_t voice_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    net_voice_stats_t vs;
    net_voice_get_stats(&vs);
    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"active\":%s,\"port\":%d,\"ref\":%s,\"gen\":%u"
             ",\"rx_frames\":%u,\"tx_frames\":%u,\"stale_dropped\":%u"
             ",\"underruns\":%u,\"overruns\":%u,\"barge_ins\":%u}\n",
             vs.active ? "true" : "false", vs.port, vs.ref_enabled ? "true" : "false",
             (unsigned)vs.gen, (unsigned)vs.rx_frames, (unsigned)vs.tx_frames,
             (unsigned)vs.stale_dropped, (unsigned)vs.underruns, (unsigned)vs.overruns,
             (unsigned)vs.barge_ins);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t agent_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *aj = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *resp = heap_caps_malloc(2304, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!aj || !resp) {
        free(aj);
        free(resp);
        return send_json_err(req, "500 Internal Server Error", "oom");
    }
    if (face_app_agent_status_json(aj, 2048) < 0) snprintf(aj, 2048, "{}");
    const int n = snprintf(resp, 2304, "{\"ok\":true,\"agent\":%s}\n", aj);
    free(aj);
    if (n <= 0 || n >= 2304) {
        free(resp);
        return send_json_err(req, "500 Internal Server Error", "agent json overflow");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_sendstr(req, resp);
    free(resp);
    return sret;
}

static esp_err_t agent_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = recv_body_psram(req, 2048, &len, 10000);
    if (body == NULL) return send_json_err(req, "400 Bad Request", "invalid body");
    face_cmd_t cmd;
    char ebuf[96] = { 0 };
    if (face_proto_parse_agent((const char *)body, len, &cmd, ebuf, sizeof(ebuf)) != 0) {
        free(body);
        return send_json_err(req, "400 Bad Request", ebuf);
    }
    bool unused = false;
    char *reply = cmd_dispatch_json((const char *)body, len, &unused);
    free(body);
    if (reply == NULL) {
        return send_json_err(req, "500 Internal Server Error", "oom");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_send(req, reply, HTTPD_RESP_USE_STRLEN);
    free(reply);
    return sret;
}

static esp_err_t display_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    display_stream_stats_t ds;
    display_stream_get_stats(&ds);
    char esc_cap[192], resp[448];
    face_proto_json_escape(esc_cap, sizeof(esc_cap), ds.caption);
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"active\":%s,\"port\":%d,\"pip\":%s,\"dismiss_on_touch\":%s"
             ",\"frames\":%" PRIu32 ",\"dropped\":%" PRIu32
             ",\"width\":%d,\"height\":%d,\"fps\":%d,\"caption\":\"%s\"}\n",
             ds.active ? "true" : "false", NET_DISPLAY_PORT,
             ds.pip ? "true" : "false", ds.dismiss_on_touch ? "true" : "false",
             ds.frames, ds.dropped, ds.width, ds.height, ds.fps, esc_cap);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t prompt_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *pj = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *resp = heap_caps_malloc(2304, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pj == NULL || resp == NULL) {
        free(pj);
        free(resp);
        return send_json_err(req, "500 Internal Server Error", "oom");
    }
    if (face_app_prompt_status_json(pj, 2048) < 0 || pj[0] != '{') {
        snprintf(resp, 2304, "{\"ok\":true,\"active\":false}\n");
    } else {
        const int n = snprintf(resp, 2304, "{\"ok\":true,%s\n", pj + 1);
        if (n <= 0 || n >= 2304) {
            snprintf(resp, 2304, "{\"ok\":true,\"active\":false}\n");
        }
    }
    free(pj);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_sendstr(req, resp);
    free(resp);
    return sret;
}

static esp_err_t prompt_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = recv_body_psram(req, 2048, &len, 10000);
    if (body == NULL) return send_json_err(req, "400 Bad Request", "invalid body");
    face_prompt_spec_t spec;
    char ebuf[96] = { 0 };
    const int rc = face_proto_parse_prompt((const char *)body, len, &spec, ebuf, sizeof(ebuf));
    free(body);
    if (rc != 0) return send_json_err(req, "400 Bad Request", ebuf);
    if (face_app_show_prompt(&spec) != 0) {
        return send_json_err(req, "500 Internal Server Error", "failed to show prompt");
    }
    return prompt_get_handler(req);
}

static esp_err_t prompt_clear_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    drain_small_body(req);
    face_app_clear_prompt();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

static esp_err_t widget_get_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    char *wj = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *resp = heap_caps_malloc(2304, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (wj == NULL || resp == NULL) {
        free(wj);
        free(resp);
        return send_json_err(req, "500 Internal Server Error", "oom");
    }
    if (face_app_widget_status_json(wj, 2048) < 0 || wj[0] != '{') {
        snprintf(resp, 2304, "{\"ok\":true,\"active\":false}\n");
    } else {
        const int n = snprintf(resp, 2304, "{\"ok\":true,%s\n", wj + 1);
        if (n <= 0 || n >= 2304) {
            snprintf(resp, 2304, "{\"ok\":true,\"active\":false}\n");
        }
    }
    free(wj);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sret = httpd_resp_sendstr(req, resp);
    free(resp);
    return sret;
}

static esp_err_t widget_post_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    size_t len = 0;
    uint8_t *body = recv_body_psram(req, 2048, &len, 10000);
    if (body == NULL) return send_json_err(req, "400 Bad Request", "invalid body");
    face_widget_spec_t spec;
    char ebuf[96] = { 0 };
    const int rc = face_proto_parse_widget((const char *)body, len, &spec, ebuf, sizeof(ebuf));
    free(body);
    if (rc != 0) return send_json_err(req, "400 Bad Request", ebuf);
    if (face_app_show_widget(&spec) != 0) {
        return send_json_err(req, "500 Internal Server Error", "failed to show widget");
    }
    return widget_get_handler(req);
}

static esp_err_t widget_clear_handler(httpd_req_t *req)
{
    if (!net_http_check_auth(req)) return net_http_send_unauthorized(req);
    drain_small_body(req);
    face_app_clear_widget();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

esp_err_t net_http_stop(void)
{
    s_http_ready = false;
    /* Drain/complete any active or queued async requests BEFORE httpd_stop() so
     * httpd_req_async_handler_complete() still has a valid server/ctrl socket. */
    const esp_err_t aerr = http_async_stop();
    if (aerr != ESP_OK) {
        ESP_LOGE(TAG, "net_http_stop aborted: async worker still active (%s)",
                 esp_err_to_name(aerr));
        return aerr;
    }
    if (s_httpd == NULL) {
        return ESP_OK;
    }
    net_ws_set_httpd(NULL);
    const esp_err_t err = httpd_stop(s_httpd);
    if (err == ESP_OK) {
        s_httpd = NULL;
    } else {
        net_ws_set_httpd(s_httpd);
    }
    return err;
}

esp_err_t net_http_start(void)
{
    if (s_httpd != NULL) {
        if (s_http_ready) {
            return ESP_OK;
        }
        /* Previous partial start failed rollback; retry shutdown before restarting. */
        const esp_err_t serr = net_http_stop();
        if (serr != ESP_OK || s_httpd != NULL) {
            return (serr != ESP_OK) ? serr : ESP_ERR_INVALID_STATE;
        }
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = NET_HTTP_PORT;
    cfg.core_id = 0;
    cfg.stack_size = 12288;
    cfg.max_open_sockets = 8;
    cfg.max_uri_handlers = 92;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    cfg.open_fn = http_open_cb;
    cfg.close_fn = net_ws_close_cb;

    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    err = http_async_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "http_async_start failed: %s", esp_err_to_name(err));
        (void)net_http_stop();
        return err;
    }

    static const httpd_uri_t uris[] = {
        { .uri = "/",                .method = HTTP_GET,    .handler = index_handler },
        { .uri = "/api/info",        .method = HTTP_GET,    .handler = info_handler },
        { .uri = "/api/auth",        .method = HTTP_POST,   .handler = auth_post_handler },
        { .uri = "/api/cmd",         .method = HTTP_POST,   .handler = cmd_handler },
        { .uri = "/api/snapshot",    .method = HTTP_GET,    .handler = snapshot_handler },
        { .uri = "/api/screenshot",  .method = HTTP_GET,    .handler = screenshot_handler },
        { .uri = "/api/mirror",      .method = HTTP_POST,   .handler = mirror_post_handler },
        { .uri = "/api/display",     .method = HTTP_GET,    .handler = display_get_handler },
        { .uri = "/api/prompt",      .method = HTTP_GET,    .handler = prompt_get_handler },
        { .uri = "/api/prompt",      .method = HTTP_POST,   .handler = prompt_post_handler },
        { .uri = "/api/prompt/clear",.method = HTTP_POST,   .handler = prompt_clear_handler },
        { .uri = "/api/widget",      .method = HTTP_GET,    .handler = widget_get_handler },
        { .uri = "/api/widget",      .method = HTTP_POST,   .handler = widget_post_handler },
        { .uri = "/api/widget/clear",.method = HTTP_POST,   .handler = widget_clear_handler },
        { .uri = "/api/vision",      .method = HTTP_GET,    .handler = vision_get_handler },
        { .uri = "/api/vision",      .method = HTTP_POST,   .handler = vision_post_handler },
        { .uri = "/api/voice",       .method = HTTP_GET,    .handler = voice_get_handler },
        { .uri = "/api/agent",       .method = HTTP_GET,    .handler = agent_get_handler },
        { .uri = "/api/agent",       .method = HTTP_POST,   .handler = agent_post_handler },
        { .uri = "/api/stream",      .method = HTTP_GET,    .handler = stream_redirect_handler },
        { .uri = "/api/media",       .method = HTTP_POST,   .handler = media_upload_handler },
        { .uri = "/api/media/clear", .method = HTTP_POST,   .handler = media_clear_handler },
        { .uri = "/api/mic",         .method = HTTP_GET,    .handler = mic_wav_handler },
        { .uri = "/api/mic/start",   .method = HTTP_POST,   .handler = mic_start_handler },
        { .uri = "/api/mic/stop",    .method = HTTP_POST,   .handler = mic_stop_handler },
        { .uri = "/api/speak",       .method = HTTP_POST,   .handler = speak_post_handler },
        { .uri = "/api/speak/stop",  .method = HTTP_POST,   .handler = speak_stop_handler },
        { .uri = "/api/battery",     .method = HTTP_GET,    .handler = battery_get_handler },
        { .uri = "/api/i2c",         .method = HTTP_GET,    .handler = i2c_get_handler },
        { .uri = "/api/clock",       .method = HTTP_GET,    .handler = clock_get_handler },
        { .uri = "/api/clock",       .method = HTTP_POST,   .handler = clock_post_handler },
        { .uri = "/api/settings",    .method = HTTP_GET,    .handler = settings_get_handler },
        { .uri = "/api/settings",    .method = HTTP_POST,   .handler = settings_post_handler },
        { .uri = "/api/pack",        .method = HTTP_GET,    .handler = pack_get_handler },
        { .uri = "/api/pack",        .method = HTTP_POST,   .handler = pack_post_handler },
        { .uri = "/api/pack/reset",  .method = HTTP_POST,   .handler = pack_reset_handler },
        { .uri = "/api/sd",          .method = HTTP_GET,    .handler = sd_status_handler },
        { .uri = "/api/sd/file",     .method = HTTP_GET,    .handler = sd_file_get_handler },
        { .uri = "/api/sd/file",     .method = HTTP_POST,   .handler = sd_file_post_handler },
        { .uri = "/api/sd/file",     .method = HTTP_DELETE, .handler = sd_file_del_handler },
        { .uri = "/api/sd/play",     .method = HTTP_POST,   .handler = sd_play_handler },
        { .uri = "/api/sd/load_pack",.method = HTTP_POST,   .handler = sd_load_pack_handler },
        { .uri = "/api/ota",         .method = HTTP_POST,   .handler = ota_upload_handler },
        { .uri = "/ota",             .method = HTTP_POST,   .handler = ota_upload_handler },
        { .uri = "/ws",              .method = HTTP_GET,    .handler = ws_handler, .is_websocket = true, .ws_post_handshake_cb = ws_post_handshake_cb },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_httpd, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register URI %s failed: %s", uris[i].uri, esp_err_to_name(err));
            (void)net_http_stop();
            return err;
        }
    }
    err = net_m23_register_routes(s_httpd);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register M23-M28 routes failed: %s", esp_err_to_name(err));
        (void)net_http_stop();
        return err;
    }
    s_http_ready = true;
    ESP_LOGI(TAG, "HTTP/WebSocket server listening on :%d (%u base + M23-M28 routes, max_sockets=%u, async_queue=%u)",
             NET_HTTP_PORT, (unsigned)(sizeof(uris) / sizeof(uris[0])),
             (unsigned)cfg.max_open_sockets, (unsigned)HTTP_ASYNC_QUEUE_DEPTH);
    return ESP_OK;
}
