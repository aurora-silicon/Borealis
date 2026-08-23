/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC1_LAYOUT_H
#define NTASI_AIC1_LAYOUT_H

#include <stdint.h>

#include "aic1_csrt.h"

#define NTASI_AIC1_EVENT_DIE_SHIFT  24u
#define NTASI_AIC1_EVENT_TYPE_SHIFT 16u
#define NTASI_AIC1_EVENT_TYPE_HW     1u
#define NTASI_AIC1_EVENT_TYPE_IPI    4u

enum ntasi_aic1_status {
    NTASI_AIC1_OK = 0,
    NTASI_AIC1_ERR_ARGUMENT = -1,
    NTASI_AIC1_ERR_ABI = -2,
    NTASI_AIC1_ERR_RANGE = -3,
    NTASI_AIC1_ERR_LAYOUT = -4,
};

enum ntasi_aic1_bank {
    NTASI_AIC1_SW_SET,
    NTASI_AIC1_SW_CLEAR,
    NTASI_AIC1_MASK_SET,
    NTASI_AIC1_MASK_CLEAR,
    NTASI_AIC1_HW_STATE,
};

struct ntasi_aic1_layout {
    uint64_t controller_base;
    uint64_t controller_size;
    uint64_t event_address;
    uint64_t global_config_address;
    uint32_t nr_irq;
    uint32_t max_irq;
    uint32_t main_cpu_count;
    uint32_t info_offset;
    uint32_t target_cpu_offset;
    uint32_t ipi_send_offset;
    uint32_t ipi_ack_offset;
    uint32_t ipi_mask_set_offset;
    uint32_t ipi_mask_clear_offset;
    uint32_t sw_set_offset;
    uint32_t sw_clear_offset;
    uint32_t mask_set_offset;
    uint32_t mask_clear_offset;
    uint32_t hw_state_offset;
    uint32_t bank_stride;
};

struct ntasi_aic1_event {
    uint8_t die;
    uint8_t type;
    uint16_t irq;
};

int ntasi_aic1_layout_from_csrt(const struct ntasi_aic1_csrt_v1 *csrt,
                                struct ntasi_aic1_layout *layout);
int ntasi_aic1_decode_irq(const struct ntasi_aic1_layout *layout,
                          uint32_t flat_irq, uint32_t *irq);
int ntasi_aic1_bank_address(const struct ntasi_aic1_layout *layout,
                            enum ntasi_aic1_bank bank, uint32_t flat_irq,
                            uint64_t *address, uint32_t *bit);
int ntasi_aic1_target_address(const struct ntasi_aic1_layout *layout,
                              uint32_t flat_irq, uint64_t *address);
struct ntasi_aic1_event ntasi_aic1_decode_event(uint32_t raw_event);
int ntasi_aic1_validate_capabilities(const struct ntasi_aic1_csrt_v1 *csrt,
                                     uint32_t info);

#endif
