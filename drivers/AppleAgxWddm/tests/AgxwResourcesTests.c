/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_resources.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-resources: FAIL: %s\n", what);
        exit(1);
    }
}

static void make_valid_ranges(
    struct ntasi_agx_resource_range ranges[NTASI_AGX_RESOURCE_COUNT])
{
    memset(ranges, 0, sizeof(*ranges) * NTASI_AGX_RESOURCE_COUNT);
    ranges[NTASI_AGX_RESOURCE_ASC].start = NTASI_AGX_T6020_ASC_BASE;
    ranges[NTASI_AGX_RESOURCE_ASC].length = NTASI_AGX_T6020_ASC_SIZE;
    ranges[NTASI_AGX_RESOURCE_SGX].start = NTASI_AGX_T6020_SGX_BASE;
    ranges[NTASI_AGX_RESOURCE_SGX].length = NTASI_AGX_T6020_SGX_SIZE;
    ranges[NTASI_AGX_RESOURCE_TTBS].start = UINT64_C(0x100000000);
    ranges[NTASI_AGX_RESOURCE_TTBS].length = UINT64_C(0x4000);
    ranges[NTASI_AGX_RESOURCE_PAGETABLES].start = UINT64_C(0x100004000);
    ranges[NTASI_AGX_RESOURCE_PAGETABLES].length = UINT64_C(0x40000);
    ranges[NTASI_AGX_RESOURCE_HANDOFF].start = UINT64_C(0x100044000);
    ranges[NTASI_AGX_RESOURCE_HANDOFF].length = UINT64_C(0x4000);
    ranges[NTASI_AGX_RESOURCE_HWDATA_A].start = UINT64_C(0x100048000);
    ranges[NTASI_AGX_RESOURCE_HWDATA_A].length =
        NTASI_AGX_T6020_HWDATA_A_RESERVATION_SIZE;
    ranges[NTASI_AGX_RESOURCE_HWDATA_B].start = UINT64_C(0x100050000);
    ranges[NTASI_AGX_RESOURCE_HWDATA_B].length =
        NTASI_AGX_T6020_HWDATA_B_RESERVATION_SIZE;
    ranges[NTASI_AGX_RESOURCE_GLOBALS].start = UINT64_C(0x100054000);
    ranges[NTASI_AGX_RESOURCE_GLOBALS].length =
        NTASI_AGX_T6020_GLOBALS_RESERVATION_SIZE;
}

static void add_inventory_ranges(
    struct agxw_resource_inventory *inventory,
    const struct ntasi_agx_resource_range ranges[NTASI_AGX_RESOURCE_COUNT])
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_RESOURCE_COUNT; i++) {
        check(agxw_resource_inventory_add(
                  inventory, AGXW_RESOURCE_DESCRIPTOR_MEMORY, i,
                  ranges[i].start, ranges[i].length, 0u) ==
                  AGXW_RESOURCES_OK,
              "memory descriptor adds");
    }
}

static void add_unified_display_ranges(
    struct agxw_resource_inventory *inventory)
{
    static const struct asi_disp_dcp_memory_resource display[] = {
        {ASI_DISP_DCP_REG0_BASE, ASI_DISP_DCP_REG0_LENGTH},
        {ASI_DISP_DCP_DART_BASE, ASI_DISP_DCP_DART_LENGTH},
        {ASI_DISP_DISP0_DART_BASE, ASI_DISP_DISP0_DART_LENGTH},
        {ASI_DISP_DCP_REG1_BASE, ASI_DISP_DCP_REG1_LENGTH},
        {ASI_DISP_DCP_REG2_BASE, ASI_DISP_DCP_REG2_LENGTH},
        {ASI_DISP_DCP_REG3_BASE, ASI_DISP_DCP_REG3_LENGTH},
        {UINT64_C(0x103df798000), UINT64_C(0x01800000)},
    };
    uint32_t i;

    for (i = 0u; i < ASI_DISP_DCP_MEMORY_RESOURCE_COUNT; i++) {
        check(agxw_resource_inventory_add(
                  inventory, AGXW_RESOURCE_DESCRIPTOR_MEMORY,
                  NTASI_AGX_RESOURCE_COUNT + i,
                  display[i].start, display[i].length, 0u) ==
                  AGXW_RESOURCES_OK,
              "unified display descriptor adds");
    }
}

static void add_backing_pool_range(
    struct agxw_resource_inventory *inventory, uint32_t flags)
{
    check(agxw_resource_inventory_add(
              inventory, AGXW_RESOURCE_DESCRIPTOR_MEMORY,
              AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX,
              UINT64_C(0x1039f794000), UINT64_C(0x40004000), flags) ==
              AGXW_RESOURCES_OK,
          "backing-pool descriptor adds at memory index 15");
}

static void test_inventory(void)
{
    struct ntasi_agx_resource_range ranges[NTASI_AGX_RESOURCE_COUNT];
    struct agxw_resource_inventory inventory;

    make_valid_ranges(ranges);
    agxw_resource_inventory_init(&inventory);
    check(inventory.first_interrupt_ordinal == UINT32_MAX,
          "inventory starts with no interrupt");
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_OTHER, 0u, 99u, 99u,
              0u) ==
              AGXW_RESOURCES_OK,
          "unrelated translated resource is ignored");
    add_inventory_ranges(&inventory, ranges);
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_INTERRUPT, 19u, 0u, 0u,
              0u) ==
              AGXW_RESOURCES_OK,
          "interrupt descriptor adds");
    check(inventory.memory_count == NTASI_AGX_RESOURCE_COUNT &&
              inventory.interrupt_count == 1u &&
              inventory.first_interrupt_ordinal == 19u,
          "inventory records exact memory and interrupt counts");
    check(agxw_resource_inventory_finalize(&inventory, NULL, 0) == AGXW_RESOURCES_OK,
          "valid translated inventory satisfies T6020 contract");
    check(!inventory.unified_display_present,
          "legacy GPU-only inventory remains explicitly headless");

    agxw_resource_inventory_init(&inventory);
    add_inventory_ranges(&inventory, ranges);
    add_unified_display_ranges(&inventory);
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_INTERRUPT, 15u, 0u, 0u,
              0u) ==
              AGXW_RESOURCES_OK,
          "unified GPU interrupt adds");
    check(agxw_resource_inventory_finalize(&inventory, NULL, 0) == AGXW_RESOURCES_OK,
          "exact GPU plus DCP plus framebuffer inventory accepted");
    check(inventory.unified_display_present &&
              inventory.display.boot_framebuffer_present &&
              inventory.display.memory[ASI_DISP_DCP_RESOURCE_REG3].start ==
                  ASI_DISP_DCP_REG3_BASE,
          "unified display inventory normalized by hardware role");

    agxw_resource_inventory_init(&inventory);
    add_inventory_ranges(&inventory, ranges);
    add_unified_display_ranges(&inventory);
    add_backing_pool_range(
        &inventory, AGXW_RESOURCE_MEMORY_CACHEABLE_FLAG);
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_INTERRUPT, 16u, 0u, 0u,
              0u) == AGXW_RESOURCES_OK,
          "interrupt follows all sixteen memory descriptors");
    check(agxw_resource_inventory_finalize(&inventory, NULL, 0) ==
              AGXW_RESOURCES_OK &&
              inventory.unified_display_present &&
              inventory.memory_count ==
                  AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX + 1u,
          "exact cacheable resource 15 completes the inventory");

    inventory.display_memory[0].start++;
    check(agxw_resource_inventory_finalize(&inventory, NULL, 0) ==
              AGXW_RESOURCES_ERR_CONTRACT,
          "one malformed unified display window rejects the adapter");

    agxw_resource_inventory_init(&inventory);
    add_inventory_ranges(&inventory, ranges);
    add_unified_display_ranges(&inventory);
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_MEMORY,
              AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX,
              UINT64_C(0x1039f794000), UINT64_C(0x40004000), 0u) ==
              AGXW_RESOURCES_ERR_CONTRACT,
          "non-cacheable resource 15 fails closed at collection");

    agxw_resource_inventory_init(&inventory);
    add_inventory_ranges(&inventory, ranges);
    check(agxw_resource_inventory_finalize(&inventory, NULL, 0) ==
              AGXW_RESOURCES_ERR_COUNT,
          "missing interrupt fails closed");
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_INTERRUPT, 8u, 0u, 0u,
              0u) ==
              AGXW_RESOURCES_OK &&
              agxw_resource_inventory_add(
                  &inventory, AGXW_RESOURCE_DESCRIPTOR_INTERRUPT, 9u, 0u,
                  0u, 0u) == AGXW_RESOURCES_OK &&
              agxw_resource_inventory_finalize(&inventory, NULL, 0) ==
                  AGXW_RESOURCES_ERR_COUNT,
          "multiple interrupts fail closed");

    agxw_resource_inventory_init(&inventory);
    add_inventory_ranges(&inventory, ranges);
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_MEMORY, 8u,
              UINT64_C(0x200000000), UINT64_C(0x4000), 0u) ==
              AGXW_RESOURCES_OK,
          "extra memory descriptor is counted");
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_INTERRUPT, 9u, 0u, 0u,
              0u) ==
              AGXW_RESOURCES_OK &&
              agxw_resource_inventory_finalize(&inventory, NULL, 0) ==
                  AGXW_RESOURCES_ERR_COUNT,
          "ninth memory descriptor fails closed");

    agxw_resource_inventory_init(&inventory);
    ranges[NTASI_AGX_RESOURCE_ASC].start++;
    add_inventory_ranges(&inventory, ranges);
    check(agxw_resource_inventory_add(
              &inventory, AGXW_RESOURCE_DESCRIPTOR_INTERRUPT, 8u, 0u, 0u,
              0u) ==
              AGXW_RESOURCES_OK &&
              agxw_resource_inventory_finalize(&inventory, NULL, 0) ==
                  AGXW_RESOURCES_ERR_CONTRACT,
          "wrong fixed ASC range fails the hardware contract");
    check(agxw_resource_inventory_add(
              NULL, AGXW_RESOURCE_DESCRIPTOR_MEMORY, 0u, 0u, 0u, 0u) ==
              AGXW_RESOURCES_ERR_ARGUMENT,
          "NULL inventory rejected");
    check(agxw_resource_inventory_add(
              &inventory, (enum agxw_resource_descriptor_kind)99, 0u, 0u,
              0u, 0u) == AGXW_RESOURCES_ERR_ARGUMENT,
          "unknown descriptor kind rejected");
}

struct observer {
    const struct ntasi_agx_resource_range *ranges;
    uint32_t calls;
    uint32_t mismatch_role;
    uint64_t mismatch_offset;
    uint32_t fail_role;
    uint64_t fail_offset;
};

static int observe(void *context, uint32_t role, uint64_t offset,
                   uint64_t *out_physical_address)
{
    struct observer *observer = (struct observer *)context;

    observer->calls++;
    if (observer->fail_role == role && observer->fail_offset == offset) {
        return -1;
    }
    *out_physical_address = observer->ranges[role].start + offset;
    if (observer->mismatch_role == role &&
        observer->mismatch_offset == offset) {
        *out_physical_address += UINT64_C(0x1000);
    }
    return 0;
}

static void init_observer(
    struct observer *observer,
    const struct ntasi_agx_resource_range *ranges)
{
    memset(observer, 0, sizeof(*observer));
    observer->ranges = ranges;
    observer->mismatch_role = UINT32_MAX;
    observer->fail_role = UINT32_MAX;
}

static void test_provenance(void)
{
    struct ntasi_agx_resource_range ranges[NTASI_AGX_RESOURCE_COUNT];
    struct agxw_provenance_failure failure;
    struct observer observer;

    make_valid_ranges(ranges);
    init_observer(&observer, ranges);
    check(agxw_resource_validate_provenance(
              ranges, NTASI_AGX_RESOURCE_COUNT, UINT64_C(0x1000), observe,
              &observer, &failure) == AGXW_RESOURCES_OK,
          "every mapped OS page has exact physical provenance");
    check(observer.calls == 4268u,
          "provenance walks every 4 KiB page of all eight ranges");

    init_observer(&observer, ranges);
    observer.mismatch_role = NTASI_AGX_RESOURCE_PAGETABLES;
    observer.mismatch_offset = UINT64_C(0x7000);
    check(agxw_resource_validate_provenance(
              ranges, NTASI_AGX_RESOURCE_COUNT, UINT64_C(0x1000), observe,
              &observer, &failure) == AGXW_RESOURCES_ERR_PROVENANCE,
          "one aliased page rejects the complete mapping");
    check(failure.role == NTASI_AGX_RESOURCE_PAGETABLES &&
              failure.offset == UINT64_C(0x7000) &&
              failure.expected_physical ==
                  ranges[NTASI_AGX_RESOURCE_PAGETABLES].start + 0x7000u &&
              failure.observed_physical ==
                  failure.expected_physical + 0x1000u,
          "provenance failure identifies exact role, offset and addresses");

    init_observer(&observer, ranges);
    observer.fail_role = NTASI_AGX_RESOURCE_HANDOFF;
    observer.fail_offset = 0u;
    check(agxw_resource_validate_provenance(
              ranges, NTASI_AGX_RESOURCE_COUNT, UINT64_C(0x1000), observe,
              &observer, &failure) == AGXW_RESOURCES_ERR_OBSERVE,
          "unobservable mapping fails closed");
    check(failure.role == NTASI_AGX_RESOURCE_HANDOFF && failure.offset == 0u,
          "observer failure records exact page");

    check(agxw_resource_validate_provenance(
              ranges, NTASI_AGX_RESOURCE_COUNT, 0u, observe, &observer,
              &failure) == AGXW_RESOURCES_ERR_ARGUMENT,
          "zero OS page size rejected");
    check(agxw_resource_validate_provenance(
              ranges, NTASI_AGX_RESOURCE_COUNT, UINT64_C(0x1800), observe,
              &observer, &failure) == AGXW_RESOURCES_ERR_ARGUMENT,
          "non-power-of-two OS page size rejected");
    check(agxw_resource_validate_provenance(
              ranges, NTASI_AGX_RESOURCE_COUNT - 1u, UINT64_C(0x1000),
              observe, &observer, &failure) == AGXW_RESOURCES_ERR_ARGUMENT,
          "incomplete range inventory rejected");
}

int main(void)
{
    test_inventory();
    test_provenance();
    printf("agxw-resources: OK (%d checks)\n", g_checks);
    return 0;
}
