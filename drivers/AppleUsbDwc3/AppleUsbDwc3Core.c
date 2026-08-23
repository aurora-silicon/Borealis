/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleUsbDwc3Core.h"

/* --------------------------------------------------------------------- */
/* Register offset math                                                  */
/* --------------------------------------------------------------------- */

uint32_t ntasi_dwc3_reg_gusb2phycfg(uint32_t n)
{
    return 0xc200u + n * 0x04u;
}

uint32_t ntasi_dwc3_reg_gusb3pipectl(uint32_t n)
{
    return 0xc2c0u + n * 0x04u;
}

uint32_t ntasi_dwc3_reg_gevntadrlo(uint32_t n)
{
    return 0xc400u + n * 0x10u;
}

uint32_t ntasi_dwc3_reg_gevntadrhi(uint32_t n)
{
    return 0xc404u + n * 0x10u;
}

uint32_t ntasi_dwc3_reg_gevntsiz(uint32_t n)
{
    return 0xc408u + n * 0x10u;
}

uint32_t ntasi_dwc3_reg_gevntcount(uint32_t n)
{
    return 0xc40cu + n * 0x10u;
}

uint32_t ntasi_dwc3_reg_depcmdpar2(uint32_t ep)
{
    return 0xc800u + ep * 0x10u;
}

uint32_t ntasi_dwc3_reg_depcmdpar1(uint32_t ep)
{
    return 0xc804u + ep * 0x10u;
}

uint32_t ntasi_dwc3_reg_depcmdpar0(uint32_t ep)
{
    return 0xc808u + ep * 0x10u;
}

uint32_t ntasi_dwc3_reg_depcmd(uint32_t ep)
{
    return 0xc80cu + ep * 0x10u;
}

/* --------------------------------------------------------------------- */
/* Role / identity                                                       */
/* --------------------------------------------------------------------- */

#define NTASI_DWC3_GCTL_PRTCAP_MASK (0x3u << 12)

uint32_t ntasi_dwc3_gctl_set_prtcap(uint32_t gctl, enum ntasi_dwc3_prtcap cap)
{
    return (gctl & ~NTASI_DWC3_GCTL_PRTCAP_MASK) | (((uint32_t)cap & 0x3u) << 12);
}

enum ntasi_dwc3_prtcap ntasi_dwc3_gctl_get_prtcap(uint32_t gctl)
{
    return (enum ntasi_dwc3_prtcap)((gctl >> 12) & 0x3u);
}

bool ntasi_dwc3_snpsid_valid(uint32_t snpsid)
{
    return (snpsid & 0xffff0000u) == 0x33310000u;
}

/* --------------------------------------------------------------------- */
/* Device config                                                         */
/* --------------------------------------------------------------------- */

#define NTASI_DWC3_DCFG_DEVADDR_MASK (0x7fu << 3)
#define NTASI_DWC3_DCFG_SPEED_MASK   0x7u

uint32_t ntasi_dwc3_dcfg_set_devaddr(uint32_t dcfg, uint8_t addr)
{
    return (dcfg & ~NTASI_DWC3_DCFG_DEVADDR_MASK) | (((uint32_t)addr & 0x7fu) << 3);
}

uint32_t ntasi_dwc3_dcfg_set_speed(uint32_t dcfg, uint8_t speed)
{
    return (dcfg & ~NTASI_DWC3_DCFG_SPEED_MASK) | ((uint32_t)speed & NTASI_DWC3_DCFG_SPEED_MASK);
}

/* --------------------------------------------------------------------- */
/* Endpoint plumbing                                                     */
/* --------------------------------------------------------------------- */

uint8_t ntasi_dwc3_ep_to_num(uint8_t bEndpointAddress)
{
    return (uint8_t)((bEndpointAddress << 1) | (bEndpointAddress >> 7));
}

#define NTASI_DEPCFG_XFER_COMPLETE_EN  (1u << 8)
#define NTASI_DEPCFG_XFER_NOT_READY_EN (1u << 10)

int ntasi_dwc3_depcfg_pack(uint8_t ep, enum ntasi_dwc3_ep_type type, uint16_t mps,
                            uint32_t *param0, uint32_t *param1)
{
    if (param0 == NULL || param1 == NULL)
        return -1;
    if (ep > 0x1fu)
        return -1;
    if (mps > 0x7ffu)
        return -1;
    if ((uint32_t)type > (uint32_t)NTASI_DWC3_EP_INTR)
        return -1;

    uint32_t p0 = (((uint32_t)type & 0x3u) << 1) | (((uint32_t)mps & 0x7ffu) << 3);
    if (type != NTASI_DWC3_EP_CONTROL)
        p0 |= ((uint32_t)ep & 0xfu) << 17;

    uint32_t p1 =
        NTASI_DEPCFG_XFER_COMPLETE_EN | NTASI_DEPCFG_XFER_NOT_READY_EN | (((uint32_t)ep & 0x1fu) << 25);

    *param0 = p0;
    *param1 = p1;
    return 0;
}

void ntasi_dwc3_starttransfer_params(uint64_t trb_iova, uint32_t *par0_hi, uint32_t *par1_lo)
{
    if (par0_hi != NULL)
        *par0_hi = (uint32_t)(trb_iova >> 32);
    if (par1_lo != NULL)
        *par1_lo = (uint32_t)(trb_iova & 0xffffffffu);
}

uint32_t ntasi_dwc3_dalepena_mask(const uint8_t *phys_eps, size_t n)
{
    uint32_t mask = 0;

    if (phys_eps == NULL)
        return 0;

    for (size_t i = 0; i < n; i++) {
        uint8_t ep = phys_eps[i];
        if (ep < 32u)
            mask |= (1u << ep);
    }

    return mask;
}

/* --------------------------------------------------------------------- */
/* TRB codec                                                             */
/* --------------------------------------------------------------------- */

#define NTASI_DWC3_TRB_CTRL_HWO     (1u << 0)
#define NTASI_DWC3_TRB_CTRL_LST     (1u << 1)
#define NTASI_DWC3_TRB_CTRL_ISP_IMI (1u << 10)

void ntasi_dwc3_trb_pack(struct ntasi_dwc3_trb *trb, uint64_t buf_iova, uint32_t len,
                          enum ntasi_dwc3_trbctl type)
{
    if (trb == NULL)
        return;

    trb->bpl = (uint32_t)(buf_iova & 0xffffffffu);
    trb->bph = (uint32_t)(buf_iova >> 32);
    trb->size = len & 0x00ffffffu;
    trb->ctrl = NTASI_DWC3_TRB_CTRL_HWO | NTASI_DWC3_TRB_CTRL_LST | NTASI_DWC3_TRB_CTRL_ISP_IMI |
                (((uint32_t)type & 0x3fu) << 4);
}

/* --------------------------------------------------------------------- */
/* Event codec                                                           */
/* --------------------------------------------------------------------- */

#define NTASI_DWC3_EVENT_TYPE_DEV 0u /* DWC3_EVENT_TYPE_DEV, usb_dwc3_regs.h:56 */

struct ntasi_dwc3_event ntasi_dwc3_event_decode(uint32_t raw)
{
    struct ntasi_dwc3_event ev = {0};

    ev.status = (uint8_t)((raw >> 12) & 0xfu);
    ev.params = (uint16_t)((raw >> 16) & 0xffffu);

    bool one_bit = (raw & 0x1u) != 0;
    uint8_t type7 = (uint8_t)((raw >> 1) & 0x7fu);

    if (one_bit && type7 == NTASI_DWC3_EVENT_TYPE_DEV) {
        ev.is_dev = true;
        ev.dev_type = (uint8_t)((raw >> 8) & 0xfu);
    } else {
        ev.is_dev = false;
        ev.ep = (uint8_t)((raw >> 1) & 0x1fu);
        ev.ep_event = (uint8_t)((raw >> 6) & 0xfu);
    }

    return ev;
}

uint32_t ntasi_dwc3_evt_ring_advance(uint32_t idx)
{
    return (idx + 1u) % NTASI_DWC3_EVENT_RING_ENTRIES;
}

uint32_t ntasi_dwc3_evt_ack_bytes(uint32_t n_events)
{
    return n_events * NTASI_DWC3_EVENT_SIZE;
}

/* --------------------------------------------------------------------- */
/* Pipehandler codec                                                     */
/* --------------------------------------------------------------------- */

#define NTASI_PIPEHANDLER_REG_MUX_CTRL 0x0cu
#define NTASI_PIPEHANDLER_REG_AON_GEN  0x1cu
#define NTASI_PIPEHANDLER_AON_GEN_RESET_N        (1u << 0)
#define NTASI_PIPEHANDLER_AON_GEN_FORCE_CLAMP_EN (1u << 4)

uint32_t ntasi_pipehandler_reg_mux_ctrl(void)
{
    return NTASI_PIPEHANDLER_REG_MUX_CTRL;
}

uint32_t ntasi_pipehandler_reg_aon_gen(void)
{
    return NTASI_PIPEHANDLER_REG_AON_GEN;
}

uint32_t ntasi_pipehandler_aon_gen_value(bool reset_n, bool force_clamp)
{
    uint32_t v = 0;

    if (reset_n)
        v |= NTASI_PIPEHANDLER_AON_GEN_RESET_N;
    if (force_clamp)
        v |= NTASI_PIPEHANDLER_AON_GEN_FORCE_CLAMP_EN;

    return v;
}

/* --------------------------------------------------------------------- */
/* ATC PHY tunable / fuse codec                                          */
/* --------------------------------------------------------------------- */

enum ntasi_atc_status ntasi_atc_tunable_decode(const uint8_t raw[NTASI_ATC_TUNABLE_WIRE_SIZE],
                                                struct ntasi_atc_tunable *out)
{
    if (raw == NULL || out == NULL)
        return NTASI_ATC_BAD_SIZE;

    /* LE 32-bit words, decoded byte-by-byte so the result does not depend on
     * host endianness or struct/bitfield packing rules (kboot_atc.c:39-45). */
    uint32_t word0 = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) | ((uint32_t)raw[2] << 16) |
                      ((uint32_t)raw[3] << 24);
    uint32_t mask = (uint32_t)raw[4] | ((uint32_t)raw[5] << 8) | ((uint32_t)raw[6] << 16) |
                     ((uint32_t)raw[7] << 24);
    uint32_t value = (uint32_t)raw[8] | ((uint32_t)raw[9] << 8) | ((uint32_t)raw[10] << 16) |
                      ((uint32_t)raw[11] << 24);

    uint32_t offset = word0 & 0x00ffffffu;
    uint8_t size = (uint8_t)((word0 >> 24) & 0xffu);

    if (size != 32)
        return NTASI_ATC_BAD_SIZE;

    out->offset = offset;
    out->size = size;
    out->mask = mask;
    out->value = value;
    return NTASI_ATC_OK;
}

enum ntasi_atc_status ntasi_atc_tunable_resolve(const struct ntasi_atc_tunable *t,
                                                 uint32_t block_base, uint32_t block_size,
                                                 uint32_t *abs_offset)
{
    if (t == NULL || abs_offset == NULL)
        return NTASI_ATC_BAD_SIZE;
    if (t->size != 32)
        return NTASI_ATC_BAD_SIZE;

    uint32_t width_bytes = (uint32_t)t->size / 8u;

    if (t->offset % width_bytes != 0)
        return NTASI_ATC_UNALIGNED;
    if (t->offset + width_bytes > block_size)
        return NTASI_ATC_OUT_OF_RANGE;

    *abs_offset = block_base + t->offset;
    return NTASI_ATC_OK;
}

uint32_t ntasi_atc_tunable_apply(uint32_t reg, uint32_t mask, uint32_t value)
{
    return (reg & ~mask) | (value & mask);
}

uint32_t ntasi_atc_fuse_extract(uint64_t fuse_qword, uint8_t bit, uint8_t len, uint32_t reg_mask)
{
    /* kboot_atc.c:302-306: out-of-range bit/len returns 0 rather than reading
     * past the 64-bit fuse qword. */
    if ((uint32_t)bit + (uint32_t)len > 64u)
        return 0;
    if (len == 0u || len > 32u || reg_mask == 0u)
        return 0;

    uint64_t extracted = fuse_qword >> bit;
    extracted &= (len < 64u) ? ((1ull << len) - 1ull) : ~0ull;
    uint32_t val = (uint32_t)extracted;

    /* FIELD_PREP(reg_mask, val): shift val to the lowest set bit of reg_mask. */
    uint32_t shift = 0;
    uint32_t m = reg_mask;
    while ((m & 1u) == 0u) {
        m >>= 1;
        shift++;
    }

    return (val << shift) & reg_mask;
}
