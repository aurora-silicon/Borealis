/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC3_CSRT_H
#define NTASI_AIC3_CSRT_H

#include <stddef.h>
#include <stdint.h>

#define NTASI_AIC3_CSRT_SIGNATURE UINT32_C(0x33434941) /* "AIC3" */
#define NTASI_AIC3_CSRT_ABI_MAJOR UINT16_C(1)
#define NTASI_AIC3_CSRT_ABI_MINOR UINT16_C(0)

#define NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED UINT32_C(1)
#define NTASI_AIC3_CSRT_FLAG_FAST_IPI       UINT32_C(2)
#define NTASI_AIC3_CSRT_FLAG_LOCAL_FAST_IPI UINT32_C(4)

/*
 * Versioned vendor data carried by the CSRT interrupt-controller descriptor.
 * It contains no pointers and uses a layout shared by Project Mu and the WDK.
 * UEFI resolves the ADT/MMIO values; the HAL extension validates and consumes
 * them without inventing a SoC-specific register map.
 */
struct ntasi_aic3_csrt_v1 {
    uint32_t signature;
    uint32_t length;
    uint16_t abi_major;
    uint16_t abi_minor;
    uint32_t aic_version;
    uint32_t flags;
    uint32_t chip_id;
    uint32_t board_id;
    uint32_t reserved0;

    uint64_t controller_base;
    uint64_t controller_size;
    uint64_t event_base;
    uint64_t event_size;

    uint32_t event_offset;
    uint32_t cap0_offset;
    uint32_t maxnumirq_offset;
    uint32_t config_offset;

    uint32_t nr_irq;
    uint32_t max_irq;
    uint32_t nr_die;
    uint32_t max_die;

    uint32_t extintrcfg_stride;
    uint32_t intmaskset_stride;
    uint32_t intmaskclear_stride;
    uint32_t hwstate_stride;

    uint64_t aic_die_offset_stride;
    uint64_t aic_soc_offset_stride;
    uint32_t reserved[4];
};

_Static_assert(offsetof(struct ntasi_aic3_csrt_v1, controller_base) == 32,
               "CSRT controller_base ABI offset");
_Static_assert(offsetof(struct ntasi_aic3_csrt_v1, event_offset) == 64,
               "CSRT event_offset ABI offset");
_Static_assert(offsetof(struct ntasi_aic3_csrt_v1, nr_irq) == 80,
               "CSRT nr_irq ABI offset");
_Static_assert(offsetof(struct ntasi_aic3_csrt_v1, aic_die_offset_stride) == 112,
               "CSRT die-stride ABI offset");
_Static_assert(sizeof(struct ntasi_aic3_csrt_v1) == 144,
               "CSRT v1 ABI size");

#endif
