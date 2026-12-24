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
#define KAG_ADR018_FLAG_BW40                (1u << 0)
#define KAG_ADR018_FLAG_FIRST_WORD_INVALID  (1u << 5)
#define KAG_CSI_HDR_LEN                     20u
#define KAG_CSI_MAX_IQ_LEN                  512u
#define KAG_CSI_MAX_FRAME_LEN               (KAG_CSI_HDR_LEN + KAG_CSI_MAX_IQ_LEN)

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
 * @brief Initialize the Kagamian CSI bridge on the ESP32-C6 slave.
 *
 * Registers the KAG_CSI_MSG_CTRL custom RPC handler and spawns the
 * dedicated kag_csi_tx task. CSI remains disabled at boot so SDIO and
 * Wi-Fi bring-up match stock ESP-Hosted.
 *
 * @return ESP_OK on success, or an ESP-IDF error code on failure.
 */
esp_err_t kagamian_csi_bridge_init(void);

#ifdef __cplusplus
}
#endif
