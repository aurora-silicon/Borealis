/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC2_LAYOUT_H
#define NTASI_AIC2_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

#include "aic2_csrt.h"

#define NTASI_AIC2_EVENT_DIE_SHIFT  24u
#define NTASI_AIC2_EVENT_TYPE_SHIFT 16u
#define NTASI_AIC2_EVENT_TYPE_HW     1u
#define NTASI_AIC2_EVENT_TYPE_IPI    4u

enum ntasi_aic2_status {
    NTASI_AIC2_OK = 0,
    NTASI_AIC2_ERR_ARGUMENT = -1,
    NTASI_AIC2_ERR_ABI = -2,
    NTASI_AIC2_ERR_RANGE = -3,
    NTASI_AIC2_ERR_LAYOUT = -4,
};

enum ntasi_aic2_bank {
    NTASI_AIC2_SW_SET,
    NTASI_AIC2_SW_CLEAR,
    NTASI_AIC2_MASK_SET,
    NTASI_AIC2_MASK_CLEAR,
    NTASI_AIC2_HW_STATE,
};

struct ntasi_aic2_layout {
    uint64_t controller_base;
    uint64_t controller_size;
    uint64_t event_address;
    uint64_t global_config_address;

    uint32_t nr_irq;
    uint32_t max_irq;
    uint32_t nr_die;
    uint32_t max_die;
    uint32_t main_cpu_count;

    uint32_t irq_config_offset;
    uint32_t sw_set_offset;
    uint32_t sw_clear_offset;
    uint32_t mask_set_offset;
    uint32_t mask_clear_offset;
    uint32_t hw_state_offset;
    uint32_t computed_die_stride;

    uint32_t extintrcfg_stride;
    uint32_t intmaskset_stride;
    uint32_t intmaskclear_stride;
    uint32_t hwstate_stride;
    uint32_t global_config_enable_mask;
};

struct ntasi_aic2_event {
    uint8_t die;
    uint8_t type;
    uint16_t irq;
};

int ntasi_aic2_layout_from_csrt(const struct ntasi_aic2_csrt_v1 *csrt,
                                struct ntasi_aic2_layout *layout);
int ntasi_aic2_decode_irq(const struct ntasi_aic2_layout *layout,
                          uint32_t flat_irq, uint32_t *die, uint32_t *irq);
int ntasi_aic2_bank_address(const struct ntasi_aic2_layout *layout,
                            enum ntasi_aic2_bank bank, uint32_t flat_irq,
                            uint64_t *address, uint32_t *bit);
int ntasi_aic2_config_address(const struct ntasi_aic2_layout *layout,
                              uint32_t flat_irq, uint64_t *address);
struct ntasi_aic2_event ntasi_aic2_decode_event(uint32_t raw_event);
int ntasi_aic2_validate_capabilities(const struct ntasi_aic2_csrt_v1 *csrt,
                                     uint32_t cap0,
                                     uint32_t maxnumirq);
uint32_t ntasi_aic2_enable_value(const struct ntasi_aic2_layout *layout,
                                 uint32_t current_config);

#endif
