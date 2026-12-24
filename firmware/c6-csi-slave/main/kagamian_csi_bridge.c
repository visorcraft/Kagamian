/*
 * SPDX-FileCopyrightText: 2025-2026 Kagamian
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "kagamian_csi_bridge.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_types.h"
#include "slave_control.h"

#define KAG_CSI_RING_SLOTS      4u
#define KAG_CSI_CTRL_QUEUE_LEN  4u
#define KAG_CSI_TX_TASK_STACK   4096u
#define KAG_CSI_TX_TASK_PRIO    5

_Static_assert((KAG_CSI_RING_SLOTS & (KAG_CSI_RING_SLOTS - 1u)) == 0u,
               "KAG_CSI_RING_SLOTS must be a power of 2");

typedef struct {
    uint16_t len;
    uint8_t buf[KAG_CSI_MAX_FRAME_LEN];
} kag_csi_slot_t;

static const char *TAG = "kag_csi_bridge";

/* SPSC lock-free ring buffer: producer = kag_wifi_csi_cb, consumer = kag_csi_tx_task */
static kag_csi_slot_t s_ring[KAG_CSI_RING_SLOTS];
static _Atomic uint32_t s_ring_head = 0;
static _Atomic uint32_t s_ring_tail = 0;

/* Scratch buffer owned exclusively by kag_csi_tx_task to save stack space */
static uint8_t s_tx_scratch[KAG_CSI_MAX_FRAME_LEN];

/* Bridge runtime state */
static _Atomic bool s_enabled = false;
static _Atomic uint8_t s_hz = KAG_CSI_HZ_DEFAULT;
static _Atomic bool s_promisc_cfg = false;
static _Atomic int64_t s_last_cb_us = 0;
static _Atomic uint32_t s_seq = 0;
static _Atomic uint32_t s_frames_tx = 0;
static _Atomic uint32_t s_drops = 0;
static _Atomic int8_t s_last_rssi = 0;
static _Atomic uint8_t s_last_bb_fmt = 0;
static _Atomic uint16_t s_last_est_len = 0;
static _Atomic uint32_t s_he_valid = 0;
static _Atomic uint32_t s_he_invalid = 0;
static _Atomic uint32_t s_bssid_filtered = 0;
static uint8_t s_ap_bssid[6] = { 0 };
static _Atomic bool s_has_ap_bssid = false;

/* Promiscuous state tracked on task side so we only disable if we enabled it */
static bool s_promisc_active = false;
static bool s_initialized = false;

/* Control command queue from ESP-Hosted RPC callback to kag_csi_tx_task */
static QueueHandle_t s_ctrl_queue = NULL;
static TaskHandle_t s_tx_task = NULL;

static inline uint32_t kag_channel_to_mhz(uint8_t channel)
{
    if (channel >= 1u && channel <= 13u) {
        return 2407u + (uint32_t)channel * 5u;
    }
    if (channel == 14u) {
        return 2484u;
    }
    return 2437u;
}

static inline uint8_t kag_clamp_hz(uint8_t hz)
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

/*
 * Wi-Fi CSI callback.
 * NEVER calls esp_hosted_send_custom_data(), NEVER logs, NEVER takes a mutex.
 * Only rate-gates, sanitizes first_word_invalid, serializes ADR-018 into the
 * 4-slot SPSC ring buffer, and wakes kag_csi_tx_task.
 */
static void kag_wifi_csi_cb(void *ctx, wifi_csi_info_t *info)
{
    (void)ctx;

    if (!atomic_load_explicit(&s_enabled, memory_order_acquire)) {
        return;
    }
    if (info == NULL || info->buf == NULL || info->len == 0u) {
        return;
    }

    const uint8_t hz = atomic_load_explicit(&s_hz, memory_order_relaxed);
    const int64_t min_interval_us = 1000000LL / (int64_t)(hz > 0u ? hz : KAG_CSI_HZ_DEFAULT);

    /* Filter to connected AP BSSID when not in promiscuous mode so neighboring
     * stations on the same channel do not scramble C6-ONBOARD baselines. */
    if (!atomic_load_explicit(&s_promisc_cfg, memory_order_relaxed) &&
        atomic_load_explicit(&s_has_ap_bssid, memory_order_acquire)) {
        if (memcmp(info->mac, s_ap_bssid, 6) != 0) {
            atomic_fetch_add_explicit(&s_bssid_filtered, 1u, memory_order_relaxed);
            return;
        }
    }

    uint8_t ppdu_type = 0u;
    uint8_t bb_fmt = 0u;
    size_t iq_len = (size_t)info->len;
#if CONFIG_SOC_WIFI_HE_SUPPORT
    {
        unsigned bb = info->rx_ctrl.cur_bb_format;
        bool est_vld = (info->rx_ctrl.rx_channel_estimate_info_vld != 0);
        bb_fmt = (uint8_t)bb;
        /* ADR-423 D1: Drop unstable HE frames (vld=0) BEFORE rate gate so
         * valid estimates claim the slot. Safety valve prevents starvation if
         * an AP never emits vld=1. */
        if (bb >= 4u) {
            if (est_vld) {
                atomic_fetch_add_explicit(&s_he_valid, 1u, memory_order_relaxed);
            } else {
                uint32_t inv = atomic_fetch_add_explicit(&s_he_invalid, 1u, memory_order_relaxed) + 1u;
                if (!(atomic_load_explicit(&s_he_valid, memory_order_relaxed) == 0u &&
                      atomic_load_explicit(&s_frames_tx, memory_order_relaxed) == 0u &&
                      inv >= 60u)) {
                    return;
                }
            }
        } else if (atomic_load_explicit(&s_he_valid, memory_order_relaxed) > 0u) {
            /* Single-geometry lock: once valid HE-SU (256-bin) frames are
             * present on this AP, drop legacy 64-bin 11g/HT20 frames so they
             * never interleave and spike/reset the DSP baseline. */
            return;
        }
        unsigned est_len = info->rx_ctrl.rx_channel_estimate_len;
        if (est_len > 0u && (size_t)est_len < iq_len) {
            iq_len = (size_t)est_len;
        }
        switch (bb) {
            case 0: case 1: case 2: case 3: ppdu_type = 0u; break;
            case 4: case 6: ppdu_type = 1u; break;
            case 5: ppdu_type = 2u; break;
            case 7: ppdu_type = 3u; break;
            default: ppdu_type = 0xFFu; break;
        }
    }
#endif

    const int64_t now_us = esp_timer_get_time();
    const int64_t prev_us = atomic_load_explicit(&s_last_cb_us, memory_order_relaxed);
    if (prev_us > 0 && (now_us - prev_us) < min_interval_us) {
        return;
    }

    const uint32_t head = atomic_load_explicit(&s_ring_head, memory_order_relaxed);
    const uint32_t tail = atomic_load_explicit(&s_ring_tail, memory_order_acquire);
    if ((uint32_t)(head - tail) >= KAG_CSI_RING_SLOTS) {
        atomic_fetch_add_explicit(&s_drops, 1u, memory_order_relaxed);
        return;
    }
    atomic_store_explicit(&s_last_cb_us, now_us, memory_order_relaxed);

    if (iq_len > KAG_CSI_MAX_IQ_LEN) {
        iq_len = KAG_CSI_MAX_IQ_LEN;
    }
    iq_len &= ~(size_t)1u; /* Keep even I/Q pair count */
    if (iq_len == 0u) {
        return;
    }

    const uint32_t slot_idx = head & (KAG_CSI_RING_SLOTS - 1u);
    kag_csi_slot_t *slot = &s_ring[slot_idx];

    uint8_t *iq_dst = slot->buf + KAG_CSI_HDR_LEN;
    memcpy(iq_dst, info->buf, iq_len);

    uint8_t flags = 0u;
    if (info->first_word_invalid) {
        flags |= KAG_ADR018_FLAG_FIRST_WORD_INVALID;
        const size_t zero_len = (iq_len < 4u) ? iq_len : 4u;
        memset(iq_dst, 0, zero_len);
    }

    const uint32_t seq = atomic_fetch_add_explicit(&s_seq, 1u, memory_order_relaxed);
    const int8_t rssi = (int8_t)info->rx_ctrl.rssi;
    const int8_t noise_floor = (int8_t)info->rx_ctrl.noise_floor;
    const uint8_t ch = (uint8_t)info->rx_ctrl.channel;

#if CONFIG_SOC_WIFI_HE_SUPPORT
    if (info->rx_ctrl.second != 0) flags |= KAG_ADR018_FLAG_BW40;
#endif
    atomic_store_explicit(&s_last_bb_fmt, bb_fmt, memory_order_relaxed);
    atomic_store_explicit(&s_last_est_len, (uint16_t)iq_len, memory_order_relaxed);

    kag_adr018_hdr_t hdr = {
        .magic = KAG_ADR018_MAGIC,
        .node_id = 0u,
        .n_antennas = 1u,
        .n_subcarriers = (uint16_t)(iq_len / 2u),
        .freq_mhz = kag_channel_to_mhz(ch),
        .seq = seq,
        .rssi = rssi,
        .noise_floor = noise_floor,
        .ppdu_type = ppdu_type,
        .flags = flags,
    };
    memcpy(slot->buf, &hdr, KAG_CSI_HDR_LEN);

    slot->len = (uint16_t)(KAG_CSI_HDR_LEN + iq_len);
    atomic_store_explicit(&s_last_rssi, rssi, memory_order_relaxed);

    /* Publish slot after all writes are complete */
    atomic_store_explicit(&s_ring_head, head + 1u, memory_order_release);

    TaskHandle_t task = s_tx_task;
    if (task != NULL) {
        if (xPortInIsrContext()) {
            BaseType_t hp_woken = pdFALSE;
            vTaskNotifyGiveFromISR(task, &hp_woken);
            portYIELD_FROM_ISR(hp_woken);
        } else {
            xTaskNotifyGive(task);
        }
    }
}

static void kag_csi_stop_hw(void)
{
    atomic_store_explicit(&s_enabled, false, memory_order_release);

    esp_err_t ret = esp_wifi_set_csi(false);
    if (ret != ESP_OK && ret != ESP_ERR_WIFI_NOT_INIT && ret != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(TAG, "esp_wifi_set_csi(false) failed: %s", esp_err_to_name(ret));
    }

    (void)esp_wifi_set_csi_rx_cb(NULL, NULL);

    if (s_promisc_active) {
        ret = esp_wifi_set_promiscuous(false);
        if (ret != ESP_OK && ret != ESP_ERR_WIFI_NOT_INIT && ret != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_LOGW(TAG, "esp_wifi_set_promiscuous(false) failed: %s", esp_err_to_name(ret));
        }
        s_promisc_active = false;
    }
    atomic_store_explicit(&s_promisc_cfg, false, memory_order_release);
}

static void kag_csi_start_hw(uint8_t req_hz, uint8_t req_promisc)
{
    kag_csi_stop_hw();

    const uint8_t hz = kag_clamp_hz(req_hz);
    atomic_store_explicit(&s_hz, hz, memory_order_release);
    atomic_store_explicit(&s_he_valid, 0u, memory_order_relaxed);
    atomic_store_explicit(&s_he_invalid, 0u, memory_order_relaxed);
    atomic_store_explicit(&s_bssid_filtered, 0u, memory_order_relaxed);
    atomic_store_explicit(&s_last_bb_fmt, 0u, memory_order_relaxed);
    atomic_store_explicit(&s_last_est_len, 0u, memory_order_relaxed);

    wifi_ap_record_t ap = { 0 };
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        memcpy(s_ap_bssid, ap.bssid, 6);
        atomic_store_explicit(&s_has_ap_bssid, true, memory_order_release);
    } else {
        atomic_store_explicit(&s_has_ap_bssid, false, memory_order_release);
    }

    wifi_csi_config_t csi_cfg = {
        .enable = 1,
        .acquire_csi_legacy = 1,
        .acquire_csi_ht20 = 1,
        .acquire_csi_ht40 = 0,
        .acquire_csi_su = 1,
        .acquire_csi_mu = 0,
        .acquire_csi_dcm = 0,
        .acquire_csi_beamformed = 0,
        .acquire_csi_he_stbc = 0,
#if CONFIG_IDF_TARGET_ESP32C5 || CONFIG_IDF_TARGET_ESP32C61
        .acquire_csi_he_stbc_mode = 0,
#endif
        .val_scale_cfg = 0,
        .dump_ack_en = 0,
    };

    esp_err_t ret = esp_wifi_set_csi_config(&csi_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_csi_config failed: %s", esp_err_to_name(ret));
        atomic_store_explicit(&s_enabled, false, memory_order_release);
        return;
    }

    ret = esp_wifi_set_csi_rx_cb(kag_wifi_csi_cb, NULL);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_csi_rx_cb failed: %s", esp_err_to_name(ret));
        atomic_store_explicit(&s_enabled, false, memory_order_release);
        return;
    }

    ret = esp_wifi_set_csi(true);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_csi(true) failed: %s", esp_err_to_name(ret));
        (void)esp_wifi_set_csi_rx_cb(NULL, NULL);
        atomic_store_explicit(&s_enabled, false, memory_order_release);
        return;
    }

    /* Do not enable promiscuous mode unless explicitly requested */
    if (req_promisc != 0u) {
        if (!s_promisc_active) {
            ret = esp_wifi_set_promiscuous(true);
            if (ret == ESP_OK) {
                s_promisc_active = true;
            } else {
                ESP_LOGW(TAG, "esp_wifi_set_promiscuous(true) failed: %s", esp_err_to_name(ret));
            }
        }
    } else if (s_promisc_active) {
        (void)esp_wifi_set_promiscuous(false);
        s_promisc_active = false;
    }

    atomic_store_explicit(&s_promisc_cfg, s_promisc_active, memory_order_release);
    atomic_store_explicit(&s_last_cb_us, 0, memory_order_relaxed);
    atomic_store_explicit(&s_enabled, true, memory_order_release);

    ESP_LOGI(TAG, "CSI started (hz=%u, promisc=%u)",
             (unsigned)hz, (unsigned)(s_promisc_active ? 1u : 0u));
}

static void kag_csi_send_status(void)
{
    kag_csi_status_t st = {
        .version = KAG_CSI_PROTO_VERSION,
        .enabled = atomic_load_explicit(&s_enabled, memory_order_acquire) ? 1u : 0u,
        .hz = atomic_load_explicit(&s_hz, memory_order_acquire),
        .promisc = atomic_load_explicit(&s_promisc_cfg, memory_order_acquire) ? 1u : 0u,
        .frames_tx = atomic_load_explicit(&s_frames_tx, memory_order_relaxed),
        .drops = atomic_load_explicit(&s_drops, memory_order_relaxed),
        .last_rssi = atomic_load_explicit(&s_last_rssi, memory_order_relaxed),
        .last_bb_fmt = atomic_load_explicit(&s_last_bb_fmt, memory_order_relaxed),
        .last_est_len = atomic_load_explicit(&s_last_est_len, memory_order_relaxed),
        .he_valid = atomic_load_explicit(&s_he_valid, memory_order_relaxed),
        .he_invalid = atomic_load_explicit(&s_he_invalid, memory_order_relaxed),
        .bssid_filtered = atomic_load_explicit(&s_bssid_filtered, memory_order_relaxed),
    };

    esp_err_t ret = esp_hosted_send_custom_data(KAG_CSI_MSG_STATUS,
                                                (const uint8_t *)&st,
                                                sizeof(st));
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to send status: %s", esp_err_to_name(ret));
    }
}

static void kag_csi_handle_ctrl(const kag_csi_ctrl_t *ctrl)
{
    if (ctrl == NULL) {
        return;
    }

    switch (ctrl->op) {
    case KAG_CSI_OP_STOP:
        kag_csi_stop_hw();
        ESP_LOGI(TAG, "CSI stopped");
        break;
    case KAG_CSI_OP_START:
        kag_csi_start_hw(ctrl->hz, ctrl->promisc);
        break;
    case KAG_CSI_OP_PING_STATUS:
        break;
    default:
        ESP_LOGW(TAG, "Unknown ctrl op=%u", (unsigned)ctrl->op);
        break;
    }
}

static void kag_csi_tx_task(void *arg)
{
    (void)arg;
    int64_t last_status_us = 0;

    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));

        if (s_ctrl_queue != NULL) {
            kag_csi_ctrl_t ctrl = { 0 };
            while (xQueueReceive(s_ctrl_queue, &ctrl, 0) == pdTRUE) {
                kag_csi_handle_ctrl(&ctrl);
                kag_csi_send_status();
                last_status_us = esp_timer_get_time();
            }
        }

        if (atomic_load_explicit(&s_enabled, memory_order_acquire)) {
            const int64_t now_us = esp_timer_get_time();
            if ((now_us - last_status_us) >= 2000000LL) {
                kag_csi_send_status();
                last_status_us = now_us;
            }
        }

        uint32_t tail = atomic_load_explicit(&s_ring_tail, memory_order_relaxed);
        uint32_t head = atomic_load_explicit(&s_ring_head, memory_order_acquire);

        while (tail != head) {
            const uint32_t slot_idx = tail & (KAG_CSI_RING_SLOTS - 1u);
            uint16_t frame_len = s_ring[slot_idx].len;

            if (frame_len > 0u && frame_len <= KAG_CSI_MAX_FRAME_LEN) {
                memcpy(s_tx_scratch, s_ring[slot_idx].buf, frame_len);
            } else {
                frame_len = 0u;
            }

            atomic_store_explicit(&s_ring_tail, tail + 1u, memory_order_release);
            tail++;

            if (frame_len > 0u && atomic_load_explicit(&s_enabled, memory_order_acquire)) {
                esp_err_t ret = esp_hosted_send_custom_data(KAG_CSI_MSG_FRAME,
                                                            s_tx_scratch,
                                                            frame_len);
                if (ret == ESP_OK) {
                    atomic_fetch_add_explicit(&s_frames_tx, 1u, memory_order_relaxed);
                } else {
                    atomic_fetch_add_explicit(&s_drops, 1u, memory_order_relaxed);
                }
            }

            head = atomic_load_explicit(&s_ring_head, memory_order_acquire);
        }
    }
}

static void kag_csi_ctrl_cb(uint32_t msg_id, const uint8_t *data, size_t data_len)
{
    (void)msg_id;

    if (data == NULL || data_len < sizeof(kag_csi_ctrl_t) || s_ctrl_queue == NULL) {
        return;
    }

    kag_csi_ctrl_t ctrl;
    memcpy(&ctrl, data, sizeof(ctrl));

    if (xQueueSend(s_ctrl_queue, &ctrl, 0) != pdTRUE) {
        atomic_fetch_add_explicit(&s_drops, 1u, memory_order_relaxed);
        return;
    }
    if (s_tx_task != NULL) {
        xTaskNotifyGive(s_tx_task);
    }
}

esp_err_t kagamian_csi_bridge_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    /* Boot with CSI strictly disabled */
    atomic_store_explicit(&s_enabled, false, memory_order_release);
    atomic_store_explicit(&s_hz, KAG_CSI_HZ_DEFAULT, memory_order_release);
    atomic_store_explicit(&s_promisc_cfg, false, memory_order_release);
    atomic_store_explicit(&s_ring_head, 0u, memory_order_release);
    atomic_store_explicit(&s_ring_tail, 0u, memory_order_release);

    s_ctrl_queue = xQueueCreate(KAG_CSI_CTRL_QUEUE_LEN, sizeof(kag_csi_ctrl_t));
    if (s_ctrl_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create ctrl queue");
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreate(kag_csi_tx_task,
                                "kag_csi_tx",
                                KAG_CSI_TX_TASK_STACK,
                                NULL,
                                KAG_CSI_TX_TASK_PRIO,
                                &s_tx_task);
    if (ok != pdPASS || s_tx_task == NULL) {
        ESP_LOGE(TAG, "Failed to create kag_csi_tx task");
        vQueueDelete(s_ctrl_queue);
        s_ctrl_queue = NULL;
        s_tx_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = esp_hosted_register_custom_callback(KAG_CSI_MSG_CTRL, kag_csi_ctrl_cb);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register KAG_CSI_MSG_CTRL callback: %s", esp_err_to_name(ret));
        vTaskDelete(s_tx_task);
        s_tx_task = NULL;
        vQueueDelete(s_ctrl_queue);
        s_ctrl_queue = NULL;
        return ret;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Kagamian C6 CSI bridge initialized (CSI disabled at boot)");
    return ESP_OK;
}
