/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleClkCore.h"

unsigned ntasi_clk_mca_nco_index(unsigned mux_index)
{
    /* clk.c:34: NCO_BASE + min(NUM_NCOS - 1, i) */
    unsigned max_offset = NTASI_CLK_MCA_NUM_NCOS - 1u;
    unsigned capped = (mux_index < max_offset) ? mux_index : max_offset;
    return NTASI_CLK_MCA_NCO_BASE + capped;
}

uint32_t ntasi_clk_mca_mux_field_value(unsigned mux_index)
{
    uint32_t nco = (uint32_t)ntasi_clk_mca_nco_index(mux_index);
    /* FIELD_PREP(CLK_MUX, nco) == (nco << 24) & CLK_MUX for this
     * power-of-two-LSB field (clk.c:34, types.h:56). */
    return (nco << NTASI_CLK_MCA_MUX_FIELD_SHIFT) & NTASI_CLK_MCA_MUX_FIELD;
}

uint32_t ntasi_clk_mca_mux_write_value(uint32_t old_reg, unsigned mux_index)
{
    /* mask32(addr, CLK_MUX, FIELD_PREP(...)) == (old & ~clear) | set
     * (repos/m1n1/src/utils.h:133-142). */
    return (old_reg & ~NTASI_CLK_MCA_MUX_FIELD) | ntasi_clk_mca_mux_field_value(mux_index);
}

uint64_t ntasi_clk_mca_mux_offset(unsigned mux_index)
{
    return (uint64_t)NTASI_CLK_MCA_MUX_STRIDE * (uint64_t)mux_index;
}

uint64_t ntasi_clk_mca_mux_count(uint64_t reg_size)
{
    return reg_size / NTASI_CLK_MCA_MUX_STRIDE;
}
