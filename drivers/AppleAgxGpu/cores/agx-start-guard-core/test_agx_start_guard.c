/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_start_guard.h"

#include <stdio.h>

static int failures;

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,         \
                    #condition);                                              \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static void test_absent_gate_allows_every_stage(void)
{
    struct ntasi_agx_start_stage_gate gate;

    ntasi_agx_start_stage_gate_init(&gate, false, UINT32_MAX);
    CHECK(!gate.present);
    CHECK(gate.max_stage == 0u);
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 0u));
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, UINT32_MAX));
    CHECK(!ntasi_agx_start_stage_gate_stops_at(&gate, UINT32_MAX));
}

static void test_present_gate_is_inclusive(void)
{
    struct ntasi_agx_start_stage_gate gate;

    ntasi_agx_start_stage_gate_init(&gate, true, 12u);
    CHECK(gate.present);
    CHECK(gate.max_stage == 12u);
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 0u));
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 12u));
    CHECK(!ntasi_agx_start_stage_gate_allows(&gate, 13u));
    CHECK(ntasi_agx_start_stage_gate_stops_at(&gate, 13u));
}

static void test_zero_gate_stops_first_nonzero_stage(void)
{
    struct ntasi_agx_start_stage_gate gate;

    ntasi_agx_start_stage_gate_init(&gate, true, 0u);
    CHECK(ntasi_agx_start_stage_gate_allows(&gate, 0u));
    CHECK(ntasi_agx_start_stage_gate_stops_at(&gate, 1u));
}

static void test_null_gate_fails_open(void)
{
    ntasi_agx_start_stage_gate_init(NULL, true, 0u);
    CHECK(ntasi_agx_start_stage_gate_allows(NULL, UINT32_MAX));
    CHECK(!ntasi_agx_start_stage_gate_stops_at(NULL, UINT32_MAX));
}

int main(void)
{
    test_absent_gate_allows_every_stage();
    test_present_gate_is_inclusive();
    test_zero_gate_stops_first_nonzero_stage();
    test_null_gate_fails_open();

    if (failures != 0) {
        printf("agx-stage-gate-core: %d check(s) failed\n", failures);
        return 1;
    }
    printf("agx-stage-gate-core: all checks passed\n");
    return 0;
}
