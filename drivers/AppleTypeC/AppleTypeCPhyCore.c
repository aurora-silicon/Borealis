/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleTypeCPhyCore.h"

/* ------------------------------------------------------------------ */
/* 1. MMIO windows                                                     */
/* ------------------------------------------------------------------ */

uint32_t ntasi_atcphy_block_size(ntasi_atcphy_block_t block)
{
    switch (block) {
    case NTASI_ATCPHY_BLOCK_CORE:        return NTASI_ATCPHY_SIZE_CORE;
    case NTASI_ATCPHY_BLOCK_LPDPTX:      return NTASI_ATCPHY_SIZE_LPDPTX;
    case NTASI_ATCPHY_BLOCK_AXI2AF:      return NTASI_ATCPHY_SIZE_AXI2AF;
    case NTASI_ATCPHY_BLOCK_USB2PHY:     return NTASI_ATCPHY_SIZE_USB2PHY;
    case NTASI_ATCPHY_BLOCK_PIPEHANDLER: return NTASI_ATCPHY_SIZE_PIPEHANDLER;
    case NTASI_ATCPHY_BLOCK_XBAR:        return NTASI_ATCPHY_SIZE_XBAR;
    case NTASI_ATCPHY_BLOCK_COUNT:
    default:                             return 0u;
    }
}

const char *ntasi_atcphy_block_name(ntasi_atcphy_block_t block)
{
    switch (block) {
    case NTASI_ATCPHY_BLOCK_CORE:        return "core";
    case NTASI_ATCPHY_BLOCK_LPDPTX:      return "lpdptx";
    case NTASI_ATCPHY_BLOCK_AXI2AF:      return "axi2af";
    case NTASI_ATCPHY_BLOCK_USB2PHY:     return "usb2phy";
    case NTASI_ATCPHY_BLOCK_PIPEHANDLER: return "pipehandler";
    case NTASI_ATCPHY_BLOCK_XBAR:        return "xbar";
    case NTASI_ATCPHY_BLOCK_COUNT:
    default:                             return "invalid";
    }
}

int ntasi_atcphy_block_to_m1n1_proxy(ntasi_atcphy_block_t block)
{
    switch (block) {
    case NTASI_ATCPHY_BLOCK_USB2PHY:     return 0;
    case NTASI_ATCPHY_BLOCK_CORE:        return 1;
    case NTASI_ATCPHY_BLOCK_PIPEHANDLER: return 2;
    case NTASI_ATCPHY_BLOCK_AXI2AF:      return 3;
    case NTASI_ATCPHY_BLOCK_LPDPTX:      return 4;
    case NTASI_ATCPHY_BLOCK_XBAR:        /* m1n1's proxy does not expose it */
    case NTASI_ATCPHY_BLOCK_COUNT:
    default:                             return -1;
    }
}

int ntasi_atcphy_block_from_m1n1_proxy(uint32_t proxy_block)
{
    switch (proxy_block) {
    case 0u: return (int)NTASI_ATCPHY_BLOCK_USB2PHY;
    case 1u: return (int)NTASI_ATCPHY_BLOCK_CORE;
    case 2u: return (int)NTASI_ATCPHY_BLOCK_PIPEHANDLER;
    case 3u: return (int)NTASI_ATCPHY_BLOCK_AXI2AF;
    case 4u: return (int)NTASI_ATCPHY_BLOCK_LPDPTX;
    default: return -1;
    }
}

/* ------------------------------------------------------------------ */
/* 2. Mode x orientation table                                         */
/* ------------------------------------------------------------------ */

/*
 * Transcribed from atcphy_modes[] (atc.c:634-785). Index [mode][swapped].
 * Cross-checked field-for-field against m1n1/src/atcphy_core.c's independent
 * transcription of the same table; no divergences.
 */
static const ntasi_atcphy_mode_config_t g_mode_table[NTASI_ATCPHY_MODE_COUNT][2] = {
    /* [OFF] atc.c:640-659 -- "doesn't matter since the SS lanes are off" */
    [NTASI_ATCPHY_MODE_OFF] = {
        [0] = { NTASI_ACIOPHY_PROTO_USB3, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_OFF, NTASI_ATCPHY_LANE_MODE_OFF },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_DUMMY },
        [1] = { NTASI_ACIOPHY_PROTO_USB3_SWAPPED, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_OFF, NTASI_ATCPHY_LANE_MODE_OFF },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_DUMMY },
    },
    /* [USB2] atc.c:660-679 */
    [NTASI_ATCPHY_MODE_USB2] = {
        [0] = { NTASI_ACIOPHY_PROTO_USB3, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_OFF, NTASI_ATCPHY_LANE_MODE_OFF },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_DUMMY },
        [1] = { NTASI_ACIOPHY_PROTO_USB3_SWAPPED, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_OFF, NTASI_ATCPHY_LANE_MODE_OFF },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_DUMMY },
    },
    /*
     * [USB3] atc.c:680-704. Lane 1 is DP, not USB3, and the protocol is
     * USB3_DP -- see the header's discussion. enable_dp_aux is false: that is
     * the ONLY difference from USB3_DP (atc.c:681-685).
     */
    [NTASI_ATCPHY_MODE_USB3] = {
        [0] = { NTASI_ACIOPHY_PROTO_USB3_DP, NTASI_ACIOPHY_DP_SPMA_UNK008, false,
                { NTASI_ATCPHY_LANE_MODE_USB3, NTASI_ATCPHY_LANE_MODE_DP },
                { false, true }, false, false, NTASI_ATCPHY_PIPE_USB3 },
        [1] = { NTASI_ACIOPHY_PROTO_USB3_DP_SWAPPED, NTASI_ACIOPHY_DP_SPMA_UNK008, false,
                { NTASI_ATCPHY_LANE_MODE_DP, NTASI_ATCPHY_LANE_MODE_USB3 },
                { true, false }, true, false, NTASI_ATCPHY_PIPE_USB3 },
    },
    /* [USB3_DP] atc.c:705-724 -- USB3 plus DP AUX, DP pin assignment D. */
    [NTASI_ATCPHY_MODE_USB3_DP] = {
        [0] = { NTASI_ACIOPHY_PROTO_USB3_DP, NTASI_ACIOPHY_DP_SPMA_UNK008, false,
                { NTASI_ATCPHY_LANE_MODE_USB3, NTASI_ATCPHY_LANE_MODE_DP },
                { false, true }, false, true, NTASI_ATCPHY_PIPE_USB3 },
        [1] = { NTASI_ACIOPHY_PROTO_USB3_DP_SWAPPED, NTASI_ACIOPHY_DP_SPMA_UNK008, false,
                { NTASI_ATCPHY_LANE_MODE_DP, NTASI_ATCPHY_LANE_MODE_USB3 },
                { true, false }, true, true, NTASI_ATCPHY_PIPE_USB3 },
    },
    /* [TBT] atc.c:725-744 -- set_swap intentionally false (atc.c:740). */
    [NTASI_ATCPHY_MODE_TBT] = {
        [0] = { NTASI_ACIOPHY_PROTO_USB4, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_USB4, NTASI_ATCPHY_LANE_MODE_USB4 },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_DUMMY },
        [1] = { NTASI_ACIOPHY_PROTO_USB4_SWAPPED, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_USB4, NTASI_ATCPHY_LANE_MODE_USB4 },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_DUMMY },
    },
    /* [USB4] atc.c:745-764 -- same lanes as TBT, PIPE state USB4. */
    [NTASI_ATCPHY_MODE_USB4] = {
        [0] = { NTASI_ACIOPHY_PROTO_USB4, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_USB4, NTASI_ATCPHY_LANE_MODE_USB4 },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_USB4 },
        [1] = { NTASI_ACIOPHY_PROTO_USB4_SWAPPED, NTASI_ACIOPHY_DP_SPMA_NONE, false,
                { NTASI_ATCPHY_LANE_MODE_USB4, NTASI_ATCPHY_LANE_MODE_USB4 },
                { false, false }, false, false, NTASI_ATCPHY_PIPE_USB4 },
    },
    /*
     * [DP] atc.c:765-784. 4-lane DP. Note the swapped variant: same protocol
     * 0x14, but UNK008 instead of UNK100 and dp_both_pma FALSE (atc.c:774-781).
     * pipe_state is DUMMY -- this is the mode that lets DisplayPort come up
     * without ever touching the USB PIPE.
     */
    [NTASI_ATCPHY_MODE_DP] = {
        [0] = { NTASI_ACIOPHY_PROTO_DP, NTASI_ACIOPHY_DP_SPMA_UNK100, true,
                { NTASI_ATCPHY_LANE_MODE_DP, NTASI_ATCPHY_LANE_MODE_DP },
                { true, true }, false, true, NTASI_ATCPHY_PIPE_DUMMY },
        [1] = { NTASI_ACIOPHY_PROTO_DP, NTASI_ACIOPHY_DP_SPMA_UNK008, false,
                { NTASI_ATCPHY_LANE_MODE_DP, NTASI_ATCPHY_LANE_MODE_DP },
                { true, true }, false, true, NTASI_ATCPHY_PIPE_DUMMY },
    },
};

const ntasi_atcphy_mode_config_t *ntasi_atcphy_mode_config(ntasi_atcphy_mode_t mode,
                                                           bool swapped)
{
    if ((unsigned)mode >= (unsigned)NTASI_ATCPHY_MODE_COUNT)
        return NULL;
    return &g_mode_table[mode][swapped ? 1 : 0];
}

const char *ntasi_atcphy_mode_name(ntasi_atcphy_mode_t mode)
{
    switch (mode) {
    case NTASI_ATCPHY_MODE_OFF:     return "OFF";
    case NTASI_ATCPHY_MODE_USB2:    return "USB2";
    case NTASI_ATCPHY_MODE_USB3:    return "USB3";
    case NTASI_ATCPHY_MODE_USB3_DP: return "USB3+DP";
    case NTASI_ATCPHY_MODE_TBT:     return "TBT";
    case NTASI_ATCPHY_MODE_USB4:    return "USB4";
    case NTASI_ATCPHY_MODE_DP:      return "DP";
    case NTASI_ATCPHY_MODE_COUNT:
    default:                        return "invalid";
    }
}

uint8_t ntasi_atcphy_mode_dp_lanes(ntasi_atcphy_mode_t mode)
{
    /* atcphy_dpphy_validate, atc.c:1872-1895. */
    switch (mode) {
    case NTASI_ATCPHY_MODE_USB3_DP: return 2u;
    case NTASI_ATCPHY_MODE_DP:      return 4u;
    default:                        return 0u;
    }
}

bool ntasi_acio_crossbar_proto_is_boot_usb3(uint8_t protocol)
{
    /*
     * Deliberately a whitelist joined by &&, exactly as Mu's gate is
     * (AppleUsbTypeCBringupDxe.c:831-832): "==" joined by "||" would be a
     * blacklist that accepts every unrecognised encoding.
     *
     * And deliberately NOT written against a constant named "..._USB3":
     * ACIOPHY_CROSSBAR_PROTOCOL_USB3 is 0x0a, which is what MODE_OFF programs.
     * A gate built on the name-matching constant is exactly inverted --
     * it accepts OFF and refuses real USB3.
     */
    if (protocol == NTASI_ACIOPHY_PROTO_BOOT_WHITELIST_LO)
        return true;
    if (protocol == NTASI_ACIOPHY_PROTO_BOOT_WHITELIST_HI)
        return true;
    return false;
}

/* ------------------------------------------------------------------ */
/* 3. The transition gate                                              */
/* ------------------------------------------------------------------ */

ntasi_atcphy_transition_class_t ntasi_atcphy_transition_class(ntasi_atcphy_mode_t mode)
{
    const ntasi_atcphy_mode_config_t *cfg = ntasi_atcphy_mode_config(mode, false);

    if (cfg == NULL)
        return NTASI_ATCPHY_TRANSITION_INVALID;

    switch (cfg->pipe_state) {
    case NTASI_ATCPHY_PIPE_DUMMY: return NTASI_ATCPHY_TRANSITION_PIPE_FREE;
    case NTASI_ATCPHY_PIPE_USB3:  return NTASI_ATCPHY_TRANSITION_NEEDS_USB_QUIESCE;
    case NTASI_ATCPHY_PIPE_USB4:  return NTASI_ATCPHY_TRANSITION_NEEDS_ROUTED_STACK;
    default:                      return NTASI_ATCPHY_TRANSITION_INVALID;
    }
}

bool ntasi_atcphy_mode_is_self_serviceable(ntasi_atcphy_mode_t mode)
{
    return ntasi_atcphy_transition_class(mode) == NTASI_ATCPHY_TRANSITION_PIPE_FREE;
}

/* ------------------------------------------------------------------ */
/* 4. PIPEHANDLER mux                                                  */
/* ------------------------------------------------------------------ */

ntasi_atcphy_pipe_backend_t ntasi_atcphy_pipe_mux_decode(uint32_t mux_ctrl)
{
    uint32_t data = mux_ctrl & NTASI_PIPEHANDLER_MUX_CTRL_DATA_MASK;
    uint32_t clk = (mux_ctrl & NTASI_PIPEHANDLER_MUX_CTRL_CLK_MASK) >>
                   NTASI_PIPEHANDLER_MUX_CTRL_CLK_SHIFT;

    if (clk == NTASI_PIPEHANDLER_CLK_OFF)
        return NTASI_ATCPHY_PIPE_BACKEND_CLK_OFF;
    if (clk == NTASI_PIPEHANDLER_CLK_USB3 && data == NTASI_PIPEHANDLER_DATA_USB3)
        return NTASI_ATCPHY_PIPE_BACKEND_USB3;
    if (clk == NTASI_PIPEHANDLER_CLK_USB4 && data == NTASI_PIPEHANDLER_DATA_USB4)
        return NTASI_ATCPHY_PIPE_BACKEND_USB4;
    if (clk == NTASI_PIPEHANDLER_CLK_DUMMY && data == NTASI_PIPEHANDLER_DATA_DUMMY)
        return NTASI_ATCPHY_PIPE_BACKEND_DUMMY;
    /* A clock and a data path that disagree is a half-completed switch. It is
     * never a state to build on -- callers must treat it as "someone else is
     * mid-transition" and refuse, not guess which half is right. */
    return NTASI_ATCPHY_PIPE_BACKEND_INCONSISTENT;
}

uint32_t ntasi_atcphy_pipe_mux_encode(ntasi_atcphy_pipe_backend_t backend)
{
    switch (backend) {
    case NTASI_ATCPHY_PIPE_BACKEND_USB3:
        return (NTASI_PIPEHANDLER_CLK_USB3 << NTASI_PIPEHANDLER_MUX_CTRL_CLK_SHIFT) |
               NTASI_PIPEHANDLER_DATA_USB3;
    case NTASI_ATCPHY_PIPE_BACKEND_USB4:
        return (NTASI_PIPEHANDLER_CLK_USB4 << NTASI_PIPEHANDLER_MUX_CTRL_CLK_SHIFT) |
               NTASI_PIPEHANDLER_DATA_USB4;
    case NTASI_ATCPHY_PIPE_BACKEND_DUMMY:
        return (NTASI_PIPEHANDLER_CLK_DUMMY << NTASI_PIPEHANDLER_MUX_CTRL_CLK_SHIFT) |
               NTASI_PIPEHANDLER_DATA_DUMMY;
    case NTASI_ATCPHY_PIPE_BACKEND_CLK_OFF:
    case NTASI_ATCPHY_PIPE_BACKEND_INCONSISTENT:
    default:
        /* There is no legal register value for "inconsistent"; returning the
         * parked value would be a silent, destructive substitution. */
        return 0u;
    }
}

const char *ntasi_atcphy_pipe_backend_name(ntasi_atcphy_pipe_backend_t backend)
{
    switch (backend) {
    case NTASI_ATCPHY_PIPE_BACKEND_USB3:         return "usb3";
    case NTASI_ATCPHY_PIPE_BACKEND_USB4:         return "usb4";
    case NTASI_ATCPHY_PIPE_BACKEND_DUMMY:        return "dummy";
    case NTASI_ATCPHY_PIPE_BACKEND_CLK_OFF:      return "clk-off";
    case NTASI_ATCPHY_PIPE_BACKEND_INCONSISTENT: return "inconsistent";
    default:                                     return "invalid";
    }
}

/* ------------------------------------------------------------------ */
/* 5. Display crossbar                                                 */
/* ------------------------------------------------------------------ */

bool ntasi_dpxbar_state_valid(int state)
{
    return state >= 0 && state < NTASI_DPXBAR_STATE_COUNT;
}

int ntasi_dpxbar_state_for_dispext(uint8_t dispext_index, uint8_t sub_index)
{
    int state;

    if (sub_index > 1u)
        return -1;
    if (dispext_index > 4u)
        return -1;

    state = (int)dispext_index * 2 + (int)sub_index;
    return ntasi_dpxbar_state_valid(state) ? state : -1;
}

/* ------------------------------------------------------------------ */
/* 6. DP link rates                                                    */
/* ------------------------------------------------------------------ */

static const uint32_t g_dp_wire[NTASI_ATCPHY_DP_RATE_COUNT] = {
    NTASI_ATCPHY_DP_WIRE_RBR, NTASI_ATCPHY_DP_WIRE_HBR,
    NTASI_ATCPHY_DP_WIRE_HBR2, NTASI_ATCPHY_DP_WIRE_HBR3,
};

static const uint32_t g_dp_khz[NTASI_ATCPHY_DP_RATE_COUNT] = {
    1620u, 2700u, 5400u, 8100u, /* atc.c:1908-1921 */
};

int ntasi_atcphy_dp_rate_from_wire(uint32_t wire_code)
{
    int i;

    for (i = 0; i < (int)NTASI_ATCPHY_DP_RATE_COUNT; i++) {
        if (g_dp_wire[i] == wire_code)
            return i;
    }
    return -1;
}

int ntasi_atcphy_dp_rate_from_khz(uint32_t khz)
{
    int i;

    for (i = 0; i < (int)NTASI_ATCPHY_DP_RATE_COUNT; i++) {
        if (g_dp_khz[i] == khz)
            return i;
    }
    return -1;
}

uint32_t ntasi_atcphy_dp_rate_to_wire(ntasi_atcphy_dp_rate_t rate)
{
    if ((unsigned)rate >= (unsigned)NTASI_ATCPHY_DP_RATE_COUNT)
        return 0u;
    return g_dp_wire[rate];
}

uint32_t ntasi_atcphy_dp_rate_khz(ntasi_atcphy_dp_rate_t rate)
{
    if ((unsigned)rate >= (unsigned)NTASI_ATCPHY_DP_RATE_COUNT)
        return 0u;
    return g_dp_khz[rate];
}

uint32_t ntasi_atcphy_dp_max_pixel_khz(ntasi_atcphy_dp_rate_t rate, uint8_t lanes)
{
    uint32_t link_khz;

    if (lanes != 1u && lanes != 2u && lanes != 4u)
        return 0u;
    link_khz = ntasi_atcphy_dp_rate_khz(rate);
    if (link_khz == 0u)
        return 0u;

    /* lanes * rate_khz * (8/10 coding) / 24 bits-per-pixel, then back to kHz.
     * Regrouped as (lanes * rate_khz) / 30 * 1000 to stay in 32-bit range:
     * max lanes*rate_khz is 4 * 8100 = 32400, so no overflow. */
    return (uint32_t)lanes * link_khz / 30u * 1000u;
}

/* dp_lr_config[], atc.c:787-832. */
static const ntasi_atcphy_dp_lr_config_t
    g_dp_lr_config[NTASI_ATCPHY_DP_RATE_COUNT] = {
        [NTASI_ATCPHY_DP_RATE_RBR] = { 0x21cu, 0x0u, 0x0u, 0x13u, 0x5u, 0x2u,
                                       true, true, true },
        [NTASI_ATCPHY_DP_RATE_HBR] = { 0x1c2u, 0x3ffeu, 0x1fffu, 0x9u, 0x5u, 0x2u,
                                       true, true, false },
        [NTASI_ATCPHY_DP_RATE_HBR2] = { 0x1c2u, 0x3ffeu, 0x1fffu, 0x4u, 0x5u, 0x0u,
                                        true, true, false },
        [NTASI_ATCPHY_DP_RATE_HBR3] = { 0x2a3u, 0x3ffcu, 0x2ffdu, 0x4u, 0x6u, 0x0u,
                                        false, false, false },
};

const ntasi_atcphy_dp_lr_config_t *ntasi_atcphy_dp_lr_config(ntasi_atcphy_dp_rate_t rate)
{
    if ((unsigned)rate >= (unsigned)NTASI_ATCPHY_DP_RATE_COUNT)
        return NULL;
    return &g_dp_lr_config[rate];
}

/* ------------------------------------------------------------------ */
/* 7. Op-list builders                                                 */
/* ------------------------------------------------------------------ */

static void op_emit(ntasi_atcphy_op_t *out, size_t *n, ntasi_atcphy_op_kind_t kind,
                    ntasi_atcphy_block_t block, uint32_t offset, uint32_t mask,
                    uint32_t value, uint32_t timeout_us)
{
    ntasi_atcphy_op_t *op = &out[*n];

    op->kind = (uint8_t)kind;
    op->block = (uint8_t)block;
    op->offset = offset;
    op->mask = mask;
    op->value = value;
    op->timeout_us = timeout_us;
    (*n)++;
}

/* LN{0,1}_AUSPMA_RX_TOP + PMAFSM, atc.c:220-230 and atc.c:1190-1212. */
#define ATCPHY_LN0_AUSPMA_RX_TOP 0x09000u
#define ATCPHY_LN1_AUSPMA_RX_TOP 0x10000u
#define ATCPHY_LN_AUSPMA_RX_TOP_PMAFSM 0x0010u
#define ATCPHY_PMAFSM_PCS_OV  (1u << 0)
#define ATCPHY_PMAFSM_PCS_REQ (1u << 9)

size_t ntasi_atcphy_build_lane_config_ops(ntasi_atcphy_mode_t mode, bool swapped,
                                          ntasi_atcphy_op_t *out, size_t out_max)
{
    const ntasi_atcphy_mode_config_t *cfg = ntasi_atcphy_mode_config(mode, swapped);
    static const uint32_t lane_rx_top[2] = { ATCPHY_LN0_AUSPMA_RX_TOP,
                                             ATCPHY_LN1_AUSPMA_RX_TOP };
    uint32_t lane_mode_value;
    size_t n = 0;
    int lane;

    if (cfg == NULL || out == NULL || out_max < NTASI_ATCPHY_LANE_CONFIG_MAX_OPS)
        return 0;

    /*
     * Order is atcphy_configure_lanes()'s, atc.c:1163-1213, and it is
     * load-bearing: LANE_MODE before CROSSBAR before the swap bit before the
     * DP PMA fields before the per-lane PMAFSM handover.
     */

    /* 1. ACIOPHY_LANE_MODE: RX0/TX0 from lane_mode[0], RX1/TX1 from [1]. */
    lane_mode_value =
        ((uint32_t)cfg->lane_mode[0] << NTASI_ACIOPHY_LANE_MODE_RX0_SHIFT) |
        ((uint32_t)cfg->lane_mode[0] << NTASI_ACIOPHY_LANE_MODE_TX0_SHIFT) |
        ((uint32_t)cfg->lane_mode[1] << NTASI_ACIOPHY_LANE_MODE_RX1_SHIFT) |
        ((uint32_t)cfg->lane_mode[1] << NTASI_ACIOPHY_LANE_MODE_TX1_SHIFT);
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            NTASI_ACIOPHY_LANE_MODE,
            (NTASI_ACIOPHY_LANE_MODE_FIELD << NTASI_ACIOPHY_LANE_MODE_RX0_SHIFT) |
                (NTASI_ACIOPHY_LANE_MODE_FIELD << NTASI_ACIOPHY_LANE_MODE_TX0_SHIFT) |
                (NTASI_ACIOPHY_LANE_MODE_FIELD << NTASI_ACIOPHY_LANE_MODE_RX1_SHIFT) |
                (NTASI_ACIOPHY_LANE_MODE_FIELD << NTASI_ACIOPHY_LANE_MODE_TX1_SHIFT),
            lane_mode_value, 0u);

    /* 2. ACIOPHY_CROSSBAR protocol. */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            NTASI_ACIOPHY_CROSSBAR, NTASI_ACIOPHY_CROSSBAR_PROTO_MASK,
            cfg->crossbar_protocol, 0u);

    /* 3. ATCPHY_MISC lane swap -- set only, never cleared here, matching
     *    atc.c:1178-1181; power-off is what clears it (atc.c:1647). */
    if (cfg->set_swap) {
        op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_CORE,
                NTASI_ATCPHY_MISC, 0u, NTASI_ATCPHY_MISC_LANE_SWAP, 0u);
    }

    /* 4. CROSSBAR DP_SINGLE_PMA. */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            NTASI_ACIOPHY_CROSSBAR, NTASI_ACIOPHY_CROSSBAR_DP_SPMA_MASK,
            (uint32_t)cfg->crossbar_dp_single_pma
                << NTASI_ACIOPHY_CROSSBAR_DP_SPMA_SHIFT,
            0u);

    /* 5. CROSSBAR DP_BOTH_PMA, set or cleared. */
    op_emit(out, &n,
            cfg->crossbar_dp_both_pma ? NTASI_ATCPHY_OP_SET : NTASI_ATCPHY_OP_CLEAR,
            NTASI_ATCPHY_BLOCK_CORE, NTASI_ACIOPHY_CROSSBAR, 0u,
            NTASI_ACIOPHY_CROSSBAR_DP_BOTH_PMA, 0u);

    /* 6. Per-lane PMA FSM handover, atc.c:1190-1212. */
    for (lane = 0; lane < 2; lane++) {
        uint32_t reg = lane_rx_top[lane] + ATCPHY_LN_AUSPMA_RX_TOP_PMAFSM;

        if (cfg->dp_lane[lane]) {
            op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_CORE, reg, 0u,
                    ATCPHY_PMAFSM_PCS_OV, 0u);
            op_emit(out, &n, NTASI_ATCPHY_OP_DELAY, NTASI_ATCPHY_BLOCK_CORE, 0u, 0u,
                    10u, 0u);
            op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE, reg, 0u,
                    ATCPHY_PMAFSM_PCS_REQ, 0u);
        } else {
            op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE, reg, 0u,
                    ATCPHY_PMAFSM_PCS_OV, 0u);
            op_emit(out, &n, NTASI_ATCPHY_OP_DELAY, NTASI_ATCPHY_BLOCK_CORE, 0u, 0u,
                    10u, 0u);
        }
    }

    return n;
}

size_t ntasi_dpxbar_build_enable_ops(int state, ntasi_atcphy_op_t *out, size_t out_max)
{
    uint32_t dispext_bit;
    uint32_t dispext_bit_en;
    size_t n = 0;

    if (out == NULL || out_max < NTASI_DPXBAR_ENABLE_MAX_OPS)
        return 0;
    if (!ntasi_dpxbar_state_valid(state))
        return 0;

    dispext_bit = 1u << (unsigned)state;
    dispext_bit_en = 1u << (2u * (unsigned)state);

    /* apple_dpxbar_set_t602x enable branch, apple-display-crossbar.c:186-209.
     * REG_030 is SET twice with the state shifted by 20 then by 8 and is never
     * cleared upstream; reproduced, not tidied. */
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_030, 0u, (uint32_t)state << 20, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_030, 0u, (uint32_t)state << 8, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_DELAY, NTASI_ATCPHY_BLOCK_XBAR, 0u, 0u, 10u, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_WR_N_CLK_EN, 0u, dispext_bit, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_014, 0u, 0x4u, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_RD_PCLK2_EN, 0u, 0x100u, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_WR_UNK_EN, 0u, dispext_bit, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_018, 0u, dispext_bit_en, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_RD_N_CLK_EN, 0u, 0x100u, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_WR_DPTX_CLK_EN, 0u, dispext_bit, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_00C, 0u, dispext_bit, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_01C, 0u, 0x100u, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_034, 0u, 0x100u, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_RD_UNK_EN, 0u, dispext_bit, 0u);

    return n;
}

size_t ntasi_dpxbar_build_disable_ops(int prev_state, ntasi_atcphy_op_t *out,
                                      size_t out_max)
{
    uint32_t prev_bit;
    uint32_t prev_bit_en;
    size_t n = 0;

    if (out == NULL || out_max < NTASI_DPXBAR_DISABLE_MAX_OPS)
        return 0;
    if (!ntasi_dpxbar_state_valid(prev_state))
        return 0;

    prev_bit = 1u << (unsigned)prev_state;
    prev_bit_en = 1u << (2u * (unsigned)prev_state);

    /* apple_dpxbar_set_t602x teardown branch, apple-display-crossbar.c:163-184. */
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_RD_UNK_EN, 0u, prev_bit, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_WR_DPTX_CLK_EN, 0u, prev_bit, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_00C, 0u, prev_bit_en, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_01C, 0u, 0x100u, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_WR_UNK_EN, 0u, prev_bit, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_018, 0u, prev_bit_en, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_RD_N_CLK_EN, 0u, 0x100u, 0u);

    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_FIFO_WR_N_CLK_EN, 0u, prev_bit, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_T602X_REG_014, 0u, 0x4u, 0u);

    /* Upstream really does use the non-T602x FIFO_RD_PCLK1_EN constant here
     * (apple-display-crossbar.c:181). Reproduced verbatim rather than
     * "corrected" to 0x024, because a guess either way is untestable offline. */
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_XBAR,
            NTASI_DPXBAR_FIFO_RD_PCLK1_EN, 0u, 0x100u, 0u);

    return n;
}

/* AUSPLL registers used by the link-rate programming, atc.c:232-330. */
#define ATCPHY_AUSPLL_FREQ_DESC_A 0x2080u
#define ATCPHY_AUSPLL_FREQ_DESC_B 0x2084u
#define ATCPHY_AUSPLL_FREQ_DESC_C 0x2088u
#define ATCPHY_AUSPLL_CLKOUT_MASTER 0x2200u
#define ATCPHY_AUSPLL_CLKOUT_DIV 0x2208u
#define ATCPHY_AUSPLL_BGR 0x2214u
#define ATCPHY_AUSPLL_CLKOUT_DTC_VREG 0x2220u
#define ATCPHY_AUSPLL_FREQ_CFG 0x2224u
#define ATCPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0 0x7000u

size_t ntasi_atcphy_build_dp_rate_ops(ntasi_atcphy_dp_rate_t rate,
                                      ntasi_atcphy_op_t *out, size_t out_max)
{
    const ntasi_atcphy_dp_lr_config_t *cfg = ntasi_atcphy_dp_lr_config(rate);
    size_t n = 0;

    if (cfg == NULL || out == NULL || out_max < NTASI_ATCPHY_DP_RATE_MAX_OPS)
        return 0;

    /* atc.c:1539: FREQ_CFG clear AUSPLL_FREQ_REFCLK GENMASK(1,0). */
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_CFG, 0u, 0x3u, 0u);

    /* atc.c:1541-1549: FREQ_DESC_A. */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0x3ffu, cfg->freqinit_count_target, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0u, 1u << 10, 0u); /* FD_FBDIVN_HALF */
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0u, 0x7u << 11, 0u); /* FD_REV_DIVN */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0xfu << 14, 8u << 14, 0u); /* FD_KI_MAN  = 8 */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0xfu << 18, 3u << 18, 0u); /* FD_KI_EXP  = 3 */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0xfu << 22, 8u << 22, 0u); /* FD_KP_MAN  = 8 */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0xfu << 26, 7u << 26, 0u); /* FD_KP_EXP  = 7 */
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_A, 0u, 0x3u << 30, 0u); /* FD_KPKI_SCALE_HBW */

    /* atc.c:1551-1554: FREQ_DESC_B. */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_B, 0x3fffu, cfg->fbdivn_frac_den, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_B, 0x3fffu << 14,
            (uint32_t)cfg->fbdivn_frac_num << 14, 0u);

    /* atc.c:1556-1566: FREQ_DESC_C. SSC is unconditionally disabled upstream. */
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_C, 0u, 0xffu, 0u); /* FD_SDM_SSC_STEP */
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_C, 0u, 1u << 8, 0u); /* FD_SDM_SSC_EN */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_C, 0x1fu << 9,
            (uint32_t)cfg->pclk_div_sel << 9, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_C, 0x3u << 14, 1u << 14, 0u); /* FD_LFSDM_DIV = 1 */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_C, 0xfu << 16,
            (uint32_t)cfg->lfclk_ctrl << 16, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_C, 0x3u << 20,
            (uint32_t)cfg->vclk_op_divn << 20, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_FREQ_DESC_C, 0u, 1u << 22, 0u); /* FD_VCLK_PRE_DIVN */

    /* atc.c:1568-1580. */
    op_emit(out, &n, NTASI_ATCPHY_OP_MASK, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_CLKOUT_DIV, 0x1fu << 16, 7u << 16, 0u);
    op_emit(out, &n,
            cfg->plla_clkout_vreg_bypass ? NTASI_ATCPHY_OP_SET : NTASI_ATCPHY_OP_CLEAR,
            NTASI_ATCPHY_BLOCK_CORE, ATCPHY_AUSPLL_CLKOUT_DTC_VREG, 0u, 1u << 7, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_CORE, ATCPHY_AUSPLL_BGR,
            0u, 1u << 0, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_SET, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_AUSPLL_CLKOUT_MASTER, 0u,
            (1u << 2) | (1u << 4) | (1u << 6), 0u);

    /*
     * The caller must now run the two APB command handshakes and the lock poll
     * (atc.c:1582-1593), then the per-lane DP calibration --
     * NTASI_ATCPHY_DP_TRAINING_UNPORTED -- and only then the final byteclk
     * release below (atc.c:1609-1610).
     */
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0, 0u, 1u << 0, 0u);
    op_emit(out, &n, NTASI_ATCPHY_OP_CLEAR, NTASI_ATCPHY_BLOCK_CORE,
            ATCPHY_LANE_DP_CFG_BLK_TX_DP_CTRL0, 0u, 1u << 1, 0u);

    return n;
}
