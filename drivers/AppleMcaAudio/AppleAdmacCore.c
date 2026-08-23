/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Apple ADMAC register/field arithmetic.  See AppleAdmacCore.h for provenance
 * and for the three silent-failure traps this file exists to make explicit.
 */

#include "AppleAdmacCore.h"

uint32_t ntasi_admac_reg_tx_intstate(uint32_t irq_index)
{
    return 0x0030u + irq_index * 4u;
}

uint32_t ntasi_admac_reg_rx_intstate(uint32_t irq_index)
{
    return 0x0040u + irq_index * 4u;
}

uint32_t ntasi_admac_reg_global_intstate(uint32_t irq_index)
{
    return 0x0050u + irq_index * 4u;
}

static uint32_t chan_reg(uint32_t base_off, uint32_t ch)
{
    return base_off + ch * NTASI_ADMAC_CHAN_STRIDE;
}

uint32_t ntasi_admac_reg_chan_ctl(uint32_t ch)
{
    return chan_reg(0x8000u, ch);
}

uint32_t ntasi_admac_reg_chan_intstatus(uint32_t ch, uint32_t irq_index)
{
    return 0x8010u + ch * NTASI_ADMAC_CHAN_STRIDE + irq_index * 4u;
}

uint32_t ntasi_admac_reg_chan_intmask(uint32_t ch, uint32_t irq_index)
{
    return 0x8020u + ch * NTASI_ADMAC_CHAN_STRIDE + irq_index * 4u;
}

uint32_t ntasi_admac_reg_bus_width(uint32_t ch)
{
    return chan_reg(0x8040u, ch);
}

uint32_t ntasi_admac_reg_chan_sram_carveout(uint32_t ch)
{
    return chan_reg(0x8050u, ch);
}

uint32_t ntasi_admac_reg_chan_fifoctl(uint32_t ch)
{
    return chan_reg(0x8054u, ch);
}

uint32_t ntasi_admac_reg_residue(uint32_t ch)
{
    return chan_reg(0x8064u, ch);
}

uint32_t ntasi_admac_reg_desc_ring(uint32_t ch)
{
    return chan_reg(0x8070u, ch);
}

uint32_t ntasi_admac_reg_report_ring(uint32_t ch)
{
    return chan_reg(0x8074u, ch);
}

uint32_t ntasi_admac_reg_desc_write(uint32_t ch)
{
    return 0x10000u + (ch / 2u) * 4u + (ch & 1u) * 0x4000u;
}

uint32_t ntasi_admac_reg_report_read(uint32_t ch)
{
    return 0x10100u + (ch / 2u) * 4u + (ch & 1u) * 0x4000u;
}

enum ntasi_admac_direction ntasi_admac_chan_direction(uint32_t ch)
{
    return (ch & 1u) ? NTASI_ADMAC_DEV_TO_MEM : NTASI_ADMAC_MEM_TO_DEV;
}

uint32_t ntasi_admac_start_stop_bit(uint32_t ch)
{
    return 1u << (ch / 2u);
}

uint32_t ntasi_admac_reg_start_for(uint32_t ch)
{
    return (ntasi_admac_chan_direction(ch) == NTASI_ADMAC_MEM_TO_DEV)
               ? NTASI_ADMAC_REG_TX_START
               : NTASI_ADMAC_REG_RX_START;
}

uint32_t ntasi_admac_reg_stop_for(uint32_t ch)
{
    return (ntasi_admac_chan_direction(ch) == NTASI_ADMAC_MEM_TO_DEV)
               ? NTASI_ADMAC_REG_TX_STOP
               : NTASI_ADMAC_REG_RX_STOP;
}

uint32_t ntasi_admac_mca_channel(uint32_t cluster, bool unit_b, bool is_rx)
{
    return 4u * cluster + (unit_b ? 2u : 0u) + (is_rx ? 1u : 0u);
}

uint32_t ntasi_admac_mca_playback_channel(uint32_t cluster)
{
    /* TXA */
    return ntasi_admac_mca_channel(cluster, false, false);
}

uint32_t ntasi_admac_mca_capture_channel(uint32_t cluster)
{
    /* RXB, because mca.c defines USE_RXB_FOR_CAPTURE */
    return ntasi_admac_mca_channel(cluster, true, true);
}

int ntasi_admac_bus_width_value(uint32_t word_bytes, uint32_t frame_words, uint32_t *out)
{
    uint32_t value;

    if (out == NULL)
        return NTASI_ADMAC_ERR_ARGUMENT;

    switch (word_bytes) {
    case 1u: value = NTASI_ADMAC_BUS_WIDTH_8BIT; break;
    case 2u: value = NTASI_ADMAC_BUS_WIDTH_16BIT; break;
    case 4u: value = NTASI_ADMAC_BUS_WIDTH_32BIT; break;
    default: return NTASI_ADMAC_ERR_WIDTH;
    }

    switch (frame_words) {
    case 0u:
    case 1u:
        break;
    case 2u: value |= NTASI_ADMAC_BUS_WIDTH_FRAME_2_WORDS; break;
    case 4u: value |= NTASI_ADMAC_BUS_WIDTH_FRAME_4_WORDS; break;
    default: return NTASI_ADMAC_ERR_FRAME;
    }

    *out = value;
    return NTASI_ADMAC_OK;
}

int ntasi_admac_fifoctl_value(uint32_t word_bytes, uint32_t *out)
{
    uint32_t limit;
    uint32_t threshold;

    if (out == NULL)
        return NTASI_ADMAC_ERR_ARGUMENT;
    if (word_bytes != 1u && word_bytes != 2u && word_bytes != 4u)
        return NTASI_ADMAC_ERR_WIDTH;

    limit = 0x30u * word_bytes;
    threshold = 0x18u * word_bytes;

    /* Both fields are 16 bits; the constants above cannot overflow them, but
     * be explicit rather than silently truncating if they ever change. */
    if (limit > 0xffffu || threshold > 0xffffu)
        return NTASI_ADMAC_ERR_RANGE;

    *out = ((limit << NTASI_ADMAC_FIFOCTL_LIMIT_SHIFT) & NTASI_ADMAC_FIFOCTL_LIMIT_MASK) |
           (threshold & NTASI_ADMAC_FIFOCTL_THRESHOLD_MASK);
    return NTASI_ADMAC_OK;
}

int ntasi_admac_alloc_carveout(uint32_t sram_size, uint32_t *allocated, uint32_t *out)
{
    uint32_t nblocks;
    uint32_t i;

    if (allocated == NULL || out == NULL)
        return NTASI_ADMAC_ERR_ARGUMENT;

    nblocks = sram_size / NTASI_ADMAC_SRAM_BLOCK;
    /*
     * The carveout fields are 16 bits, so SRAM cannot exceed 64 KiB and a
     * 32-bit bitmap over 2 KiB blocks covers it (apple-admac.c:111-118).
     */
    if (nblocks > 32u)
        nblocks = 32u;

    for (i = 0; i < nblocks; i++) {
        if ((*allocated & (1u << i)) == 0u) {
            uint32_t base = i * NTASI_ADMAC_SRAM_BLOCK;

            *allocated |= (1u << i);
            *out = ((NTASI_ADMAC_SRAM_BLOCK << NTASI_ADMAC_CARVEOUT_SIZE_SHIFT) &
                    NTASI_ADMAC_CARVEOUT_SIZE_MASK) |
                   (base & NTASI_ADMAC_CARVEOUT_BASE_MASK);
            return NTASI_ADMAC_OK;
        }
    }

    return NTASI_ADMAC_ERR_NO_SRAM;
}

void ntasi_admac_free_carveout(uint32_t carveout, uint32_t *allocated)
{
    uint32_t base = carveout & NTASI_ADMAC_CARVEOUT_BASE_MASK;
    uint32_t index = base / NTASI_ADMAC_SRAM_BLOCK;

    if (allocated == NULL || index >= 32u)
        return;

    *allocated &= ~(1u << index);
}

uint32_t ntasi_admac_ring_occupied(uint32_t ringval, bool *out_consistent)
{
    uint32_t wrslot = (ringval & NTASI_ADMAC_RING_WRITE_SLOT_MASK) >>
                      NTASI_ADMAC_RING_WRITE_SLOT_SHIFT;
    uint32_t rdslot = (ringval & NTASI_ADMAC_RING_READ_SLOT_MASK) >>
                      NTASI_ADMAC_RING_READ_SLOT_SHIFT;

    if (out_consistent != NULL)
        *out_consistent = true;

    if (wrslot != rdslot)
        return (wrslot + NTASI_ADMAC_RING_DEPTH - rdslot) % NTASI_ADMAC_RING_DEPTH;

    /* Equal slots: FULL or EMPTY must disambiguate.  Linux WARN_ON()s when
     * neither is set; report it rather than guessing. */
    if ((ringval & (NTASI_ADMAC_RING_FULL | NTASI_ADMAC_RING_EMPTY)) == 0u) {
        if (out_consistent != NULL)
            *out_consistent = false;
        return 0u;
    }

    return (ringval & NTASI_ADMAC_RING_FULL) ? NTASI_ADMAC_RING_DEPTH : 0u;
}

int ntasi_admac_cyclic_next_desc(uint64_t buf_addr, uint64_t buf_len, uint64_t period_len,
                                 uint64_t submitted_pos, uint64_t *out_addr,
                                 uint64_t *out_next_pos)
{
    uint64_t addr;

    if (out_addr == NULL || out_next_pos == NULL)
        return NTASI_ADMAC_ERR_ARGUMENT;
    if (buf_len == 0u || period_len == 0u || period_len > buf_len)
        return NTASI_ADMAC_ERR_ARGUMENT;

    addr = buf_addr + (submitted_pos % buf_len);

    /* Linux only WARN_ON_ONCE()s this; we reject, because a descriptor running
     * past the buffer is a DMA write outside the mapping. */
    if (addr + period_len > buf_addr + buf_len)
        return NTASI_ADMAC_ERR_RANGE;

    *out_addr = addr;
    *out_next_pos = (submitted_pos + period_len) % (2u * buf_len);
    return NTASI_ADMAC_OK;
}

void ntasi_admac_desc_words(uint64_t addr, uint32_t length, uint32_t flags,
                            uint32_t out[4])
{
    out[0] = (uint32_t)(addr & 0xffffffffu);
    out[1] = (uint32_t)((addr >> 32) & 0xffffffffu);
    out[2] = length;
    out[3] = flags;
}

uint32_t ntasi_admac_tx_intstate_channel(uint32_t bit)
{
    return bit * 2u;
}

uint32_t ntasi_admac_rx_intstate_channel(uint32_t bit)
{
    return bit * 2u + 1u;
}

uint32_t ntasi_admac_residue_nreports(uint32_t ring1, uint32_t residue1, uint32_t ring2,
                                      uint32_t residue2)
{
    if (residue2 > residue1) {
        /* A descriptor was loaded between the two reads. */
        uint32_t n = ntasi_admac_ring_occupied(ring1, NULL);

        return n + 1u;
    }

    return ntasi_admac_ring_occupied(ring2, NULL);
}
