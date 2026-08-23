/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC2_CSRT_H
#define NTASI_AIC2_CSRT_H

#include <stddef.h>
#include <stdint.h>

#define NTASI_AIC2_CSRT_SIGNATURE UINT32_C(0x32434941) /* "AIC2" */
#define NTASI_AIC2_CSRT_ABI_MAJOR UINT16_C(1)
#define NTASI_AIC2_CSRT_ABI_MINOR UINT16_C(0)

#define NTASI_AIC2_CSRT_FLAG_VALUES_RESOLVED UINT32_C(1)
#define NTASI_AIC2_CSRT_FLAG_FAST_IPI       UINT32_C(2)
#define NTASI_AIC2_CSRT_FLAG_LOCAL_FAST_IPI UINT32_C(4)

/*
 * Versioned, pointer-free firmware/HAL-extension contract for AIC2.
 *
 * The shape deliberately follows DJDeveloper's AIC3 contract, but adds the
 * AIC2 global CONFIG register explicitly. Firmware resolves every field from
 * ADT/Asahi-backed platform data. The consumer must reject the payload before
 * MMIO if any identity, range, or layout check fails.
 */
struct ntasi_aic2_csrt_v1 {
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
    uint32_t irq_config_offset;
    uint32_t global_config_offset;
    uint32_t global_config_enable_mask;

    uint32_t nr_irq;
    uint32_t max_irq;
    uint32_t nr_die;
    uint32_t max_die;

    uint32_t extintrcfg_stride;
    uint32_t intmaskset_stride;
    uint32_t intmaskclear_stride;
    uint32_t hwstate_stride;

    uint32_t main_cpu_count;
    uint32_t reserved[5];
};

_Static_assert(offsetof(struct ntasi_aic2_csrt_v1, controller_base) == 32,
               "AIC2 CSRT controller_base ABI offset");
_Static_assert(offsetof(struct ntasi_aic2_csrt_v1, event_offset) == 64,
               "AIC2 CSRT event_offset ABI offset");
_Static_assert(offsetof(struct ntasi_aic2_csrt_v1, nr_irq) == 88,
               "AIC2 CSRT nr_irq ABI offset");
_Static_assert(sizeof(struct ntasi_aic2_csrt_v1) == 144,
               "AIC2 CSRT v1 ABI size");

#endif
