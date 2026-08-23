/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC1_RUNTIME_H
#define NTASI_AIC1_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

#include "aic1_layout.h"

#define NTASI_AIC1_FIQ_GUEST_PHYS UINT32_C(2)
#define NTASI_AIC1_FIQ_GUEST_VIRT UINT32_C(3)
#define NTASI_AIC1_FIQ_CPU_PMU_P  UINT32_C(5)
#define NTASI_AIC1_IPI_REASON_OTHER UINT32_C(1)

#define NTASI_AIC1_LINE_TIMER_PHYS UINT32_C(0xfffff001)
#define NTASI_AIC1_LINE_TIMER_VIRT UINT32_C(0xfffff002)
#define NTASI_AIC1_LINE_TIMER_SEC  UINT32_C(0xfffff003)
#define NTASI_AIC1_LINE_TIMER_HYP  UINT32_C(0xfffff004)
#define NTASI_AIC1_LINE_CPU_PMU_E  UINT32_C(0xfffff005)
#define NTASI_AIC1_LINE_CPU_PMU    UINT32_C(0xfffff006)
#define NTASI_AIC1_LINE_FAST_IPI   UINT32_C(0xfffff007)

enum ntasi_aic1_runtime_status {
    NTASI_AIC1_RUNTIME_OK = 0,
    NTASI_AIC1_RUNTIME_ERR_ARGUMENT = -1,
    NTASI_AIC1_RUNTIME_ERR_EVENT = -2,
    NTASI_AIC1_RUNTIME_ERR_ACTIVE = -3,
};

enum ntasi_aic1_begin_kind {
    NTASI_AIC1_BEGIN_SPURIOUS = 0,
    NTASI_AIC1_BEGIN_LINE,
    NTASI_AIC1_BEGIN_IPI,
};

struct ntasi_aic1_active_event {
    uint32_t raw_event;
    uint32_t flat_irq;
    bool valid;
};

struct ntasi_aic1_begin_result {
    enum ntasi_aic1_begin_kind kind;
    uint32_t flat_irq;
    uint16_t ipi_reason;
};

struct ntasi_aic1_eoi_operation {
    bool write_mask_clear;
    uint64_t address;
    uint32_t value;
};

int ntasi_aic1_begin_event(const struct ntasi_aic1_layout *layout,
                           uint32_t raw_event,
                           struct ntasi_aic1_active_event *active,
                           struct ntasi_aic1_begin_result *result);
int ntasi_aic1_complete_event(const struct ntasi_aic1_layout *layout,
                              struct ntasi_aic1_active_event *active,
                              uint32_t raw_event, bool line_enabled,
                              struct ntasi_aic1_eoi_operation *operation);

#endif
