/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC1_CSRT_H
#define NTASI_AIC1_CSRT_H

#include <stddef.h>
#include <stdint.h>

#define NTASI_AIC1_CSRT_SIGNATURE UINT32_C(0x31434941) /* "AIC1" */
#define NTASI_AIC1_CSRT_ABI_MAJOR UINT16_C(1)
#define NTASI_AIC1_CSRT_ABI_MINOR UINT16_C(0)

#define NTASI_AIC1_CSRT_FLAG_VALUES_RESOLVED UINT32_C(1)
#define NTASI_AIC1_CSRT_FLAG_FAST_IPI       UINT32_C(2)
#define NTASI_AIC1_CSRT_FLAG_LOCAL_FAST_IPI UINT32_C(4)

/*
 * Pointer-free firmware/HAL contract for the original AIC generation.
 * Unlike AIC2/3, AIC1 has an explicit CPU target bitmap and its EVENT/IPI
 * registers live inside the controller aperture.
 */
struct ntasi_aic1_csrt_v1 {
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
    uint32_t info_offset;
    uint32_t config_offset;
    uint32_t target_cpu_offset;
    uint32_t ipi_send_offset;
    uint32_t ipi_ack_offset;
    uint32_t ipi_mask_set_offset;
    uint32_t ipi_mask_clear_offset;

    uint32_t nr_irq;
    uint32_t max_irq;
    uint32_t main_cpu_count;
    uint32_t sw_set_offset;
    uint32_t sw_clear_offset;
    uint32_t mask_set_offset;
    uint32_t mask_clear_offset;
    uint32_t hw_state_offset;
    uint32_t bank_stride;
    uint32_t reserved[3];
};

_Static_assert(offsetof(struct ntasi_aic1_csrt_v1, controller_base) == 32,
               "AIC1 CSRT controller_base ABI offset");
_Static_assert(offsetof(struct ntasi_aic1_csrt_v1, event_offset) == 64,
               "AIC1 CSRT event_offset ABI offset");
_Static_assert(offsetof(struct ntasi_aic1_csrt_v1, nr_irq) == 96,
               "AIC1 CSRT nr_irq ABI offset");
_Static_assert(sizeof(struct ntasi_aic1_csrt_v1) == 144,
               "AIC1 CSRT v1 ABI size");

#endif
