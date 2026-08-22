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
    uint64_t length,
    uint32_t flags)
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
        } else if (inventory->memory_count ==
                   AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX) {
            /* The adapter keeps the translated resource itself in an
             * append-only crash-ABI tail.  Reject anything but the one exact
             * cacheable memory descriptor here without growing this frozen
             * inventory structure. */
            if (length == 0u ||
                flags != AGXW_RESOURCE_MEMORY_CACHEABLE_FLAG)
                return AGXW_RESOURCES_ERR_CONTRACT;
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
        if (inventory->interrupt_count >= AGXW_RESOURCE_MAX_INTERRUPTS) {
            return AGXW_RESOURCES_ERR_COUNT;
        }
        inventory->interrupt_count++;
        return AGXW_RESOURCES_OK;
    default:
        return AGXW_RESOURCES_ERR_ARGUMENT;
    }
}

int agxw_resource_inventory_finalize(
    struct agxw_resource_inventory *inventory,
    const uint32_t *display_interrupts,
    size_t display_interrupt_count)
{
    if (inventory == NULL) {
        return AGXW_RESOURCES_ERR_ARGUMENT;
    }
    if ((inventory->memory_count != NTASI_AGX_RESOURCE_COUNT &&
         inventory->memory_count !=
             AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX &&
         inventory->memory_count !=
             AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX + 1u) ||
        inventory->interrupt_count < 1u ||
        inventory->interrupt_count > AGXW_RESOURCE_MAX_INTERRUPTS ||
        /* Vector 0 is the AGX doorbell; every other vector in the list must be
         * handed over as a display candidate. A caller that counted more
         * interrupts than it forwarded has lost one, and silently treating the
         * remainder as polling-only would hide it. */
        display_interrupt_count != (size_t)inventory->interrupt_count - 1u ||
        inventory->first_interrupt_ordinal == UINT32_MAX) {
        return AGXW_RESOURCES_ERR_COUNT;
    }
    if (ntasi_agx_t6020_resources_validate(
            inventory->ranges, NTASI_AGX_RESOURCE_COUNT) !=
        NTASI_AGX_RESOURCE_OK) {
        return AGXW_RESOURCES_ERR_CONTRACT;
    }
    if (inventory->memory_count >=
        AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX) {
        /* Vector 0 is the AGX doorbell and is never the display's. Hand the
         * remainder over: an empty tail keeps the display on bounded polling
         * exactly as before, while any accepted subset promotes it to
         * interrupt completion.
         *
         * The count is a RANGE, not one of two values. It used to demand
         * either exactly one vector or the full five-vector set, which made
         * the shipping firmware grant unusable: DISP.asl deliberately grants
         * only 935 recv-not-empty, because 932 send-empty and 934 recv-empty
         * are level lines asserted while the mailbox is IDLE and would storm
         * at DIRQL the moment routing worked, and 911 stays out until a
         * DART-fault handler exists. Two vectors total is therefore the
         * correct shipping shape, and the all-or-nothing count rejected it
         * with ERR_COUNT, failing StartDevice with
         * CM_PROB_FAILED_POST_START.
         *
         * Nothing is loosened by the range: asi_disp_dcp_resources_validate
         * below still refuses any foreign vector and any duplicate, so a wrong
         * grant fails closed exactly as before. Only the arity check moved. */
        if (asi_disp_dcp_resources_validate(
                inventory->display_memory,
                ASI_DISP_DCP_MEMORY_RESOURCE_COUNT,
                display_interrupt_count != 0u ? display_interrupts : NULL,
                display_interrupt_count,
                &inventory->display) !=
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
