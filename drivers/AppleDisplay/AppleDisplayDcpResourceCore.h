/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DCP_RESOURCE_CORE_H
#define ASI_APPLE_DISPLAY_DCP_RESOURCE_CORE_H

#include <stddef.h>
#include <stdint.h>

#define ASI_DISP_DCP_RESOURCE_COUNT 6u
#define ASI_DISP_DCP_MEMORY_RESOURCE_COUNT \
    (ASI_DISP_DCP_RESOURCE_COUNT + 1u)
#define ASI_DISP_DCP_INTERRUPT_COUNT 5u

#define ASI_DISP_DCP_REG0_BASE UINT64_C(0x388000000)
#define ASI_DISP_DCP_REG0_LENGTH UINT64_C(0x0061c000)
#define ASI_DISP_DCP_DART_BASE UINT64_C(0x38930c000)
#define ASI_DISP_DCP_DART_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DISP0_DART_BASE UINT64_C(0x389304000)
#define ASI_DISP_DISP0_DART_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_REG1_BASE UINT64_C(0x389320000)
#define ASI_DISP_DCP_REG1_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_REG2_BASE UINT64_C(0x389344000)
#define ASI_DISP_DCP_REG2_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_REG3_BASE UINT64_C(0x389800000)
#define ASI_DISP_DCP_REG3_LENGTH UINT64_C(0x00800000)

#define ASI_DISP_DCP_ASC_CPU_BASE UINT64_C(0x389c00000)
#define ASI_DISP_DCP_ASC_CPU_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_MAILBOX_BASE UINT64_C(0x389c08000)
#define ASI_DISP_DCP_MAILBOX_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_ASC_CPU_OFFSET \
    (ASI_DISP_DCP_ASC_CPU_BASE - ASI_DISP_DCP_REG3_BASE)
#define ASI_DISP_DCP_MAILBOX_OFFSET \
    (ASI_DISP_DCP_MAILBOX_BASE - ASI_DISP_DCP_REG3_BASE)

#define ASI_DISP_DCP_DART_IRQ 911u
#define ASI_DISP_DCP_MAILBOX_IRQ0 932u
#define ASI_DISP_DCP_MAILBOX_IRQ1 933u
#define ASI_DISP_DCP_MAILBOX_IRQ2 934u
#define ASI_DISP_DCP_MAILBOX_IRQ3 935u

enum asi_disp_dcp_resource_status {
    ASI_DISP_DCP_RESOURCE_OK = 0,
    ASI_DISP_DCP_RESOURCE_ERR_ARGUMENT = -100,
    ASI_DISP_DCP_RESOURCE_ERR_COUNT = -101,
    ASI_DISP_DCP_RESOURCE_ERR_MEMORY = -102,
    ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT = -103,
};

enum asi_disp_dcp_resource_role {
    ASI_DISP_DCP_RESOURCE_REG0 = 0,
    ASI_DISP_DCP_RESOURCE_DCP_DART,
    ASI_DISP_DCP_RESOURCE_DISP0_DART,
    ASI_DISP_DCP_RESOURCE_REG1,
    ASI_DISP_DCP_RESOURCE_REG2,
    ASI_DISP_DCP_RESOURCE_REG3,
};

struct asi_disp_dcp_memory_resource {
    uint64_t start;
    uint64_t length;
};

struct asi_disp_dcp_resource_inventory {
    struct asi_disp_dcp_memory_resource
        memory[ASI_DISP_DCP_RESOURCE_COUNT];
    struct asi_disp_dcp_memory_resource boot_framebuffer;
    uint32_t interrupts[ASI_DISP_DCP_INTERRUPT_COUNT];
    int boot_framebuffer_present;
    int polling_only;
    int interrupts_ready;
};

/*
 * Validate the exact J414s DCP/DART resource set plus an optional seventh
 * boot-framebuffer window. The latter is a PnP ownership association for
 * dxgkrnl and is never mapped as DCP MMIO. Memory ordering is ignored and
 * output is normalized by role. Interrupts are deliberately all-or-none:
 * zero means bounded polling bring-up; exactly {911,932,933,934,935} enables
 * the later ISR path. Partial or unexpected interrupt routing is rejected.
 */
int asi_disp_dcp_resources_validate(
    const struct asi_disp_dcp_memory_resource *memory, size_t memory_count,
    const uint32_t *interrupts, size_t interrupt_count,
    struct asi_disp_dcp_resource_inventory *inventory);

/* Match the later DxgkCbAcquirePostDisplayOwnership result against the
 * firmware-published ownership resource without mapping that resource. */
int asi_disp_boot_framebuffer_matches(
    const struct asi_disp_dcp_resource_inventory *inventory,
    uint64_t physical_address, uint32_t pitch, uint32_t height);

#endif
