/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleTypeCCore.h"

uint32_t ntasi_tps6598x_cmd_encode(const char cmd[4])
{
    /* Little-endian: cmd[0] -> bits[7:0] .. cmd[3] -> bits[31:24].
     * See apple_tps6598x.h for the byte-order derivation from
     * TPS_MODE_DBMA / TPS_CMD_INVALID (tps6598x.c:20-21). */
    return ((uint32_t)(unsigned char)cmd[0]) | ((uint32_t)(unsigned char)cmd[1] << 8) |
           ((uint32_t)(unsigned char)cmd[2] << 16) | ((uint32_t)(unsigned char)cmd[3] << 24);
}

void ntasi_tps6598x_cmd_decode(uint32_t cmd, char out[4])
{
    out[0] = (char)(cmd & 0xFFu);
    out[1] = (char)((cmd >> 8) & 0xFFu);
    out[2] = (char)((cmd >> 16) & 0xFFu);
    out[3] = (char)((cmd >> 24) & 0xFFu);
}

uint8_t ntasi_tps6598x_cmd_result(uint8_t data_out0)
{
    return (uint8_t)(data_out0 & NTASI_TPS6598X_CMD_RESULT_MASK);
}

bool ntasi_tps6598x_cmd_ok(uint8_t data_out0)
{
    return ntasi_tps6598x_cmd_result(data_out0) == 0;
}

ntasi_tps6598x_cmd1_state_t ntasi_tps6598x_cmd1_status(uint32_t cmd1_value)
{
    if (cmd1_value == NTASI_TPS6598X_CMD_INVALID)
        return NTASI_TPS6598X_CMD1_INVALID;
    if (cmd1_value == 0)
        return NTASI_TPS6598X_CMD1_IDLE;
    return NTASI_TPS6598X_CMD1_PENDING;
}

ntasi_typec_transport_t ntasi_cd321x_transport(uint32_t status, uint32_t data_status)
{
    uint32_t modal;

    if (!(status & NTASI_TPS_STATUS_PLUG_PRESENT))
        return NTASI_TYPEC_TRANSPORT_DISCONNECTED;
    if (!(data_status & NTASI_TPS_DATA_CONNECTION))
        return NTASI_TYPEC_TRANSPORT_SAFE;

    modal = data_status &
            (NTASI_TPS_DATA_DP | NTASI_TPS_DATA_TBT | NTASI_CD321X_DATA_USB4);
    if (modal && (modal & (modal - 1u)))
        return NTASI_TYPEC_TRANSPORT_AMBIGUOUS;
    if (modal & NTASI_TPS_DATA_DP)
        return NTASI_TYPEC_TRANSPORT_DISPLAYPORT;
    if (modal & NTASI_TPS_DATA_TBT)
        return NTASI_TYPEC_TRANSPORT_THUNDERBOLT;
    if (modal & NTASI_CD321X_DATA_USB4)
        return NTASI_TYPEC_TRANSPORT_USB4;
    return NTASI_TYPEC_TRANSPORT_USB;
}

int ntasi_cd321x_dp_pin_assignment(uint32_t data_status)
{
    uint32_t assignment;

    if (!(data_status & NTASI_TPS_DATA_CONNECTION) ||
        !(data_status & NTASI_TPS_DATA_DP))
        return -1;

    assignment = ((data_status & NTASI_TPS_DATA_DP_PIN_MASK) >> 9) |
                 ((data_status & NTASI_TPS_DATA_USB3) ? 1u : 0u);
    switch (assignment) {
    case NTASI_DP_PIN_E:
    case NTASI_DP_PIN_F:
    case NTASI_DP_PIN_C:
    case NTASI_DP_PIN_D:
    case NTASI_DP_PIN_A:
    case NTASI_DP_PIN_B:
        return (int)assignment;
    default:
        return -1;
    }
}

int ntasi_apple_cable_info_encode(ntasi_typec_transport_t transport,
                                  bool reverse, uint32_t device_mode,
                                  uint32_t cable_mode, uint32_t enter_vdo,
                                  uint32_t *cable_info)
{
    uint32_t value;

    if (!cable_info)
        return -1;
    if (transport == NTASI_TYPEC_TRANSPORT_USB4) {
        value = NTASI_APPLE_CABLE_PRESENT | NTASI_APPLE_CABLE_ACTIVE;
    } else if (transport == NTASI_TYPEC_TRANSPORT_THUNDERBOLT) {
        value = NTASI_APPLE_CABLE_PRESENT | NTASI_APPLE_CABLE_TBT2_3;
        if (!(device_mode & NTASI_TBT_DEVICE_ADAPTER_TBT3))
            value |= NTASI_APPLE_CABLE_LEGACY_ADAPTER;
        if ((cable_mode & NTASI_TBT_CABLE_SPEED_MASK) ==
            NTASI_TBT_CABLE_SPEED_10_20_GBPS)
            value |= NTASI_APPLE_CABLE_20_GBPS;
        if (cable_mode & NTASI_TBT_CABLE_LINK_TRAINING)
            value |= NTASI_APPLE_CABLE_LINK_TRAINING;
        if (enter_vdo & NTASI_TBT_ENTER_ACTIVE_CABLE)
            value |= NTASI_APPLE_CABLE_ACTIVE;
    } else {
        return -1;
    }

    if (reverse)
        value |= NTASI_APPLE_CABLE_REVERSE;
    *cable_info = value;
    return 0;
}
