/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic1_runtime.h"

#include <stddef.h>

static int local_line(uint32_t raw_event, uint32_t *line)
{
    if (line == NULL)
        return NTASI_AIC1_RUNTIME_ERR_ARGUMENT;
    switch (raw_event) {
    case NTASI_AIC1_FIQ_GUEST_PHYS: *line = NTASI_AIC1_LINE_TIMER_PHYS; break;
    case NTASI_AIC1_FIQ_GUEST_VIRT: *line = NTASI_AIC1_LINE_TIMER_VIRT; break;
    case NTASI_AIC1_FIQ_CPU_PMU_P: *line = NTASI_AIC1_LINE_CPU_PMU; break;
    default: return NTASI_AIC1_RUNTIME_ERR_EVENT;
    }
    return NTASI_AIC1_RUNTIME_OK;
}

int ntasi_aic1_begin_event(const struct ntasi_aic1_layout *layout,
                           uint32_t raw_event,
                           struct ntasi_aic1_active_event *active,
                           struct ntasi_aic1_begin_result *result)
{
    struct ntasi_aic1_event event;
    uint32_t irq;

    if (layout == NULL || active == NULL || result == NULL)
        return NTASI_AIC1_RUNTIME_ERR_ARGUMENT;
    *result = (struct ntasi_aic1_begin_result){
        .kind = NTASI_AIC1_BEGIN_SPURIOUS,
    };
    if (raw_event == 0)
        return NTASI_AIC1_RUNTIME_OK;
    if ((raw_event >> NTASI_AIC1_EVENT_TYPE_SHIFT) == 0) {
        if (local_line(raw_event, &result->flat_irq) != NTASI_AIC1_RUNTIME_OK)
            return NTASI_AIC1_RUNTIME_ERR_EVENT;
        result->kind = NTASI_AIC1_BEGIN_LINE;
        return NTASI_AIC1_RUNTIME_OK;
    }
    event = ntasi_aic1_decode_event(raw_event);
    if (event.type == NTASI_AIC1_EVENT_TYPE_IPI) {
        result->kind = NTASI_AIC1_BEGIN_IPI;
        result->flat_irq = NTASI_AIC1_LINE_FAST_IPI;
        result->ipi_reason = event.irq;
        return NTASI_AIC1_RUNTIME_OK;
    }
    if (event.type != NTASI_AIC1_EVENT_TYPE_HW || event.die != 0 ||
        ntasi_aic1_decode_irq(layout, event.irq, &irq) != NTASI_AIC1_OK)
        return NTASI_AIC1_RUNTIME_ERR_EVENT;
    if (active->valid)
        return NTASI_AIC1_RUNTIME_ERR_ACTIVE;
    *active = (struct ntasi_aic1_active_event){
        .raw_event = raw_event,
        .flat_irq = irq,
        .valid = true,
    };
    result->kind = NTASI_AIC1_BEGIN_LINE;
    result->flat_irq = irq;
    return NTASI_AIC1_RUNTIME_OK;
}

int ntasi_aic1_complete_event(const struct ntasi_aic1_layout *layout,
                              struct ntasi_aic1_active_event *active,
                              uint32_t raw_event, bool line_enabled,
                              struct ntasi_aic1_eoi_operation *operation)
{
    int status;

    if (layout == NULL || active == NULL || operation == NULL)
        return NTASI_AIC1_RUNTIME_ERR_ARGUMENT;
    if (!active->valid || active->raw_event != raw_event)
        return NTASI_AIC1_RUNTIME_ERR_ACTIVE;
    *operation = (struct ntasi_aic1_eoi_operation){0};
    if (line_enabled) {
        status = ntasi_aic1_bank_address(layout, NTASI_AIC1_MASK_CLEAR,
                                         active->flat_irq,
                                         &operation->address,
                                         &operation->value);
        if (status != NTASI_AIC1_OK)
            return NTASI_AIC1_RUNTIME_ERR_EVENT;
        operation->write_mask_clear = true;
    }
    *active = (struct ntasi_aic1_active_event){0};
    return NTASI_AIC1_RUNTIME_OK;
}
