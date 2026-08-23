/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic1_layout.h"
#include "../aic1_platform.h"
#include "../aic1_runtime.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    struct ntasi_aic1_csrt_v1 csrt = ntasi_aic1_t8103_m1_fixture();
    struct ntasi_aic1_layout layout;
    struct ntasi_aic1_active_event active = {0};
    struct ntasi_aic1_begin_result begin;
    struct ntasi_aic1_eoi_operation eoi;
    uint64_t address;
    uint32_t bit;

    assert(sizeof(csrt) == 144);
    assert(ntasi_aic1_layout_from_csrt(&csrt, &layout) == NTASI_AIC1_OK);
    assert(layout.event_address == UINT64_C(0x23b102004));
    assert(layout.nr_irq == 896 && layout.max_irq == 1024);
    assert(layout.main_cpu_count == 8);
    assert(ntasi_aic1_bank_address(&layout, NTASI_AIC1_MASK_CLEAR, 702,
                                   &address, &bit) == NTASI_AIC1_OK);
    assert(address == UINT64_C(0x23b1041d4));
    assert(bit == UINT32_C(0x40000000));
    assert(ntasi_aic1_target_address(&layout, 702, &address) == NTASI_AIC1_OK);
    assert(address == UINT64_C(0x23b103af8));
    assert(ntasi_aic1_validate_capabilities(&csrt, 896) == NTASI_AIC1_OK);

    assert(ntasi_aic1_begin_event(&layout, UINT32_C(0x000102be),
                                  &active, &begin) == NTASI_AIC1_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC1_BEGIN_LINE && begin.flat_irq == 702);
    assert(ntasi_aic1_complete_event(&layout, &active, UINT32_C(0x000102be),
                                     true, &eoi) == NTASI_AIC1_RUNTIME_OK);
    assert(eoi.write_mask_clear && eoi.address == UINT64_C(0x23b1041d4));
    assert(eoi.value == UINT32_C(0x40000000));

    assert(ntasi_aic1_begin_event(&layout, NTASI_AIC1_FIQ_GUEST_VIRT,
                                  &active, &begin) == NTASI_AIC1_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC1_BEGIN_LINE &&
           begin.flat_irq == NTASI_AIC1_LINE_TIMER_VIRT);
    assert(ntasi_aic1_begin_event(
               &layout, (NTASI_AIC1_EVENT_TYPE_IPI << 16) |
                            NTASI_AIC1_IPI_REASON_OTHER,
               &active, &begin) == NTASI_AIC1_RUNTIME_OK);
    assert(begin.kind == NTASI_AIC1_BEGIN_IPI &&
           begin.flat_irq == NTASI_AIC1_LINE_FAST_IPI);

    csrt.target_cpu_offset = UINT32_C(0x4000);
    assert(ntasi_aic1_layout_from_csrt(&csrt, &layout) == NTASI_AIC1_ERR_ABI);
    puts("aic1-core: T8103 M1 layout/runtime/affinity contract passed");
    return 0;
}
