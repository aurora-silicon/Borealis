/* SPDX-License-Identifier: MIT */
/* See agxw_memory.h. Every operation here is total and side-effect-free. */

#include "agxw_memory.h"

static void agxw_allocation_plan_zero(struct agxw_allocation_plan *plan)
{
    struct agxw_allocation_plan zero = {0};

    if (plan != NULL) {
        *plan = zero;
    }
}

int agxw_native_page_span(
    uint64_t block_dva,
    uint64_t block_size,
    uint64_t allocation_dva,
    uint64_t allocation_size,
    uint64_t page_size,
    uint64_t *first_page,
    uint64_t *page_count)
{
    uint64_t offset;
    uint64_t pages;

    if (first_page == NULL || page_count == NULL)
        return AGXW_MEMORY_INVALID;
    *first_page = 0u;
    *page_count = 0u;
    if (page_size == 0u || (page_size & (page_size - 1u)) != 0u ||
        (block_dva & (page_size - 1u)) != 0u ||
        (block_size & (page_size - 1u)) != 0u ||
        (allocation_dva & (page_size - 1u)) != 0u ||
        allocation_size == 0u || allocation_dva < block_dva)
        return AGXW_MEMORY_INVALID;
    offset = allocation_dva - block_dva;
    if (offset > block_size || allocation_size > block_size - offset)
        return AGXW_MEMORY_INVALID;
    pages = 1u + (allocation_size - 1u) / page_size;
    if (offset / page_size > block_size / page_size - pages)
        return AGXW_MEMORY_INVALID;
    *first_page = offset / page_size;
    *page_count = pages;
    return AGXW_MEMORY_OK;
}

int agxw_shadow_backing_transition(
    uint8_t *state, enum agxw_shadow_backing_event event)
{
    uint8_t next;

    if (state == NULL) {
        return AGXW_MEMORY_INVALID;
    }
    next = *state;
    switch (event) {
    case AGXW_SHADOW_BACKING_PREPARE:
        if (*state != AGXW_SHADOW_BACKING_INACTIVE) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_PREPARED;
        break;
    case AGXW_SHADOW_BACKING_COMMIT:
        if (*state != AGXW_SHADOW_BACKING_PREPARED) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_LIVE;
        break;
    case AGXW_SHADOW_BACKING_ABORT:
        if (*state != AGXW_SHADOW_BACKING_PREPARED) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_INACTIVE;
        break;
    case AGXW_SHADOW_BACKING_RELEASE:
        if (*state != AGXW_SHADOW_BACKING_LIVE) {
            return AGXW_MEMORY_INVALID;
        }
        next = AGXW_SHADOW_BACKING_INACTIVE;
        break;
    default:
        return AGXW_MEMORY_INVALID;
    }
    *state = next;
    return AGXW_MEMORY_OK;
}

int agxw_create_allocation_plan(
    const struct agxw_resource_private *resource,
    uint32_t resource_blob_size,
    uint32_t resource_requested,
    uint32_t allocation_count,
    const struct agxw_alloc_private *allocation,
    uint32_t allocation_blob_size,
    struct agxw_allocation_plan *out_plan)
{
    struct agxw_allocation_plan plan = {0};
    uint32_t align_log2;

    if (out_plan == NULL) {
        return AGXW_MEMORY_INVALID;
    }
    agxw_allocation_plan_zero(out_plan);

    if (resource_requested > 1u ||
        allocation_count != AGXW_MAX_ALLOCATIONS_PER_RESOURCE) {
        return AGXW_MEMORY_INVALID;
    }

    if (agxw_alloc_private_validate(allocation, allocation_blob_size) != 0) {
        return AGXW_MEMORY_INVALID;
    }

    if (resource_requested != 0u) {
        if (resource_blob_size != 0u &&
            (agxw_resource_private_validate(resource, resource_blob_size) != 0 ||
             resource->allocation_count != allocation_count)) {
            return AGXW_MEMORY_INVALID;
        }
        /* Vulkan has no runtime resource/allocation split, so Honeykrisp
         * creates resource-scoped external-memory allocations with no
         * resource-private blob.  The resource flag still provides the
         * lifetime/share handle; admit the blob-less form only for the one
         * allocation policy that actually needs that owner. */
        if (resource_blob_size == 0u &&
            (allocation->flags & AGXW_ALLOC_SHAREABLE) == 0u) {
            return AGXW_MEMORY_INVALID;
        }
    } else if (resource_blob_size != 0u) {
        /* A resource blob without DXGK_CREATEALLOCATIONFLAGS.Resource would
         * have no lifetime owner and could never be destroyed correctly. */
        return AGXW_MEMORY_INVALID;
    }

    /* dxgkrnl's KMT global/NT sharing handles name resources, not bare
     * allocations. Refuse a shareable BO outside a resource rather than let
     * creation succeed and fail later at D3DKMTShareObjects. */
    if ((allocation->flags & AGXW_ALLOC_SHAREABLE) != 0u &&
        resource_requested == 0u) {
        return AGXW_MEMORY_INVALID;
    }

    align_log2 = allocation->align_log2 == 0u
                     ? AGXW_PAGE_BITS
                     : allocation->align_log2;

    /* WDDM 2.0 interprets DXGK_ALLOCATIONINFO's union as byte Alignment. The
     * aperture advertises Use64KBPages, so every resident allocation must be
     * 64 KiB aligned and sized even though AGX itself walks four native
     * 16 KiB PTEs for each such VidMm page. A private request up to that value
     * is satisfied by the stronger alignment; a larger request still fails
     * closed until it has an explicit contract. */
    if (align_log2 > AGXW_WDDM_LARGE_PAGE_BITS) {
        return AGXW_MEMORY_UNSUPPORTED;
    }

    if (allocation->size > UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK) {
        return AGXW_MEMORY_INVALID;
    }

    plan.requested_size = allocation->size;
    plan.allocation_size =
        (allocation->size + AGXW_WDDM_LARGE_PAGE_MASK) &
        ~AGXW_WDDM_LARGE_PAGE_MASK;
    plan.flags = allocation->flags;
    plan.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS;
    plan.preferred_segment = AGXW_SEGMENT_APERTURE;
    plan.supported_segment_set = AGXW_APERTURE_SEGMENT_SET;
    plan.cpu_visible =
        (allocation->flags & AGXW_ALLOC_NO_CPU_MAP) == 0u ? 1u : 0u;
    /*
     * Noncached is the SCARCE attribute, so require a reason for it.
     *
     * This used to be "cached if and only if the UMD set WRITEBACK", which
     * meant every buffer Mesa did not explicitly mark writeback -- i.e. most
     * GPU-private buffers -- landed in the noncached half.  That half is the
     * one resource on this device that cannot grow: ARM64 forbids the cached
     * linear-map alias a noncached system allocation would leave behind, so it
     * is exactly the carveout and nothing more.  The cached half, by contrast,
     * may now spill into the noncached half and beyond that into contiguous
     * system memory.  Measured with a live desktop: noncached 44282/49152 used
     * with 296 lease failures, while cached had spilled 52 times and the
     * elastic path had not been needed once.
     *
     * Only a scanout donor architecturally REQUIRES noncached -- DCP reads
     * those pages and the CPU must not hold them dirty, which is what
     * AgxwMemoryAdoptDonorLocked enforces with Plan.cached != 0.  Everything
     * else is cached, which is also the faster mapping for CPU access.
     */
    /* Only canonical DCP backing needs the noncached carveout.
     *
     * AGXW_ALLOC_PRIMARY used to force noncached too, on the assumption DCP
     * might scan the primary's own pages.  It does not: the display path runs
     * the mirror (SCANOUT_BACKING fallback_backed=1, ADOPT latch=0), so DCP
     * scans driver-owned donor pages and the primary is only ever the SOURCE
     * of a copy -- which the CPU and GPU both do perfectly well cached.
     *
     * Charging every primary to the noncached half is what exhausted it.
     * Measured 2026-08-18 on 0.1.533 with a live desktop: enlarging the
     * noncached half 49152 -> 57344 pages did NOT help, because demand simply
     * grew into it -- noncached 57334/57344 leased, TEN pages free, and five
     * 23,789,568-byte noncached provisions failed
     * (CREATE_ALLOCATION_FAILURE stage=6 cache_class=2).  Resizing the halves
     * cannot fix an unbounded demand; only classifying correctly can.
     *
     * Cached is the right home for a primary: it is the elastic class, so it
     * escapes to contiguous system memory when the carveout half is out
     * (BACKING_POOL_ELASTIC), whereas noncached can never grow (ARM64 forbids
     * the cached alias -- see WHY THE CARVEOUT EXISTS in AppleAgxWddm.h).
     *
     * A direct primary explicitly carries AGXW_ALLOC_DIRECT_SCANOUT and lands
     * noncached by this same rule. A bare PRIMARY remains cached and cannot be
     * mistaken for a display-readable allocation. */
    plan.cached =
        ((allocation->flags & AGXW_ALLOC_WRITEBACK) != 0u ||
         (allocation->flags & (AGXW_ALLOC_SCANOUT_DONOR |
                               AGXW_ALLOC_DIRECT_SCANOUT)) == 0u)
            ? 1u
            : 0u;
    /* The segment advertises Use64KBPages and the WDK-facing allocation
     * descriptor requires/recommends 64 KiB pages. DisableLargePageMapping
     * must therefore remain clear. Setting it inverted the contract and made
     * VidMm publish unrelated 4 KiB PFNs that a native 16 KiB UAT leaf cannot
     * represent. */
    plan.disable_large_page_mapping = 0u;
    plan.vm_private =
        (allocation->flags & AGXW_ALLOC_VM_PRIVATE) != 0u ? 1u : 0u;
    plan.shareable =
        (allocation->flags & AGXW_ALLOC_SHAREABLE) != 0u ? 1u : 0u;
    plan.primary =
        (allocation->flags & AGXW_ALLOC_PRIMARY) != 0u ? 1u : 0u;
    plan.direct_scanout =
        (allocation->flags & AGXW_ALLOC_DIRECT_SCANOUT) != 0u ? 1u : 0u;
#if AGXW_ENABLE_SCANOUT_ADOPTION
    plan.scanout_donor =
        (allocation->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0u ? 1u : 0u;
    plan.adopt_content =
        (allocation->flags & AGXW_ALLOC_ADOPT_EXISTING) != 0u ? 1u : 0u;
#endif
    plan.sparse_shadow =
        plan.vm_private != 0u && plan.shareable == 0u &&
        plan.primary == 0u && plan.direct_scanout == 0u &&
        plan.scanout_donor == 0u && plan.adopt_content == 0u &&
        allocation->reserved == 0u
            ? 1u
            : 0u;

    *out_plan = plan;
    return AGXW_MEMORY_OK;
}
