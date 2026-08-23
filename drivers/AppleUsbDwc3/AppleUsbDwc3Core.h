/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_USB_DWC3_H
#define NTASI_APPLE_USB_DWC3_H

/*
 * Apple/Synopsys DWC3 dual-role USB controller contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/usb_dwc3.c,
 * usb_dwc3_regs.h, usb.c, kboot_atc.c). m1n1 drives this core in DEVICE mode
 * only (USB2 CDC-ACM proxy); this seam also models the GCTL.PRTCAP role RMW
 * needed for Windows HOST (xHCI) mode, and the Apple-specific pipehandler
 * mux + ATC PHY tunable/fuse codecs. No MMIO/UEFI/WDK deps: pure register
 * offset math and bit-packing, parameterized by the caller, never hardcoded
 * to a specific SoC.
 *
 * See drivers/AppleUsbDwc3/README.md for the full derivation and the worked test
 * cases this file's test suite pins (section 6.2).
 *
 * Deliberately UNKNOWN / not modeled here (see drivers/AppleUsbDwc3/README.md §7):
 *   - HCRST wrapper/ownership sequencing (live hazard, not host-testable).
 *   - T6050 ATC tunable vocabulary (kboot_atc.c has no atc-phy,t6050/t6040
 *     entry; the block-base table below is the pre-t8122 vocabulary only).
 *   - T6050 fuse story (no fuse table entry either).
 *   - Type-C orientation register (not in m1n1 sources).
 *   - dart-usb bypass capability.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --------------------------------------------------------------------- */
/* Register space map (usb_dwc3_regs.h:77-84)                            */
/* --------------------------------------------------------------------- */

#define NTASI_DWC3_XHCI_REGS_START    0x0000u
#define NTASI_DWC3_XHCI_REGS_END      0x7fffu
#define NTASI_DWC3_GLOBALS_REGS_START 0xc100u
#define NTASI_DWC3_GLOBALS_REGS_END   0xc6ffu
#define NTASI_DWC3_DEVICE_REGS_START  0xc700u
#define NTASI_DWC3_DEVICE_REGS_END    0xcbffu
#define NTASI_DWC3_OTG_REGS_START     0xcc00u
#define NTASI_DWC3_OTG_REGS_END       0xccffu

/* --- register offset math (usb_dwc3_regs.h:87-152) --- */
uint32_t ntasi_dwc3_reg_gusb2phycfg(uint32_t n);  /* 0xc200 + 4n  */
uint32_t ntasi_dwc3_reg_gusb3pipectl(uint32_t n); /* 0xc2c0 + 4n  */
uint32_t ntasi_dwc3_reg_gevntadrlo(uint32_t n);   /* 0xc400 + 16n */
uint32_t ntasi_dwc3_reg_gevntadrhi(uint32_t n);   /* 0xc404 + 16n */
uint32_t ntasi_dwc3_reg_gevntsiz(uint32_t n);     /* 0xc408 + 16n */
uint32_t ntasi_dwc3_reg_gevntcount(uint32_t n);   /* 0xc40c + 16n */
uint32_t ntasi_dwc3_reg_depcmdpar2(uint32_t ep);  /* 0xc800 + 16ep (reversed PAR order) */
uint32_t ntasi_dwc3_reg_depcmdpar1(uint32_t ep);  /* 0xc804 + 16ep */
uint32_t ntasi_dwc3_reg_depcmdpar0(uint32_t ep);  /* 0xc808 + 16ep */
uint32_t ntasi_dwc3_reg_depcmd(uint32_t ep);      /* 0xc80c + 16ep */

/* --------------------------------------------------------------------- */
/* Role / identity (usb_dwc3_regs.h:73,165-169; usb_dwc3.c:1103-1106,1186-1187) */
/* --------------------------------------------------------------------- */

enum ntasi_dwc3_prtcap {
    NTASI_DWC3_PRTCAP_HOST = 1,
    NTASI_DWC3_PRTCAP_DEVICE = 2,
    NTASI_DWC3_PRTCAP_OTG = 3,
};

/* Read-modify-write GCTL bits[13:12] to select PRTCAP. */
uint32_t ntasi_dwc3_gctl_set_prtcap(uint32_t gctl, enum ntasi_dwc3_prtcap cap);
enum ntasi_dwc3_prtcap ntasi_dwc3_gctl_get_prtcap(uint32_t gctl);

/* (id & 0xffff0000) == 0x33310000, usb_dwc3.c:1104 */
bool ntasi_dwc3_snpsid_valid(uint32_t snpsid);

/* --------------------------------------------------------------------- */
/* Device config (usb_dwc3_regs.h:204-212; usb_dwc3.c:629-631,1190)      */
/* --------------------------------------------------------------------- */

/* addr<<3, RMW mask 0x3f8 (DWC3_DCFG_DEVADDR_MASK) */
uint32_t ntasi_dwc3_dcfg_set_devaddr(uint32_t dcfg, uint8_t addr);
/* RMW mask 0x7 (DWC3_DCFG_SPEED_MASK); HIGHSPEED = 0 */
uint32_t ntasi_dwc3_dcfg_set_speed(uint32_t dcfg, uint8_t speed);

/* --------------------------------------------------------------------- */
/* Endpoint plumbing                                                     */
/* (usb_dwc3.c:374-377,407-417,440-441; usb_dwc3_regs.h:350,608-616)     */
/* --------------------------------------------------------------------- */

/* phys_ep = (bEndpointAddress << 1) | (bEndpointAddress >> 7), u8 result */
uint8_t ntasi_dwc3_ep_to_num(uint8_t bEndpointAddress);

enum ntasi_dwc3_ep_type {
    NTASI_DWC3_EP_CONTROL = 0,
    NTASI_DWC3_EP_ISOC = 1,
    NTASI_DWC3_EP_BULK = 2,
    NTASI_DWC3_EP_INTR = 3,
};

/*
 * SETEPCONFIG param packing (usb_dwc3.c:411-416):
 *   param0 = EP_TYPE(type)<<1 | MAX_PACKET_SIZE(mps)<<3 | FIFO_NUMBER(ep)<<17
 *            (FIFO term only present when type != CONTROL)
 *   param1 = XFER_COMPLETE_EN(bit8) | XFER_NOT_READY_EN(bit10) | EP_NUMBER(ep)<<25
 * Returns 0 on success. Rejects (returns -1, leaves the outputs untouched)
 * rather than silently truncating: ep > 0x1f (5-bit EP_NUMBER
 * field), mps > 0x7ff (11-bit MAX_PACKET_SIZE field), an unknown ep type, or
 * a NULL output pointer.
 */
int ntasi_dwc3_depcfg_pack(uint8_t ep, enum ntasi_dwc3_ep_type type, uint16_t mps,
                            uint32_t *param0, uint32_t *param1);

/*
 * STARTTRANSFER param split (usb_dwc3.c:440-441): the *high* 32 bits of the
 * TRB IOVA go to par0 (DEPCMDPAR0), the *low* 32 bits go to par1
 * (DEPCMDPAR1) -- this is the reversed-PAR gotcha the offset map encodes.
 * NULL output pointers are silently skipped (no partial-write hazard).
 */
void ntasi_dwc3_starttransfer_params(uint64_t trb_iova, uint32_t *par0_hi, uint32_t *par1_lo);

/*
 * DALEPENA mask builder (usb_dwc3.c:650-655; DWC3_DALEPENA_EP(n) = 1<<n,
 * usb_dwc3_regs.h:350). phys_eps entries >= 32 are ignored (undefined shift
 * amount avoided) rather than causing UB. NULL input with n > 0 yields 0.
 */
uint32_t ntasi_dwc3_dalepena_mask(const uint8_t *phys_eps, size_t n);

/* --------------------------------------------------------------------- */
/* TRB codec (usb_dwc3_regs.h:398-439; usb_dwc3.c:451-496)               */
/* --------------------------------------------------------------------- */

struct ntasi_dwc3_trb {
    uint32_t bpl;
    uint32_t bph;
    uint32_t size;
    uint32_t ctrl;
};
_Static_assert(sizeof(struct ntasi_dwc3_trb) == 16,
               "dwc3 TRB must be exactly 16 bytes (usb_dwc3_regs.h:434-439)");

enum ntasi_dwc3_trbctl {
    NTASI_DWC3_TRBCTL_NORMAL = 1,
    NTASI_DWC3_TRBCTL_CONTROL_SETUP = 2,
    NTASI_DWC3_TRBCTL_CONTROL_STATUS2 = 3,
    NTASI_DWC3_TRBCTL_CONTROL_DATA = 5,
};

/*
 * ctrl = HWO(bit0) | LST(bit1) | ISP_IMI(bit10) | TRBCTL(type)<<4 -- m1n1's
 * single-TRB pattern (usb_dwc3.c:451-496); size = len & 0xffffff
 * (DWC3_TRB_SIZE_LENGTH, usb_dwc3_regs.h:398-399). buf_iova is split into
 * bpl (low 32) / bph (high 32), the general 64-bit convention used
 * elsewhere in this file (usb_dwc3_regs.h:429-432); m1n1 itself always
 * passes a 32-bit IOVA and leaves bph 0. A NULL trb is a no-op.
 */
void ntasi_dwc3_trb_pack(struct ntasi_dwc3_trb *trb, uint64_t buf_iova, uint32_t len,
                          enum ntasi_dwc3_trbctl type);

/* --------------------------------------------------------------------- */
/* Event codec (usb_dwc3_regs.h:484-606; usb_dwc3.c:1078-1098)           */
/* --------------------------------------------------------------------- */

#define NTASI_DWC3_EVENT_SIZE          4u  /* bytes per event word */
#define NTASI_DWC3_EVENT_RING_ENTRIES  64u /* events/ring (2 per endpoint) */
#define NTASI_DWC3_EVENT_BUFFERS_SIZE  (NTASI_DWC3_EVENT_SIZE * NTASI_DWC3_EVENT_RING_ENTRIES)
_Static_assert(NTASI_DWC3_EVENT_BUFFERS_SIZE == 256,
               "DWC3 event buffer must be 256 bytes (usb_dwc3_regs.h:51-53)");

struct ntasi_dwc3_event {
    bool is_dev;      /* bit0 (and dev-type field bits7:1 == 0) */
    uint8_t ep;        /* ep event only: bits5:1 */
    uint8_t ep_event;  /* ep event only: bits9:6 (1=XferComplete,3=XferNotReady) */
    uint8_t dev_type;  /* dev event only: bits11:8 (1=USBRst,2=ConnectDone) */
    uint8_t status;    /* bits15:12 */
    uint16_t params;   /* bits31:16 */
};

/*
 * bit0 == 0            -> endpoint event {ep bits5:1, event bits9:6}
 * bit0 == 1 && bits7:1 == DWC3_EVENT_TYPE_DEV(0) -> device event {type bits11:8}
 * (usb_dwc3_regs.h:484-606, usb-dwc3-contract.md §2.6). ep/ep_event are
 * zeroed for device events and dev_type is zeroed for endpoint events.
 */
struct ntasi_dwc3_event ntasi_dwc3_event_decode(uint32_t raw);

/* (idx+1) % NTASI_DWC3_EVENT_RING_ENTRIES (usb_dwc3.c:1093-1094) */
uint32_t ntasi_dwc3_evt_ring_advance(uint32_t idx);
/* n_events * NTASI_DWC3_EVENT_SIZE (usb_dwc3.c:1097) */
uint32_t ntasi_dwc3_evt_ack_bytes(uint32_t n_events);

/* --------------------------------------------------------------------- */
/* Pipehandler codec (usb.c:48-64)                                       */
/* --------------------------------------------------------------------- */

enum ntasi_pipehandler_mux {
    NTASI_PIPEHANDLER_USB3 = 0x08,
    NTASI_PIPEHANDLER_USB4_TUNNEL = 0x11,
    NTASI_PIPEHANDLER_DUMMY = 0x22,
};

uint32_t ntasi_pipehandler_reg_mux_ctrl(void); /* 0x0c */
uint32_t ntasi_pipehandler_reg_aon_gen(void);  /* 0x1c */

/*
 * AON_GEN value: DWC3_RESET_N bit0, DWC3_FORCE_CLAMP_EN bit4 (usb.c:57-59).
 * m1n1's dummy-PHY sequence writes RESET_N=1, FORCE_CLAMP_EN=0 (usb.c:157).
 */
uint32_t ntasi_pipehandler_aon_gen_value(bool reset_n, bool force_clamp);

/* --------------------------------------------------------------------- */
/* ATC PHY tunable / fuse codec (kboot_atc.c:39-45,295-322,365-415)      */
/* --------------------------------------------------------------------- */

#define NTASI_ATC_TUNABLE_WIRE_SIZE 12u /* {offset:24, size:8, mask, value}, kboot_atc.c:39-45 */

struct ntasi_atc_tunable {
    uint32_t offset;
    uint8_t size;
    uint32_t mask;
    uint32_t value;
};

enum ntasi_atc_status {
    NTASI_ATC_OK = 0,
    NTASI_ATC_BAD_SIZE,     /* size != 32, or a NULL/invalid argument (kboot_atc.c:390-393) */
    NTASI_ATC_UNALIGNED,    /* offset not aligned to size/8 bytes (kboot_atc.c:395-398) */
    NTASI_ATC_OUT_OF_RANGE, /* offset + size/8 > block size (kboot_atc.c:400-402) */
};

/*
 * Decode a 12-byte wire record: word0 = raw[0..3] LE = offset (low 24 bits)
 * | size (high 8 bits); mask = raw[4..7] LE; value = raw[8..11] LE
 * (kboot_atc.c:39-45, packed bitfield, offset low / size high on LE).
 * Rejects size != 32 (m1n1 requires 32-bit tunables, kboot_atc.c:390-393).
 */
enum ntasi_atc_status ntasi_atc_tunable_decode(const uint8_t raw[NTASI_ATC_TUNABLE_WIRE_SIZE],
                                                struct ntasi_atc_tunable *out);

/*
 * Resolve a tunable's offset into an absolute ATC-PHY-MMIO-relative offset
 * within a caller-supplied block (block_base/block_size come from the
 * ADT-name -> block table, e.g. kboot_atc.c:70-101 -- T6050 has no such
 * table yet, see drivers/AppleUsbDwc3/README.md §3.7/§7).
 */
enum ntasi_atc_status ntasi_atc_tunable_resolve(const struct ntasi_atc_tunable *t,
                                                 uint32_t block_base, uint32_t block_size,
                                                 uint32_t *abs_offset);

/* (reg & ~mask) | (value & mask) -- the tunable/fuse register RMW (§3.7) */
uint32_t ntasi_atc_tunable_apply(uint32_t reg, uint32_t mask, uint32_t value);

/*
 * FIELD_PREP(reg_mask, (fuse_qword >> bit) & ((1<<len)-1)) (kboot_atc.c:295-322).
 * Fails closed (returns 0, matching read_fuse's own guard) for
 * bit + len > 64 (kboot_atc.c:302-306), for len == 0 or len > 32, and for
 * reg_mask == 0 (undefined FIELD_PREP shift) -- never reads past the 64-bit
 * fuse qword or invokes undefined shift behavior.
 */
uint32_t ntasi_atc_fuse_extract(uint64_t fuse_qword, uint8_t bit, uint8_t len, uint32_t reg_mask);

#endif /* NTASI_APPLE_USB_DWC3_H */
