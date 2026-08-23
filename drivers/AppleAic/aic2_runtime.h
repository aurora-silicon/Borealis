/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC2_RUNTIME_H
#define NTASI_AIC2_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

#include "aic2_layout.h"

enum ntasi_aic2_begin_kind {
    NTASI_AIC2_BEGIN_SPURIOUS = 0,
    NTASI_AIC2_BEGIN_LINE = 1,
    NTASI_AIC2_BEGIN_IPI = 2,
};

/*
 * Apple FIQ source indices are software-only AIC domain values from the
 * public Asahi binding/irqchip.  At EL1, m1n1's bridge exposes the guest
 * physical and virtual timers plus the performance-core PMU.  These are
 * processor-local Apple FIQ identities, not GIC PPI numbers.  Keep their
 * private Windows line ABI synchronized with the GTDT/MADT producer and the
 * HAL extension's registered ProcessorLocal range.
 */
#define NTASI_AIC2_FIQ_GUEST_PHYS UINT16_C(2)
#define NTASI_AIC2_FIQ_GUEST_VIRT UINT16_C(3)
#define NTASI_AIC2_FIQ_CPU_PMU_P UINT16_C(5)
#define NTASI_AIC2_IPI_REASON_OTHER UINT16_C(1)
#define NTASI_AIC2_LINE_TIMER_PHYS UINT32_C(0xfffff001)
#define NTASI_AIC2_LINE_TIMER_VIRT UINT32_C(0xfffff002)
#define NTASI_AIC2_LINE_TIMER_SEC UINT32_C(0xfffff003)
#define NTASI_AIC2_LINE_TIMER_HYP UINT32_C(0xfffff004)
#define NTASI_AIC2_LINE_CPU_PMU_E UINT32_C(0xfffff005)
#define NTASI_AIC2_LINE_CPU_PMU UINT32_C(0xfffff006)
#define NTASI_AIC2_LINE_FAST_IPI UINT32_C(0xfffff007)

enum ntasi_aic2_runtime_status {
    NTASI_AIC2_RUNTIME_OK = 0,
    NTASI_AIC2_RUNTIME_ERR_ARGUMENT = -1,
    NTASI_AIC2_RUNTIME_ERR_ACTIVE = -2,
    NTASI_AIC2_RUNTIME_ERR_EVENT = -3,
};

struct ntasi_aic2_active_event {
    uint32_t raw_event;
    uint32_t flat_irq;
    bool requires_aic_eoi;
    bool valid;
};

struct ntasi_aic2_begin_result {
    enum ntasi_aic2_begin_kind kind;
    uint32_t raw_event;
    uint32_t flat_irq;
    uint16_t ipi_reason;
};

struct ntasi_aic2_eoi_operation {
    bool write_mask_clear;
    uint64_t address;
    uint32_t value;
};

int ntasi_aic2_begin_event(const struct ntasi_aic2_layout *layout,
                           uint32_t raw_event,
                           struct ntasi_aic2_active_event *active,
                           struct ntasi_aic2_begin_result *result);
int ntasi_aic2_complete_event(const struct ntasi_aic2_layout *layout,
                              struct ntasi_aic2_active_event *active,
                              uint32_t raw_event,
                              bool line_enabled,
                              struct ntasi_aic2_eoi_operation *operation);
int ntasi_aic2_fiq_source_to_line(uint16_t source, uint32_t *line);

#endif
