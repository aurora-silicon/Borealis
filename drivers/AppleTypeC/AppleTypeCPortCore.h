/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TYPEC_PORT_CORE_H
#define NTASI_APPLE_TYPEC_PORT_CORE_H

/*
 * The Type-C port manager: CD3217 (TI TPS6598x / Apple CD321x) connection
 * decoding, alt-mode -> ATCPHY mode policy, and the per-port state machine.
 *
 * Host-testable: no MMIO, no I2C, no WDK. Everything here is a pure function
 * of bytes read from the PD controller plus what the boot chain left in the
 * PHY. AppleTypeC.c is the only file that touches hardware.
 *
 * WHY THIS FILE EXISTS SEPARATELY FROM AppleTypeCCore.h
 * -----------------------------------------------------
 * AppleTypeCCore.{c,h} is the *chip* seam -- the register addresses and the
 * 4CC command codec, ported from m1n1's tps6598x.c with its provenance
 * intact. This file is the *policy* seam. Keeping them apart means the policy
 * can be rewritten (it is this project's own judgement) without disturbing a
 * transcription whose value is that it is faithful.
 *
 * PROVENANCE OF THE REGISTER FACTS
 * --------------------------------
 * Bit positions are from the Linux tipd driver
 * (drivers/usb/typec/tipd/tps6598x.h and core.c) at linux-asahi 030248d39b40,
 * cross-checked against m1n1/src/tps6598x.h in this repository. Both are
 * cited per fact. The two Apple-specific DATA_STATUS bits this file cares
 * most about --
 *
 *     CD321X_DATA_STATUS_HPD_IRQ    BIT(14)   tps6598x.h:201
 *     CD321X_DATA_STATUS_HPD_LEVEL  BIT(15)   tps6598x.h:202
 *
 * -- are decoded by Linux only for ftrace (trace.h:231-232) and consumed by
 * nothing. They are the DisplayPort hot-plug signal for a Type-C DP sink on
 * this machine, and this driver does consume them. That is a deliberate
 * divergence from upstream, recorded here so nobody "fixes" it back.
 */

#include <stdbool.h>
#include <stdint.h>

#include "AppleTypeCCore.h"
#include "AppleTypeCPhyCore.h"

/* ------------------------------------------------------------------ */
/* 1. Registers the chip seam does not already name                    */
/* ------------------------------------------------------------------ */

/* Offsets, tipd core.c:29-54. AppleTypeCCore.h already defines MODE, CMD1,
 * DATA1, INT_EVENT1/MASK1/CLEAR1, STATUS, POWER_STATE, USB4_STATUS,
 * DP_SID_STATUS, INTEL_VID_STATUS and DATA_STATUS. These are the rest. */
#define NTASI_TPS_REG_VID             0x00u /* core.c:30, must read non-zero  */
#define NTASI_TPS_REG_VERSION         0x0fu /* core.c:34                      */
#define NTASI_TPS_REG_INT_EVENT2      0x15u /* core.c:36, not used by CD321x  */
#define NTASI_TPS_REG_SYSTEM_CONF     0x28u /* core.c:44, PortInfo            */
#define NTASI_TPS_REG_POWER_STATUS    0x3fu /* core.c:47, 16-bit              */
#define NTASI_TPS_REG_RX_IDENTITY_SOP 0x48u /* core.c:49                      */

/* Block-read lengths for the modal status registers, from the __packed
 * structs at core.c:96-118. Getting these wrong is a silent short read. */
#define NTASI_TPS_LEN_USB4_STATUS       9u  /* core.c:96-100  */
#define NTASI_TPS_LEN_DP_SID_STATUS    17u  /* core.c:103-109 */
#define NTASI_TPS_LEN_INTEL_VID_STATUS 11u  /* core.c:112-118 */
#define NTASI_TPS_LEN_STATUS            8u  /* read as a block, low 4 used    */
#define NTASI_TPS_LEN_INT_EVENT         8u  /* CD321x reads INT_EVENT1 as u64 */

/* --- STATUS (0x1a) ------------------------------------------------- */
/* PLUG_PRESENT/UPSIDE_DOWN/PORTROLE/DATAROLE are in AppleTypeCCore.h. */
#define NTASI_TPS_STATUS_CONN_STATE_SHIFT 1u  /* GENMASK(3,1)  tps6598x.h:33 */
#define NTASI_TPS_STATUS_CONN_STATE_MASK  0x0eu
#define NTASI_TPS_STATUS_VCONN            (1u << 7)  /* tps6598x.h:25 */
#define NTASI_TPS_STATUS_OVERCURRENT      (1u << 16) /* tps6598x.h:27 */
#define NTASI_TPS_STATUS_POWER_SOURCE_SHIFT 18u      /* GENMASK(19,18) :43 */
#define NTASI_TPS_STATUS_POWER_SOURCE_MASK  0x000c0000u
#define NTASI_TPS_STATUS_VBUS_SHIFT       20u        /* GENMASK(21,20) :45 */
#define NTASI_TPS_STATUS_VBUS_MASK        0x00300000u
#define NTASI_TPS_STATUS_USB_HOST_SHIFT   22u        /* GENMASK(23,22) :47 */
#define NTASI_TPS_STATUS_USB_HOST_MASK    0x00c00000u
#define NTASI_TPS_STATUS_BIST             (1u << 27) /* tps6598x.h:29 */

/* Connection-state values, tps6598x.h:52-59. */
#define NTASI_TPS_CONN_STATE_NO_CONN        0u
#define NTASI_TPS_CONN_STATE_DISABLED       1u
#define NTASI_TPS_CONN_STATE_AUDIO_ACCESSORY 2u
#define NTASI_TPS_CONN_STATE_DEBUG_ACCESSORY 3u
#define NTASI_TPS_CONN_STATE_NO_CONN_R_A    4u
#define NTASI_TPS_CONN_STATE_RESERVED       5u
#define NTASI_TPS_CONN_STATE_CONN_NO_R_A    6u
#define NTASI_TPS_CONN_STATE_CONN_WITH_R_A  7u

/* VBUS status values, tps6598x.h:71-74. */
#define NTASI_TPS_VBUS_VSAFE0V 0u
#define NTASI_TPS_VBUS_VSAFE5V 1u
#define NTASI_TPS_VBUS_PD      2u
#define NTASI_TPS_VBUS_FAULT   3u

/* --- DATA_STATUS (0x5f) -------------------------------------------- */
/* DATA_CONNECTION/ACTIVE_CABLE/USB2/USB3/USB3_GEN2/DP/DP_PIN/TBT/
 * ACTIVE_LINK_TRAINING/USB4 are in AppleTypeCCore.h. These are the rest. */
#define NTASI_TPS_DATA_UPSIDE_DOWN    (1u << 1)  /* tps6598x.h:185 */
#define NTASI_TPS_DATA_USB_DEVICE_ROLE (1u << 7) /* tps6598x.h:190, 1 => device */
#define NTASI_TPS_DATA_DP_SINK        (1u << 9)  /* tps6598x.h:192 */
#define NTASI_TPS_DATA_HPD_IRQ        (1u << 14) /* tps6598x.h:201, Apple-only */
#define NTASI_TPS_DATA_HPD_LEVEL      (1u << 15) /* tps6598x.h:202, Apple-only */
#define NTASI_TPS_DATA_TBT_TYPE       (1u << 17) /* tps6598x.h:194 */
#define NTASI_TPS_DATA_OPTICAL_CABLE  (1u << 18) /* tps6598x.h:195 */
#define NTASI_TPS_DATA_POWER_MISMATCH (1u << 24) /* tps6598x.h:198 */
#define NTASI_TPS_DATA_TBT_SPEED_SHIFT 25u       /* GENMASK(27,25) :208 */
#define NTASI_TPS_DATA_TBT_SPEED_MASK 0x0e000000u
#define NTASI_TPS_DATA_TBT_GEN_SHIFT  28u        /* GENMASK(29,28) :211 */
#define NTASI_TPS_DATA_TBT_GEN_MASK   0x30000000u

/* --- POWER_STATUS (0x3f, 16-bit) ----------------------------------- */
#define NTASI_TPS_POWER_STATUS_CONNECTION  (1u << 0) /* tps6598x.h:146 */
#define NTASI_TPS_POWER_STATUS_SINK        (1u << 1) /* tps6598x.h:147, 1 => sink */
#define NTASI_TPS_POWER_STATUS_OPMODE_SHIFT 2u       /* GENMASK(3,2) :150 */
#define NTASI_TPS_POWER_STATUS_OPMODE_MASK 0x000cu
#define NTASI_TPS_PWR_OPMODE_USB 0u
#define NTASI_TPS_PWR_OPMODE_1A5 1u
#define NTASI_TPS_PWR_OPMODE_3A0 2u
#define NTASI_TPS_PWR_OPMODE_PD  3u

/* --- Apple CD321x interrupt bits (INT_EVENT1 / MASK1 / CLEAR1) ------ */
/*
 * tps6598x.h:133-137. These are NOT the TI positions; a CD321x moves them.
 * The mask CD321x actually unmasks is POWER|DATA|PLUG = 0x602 (core.c:1969-1971);
 * STATUS_UPDATE BIT(8) is defined but deliberately never unmasked because
 * STATUS is re-read unconditionally on every interrupt (core.c:896).
 */
#define NTASI_APPLE_CD_INT_PLUG_EVENT         (1u << 1)
#define NTASI_APPLE_CD_INT_STATUS_UPDATE      (1u << 8)
#define NTASI_APPLE_CD_INT_POWER_STATUS_UPDATE (1u << 9)
#define NTASI_APPLE_CD_INT_DATA_STATUS_UPDATE (1u << 10)
#define NTASI_APPLE_CD_INT_UNMASK                                             \
    (NTASI_APPLE_CD_INT_PLUG_EVENT | NTASI_APPLE_CD_INT_POWER_STATUS_UPDATE | \
     NTASI_APPLE_CD_INT_DATA_STATUS_UPDATE)

/* System power state 4CC argument, tps6598x.h:140; issued via "SSPS". */
#define NTASI_TPS_SYSTEM_POWER_STATE_S0 0x00u

/* Enter_USB Data Object USB mode field, include/linux/usb/pd.h:498-502.
 * Carried in USB4_STATUS.eudo and decoded when the transport is USB4. */
#define NTASI_EUDO_USB_MODE_SHIFT 28u /* GENMASK(30,28) */
#define NTASI_EUDO_USB_MODE_MASK  0x70000000u
#define NTASI_EUDO_USB_MODE_USB2  0u
#define NTASI_EUDO_USB_MODE_USB3  1u
#define NTASI_EUDO_USB_MODE_USB4  2u

/* ------------------------------------------------------------------ */
/* 2. Port topology                                                    */
/* ------------------------------------------------------------------ */

/*
 * J414s. The ATC port index is simultaneously the ATCPHY instance, the dwc3
 * instance, and the HPM instance -- the device tree keeps all three in
 * lockstep (t600x-j314-j316.dtsi:144-240 and :511-572).
 *
 * MEASURED (m1n1/src/usb.c:660-667, 2026-07-29): on J414sAP port 2 is HPM
 * I2C address 0x3b. m1n1 refuses to drive the bus if the ADT-decoded address
 * contradicts that anchor. The other two addresses are from the Asahi DT.
 *
 * hpm5 @ 0x3a is the MagSafe port (t600x-j314-j316.dtsi:240-247). It has no
 * connector graph, no ATCPHY and no dwc3: it is charge-only, and this driver
 * deliberately does not manage it. Naming it here stops a future reader from
 * "discovering" a fourth Type-C port that does not exist.
 */
#define NTASI_TYPEC_HPM_ADDR_PORT0   0x38u /* left-back  ("USB-C Left Rear")  */
#define NTASI_TYPEC_HPM_ADDR_PORT1   0x3fu /* left-front, the boot receptacle */
#define NTASI_TYPEC_HPM_ADDR_PORT2   0x3bu /* right      -- MEASURED          */
#define NTASI_TYPEC_HPM_ADDR_MAGSAFE 0x3au /* not managed                     */

typedef enum {
    NTASI_TYPEC_LOCATION_LEFT_BACK = 0,
    NTASI_TYPEC_LOCATION_LEFT_FRONT,
    NTASI_TYPEC_LOCATION_RIGHT,
} ntasi_typec_location_t;

/* Returns the anchored HPM I2C address for a port, or 0 if out of range. */
uint8_t ntasi_typec_port_hpm_addr(uint8_t port);
const char *ntasi_typec_port_location_name(uint8_t port);

/*
 * All four HPMs share one interrupt line: pinctrl_ap pin 44 on J414s/J416s
 * (t602x-j414-j416.dtsi:42-55 overrides the j314/j316 value of 174),
 * IRQ_TYPE_LEVEL_LOW. A shared, level-low line means the ISR must not claim
 * it unless this controller's own INT_EVENT1 is non-zero -- exactly what
 * Linux does with IRQF_SHARED and an IRQ_NONE return (core.c:891-892).
 */
#define NTASI_TYPEC_HPM_SHARED_GPIO_PIN 44u

/* ------------------------------------------------------------------ */
/* 3. The decoded contract                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    /* Raw, kept so diagnostics can print exactly what was decided on. */
    uint32_t status;
    uint32_t data_status;
    uint16_t power_status;

    bool plug_present;
    bool flipped;   /* STATUS bit 4 -- the ONLY orientation source on this
                     * platform; DATA_STATUS bit 1 exists but Linux ignores it
                     * and so do we (tps6598x.h:185 vs :19). */
    bool source;    /* power role  */
    bool dfp;       /* data role   */
    bool vconn;
    uint8_t conn_state;
    uint8_t vbus_status;
    uint8_t pwr_opmode;

    bool data_connection;
    bool usb2;
    bool usb3;
    bool usb3_gen2;
    bool usb_device_role;
    bool active_cable;

    bool dp;
    bool dp_sink;
    int dp_pin;          /* ntasi_dp_pin_assignment_t, or -1 */
    bool hpd_level;
    bool hpd_irq;

    bool tbt;
    bool usb4;
    bool active_link_training;

    ntasi_typec_transport_t transport;
} ntasi_typec_contract_t;

/*
 * Decode one coherent (STATUS, DATA_STATUS, POWER_STATUS) sample. Returns 0
 * on success, -1 if `out` is NULL. A contract that is merely "nothing
 * attached" is a successful decode with plug_present false -- absence is not
 * an error.
 *
 * The three registers must come from ONE interrupt service pass. Linux mixes
 * a live read of data_status with a snapshotted copy in one place
 * (core.c:762 vs :753) and that inconsistency is a known defect; this API
 * makes the coherent-sample requirement structural instead.
 */
int ntasi_typec_contract_decode(uint32_t status, uint32_t data_status,
                                uint16_t power_status, ntasi_typec_contract_t *out);

/*
 * The direct-USB3 boot contract, the exact gate the boot chain applies
 * (m1n1/src/tps6598x_host_policy.c:132-149, mirrored in
 * auroradbg/src/auroradbg/usb_handoff.py:110-147 and documented in
 * auroradbg/docs/REFERENCE.md's Boot section):
 *
 *   (STATUS & (PLUG_PRESENT|PORTROLE|DATAROLE)) == all three,  i.e. 0x61
 *   DATA_STATUS has DATA_CONNECTION and USB3_CONNECTION
 *   DATA_STATUS has NONE of DP / TBT / USB4
 *
 * There is no direct-USB3 fallback for a USB4 contract; that needs the
 * ACIO/NHI router. Windows re-evaluates this not to arm anything -- Mu
 * already did -- but to confirm that the port it inherited still matches the
 * contract the boot chain armed it under. A mismatch means the cable changed
 * under us and the inherited USB3 link is no longer explicable.
 */
bool ntasi_typec_direct_usb3_contract_ok(const ntasi_typec_contract_t *c);

/* Worked vector from m1n1/tests/usb/test_tps6598x_host_policy.c:140: a real
 * USB4 cable that also asserts USB2 must be rejected by the gate above. */
#define NTASI_TYPEC_USB4_CABLE_REJECT_VECTOR 0x96800013u

/* ------------------------------------------------------------------ */
/* 4. Alt-mode -> PHY mode policy                                      */
/* ------------------------------------------------------------------ */

/*
 * Transcribed from the two-stage upstream policy:
 *   cd321x_typec_update_mode (tipd core.c:646-735) turns the CD3217 contract
 *   into a typec_mux_state, and atcphy_mux_set (atc.c:2089-2156) turns that
 *   into an ATCPHY mode. This function is those two composed, because there
 *   is no typec class in between on Windows.
 *
 * The composition, verbatim in effect:
 *   !DATA_CONNECTION                 -> MODE_OFF        (SAFE state)
 *   DP, pin C or E                   -> MODE_DP         (4 lanes)
 *   DP, pin D                        -> MODE_USB3_DP    (2 lanes + USB3)
 *   DP, pin A / B / F                -> MODE_OFF + error. Upstream produces
 *       these states (core.c:663/666/678) and the PHY rejects them
 *       (atc.c:2129-2133). They are not supported end to end on this silicon.
 *   TBT                              -> MODE_TBT
 *   USB4                             -> eudo USB-mode field: USB2/USB3/USB4
 *   otherwise                        -> MODE_USB3
 */
typedef enum {
    NTASI_TYPEC_SELECT_OK = 0,
    NTASI_TYPEC_SELECT_DISCONNECTED,       /* no plug: park OFF        */
    NTASI_TYPEC_SELECT_SAFE,               /* plug, no data contract   */
    NTASI_TYPEC_SELECT_ERR_DP_PIN,         /* pin A/B/F, unsupported   */
    NTASI_TYPEC_SELECT_ERR_AMBIGUOUS,      /* contradictory modal bits */
    NTASI_TYPEC_SELECT_ERR_EUDO,           /* USB4 with an unknown eudo mode */
    NTASI_TYPEC_SELECT_ERR_ARG,
} ntasi_typec_select_result_t;

typedef struct {
    ntasi_atcphy_mode_t mode;
    bool flipped;
    uint8_t dp_lanes;      /* 0, 2 or 4 */
    bool dp_aux;
    ntasi_atcphy_transition_class_t transition;
} ntasi_typec_phy_request_t;

ntasi_typec_select_result_t ntasi_typec_select_phy(const ntasi_typec_contract_t *c,
                                                   uint32_t usb4_eudo,
                                                   ntasi_typec_phy_request_t *out);

const char *ntasi_typec_select_result_name(ntasi_typec_select_result_t r);

/* ------------------------------------------------------------------ */
/* 5. Per-port state machine                                           */
/* ------------------------------------------------------------------ */

typedef enum {
    /* Nothing known yet; no hardware has been read. */
    NTASI_TYPEC_PORT_INIT = 0,
    /*
     * The boot chain left a live USB3 PIPE on this port. It is LOCKED: this
     * driver will never write the PHY or the PIPE mux for it. On J414s this
     * is how the right-hand port -- the machine's only network -- is
     * protected, structurally rather than by convention.
     */
    NTASI_TYPEC_PORT_INHERITED_USB3,
    /* Nothing attached. PHY parked. */
    NTASI_TYPEC_PORT_DETACHED,
    /* Attached, but no usable data contract (SAFE state / accessory). */
    NTASI_TYPEC_PORT_SAFE,
    /* Attached, USB2-only by contract or by our own refusal to move the PIPE. */
    NTASI_TYPEC_PORT_USB2,
    /* 4-lane DisplayPort alt mode, PHY programmed, crossbar routed. */
    NTASI_TYPEC_PORT_DP,
    /* A contract we recognise but will not act on alone; the owning driver
     * has been told and has not (yet) taken it. */
    NTASI_TYPEC_PORT_DEFERRED,
    /* A contract we cannot act on at all, or a hardware read that failed. */
    NTASI_TYPEC_PORT_REFUSED,
} ntasi_typec_port_phase_t;

typedef enum {
    NTASI_TYPEC_EV_START = 0,        /* driver start, inherited state supplied */
    NTASI_TYPEC_EV_CONTRACT,         /* a fresh coherent contract sample       */
    NTASI_TYPEC_EV_DETACH,           /* plug gone                              */
    NTASI_TYPEC_EV_USB_QUIESCED,     /* the USB owner released the PIPE        */
    NTASI_TYPEC_EV_ROUTED_READY,     /* the ACIO/NHI router is usable          */
    NTASI_TYPEC_EV_ROUTED_GONE,
    NTASI_TYPEC_EV_READ_FAILED,      /* the PD controller could not be read    */
} ntasi_typec_event_t;

/* Actions are emitted as a small ordered list; the KMDF layer executes them
 * in order and stops at the first failure. Nothing here performs I/O. */
typedef enum {
    NTASI_TYPEC_ACT_NONE = 0,
    NTASI_TYPEC_ACT_PHY_OFF,             /* power the ATC PHY down            */
    NTASI_TYPEC_ACT_PHY_APPLY_DP4,       /* 4-lane DP, orientation from plan  */
    NTASI_TYPEC_ACT_PHY_APPLY_USB2,      /* USB2-only park                    */
    NTASI_TYPEC_ACT_XBAR_SELECT,         /* route dispext -> this PHY's DP    */
    NTASI_TYPEC_ACT_XBAR_DISCONNECT,
    NTASI_TYPEC_ACT_DP_ATTACH,           /* tell the display side: sink present */
    NTASI_TYPEC_ACT_DP_DETACH,
    NTASI_TYPEC_ACT_DP_HPD_ASSERT,
    NTASI_TYPEC_ACT_DP_HPD_DEASSERT,
    NTASI_TYPEC_ACT_DP_HPD_IRQ,          /* short pulse: re-read sink DPCD    */
    NTASI_TYPEC_ACT_REQUEST_USB_QUIESCE, /* ask the USB owner to drop the PIPE */
    NTASI_TYPEC_ACT_REQUEST_ROUTED,      /* hand the port to the USB4 owner   */
    NTASI_TYPEC_ACT_ROUTED_ABORT,
    NTASI_TYPEC_ACT_LOG_REFUSAL,
} ntasi_typec_action_t;

#define NTASI_TYPEC_MAX_ACTIONS 6u

typedef enum {
    NTASI_TYPEC_REFUSE_NONE = 0,
    NTASI_TYPEC_REFUSE_PORT_LOCKED,        /* inherited USB3, never touched   */
    NTASI_TYPEC_REFUSE_NEEDS_USB_QUIESCE,  /* USB3 / USB3+DP wants the PIPE   */
    NTASI_TYPEC_REFUSE_NEEDS_ROUTED_STACK, /* USB4 / TBT wants ACIO/NHI       */
    NTASI_TYPEC_REFUSE_DP_PIN_UNSUPPORTED, /* pin A/B/F                       */
    NTASI_TYPEC_REFUSE_AMBIGUOUS_CONTRACT,
    NTASI_TYPEC_REFUSE_PIPE_INCONSISTENT,  /* mux half-switched by someone    */
    NTASI_TYPEC_REFUSE_READ_FAILED,
    NTASI_TYPEC_REFUSE_NOT_A_TYPEC_PORT,
} ntasi_typec_refusal_t;

typedef struct {
    uint8_t port;
    ntasi_typec_port_phase_t phase;
    ntasi_typec_refusal_t refusal;

    /* What the boot chain left, latched at START and never re-derived. */
    ntasi_atcphy_pipe_backend_t inherited_pipe;
    uint8_t inherited_crossbar_protocol;
    bool locked;

    /* Live view. */
    ntasi_typec_contract_t contract;
    bool contract_valid;
    ntasi_typec_phy_request_t phy;
    bool phy_valid;

    /* DP output binding, valid only in phase DP. */
    int xbar_state;      /* NTASI_DPXBAR_STATE_DISCONNECT when unrouted */
    bool dp_attached;
    bool dp_hpd;

    /* Whether the peer stacks have declared themselves usable. */
    bool usb_quiesced;
    bool routed_ready;

    /* Diagnostics. */
    uint32_t contract_events;
    uint32_t refusal_events;
} ntasi_typec_port_t;

/*
 * Initialise a port. `is_typec` is false for the HDMI-only PHY (port 3) and
 * for the MagSafe HPM: those never run this state machine.
 */
void ntasi_typec_port_init(ntasi_typec_port_t *p, uint8_t port, bool is_typec);

/*
 * Latch what the boot chain left. `pipe` comes from decoding
 * PIPEHANDLER+0x0c, `crossbar_protocol` from CORE+0x4c bits[4:0].
 *
 * This is the anti-regression gate and it is intentionally blunt: ANY port
 * whose PIPE mux decodes to USB3 or USB4 becomes locked forever, whatever the
 * PD controller later says. A locked port emits no PHY actions, ever.
 */
void ntasi_typec_port_adopt(ntasi_typec_port_t *p, ntasi_atcphy_pipe_backend_t pipe,
                            uint8_t crossbar_protocol);

typedef struct {
    ntasi_typec_action_t action[NTASI_TYPEC_MAX_ACTIONS];
    uint8_t count;
} ntasi_typec_action_list_t;

/*
 * Advance the state machine. `contract` may be NULL for events that do not
 * carry one. `usb4_eudo` is only consulted when the contract's transport is
 * USB4. Returns 0 on success, -1 on a bad argument.
 *
 * The function is total: every (phase, event) pair has a defined outcome, and
 * unknown combinations resolve to "no action, stay put" rather than
 * undefined behaviour. It performs no I/O and allocates nothing.
 */
int ntasi_typec_port_step(ntasi_typec_port_t *p, ntasi_typec_event_t event,
                          const ntasi_typec_contract_t *contract, uint32_t usb4_eudo,
                          ntasi_typec_action_list_t *out);

const char *ntasi_typec_port_phase_name(ntasi_typec_port_phase_t phase);
const char *ntasi_typec_refusal_name(ntasi_typec_refusal_t r);
const char *ntasi_typec_action_name(ntasi_typec_action_t a);

/* ------------------------------------------------------------------ */
/* 6. The contract with the USB4 owner (task #17)                      */
/* ------------------------------------------------------------------ */

/*
 * A routed mode (TBT / USB4) is a two-party transaction and this is our half
 * of it, mirroring the shape m1n1 already settled on
 * (m1n1/src/atcphy.h:121-128: prepare_routed_mode / commit_routed_pipe /
 * abort_routed_mode).
 *
 *   PREPARE  We program the PHY for the routed mode -- power, tunables, PLLs,
 *            lanes, ACIOPHY_CROSSBAR protocol 0x00 (or 0x01 flipped),
 *            PHY_RESET_N -- and LEAVE THE PIPE MUX ON DUMMY (0x22).
 *            Post-condition, which the router may verify itself:
 *              CORE+0x20000 & 0x18 == 0x18   (APB_RESET_N | PHY_RESET_N)
 *              CORE+0x4c    & 0x1f in {0x00, 0x01}
 *              PIPE+0x0c            == 0x22
 *   COMMIT   Legal ONLY after the router reports its NHI and USB3 tunnel
 *            usable. We move the mux to 0x11 and read it back; a readback
 *            that is not exactly 0x11 is a hard failure.
 *   ABORT    Restore DUMMY and power the PHY down.
 *
 * Two rules that are not negotiable, both learned the hard way in this repo:
 *  1. The routed commit must NOT park DUMMY on refusal. Mu's USB3 finisher
 *     originally did, and it silently reset a correctly-committed 0x11 port
 *     back to USB2.
 *  2. Crossbar protocol {0x10,0x11} means direct USB3, {0x00,0x01} means
 *     routed. POWER_CTRL and MUX_CTRL alone cannot tell them apart -- they are
 *     byte-identical between the two prepares. Always gate on the crossbar.
 */
typedef enum {
    NTASI_TYPEC_ROUTED_IDLE = 0,
    NTASI_TYPEC_ROUTED_PREPARED,
    NTASI_TYPEC_ROUTED_COMMITTED,
    NTASI_TYPEC_ROUTED_FAILED,
} ntasi_typec_routed_phase_t;

typedef struct {
    uint32_t power_ctrl;         /* CORE + 0x20000 */
    uint8_t crossbar_protocol;   /* CORE + 0x4c, bits [4:0] */
    uint32_t mux_ctrl;           /* PIPEHANDLER + 0x0c */
} ntasi_typec_routed_evidence_t;

/* True iff the sample satisfies the PREPARE post-condition above. */
bool ntasi_typec_routed_prepare_ok(const ntasi_typec_routed_evidence_t *e);
/* True iff the sample satisfies the COMMIT post-condition (mux == 0x11 and
 * the crossbar still says routed). */
bool ntasi_typec_routed_commit_ok(const ntasi_typec_routed_evidence_t *e);

/* PIPEHANDLER lock-acknowledge budgets. The routed path really does need a
 * longer one -- Apple's own driver uses 6 ms there against 1 ms for USB3, and
 * Mu reproduces that split. */
#define NTASI_TYPEC_PIPE_LOCK_TIMEOUT_USB3_US   1000u
#define NTASI_TYPEC_PIPE_LOCK_TIMEOUT_ROUTED_US 6000u

#endif /* NTASI_APPLE_TYPEC_PORT_CORE_H */
