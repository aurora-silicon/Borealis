/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic3_layout.h"
#include "../aic3_platform.h"

#include <assert.h>
#include <stdio.h>

static void test_t6050_layout(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(layout.config_offset == UINT32_C(0x10000));
    assert(layout.sw_set_offset == UINT32_C(0x14000));
    assert(layout.sw_clear_offset == UINT32_C(0x14200));
    assert(layout.mask_set_offset == UINT32_C(0x14400));
    assert(layout.mask_clear_offset == UINT32_C(0x14600));
    assert(layout.hw_state_offset == UINT32_C(0x14800));
    assert(layout.computed_die_stride == UINT32_C(0x4a00));
    assert(layout.event_address == UINT64_C(0x280440000));
}

static void test_irq_702_mask_clear(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;
    uint64_t address;
    uint32_t bit;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(ntasi_aic3_bank_address(&layout, NTASI_AIC3_MASK_CLEAR, 702,
                                   &address, &bit) == NTASI_AIC3_OK);
    assert(address == UINT64_C(0x280414654));
    assert(bit == UINT32_C(0x40000000));
}

static void test_ranges_and_event(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;
    struct ntasi_aic3_event event;
    uint64_t address;
    uint32_t bit;
    uint32_t die;
    uint32_t irq;

    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_OK);
    assert(ntasi_aic3_decode_irq(&layout, 3103, &die, &irq) == NTASI_AIC3_OK);
    assert(die == 0 && irq == 3103);
    assert(ntasi_aic3_decode_irq(&layout, 3104, &die, &irq) == NTASI_AIC3_ERR_RANGE);
    assert(ntasi_aic3_decode_irq(&layout, 4096, &die, &irq) == NTASI_AIC3_ERR_RANGE);
    assert(ntasi_aic3_bank_address(&layout, NTASI_AIC3_MASK_SET, 3103,
                                   &address, &bit) == NTASI_AIC3_OK);
    assert(bit == UINT32_C(0x80000000));

    event = ntasi_aic3_decode_event(UINT32_C(0x020102be));
    assert(event.die == 2);
    assert(event.type == NTASI_AIC3_EVENT_TYPE_HW);
    assert(event.irq == 702);
}

static void test_rejects_bad_contracts(void)
{
    struct ntasi_aic3_csrt_v1 csrt = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_layout layout;

    csrt.signature = 0;
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_ERR_ABI);

    csrt = ntasi_aic3_t6050_fixture();
    csrt.nr_irq = csrt.max_irq + 1;
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_ERR_RANGE);

    csrt = ntasi_aic3_t6050_fixture();
    csrt.intmaskset_stride = UINT32_C(0x4800);
    assert(ntasi_aic3_layout_from_csrt(&csrt, &layout) == NTASI_AIC3_ERR_LAYOUT);
}

int main(void)
{
    test_t6050_layout();
    test_irq_702_mask_clear();
    test_ranges_and_event();
    test_rejects_bad_contracts();
    puts("aic3-core: all tests passed");
    return 0;
}
