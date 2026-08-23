/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_RESOURCES_H
#define AGXW_RESOURCES_H

/* Portable collection/provenance layer around agx-resource-core. */

#include <stddef.h>
#include <stdint.h>

#include "agx_resource.h"
#include "AppleDisplayDcpResourceCore.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_resource_descriptor_kind {
    AGXW_RESOURCE_DESCRIPTOR_OTHER = 0,
    AGXW_RESOURCE_DESCRIPTOR_MEMORY = 1,
    AGXW_RESOURCE_DESCRIPTOR_INTERRUPT = 2
};

enum agxw_resources_status {
    AGXW_RESOURCES_OK = 0,
    AGXW_RESOURCES_ERR_ARGUMENT = -1,
    AGXW_RESOURCES_ERR_COUNT = -2,
    AGXW_RESOURCES_ERR_CONTRACT = -3,
    AGXW_RESOURCES_ERR_PROVENANCE = -4,
    AGXW_RESOURCES_ERR_OBSERVE = -5
};

#define AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX \
    (NTASI_AGX_RESOURCE_COUNT + ASI_DISP_DCP_MEMORY_RESOURCE_COUNT)
#define AGXW_RESOURCE_MEMORY_CACHEABLE_FLAG UINT32_C(0x20)

/* One AGX doorbell plus the optional five-vector DCP set. */
#define AGXW_RESOURCE_MAX_INTERRUPTS (1u + ASI_DISP_DCP_INTERRUPT_COUNT)

struct agxw_resource_inventory {
    struct ntasi_agx_resource_range ranges[NTASI_AGX_RESOURCE_COUNT];
    struct asi_disp_dcp_memory_resource
        display_memory[ASI_DISP_DCP_MEMORY_RESOURCE_COUNT];
    struct asi_disp_dcp_resource_inventory display;
    uint32_t memory_count;
    uint32_t interrupt_count;
    uint32_t first_interrupt_ordinal;
    uint8_t unified_display_present;
};

void agxw_resource_inventory_init(struct agxw_resource_inventory *inventory);
int agxw_resource_inventory_add(
    struct agxw_resource_inventory *inventory,
    enum agxw_resource_descriptor_kind kind,
    uint32_t descriptor_ordinal,
    uint64_t start,
    uint64_t length,
    uint32_t flags);
/* DisplayInterrupts are the vectors published AFTER the AGX doorbell, i.e. the
 * candidate DCP set. Pass NULL/0 to keep the display on bounded polling. They
 * are parameters rather than inventory fields because every crash-forensics
 * offset after this structure is frozen ABI. */
int agxw_resource_inventory_finalize(
    struct agxw_resource_inventory *inventory,
    const uint32_t *display_interrupts,
    size_t display_interrupt_count);

typedef int (*agxw_observe_physical_fn)(
    void *context,
    uint32_t role,
    uint64_t offset,
    uint64_t *out_physical_address);

struct agxw_provenance_failure {
    uint32_t role;
    uint32_t reserved;
    uint64_t offset;
    uint64_t expected_physical;
    uint64_t observed_physical;
};

/* Check every OS page of every mapped range. This proves the virtual mapping
 * has the requested physical provenance without reading an MMIO register. */
int agxw_resource_validate_provenance(
    const struct ntasi_agx_resource_range *ranges,
    size_t count,
    uint64_t os_page_size,
    agxw_observe_physical_fn observe,
    void *observe_context,
    struct agxw_provenance_failure *out_failure);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_RESOURCES_H */
