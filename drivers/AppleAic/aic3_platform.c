/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic3_platform.h"

struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED |
                 NTASI_AIC3_CSRT_FLAG_FAST_IPI |
                 NTASI_AIC3_CSRT_FLAG_LOCAL_FAST_IPI,
        .chip_id = UINT32_C(0x6050),
        .board_id = UINT32_C(0x8),
        .controller_base = UINT64_C(0x280400000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x280440000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 3104,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 4,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .aic_die_offset_stride = UINT64_C(0x2100000000),
        .aic_soc_offset_stride = UINT64_C(0x4000000000),
        /* Full T6050/M5 Pro topology used by the current-generation fixture. */
        .reserved = {18, 0, 0, 0},
    };
}
