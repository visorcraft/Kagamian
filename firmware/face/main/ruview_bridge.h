/*
 * SPDX-FileCopyrightText: 2025-2026 Kagamian
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Shared ESP-Hosted custom RPC message IDs (P4 host <-> C6 coprocessor) */
#define KAG_CSI_MSG_CTRL                    0x52560001u
#define KAG_CSI_MSG_FRAME                   0x52560002u
#define KAG_CSI_MSG_STATUS                  0x52560003u

#define KAG_CSI_PROTO_VERSION               1u

/* Control operations (kag_csi_ctrl_t.op) */
#define KAG_CSI_OP_STOP                     0u
#define KAG_CSI_OP_START                    1u
#define KAG_CSI_OP_PING_STATUS              2u

/* Rate-gating bounds */
#define KAG_CSI_HZ_MIN                      5u
#define KAG_CSI_HZ_MAX                      25u
#define KAG_CSI_HZ_DEFAULT                  20u

/* ADR-018 frame sizing */
#define KAG_ADR018_MAGIC                    0xC5110001u
#define KAG_ADR018_FLAG_FIRST_WORD_INVALID  (1u << 5)
#define KAG_CSI_HDR_LEN                     20u
#define KAG_CSI_MAX_IQ_LEN                  512u
#define KAG_CSI_MAX_FRAME_LEN               (KAG_CSI_HDR_LEN + KAG_CSI_MAX_IQ_LEN)

#define KAG_RUVIEW_UDP_PORT                 5005

typedef struct __attribute__((packed)) {
    uint8_t op;
    uint8_t hz;
    uint8_t promisc;
    uint8_t reserved;
} kag_csi_ctrl_t;

typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t enabled;
    uint8_t hz;
    uint8_t promisc;
    uint32_t frames_tx;
    uint32_t drops;
    int8_t last_rssi;
    uint8_t last_bb_fmt;
    uint16_t last_est_len;
    uint32_t he_valid;
    uint32_t he_invalid;
    uint32_t bssid_filtered;
} kag_csi_status_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t node_id;
    uint8_t n_antennas;
    uint16_t n_subcarriers;
    uint32_t freq_mhz;
    uint32_t seq;
    int8_t rssi;
    int8_t noise_floor;
    uint8_t ppdu_type;
    uint8_t flags;
} kag_adr018_hdr_t;

_Static_assert(sizeof(kag_csi_ctrl_t) == 4, "kag_csi_ctrl_t must be 4 bytes");
_Static_assert(sizeof(kag_csi_status_t) == 28, "kag_csi_status_t must be 28 bytes");
_Static_assert(sizeof(kag_adr018_hdr_t) == KAG_CSI_HDR_LEN, "kag_adr018_hdr_t must be 20 bytes");

/**
 * @brief Initialize internal synchronization primitives for the RuView bridge.
 */
esp_err_t ruview_bridge_init(void);

/**
 * @brief Notify the bridge that Wi-Fi / ESP-Hosted transport is up.
 *
 * Registers KAG_CSI_MSG_FRAME and KAG_CSI_MSG_STATUS callbacks, reads the
 * C6 coprocessor firmware version, and sends op=2 (ping_status) to probe
 * c6_csi_ready.
 */
void ruview_bridge_on_wifi_up(void);

/**
 * @brief Enable CSI sensing on C6 and/or UDP :5005 listener independently.
 *
 * @param enable_c6     If true and C6 CSI bridge is ready, start onboard C6 CSI + 20 Hz gateway poke.
 * @param enable_udp_rx If true, spawn the UDP :5005 receiver task (PSRAM stack).
 * @param hz            Requested C6 CSI rate in Hz (clamped 5..25).
 * @param promisc       If true, request promiscuous mode on C6 (default false).
 */
esp_err_t ruview_bridge_start_sensing(bool enable_c6, bool enable_udp_rx,
                                      uint8_t hz, bool promisc);

/**
 * @brief Disable CSI sensing on C6 and cleanly stop UDP tasks & close sockets.
 */
esp_err_t ruview_bridge_stop_sensing(void);

/**
 * @brief Send op=2 ping_status to the C6 coprocessor.
 */
esp_err_t ruview_bridge_ping_c6(void);

/**
 * @brief Stream a PSRAM-buffered C6 firmware image over ESP-Hosted SDIO OTA.
 *
 * Validates 0xE9 magic and size in [65536, 1966080], clears overlays, shows
 * OTA progress, streams 1400-byte chunks, activates only if C6 version > 2.5.x,
 * and schedules a P4 restart after 1500 ms.
 */
esp_err_t ruview_c6_ota_upload_psram(const uint8_t *buf, size_t len,
                                     char *err, size_t err_cap);

/**
 * @brief Format C6 CSI & OTA bridge status as JSON.
 */
esp_err_t ruview_bridge_c6_status_json(char *out, size_t cap);

bool ruview_bridge_is_c6_ready(void);
bool ruview_bridge_is_sensing_active(void);
bool ruview_bridge_is_ota_in_progress(void);

#ifdef __cplusplus
}
#endif
