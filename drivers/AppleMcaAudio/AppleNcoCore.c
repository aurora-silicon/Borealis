/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Apple NCO audio-clock arithmetic, including the Galois-LFSR coarse divisor
 * encoding.  See AppleNcoCore.h for provenance and for why this is separately
 * tested.
 */

#include "AppleNcoCore.h"

uint32_t ntasi_nco_channel_offset(uint32_t ch)
{
    return ch * NTASI_NCO_CHANNEL_STRIDE;
}

void ntasi_nco_compute_tables(struct ntasi_nco_tables *tbl)
{
    uint32_t state = NTASI_NCO_LFSR_INIT;
    uint32_t i;

    if (tbl == NULL)
        return;

    for (i = 0; i < NTASI_NCO_LFSR_TBLSIZE; i++) {
        tbl->fwd[i] = 0;
        tbl->inv[i] = 0;
    }

    for (i = NTASI_NCO_LFSR_PERIOD; i > 0u; i--) {
        if ((state & 1u) != 0u)
            state = (state >> 1) ^ (NTASI_NCO_LFSR_POLY >> 1);
        else
            state = state >> 1;

        tbl->fwd[i] = (uint16_t)state;
        tbl->inv[state] = (uint16_t)i;
    }

    /* Zero value is special-cased (clk-apple-nco.c:120-122). */
    tbl->fwd[0] = 0;
    tbl->inv[0] = 0;
}

bool ntasi_nco_div_out_of_range(uint32_t div)
{
    uint32_t coarse = div / 4u;

    return coarse < NTASI_NCO_COARSE_DIV_OFFSET ||
           coarse >= NTASI_NCO_COARSE_DIV_OFFSET + NTASI_NCO_LFSR_TBLSIZE;
}

int ntasi_nco_div_translate(const struct ntasi_nco_tables *tbl, uint32_t div,
                            uint32_t *out)
{
    uint32_t coarse;

    if (tbl == NULL || out == NULL)
        return NTASI_NCO_ERR_ARGUMENT;
    if (ntasi_nco_div_out_of_range(div))
        return NTASI_NCO_ERR_RANGE;

    coarse = div / 4u;

    *out = (((uint32_t)tbl->fwd[coarse - NTASI_NCO_COARSE_DIV_OFFSET]
             << NTASI_NCO_DIV_COARSE_SHIFT) &
            NTASI_NCO_DIV_COARSE_MASK) |
           ((div % 4u) & NTASI_NCO_DIV_FINE_MASK);
    return NTASI_NCO_OK;
}

int ntasi_nco_div_translate_inv(const struct ntasi_nco_tables *tbl, uint32_t regval,
                                uint32_t *out)
{
    uint32_t coarse_state;
    uint32_t coarse;
    uint32_t fine;

    if (tbl == NULL || out == NULL)
        return NTASI_NCO_ERR_ARGUMENT;

    coarse_state = (regval & NTASI_NCO_DIV_COARSE_MASK) >> NTASI_NCO_DIV_COARSE_SHIFT;
    fine = regval & NTASI_NCO_DIV_FINE_MASK;

    if (coarse_state >= NTASI_NCO_LFSR_TBLSIZE)
        return NTASI_NCO_ERR_DECODE;

    coarse = (uint32_t)tbl->inv[coarse_state] + NTASI_NCO_COARSE_DIV_OFFSET;

    *out = coarse * 4u + fine;
    return NTASI_NCO_OK;
}

int ntasi_nco_compute_rate_regs(const struct ntasi_nco_tables *tbl, uint64_t parent_rate,
                                uint64_t rate, struct ntasi_nco_rate_regs *out)
{
    uint64_t div64;
    uint64_t inc1_64;
    int64_t inc2_signed;
    uint32_t div_reg = 0;
    int rc;

    if (tbl == NULL || out == NULL)
        return NTASI_NCO_ERR_ARGUMENT;
    if (rate == 0u || parent_rate == 0u)
        return NTASI_NCO_ERR_RATE;

    /* clk-apple-nco.c:161-163 */
    div64 = (2u * parent_rate) / rate;
    if (div64 > 0xffffffffu)
        return NTASI_NCO_ERR_RANGE;

    inc1_64 = (2u * parent_rate) - div64 * rate;
    if (inc1_64 > 0xffffffffu)
        return NTASI_NCO_ERR_RANGE;

    inc2_signed = (int64_t)inc1_64 - (int64_t)rate;

    rc = ntasi_nco_div_translate(tbl, (uint32_t)div64, &div_reg);
    if (rc != NTASI_NCO_OK)
        return rc;

    out->raw_div = (uint32_t)div64;
    out->div = div_reg;
    out->inc1 = (uint32_t)inc1_64;
    out->inc2 = (uint32_t)(int32_t)inc2_signed; /* intentional wrap */
    out->accinit = NTASI_NCO_ACCINIT_VALUE;

    /*
     * applnco_recalc_rate() can only decode a register set satisfying:
     *   inc1 < 2^31, inc2 >= 2^31, and not (inc1 == 0 && inc2 == 0)
     * (clk-apple-nco.c:200-202).  Linux never checks this on the write path.
     * A set that fails it will not produce the requested clock, so refuse it
     * here rather than program a clock that silently is not the one asked for.
     */
    if (out->inc1 >= 0x80000000u)
        return NTASI_NCO_ERR_RANGE;
    if (out->inc2 < 0x80000000u)
        return NTASI_NCO_ERR_RANGE;

    return NTASI_NCO_OK;
}

int ntasi_nco_recalc_rate(const struct ntasi_nco_tables *tbl, uint64_t parent_rate,
                          const struct ntasi_nco_rate_regs *regs, uint64_t *out_rate)
{
    uint32_t raw_div = 0;
    uint64_t incbase;
    uint64_t numerator;
    uint64_t denominator;
    int rc;

    if (tbl == NULL || regs == NULL || out_rate == NULL)
        return NTASI_NCO_ERR_ARGUMENT;

    /* clk-apple-nco.c:200-202: the unsupported cases Linux returns 0 for. */
    if (regs->inc1 >= 0x80000000u || regs->inc2 < 0x80000000u ||
        (regs->inc1 == 0u && regs->inc2 == 0u))
        return NTASI_NCO_ERR_DECODE;

    rc = ntasi_nco_div_translate_inv(tbl, regs->div, &raw_div);
    if (rc != NTASI_NCO_OK)
        return rc;

    /* inc1 - inc2 in u32 arithmetic, i.e. the true positive difference. */
    incbase = (uint64_t)(uint32_t)(regs->inc1 - regs->inc2);
    if (incbase == 0u)
        return NTASI_NCO_ERR_DECODE;

    numerator = parent_rate * 2u * incbase;
    denominator = (uint64_t)raw_div * incbase + (uint64_t)regs->inc1;
    if (denominator == 0u)
        return NTASI_NCO_ERR_DECODE;

    *out_rate = numerator / denominator;
    return NTASI_NCO_OK;
}

void ntasi_nco_rate_limits(uint64_t parent_rate, uint64_t *out_lo, uint64_t *out_hi)
{
    if (out_lo != NULL)
        *out_lo = parent_rate / (NTASI_NCO_COARSE_DIV_OFFSET + NTASI_NCO_LFSR_TBLSIZE) + 1u;
    if (out_hi != NULL)
        *out_hi = parent_rate / NTASI_NCO_COARSE_DIV_OFFSET;
}
