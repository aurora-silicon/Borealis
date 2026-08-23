/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TYPEC_PHY_CORE_H
#define NTASI_APPLE_TYPEC_PHY_CORE_H

/*
 * Apple Type-C PHY (ATCPHY) register/mode model, and the T602x display
 * crossbar, as a host-testable seam with no MMIO/WDK dependency.
 *
 * WHAT THIS IS FOR
 * ----------------
 * m1n1 already owns the ATCPHY at boot (m1n1/src/atcphy_core.{c,h},
 * m1n1/src/atcphy.{c,h}) and Mu finishes the deferred USB3 PIPE switch. This
 * file is the *Windows-side* model: it exists so AppleTypeC.sys can
 *
 *   (a) READ back what the boot chain left behind and classify it exactly --
 *       which is how the driver decides a port is off-limits, and
 *   (b) drive the one class of mode transition that is safe to perform at
 *       runtime under a live guest (see "THE RUNTIME POLICY" below).
 *
 * It is deliberately NOT a second copy of m1n1's whole driver. It models the
 * decision surface (mode x orientation table, PIPE mux encoding, crossbar
 * routing, DP link rates) plus the op-lists for the sequences Windows itself
 * issues. The ~300-line per-lane DP analog calibration (atcphy_dp_configure_lane,
 * atc.c:1283-1494) is NOT ported here for the same reasons m1n1 gives in
 * m1n1/docs/j414s-atcphy.md sec 7: it is uninterpretable calibration, not
 * policy, and cannot be validated offline. That gap is named, not hidden --
 * see NTASI_ATCPHY_DP_TRAINING_UNPORTED below.
 *
 * THE RUNTIME POLICY (the reason this file's API looks the way it does)
 * --------------------------------------------------------------------
 * Asahi's own DWC3 glue states the ordering rule outright
 * (drivers/usb/dwc3/dwc3-apple.c:18-68): the PIPE switch must happen after
 * dwc3 core init and after SUSPHY is enabled, and "we also can't transition
 * the PHY from one mode to another while dwc3 is up and running".
 * atcphy_mux_set() enforces it with WARN_ON_ONCE(atcphy->pipehandler_up)
 * (atc.c:2154).
 *
 * Under Windows the DWC3/xHCI side belongs to another driver entirely, and on
 * this machine the right-hand port's USB3 link is the only network path the
 * box has. So AppleTypeC.sys splits the mode table in two:
 *
 *   PIPE-FREE modes  (pipe_state == DUMMY): OFF, USB2, DP(4-lane), TBT.
 *       These never write PIPEHANDLER_MUX_CTRL. DWC3 sees no topology change.
 *       4-lane DP-altmode is in this set (atc.c:765-784) -- which is the whole
 *       reason an external DisplayPort monitor can be brought up at runtime
 *       without touching USB at all.
 *   PIPE-OWNING modes (pipe_state == USB3/USB4): USB3, USB3_DP, USB4.
 *       These require the USB owner to have quiesced DWC3 first. This file
 *       classifies them; it does not let a caller stumble into one.
 *
 * ntasi_atcphy_transition_class() is that split, and it is the single gate
 * every caller must pass through.
 *
 * PROVENANCE
 * ----------
 * Register offsets, field masks, the mode x orientation table and the DP link
 * rate descriptors are transcribed from the Asahi Linux ATCPHY driver
 * drivers/phy/apple/atc.c at commit 030248d39b40 (checkout
 * /Users/dj/Developer/Asahi/repos/linux-asahi), with per-fact atc.c:LINE
 * citations. The display crossbar model is transcribed from
 * drivers/mux/apple-display-crossbar.c at the same commit. Both are
 * GPL-2.0-or-later / BSD-2-Clause dual-licensed upstream; only factual
 * register numbers, field positions and the value tables are reproduced here
 * (uncopyrightable interface facts), not upstream control flow -- the op-list
 * form and every function in this file are original.
 *
 * A second, independent transcription of the same tables already exists in
 * m1n1/src/atcphy_core.h in this repository. Where the two agree the fact is
 * doubly sourced; NTASI_ATCPHY_M1N1_CROSSCHECK below records that.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* 1. MMIO windows                                                     */
/* ------------------------------------------------------------------ */

/*
 * Five windows per ATC port. Names and sizes from the Asahi binding's
 * reg-names ("core", "lpdptx", "axi2af", "usb2phy", "pipehandler",
 * atc.c:2210-2239) and the T6020 device tree
 * (arch/arm64/boot/dts/apple/t602x-dieX.dtsi:462-478 for atcphy0).
 *
 * NOTE the ADT that m1n1 reads orders these differently from the Linux DT
 * (m1n1/src/atcphy.h:20-26 resolves usb2phy from /arm-io/atc-phyN reg[0],
 * core from reg[3], lpdptx from reg[20], axi2af from reg[24], and pipehandler
 * from /arm-io/usb-drdN reg[3]). This enum is the *logical* window identity;
 * how a window is found is the caller's problem, and under Windows it is
 * ACPI's _CRS ordering that decides -- see NTASI_ATCPHY_CRS_ORDER.
 */
typedef enum {
    NTASI_ATCPHY_BLOCK_CORE = 0,     /* ACIOPHY / AUSPLL / CIO3PLL / lane SHM  */
    NTASI_ATCPHY_BLOCK_LPDPTX,       /* DP AUX PHY                            */
    NTASI_ATCPHY_BLOCK_AXI2AF,       /* fabric bridge, tunable target         */
    NTASI_ATCPHY_BLOCK_USB2PHY,      /* USB2 (D+/D-) PHY                      */
    NTASI_ATCPHY_BLOCK_PIPEHANDLER,  /* DWC3 SuperSpeed PIPE mux              */
    NTASI_ATCPHY_BLOCK_XBAR,         /* display crossbar, core_base + 0x4c000 */
    NTASI_ATCPHY_BLOCK_COUNT,
} ntasi_atcphy_block_t;

/*
 * The order AppleTypeC.sys requires in the ACPI _CRS of ACPI\NTAS0041, one
 * QWordMemory descriptor per block per port, ports ascending. It is a
 * contract with integration/hardware/m2-pro/typec/TYPC.asl, pinned by a host
 * test, because a silently reordered _CRS would point PHY writes at the wrong
 * block.
 */
#define NTASI_ATCPHY_CRS_ORDER \
    "core,lpdptx,axi2af,usb2phy,pipehandler,xbar (per port, ports ascending)"

/* Window sizes, t602x-dieX.dtsi:462-478. XBAR is a separate DT node
 * (mux@70304c000, t602x-dieX.dtsi:480-486) that sits at core + 0x4c000, i.e.
 * immediately after the core window; it is published separately here because
 * it has its own power domain and its own driver upstream. */
#define NTASI_ATCPHY_SIZE_CORE        0x4c000u
#define NTASI_ATCPHY_SIZE_LPDPTX      0x8000u
#define NTASI_ATCPHY_SIZE_AXI2AF      0x4000u
#define NTASI_ATCPHY_SIZE_USB2PHY     0x4000u
#define NTASI_ATCPHY_SIZE_PIPEHANDLER 0x4000u
#define NTASI_ATCPHY_SIZE_XBAR        0x4000u
#define NTASI_ATCPHY_XBAR_OFFSET_FROM_CORE 0x4c000u

/* Returns the required byte length of a block window, or 0 for an invalid
 * block id. Used to validate the translated resource list before mapping. */
uint32_t ntasi_atcphy_block_size(ntasi_atcphy_block_t block);
const char *ntasi_atcphy_block_name(ntasi_atcphy_block_t block);

/*
 * The three Type-C ATC ports on J414s, plus the fourth, connector-less PHY.
 *
 * Port indices are the ATCPHY instance numbers, which are also the dwc3
 * instance numbers and the HPM (CD3217) instance numbers -- the device tree
 * keeps all three in lockstep (t600x-j314-j316.dtsi:511-572 wires atcphyN
 * port@0 to typecN_connector_ss and port@1 to dwc3_N_ss).
 *
 * Port 3 (atcphy3) has NO Type-C connector and NO dwc3: t600x-j314-j316.dtsi
 * deletes dwc3_3 outright (:501-508) and gives atcphy3 only port@2, wired to
 * dcpext0 (:574-586). It is the fixed HDMI output path.
 */
#define NTASI_ATCPHY_PORT_COUNT       4u
#define NTASI_ATCPHY_TYPEC_PORT_COUNT 3u
#define NTASI_ATCPHY_PORT_HDMI        3u

/* ------------------------------------------------------------------ */
/* 2. Modes and the mode x orientation table                           */
/* ------------------------------------------------------------------ */

/* enum atcphy_mode, atc.c:521-529. */
typedef enum {
    NTASI_ATCPHY_MODE_OFF = 0,
    NTASI_ATCPHY_MODE_USB2,
    NTASI_ATCPHY_MODE_USB3,
    NTASI_ATCPHY_MODE_USB3_DP,
    NTASI_ATCPHY_MODE_TBT,
    NTASI_ATCPHY_MODE_USB4,
    NTASI_ATCPHY_MODE_DP,
    NTASI_ATCPHY_MODE_COUNT,
} ntasi_atcphy_mode_t;

/* enum atcphy_pipehandler_state, atc.c:505-509. */
typedef enum {
    NTASI_ATCPHY_PIPE_DUMMY = 0,
    NTASI_ATCPHY_PIPE_USB3,
    NTASI_ATCPHY_PIPE_USB4,
} ntasi_atcphy_pipe_state_t;

/* enum atcphy_lane_mode, atc.c:155-160 -- the per-lane RX/TX crossbar field. */
typedef enum {
    NTASI_ATCPHY_LANE_MODE_USB4 = 0,
    NTASI_ATCPHY_LANE_MODE_USB3 = 1,
    NTASI_ATCPHY_LANE_MODE_DP = 2,
    NTASI_ATCPHY_LANE_MODE_OFF = 3,
} ntasi_atcphy_lane_mode_t;

/* ACIOPHY_CROSSBAR protocol values, atc.c:134-147. This is the in-PHY
 * protocol select at core+0x4c and has nothing to do with the *display*
 * crossbar of section 5 despite the shared word. */
#define NTASI_ACIOPHY_CROSSBAR              0x4cu
#define NTASI_ACIOPHY_CROSSBAR_PROTO_MASK   0x1fu       /* GENMASK(4,0)   */
#define NTASI_ACIOPHY_CROSSBAR_DP_SPMA_SHIFT 5u         /* GENMASK(16,5)  */
#define NTASI_ACIOPHY_CROSSBAR_DP_SPMA_MASK 0x1ffe0u
#define NTASI_ACIOPHY_CROSSBAR_DP_BOTH_PMA  0x20000u    /* BIT(17)        */

#define NTASI_ACIOPHY_PROTO_USB4            0x00u
#define NTASI_ACIOPHY_PROTO_USB4_SWAPPED    0x01u
#define NTASI_ACIOPHY_PROTO_USB3            0x0au
#define NTASI_ACIOPHY_PROTO_USB3_SWAPPED    0x0bu
#define NTASI_ACIOPHY_PROTO_USB3_DP         0x10u
#define NTASI_ACIOPHY_PROTO_USB3_DP_SWAPPED 0x11u
#define NTASI_ACIOPHY_PROTO_DP              0x14u

/*
 * MEASURED (this project, 255 hardware boots): the Mu crossbar gate added by
 * mu commit adc1c0b reads this field and has only ever observed 0x11,
 * NTASI_ACIOPHY_PROTO_USB3_DP_SWAPPED, inside its {0x10, 0x11} whitelist.
 * That is the *swapped* variant of the USB3 mode-table entry
 * (atc.c:680-704), i.e. the boot USB3 port's cable is physically flipped --
 * which is exactly what m1n1-typec commit ad631908 ("typec: read the real
 * cable orientation instead of guessing it") started reading rather than
 * assuming. Do not "fix" a 0x11 observation into 0x10.
 */
#define NTASI_ACIOPHY_PROTO_BOOT_WHITELIST_LO NTASI_ACIOPHY_PROTO_USB3_DP
#define NTASI_ACIOPHY_PROTO_BOOT_WHITELIST_HI NTASI_ACIOPHY_PROTO_USB3_DP_SWAPPED

bool ntasi_acio_crossbar_proto_is_boot_usb3(uint8_t protocol);

/* DP_SINGLE_PMA values the mode table uses, atc.c:144-146. */
#define NTASI_ACIOPHY_DP_SPMA_NONE   0x000u
#define NTASI_ACIOPHY_DP_SPMA_UNK100 0x100u
#define NTASI_ACIOPHY_DP_SPMA_UNK008 0x008u

/* ATCPHY_MISC / ATCPHY_POWER, atc.c:196-206. */
#define NTASI_ATCPHY_POWER_CTRL           0x20000u
#define NTASI_ATCPHY_POWER_STAT           0x20004u
#define NTASI_ATCPHY_POWER_SLEEP_SMALL    (1u << 0)
#define NTASI_ATCPHY_POWER_SLEEP_BIG      (1u << 1)
#define NTASI_ATCPHY_POWER_CLAMP_EN       (1u << 2)
#define NTASI_ATCPHY_POWER_APB_RESET_N    (1u << 3)
#define NTASI_ATCPHY_POWER_PHY_RESET_N    (1u << 4)
#define NTASI_ATCPHY_MISC                 0x20008u
#define NTASI_ATCPHY_MISC_RESET_N         (1u << 0)
#define NTASI_ATCPHY_MISC_LANE_SWAP       (1u << 2)

/* ACIOPHY_LANE_MODE, atc.c:128-133. */
#define NTASI_ACIOPHY_LANE_MODE           0x48u
#define NTASI_ACIOPHY_LANE_MODE_RX0_SHIFT 0u   /* GENMASK(2,0)  */
#define NTASI_ACIOPHY_LANE_MODE_TX0_SHIFT 3u   /* GENMASK(5,3)  */
#define NTASI_ACIOPHY_LANE_MODE_RX1_SHIFT 6u   /* GENMASK(8,6)  */
#define NTASI_ACIOPHY_LANE_MODE_TX1_SHIFT 9u   /* GENMASK(11,9) */
#define NTASI_ACIOPHY_LANE_MODE_FIELD     7u

/*
 * Mode x orientation configuration, transcribed field-for-field from
 * atcphy_modes[] (atc.c:634-785).
 *
 * Two entries are worth reading twice:
 *  - MODE_USB3 programs lane 1 as *DP*, not USB3 (atc.c:680-704). Upstream's
 *    own comment (atc.c:681-685): USB3/USB3 does not work and 20 Gbps is
 *    unsupported, so the only difference between USB3 and USB3_DP is DP AUX.
 *    Its crossbar protocol is therefore 0x10/0x11, not 0x0a/0x0b -- which is
 *    why the boot USB3 port reads back as "USB3_DP_SWAPPED".
 *  - MODE_DP's swapped variant does NOT set dp_both_pma and uses UNK008
 *    rather than UNK100 (atc.c:774-781): a flipped 4-lane DP link runs
 *    through a single PMA.
 */
typedef struct {
    uint8_t crossbar_protocol;
    uint16_t crossbar_dp_single_pma;
    bool crossbar_dp_both_pma;
    uint8_t lane_mode[2]; /* ntasi_atcphy_lane_mode_t */
    bool dp_lane[2];
    bool set_swap; /* ATCPHY_MISC_LANE_SWAP */
    bool enable_dp_aux;
    ntasi_atcphy_pipe_state_t pipe_state;
} ntasi_atcphy_mode_config_t;

/* Returns NULL for an invalid mode. */
const ntasi_atcphy_mode_config_t *ntasi_atcphy_mode_config(ntasi_atcphy_mode_t mode,
                                                           bool swapped);

const char *ntasi_atcphy_mode_name(ntasi_atcphy_mode_t mode);

/*
 * How many DP lanes a mode carries, in DisplayPort's sense (an ATCPHY "lane"
 * is an RX+TX pair; DP counts differential pairs). atcphy_dpphy_validate,
 * atc.c:1872-1895: USB3_DP -> 2, DP -> 4, everything else -> 0.
 */
uint8_t ntasi_atcphy_mode_dp_lanes(ntasi_atcphy_mode_t mode);

/* ------------------------------------------------------------------ */
/* 3. The transition gate                                              */
/* ------------------------------------------------------------------ */

/*
 * What a caller must have arranged before a given target mode may be applied.
 * This is the safety split described at the top of the file.
 */
typedef enum {
    /* Never touches PIPEHANDLER_MUX_CTRL. Safe while DWC3/xHCI is live on
     * this port, because from DWC3's side nothing about the SuperSpeed PIPE
     * interface changes. OFF, USB2, DP, TBT. */
    NTASI_ATCPHY_TRANSITION_PIPE_FREE = 0,
    /* Reprograms the PIPE mux to the USB3 backend. Requires the USB owner to
     * have torn DWC3 down and to bring it back up in the dwc3-apple.c:18-68
     * order afterwards. USB3, USB3_DP. */
    NTASI_ATCPHY_TRANSITION_NEEDS_USB_QUIESCE,
    /* Requires a working ACIO/NHI router before the PIPE may be committed.
     * USB4. Upstream leaves the USB4 PIPE backend unimplemented outright
     * (atc.c:1133-1136 warns and falls back to DUMMY). */
    NTASI_ATCPHY_TRANSITION_NEEDS_ROUTED_STACK,
    NTASI_ATCPHY_TRANSITION_INVALID,
} ntasi_atcphy_transition_class_t;

ntasi_atcphy_transition_class_t ntasi_atcphy_transition_class(ntasi_atcphy_mode_t mode);

/*
 * True iff the mode can be reached at runtime by AppleTypeC.sys acting alone,
 * i.e. its class is PIPE_FREE. This is the predicate the port manager uses;
 * anything else must be brokered with the USB owner (task #17) first.
 */
bool ntasi_atcphy_mode_is_self_serviceable(ntasi_atcphy_mode_t mode);

/* ------------------------------------------------------------------ */
/* 4. PIPEHANDLER: reading back what the boot chain left                */
/* ------------------------------------------------------------------ */

/* atc.c:427-462. */
#define NTASI_PIPEHANDLER_OVERRIDE              0x00u
#define NTASI_PIPEHANDLER_OVERRIDE_RXVALID      (1u << 0)
#define NTASI_PIPEHANDLER_OVERRIDE_RXDETECT     (1u << 2)
#define NTASI_PIPEHANDLER_OVERRIDE_VALUES       0x04u
#define NTASI_PIPEHANDLER_MUX_CTRL              0x0cu
#define NTASI_PIPEHANDLER_MUX_CTRL_DATA_MASK    0x07u  /* GENMASK(2,0) */
#define NTASI_PIPEHANDLER_MUX_CTRL_CLK_SHIFT    3u     /* GENMASK(5,3) */
#define NTASI_PIPEHANDLER_MUX_CTRL_CLK_MASK     0x38u
#define NTASI_PIPEHANDLER_LOCK_REQ              0x10u
#define NTASI_PIPEHANDLER_LOCK_ACK              0x14u
#define NTASI_PIPEHANDLER_LOCK_EN               (1u << 0)
#define NTASI_PIPEHANDLER_AON_GEN               0x1cu
#define NTASI_PIPEHANDLER_AON_DWC3_RESET_N      (1u << 0)
#define NTASI_PIPEHANDLER_AON_DWC3_FORCE_CLAMP  (1u << 4)
#define NTASI_PIPEHANDLER_NONSELECTED_OVERRIDE  0x20u
#define NTASI_PIPEHANDLER_LOCK_ACK_TIMEOUT_US   1000u

#define NTASI_PIPEHANDLER_CLK_OFF   0u
#define NTASI_PIPEHANDLER_CLK_USB3  1u
#define NTASI_PIPEHANDLER_CLK_USB4  2u
#define NTASI_PIPEHANDLER_CLK_DUMMY 4u
#define NTASI_PIPEHANDLER_DATA_USB3  0u
#define NTASI_PIPEHANDLER_DATA_USB4  1u
#define NTASI_PIPEHANDLER_DATA_DUMMY 2u

typedef enum {
    NTASI_ATCPHY_PIPE_BACKEND_USB3 = 0,
    NTASI_ATCPHY_PIPE_BACKEND_USB4,
    NTASI_ATCPHY_PIPE_BACKEND_DUMMY,
    NTASI_ATCPHY_PIPE_BACKEND_CLK_OFF,
    NTASI_ATCPHY_PIPE_BACKEND_INCONSISTENT,
} ntasi_atcphy_pipe_backend_t;

ntasi_atcphy_pipe_backend_t ntasi_atcphy_pipe_mux_decode(uint32_t mux_ctrl);
uint32_t ntasi_atcphy_pipe_mux_encode(ntasi_atcphy_pipe_backend_t backend);
const char *ntasi_atcphy_pipe_backend_name(ntasi_atcphy_pipe_backend_t backend);

/*
 * Whole-register MUX_CTRL values, pinned as worked vectors so a refactor
 * cannot silently change the encoding out from under the anti-regression
 * check. All three appear literally in
 * mu/.../AppleUsbTypeCBringupDxe/AppleUsbTypeCBringupDxe.c.
 *
 * MEASURED (this project): Mu logs "port 2 USB3 PIPE switch Success (MUX_CTRL
 * now 0x8)". 0x8 = CLK 1 (USB3) | DATA 0 (USB3).
 */
#define NTASI_PIPEHANDLER_MUX_DUMMY 0x22u /* CLK 4 | DATA 2 -- the parked state */
#define NTASI_PIPEHANDLER_MUX_USB3  0x08u /* CLK 1 | DATA 0 -- MEASURED on port 2 */
#define NTASI_PIPEHANDLER_MUX_USB4  0x11u /* CLK 2 | DATA 1 -- routed, task #17  */

/*
 * COLLISION WARNING, and the reason both constants are spelled out above.
 *
 * NTASI_PIPEHANDLER_MUX_USB4 == 0x11 and
 * NTASI_ACIOPHY_PROTO_USB3_DP_SWAPPED == 0x11 are the same number in two
 * different registers meaning opposite things: 0x11 in PIPEHANDLER+0x0c is a
 * committed USB4 tunnel, 0x11 in CORE+0x4c is a flipped USB3 cable. Mu's two
 * finishers whitelist {0x10,0x11} on the crossbar and {0x00,0x01} on the
 * crossbar respectively, and separately verify MUX_CTRL. Never compare a
 * value from one register against a constant named for the other.
 */

/*
 * m1n1's proxy P_ATCPHY_GET_REG_BASE (0x1503) numbers the blocks differently
 * from this file's ntasi_atcphy_block_t: 0=usb2phy, 1=core, 2=pipehandler,
 * 3=axi2af, 4=lpdptx (m1n1/src/proxy.h). auroradbg speaks that numbering
 * (auroradbg/src/auroradbg/usb_handoff.py). Convert rather than assume.
 * Returns -1 for a block m1n1's proxy does not expose (XBAR).
 */
int ntasi_atcphy_block_to_m1n1_proxy(ntasi_atcphy_block_t block);
int ntasi_atcphy_block_from_m1n1_proxy(uint32_t proxy_block);

/* ------------------------------------------------------------------ */
/* 5. The T602x display crossbar                                       */
/* ------------------------------------------------------------------ */

/*
 * Register model of the per-PHY display crossbar (DT compatible
 * "apple,t6020-display-crossbar", mux@<phy_base+0x4c000>,
 * t602x-dieX.dtsi:480-486), transcribed from
 * drivers/mux/apple-display-crossbar.c @ 030248d39b40.
 *
 * This is what routes a display pipeline ("dispext") into an ATC PHY's DP
 * lanes. It is a *different* register block from the in-PHY ACIOPHY_CROSSBAR
 * of section 2, which selects the lane protocol. Both are needed for DP out:
 * ACIOPHY_CROSSBAR says "these lanes carry DP", the display crossbar says
 * "and the pixels come from dispext N".
 *
 * T602x uses a register layout of its own, distinct from t8103/t8112/t6000,
 * with its own .set op (apple-display-crossbar.c:121-222) and NO UNK_TUNABLE
 * write (:389-393).
 */
#define NTASI_DPXBAR_T602X_FIFO_WR_DPTX_CLK_EN 0x000u
#define NTASI_DPXBAR_T602X_FIFO_WR_N_CLK_EN    0x004u
#define NTASI_DPXBAR_T602X_FIFO_WR_UNK_EN      0x008u
#define NTASI_DPXBAR_T602X_REG_00C             0x00cu
#define NTASI_DPXBAR_T602X_REG_014             0x014u
#define NTASI_DPXBAR_T602X_REG_018             0x018u
#define NTASI_DPXBAR_T602X_REG_01C             0x01cu
#define NTASI_DPXBAR_FIFO_RD_PCLK1_EN          0x020u /* shared constant, see note */
#define NTASI_DPXBAR_T602X_FIFO_RD_PCLK2_EN    0x024u
#define NTASI_DPXBAR_T602X_FIFO_RD_N_CLK_EN    0x028u
#define NTASI_DPXBAR_T602X_FIFO_RD_UNK_EN      0x02cu
#define NTASI_DPXBAR_T602X_REG_030             0x030u
#define NTASI_DPXBAR_T602X_REG_034             0x034u
#define NTASI_DPXBAR_T602X_REG_804_STAT        0x804u
#define NTASI_DPXBAR_T602X_REG_810_STAT        0x810u
#define NTASI_DPXBAR_T602X_REG_81C_STAT        0x81cu

/* Mux indices, apple-display-crossbar.c MUX_DPPHY/DPIN0/DPIN1. Only DPPHY
 * matters for us: it is the one dcpext binds via mux-controls = <&atcphyN_xbar 0>
 * (t600x-j314-j316.dtsi:106-108). */
#define NTASI_DPXBAR_MUX_DPPHY 0u
#define NTASI_DPXBAR_MUX_DPIN0 1u
#define NTASI_DPXBAR_MUX_DPIN1 2u
#define NTASI_DPXBAR_MUX_COUNT 3u

/* T6020 exposes 9 selectable upstream-facing states (apple_dpxbar_hw_t6020
 * .n_ufp = 9, apple-display-crossbar.c:426-429), plus "disconnected". */
#define NTASI_DPXBAR_STATE_COUNT      9
#define NTASI_DPXBAR_STATE_DISCONNECT (-1)

/*
 * DERIVED, not measured: upstream logs the selected state as
 * "dispext%u,%u" with (state >> 1, state & 1) (apple-display-crossbar.c:214-216),
 * so state = dispext_index * 2 + sub_index. dcpext0 carries
 * apple,dcp-index = <1> (t602x-dieX.dtsi:85) and is wired with
 * mux-index = <0> (t600x-j314-j316.dtsi:108), i.e. dispext0 sub 0.
 * A second head on dcpext1 would therefore be state 2. That last step is a
 * hypothesis; nothing in any tree on this host wires dcpext1 on a laptop.
 */
#define NTASI_DPXBAR_STATE_DISPEXT0_A 0
#define NTASI_DPXBAR_STATE_DISPEXT0_B 1
#define NTASI_DPXBAR_STATE_DISPEXT1_A 2 /* HYPOTHESIS -- see comment */
#define NTASI_DPXBAR_STATE_DISPEXT1_B 3 /* HYPOTHESIS -- see comment */

int ntasi_dpxbar_state_for_dispext(uint8_t dispext_index, uint8_t sub_index);
bool ntasi_dpxbar_state_valid(int state);

/* ------------------------------------------------------------------ */
/* 6. DisplayPort link rates                                           */
/* ------------------------------------------------------------------ */

typedef enum {
    NTASI_ATCPHY_DP_RATE_RBR = 0,
    NTASI_ATCPHY_DP_RATE_HBR,
    NTASI_ATCPHY_DP_RATE_HBR2,
    NTASI_ATCPHY_DP_RATE_HBR3,
    NTASI_ATCPHY_DP_RATE_COUNT,
} ntasi_atcphy_dp_rate_t;

/* DPCD link-bandwidth wire codes (fixed by the DisplayPort specification) and
 * the kHz values atcphy_dpphy_configure accepts (atc.c:1908-1930). This PHY
 * has no UHBR; HBR3 is the ceiling -- dp_lr_config[] has no entry above it
 * (atc.c:787-832). */
#define NTASI_ATCPHY_DP_WIRE_RBR  0x06u
#define NTASI_ATCPHY_DP_WIRE_HBR  0x0au
#define NTASI_ATCPHY_DP_WIRE_HBR2 0x14u
#define NTASI_ATCPHY_DP_WIRE_HBR3 0x1eu

int ntasi_atcphy_dp_rate_from_wire(uint32_t wire_code);  /* -1 if unknown */
int ntasi_atcphy_dp_rate_from_khz(uint32_t khz);         /* -1 if unknown */
uint32_t ntasi_atcphy_dp_rate_to_wire(ntasi_atcphy_dp_rate_t rate);
uint32_t ntasi_atcphy_dp_rate_khz(ntasi_atcphy_dp_rate_t rate);

/*
 * Maximum pixel clock a (rate, lane count) pair can carry at 8bpc RGB with
 * 8b/10b channel coding, in kHz. DERIVED arithmetic, shown so a reviewer can
 * check it: usable bits/s = lanes * rate_khz * 1000 * 8 / 10; a 24bpp pixel
 * needs 24 bits; so max_pixel_khz = lanes * rate_khz * 8 / (10 * 24) * 1000
 * = lanes * rate_khz / 30 * 1000. Returns 0 for an invalid pair.
 *
 * This is a *ceiling* used to reject modes that obviously cannot fit. It does
 * not model blanking overhead, DSC, or FEC, so it is deliberately optimistic
 * and must not be the only gate on a real mode list.
 */
uint32_t ntasi_atcphy_dp_max_pixel_khz(ntasi_atcphy_dp_rate_t rate, uint8_t lanes);

/*
 * AUSPLL frequency-descriptor configuration per link rate, dp_lr_config[]
 * (atc.c:787-832). Field names come from XNU debug strings per atc.c's own
 * file comment; their meaning beyond "PLL tuning knob" is not understood by
 * upstream either, and is not claimed here.
 */
typedef struct {
    uint16_t freqinit_count_target;
    uint16_t fbdivn_frac_den;
    uint16_t fbdivn_frac_num;
    uint8_t pclk_div_sel;
    uint8_t lfclk_ctrl;
    uint8_t vclk_op_divn;
    bool plla_clkout_vreg_bypass;
    bool txa_ldoclk_bypass;
    bool txa_div2_en;
} ntasi_atcphy_dp_lr_config_t;

const ntasi_atcphy_dp_lr_config_t *ntasi_atcphy_dp_lr_config(ntasi_atcphy_dp_rate_t rate);

/*
 * NAMED GAP, do not remove without replacing the thing it names.
 *
 * atcphy_dp_configure_lane() (atc.c:1283-1494) is ~210 lines of per-lane
 * analog calibration -- LDO clock enables, an impedance calibration code read
 * out of AUS_UNK_A20[23:20] and expanded to a thermometer code, VREF/DTVREG
 * bring-up, and the RX-slice-as-DP-TX repurposing at TJ_CFG_RX_TXMODE. It runs
 * once per DP lane on every link-rate change. It is NOT ported, here or in
 * m1n1 (m1n1/docs/j414s-atcphy.md sec 7).
 *
 * Consequence, stated plainly: a DP link brought up by the AUSPLL programming
 * alone is not expected to train. Everything in this file above the link-rate
 * table is still required and still correct; this is the last mile, and it
 * needs either a port of that sequence or a live PHY to trace.
 */
#define NTASI_ATCPHY_DP_TRAINING_UNPORTED 1

/* ------------------------------------------------------------------ */
/* 7. Op-lists                                                         */
/* ------------------------------------------------------------------ */

/*
 * Register sequences are expressed as data, not as code that touches MMIO, so
 * that they can be exercised and diffed on a host with no hardware. The KMDF
 * layer walks an op list with real read32/write32/KeStallExecutionProcessor.
 * This mirrors the shape m1n1 already uses (m1n1/src/atcphy_core.h sec on
 * atcphy_seq_*), deliberately, so the two can be compared op-for-op.
 */
typedef enum {
    NTASI_ATCPHY_OP_READ = 0,   /* read and discard (ordering / posted-write flush) */
    NTASI_ATCPHY_OP_WRITE,      /* write `value` */
    NTASI_ATCPHY_OP_SET,        /* read-modify-write: |= value */
    NTASI_ATCPHY_OP_CLEAR,      /* read-modify-write: &= ~value */
    NTASI_ATCPHY_OP_MASK,       /* read-modify-write: (old & ~mask) | value */
    NTASI_ATCPHY_OP_DELAY,      /* stall `value` microseconds */
    NTASI_ATCPHY_OP_POLL_SET,   /* wait until (read & mask) == mask */
    NTASI_ATCPHY_OP_POLL_CLEAR, /* wait until (read & mask) == 0 */
} ntasi_atcphy_op_kind_t;

typedef struct {
    uint8_t kind;   /* ntasi_atcphy_op_kind_t */
    uint8_t block;  /* ntasi_atcphy_block_t */
    uint32_t offset;
    uint32_t mask;
    uint32_t value;
    uint32_t timeout_us; /* POLL_* only; 0 elsewhere */
} ntasi_atcphy_op_t;

/*
 * Build the ACIOPHY lane/crossbar programming for (mode, swapped).
 * atcphy_configure_lanes(), atc.c:1163-1213, in its exact order:
 *   LANE_MODE -> CROSSBAR protocol -> ATCPHY_MISC lane swap ->
 *   CROSSBAR DP_SINGLE_PMA -> CROSSBAR DP_BOTH_PMA -> per-lane PMAFSM handover.
 * Ordering is load-bearing and is asserted by the host tests.
 *
 * Returns the number of ops written, or 0 if `out_max` is too small or the
 * mode is invalid.
 */
#define NTASI_ATCPHY_LANE_CONFIG_MAX_OPS 16u
size_t ntasi_atcphy_build_lane_config_ops(ntasi_atcphy_mode_t mode, bool swapped,
                                          ntasi_atcphy_op_t *out, size_t out_max);

/*
 * Build the display-crossbar enable sequence for one dispext state, and the
 * matching teardown. Transcribed from apple_dpxbar_set_t602x
 * (apple-display-crossbar.c:121-222).
 *
 * Faithfully reproduced quirks, all flagged rather than tidied:
 *   - T602X_REG_030 is only ever SET, with `state << 20` then `state << 8`,
 *     and never cleared (:187-188). A second, different state would therefore
 *     OR into it. Upstream does not clear it either; we do not invent a clear.
 *   - The teardown path writes NTASI_DPXBAR_FIFO_RD_PCLK1_EN (0x020), a
 *     constant from the *non*-T602x register block (:181). Reproduced as-is.
 */
#define NTASI_DPXBAR_ENABLE_MAX_OPS   16u
#define NTASI_DPXBAR_DISABLE_MAX_OPS  12u
size_t ntasi_dpxbar_build_enable_ops(int state, ntasi_atcphy_op_t *out, size_t out_max);
size_t ntasi_dpxbar_build_disable_ops(int prev_state, ntasi_atcphy_op_t *out,
                                      size_t out_max);

/*
 * Build the AUSPLL link-rate programming for `rate`. This is
 * atcphy_dp_configure()'s steps 3-10 and 15 (atc.c:1539-1580, 1609-1610); the
 * two APB command handshakes and the lock poll are separate because they need
 * a read-modify-poll the op list cannot express, and per-lane calibration is
 * NTASI_ATCPHY_DP_TRAINING_UNPORTED.
 *
 * Returns op count, or 0 for an invalid rate / insufficient space.
 */
#define NTASI_ATCPHY_DP_RATE_MAX_OPS 24u
size_t ntasi_atcphy_build_dp_rate_ops(ntasi_atcphy_dp_rate_t rate,
                                      ntasi_atcphy_op_t *out, size_t out_max);

/*
 * Cross-check marker: every table in this file that also exists in
 * m1n1/src/atcphy_core.h was compared against it during authoring. Where they
 * disagreed the disagreement is recorded in the report rather than silently
 * resolved. As of this revision there were none.
 */
#define NTASI_ATCPHY_M1N1_CROSSCHECK 1

#endif /* NTASI_APPLE_TYPEC_PHY_CORE_H */
