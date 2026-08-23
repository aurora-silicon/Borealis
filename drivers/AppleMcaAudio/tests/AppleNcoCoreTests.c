/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleNcoCore.
 *
 * The LFSR round-trip and the "programmed rate reads back as the requested
 * rate" tests are the reason this core is separate.  A plain `div / 4` in the
 * COARSE field produces a wrong output clock that is extremely hard to diagnose
 * from the audio end, and the tests below would catch exactly that mistake.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleNcoCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static struct ntasi_nco_tables tbl;

static void test_geometry(void)
{
    check(ntasi_nco_channel_offset(0) == 0x0000);
    check(ntasi_nco_channel_offset(1) == 0x4000);
    check(ntasi_nco_channel_offset(3) == 0xc000);
    check(ntasi_nco_channel_offset(4) == 0x10000);
    /* 5 channels of 0x4000 exactly fill the declared T6020 window. */
    check(ntasi_nco_channel_offset(NTASI_NCO_T6020_CHANNELS - 1) +
              NTASI_NCO_CHANNEL_STRIDE ==
          NTASI_NCO_T6020_WINDOW);
    /* MCA uses channels 0..3, one per cluster; the 5th exists but is unused. */
    check(NTASI_NCO_T6020_CHANNELS >= 4);
}

static void test_lfsr_table_is_a_permutation(void)
{
    unsigned int i;
    unsigned char seen[NTASI_NCO_LFSR_TBLSIZE];

    ntasi_nco_compute_tables(&tbl);

    /* fwd must be injective over [0, LFSR_PERIOD] and inv must invert it. */
    memset(seen, 0, sizeof(seen));
    for (i = 0; i <= NTASI_NCO_LFSR_PERIOD; i++) {
        uint16_t s = tbl.fwd[i];

        check(s < NTASI_NCO_LFSR_TBLSIZE);
        check(seen[s] == 0);
        seen[s] = 1;
        check(tbl.inv[s] == i);
    }

    /* Zero is special-cased both ways. */
    check(tbl.fwd[0] == 0);
    check(tbl.inv[0] == 0);

    /* A plain identity table would pass nothing below; make sure the encoding
     * really is non-trivial (otherwise the LFSR was not applied at all). */
    {
        unsigned int identity = 0;
        for (i = 0; i <= NTASI_NCO_LFSR_PERIOD; i++)
            if (tbl.fwd[i] == i)
                identity++;
        check(identity < 8); /* a permutation has few fixed points; not ~2048 */
    }

    check(NTASI_NCO_LFSR_POLY == 0xa01);
    check(NTASI_NCO_LFSR_INIT == 0x7ff);
    check(NTASI_NCO_LFSR_PERIOD == 2047);
    check(NTASI_NCO_LFSR_TBLSIZE == 2048);
    check(NTASI_NCO_COARSE_DIV_OFFSET == 2);
}

static void test_div_range_and_roundtrip(void)
{
    uint32_t reg = 0, back = 0;
    uint32_t d;

    ntasi_nco_compute_tables(&tbl);

    /* coarse = div / 4 must be within [2, 2050). */
    check(ntasi_nco_div_out_of_range(0));
    check(ntasi_nco_div_out_of_range(7));   /* coarse 1 */
    check(!ntasi_nco_div_out_of_range(8));  /* coarse 2, the minimum */
    check(!ntasi_nco_div_out_of_range(173));
    check(!ntasi_nco_div_out_of_range(8199));  /* coarse 2049 */
    check(ntasi_nco_div_out_of_range(8200));   /* coarse 2050 */

    check(ntasi_nco_div_translate(&tbl, 7, &reg) == NTASI_NCO_ERR_RANGE);
    check(ntasi_nco_div_translate(&tbl, 8200, &reg) == NTASI_NCO_ERR_RANGE);
    check(ntasi_nco_div_translate(NULL, 173, &reg) == NTASI_NCO_ERR_ARGUMENT);

    /* Round-trip every representable divisor. */
    for (d = 8; d < 8200; d++) {
        check(ntasi_nco_div_translate(&tbl, d, &reg) == NTASI_NCO_OK);
        /* No bits outside the two declared fields. */
        check((reg & ~(NTASI_NCO_DIV_COARSE_MASK | NTASI_NCO_DIV_FINE_MASK)) == 0);
        check(ntasi_nco_div_translate_inv(&tbl, reg, &back) == NTASI_NCO_OK);
        if (back != d) {
            printf("FAIL div roundtrip: %u -> 0x%x -> %u\n", d, reg, back);
            failures++;
            break;
        }
    }

    /* The COARSE field really is LFSR-encoded, not the raw coarse value: for
     * the speaker case coarse == 43 but the field is not 43. */
    check(ntasi_nco_div_translate(&tbl, 173, &reg) == NTASI_NCO_OK);
    check(((reg & NTASI_NCO_DIV_COARSE_MASK) >> NTASI_NCO_DIV_COARSE_SHIFT) != 43u);
    check((reg & NTASI_NCO_DIV_FINE_MASK) == 1u); /* 173 % 4 */
}

static void test_speaker_rate_arithmetic(void)
{
    struct ntasi_nco_rate_regs r;
    uint64_t back = 0;

    ntasi_nco_compute_tables(&tbl);

    /*
     * The J414s speaker array at 48 kHz: bclk_ratio 256 -> 12.288 MHz from a
     * 1.068 GHz reference.  Hand-computed in
     * drivers/AppleMcaAudio/README.md section 6:
     *   div  = 2*1068000000 / 12288000 = 173
     *   inc1 = 2136000000 - 173*12288000 = 10176000
     *   inc2 = 10176000 - 12288000 = -2112000 -> 0xFFDFC600
     */
    check(ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ, 12288000, &r) ==
          NTASI_NCO_OK);
    check(r.raw_div == 173);
    check(r.inc1 == 10176000u);
    check(r.inc2 == 0xFFDFC600u);
    check(r.accinit == NTASI_NCO_ACCINIT_VALUE);
    check(r.accinit == 0x80000000u);

    /* And the register set must read back as the rate we asked for. */
    check(ntasi_nco_recalc_rate(&tbl, NTASI_NCO_J414S_REF_HZ, &r, &back) == NTASI_NCO_OK);
    check(back == 12288000u);
}

static void test_rate_roundtrip_over_the_audio_matrix(void)
{
    /* Every rate/ratio combination the amps and MCA actually support. */
    static const uint32_t rates[] = { 44100, 48000, 88200, 96000 };
    static const uint32_t ratios[] = { 64, 128, 256 };
    unsigned int i, j;

    ntasi_nco_compute_tables(&tbl);

    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        for (j = 0; j < sizeof(ratios) / sizeof(ratios[0]); j++) {
            uint64_t target = (uint64_t)rates[i] * ratios[j];
            struct ntasi_nco_rate_regs r;
            uint64_t back = 0;
            int rc;

            if (target > 24576000u)
                continue; /* above MACAUDIO_MAX_BCLK_FREQ; not a valid request */

            rc = ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ, target, &r);
            if (rc != NTASI_NCO_OK) {
                printf("FAIL nco cannot program %llu Hz (rc=%d)\n",
                       (unsigned long long)target, rc);
                failures++;
                continue;
            }

            check(ntasi_nco_recalc_rate(&tbl, NTASI_NCO_J414S_REF_HZ, &r, &back) ==
                  NTASI_NCO_OK);
            /*
             * The NCO is a fractional divider, so the read-back is not always
             * bit-exact; require it within 1 Hz, which for a 12 MHz bit clock
             * is far tighter than any audio requirement.
             */
            if (back > target ? (back - target) > 1 : (target - back) > 1) {
                printf("FAIL nco rate %llu Hz reads back as %llu Hz\n",
                       (unsigned long long)target, (unsigned long long)back);
                failures++;
            }
        }
    }
}

static void test_rate_validity_conditions(void)
{
    struct ntasi_nco_rate_regs r;

    ntasi_nco_compute_tables(&tbl);

    check(ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ, 0, &r) ==
          NTASI_NCO_ERR_RATE);
    check(ntasi_nco_compute_rate_regs(&tbl, 0, 12288000, &r) == NTASI_NCO_ERR_RATE);
    check(ntasi_nco_compute_rate_regs(NULL, NTASI_NCO_J414S_REF_HZ, 12288000, &r) ==
          NTASI_NCO_ERR_ARGUMENT);
    check(ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ, 12288000, NULL) ==
          NTASI_NCO_ERR_ARGUMENT);

    /* A rate above parent/2 gives coarse < 2 and must be refused, not wrapped. */
    check(ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ,
                                      NTASI_NCO_J414S_REF_HZ, &r) == NTASI_NCO_ERR_RANGE);

    /* A rate below the low limit gives coarse >= 2050. */
    check(ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ, 1000, &r) ==
          NTASI_NCO_ERR_RANGE);

    /* recalc must refuse the sets Linux returns 0 for. */
    {
        struct ntasi_nco_rate_regs bad;
        uint64_t out = 0;

        check(ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ, 12288000, &bad) ==
              NTASI_NCO_OK);

        bad.inc1 = 0x80000000u; /* inc1 >= 2^31 */
        check(ntasi_nco_recalc_rate(&tbl, NTASI_NCO_J414S_REF_HZ, &bad, &out) ==
              NTASI_NCO_ERR_DECODE);

        check(ntasi_nco_compute_rate_regs(&tbl, NTASI_NCO_J414S_REF_HZ, 12288000, &bad) ==
              NTASI_NCO_OK);
        bad.inc2 = 0x1000u; /* inc2 < 2^31 */
        check(ntasi_nco_recalc_rate(&tbl, NTASI_NCO_J414S_REF_HZ, &bad, &out) ==
              NTASI_NCO_ERR_DECODE);

        bad.inc1 = 0;
        bad.inc2 = 0;
        check(ntasi_nco_recalc_rate(&tbl, NTASI_NCO_J414S_REF_HZ, &bad, &out) ==
              NTASI_NCO_ERR_DECODE);
    }
}

static void test_rate_limits(void)
{
    uint64_t lo = 0, hi = 0;

    ntasi_nco_rate_limits(NTASI_NCO_J414S_REF_HZ, &lo, &hi);
    check(hi == NTASI_NCO_J414S_REF_HZ / 2);
    check(lo == NTASI_NCO_J414S_REF_HZ / (2 + 2048) + 1);
    check(lo < hi);

    /* Every audio rate we care about must sit inside the limits. */
    check(12288000u < hi && 12288000u > lo);
    check(3072000u < hi && 3072000u > lo);
    check(24576000u < hi && 24576000u > lo);

    /* NULL out-pointers are tolerated. */
    ntasi_nco_rate_limits(NTASI_NCO_J414S_REF_HZ, NULL, NULL);
}

static void test_register_offsets(void)
{
    check(NTASI_NCO_REG_CTRL == 0x00);
    check(NTASI_NCO_REG_DIV == 0x04);
    check(NTASI_NCO_REG_INC1 == 0x08);
    check(NTASI_NCO_REG_INC2 == 0x0c);
    check(NTASI_NCO_REG_ACCINIT == 0x10);
    /* All five registers fit the declared 20-byte per-channel region. */
    check(NTASI_NCO_REG_ACCINIT + 4 == NTASI_NCO_CHANNEL_REGSIZE);
    check(NTASI_NCO_CTRL_ENABLE == 0x80000000u);
    /* The two DIV fields must not overlap. */
    check((NTASI_NCO_DIV_COARSE_MASK & NTASI_NCO_DIV_FINE_MASK) == 0);
    check(NTASI_NCO_J414S_REF_HZ == 1068000000u);
}

int main(void)
{
    test_geometry();
    test_register_offsets();
    test_lfsr_table_is_a_permutation();
    test_div_range_and_roundtrip();
    test_speaker_rate_arithmetic();
    test_rate_roundtrip_over_the_audio_matrix();
    test_rate_validity_conditions();
    test_rate_limits();

    if (failures != 0) {
        printf("apple-nco: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-nco: NCO clock contract and LFSR encoding passed\n");
    return 0;
}
