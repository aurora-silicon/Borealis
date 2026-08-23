/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_time.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void check_value(uint64_t raw, uint64_t expected, const char *message)
{
    uint64_t value = UINT64_C(0xfeedfacecafebeef);

    check(ntasi_agx_t6020_ticks_to_ns(raw, &value) == NTASI_AGX_TIME_OK &&
              value == expected,
          message);
}

static void test_source_constants_and_vectors(void)
{
    check(NTASI_AGX_T6020_COUNTER_HZ == UINT32_C(24000000),
          "T6020 counter is source-pinned to 24 MHz");
    check(NTASI_AGX_T6020_TIME_GCD == UINT32_C(8000000) &&
              NTASI_AGX_T6020_TIME_NUMERATOR == UINT32_C(125) &&
              NTASI_AGX_T6020_TIME_DENOMINATOR == UINT32_C(3),
          "24 MHz to nanoseconds reduces exactly to 125/3");

    check_value(0, 0, "zero counter");
    check_value(1, 41, "first fractional tick floors to 41 ns");
    check_value(2, 83, "second fractional tick floors to 83 ns");
    check_value(3, 125, "three ticks equal exactly 125 ns");
    check_value(4, 166, "reduced ratio repeats after denominator");
    check_value(UINT64_C(23999999), UINT64_C(999999958),
                "one tick before one second");
    check_value(UINT64_C(24000000), UINT64_C(1000000000),
                "24 million ticks equal one second");
    check_value(UINT64_C(72000000), UINT64_C(3000000000),
                "72 million ticks equal three seconds");
}

static void test_exhaustive_reduced_ratio(void)
{
    uint64_t expected = 0;
    uint64_t raw;

    /* Exhaust every residue/carry transition across 196,608 consecutive
     * ticks. The exact floor sequence advances 41,42,42 ns per group. */
    for (raw = 0; raw < UINT64_C(196608); raw++) {
        uint64_t value = UINT64_MAX;

        check(ntasi_agx_t6020_ticks_to_ns(raw, &value) ==
                  NTASI_AGX_TIME_OK &&
                  value == expected,
              "exhaustive 125/3 floor sequence");
        expected += raw % 3u == 0u ? 41u : 42u;
    }
}

static void test_large_exact_values_and_overflow(void)
{
    /* UINT64_MAX / 125 = 147573952589676412 remainder 115. All three
     * possible /3 residues still fit; the following counter does not. */
    const uint64_t max_raw = UINT64_C(442721857769029238);
    uint64_t output;

    check_value(UINT64_C(442721857769029236),
                UINT64_C(18446744073709551500),
                "largest whole quotient before fractional tail");
    check_value(UINT64_C(442721857769029237),
                UINT64_C(18446744073709551541),
                "largest quotient residue one");
    check_value(max_raw, UINT64_C(18446744073709551583),
                "largest representable nanosecond result");

    output = UINT64_C(0x0123456789abcdef);
    check(ntasi_agx_t6020_ticks_to_ns(max_raw + 1u, &output) ==
                  NTASI_AGX_TIME_ERR_OVERFLOW &&
              output == UINT64_C(0x0123456789abcdef),
          "first overflowing counter rejects without output mutation");
    output = UINT64_C(0xfedcba9876543210);
    check(ntasi_agx_t6020_ticks_to_ns(UINT64_MAX, &output) ==
                  NTASI_AGX_TIME_ERR_OVERFLOW &&
              output == UINT64_C(0xfedcba9876543210),
          "maximum counter rejects without output mutation");
    check(ntasi_agx_t6020_ticks_to_ns(0, NULL) ==
              NTASI_AGX_TIME_ERR_ARGUMENT,
          "null output rejects");
}

int main(void)
{
    test_source_constants_and_vectors();
    test_exhaustive_reduced_ratio();
    test_large_exact_values_and_overflow();
    puts("agx-time-core tests passed");
    return 0;
}
