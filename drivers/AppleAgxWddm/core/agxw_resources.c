/* SPDX-License-Identifier: MIT */

#include "agxw_resources.h"

static void agxw_resources_zero(void *value, uint32_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    uint32_t i;

    for (i = 0; i < size; i++) {
        bytes[i] = 0;
    }
}

void agxw_resource_inventory_init(struct agxw_resource_inventory *inventory)
{
    if (inventory == NULL) {
        return;
    }
    agxw_resources_zero(inventory, (uint32_t)sizeof(*inventory));
    inventory->first_interrupt_ordinal = UINT32_MAX;
}

int agxw_resource_inventory_add(
    struct agxw_resource_inventory *inventory,
    enum agxw_resource_descriptor_kind kind,
    uint32_t descriptor_ordinal,
    uint64_t start,
    uint64_t length)
{
    if (inventory == NULL) {
        return AGXW_RESOURCES_ERR_ARGUMENT;
    }
    switch (kind) {
    case AGXW_RESOURCE_DESCRIPTOR_OTHER:
        return AGXW_RESOURCES_OK;
    case AGXW_RESOURCE_DESCRIPTOR_MEMORY:
        if (inventory->memory_count < NTASI_AGX_RESOURCE_COUNT) {
            inventory->ranges[inventory->memory_count].start = start;
            inventory->ranges[inventory->memory_count].length = length;
        } else if (inventory->memory_count <
                   NTASI_AGX_RESOURCE_COUNT +
                       ASI_DISP_DCP_MEMORY_RESOURCE_COUNT) {
            uint32_t display_index =
                inventory->memory_count - NTASI_AGX_RESOURCE_COUNT;

            inventory->display_memory[display_index].start = start;
            inventory->display_memory[display_index].length = length;
        }
        if (inventory->memory_count == UINT32_MAX) {
            return AGXW_RESOURCES_ERR_COUNT;
        }
        inventory->memory_count++;
        return AGXW_RESOURCES_OK;
    case AGXW_RESOURCE_DESCRIPTOR_INTERRUPT:
        if (inventory->interrupt_count == 0u) {
            inventory->first_interrupt_ordinal = descriptor_ordinal;
        }
        if (inventory->interrupt_count == UINT32_MAX) {
            return AGXW_RESOURCES_ERR_COUNT;
        }
        inventory->interrupt_count++;
        return AGXW_RESOURCES_OK;
    default:
        return AGXW_RESOURCES_ERR_ARGUMENT;
    }
}

int agxw_resource_inventory_finalize(
    struct agxw_resource_inventory *inventory)
{
    if (inventory == NULL) {
        return AGXW_RESOURCES_ERR_ARGUMENT;
    }
    if ((inventory->memory_count != NTASI_AGX_RESOURCE_COUNT &&
         inventory->memory_count !=
             NTASI_AGX_RESOURCE_COUNT +
                 ASI_DISP_DCP_MEMORY_RESOURCE_COUNT) ||
        inventory->interrupt_count != 1u ||
        inventory->first_interrupt_ordinal == UINT32_MAX) {
        return AGXW_RESOURCES_ERR_COUNT;
    }
    if (ntasi_agx_t6020_resources_validate(
            inventory->ranges, NTASI_AGX_RESOURCE_COUNT) !=
        NTASI_AGX_RESOURCE_OK) {
        return AGXW_RESOURCES_ERR_CONTRACT;
    }
    if (inventory->memory_count ==
        NTASI_AGX_RESOURCE_COUNT +
            ASI_DISP_DCP_MEMORY_RESOURCE_COUNT) {
        if (asi_disp_dcp_resources_validate(
                inventory->display_memory,
                ASI_DISP_DCP_MEMORY_RESOURCE_COUNT,
                NULL, 0u, &inventory->display) !=
                ASI_DISP_DCP_RESOURCE_OK ||
            !inventory->display.boot_framebuffer_present) {
            return AGXW_RESOURCES_ERR_CONTRACT;
        }
        inventory->unified_display_present = 1u;
    } else {
        inventory->unified_display_present = 0u;
    }
    return AGXW_RESOURCES_OK;
}

int agxw_resource_validate_provenance(
    const struct ntasi_agx_resource_range *ranges,
    size_t count,
    uint64_t os_page_size,
    agxw_observe_physical_fn observe,
    void *observe_context,
    struct agxw_provenance_failure *out_failure)
{
    size_t role;

    if (out_failure != NULL) {
        agxw_resources_zero(out_failure, (uint32_t)sizeof(*out_failure));
    }
    if (ranges == NULL || count != NTASI_AGX_RESOURCE_COUNT ||
        os_page_size == 0u ||
        (os_page_size & (os_page_size - 1u)) != 0u || observe == NULL ||
        out_failure == NULL) {
        return AGXW_RESOURCES_ERR_ARGUMENT;
    }

    for (role = 0; role < count; role++) {
        const struct ntasi_agx_resource_range *range = &ranges[role];
        uint64_t offset;

        if (range->length == 0u || range->start > UINT64_MAX - range->length ||
            (range->start & (os_page_size - 1u)) != 0u ||
            (range->length & (os_page_size - 1u)) != 0u) {
            out_failure->role = (uint32_t)role;
            out_failure->expected_physical = range->start;
            return AGXW_RESOURCES_ERR_ARGUMENT;
        }
        for (offset = 0; offset < range->length; offset += os_page_size) {
            uint64_t observed = 0;
            uint64_t expected = range->start + offset;

            if (observe(observe_context, (uint32_t)role, offset,
                        &observed) != 0) {
                out_failure->role = (uint32_t)role;
                out_failure->offset = offset;
                out_failure->expected_physical = expected;
                return AGXW_RESOURCES_ERR_OBSERVE;
            }
            if (observed != expected) {
                out_failure->role = (uint32_t)role;
                out_failure->offset = offset;
                out_failure->expected_physical = expected;
                out_failure->observed_physical = observed;
                return AGXW_RESOURCES_ERR_PROVENANCE;
            }
        }
    }
    return AGXW_RESOURCES_OK;
}
