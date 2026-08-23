/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic3_platform.h"
#include "../aic3_runtime.h"

#include <assert.h>
#include <stdio.h>

static struct ntasi_aic3_layout t6050_layout(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    return layout;
}

static void test_line_begin_and_eoi(void)
{
    struct ntasi_aic3_layout layout = t6050_layout();
    struct ntasi_aic3_active_event active = {0};
    struct ntasi_aic3_begin_result begin;
    struct ntasi_aic3_eoi_operation eoi;

    assert(ntasi_aic3_begin_event(&layout, UINT32_C(0x000102be),
                                  &active, &begin) == NTASI_AIC3_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC3_BEGIN_LINE);
    assert(begin.flat_irq == 702);
    assert(active.valid && active.raw_event == UINT32_C(0x000102be));

    assert(ntasi_aic3_begin_event(&layout, UINT32_C(0x00010001),
                                  &active, &begin) == NTASI_AIC3_RUNTIME_ERR_ACTIVE);

    assert(ntasi_aic3_complete_event(&layout, &active, true, &eoi) ==
           NTASI_AIC3_RUNTIME_OK);
    assert(eoi.write_mask_clear);
    assert(eoi.address == UINT64_C(0x280414654));
    assert(eoi.value == UINT32_C(0x40000000));
    assert(!active.valid);
}

static void test_disabled_line_stays_masked(void)
{
    struct ntasi_aic3_layout layout = t6050_layout();
    struct ntasi_aic3_active_event active = {0};
    struct ntasi_aic3_begin_result begin;
    struct ntasi_aic3_eoi_operation eoi;

    assert(ntasi_aic3_begin_event(&layout, UINT32_C(0x00010020),
                                  &active, &begin) == NTASI_AIC3_RUNTIME_OK);
    assert(ntasi_aic3_complete_event(&layout, &active, false, &eoi) ==
           NTASI_AIC3_RUNTIME_OK);
    assert(!eoi.write_mask_clear);
    assert(!active.valid);
}

static void test_spurious_ipi_and_invalid_events(void)
{
    struct ntasi_aic3_layout layout = t6050_layout();
    struct ntasi_aic3_active_event active = {0};
    struct ntasi_aic3_begin_result begin;

    assert(ntasi_aic3_begin_event(&layout, 0, &active, &begin) ==
           NTASI_AIC3_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC3_BEGIN_SPURIOUS && !active.valid);

    assert(ntasi_aic3_begin_event(&layout, UINT32_C(0x00040002),
                                  &active, &begin) == NTASI_AIC3_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC3_BEGIN_IPI && begin.ipi_reason == 2);
    assert(!active.valid);

    assert(ntasi_aic3_begin_event(&layout, UINT32_C(0x01010001),
                                  &active, &begin) == NTASI_AIC3_RUNTIME_ERR_EVENT);
    assert(ntasi_aic3_begin_event(&layout, UINT32_C(0x00010c20),
                                  &active, &begin) == NTASI_AIC3_RUNTIME_ERR_EVENT);
    assert(ntasi_aic3_begin_event(&layout, UINT32_C(0x00020001),
                                  &active, &begin) == NTASI_AIC3_RUNTIME_ERR_EVENT);
}

int main(void)
{
    test_line_begin_and_eoi();
    test_disabled_line_stays_masked();
    test_spurious_ipi_and_invalid_events();
    puts("aic3-runtime: event/EOI state machine passed");
    return 0;
}
