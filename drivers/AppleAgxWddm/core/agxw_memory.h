/* SPDX-License-Identifier: MIT */
#ifndef AGXW_MEMORY_H
#define AGXW_MEMORY_H

/*
 * Pure allocation planning for DxgkDdiCreateAllocation.
 *
 * This is the policy boundary between the contract blobs emitted by both
 * Honeykrisp and the D3D UMD and the WDDM allocation fields filled by the
 * miniport.  It deliberately has no WDK dependency: malformed private data,
 * resource/allocation lifetime mismatches, 64 KiB WDDM rounding, and cache/CPU-map
 * policy are exercised under ASan/UBSan before any request reaches VidMm.
 */

#include <stdint.h>

#include "agxw_contract.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_memory_result {
    AGXW_MEMORY_OK = 0,
    AGXW_MEMORY_INVALID = -1,
    AGXW_MEMORY_UNSUPPORTED = -2
};

/* WDDM segment masks use bit (segment_id - 1). */
#define AGXW_APERTURE_SEGMENT_SET (1u << (AGXW_SEGMENT_APERTURE - 1u))

struct agxw_allocation_plan {
    uint64_t requested_size;
    uint64_t allocation_size;
    uint32_t flags;
    uint32_t align_log2;
    uint32_t preferred_segment;
    uint32_t supported_segment_set;
    uint8_t cpu_visible;
    uint8_t cached;
    uint8_t disable_large_page_mapping;
    uint8_t vm_private;
    uint8_t shareable;
    uint8_t primary;
    /* AGXW_ALLOC_DIRECT_SCANOUT: this primary's allocation-owned native pages
     * are the sole GPU/render/display storage domain. */
    uint8_t direct_scanout;
    /* AGXW_ALLOC_SCANOUT_DONOR: latch this allocation as the calling
     * process's pending scanout-content donor. */
    uint8_t scanout_donor;
    /* AGXW_ALLOC_ADOPT_EXISTING: this primary must consume the calling
     * process's donor latch or fail creation entirely. */
    uint8_t adopt_content;
};

/* Resolve an allocation wholly contained in one backing block to the exact
 * native pages that cover it. Both DVAs and the block size must be native-page
 * aligned, so the returned span cannot include a preceding allocation. */
int agxw_native_page_span(
    uint64_t block_dva,
    uint64_t block_size,
    uint64_t allocation_dva,
    uint64_t allocation_size,
    uint64_t page_size,
    uint64_t *first_page,
    uint64_t *page_count);

/*
 * Validate one complete CreateAllocation request and produce the WDDM-neutral
 * output policy for its single allocation.
 *
 * `resource_requested` is DXGK_CREATEALLOCATIONFLAGS.Resource. Contract v2
 * supports one allocation per resource. A Vulkan BO has no resource-level
 * object (`resource_requested == 0`, `resource_blob_size == 0`); a shared
 * allocation must have one because dxgkrnl shares resource handles.
 *
 * On every failure, `out_plan` is zeroed. Returns enum agxw_memory_result.
 */
int agxw_create_allocation_plan(
    const struct agxw_resource_private *resource,
    uint32_t resource_blob_size,
    uint32_t resource_requested,
    uint32_t allocation_count,
    const struct agxw_alloc_private *allocation,
    uint32_t allocation_blob_size,
    struct agxw_allocation_plan *out_plan);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_MEMORY_H */
