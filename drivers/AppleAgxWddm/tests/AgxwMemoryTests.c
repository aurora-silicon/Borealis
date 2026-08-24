/* SPDX-License-Identifier: MIT */
/* Host tests for the DxgkDdiCreateAllocation planning boundary. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_memory.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-memory: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_native_page_span(void)
{
    uint64_t first = UINT64_MAX;
    uint64_t count = UINT64_MAX;

    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100008000), UINT64_C(0x10080),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 2u && count == 5u,
          "native span rounds only the selected allocation tail");
    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100078000), UINT64_C(0x8000),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 30u && count == 2u,
          "native span reaches the exact block end");
    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100007fff), UINT64_C(0x4000),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_INVALID &&
              first == 0u && count == 0u,
          "native span rejects an allocation sharing its leading page");
    check(agxw_native_page_span(
              UINT64_C(0x100000000), UINT64_C(0x80000),
              UINT64_C(0x100078000), UINT64_C(0x8001),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_INVALID &&
              first == 0u && count == 0u,
          "native span rejects a range past the block end");
}

static void test_native_page_cover(void)
{
    uint64_t first = UINT64_MAX;
    uint64_t count = UINT64_MAX;

    check(agxw_native_page_cover(
              UINT64_C(0x100000000), UINT64_C(0x100000),
              UINT64_C(0x100000080), UINT64_C(0x270),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 0u && count == 1u,
          "native cover includes a shared leading command-heap page");
    check(agxw_native_page_cover(
              UINT64_C(0x100000000), UINT64_C(0x100000),
              UINT64_C(0x100003f80), UINT64_C(0x100),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_OK &&
              first == 0u && count == 2u,
          "native cover includes both pages crossed by an unaligned object");
    check(agxw_native_page_cover(
              UINT64_C(0x100000000), UINT64_C(0x100000),
              UINT64_C(0x1000ffff0), UINT64_C(0x11),
              AGXW_PAGE_SIZE, &first, &count) == AGXW_MEMORY_INVALID &&
              first == 0u && count == 0u,
          "native cover rejects a command-heap object past block end");
}

static void test_shadow_copy_epoch(void)
{
    uint8_t reset = UINT8_MAX;
    uint64_t epoch;

    epoch = agxw_shadow_copy_epoch_advance(0u, &reset);
    check(epoch == 1u && reset == 0u,
          "the first shadow-copy epoch is nonzero");
    epoch = agxw_shadow_copy_epoch_advance(epoch, &reset);
    check(epoch == 2u && reset == 0u,
          "ordinary shadow-copy epochs advance exactly once");
    epoch = agxw_shadow_copy_epoch_advance(UINT64_MAX, &reset);
    check(epoch == 1u && reset == 1u,
          "shadow-copy epoch wrap requests a page-stamp reset");
    check(agxw_shadow_copy_epoch_advance(7u, NULL) == 0u,
          "an epoch cannot begin without wrap-reset ownership");

    check(agxw_shadow_copy_epoch_is_duplicate(9u, 9u) == 1,
          "a page copied in this submit is a duplicate");
    check(agxw_shadow_copy_epoch_is_duplicate(9u, 8u) == 0,
          "an older page stamp still needs publication");
    check(agxw_shadow_copy_epoch_is_duplicate(0u, 0u) == 0 &&
              agxw_shadow_copy_epoch_is_duplicate(0u, 9u) == 0,
          "standalone callers never deduplicate without an active epoch");
}

static struct agxw_alloc_private make_allocation(uint64_t size, uint32_t flags)
{
    struct agxw_alloc_private allocation;

    memset(&allocation, 0, sizeof(allocation));
    allocation.version = AGXW_ALLOC_PRIVATE_VERSION;
    allocation.struct_size = sizeof(allocation);
    allocation.size = size;
    allocation.flags = flags;
    allocation.align_log2 = AGXW_PAGE_BITS;
    return allocation;
}

static struct agxw_resource_private make_resource(void)
{
    struct agxw_resource_private resource;

    memset(&resource, 0, sizeof(resource));
    resource.version = AGXW_RESOURCE_PRIVATE_VERSION;
    resource.struct_size = sizeof(resource);
    resource.allocation_count = 1;
    return resource;
}

static int plan(const struct agxw_resource_private *resource,
                uint32_t resource_size, uint32_t resource_requested,
                const struct agxw_alloc_private *allocation,
                struct agxw_allocation_plan *out)
{
    return agxw_create_allocation_plan(
        resource, resource_size, resource_requested, 1, allocation,
        allocation == NULL ? 0u : (uint32_t)sizeof(*allocation), out);
}

static void test_vulkan_bo(void)
{
    struct agxw_alloc_private allocation = make_allocation(1, 0);
    struct agxw_allocation_plan p;

    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "a bare Vulkan BO is accepted");
    check(p.requested_size == 1, "requested size is retained for diagnostics");
    check(p.allocation_size == AGXW_WDDM_LARGE_PAGE_SIZE,
          "one byte rounds to one 64 KiB VidMm page");
    check(p.align_log2 == AGXW_WDDM_LARGE_PAGE_BITS,
          "VidMm allocation alignment is 64 KiB");
    check(p.preferred_segment == AGXW_SEGMENT_APERTURE,
          "the only segment is preferred");
    check(p.supported_segment_set == AGXW_APERTURE_SEGMENT_SET,
          "read/write segment mask names the aperture");
    check(p.cpu_visible == 1, "ordinary BO is CPU-visible");
    check(p.cached == 0,
          "ordinary BO is write-combined like an Asahi GEM BO");
    check(p.shadow_cached == 1,
          "ordinary BO keeps representational fallback in cached storage");
    check(p.disable_large_page_mapping == 0,
          "64 KiB allocation-page mapping remains enabled");
    check(p.vm_private == 0 && p.shareable == 0,
          "ordinary BO has neither lifetime modifier");

    allocation.size = AGXW_WDDM_LARGE_PAGE_SIZE * 3u;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "an aligned allocation is accepted");
    check(p.allocation_size == AGXW_WDDM_LARGE_PAGE_SIZE * 3u,
          "an aligned size is not enlarged");

    allocation.size = AGXW_WDDM_LARGE_PAGE_SIZE + 1u;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "an unaligned allocation is accepted");
    check(p.allocation_size == AGXW_WDDM_LARGE_PAGE_SIZE * 2u,
          "an unaligned size rounds up exactly once");
}

static void test_allocation_policy(void)
{
    struct agxw_alloc_private allocation =
        make_allocation(AGXW_PAGE_SIZE,
                        AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE);
    struct agxw_allocation_plan p;

    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "writeback VM-private BO is accepted");
    check(p.cached == 1, "WRITEBACK becomes a cached allocation");
    check(p.shadow_cached == 1,
          "writeback BO uses cached representational fallback");
    check(p.vm_private == 1, "VM_PRIVATE is retained in the plan");
    check(p.sparse_shadow == 1,
          "ordinary VM-private BO defers physical shadow backing");
    check(p.native_local == 0 &&
              p.preferred_segment == AGXW_SEGMENT_APERTURE &&
              p.supported_segment_set == AGXW_APERTURE_SEGMENT_SET,
          "writeback private BO remains aperture-only for the first gate");

    allocation = make_allocation(AGXW_PAGE_SIZE, AGXW_ALLOC_NO_CPU_MAP);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "GPU-only BO is accepted");
    check(p.cpu_visible == 0, "NO_CPU_MAP suppresses CPU-visible allocation flag");
    check(p.cached == 0,
          "ordinary NO_CPU_MAP BO retains the WC allocation contract");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "non-WRITEBACK VM-private BO is accepted as WC");
    check(p.cached == 0 && p.shadow_cached == 1 && p.sparse_shadow == 1,
          "ordinary source is WC while sparse fallback remains cached");
    check(p.native_local == 1 &&
              p.preferred_segment == AGXW_SEGMENT_LOCAL &&
              p.supported_segment_set ==
                  (AGXW_LOCAL_SEGMENT_SET | AGXW_APERTURE_SEGMENT_SET),
          "write-combined private BO prefers local with aperture fallback");

    allocation = make_allocation(AGXW_PAGE_SIZE, 0);
    allocation.align_log2 = 0;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK,
          "zero alignment selects the contract default");
    check(p.align_log2 == AGXW_WDDM_LARGE_PAGE_BITS,
          "default request is strengthened to 64 KiB alignment");

    allocation.align_log2 = AGXW_PAGE_BITS + 1u;
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.align_log2 == AGXW_WDDM_LARGE_PAGE_BITS,
          "a 32 KiB request is satisfied by the stronger 64 KiB alignment");

    allocation.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS + 1u;
    memset(&p, 0xa5, sizeof(p));
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_UNSUPPORTED,
          "a request above 64 KiB fails closed");
    check(p.allocation_size == 0 && p.flags == 0,
          "unsupported alignment leaves no partial output plan");
}

static void test_sparse_shadow_policy(void)
{
    struct agxw_resource_private resource = make_resource();
    struct agxw_alloc_private allocation;
    struct agxw_allocation_plan p;

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.sparse_shadow == 1 && p.native_local == 0,
          "writeback private allocation retains sparse aperture fallback");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_VM_PRIVATE);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.sparse_shadow == 1 && p.native_local == 1,
          "write-combined private allocation enters native local memory");

    allocation = make_allocation(AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.sparse_shadow == 0 && p.native_local == 0 &&
              p.preferred_segment == AGXW_SEGMENT_APERTURE,
          "non-VM-private allocation keeps eager fallback backing");

    allocation = make_allocation(AGXW_PAGE_SIZE, 0);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_OK &&
              p.cached == 0 && p.shadow_cached == 1 &&
              p.sparse_shadow == 0 && p.native_local == 0,
          "eager ordinary source is WC and fallback stays cached");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0 && p.native_local == 0,
          "shared and imported allocation keeps eager fallback backing");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0,
          "primary keeps eager fallback backing");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                            AGXW_ALLOC_DIRECT_SCANOUT |
                            AGXW_ALLOC_NO_CPU_MAP);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0,
          "direct scanout keeps eager canonical backing");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK &&
              p.sparse_shadow == 0,
          "scanout donor keeps eager canonical backing");
}

static void abort_prepared(uint8_t *states, size_t count, size_t *leases)
{
    size_t index;

    for (index = 0; index < count; index++) {
        if (states[index] != AGXW_SHADOW_BACKING_PREPARED) {
            continue;
        }
        check(agxw_shadow_backing_transition(
                  &states[index], AGXW_SHADOW_BACKING_ABORT) ==
                  AGXW_MEMORY_OK,
              "abort releases a prepared ownership state");
        (*leases)--;
    }
}

static int prepare_with_fault(uint8_t *states, size_t count,
                              size_t fail_ordinal, size_t *leases)
{
    size_t index;
    size_t ordinal = 0;

    for (index = 0; index < count; index++) {
        if (states[index] == AGXW_SHADOW_BACKING_LIVE) {
            continue;
        }
        ordinal++;
        if (ordinal == fail_ordinal) {
            abort_prepared(states, count, leases);
            return AGXW_MEMORY_INVALID;
        }
        if (agxw_shadow_backing_transition(
                &states[index], AGXW_SHADOW_BACKING_PREPARE) !=
            AGXW_MEMORY_OK) {
            abort_prepared(states, count, leases);
            return AGXW_MEMORY_INVALID;
        }
        (*leases)++;
    }
    return AGXW_MEMORY_OK;
}

static void test_sparse_shadow_lifecycle(void)
{
    uint8_t states[4] = {0};
    uint64_t identity[4] = {0};
    size_t leases = 0;
    size_t index;

    check(prepare_with_fault(states, 4, 3, &leases) ==
              AGXW_MEMORY_INVALID,
          "fault injection stops the third physical leaf preparation");
    check(leases == 0 && states[0] == AGXW_SHADOW_BACKING_INACTIVE &&
              states[1] == AGXW_SHADOW_BACKING_INACTIVE &&
              states[2] == AGXW_SHADOW_BACKING_INACTIVE &&
              states[3] == AGXW_SHADOW_BACKING_INACTIVE,
          "failed transaction releases every newly prepared leaf");

    check(prepare_with_fault(states, 4, 0, &leases) == AGXW_MEMORY_OK &&
              leases == 4,
          "successful first fallback prepares one leaf per replacement");
    for (index = 0; index < 4; index++) {
        identity[index] = UINT64_C(0x40000000) +
                          (uint64_t)index * AGXW_PAGE_SIZE;
        check(agxw_shadow_backing_transition(
                  &states[index], AGXW_SHADOW_BACKING_COMMIT) ==
                  AGXW_MEMORY_OK,
              "commit publishes prepared leaf ownership");
    }
    check(leases == 4 && states[0] == AGXW_SHADOW_BACKING_LIVE &&
              states[3] == AGXW_SHADOW_BACKING_LIVE,
          "committed fallback leaves remain live");

    check(prepare_with_fault(states, 4, 0, &leases) == AGXW_MEMORY_OK &&
              leases == 4 && identity[0] == UINT64_C(0x40000000) &&
              identity[3] == UINT64_C(0x4000c000),
          "replacement reuses each live physical identity");

    check(agxw_shadow_backing_transition(
              &states[2], AGXW_SHADOW_BACKING_RELEASE) == AGXW_MEMORY_OK,
          "shadow-to-direct releases its live physical leaf");
    leases--;
    check(states[2] == AGXW_SHADOW_BACKING_INACTIVE && leases == 3,
          "direct leaf leaves no fallback lease behind");

    check(agxw_shadow_backing_transition(
              &states[0], AGXW_SHADOW_BACKING_PREPARE) ==
              AGXW_MEMORY_INVALID &&
              states[0] == AGXW_SHADOW_BACKING_LIVE,
          "invalid transition cannot replace a live ownership state");
}

static void test_resource_ownership(void)
{
    struct agxw_resource_private resource = make_resource();
    struct agxw_alloc_private allocation =
        make_allocation(AGXW_PAGE_SIZE,
                        AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE);
    struct agxw_allocation_plan p;

    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_INVALID,
          "a shareable bare allocation is rejected");
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "a shareable resource-owned allocation is accepted");
    check(p.shareable == 1, "shareable policy is retained");
    check(p.cached == 1,
          "standard-allocation WRITEBACK policy is retained");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK && p.shareable == 1 && p.cached == 0,
          "ordinary shared allocation keeps one WC cache contract");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "shareable primary allocation is accepted");
    check(p.primary == 1 && p.shareable == 1 && p.cpu_visible == 1,
          "primary identity and CPU-visible ownership are retained");
    check(p.cached == 0 && p.shadow_cached == 1,
          "primary source is WC and noncanonical fallback stays cached");

    allocation.flags |= AGXW_ALLOC_WRITEBACK;
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "cached primary fails before the WDDM allocation boundary");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE);
    check(plan(NULL, 0, 1, &allocation, &p) == AGXW_MEMORY_OK,
          "a shareable Vulkan resource needs no resource-private blob");
    check(p.shareable == 1,
          "blob-less Vulkan resource retains shareable ownership");

    allocation.flags = 0;
    check(plan(&resource, sizeof(resource), 0, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "resource data without the Resource flag is rejected");
    check(plan(NULL, 0, 1, &allocation, &p) == AGXW_MEMORY_INVALID,
          "a non-shareable Resource still requires a resource blob");

    resource.allocation_count = 2;
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "resource allocation-count mismatch is rejected");
}

static void test_scanout_donor_adoption(void)
{
    struct agxw_resource_private resource = make_resource();
    struct agxw_alloc_private allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR);
    struct agxw_allocation_plan p;

    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "scanout donor allocation is accepted");
    check(p.scanout_donor == 1 && p.adopt_content == 0,
          "donor identity is carried into the plan");
    check(p.cached == 0 && p.shadow_cached == 0 &&
              p.shareable == 1 && p.primary == 0,
          "donor stays the write-combined shareable non-primary class");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                            AGXW_ALLOC_DIRECT_SCANOUT |
                            AGXW_ALLOC_NO_CPU_MAP);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "one-allocation direct scanout primary is accepted");
    check(p.direct_scanout == 1 && p.primary == 1 && p.shareable == 1 &&
              p.cached == 0 && p.shadow_cached == 0 &&
              p.cpu_visible == 0 &&
              p.scanout_donor == 0 &&
              p.adopt_content == 0,
          "direct scanout is GPU/DCP-only and independent of adoption");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                            AGXW_ALLOC_ADOPT_EXISTING);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_OK,
          "adopting primary allocation is accepted");
    check(p.adopt_content == 1 && p.scanout_donor == 0 && p.primary == 1,
          "adoption identity is carried into the plan");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_ADOPT_EXISTING);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "a non-primary adopter fails before the WDDM boundary");

    allocation = make_allocation(
        AGXW_PAGE_SIZE, AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE |
                            AGXW_ALLOC_SCANOUT_DONOR);
    check(plan(&resource, sizeof(resource), 1, &allocation, &p) ==
              AGXW_MEMORY_INVALID,
          "a cached scanout donor fails before the WDDM boundary");
}

static void test_malformed_requests(void)
{
    struct agxw_alloc_private allocation = make_allocation(AGXW_PAGE_SIZE, 0);
    struct agxw_allocation_plan p;

    check(agxw_create_allocation_plan(NULL, 0, 0, 0, &allocation,
                                      sizeof(allocation), &p) ==
              AGXW_MEMORY_INVALID,
          "zero allocations are rejected");
    check(agxw_create_allocation_plan(NULL, 0, 0, 2, &allocation,
                                      sizeof(allocation), &p) ==
              AGXW_MEMORY_INVALID,
          "multiple allocations are rejected in contract v2");
    check(agxw_create_allocation_plan(NULL, 0, 2, 1, &allocation,
                                      sizeof(allocation), &p) ==
              AGXW_MEMORY_INVALID,
          "non-boolean resource flag is rejected");
    check(plan(NULL, 0, 0, NULL, &p) == AGXW_MEMORY_INVALID,
          "NULL allocation private data is rejected");
    check(agxw_create_allocation_plan(NULL, 0, 0, 1, &allocation,
                                      sizeof(allocation), NULL) ==
              AGXW_MEMORY_INVALID,
          "NULL output is rejected");

    allocation.size = 0;
    memset(&p, 0xa5, sizeof(p));
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_INVALID,
          "zero-sized allocation is rejected");
    check(p.allocation_size == 0 && p.requested_size == 0,
          "invalid request leaves output zeroed");

    allocation = make_allocation(
        UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK + 1u, 0);
    check(plan(NULL, 0, 0, &allocation, &p) == AGXW_MEMORY_INVALID,
          "64 KiB round-up overflow is rejected by the planner");
}

int main(void)
{
    test_native_page_span();
    test_native_page_cover();
    test_shadow_copy_epoch();
    test_vulkan_bo();
    test_allocation_policy();
    test_sparse_shadow_policy();
    test_sparse_shadow_lifecycle();
    test_resource_ownership();
    test_scanout_donor_adoption();
    test_malformed_requests();

    printf("agxw-memory: OK (%d checks)\n", g_checks);
    return 0;
}
