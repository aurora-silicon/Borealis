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

static int ranges_overlap(
    const struct asi_disp_dcp_memory_resource *left,
    const struct asi_disp_dcp_memory_resource *right)
{
    uint64_t left_end;
    uint64_t right_end;

    if (left->length == 0 || right->length == 0 ||
        left->start > UINT64_MAX - left->length ||
        right->start > UINT64_MAX - right->length) {
        return 1;
    }
    left_end = left->start + left->length;
    right_end = right->start + right->length;
    return left->start < right_end && right->start < left_end;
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
    /* Arity is a RANGE. It used to demand zero or all five, which rejected
     * the only grant DISP.asl ever makes (935 alone) and failed StartDevice.
     * The by-value match below is unchanged, so foreign and duplicate vectors
     * still fail closed; only the count moved. */
    if ((memory_count != ASI_DISP_DCP_RESOURCE_COUNT &&
         memory_count != ASI_DISP_DCP_MEMORY_RESOURCE_COUNT) ||
        interrupt_count > ASI_DISP_DCP_INTERRUPT_COUNT) {
        return ASI_DISP_DCP_RESOURCE_ERR_COUNT;
    }
    memset(inventory, 0, sizeof(*inventory));
    for (index = 0; index < memory_count; index++) {
        int role = match_memory(&memory[index]);
        if (role < 0) {
            size_t expected;

            if (memory_count != ASI_DISP_DCP_MEMORY_RESOURCE_COUNT ||
                inventory->boot_framebuffer_present ||
                memory[index].length == 0 ||
                memory[index].start > UINT64_MAX - memory[index].length) {
                return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
            }
            for (expected = 0; expected < ASI_DISP_DCP_RESOURCE_COUNT;
                 expected++) {
                if (ranges_overlap(&memory[index], &expected_memory[expected])) {
                    return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
                }
            }
            inventory->boot_framebuffer = memory[index];
            inventory->boot_framebuffer_present = 1;
            continue;
        }
        if (memory_seen[(size_t)role] != 0) {
            return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
        }
        memory_seen[(size_t)role] = 1;
        inventory->memory[(size_t)role] = memory[index];
    }
    for (index = 0; index < ASI_DISP_DCP_RESOURCE_COUNT; index++) {
        if (memory_seen[index] == 0) {
            return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
        }
    }
    if (memory_count == ASI_DISP_DCP_MEMORY_RESOURCE_COUNT &&
        !inventory->boot_framebuffer_present) {
        return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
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

size_t asi_disp_dcp_resources_granted_interrupts(
    const struct asi_disp_dcp_resource_inventory *inventory,
    uint32_t *out, size_t capacity)
{
    size_t index;
    size_t count = 0;

    if (inventory == NULL || out == NULL ||
        capacity < ASI_DISP_DCP_INTERRUPT_COUNT ||
        !inventory->interrupts_ready) {
        return 0;
    }
    for (index = 0; index < ASI_DISP_DCP_INTERRUPT_COUNT; index++) {
        if (inventory->interrupts[index] != 0u) {
            out[count++] = inventory->interrupts[index];
        }
    }
    return count;
}

int asi_disp_boot_framebuffer_matches(
    const struct asi_disp_dcp_resource_inventory *inventory,
    uint64_t physical_address, uint32_t pitch, uint32_t height)
{
    uint64_t required;

    if (inventory == NULL || !inventory->boot_framebuffer_present ||
        pitch == 0 || height == 0 ||
        (uint64_t)pitch > UINT64_MAX / (uint64_t)height) {
        return 0;
    }
    required = (uint64_t)pitch * (uint64_t)height;
    return inventory->boot_framebuffer.start == physical_address &&
           inventory->boot_framebuffer.length >= required;
}
