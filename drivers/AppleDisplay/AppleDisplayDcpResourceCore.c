/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDcpResourceCore.h"

#include <string.h>

static const struct asi_disp_dcp_memory_resource expected_memory[] = {
    {ASI_DISP_DCP_REG0_BASE, ASI_DISP_DCP_REG0_LENGTH},
    {ASI_DISP_DCP_DART_BASE, ASI_DISP_DCP_DART_LENGTH},
    {ASI_DISP_DISP0_DART_BASE, ASI_DISP_DISP0_DART_LENGTH},
    {ASI_DISP_DCP_REG1_BASE, ASI_DISP_DCP_REG1_LENGTH},
    {ASI_DISP_DCP_REG2_BASE, ASI_DISP_DCP_REG2_LENGTH},
    {ASI_DISP_DCP_REG3_BASE, ASI_DISP_DCP_REG3_LENGTH},
};

static const uint32_t expected_interrupts[] = {
    ASI_DISP_DCP_DART_IRQ,
    ASI_DISP_DCP_MAILBOX_IRQ0,
    ASI_DISP_DCP_MAILBOX_IRQ1,
    ASI_DISP_DCP_MAILBOX_IRQ2,
    ASI_DISP_DCP_MAILBOX_IRQ3,
};

static int match_memory(const struct asi_disp_dcp_memory_resource *resource)
{
    size_t role;

    if (resource->length == 0 ||
        resource->start > UINT64_MAX - resource->length) {
        return -1;
    }
    for (role = 0; role < ASI_DISP_DCP_RESOURCE_COUNT; role++) {
        if (resource->start == expected_memory[role].start &&
            resource->length == expected_memory[role].length) {
            return (int)role;
        }
    }
    return -1;
}

int asi_disp_dcp_resources_validate(
    const struct asi_disp_dcp_memory_resource *memory, size_t memory_count,
    const uint32_t *interrupts, size_t interrupt_count,
    struct asi_disp_dcp_resource_inventory *inventory)
{
    uint8_t memory_seen[ASI_DISP_DCP_RESOURCE_COUNT] = {0};
    uint8_t interrupt_seen[ASI_DISP_DCP_INTERRUPT_COUNT] = {0};
    size_t index;

    if (memory == NULL || inventory == NULL ||
        (interrupt_count != 0 && interrupts == NULL)) {
        return ASI_DISP_DCP_RESOURCE_ERR_ARGUMENT;
    }
    if (memory_count != ASI_DISP_DCP_RESOURCE_COUNT ||
        (interrupt_count != 0 &&
         interrupt_count != ASI_DISP_DCP_INTERRUPT_COUNT)) {
        return ASI_DISP_DCP_RESOURCE_ERR_COUNT;
    }
    memset(inventory, 0, sizeof(*inventory));
    for (index = 0; index < memory_count; index++) {
        int role = match_memory(&memory[index]);
        if (role < 0 || memory_seen[(size_t)role] != 0) {
            return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
        }
        memory_seen[(size_t)role] = 1;
        inventory->memory[(size_t)role] = memory[index];
    }
    if (interrupt_count == 0) {
        inventory->polling_only = 1;
        return ASI_DISP_DCP_RESOURCE_OK;
    }
    for (index = 0; index < interrupt_count; index++) {
        size_t expected;
        int found = 0;
        for (expected = 0; expected < ASI_DISP_DCP_INTERRUPT_COUNT;
             expected++) {
            if (interrupts[index] == expected_interrupts[expected]) {
                if (interrupt_seen[expected] != 0) {
                    return ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT;
                }
                interrupt_seen[expected] = 1;
                inventory->interrupts[expected] = interrupts[index];
                found = 1;
                break;
            }
        }
        if (!found) {
            return ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT;
        }
    }
    inventory->interrupts_ready = 1;
    return ASI_DISP_DCP_RESOURCE_OK;
}
