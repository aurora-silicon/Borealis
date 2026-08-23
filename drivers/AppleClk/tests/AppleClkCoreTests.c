/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleClkCore.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-clk: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_constants(void)
{
    check(NTASI_CLK_MCA_MUX_FIELD == 0x0F000000u, "CLK_MUX field (clk.c:9)");
    check(NTASI_CLK_MCA_MUX_FIELD_SHIFT == 24u, "CLK_MUX field shift");
    check(NTASI_CLK_MCA_NCO_BASE == 5u, "NCO_BASE (clk.c:11)");
    check(NTASI_CLK_MCA_NUM_NCOS == 5u, "NUM_NCOS (clk.c:12)");
    check(NTASI_CLK_MCA_MUX_STRIDE == 4u, "mux register stride (clk.c:34)");
}

/* Re-derives clk.c:34's `NCO_BASE + min(NUM_NCOS - 1, i)` independently of
 * AppleClkCore.c's implementation, and checks the ported function against it
 * for a wide range of mux indices -- this is the "computed mux words for a
 * range of indices against the m1n1 formula" acceptance check. */
static unsigned m1n1_formula_nco_index(unsigned i)
{
    unsigned max_offset = 5u - 1u; /* NUM_NCOS - 1 */
    unsigned capped = (i < max_offset) ? i : max_offset;
    return 5u + capped; /* NCO_BASE + capped */
}

static void test_nco_index_matches_m1n1_formula(void)
{
    for (unsigned i = 0; i <= 32; i++) {
        unsigned expected = m1n1_formula_nco_index(i);
        unsigned actual = ntasi_clk_mca_nco_index(i);
        if (actual != expected) {
            printf("apple-clk: FAIL nco_index(%u): expected %u, got %u\n", i, expected, actual);
            exit(1);
        }
    }
    /* Pin the concrete saturation boundary explicitly. */
    check(ntasi_clk_mca_nco_index(0) == 5, "nco_index(0) == NCO_BASE");
    check(ntasi_clk_mca_nco_index(1) == 6, "nco_index(1)");
    check(ntasi_clk_mca_nco_index(2) == 7, "nco_index(2)");
    check(ntasi_clk_mca_nco_index(3) == 8, "nco_index(3)");
    check(ntasi_clk_mca_nco_index(4) == 9, "nco_index(4) == NCO_BASE + NUM_NCOS - 1 (saturates)");
    check(ntasi_clk_mca_nco_index(5) == 9, "nco_index(5) still saturated");
    check(ntasi_clk_mca_nco_index(1000) == 9, "nco_index(1000) still saturated");
}

static void test_field_value(void)
{
    check(ntasi_clk_mca_mux_field_value(0) == 0x05000000u, "field_value(0) NCO 5");
    check(ntasi_clk_mca_mux_field_value(1) == 0x06000000u, "field_value(1) NCO 6");
    check(ntasi_clk_mca_mux_field_value(2) == 0x07000000u, "field_value(2) NCO 7");
    check(ntasi_clk_mca_mux_field_value(3) == 0x08000000u, "field_value(3) NCO 8");
    check(ntasi_clk_mca_mux_field_value(4) == 0x09000000u, "field_value(4) NCO 9 (saturated)");
    check(ntasi_clk_mca_mux_field_value(100) == 0x09000000u, "field_value(100) still saturated");
    /* Every field_value must land entirely inside CLK_MUX. */
    for (unsigned i = 0; i <= 16; i++) {
        uint32_t v = ntasi_clk_mca_mux_field_value(i);
        check((v & ~NTASI_CLK_MCA_MUX_FIELD) == 0, "field_value stays within CLK_MUX bits");
    }
}

static void test_write_value(void)
{
    /* Hand-verified read-modify-write: old = 0x12345678, mux_index=1 (NCO 6).
     * Clearing bits[27:24] (nibble '2', the second hex digit) of 0x12345678
     * gives 0x10345678; OR'ing in 6<<24 (0x06000000) gives 0x16345678. */
    check(ntasi_clk_mca_mux_write_value(0x12345678u, 1) == 0x16345678u,
          "write_value preserves non-CLK_MUX bits, replaces field");

    /* old = all-ones: every non-CLK_MUX bit must survive the RMW. */
    check(ntasi_clk_mca_mux_write_value(0xFFFFFFFFu, 0) == 0xF5FFFFFFu,
          "write_value from all-ones, mux 0 (NCO 5)");

    /* old = 0: only the field bits get set. */
    check(ntasi_clk_mca_mux_write_value(0x00000000u, 3) == 0x08000000u,
          "write_value from zero, mux 3 (NCO 8)");

    /* Saturated index still only ever touches CLK_MUX. */
    check(ntasi_clk_mca_mux_write_value(0xABCDEF01u, 9) ==
              ((0xABCDEF01u & ~NTASI_CLK_MCA_MUX_FIELD) | 0x09000000u),
          "write_value saturated index touches only CLK_MUX");
}

static void test_offset_and_count(void)
{
    check(ntasi_clk_mca_mux_offset(0) == 0, "offset(0)");
    check(ntasi_clk_mca_mux_offset(1) == 4, "offset(1)");
    check(ntasi_clk_mca_mux_offset(5) == 20, "offset(5)");
    check(ntasi_clk_mca_mux_offset(10) == 40, "offset(10)");

    check(ntasi_clk_mca_mux_count(0) == 0, "count(0)");
    check(ntasi_clk_mca_mux_count(4) == 1, "count(4)");
    check(ntasi_clk_mca_mux_count(20) == 5, "count(20)");
    /* Truncating division, matching m1n1's `mca_clk_size / 4` for a size not
     * a multiple of 4 (clk.c:33). */
    check(ntasi_clk_mca_mux_count(21) == 5, "count(21) truncates");
    check(ntasi_clk_mca_mux_count(23) == 5, "count(23) truncates");
    check(ntasi_clk_mca_mux_count(24) == 6, "count(24)");
}

int main(void)
{
    test_constants();
    test_nco_index_matches_m1n1_formula();
    test_field_value();
    test_write_value();
    test_offset_and_count();
    printf("apple-clk: MCA clock-switch mux contract passed\n");
    return 0;
}
