/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic1_layout.h"

#include <limits.h>
#include <stddef.h>

static int range_is_valid(uint64_t base, uint64_t size, uint64_t address,
                          uint64_t access_size)
{
    uint64_t end;
    uint64_t access_end;

    if (size == 0 || access_size == 0 || base > UINT64_MAX - size ||
        address > UINT64_MAX - access_size)
        return NTASI_AIC1_ERR_LAYOUT;
    end = base + size;
    access_end = address + access_size;
    return address >= base && access_end <= end ? NTASI_AIC1_OK
                                                : NTASI_AIC1_ERR_LAYOUT;
}

int ntasi_aic1_layout_from_csrt(const struct ntasi_aic1_csrt_v1 *csrt,
                                struct ntasi_aic1_layout *layout)
{
    const uint32_t words_bytes = csrt != NULL
        ? (csrt->max_irq >> 5) * (uint32_t)sizeof(uint32_t) : 0;

    if (csrt == NULL || layout == NULL)
        return NTASI_AIC1_ERR_ARGUMENT;
    if (csrt->signature != NTASI_AIC1_CSRT_SIGNATURE ||
        csrt->length != sizeof(*csrt) ||
        csrt->abi_major != NTASI_AIC1_CSRT_ABI_MAJOR ||
        csrt->aic_version != 1 ||
        !(csrt->flags & NTASI_AIC1_CSRT_FLAG_VALUES_RESOLVED))
        return NTASI_AIC1_ERR_ABI;
    if (csrt->nr_irq == 0 || csrt->max_irq == 0 ||
        csrt->nr_irq > csrt->max_irq || (csrt->max_irq & 31u) != 0 ||
        csrt->main_cpu_count == 0 || csrt->main_cpu_count > 32)
        return NTASI_AIC1_ERR_RANGE;
    if (csrt->info_offset != UINT32_C(0x4) ||
        csrt->config_offset != UINT32_C(0x10) ||
        csrt->event_offset != UINT32_C(0x2004) ||
        csrt->target_cpu_offset != UINT32_C(0x3000) ||
        csrt->max_irq != UINT32_C(0x400) ||
        csrt->sw_clear_offset != csrt->sw_set_offset + words_bytes ||
        csrt->mask_set_offset != csrt->sw_clear_offset + words_bytes ||
        csrt->mask_clear_offset != csrt->mask_set_offset + words_bytes ||
        csrt->hw_state_offset != csrt->mask_clear_offset + words_bytes)
        return NTASI_AIC1_ERR_ABI;
    if (csrt->event_base > UINT64_MAX - csrt->event_offset ||
        csrt->controller_base > UINT64_MAX - csrt->config_offset)
        return NTASI_AIC1_ERR_LAYOUT;

    *layout = (struct ntasi_aic1_layout){
        .controller_base = csrt->controller_base,
        .controller_size = csrt->controller_size,
        .event_address = csrt->event_base + csrt->event_offset,
        .global_config_address = csrt->controller_base + csrt->config_offset,
        .nr_irq = csrt->nr_irq,
        .max_irq = csrt->max_irq,
        .main_cpu_count = csrt->main_cpu_count,
        .info_offset = csrt->info_offset,
        .target_cpu_offset = csrt->target_cpu_offset,
        .ipi_send_offset = csrt->ipi_send_offset,
        .ipi_ack_offset = csrt->ipi_ack_offset,
        .ipi_mask_set_offset = csrt->ipi_mask_set_offset,
        .ipi_mask_clear_offset = csrt->ipi_mask_clear_offset,
        .sw_set_offset = csrt->sw_set_offset,
        .sw_clear_offset = csrt->sw_clear_offset,
        .mask_set_offset = csrt->mask_set_offset,
        .mask_clear_offset = csrt->mask_clear_offset,
        .hw_state_offset = csrt->hw_state_offset,
        .bank_stride = csrt->bank_stride,
    };

    if (range_is_valid(csrt->event_base, csrt->event_size,
                       layout->event_address, sizeof(uint32_t)) !=
            NTASI_AIC1_OK ||
        range_is_valid(layout->controller_base, layout->controller_size,
                       layout->global_config_address, sizeof(uint32_t)) !=
            NTASI_AIC1_OK ||
        range_is_valid(layout->controller_base, layout->controller_size,
                       layout->controller_base + layout->target_cpu_offset,
                       (uint64_t)layout->max_irq * sizeof(uint32_t)) !=
            NTASI_AIC1_OK ||
        range_is_valid(layout->controller_base, layout->controller_size,
                       layout->controller_base + layout->hw_state_offset,
                       words_bytes) != NTASI_AIC1_OK)
        return NTASI_AIC1_ERR_LAYOUT;
    return NTASI_AIC1_OK;
}

int ntasi_aic1_decode_irq(const struct ntasi_aic1_layout *layout,
                          uint32_t flat_irq, uint32_t *irq)
{
    if (layout == NULL || irq == NULL)
        return NTASI_AIC1_ERR_ARGUMENT;
    if (flat_irq >= layout->nr_irq)
        return NTASI_AIC1_ERR_RANGE;
    *irq = flat_irq;
    return NTASI_AIC1_OK;
}

int ntasi_aic1_bank_address(const struct ntasi_aic1_layout *layout,
                            enum ntasi_aic1_bank bank, uint32_t flat_irq,
                            uint64_t *address, uint32_t *bit)
{
    uint32_t irq;
    uint32_t bank_offset;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL || bit == NULL)
        return NTASI_AIC1_ERR_ARGUMENT;
    status = ntasi_aic1_decode_irq(layout, flat_irq, &irq);
    if (status != NTASI_AIC1_OK)
        return status;
    switch (bank) {
    case NTASI_AIC1_SW_SET: bank_offset = layout->sw_set_offset; break;
    case NTASI_AIC1_SW_CLEAR: bank_offset = layout->sw_clear_offset; break;
    case NTASI_AIC1_MASK_SET: bank_offset = layout->mask_set_offset; break;
    case NTASI_AIC1_MASK_CLEAR: bank_offset = layout->mask_clear_offset; break;
    case NTASI_AIC1_HW_STATE: bank_offset = layout->hw_state_offset; break;
    default: return NTASI_AIC1_ERR_ARGUMENT;
    }
    relative = (uint64_t)bank_offset +
               ((uint64_t)irq >> 5) * sizeof(uint32_t);
    if (layout->controller_base > UINT64_MAX - relative)
        return NTASI_AIC1_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    *bit = UINT32_C(1) << (irq & 31u);
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

int ntasi_aic1_target_address(const struct ntasi_aic1_layout *layout,
                              uint32_t flat_irq, uint64_t *address)
{
    uint32_t irq;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL)
        return NTASI_AIC1_ERR_ARGUMENT;
    status = ntasi_aic1_decode_irq(layout, flat_irq, &irq);
    if (status != NTASI_AIC1_OK)
        return status;
    relative = (uint64_t)layout->target_cpu_offset +
               (uint64_t)irq * sizeof(uint32_t);
    if (layout->controller_base > UINT64_MAX - relative)
        return NTASI_AIC1_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

struct ntasi_aic1_event ntasi_aic1_decode_event(uint32_t raw_event)
{
    return (struct ntasi_aic1_event){
        .die = (uint8_t)(raw_event >> NTASI_AIC1_EVENT_DIE_SHIFT),
        .type = (uint8_t)(raw_event >> NTASI_AIC1_EVENT_TYPE_SHIFT),
        .irq = (uint16_t)raw_event,
    };
}

int ntasi_aic1_validate_capabilities(const struct ntasi_aic1_csrt_v1 *csrt,
                                     uint32_t info)
{
    if (csrt == NULL)
        return NTASI_AIC1_ERR_ARGUMENT;
    return (info & UINT32_C(0xffff)) == csrt->nr_irq
        ? NTASI_AIC1_OK : NTASI_AIC1_ERR_ABI;
}
