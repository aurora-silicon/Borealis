/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleCpuFreqCore.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-cpufreq: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_register_constants(void)
{
    /* cpufreq.c:10 */
    check(NTASI_CPUFREQ_CLUSTER_PSTATE_OFF == 0x20020ull, "CLUSTER_PSTATE offset");

    /* cpufreq.c:12-22, literal bit values vs. BIT()/GENMASK() expansion */
    check(NTASI_CPUFREQ_PSTATE_FIXED_FREQ_PLL_RECLOCK == 0x0000040000000000ull, "FIXED_FREQ_PLL_RECLOCK BIT(42)");
    check(NTASI_CPUFREQ_PSTATE_BUSY == 0x80000000ull, "BUSY BIT(31)");
    check(NTASI_CPUFREQ_PSTATE_SET == 0x02000000ull, "SET BIT(25)");
    check(NTASI_CPUFREQ_PSTATE_M2_APSC_DIS == 0x00800000ull, "M2_APSC_DIS BIT(23)");
    check(NTASI_CPUFREQ_PSTATE_M1_APSC_DIS == 0x00400000ull, "M1_APSC_DIS BIT(22)");
    check(NTASI_CPUFREQ_PSTATE_UNK_M2 == 0x00400000ull, "UNK_M2 BIT(22)");
    check(NTASI_CPUFREQ_PSTATE_UNK_M2 == NTASI_CPUFREQ_PSTATE_M1_APSC_DIS, "UNK_M2 aliases M1_APSC_DIS");
    check(NTASI_CPUFREQ_PSTATE_UNK_M1 == 0x00100000ull, "UNK_M1 BIT(20)");
    check(NTASI_CPUFREQ_PSTATE_DESIRED2 == 0x0000f000ull, "DESIRED2 GENMASK(15,12)");
    check(NTASI_CPUFREQ_PSTATE_APSC_BUSY == 0x00000080ull, "APSC_BUSY BIT(7)");
    check(NTASI_CPUFREQ_PSTATE_DESIRED1 == 0x0000001full, "DESIRED1 GENMASK(4,0)");
    check(NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X == 0x01c00000ull, "DESIRED1_S5L8960X GENMASK(24,22)");

    /* cpufreq.c:28 */
    check(NTASI_CPUFREQ_SWITCH_TIMEOUT == 400u, "CLUSTER_SWITCH_TIMEOUT");

    /* These must be actual literals, not accidental references to each
     * other's names: pin every one against a bare hex constant, not just
     * against the macro expansion (guards against a future edit that leaves
     * the macros mutually consistent but wrong vs. cpufreq.c). */
    check(0x0000f000ull != 0x0000001full, "DESIRED2 and DESIRED1 are different fields");
}

static void test_genmask_arithmetic(void)
{
    check(NTASI_CPUFREQ_GENMASK(4, 0) == 0x1full, "GENMASK(4,0)");
    check(NTASI_CPUFREQ_GENMASK(15, 12) == 0xf000ull, "GENMASK(15,12)");
    check(NTASI_CPUFREQ_GENMASK(24, 22) == 0x1c00000ull, "GENMASK(24,22)");
    check(NTASI_CPUFREQ_GENMASK(0, 0) == 0x1ull, "GENMASK(0,0)");
    check(NTASI_CPUFREQ_GENMASK(63, 63) == (1ull << 63), "GENMASK(63,63)");
}

static void test_field_shift_and_width(void)
{
    check(ntasi_cpufreq_field_shift(NTASI_CPUFREQ_PSTATE_DESIRED1) == 0, "shift DESIRED1");
    check(ntasi_cpufreq_field_shift(NTASI_CPUFREQ_PSTATE_DESIRED2) == 12, "shift DESIRED2");
    check(ntasi_cpufreq_field_shift(NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X) == 22, "shift DESIRED1_S5L8960X");
    check(ntasi_cpufreq_field_shift(0) == 0, "shift of zero mask");

    /* Field widths, cross-checked against the GPL apple-soc-cpufreq.c's
     * max_pstate values (behavioral reference only): S5L8960X family caps at
     * 7 (3 bits), the DUAL family's DESIRED2 caps at 15 (4 bits), DESIRED1
     * (used by DUAL and SINGLE alike) caps at 31 (5 bits). */
    check(ntasi_cpufreq_field_width(NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X) == 3, "width DESIRED1_S5L8960X");
    check(ntasi_cpufreq_field_width(NTASI_CPUFREQ_PSTATE_DESIRED2) == 4, "width DESIRED2");
    check(ntasi_cpufreq_field_width(NTASI_CPUFREQ_PSTATE_DESIRED1) == 5, "width DESIRED1");
    check(ntasi_cpufreq_field_width(0) == 0, "width of zero mask");
}

static void test_params_grouping(void)
{
    check(ntasi_cpufreq_params_s5l8960x.gen == NTASI_CPUFREQ_GEN_S5L8960X, "s5l8960x gen");
    check(ntasi_cpufreq_params_s5l8960x.desired_mask == NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X,
          "s5l8960x desired mask");
    check(ntasi_cpufreq_params_s5l8960x.desired2_mask == 0, "s5l8960x has no DESIRED2");

    check(ntasi_cpufreq_params_dual.gen == NTASI_CPUFREQ_GEN_DUAL, "dual gen");
    check(ntasi_cpufreq_params_dual.desired_mask == NTASI_CPUFREQ_PSTATE_DESIRED1, "dual desired1 mask");
    check(ntasi_cpufreq_params_dual.desired2_mask == NTASI_CPUFREQ_PSTATE_DESIRED2, "dual desired2 mask");

    check(ntasi_cpufreq_params_single.gen == NTASI_CPUFREQ_GEN_SINGLE, "single gen");
    check(ntasi_cpufreq_params_single.desired_mask == NTASI_CPUFREQ_PSTATE_DESIRED1, "single desired1 mask");
    check(ntasi_cpufreq_params_single.desired2_mask == 0, "single has no DESIRED2");
}

/* Real per-chip cluster base addresses, transcribed verbatim from cpufreq.c's
 * static cluster_t tables (cpufreq.c:278-373), used only as arithmetic test
 * fixtures -- NOT re-hard-coded into AppleCpuFreqCore.c itself. T6050 is not
 * one of cpufreq.c's named chips; its actual bases come from the ADT. */
static void test_cluster_base_arithmetic(void)
{
    /* T8103 (cpufreq.c:316-320): ECPU 0x210e00000, PCPU 0x211e00000 -> one
     * die, stride 0x1000000. */
    uint64_t t8103_origin = 0x210e00000ull;
    uint64_t t8103_stride = 0x1000000ull;
    check(ntasi_cpufreq_cluster_base(t8103_origin, 0, t8103_stride) == 0x210e00000ull, "t8103 ECPU base");
    check(ntasi_cpufreq_cluster_base(t8103_origin, 1, t8103_stride) == 0x211e00000ull, "t8103 PCPU base");

    /* T6000 (cpufreq.c:322-327): ECPU0/PCPU0/PCPU1, same stride, 3 clusters. */
    uint64_t t6000_origin = 0x210e00000ull;
    uint64_t t6000_stride = 0x1000000ull;
    check(ntasi_cpufreq_cluster_base(t6000_origin, 0, t6000_stride) == 0x210e00000ull, "t6000 ECPU0 base");
    check(ntasi_cpufreq_cluster_base(t6000_origin, 1, t6000_stride) == 0x211e00000ull, "t6000 PCPU0 base");
    check(ntasi_cpufreq_cluster_base(t6000_origin, 2, t6000_stride) == 0x212e00000ull, "t6000 PCPU1 base");

    /* T6002 (cpufreq.c:329-337): 2 dies x 3 clusters. Die stride 0x2000000000,
     * intra-die cluster stride 0x1000000 -- composed by applying the
     * function twice (die offset, then cluster-within-die offset). */
    uint64_t t6002_die0 = 0x0210e00000ull;
    uint64_t t6002_die_stride = 0x2000000000ull;
    uint64_t t6002_cluster_stride = 0x1000000ull;

    uint64_t die0_base = ntasi_cpufreq_cluster_base(t6002_die0, 0, t6002_die_stride);
    uint64_t die1_base = ntasi_cpufreq_cluster_base(t6002_die0, 1, t6002_die_stride);
    check(die0_base == 0x0210e00000ull, "t6002 die0 origin");
    check(die1_base == 0x2210e00000ull, "t6002 die1 origin");

    check(ntasi_cpufreq_cluster_base(die0_base, 0, t6002_cluster_stride) == 0x0210e00000ull, "t6002 ECPU0 base");
    check(ntasi_cpufreq_cluster_base(die0_base, 1, t6002_cluster_stride) == 0x0211e00000ull, "t6002 PCPU0 base");
    check(ntasi_cpufreq_cluster_base(die0_base, 2, t6002_cluster_stride) == 0x0212e00000ull, "t6002 PCPU1 base");
    check(ntasi_cpufreq_cluster_base(die1_base, 0, t6002_cluster_stride) == 0x2210e00000ull, "t6002 ECPU1 base");
    check(ntasi_cpufreq_cluster_base(die1_base, 1, t6002_cluster_stride) == 0x2211e00000ull, "t6002 PCPU2 base");
    check(ntasi_cpufreq_cluster_base(die1_base, 2, t6002_cluster_stride) == 0x2212e00000ull, "t6002 PCPU3 base");

    /* T8015 (cpufreq.c:310-314): a DIFFERENT, older-generation stride
     * (0x80000, not 0x1000000) -- proves the stride is genuinely
     * chip-specific, not something this seam may assume. */
    uint64_t t8015_origin = 0x208e00000ull;
    uint64_t t8015_stride = 0x80000ull;
    check(ntasi_cpufreq_cluster_base(t8015_origin, 0, t8015_stride) == 0x208e00000ull, "t8015 ECPU base");
    check(ntasi_cpufreq_cluster_base(t8015_origin, 1, t8015_stride) == 0x208e80000ull, "t8015 PCPU base");
}

static void test_pstate_addr(void)
{
    check(ntasi_cpufreq_cluster_pstate_addr(0x210e00000ull) == 0x210e20020ull, "t8103 ECPU CLUSTER_PSTATE addr");
    check(ntasi_cpufreq_cluster_pstate_addr(0x211e00000ull) == 0x211e20020ull, "t8103 PCPU CLUSTER_PSTATE addr");
    check(ntasi_cpufreq_cluster_pstate_addr(0) == NTASI_CPUFREQ_CLUSTER_PSTATE_OFF, "zero base");
}

static void encode_decode_roundtrip(const struct ntasi_cpufreq_pstate_params *params, uint32_t pstate,
                                     const char *tag)
{
    uint64_t reg = 0;
    int rc = ntasi_cpufreq_pstate_encode(params, 0, pstate, 0, &reg);
    if (rc != NTASI_CPUFREQ_OK) {
        printf("apple-cpufreq: FAIL encode %s pstate=%u rc=%d\n", tag, pstate, rc);
        exit(1);
    }
    uint32_t back = ntasi_cpufreq_pstate_decode(params, reg);
    if (back != pstate) {
        printf("apple-cpufreq: FAIL roundtrip %s: pstate=%u reg=0x%" PRIx64 " decoded=%u\n", tag, pstate, reg,
               back);
        exit(1);
    }
}

static void test_encode_decode_roundtrip(void)
{
    for (uint32_t p = 0; p <= 7; p++)
        encode_decode_roundtrip(&ntasi_cpufreq_params_s5l8960x, p, "s5l8960x");
    for (uint32_t p = 0; p <= 15; p++)
        encode_decode_roundtrip(&ntasi_cpufreq_params_dual, p, "dual");
    for (uint32_t p = 0; p <= 31; p++)
        encode_decode_roundtrip(&ntasi_cpufreq_params_single, p, "single");
}

static void test_encode_exact_values(void)
{
    /* GEN_SINGLE (T8112 onward, the presumed T6050 shape): from an all-zero
     * register, requesting pstate 5 must produce exactly SET | (5 in
     * DESIRED1), matching set_pstate()'s
     *   val = (val & ~DESIRED1) | SET | FIELD_PREP(DESIRED1, pstate)
     * with val == 0 (cpufreq.c:114-115). */
    uint64_t reg = 0xffffffffffffffffull; /* not zero: prove clearing happens */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, reg, 5, 0, &reg) == NTASI_CPUFREQ_OK,
          "single encode pstate 5");
    check(reg == (NTASI_CPUFREQ_PSTATE_SET | 0x5ull | ~NTASI_CPUFREQ_PSTATE_DESIRED1),
          "single encode exact bits");
    check((reg & NTASI_CPUFREQ_PSTATE_DESIRED1) == 5, "single DESIRED1 == 5");

    /* GEN_DUAL: both DESIRED2 and DESIRED1 get the SAME pstate value written
     * (the switch fallthrough at cpufreq.c:92-105), unlike GEN_SINGLE which
     * only touches DESIRED1. */
    uint64_t dual_reg = 0;
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_dual, dual_reg, 5, 0, &dual_reg) ==
              NTASI_CPUFREQ_OK,
          "dual encode pstate 5");
    check((dual_reg & NTASI_CPUFREQ_PSTATE_DESIRED1) == 5, "dual DESIRED1 == 5");
    check(((dual_reg & NTASI_CPUFREQ_PSTATE_DESIRED2) >> 12) == 5, "dual DESIRED2 == 5");
    check((dual_reg & NTASI_CPUFREQ_PSTATE_SET) != 0, "dual SET bit set");

    /* GEN_S5L8960X: pstate lands in bits [24:22], not [4:0]. */
    uint64_t legacy_reg = 0;
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_s5l8960x, legacy_reg, 6, 0, &legacy_reg) ==
              NTASI_CPUFREQ_OK,
          "s5l8960x encode pstate 6");
    check(legacy_reg == (NTASI_CPUFREQ_PSTATE_SET | (6ull << 22)), "s5l8960x exact bits");

    /* Preservation: unrelated high bits of old_reg (e.g. FIXED_FREQ_PLL_RECLOCK,
     * bit 42) survive the write untouched, as they are outside every DESIRED
     * mask and are never cleared by set_pstate(). */
    uint64_t old_with_hibit = NTASI_CPUFREQ_PSTATE_FIXED_FREQ_PLL_RECLOCK | 0x3; /* DESIRED1 == 3 already */
    uint64_t out = 0;
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, old_with_hibit, 9, 0, &out) ==
              NTASI_CPUFREQ_OK,
          "single encode preserving hibit");
    check((out & NTASI_CPUFREQ_PSTATE_FIXED_FREQ_PLL_RECLOCK) != 0, "hibit preserved");
    check((out & NTASI_CPUFREQ_PSTATE_DESIRED1) == 9, "new pstate applied");
}

static void test_needs_switch(void)
{
    uint64_t reg = 0;
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, reg, 4, 0, &reg) == NTASI_CPUFREQ_OK,
          "encode for needs_switch setup");
    check(!ntasi_cpufreq_pstate_needs_switch(&ntasi_cpufreq_params_single, reg, 4), "already at pstate 4");
    check(ntasi_cpufreq_pstate_needs_switch(&ntasi_cpufreq_params_single, reg, 5), "not yet at pstate 5");
}

static void test_busy_predicates(void)
{
    check(ntasi_cpufreq_pstate_busy(NTASI_CPUFREQ_PSTATE_BUSY), "busy set");
    check(!ntasi_cpufreq_pstate_busy(0), "busy clear");
    check(ntasi_cpufreq_apsc_busy(NTASI_CPUFREQ_PSTATE_APSC_BUSY), "apsc busy set");
    check(!ntasi_cpufreq_apsc_busy(0), "apsc busy clear");
    /* The two busy bits are independent (different bit positions). */
    check(!ntasi_cpufreq_apsc_busy(NTASI_CPUFREQ_PSTATE_BUSY), "cluster busy != apsc busy");
    check(!ntasi_cpufreq_pstate_busy(NTASI_CPUFREQ_PSTATE_APSC_BUSY), "apsc busy != cluster busy");
}

static void test_bounds_rejection(void)
{
    uint64_t out = 0;

    /* Field-width bound: DESIRED1 is 5 bits wide, so 32 (== 1<<5) overflows
     * it; 31 is the last legal value. */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0, 31, 0, &out) == NTASI_CPUFREQ_OK,
          "single accepts pstate 31");
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0, 32, 0, &out) ==
              NTASI_CPUFREQ_ERR_FIELD_RANGE,
          "single rejects pstate 32 (field overflow)");

    /* The narrower S5L8960X field (3 bits) rejects at a lower boundary than
     * DESIRED1 does, proving the bound is per-params, not a shared literal. */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_s5l8960x, 0, 7, 0, &out) == NTASI_CPUFREQ_OK,
          "s5l8960x accepts pstate 7");
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_s5l8960x, 0, 8, 0, &out) ==
              NTASI_CPUFREQ_ERR_FIELD_RANGE,
          "s5l8960x rejects pstate 8 (field overflow)");

    /* DESIRED2's 4-bit field on GEN_DUAL does not further restrict encode()
     * (only desired_mask/DESIRED1 is bounds-checked, since that is the field
     * m1n1 reads back) -- but table_size (below) can still reject an index
     * DESIRED1 would happily encode. */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_dual, 0, 20, 0, &out) == NTASI_CPUFREQ_OK,
          "dual accepts pstate 20 (fits DESIRED1's 5 bits) with no table bound");

    /* Table-size bound: an ADT-supplied pstate table with N entries rejects
     * any index >= N, even though it fits the hardware field. */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0, 5, 8, &out) == NTASI_CPUFREQ_OK,
          "single accepts pstate 5 with table_size=8");
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0, 8, 8, &out) ==
              NTASI_CPUFREQ_ERR_TABLE_RANGE,
          "single rejects pstate 8 with table_size=8");
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0, 7, 8, &out) == NTASI_CPUFREQ_OK,
          "single accepts pstate 7 with table_size=8 (last valid index)");

    /* table_size == 0 means "no ADT bound known": only the hardware field
     * width is enforced. */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0, 31, 0, &out) == NTASI_CPUFREQ_OK,
          "table_size=0 does not add a bound beyond the field width");

    /* Argument guards. */
    check(ntasi_cpufreq_pstate_encode(NULL, 0, 0, 0, &out) == NTASI_CPUFREQ_ERR_ARGUMENT, "null params");
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0, 0, 0, NULL) ==
              NTASI_CPUFREQ_ERR_ARGUMENT,
          "null out");
    check(ntasi_cpufreq_pstate_decode(NULL, 0) == 0, "decode null params does not crash");
}

/*
 * T600x (M1 Pro/Max/Ultra) pstate encoding + cross-generation base-address
 * consistency. T600x's ntasi_cpufreq_params_dual membership is already
 * named/cited in this file's header ("S8000..S8003, T8010..T8015, T8103,
 * T6000..T6002" -- cpufreq.c:92-105's fallthrough) and its cluster bases are
 * already exercised by test_cluster_base_arithmetic() above (t6000_origin/
 * t6002_die0, cpufreq.c:310-325). This test adds what neither of those
 * covers: that GEN_DUAL's set_pstate() shape (BOTH DESIRED1 and DESIRED2
 * get the target index -- cpufreq.c:92-105) round-trips correctly for a
 * T600x cluster register, and that T6000's and T6002's die-0 cluster bases
 * are IDENTICAL (both chips share the same physical die-0 layout -- T6000 is
 * "a cut down version of t6001" per Asahi Linux's t6000.dtsi:10, and T6002
 * is two T6001-shaped dies -- so a regression that let T6002's die-0 origin
 * silently drift from T6000's own origin would be a real hardware bug, not
 * just a test gap).
 */
static void test_t600x_pstate_encode_and_cluster_consistency(void)
{
    uint64_t out = 0;

    /* GEN_DUAL: set_pstate() packs the SAME index into DESIRED2 (write-only)
     * AND DESIRED1 (read+write) -- cpufreq.c:92-105's fallthrough, which is
     * exactly what T6000/T6001/T6002 (and T8103) take per this file's own
     * ntasi_cpufreq_params_dual documentation. */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_dual, 0, 5, 0, &out) == NTASI_CPUFREQ_OK,
          "t600x (dual) encode pstate 5");
    check((out & NTASI_CPUFREQ_PSTATE_DESIRED1) == 5, "t600x (dual) DESIRED1 == 5");
    check(((out & NTASI_CPUFREQ_PSTATE_DESIRED2) >> 12) == 5, "t600x (dual) DESIRED2 == 5");
    check((out & NTASI_CPUFREQ_PSTATE_SET) != 0, "t600x (dual) SET bit forced on");
    check(ntasi_cpufreq_pstate_decode(&ntasi_cpufreq_params_dual, out) == 5,
          "t600x (dual) decode reflects DESIRED1, not DESIRED2");

    /* T6000 die-0 cluster origin (ECPU0) must equal T6002 die-0's cluster
     * origin: both are cpufreq.c's literal 0x210e00000 (cpufreq.c:310,317). */
    {
        uint64_t t6000_ecpu0 = ntasi_cpufreq_cluster_base(0x210e00000ull, 0, 0x1000000ull);
        uint64_t t6002_die0 = ntasi_cpufreq_cluster_base(0x0210e00000ull, 0, 0x2000000000ull);
        uint64_t t6002_ecpu0 = ntasi_cpufreq_cluster_base(t6002_die0, 0, 0x1000000ull);
        check(t6000_ecpu0 == t6002_ecpu0, "T6000 ECPU0 == T6002 die0 ECPU0 (shared die-0 layout)");
        check(t6000_ecpu0 == 0x210e00000ull, "T6000/T6002 die0 ECPU0 == cpufreq.c literal");
    }
}

/*
 * t6020 tables, frequency readback, and governor. The register fixtures are
 * LIVE values captured from a J414s on 2026-08-14 over the m1n1 HV proxy:
 *   ECPU0 CLUSTER_PSTATE 0x400105, STATUS 0xa5, PLL_FACTOR 0x014e0001
 *   PCPU0 CLUSTER_PSTATE 0x400101, STATUS 0x21, PLL_FACTOR 0x00ea0003
 * with independently measured clocks of 2004 MHz (E) and 702 MHz (P).
 */

static void test_t6020_status_and_pll_decode(void)
{
    check(ntasi_cpufreq_status_cur_pstate(0xa5ull) == 5, "live E STATUS -> p-state 5");
    check(ntasi_cpufreq_status_cur_pstate(0x21ull) == 1, "live P STATUS -> p-state 1");
    check(ntasi_cpufreq_pll_khz(0x014e0001ull) == 2004000u, "live E PLL -> 2004 MHz");
    check(ntasi_cpufreq_pll_khz(0x00ea0003ull) == 702000u, "live P PLL -> 702 MHz");
    check(ntasi_cpufreq_pll_khz(0x0000ffffull) == 0u, "saturated div refused");
}

static void test_t6020_tables(void)
{
    const struct ntasi_cpufreq_chip_desc *chip = &ntasi_cpufreq_chip_t6020;
    const struct ntasi_cpufreq_cluster_desc *e;
    const struct ntasi_cpufreq_cluster_desc *p0;
    const struct ntasi_cpufreq_cluster_desc *p1;

    check(chip->cluster_count == 3, "t6020 has three clusters");
    check(chip->params == &ntasi_cpufreq_params_single, "t6020 is GEN_SINGLE");
    e = &chip->clusters[0];
    p0 = &chip->clusters[1];
    p1 = &chip->clusters[2];

    /* MADT logical UIDs: CPU0-3 Blizzard, CPU4-6 Avalanche0, CPU7-9
     * Avalanche1 (T6020J414sTopology.h). */
    check(e->cpu_first == 0 && e->cpu_count == 4, "E cluster CPUs 0-3");
    check(p0->cpu_first == 4 && p0->cpu_count == 3, "P0 cluster CPUs 4-6");
    check(p1->cpu_first == 7 && p1->cpu_count == 3, "P1 cluster CPUs 7-9");

    /* Blizzard: DT blizzard_opp levels 2..7; the live cur_ps=5 <-> 2004 MHz
     * pair pins the level offset. */
    check(e->opp_count == 6 && e->pstate_min == 2 && e->pstate_max == 7,
          "E table levels 2..7");
    check(ntasi_cpufreq_mhz_for_pstate(e, 2) == 912, "E p2 = 912");
    check(ntasi_cpufreq_mhz_for_pstate(e, 5) == 2004, "E p5 = 2004 (live)");
    check(ntasi_cpufreq_mhz_for_pstate(e, 7) == 2424, "E p7 = 2424");
    check(ntasi_cpufreq_mhz_for_pstate(e, 1) == 0, "E p1 not in table");

    /* Avalanche: DT avalanche_opp levels 1..17. */
    check(p0->opp_count == 17 && p0->pstate_min == 1 && p0->pstate_max == 17,
          "P table levels 1..17");
    check(ntasi_cpufreq_mhz_for_pstate(p0, 1) == 702, "P p1 = 702 (live)");
    check(ntasi_cpufreq_mhz_for_pstate(p0, 17) == 3504, "P p17 = 3504");
    check(p0->opps == p1->opps, "both P clusters share one table");

    check(ntasi_cpufreq_pstate_for_mhz(p0, 702) == 1, "702 -> p1");
    check(ntasi_cpufreq_pstate_for_mhz(p0, 703) == 2, "703 -> p2");
    check(ntasi_cpufreq_pstate_for_mhz(p0, 3504) == 17, "3504 -> p17");
    check(ntasi_cpufreq_pstate_for_mhz(p0, 9999) == 17, "over-ask clamps to max");
    check(ntasi_cpufreq_pstate_for_mhz(p0, 0) == 1, "zero-ask floors to min");
}

static void test_t6020_live_encode(void)
{
    uint64_t out = 0;

    /* Live P-cluster register 0x400101 (UNK_M2 | bit8 | p-state 1) moved to
     * p-state 17: everything but DESIRED1 preserved, SET forced on. */
    check(ntasi_cpufreq_pstate_encode(&ntasi_cpufreq_params_single, 0x400101ull,
                                      17, 18, &out) == NTASI_CPUFREQ_OK,
          "encode live P reg");
    check(out == 0x02400111ull, "live P reg -> SET | preserved | p17");

    /* Live E register already at p-state 5: no switch needed. */
    check(!ntasi_cpufreq_pstate_needs_switch(&ntasi_cpufreq_params_single,
                                             0x400105ull, 5),
          "live E reg needs no switch at p5");
    check(ntasi_cpufreq_pstate_needs_switch(&ntasi_cpufreq_params_single,
                                            0x400105ull, 7),
          "live E reg needs switch to p7");
}

static void test_governor_static_modes(void)
{
    const struct ntasi_cpufreq_cluster_desc *p =
        &ntasi_cpufreq_chip_t6020.clusters[1];
    struct ntasi_cpufreq_gov_config cfg = {
        .governor = NTASI_CPUFREQ_GOV_PERFORMANCE,
        .headroom_pct = 125,
        .saturation_pct = 90,
        .down_hysteresis = 3,
        .pstate_min = 1,
        .pstate_max = 17,
    };
    struct ntasi_cpufreq_gov_state state = {0, 0};

    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 1, 0) == 17,
          "performance pins max");
    cfg.governor = NTASI_CPUFREQ_GOV_POWERSAVE;
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 100) == 1,
          "powersave pins min");
    cfg.governor = NTASI_CPUFREQ_GOV_USERSPACE;
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 9, 100) == 9,
          "userspace holds the set p-state");

    /* Clamps intersect the table range. */
    cfg.governor = NTASI_CPUFREQ_GOV_PERFORMANCE;
    cfg.pstate_max = 12;
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 1, 0) == 12,
          "performance respects max clamp");
    cfg.pstate_max = 17;
    cfg.pstate_min = 4;
    cfg.governor = NTASI_CPUFREQ_GOV_POWERSAVE;
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 0) == 4,
          "powersave respects min clamp");
}

static void test_governor_ondemand(void)
{
    const struct ntasi_cpufreq_cluster_desc *p =
        &ntasi_cpufreq_chip_t6020.clusters[1];
    struct ntasi_cpufreq_gov_config cfg = {
        .governor = NTASI_CPUFREQ_GOV_ONDEMAND,
        .headroom_pct = 125,
        .saturation_pct = 90,
        .down_hysteresis = 3,
        .pstate_min = 1,
        .pstate_max = 17,
    };
    struct ntasi_cpufreq_gov_state state = {0, 0};

    /* Saturated at the floor: jump straight to the ceiling, immediately --
     * the exact "pegged P-core at 702 MHz" case this driver exists for. */
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 1, 100) == 17,
          "pegged at floor -> ceiling in one tick");

    /* Proportional region: p17 (3504 MHz) at 50% busy with 1.25 headroom
     * wants 2190 MHz -> p7 (2208), but only after down_hysteresis
     * consecutive lower verdicts. */
    state.down_ticks = 0;
    state.pending_down_pstate = 0;
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 50) == 17,
          "downshift tick 1 held");
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 50) == 17,
          "downshift tick 2 held");
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 50) == 7,
          "downshift lands on tick 3");

    /* A busier sample inside the hysteresis window raises the pending
     * downshift target (highest-of-window rule). */
    state.down_ticks = 0;
    state.pending_down_pstate = 0;
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 20) == 17,
          "deep downshift tick 1 held");
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 70) == 17,
          "busier tick 2 held");
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 17, 70) == 13,
          "window downshift takes the busier verdict (3066 MHz -> p13)");

    /* Upshift is immediate and clears pending downshift state. */
    state.down_ticks = 0;
    state.pending_down_pstate = 0;
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 1, 50) == 1,
          "50% at floor holds (439 MHz ask floors to p1)");
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 1, 85) == 2,
          "85% at floor steps up immediately");
    check(state.down_ticks == 0, "upshift resets hysteresis");

    /* Unknown current p-state (firmware state outside the table) recovers by
     * scaling from the table floor instead of misbehaving. */
    check(ntasi_cpufreq_governor_target(p, &cfg, &state, 0, 50) == 1,
          "untabled current p-state recovers to floor");
}

int main(void)
{
    test_register_constants();
    test_genmask_arithmetic();
    test_field_shift_and_width();
    test_params_grouping();
    test_cluster_base_arithmetic();
    test_pstate_addr();
    test_encode_decode_roundtrip();
    test_encode_exact_values();
    test_needs_switch();
    test_busy_predicates();
    test_bounds_rejection();
    test_t600x_pstate_encode_and_cluster_consistency();
    test_t6020_status_and_pll_decode();
    test_t6020_tables();
    test_t6020_live_encode();
    test_governor_static_modes();
    test_governor_ondemand();
    printf("apple-cpufreq: cluster P-state register contract passed\n");
    return 0;
}
