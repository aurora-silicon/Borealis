/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Adapted from DJDeveloper's MIT AIC3 portable runtime state machine. */
#include "aic2_runtime.h"

#include <limits.h>
#include <stddef.h>

int ntasi_aic2_fiq_source_to_line(uint16_t source, uint32_t *line)
{
    if (line == NULL)
        return NTASI_AIC2_RUNTIME_ERR_ARGUMENT;
    switch (source) {
    case NTASI_AIC2_FIQ_GUEST_PHYS:
        *line = NTASI_AIC2_LINE_TIMER_PHYS;
        return NTASI_AIC2_RUNTIME_OK;
    case NTASI_AIC2_FIQ_GUEST_VIRT:
        *line = NTASI_AIC2_LINE_TIMER_VIRT;
        return NTASI_AIC2_RUNTIME_OK;
    case NTASI_AIC2_FIQ_CPU_PMU_P:
        *line = NTASI_AIC2_LINE_CPU_PMU;
        return NTASI_AIC2_RUNTIME_OK;
    default:
        return NTASI_AIC2_RUNTIME_ERR_EVENT;
    }
}

int ntasi_aic2_begin_event(const struct ntasi_aic2_layout *layout,
                           uint32_t raw_event,
                           struct ntasi_aic2_active_event *active,
                           struct ntasi_aic2_begin_result *result)
{
    struct ntasi_aic2_event event;
    uint64_t flat_irq;

    if (layout == NULL || active == NULL || result == NULL)
        return NTASI_AIC2_RUNTIME_ERR_ARGUMENT;
    *result = (struct ntasi_aic2_begin_result){
        .kind = NTASI_AIC2_BEGIN_SPURIOUS,
        .raw_event = raw_event,
    };
    event = ntasi_aic2_decode_event(raw_event);
    if (raw_event == 0)
        return NTASI_AIC2_RUNTIME_OK;
    if (event.type == 0) {
        if (ntasi_aic2_fiq_source_to_line(event.irq, &result->flat_irq) !=
            NTASI_AIC2_RUNTIME_OK)
            return NTASI_AIC2_RUNTIME_ERR_EVENT;
        /*
         * A type-0 value is a CPU-local FIQ source, not an acknowledged AIC
         * hardware event.  Windows does not call the controller EOI callback
         * for these processor-local timer/PMU lines, so it must not occupy the
         * AIC active slot.  The architectural source itself deasserts when its
         * timer/PMU handler services it.
         */
        result->kind = NTASI_AIC2_BEGIN_LINE;
        return NTASI_AIC2_RUNTIME_OK;
    }
    if (event.type == NTASI_AIC2_EVENT_TYPE_IPI) {
        result->kind = NTASI_AIC2_BEGIN_IPI;
        result->ipi_reason = event.irq;
        result->flat_irq = NTASI_AIC2_LINE_FAST_IPI;
        return NTASI_AIC2_RUNTIME_OK;
    }
    if (event.type != NTASI_AIC2_EVENT_TYPE_HW ||
        event.die >= layout->nr_die || event.irq >= layout->nr_irq)
        return NTASI_AIC2_RUNTIME_ERR_EVENT;
    /*
     * CPU-local timer/PMU and IPI events may preempt an acknowledged hardware
     * IRQ.  They do not consume the AIC hardware-active slot and therefore
     * must be decoded before enforcing the single outstanding hardware EVENT
     * rule.
     */
    if (active->valid)
        return NTASI_AIC2_RUNTIME_ERR_ACTIVE;
    flat_irq = (uint64_t)event.die * layout->max_irq + event.irq;
    if (flat_irq > UINT32_MAX)
        return NTASI_AIC2_RUNTIME_ERR_EVENT;
    active->raw_event = raw_event;
    active->flat_irq = (uint32_t)flat_irq;
    active->requires_aic_eoi = true;
    active->valid = true;
    result->kind = NTASI_AIC2_BEGIN_LINE;
    result->flat_irq = active->flat_irq;
    return NTASI_AIC2_RUNTIME_OK;
}

int ntasi_aic2_complete_event(const struct ntasi_aic2_layout *layout,
                              struct ntasi_aic2_active_event *active,
                              uint32_t raw_event,
                              bool line_enabled,
                              struct ntasi_aic2_eoi_operation *operation)
{
    int status;

    if (layout == NULL || active == NULL || operation == NULL)
        return NTASI_AIC2_RUNTIME_ERR_ARGUMENT;
    if (!active->valid || active->raw_event != raw_event)
        return NTASI_AIC2_RUNTIME_ERR_ACTIVE;
    *operation = (struct ntasi_aic2_eoi_operation){0};
    if (line_enabled && active->requires_aic_eoi) {
        status = ntasi_aic2_bank_address(layout, NTASI_AIC2_MASK_CLEAR,
                                         active->flat_irq,
                                         &operation->address,
                                         &operation->value);
        if (status != NTASI_AIC2_OK)
            return NTASI_AIC2_RUNTIME_ERR_EVENT;
        operation->write_mask_clear = true;
    }
    *active = (struct ntasi_aic2_active_event){0};
    return NTASI_AIC2_RUNTIME_OK;
}
