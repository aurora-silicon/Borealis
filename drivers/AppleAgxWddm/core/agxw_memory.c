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
    plan.cached =
        (allocation->flags & AGXW_ALLOC_WRITEBACK) != 0u ? 1u : 0u;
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
#if AGXW_ENABLE_SCANOUT_ADOPTION
    plan.scanout_donor =
        (allocation->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0u ? 1u : 0u;
    plan.adopt_content =
        (allocation->flags & AGXW_ALLOC_ADOPT_EXISTING) != 0u ? 1u : 0u;
#endif

    *out_plan = plan;
    return AGXW_MEMORY_OK;
}
