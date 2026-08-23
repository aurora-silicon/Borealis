/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC3_RUNTIME_H
#define NTASI_AIC3_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

#include "aic3_layout.h"

enum ntasi_aic3_begin_kind {
    NTASI_AIC3_BEGIN_SPURIOUS = 0,
    NTASI_AIC3_BEGIN_LINE = 1,
    NTASI_AIC3_BEGIN_IPI = 2,
};

enum ntasi_aic3_runtime_status {
    NTASI_AIC3_RUNTIME_OK = 0,
    NTASI_AIC3_RUNTIME_ERR_ARGUMENT = -1,
    NTASI_AIC3_RUNTIME_ERR_ACTIVE = -2,
    NTASI_AIC3_RUNTIME_ERR_EVENT = -3,
};

struct ntasi_aic3_active_event {
    uint32_t raw_event;
    uint32_t flat_irq;
    bool valid;
};

struct ntasi_aic3_begin_result {
    enum ntasi_aic3_begin_kind kind;
    uint32_t raw_event;
    uint32_t flat_irq;
    uint16_t ipi_reason;
};

struct ntasi_aic3_eoi_operation {
    bool write_mask_clear;
    uint64_t address;
    uint32_t value;
};

int ntasi_aic3_begin_event(const struct ntasi_aic3_layout *layout,
                           uint32_t raw_event,
                           struct ntasi_aic3_active_event *active,
                           struct ntasi_aic3_begin_result *result);

int ntasi_aic3_complete_event(const struct ntasi_aic3_layout *layout,
                              struct ntasi_aic3_active_event *active,
                              bool line_enabled,
                              struct ntasi_aic3_eoi_operation *operation);

#endif
