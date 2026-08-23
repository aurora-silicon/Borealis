/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic1_platform.h"

struct ntasi_aic1_csrt_v1 ntasi_aic1_t8103_m1_fixture(void)
{
    return (struct ntasi_aic1_csrt_v1){
        .signature = NTASI_AIC1_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic1_csrt_v1),
        .abi_major = NTASI_AIC1_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC1_CSRT_ABI_MINOR,
        .aic_version = 1,
        .flags = NTASI_AIC1_CSRT_FLAG_VALUES_RESOLVED |
                 NTASI_AIC1_CSRT_FLAG_FAST_IPI |
                 NTASI_AIC1_CSRT_FLAG_LOCAL_FAST_IPI,
        .chip_id = UINT32_C(0x8103),
        .controller_base = UINT64_C(0x23b100000),
        .controller_size = UINT64_C(0x8000),
        .event_base = UINT64_C(0x23b100000),
        .event_size = UINT64_C(0x8000),
        .event_offset = UINT32_C(0x2004),
        .info_offset = UINT32_C(0x4),
        .config_offset = UINT32_C(0x10),
        .target_cpu_offset = UINT32_C(0x3000),
        .ipi_send_offset = UINT32_C(0x2008),
        .ipi_ack_offset = UINT32_C(0x200c),
        .ipi_mask_set_offset = UINT32_C(0x2024),
        .ipi_mask_clear_offset = UINT32_C(0x2028),
        .nr_irq = 896,
        .max_irq = 1024,
        .main_cpu_count = 8,
        .sw_set_offset = UINT32_C(0x4000),
        .sw_clear_offset = UINT32_C(0x4080),
        .mask_set_offset = UINT32_C(0x4100),
        .mask_clear_offset = UINT32_C(0x4180),
        .hw_state_offset = UINT32_C(0x4200),
        .bank_stride = UINT32_C(0x1280),
    };
}
