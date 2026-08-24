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
#define AGXW_LOCAL_SEGMENT_SET (1u << (AGXW_SEGMENT_LOCAL - 1u))

struct agxw_allocation_plan {
    uint64_t requested_size;
    uint64_t allocation_size;
    uint32_t flags;
    uint32_t align_log2;
    uint32_t preferred_segment;
    uint32_t supported_segment_set;
    uint8_t cpu_visible;
    /* CPU mapping class of the VidMm allocation. */
    uint8_t cached;
    /* CPU mapping class of driver-owned representational backing. */
    uint8_t shadow_cached;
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
    /* Ordinary VM-private BOs admit fallback metadata at create time but do
     * not consume a physical native-page shadow until a fragmented mapping
     * actually needs one.  Shared, display, direct-scanout and standard WDDM
     * allocations keep eager backing because other devices or DDIs may need a
     * stable physical identity before the first GPU page-table update. */
    uint8_t sparse_shadow;
    /* Private, non-shared BOs prefer native local backing. Aperture residency
     * and sparse shadows remain available for eviction and fail-closed repair. */
    uint8_t native_local;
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

/* Resolve an arbitrarily aligned suballocation to every native page it
 * intersects. The containing block remains native-page aligned; the returned
 * span deliberately includes shared leading and trailing pages. */
int agxw_native_page_cover(
    uint64_t block_dva,
    uint64_t block_size,
    uint64_t allocation_dva,
    uint64_t allocation_size,
    uint64_t page_size,
    uint64_t *first_page,
    uint64_t *page_count);

enum agxw_shadow_backing_ownership {
    AGXW_SHADOW_BACKING_INACTIVE = 0,
    AGXW_SHADOW_BACKING_PREPARED = 1,
    AGXW_SHADOW_BACKING_LIVE = 2
};

enum agxw_shadow_backing_event {
    AGXW_SHADOW_BACKING_PREPARE = 1,
    AGXW_SHADOW_BACKING_COMMIT = 2,
    AGXW_SHADOW_BACKING_ABORT = 3,
    AGXW_SHADOW_BACKING_RELEASE = 4
};

/* Apply one physical-shadow ownership transition.  The KMD calls this at the
 * same points where it leases, publishes, aborts or releases one native page.
 * Invalid transitions leave the input state unchanged. */
int agxw_shadow_backing_transition(
    uint8_t *state, enum agxw_shadow_backing_event event);

/* Advance the submit-scoped source->shadow publication epoch. Epoch zero is
 * reserved for callers outside a final submit sync, so wrapping UINT64_MAX
 * returns one and tells the KMD to clear every live page's old stamp first. */
uint64_t agxw_shadow_copy_epoch_advance(
    uint64_t current_epoch, uint8_t *reset_page_epochs);

/* A zero active epoch deliberately never suppresses a copy: display refresh,
 * paging, and legacy standalone callers retain their pre-epoch semantics. */
int agxw_shadow_copy_epoch_is_duplicate(
    uint64_t active_epoch, uint64_t page_epoch);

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
