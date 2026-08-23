/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic3_runtime.h"

#include <stddef.h>

int ntasi_aic3_begin_event(const struct ntasi_aic3_layout *layout,
                           uint32_t raw_event,
                           struct ntasi_aic3_active_event *active,
                           struct ntasi_aic3_begin_result *result)
{
    struct ntasi_aic3_event event;
    uint64_t flat_irq;

    if (layout == NULL || active == NULL || result == NULL)
        return NTASI_AIC3_RUNTIME_ERR_ARGUMENT;
    if (active->valid)
        return NTASI_AIC3_RUNTIME_ERR_ACTIVE;

    *result = (struct ntasi_aic3_begin_result){
        .kind = NTASI_AIC3_BEGIN_SPURIOUS,
        .raw_event = raw_event,
    };
    event = ntasi_aic3_decode_event(raw_event);

    if (raw_event == 0 || event.type == 0)
        return NTASI_AIC3_RUNTIME_OK;

    if (event.type == NTASI_AIC3_EVENT_TYPE_IPI) {
        result->kind = NTASI_AIC3_BEGIN_IPI;
        result->ipi_reason = event.irq;
        return NTASI_AIC3_RUNTIME_OK;
    }
    if (event.type != NTASI_AIC3_EVENT_TYPE_HW ||
        event.die >= layout->nr_die || event.irq >= layout->nr_irq)
        return NTASI_AIC3_RUNTIME_ERR_EVENT;

    flat_irq = (uint64_t)event.die * layout->max_irq + event.irq;
    if (flat_irq > UINT32_MAX)
        return NTASI_AIC3_RUNTIME_ERR_EVENT;

    active->raw_event = raw_event;
    active->flat_irq = (uint32_t)flat_irq;
    active->valid = true;
    result->kind = NTASI_AIC3_BEGIN_LINE;
    result->flat_irq = active->flat_irq;
    return NTASI_AIC3_RUNTIME_OK;
}

int ntasi_aic3_complete_event(const struct ntasi_aic3_layout *layout,
                              struct ntasi_aic3_active_event *active,
                              bool line_enabled,
                              struct ntasi_aic3_eoi_operation *operation)
{
    int status;

    if (layout == NULL || active == NULL || operation == NULL)
        return NTASI_AIC3_RUNTIME_ERR_ARGUMENT;
    if (!active->valid)
        return NTASI_AIC3_RUNTIME_ERR_ACTIVE;

    *operation = (struct ntasi_aic3_eoi_operation){0};
    if (line_enabled) {
        status = ntasi_aic3_bank_address(layout, NTASI_AIC3_MASK_CLEAR,
                                         active->flat_irq,
                                         &operation->address,
                                         &operation->value);
        if (status != NTASI_AIC3_OK)
            return NTASI_AIC3_RUNTIME_ERR_EVENT;
        operation->write_mask_clear = true;
    }

    *active = (struct ntasi_aic3_active_event){0};
    return NTASI_AIC3_RUNTIME_OK;
}
