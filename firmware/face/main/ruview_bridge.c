/*
 * SPDX-FileCopyrightText: 2025-2026 Kagamian
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ruview_bridge.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_hosted.h"
#include "esp_hosted_misc.h"
#include "esp_hosted_ota.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "face_app.h"
#include "net_internal.h"

#define KAG_OTA_MIN_SIZE            65536u
#define KAG_OTA_MAX_SIZE            1966080u
#define KAG_OTA_CHUNK_SIZE          1400u
#define KAG_OTA_IMAGE_MAGIC         0xE9u

#define KAG_UDP_RX_STACK_BYTES      4096u
#define KAG_UDP_POKE_STACK_BYTES    3072u
#define KAG_UDP_TASK_PRIO           4
#define KAG_UDP_POKE_PORT           33333u
#define KAG_UDP_POKE_PERIOD_MS      15u
#define KAG_UDP_RX_BUF_CAP          1536u

typedef struct {
    TaskHandle_t handle;
    StaticTask_t *tcb;
    StackType_t *stack;
    SemaphoreHandle_t done_sem;
    bool active;
    _Atomic bool running;
} kag_psram_task_t;

static const char *TAG = "ruview_bridge";

static _Atomic uintptr_t s_mutex_ptr = 0;
static _Atomic uintptr_t s_lifecycle_mtx_ptr = 0;
static _Atomic bool s_callbacks_registered = false;
static _Atomic bool s_ota_in_progress = false;
static _Atomic bool s_udp_stop_req = false;

static kag_psram_task_t s_udp_rx_task = { 0 };
static kag_psram_task_t s_udp_poke_task = { 0 };

static SemaphoreHandle_t get_lifecycle_mutex(void)
{
    uintptr_t cur = atomic_load_explicit(&s_lifecycle_mtx_ptr, memory_order_acquire);
    if (cur != 0u) return (SemaphoreHandle_t)cur;
    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (created == NULL) return NULL;
    uintptr_t expected = 0u;
    if (atomic_compare_exchange_strong_explicit(&s_lifecycle_mtx_ptr, &expected, (uintptr_t)created,
                                                memory_order_acq_rel, memory_order_acquire)) {
        return created;
    }
    vSemaphoreDelete(created);
    return (SemaphoreHandle_t)expected;
}

/* Protected by bridge mutex */
static char s_c6_fw_version[32] = "unknown";
static uint32_t s_c6_fw_major = 0u;
static uint32_t s_c6_fw_minor = 0u;
static uint32_t s_c6_fw_patch = 0u;
static bool s_c6_csi_ready = false;
static bool s_c6_enabled = false;
static uint8_t s_c6_hz = KAG_CSI_HZ_DEFAULT;
static bool s_c6_promisc = false;
static uint32_t s_c6_frames_tx = 0u;
static uint32_t s_c6_drops = 0u;
static int8_t s_c6_last_rssi = 0;
static uint8_t s_c6_last_bb_fmt = 0u;
static uint16_t s_c6_last_est_len = 0u;
static uint32_t s_c6_he_valid = 0u;
static uint32_t s_c6_he_invalid = 0u;
static uint32_t s_c6_bssid_filtered = 0u;
static bool s_sensing_requested = false;

static void set_err_msg(char *err, size_t err_cap, const char *fmt, ...)
{
    if (err == NULL || err_cap == 0u) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
    err[err_cap - 1u] = '\0';
}

static SemaphoreHandle_t get_bridge_mutex(void)
{
    uintptr_t cur = atomic_load_explicit(&s_mutex_ptr, memory_order_acquire);
    if (cur != 0u) {
        return (SemaphoreHandle_t)cur;
    }

    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (created == NULL) {
        return NULL;
    }

    uintptr_t expected = 0u;
    if (atomic_compare_exchange_strong_explicit(&s_mutex_ptr, &expected, (uintptr_t)created,
                                                memory_order_acq_rel, memory_order_acquire)) {
        return created;
    }

    vSemaphoreDelete(created);
    return (SemaphoreHandle_t)expected;
}

static inline uint8_t clamp_hz(uint8_t hz)
{
    if (hz == 0u) {
        return KAG_CSI_HZ_DEFAULT;
    }
    if (hz < KAG_CSI_HZ_MIN) {
        return KAG_CSI_HZ_MIN;
    }
    if (hz > KAG_CSI_HZ_MAX) {
        return KAG_CSI_HZ_MAX;
    }
    return hz;
}

static esp_err_t send_c6_ctrl(uint8_t op, uint8_t hz, bool promisc)
{
    kag_csi_ctrl_t ctrl = {
        .op = op,
        .hz = (op == KAG_CSI_OP_START) ? clamp_hz(hz) : 0u,
        .promisc = promisc ? 1u : 0u,
        .reserved = 0u,
    };
    return esp_hosted_send_custom_data(KAG_CSI_MSG_CTRL,
                                       (const uint8_t *)&ctrl,
                                       sizeof(ctrl));
}

static void p4_csi_frame_cb(uint32_t msg_id, const uint8_t *data, size_t data_len)
{
    (void)msg_id;

    if (data == NULL || data_len < KAG_CSI_HDR_LEN || data_len > KAG_CSI_MAX_FRAME_LEN) {
        return;
    }

    kag_adr018_hdr_t hdr;
    memcpy(&hdr, data, sizeof(hdr));

    int8_t fallback_rssi = hdr.rssi;
    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (mtx != NULL && xSemaphoreTake(mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (fallback_rssi == 0) {
            fallback_rssi = s_c6_last_rssi;
        } else {
            s_c6_last_rssi = fallback_rssi;
        }
        xSemaphoreGive(mtx);
    }

    face_app_ruview_ingest_packet(data, data_len, true, fallback_rssi);
}

static void p4_csi_status_cb(uint32_t msg_id, const uint8_t *data, size_t data_len)
{
    (void)msg_id;

    if (data == NULL || data_len < 16u) {
        return;
    }

    kag_csi_status_t st = { 0 };
    const size_t copy_len = (data_len < sizeof(st)) ? data_len : sizeof(st);
    memcpy(&st, data, copy_len);

    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (mtx != NULL && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_c6_csi_ready = true;
        s_c6_enabled = (st.enabled != 0u);
        if (st.hz >= KAG_CSI_HZ_MIN && st.hz <= KAG_CSI_HZ_MAX) {
            s_c6_hz = st.hz;
        }
        s_c6_promisc = (st.promisc != 0u);
        s_c6_frames_tx = st.frames_tx;
        s_c6_drops = st.drops;
        s_c6_last_rssi = st.last_rssi;
        if (data_len >= sizeof(st)) {
            s_c6_last_bb_fmt = st.last_bb_fmt;
            s_c6_last_est_len = st.last_est_len;
            s_c6_he_valid = st.he_valid;
            s_c6_he_invalid = st.he_invalid;
            s_c6_bssid_filtered = st.bssid_filtered;
        }
        xSemaphoreGive(mtx);
    }
}

static void udp_rx_task_fn(void *arg)
{
    kag_psram_task_t *self = (kag_psram_task_t *)arg;
    int sock = -1;
    uint8_t *rx_buf = NULL;

    rx_buf = (uint8_t *)heap_caps_malloc(KAG_UDP_RX_BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rx_buf == NULL) {
        rx_buf = (uint8_t *)malloc(KAG_UDP_RX_BUF_CAP);
    }
    if (rx_buf == NULL) {
        ESP_LOGE(TAG, "UDP RX buffer allocation failed");
        goto cleanup;
    }

    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "UDP :%d socket failed: errno=%d", KAG_RUVIEW_UDP_PORT, errno);
        goto cleanup;
    }

    int reuse = 1;
    (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct timeval tv = {
        .tv_sec = 0,
        .tv_usec = 100000, /* 100 ms poll timeout for clean, LwIP-safe shutdown */
    };
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(KAG_RUVIEW_UDP_PORT),
        .sin_addr = { .s_addr = htonl(INADDR_ANY) },
    };

    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGW(TAG, "UDP :%d bind failed: errno=%d", KAG_RUVIEW_UDP_PORT, errno);
        goto cleanup;
    }

    ESP_LOGI(TAG, "UDP :%d receiver started", KAG_RUVIEW_UDP_PORT);

    while (!atomic_load_explicit(&s_udp_stop_req, memory_order_acquire)) {
        struct sockaddr_in src_addr;
        socklen_t addr_len = sizeof(src_addr);
        ssize_t n = recvfrom(sock, rx_buf, KAG_UDP_RX_BUF_CAP, 0,
                             (struct sockaddr *)&src_addr, &addr_len);
        if (n > 0) {
            face_app_ruview_ingest_packet(rx_buf, (size_t)n, false, 0);
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

cleanup:
    if (sock >= 0) {
        (void)close(sock);
        sock = -1;
    }
    if (rx_buf != NULL) {
        free(rx_buf);
    }
    ESP_LOGI(TAG, "UDP :%d receiver stopped", KAG_RUVIEW_UDP_PORT);
    if (self != NULL) {
        atomic_store_explicit(&self->running, false, memory_order_release);
        if (self->done_sem != NULL) xSemaphoreGive(self->done_sem);
    }
    vTaskSuspend(NULL);
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

static void udp_poke_task_fn(void *arg)
{
    kag_psram_task_t *self = (kag_psram_task_t *)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "UDP poke socket failed: errno=%d", errno);
        goto cleanup;
    }

    uint32_t seq = 0u;
    ESP_LOGI(TAG, "Gateway 20 Hz UDP poke started");

    while (!atomic_load_explicit(&s_udp_stop_req, memory_order_acquire)) {
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta != NULL) {
            esp_netif_ip_info_t ip_info = { 0 };
            if (esp_netif_get_ip_info(sta, &ip_info) == ESP_OK && ip_info.gw.addr != 0u) {
                struct sockaddr_in gw_addr = {
                    .sin_family = AF_INET,
                    .sin_port = htons(KAG_UDP_POKE_PORT),
                    .sin_addr = { .s_addr = ip_info.gw.addr },
                };
                uint32_t payload = seq++;
                (void)sendto(sock, &payload, sizeof(payload), 0,
                             (struct sockaddr *)&gw_addr, sizeof(gw_addr));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(KAG_UDP_POKE_PERIOD_MS));
    }

cleanup:
    if (sock >= 0) {
        (void)close(sock);
        sock = -1;
    }
    ESP_LOGI(TAG, "Gateway UDP poke stopped");
    if (self != NULL) {
        atomic_store_explicit(&self->running, false, memory_order_release);
        if (self->done_sem != NULL) xSemaphoreGive(self->done_sem);
    }
    vTaskSuspend(NULL);
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

static esp_err_t spawn_psram_task(kag_psram_task_t *t, const char *name,
                                  uint32_t stack_bytes, TaskFunction_t fn)
{
    if (t == NULL || name == NULL || fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (t->active) {
        return ESP_OK;
    }

    memset(t, 0, sizeof(*t));

    /* TCB must reside in internal DRAM; stack is placed in PSRAM */
    t->tcb = (StaticTask_t *)heap_caps_calloc(1u, sizeof(StaticTask_t),
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    t->stack = (StackType_t *)heap_caps_malloc(stack_bytes,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (t->stack == NULL) {
        t->stack = (StackType_t *)heap_caps_malloc(stack_bytes,
                                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    t->done_sem = xSemaphoreCreateBinary();

    if (t->tcb == NULL || t->stack == NULL || t->done_sem == NULL) {
        if (t->done_sem != NULL) {
            vSemaphoreDelete(t->done_sem);
        }
        if (t->stack != NULL) {
            heap_caps_free(t->stack);
        }
        if (t->tcb != NULL) {
            heap_caps_free(t->tcb);
        }
        memset(t, 0, sizeof(*t));
        return ESP_ERR_NO_MEM;
    }

    t->handle = xTaskCreateStatic(fn,
                                  name,
                                  stack_bytes,
                                  t,
                                  KAG_UDP_TASK_PRIO,
                                  t->stack,
                                  t->tcb);
    if (t->handle == NULL) {
        vSemaphoreDelete(t->done_sem);
        heap_caps_free(t->stack);
        heap_caps_free(t->tcb);
        memset(t, 0, sizeof(*t));
        return ESP_ERR_NO_MEM;
    }

    t->active = true;
    atomic_store_explicit(&t->running, true, memory_order_release);
    return ESP_OK;
}

static void stop_psram_task(kag_psram_task_t *t)
{
    if (t == NULL || !t->active) {
        return;
    }

    bool exited = false;
    if (t->done_sem != NULL) {
        exited = (xSemaphoreTake(t->done_sem, pdMS_TO_TICKS(1500)) == pdTRUE);
    }
    if (!exited) {
        /* Refuse to UAF a live worker's stack/TCB on timeout. */
        ESP_LOGE(TAG, "PSRAM task did not exit within 1500 ms; skipping delete/free to avoid UAF");
        return;
    }
    /* Allow worker on SMP core to finish entering vTaskSuspend(NULL) */
    vTaskDelay(pdMS_TO_TICKS(10));

    if (t->handle != NULL) {
        vTaskDelete(t->handle);
    }
    if (t->done_sem != NULL) {
        vSemaphoreDelete(t->done_sem);
    }
    if (t->stack != NULL) {
        heap_caps_free(t->stack);
    }
    if (t->tcb != NULL) {
        heap_caps_free(t->tcb);
    }
    memset(t, 0, sizeof(*t));
}

esp_err_t ruview_bridge_init(void)
{
    return (get_bridge_mutex() != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
}

static _Atomic bool s_probe_started = false;

static void ruview_probe_task_fn(void *arg)
{
    (void)arg;
    /* Let sys_evt return and servers finish starting before querying ESP-Hosted. */
    vTaskDelay(pdMS_TO_TICKS(400));

    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (mtx == NULL) {
        atomic_store_explicit(&s_probe_started, false, memory_order_release);
        vTaskDelete(NULL);
        return;
    }

    uint32_t maj = 0u, min = 0u;
    esp_hosted_coprocessor_fwver_t ver = { 0 };
    esp_err_t ver_ret = esp_hosted_get_coprocessor_fwversion(&ver);
    if (ver_ret == ESP_OK) {
        maj = ver.major1;
        min = ver.minor1;
        if (xSemaphoreTake(mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
            s_c6_fw_major = ver.major1;
            s_c6_fw_minor = ver.minor1;
            s_c6_fw_patch = ver.patch1;
            (void)snprintf(s_c6_fw_version, sizeof(s_c6_fw_version),
                           "%" PRIu32 ".%" PRIu32 ".%" PRIu32,
                           ver.major1, ver.minor1, ver.patch1);
            xSemaphoreGive(mtx);
        }
        ESP_LOGI(TAG, "C6 coprocessor FW version: %" PRIu32 ".%" PRIu32 ".%" PRIu32,
                 ver.major1, ver.minor1, ver.patch1);
    } else {
        ESP_LOGW(TAG, "esp_hosted_get_coprocessor_fwversion failed: %s",
                 esp_err_to_name(ver_ret));
    }

    const bool supports_custom_rpc = (maj > 2u) || (maj == 2u && min >= 6u);
    if (supports_custom_rpc) {
        if (!atomic_load_explicit(&s_callbacks_registered, memory_order_acquire)) {
            esp_err_t r1 = esp_hosted_register_custom_callback(KAG_CSI_MSG_FRAME, p4_csi_frame_cb);
            esp_err_t r2 = esp_hosted_register_custom_callback(KAG_CSI_MSG_STATUS, p4_csi_status_cb);
            if (r1 == ESP_OK && r2 == ESP_OK) {
                atomic_store_explicit(&s_callbacks_registered, true, memory_order_release);
            } else {
                ESP_LOGW(TAG, "Failed to register C6 callbacks (frame=%s, status=%s)",
                         esp_err_to_name(r1), esp_err_to_name(r2));
            }
        }
        esp_err_t ping_ret = send_c6_ctrl(KAG_CSI_OP_PING_STATUS, 0u, false);
        if (ping_ret != ESP_OK) {
            ESP_LOGW(TAG, "C6 CSI ping_status failed: %s", esp_err_to_name(ping_ret));
        }
    } else {
        ESP_LOGI(TAG, "C6 FW %" PRIu32 ".%" PRIu32 ".x lacks custom RPC; skipping CSI probe", maj, min);
    }

    atomic_store_explicit(&s_probe_started, false, memory_order_release);
    vTaskDelete(NULL);
}

void ruview_bridge_on_wifi_up(void)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&s_probe_started, &expected, true,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    if (xTaskCreatePinnedToCore(ruview_probe_task_fn, "ruview_probe", 4096,
                                NULL, 3, NULL, 0) != pdPASS) {
        atomic_store_explicit(&s_probe_started, false, memory_order_release);
        ESP_LOGW(TAG, "Failed to create ruview_probe task");
    }
}

esp_err_t ruview_bridge_ping_c6(void)
{
    return send_c6_ctrl(KAG_CSI_OP_PING_STATUS, 0u, false);
}

esp_err_t ruview_bridge_start_sensing(bool enable_c6, bool enable_udp_rx,
                                      uint8_t hz, bool promisc)
{
    SemaphoreHandle_t lmtx = get_lifecycle_mutex();
    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (lmtx == NULL || mtx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(lmtx, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (atomic_load_explicit(&s_ota_in_progress, memory_order_acquire)) {
        xSemaphoreGive(lmtx);
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t clamped_hz = clamp_hz(hz);
    bool c6_ready = false;
    kag_psram_task_t old_rx = { 0 };
    kag_psram_task_t old_poke = { 0 };
    if (xSemaphoreTake(mtx, portMAX_DELAY) == pdTRUE) {
        c6_ready = s_c6_csi_ready;
        old_rx = s_udp_rx_task;
        old_poke = s_udp_poke_task;
        memset(&s_udp_rx_task, 0, sizeof(s_udp_rx_task));
        memset(&s_udp_poke_task, 0, sizeof(s_udp_poke_task));
        xSemaphoreGive(mtx);
    }

    /* Stop detached UDP tasks OUTSIDE mtx so CSI callbacks never stall. */
    atomic_store_explicit(&s_udp_stop_req, true, memory_order_release);
    stop_psram_task(&old_rx);
    stop_psram_task(&old_poke);

    if (atomic_load_explicit(&s_ota_in_progress, memory_order_acquire)) {
        xSemaphoreGive(lmtx);
        return ESP_ERR_INVALID_STATE;
    }

    /* Never abort UDP :5005 startup if factory C6 v2.3.0 is not c6_csi_ready
     * or rejects KAG_CSI_OP_START. */
    if (enable_c6 && c6_ready) {
        esp_err_t ret = send_c6_ctrl(KAG_CSI_OP_START, clamped_hz, promisc);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to send CSI START to C6: %s", esp_err_to_name(ret));
        }
    } else if (!enable_c6 && c6_ready) {
        (void)send_c6_ctrl(KAG_CSI_OP_STOP, 0u, false);
    }

    esp_err_t poke_ret = ESP_OK;
    esp_err_t rx_ret = ESP_OK;
    if (xSemaphoreTake(mtx, portMAX_DELAY) == pdTRUE) {
        s_sensing_requested = (enable_c6 || enable_udp_rx);
        s_c6_hz = clamped_hz;
        s_c6_promisc = promisc;
        if (!enable_c6 || !c6_ready) {
            s_c6_enabled = false;
        }
        atomic_store_explicit(&s_udp_stop_req, false, memory_order_release);
        if (enable_c6 && c6_ready) {
            poke_ret = spawn_psram_task(&s_udp_poke_task, "kag_udp_poke",
                                        KAG_UDP_POKE_STACK_BYTES, udp_poke_task_fn);
            if (poke_ret != ESP_OK) {
                ESP_LOGW(TAG, "Failed to spawn UDP poke task: %s", esp_err_to_name(poke_ret));
            }
        }
        if (enable_udp_rx) {
            rx_ret = spawn_psram_task(&s_udp_rx_task, "kag_udp_rx",
                                      KAG_UDP_RX_STACK_BYTES, udp_rx_task_fn);
            if (rx_ret != ESP_OK) {
                ESP_LOGW(TAG, "Failed to spawn UDP :%d rx task: %s",
                         KAG_RUVIEW_UDP_PORT, esp_err_to_name(rx_ret));
            }
        }
        xSemaphoreGive(mtx);
    }
    xSemaphoreGive(lmtx);
    return (rx_ret != ESP_OK) ? rx_ret : poke_ret;
}

esp_err_t ruview_bridge_stop_sensing(void)
{
    SemaphoreHandle_t lmtx = get_lifecycle_mutex();
    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (lmtx == NULL || mtx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(lmtx, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ctrl_ret = send_c6_ctrl(KAG_CSI_OP_STOP, 0u, false);
    if (ctrl_ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to send CSI STOP to C6: %s", esp_err_to_name(ctrl_ret));
    }

    kag_psram_task_t old_rx = { 0 };
    kag_psram_task_t old_poke = { 0 };
    if (xSemaphoreTake(mtx, portMAX_DELAY) == pdTRUE) {
        s_sensing_requested = false;
        s_c6_enabled = false;
        old_rx = s_udp_rx_task;
        old_poke = s_udp_poke_task;
        memset(&s_udp_rx_task, 0, sizeof(s_udp_rx_task));
        memset(&s_udp_poke_task, 0, sizeof(s_udp_poke_task));
        xSemaphoreGive(mtx);
    }

    atomic_store_explicit(&s_udp_stop_req, true, memory_order_release);
    stop_psram_task(&old_rx);
    stop_psram_task(&old_poke);

    xSemaphoreGive(lmtx);
    return ctrl_ret;
}

esp_err_t ruview_c6_ota_upload_psram(const uint8_t *buf, size_t len,
                                     char *err, size_t err_cap)
{
    if (err != NULL && err_cap > 0u) {
        err[0] = '\0';
    }

    if (buf == NULL) {
        set_err_msg(err, err_cap, "OTA buffer is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (len < KAG_OTA_MIN_SIZE || len > KAG_OTA_MAX_SIZE) {
        set_err_msg(err, err_cap, "Invalid C6 firmware size (%zu bytes)", len);
        return ESP_ERR_INVALID_SIZE;
    }

    if (buf[0] != KAG_OTA_IMAGE_MAGIC) {
        set_err_msg(err, err_cap, "Invalid ESP image magic (0x%02x != 0xE9)", (unsigned)buf[0]);
        return ESP_ERR_INVALID_ARG;
    }

    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&s_ota_in_progress, &expected, true,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        set_err_msg(err, err_cap, "C6 OTA already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    /* Stop CSI & UDP tasks cleanly so SDIO is idle during firmware streaming */
    (void)ruview_bridge_stop_sensing();

    uint8_t *chunk = (uint8_t *)heap_caps_malloc(KAG_OTA_CHUNK_SIZE,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (chunk == NULL) {
        chunk = (uint8_t *)malloc(KAG_OTA_CHUNK_SIZE);
    }
    if (chunk == NULL) {
        set_err_msg(err, err_cap, "Failed to allocate %u-byte OTA chunk buffer",
                    (unsigned)KAG_OTA_CHUNK_SIZE);
        atomic_store_explicit(&s_ota_in_progress, false, memory_order_release);
        return ESP_ERR_NO_MEM;
    }

    face_app_clear_all_overlays();
    face_app_set_ota_progress(true, 0, "Updating C6 Wi-Fi...");

    esp_err_t ret = esp_hosted_slave_ota_begin();
    if (ret != ESP_OK) {
        set_err_msg(err, err_cap, "esp_hosted_slave_ota_begin failed: %s", esp_err_to_name(ret));
        free(chunk);
        face_app_set_ota_progress(false, 0, NULL);
        face_app_clear_all_overlays();
        atomic_store_explicit(&s_ota_in_progress, false, memory_order_release);
        return ret;
    }

    size_t offset = 0u;
    int last_pct = -1;
    while (offset < len) {
        size_t n = len - offset;
        if (n > KAG_OTA_CHUNK_SIZE) {
            n = KAG_OTA_CHUNK_SIZE;
        }
        memcpy(chunk, buf + offset, n);

        ret = esp_hosted_slave_ota_write(chunk, (uint32_t)n);
        if (ret != ESP_OK) {
            set_err_msg(err, err_cap, "esp_hosted_slave_ota_write failed at %zu/%zu: %s",
                        offset, len, esp_err_to_name(ret));
            (void)esp_hosted_slave_ota_end();
            free(chunk);
            face_app_set_ota_progress(false, 0, NULL);
            face_app_clear_all_overlays();
            atomic_store_explicit(&s_ota_in_progress, false, memory_order_release);
            return ret;
        }

        offset += n;
        int pct = (int)(((uint64_t)offset * 95ULL) / (uint64_t)len);
        if (pct >= last_pct + 5 || offset == len) {
            face_app_set_ota_progress(true, pct, "Updating C6 Wi-Fi...");
            last_pct = pct;
        }
    }

    free(chunk);
    chunk = NULL;

    ret = esp_hosted_slave_ota_end();
    if (ret != ESP_OK) {
        set_err_msg(err, err_cap, "esp_hosted_slave_ota_end failed: %s", esp_err_to_name(ret));
        face_app_set_ota_progress(false, 0, NULL);
        face_app_clear_all_overlays();
        atomic_store_explicit(&s_ota_in_progress, false, memory_order_release);
        return ret;
    }

    /* Activate ONLY when slave version > 2.5.x */
    uint32_t maj = 0u;
    uint32_t min = 0u;
    esp_hosted_coprocessor_fwver_t ver = { 0 };
    if (esp_hosted_get_coprocessor_fwversion(&ver) == ESP_OK) {
        maj = ver.major1;
        min = ver.minor1;
    } else {
        SemaphoreHandle_t mtx = get_bridge_mutex();
        if (mtx != NULL && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            maj = s_c6_fw_major;
            min = s_c6_fw_minor;
            xSemaphoreGive(mtx);
        }
    }

    const bool version_gt_2_5 = (maj > 2u) || (maj == 2u && min > 5u);
    if (version_gt_2_5) {
        face_app_set_ota_progress(true, 98, "Activating C6 firmware...");
        ret = esp_hosted_slave_ota_activate();
        if (ret != ESP_OK) {
            set_err_msg(err, err_cap, "esp_hosted_slave_ota_activate failed: %s",
                        esp_err_to_name(ret));
            face_app_set_ota_progress(false, 0, NULL);
            face_app_clear_all_overlays();
            atomic_store_explicit(&s_ota_in_progress, false, memory_order_release);
            return ret;
        }
    } else {
        ESP_LOGI(TAG, "Slave FW %" PRIu32 ".%" PRIu32 ".x <= 2.5.x; skipping explicit activate",
                 maj, min);
    }

    face_app_set_ota_progress(true, 100, "C6 updated, restarting...");
    ESP_LOGI(TAG, "C6 OTA succeeded (%zu bytes); scheduling P4 restart in 1500 ms", len);
    net_schedule_restart(1500u);
    return ESP_OK;
}

esp_err_t ruview_bridge_c6_status_json(char *out, size_t cap)
{
    if (out == NULL || cap == 0u) {
        return ESP_ERR_INVALID_ARG;
    }

    char fw[32] = "unknown";
    bool csi_ready = false;
    bool c6_enabled = false;
    uint8_t c6_hz = KAG_CSI_HZ_DEFAULT;
    uint32_t frames_tx = 0u;
    uint32_t drops = 0u;
    uint8_t bb_fmt = 0u;
    uint16_t est_len = 0u;
    uint32_t he_valid = 0u;
    uint32_t he_invalid = 0u;
    uint32_t bssid_filtered = 0u;
    bool udp_running = false;
    const bool ota_busy = atomic_load_explicit(&s_ota_in_progress, memory_order_acquire);

    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (mtx != NULL && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        memcpy(fw, s_c6_fw_version, sizeof(fw));
        fw[sizeof(fw) - 1u] = '\0';
        csi_ready = s_c6_csi_ready;
        c6_enabled = s_c6_enabled;
        c6_hz = s_c6_hz;
        frames_tx = s_c6_frames_tx;
        drops = s_c6_drops;
        bb_fmt = s_c6_last_bb_fmt;
        est_len = s_c6_last_est_len;
        he_valid = s_c6_he_valid;
        he_invalid = s_c6_he_invalid;
        bssid_filtered = s_c6_bssid_filtered;
        udp_running = (s_udp_rx_task.active && atomic_load_explicit(&s_udp_rx_task.running, memory_order_acquire)) ||
                      (s_udp_poke_task.active && atomic_load_explicit(&s_udp_poke_task.running, memory_order_acquire));
        xSemaphoreGive(mtx);
    }

    int n = snprintf(out, cap,
                     "{\"c6_fw_version\":\"%s\","
                     "\"c6_csi_ready\":%s,"
                     "\"c6_enabled\":%s,"
                     "\"c6_hz\":%u,"
                     "\"c6_frames_tx\":%" PRIu32 ","
                     "\"c6_drops\":%" PRIu32 ","
                     "\"c6_bb_fmt\":%u,"
                     "\"c6_est_len\":%u,"
                     "\"c6_he_valid\":%" PRIu32 ","
                     "\"c6_he_invalid\":%" PRIu32 ","
                     "\"c6_bssid_filtered\":%" PRIu32 ","
                     "\"udp_running\":%s,"
                     "\"ota_in_progress\":%s}",
                     fw,
                     csi_ready ? "true" : "false",
                     c6_enabled ? "true" : "false",
                     (unsigned)c6_hz,
                     frames_tx,
                     drops,
                     (unsigned)bb_fmt,
                     (unsigned)est_len,
                     he_valid,
                     he_invalid,
                     bssid_filtered,
                     udp_running ? "true" : "false",
                     ota_busy ? "true" : "false");

    if (n < 0 || (size_t)n >= cap) {
        out[cap - 1u] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

bool ruview_bridge_is_c6_ready(void)
{
    bool ready = false;
    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (mtx != NULL && xSemaphoreTake(mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        ready = s_c6_csi_ready;
        xSemaphoreGive(mtx);
    }
    return ready;
}

bool ruview_bridge_is_sensing_active(void)
{
    bool active = false;
    SemaphoreHandle_t mtx = get_bridge_mutex();
    if (mtx != NULL && xSemaphoreTake(mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        active = s_sensing_requested || s_c6_enabled;
        xSemaphoreGive(mtx);
    }
    return active;
}

bool ruview_bridge_is_ota_in_progress(void)
{
    return atomic_load_explicit(&s_ota_in_progress, memory_order_acquire);
}
