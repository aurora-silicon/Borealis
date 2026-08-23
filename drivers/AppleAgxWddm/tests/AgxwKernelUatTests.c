/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_kernel_uat.h"

#define TEST_DVA_BASE UINT64_C(0xffffffae00000000)
#define TEST_DVA_LIMIT UINT64_C(0xffffffae10000000)
#define TEST_PAGE_COUNT 70u
#define TEST_ENTRIES (NTASI_AGX_UAT_PAGE_SIZE / sizeof(uint64_t))

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-kernel-uat: FAIL: %s\n", what);
        exit(1);
    }
}

struct fake_page {
    uint64_t entries[TEST_ENTRIES];
    uint64_t physical;
    uint8_t in_use;
};

struct fake {
    struct fake_page pages[TEST_PAGE_COUNT];
    uint32_t allocate_count;
    uint32_t free_count;
    uint32_t read_count;
    uint32_t write_count;
    uint32_t sync_count;
    uint32_t resolve_count;
    uint32_t fail_write_number;
    uint8_t fail_write_once;
};

static struct fake g_fake;

static struct fake_page *page_from_cookie(
    struct fake *fake, const struct agxw_kernel_uat_page *page)
{
    uint64_t index;

    if (page == NULL || page->cpu_cookie == 0u) {
        return NULL;
    }
    index = page->cpu_cookie - 1u;
    if (index >= TEST_PAGE_COUNT || fake->pages[index].in_use == 0u ||
        fake->pages[index].physical != page->physical_address) {
        return NULL;
    }
    return &fake->pages[index];
}

static int32_t allocate_page(void *context, uint32_t level,
                             struct agxw_kernel_uat_page *out_page)
{
    struct fake *fake = (struct fake *)context;
    uint32_t index;

    if (out_page == NULL || level < 2u || level > 3u) {
        return -100;
    }
    for (index = 2u; index < TEST_PAGE_COUNT; index++) {
        if (fake->pages[index].in_use == 0u) {
            memset(&fake->pages[index], 0, sizeof(fake->pages[index]));
            fake->pages[index].in_use = 1;
            fake->pages[index].physical =
                UINT64_C(0x100000) +
                (uint64_t)index * NTASI_AGX_UAT_PAGE_SIZE;
            out_page->physical_address = fake->pages[index].physical;
            out_page->cpu_cookie = (uint64_t)index + 1u;
            out_page->platform_cookie = level;
            fake->allocate_count++;
            return 0;
        }
    }
    return -101;
}

static void free_page(void *context,
                      const struct agxw_kernel_uat_page *page)
{
    struct fake *fake = (struct fake *)context;
    struct fake_page *backing = page_from_cookie(fake, page);

    check(backing != NULL, "free owns a live platform page");
    memset(backing, 0, sizeof(*backing));
    fake->free_count++;
}

static int32_t read64(void *context,
                      const struct agxw_kernel_uat_page *page,
                      uint32_t offset, uint64_t *out_value)
{
    struct fake *fake = (struct fake *)context;
    struct fake_page *backing = page_from_cookie(fake, page);

    if (backing == NULL || out_value == NULL || (offset & 7u) != 0u ||
        offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t)) {
        return -102;
    }
    *out_value = backing->entries[offset / sizeof(uint64_t)];
    fake->read_count++;
    return 0;
}

static int32_t write64(void *context,
                       const struct agxw_kernel_uat_page *page,
                       uint32_t offset, uint64_t value)
{
    struct fake *fake = (struct fake *)context;
    struct fake_page *backing = page_from_cookie(fake, page);

    if (backing == NULL || (offset & 7u) != 0u ||
        offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t)) {
        return -103;
    }
    fake->write_count++;
    if (fake->fail_write_number != 0u &&
        fake->write_count >= fake->fail_write_number) {
        if (fake->fail_write_once != 0u) {
            fake->fail_write_number = 0;
        }
        return -104;
    }
    backing->entries[offset / sizeof(uint64_t)] = value;
    return 0;
}

static void sync_tlbi(void *context)
{
    struct fake *fake = (struct fake *)context;
    fake->sync_count++;
}

static int32_t resolve_page(void *context, uint64_t physical_address,
                            struct agxw_kernel_uat_page *out_page)
{
    struct fake *fake = (struct fake *)context;
    uint32_t index;

    if (out_page == NULL) {
        return -105;
    }
    fake->resolve_count++;
    for (index = 0; index < TEST_PAGE_COUNT; index++) {
        if (fake->pages[index].in_use != 0u &&
            fake->pages[index].physical == physical_address) {
            out_page->physical_address = physical_address;
            out_page->cpu_cookie = (uint64_t)index + 1u;
            out_page->platform_cookie = 0u;
            return 0;
        }
    }
    return -106;
}

static const struct ntasi_agx_uat_prot g_fw_shared_rw = {
    .os = 1,
    .ap = 1,
    .uxn = 1,
    .pxn = 0,
    .attridx = 2,
    .sh = 0,
    .ng = 0,
};

static void initialize(struct agxw_kernel_uat_mapper *mapper,
                       struct agxw_kernel_uat_ops *ops,
                       struct agxw_kernel_uat_page roots[2])
{
    uint32_t index;

    memset(&g_fake, 0, sizeof(g_fake));
    memset(ops, 0, sizeof(*ops));
    for (index = 0; index < 2u; index++) {
        g_fake.pages[index].physical =
            UINT64_C(0x100000) +
            (uint64_t)index * NTASI_AGX_UAT_PAGE_SIZE;
        g_fake.pages[index].in_use = 1;
        roots[index].physical_address = g_fake.pages[index].physical;
        roots[index].cpu_cookie = (uint64_t)index + 1u;
        roots[index].platform_cookie = 0;
    }
    ops->context = &g_fake;
    ops->allocate_page = allocate_page;
    ops->free_page = free_page;
    ops->read64 = read64;
    ops->write64 = write64;
    ops->sync_tlbi = sync_tlbi;
    agxw_kernel_uat_init(mapper, ops);
}

static int fake_translate(struct agxw_kernel_uat_mapper *mapper,
                          uint64_t virtual_address, uint64_t *physical,
                          uint64_t *leaf)
{
    uint64_t table_physical;
    uint16_t asid;
    unsigned select = ntasi_agx_uat_ttbr_sel(
        &ntasi_agx_uat_params_g13g14, virtual_address);
    unsigned level;

    if (select > 1u || ntasi_agx_uat_ttbr_decode(
            mapper->ttbr[select], &table_physical, &asid) !=
            NTASI_AGX_UAT_OK || asid != 0u) {
        return -1;
    }
    for (level = 1u; level <= 3u; level++) {
        struct agxw_kernel_uat_table *table = NULL;
        uint32_t table_index;
        uint64_t value;
        unsigned entry = ntasi_agx_uat_index(
            &ntasi_agx_uat_params_g13g14, virtual_address, level);

        for (table_index = 0; table_index < AGXW_KERNEL_UAT_MAX_TABLES;
             table_index++) {
            if (mapper->tables[table_index].in_use != 0u &&
                mapper->tables[table_index].page.physical_address ==
                    table_physical) {
                table = &mapper->tables[table_index];
                break;
            }
        }
        if (table == NULL || read64(&g_fake, &table->page,
                                    (uint32_t)(entry * sizeof(uint64_t)),
                                    &value) != 0 ||
            (value & NTASI_AGX_UAT_PTE_VALID) == 0u) {
            return -1;
        }
        if (level == 3u) {
            if (!ntasi_agx_uat_pte_valid_page(value)) {
                return -1;
            }
            *physical = (value & NTASI_AGX_UAT_OFFSET_MASK) |
                        (virtual_address &
                         (NTASI_AGX_UAT_PAGE_SIZE - 1u));
            *leaf = value;
            return 0;
        }
        table_physical = value & NTASI_AGX_UAT_OFFSET_MASK;
    }
    return -1;
}

static void install_borrowed_path(
    struct agxw_kernel_uat_page roots[2], uint64_t virtual_address)
{
    unsigned select = ntasi_agx_uat_ttbr_sel(
        &ntasi_agx_uat_params_g13g14, virtual_address);
    unsigned l1 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, virtual_address, 1u);
    unsigned l2 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, virtual_address, 2u);
    uint64_t descriptor;

    check(select <= 1u, "borrowed path selects one root");
    g_fake.pages[2].in_use = 1u;
    g_fake.pages[2].physical = UINT64_C(0x108000);
    g_fake.pages[3].in_use = 1u;
    g_fake.pages[3].physical = UINT64_C(0x10c000);
    descriptor = NTASI_AGX_UAT_PTE_TYPE | NTASI_AGX_UAT_PTE_VALID;
    g_fake.pages[roots[select].cpu_cookie - 1u].entries[l1] =
        g_fake.pages[2].physical | descriptor;
    g_fake.pages[2].entries[l2] =
        g_fake.pages[3].physical | descriptor;
}

static void install_borrowed_l2(
    struct agxw_kernel_uat_page roots[2], uint64_t virtual_address)
{
    unsigned select = ntasi_agx_uat_ttbr_sel(
        &ntasi_agx_uat_params_g13g14, virtual_address);
    unsigned l1 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, virtual_address, 1u);
    uint64_t descriptor =
        NTASI_AGX_UAT_PTE_TYPE | NTASI_AGX_UAT_PTE_VALID;

    check(select <= 1u, "hybrid path selects one root");
    g_fake.pages[2].in_use = 1u;
    g_fake.pages[2].physical = UINT64_C(0x108000);
    g_fake.pages[roots[select].cpu_cookie - 1u].entries[l1] =
        g_fake.pages[2].physical | descriptor;
}

static void test_borrowed_vidmm_tables(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0xc00000);
    uint64_t translated;
    uint64_t leaf;
    uint64_t cpu_cookie;

    initialize(&mapper, &ops, roots);
    install_borrowed_path(roots, TEST_DVA_BASE);
    ops.resolve_page = resolve_page;
    agxw_kernel_uat_init(&mapper, &ops);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "borrowed VidMm setup configures");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, &physical, 1u,
              &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK,
          "leaf maps through borrowed VidMm L2/L3 tables");
    check(mapper.table_count == 4u && mapper.mapping_count == 1u &&
              g_fake.resolve_count == 2u &&
              g_fake.allocate_count == 0u && g_fake.free_count == 0u &&
              g_fake.sync_count == 1u,
          "borrowed tables resolve once and are never allocated or freed");
    check(agxw_kernel_uat_resolve_cpu_span(
              &mapper, roots[0].physical_address + 8u, sizeof(uint64_t),
              &cpu_cookie) == AGXW_KERNEL_UAT_OK &&
              cpu_cookie == roots[0].cpu_cookie + 8u,
          "tracked borrowed root exposes its bounded CPU span");
    check(agxw_kernel_uat_resolve_cpu_span(
              &mapper,
              roots[0].physical_address + NTASI_AGX_UAT_PAGE_SIZE - 4u,
              sizeof(uint64_t), &cpu_cookie) ==
              AGXW_KERNEL_UAT_ERR_NOT_FOUND &&
              cpu_cookie == 0u,
          "tracked-table CPU span rejects a cross-page read");
    check(agxw_kernel_uat_resolve_cpu_span(
              &mapper, UINT64_C(0xdead0000), sizeof(uint64_t),
              &cpu_cookie) == AGXW_KERNEL_UAT_ERR_NOT_FOUND &&
              cpu_cookie == 0u,
          "untracked physical memory has no table CPU cookie");
    check(fake_translate(&mapper, TEST_DVA_BASE, &translated, &leaf) == 0 &&
              translated == physical,
          "borrowed VidMm path walks to the new leaf");
    check(agxw_kernel_uat_unmap_pages(
              &mapper, TEST_DVA_BASE, 1u, journal, 1u) ==
              AGXW_KERNEL_UAT_OK,
          "leaf unmaps through borrowed VidMm tables");
    check(mapper.table_count == 4u && mapper.mapping_count == 0u &&
              g_fake.allocate_count == 0u && g_fake.free_count == 0u &&
              g_fake.sync_count == 2u &&
              g_fake.pages[roots[ntasi_agx_uat_ttbr_sel(
                  &ntasi_agx_uat_params_g13g14,
                  TEST_DVA_BASE)].cpu_cookie - 1u].entries[
                      ntasi_agx_uat_index(
                          &ntasi_agx_uat_params_g13g14,
                          TEST_DVA_BASE, 1u)] != 0u &&
              g_fake.pages[2].entries[ntasi_agx_uat_index(
                  &ntasi_agx_uat_params_g13g14,
                  TEST_DVA_BASE, 2u)] != 0u,
          "unmap preserves VidMm-owned table topology");
    check(agxw_kernel_uat_unconfigure(&mapper) == AGXW_KERNEL_UAT_OK &&
              mapper.table_count == 0u,
          "idle imported tables are forgotten without being freed");
}

static void test_table_lookup_hint_is_validated(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_table_lookup lookup = {{0}};
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    uint64_t cpu_cookie = 0u;
    uint32_t root_index = AGXW_KERNEL_UAT_MAX_TABLES;
    uint32_t other_index = AGXW_KERNEL_UAT_MAX_TABLES;
    uint32_t slot = AGXW_KERNEL_UAT_TABLE_LOOKUP_SLOTS;
    uint32_t saved_count;
    uint32_t index;

    initialize(&mapper, &ops, roots);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "table-hint setup configures");
    for (index = 0u; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        if (mapper.tables[index].in_use == 0u)
            continue;
        if (mapper.tables[index].page.physical_address ==
            roots[0].physical_address)
            root_index = index;
        else if (mapper.tables[index].page.physical_address ==
                 roots[1].physical_address)
            other_index = index;
    }
    check(root_index < AGXW_KERNEL_UAT_MAX_TABLES &&
              other_index < AGXW_KERNEL_UAT_MAX_TABLES,
          "table-hint setup finds both tracked roots");
    check(agxw_kernel_uat_resolve_cpu_span_cached(
              &mapper, &lookup, roots[0].physical_address + 8u,
              sizeof(uint64_t), &cpu_cookie) == AGXW_KERNEL_UAT_OK &&
              cpu_cookie == roots[0].cpu_cookie + 8u,
          "table-hint lookup resolves exact tracked span");
    for (index = 0u; index < AGXW_KERNEL_UAT_TABLE_LOOKUP_SLOTS; index++) {
        if (lookup.entries[index] == (uint16_t)(root_index + 1u)) {
            slot = index;
            break;
        }
    }
    check(slot < AGXW_KERNEL_UAT_TABLE_LOOKUP_SLOTS,
          "successful lookup leaves an encoded table hint");

    /* A populated hint is sufficient for the common lookup. Temporarily hide
     * the fallback's population count to prove the second lookup consumes the
     * validated hint rather than another ledger scan. */
    saved_count = mapper.table_count;
    mapper.table_count = 0u;
    cpu_cookie = 0u;
    check(agxw_kernel_uat_resolve_cpu_span_cached(
              &mapper, &lookup, roots[0].physical_address + 16u,
              sizeof(uint64_t), &cpu_cookie) == AGXW_KERNEL_UAT_OK &&
              cpu_cookie == roots[0].cpu_cookie + 16u,
          "validated hint resolves without the linear fallback");
    mapper.table_count = saved_count;

    /* A collision can only lose the optimization. Point the same slot at a
     * different live table: exact physical validation rejects it, the ledger
     * returns the right root, and the hint is repaired. */
    lookup.entries[slot] = (uint16_t)(other_index + 1u);
    cpu_cookie = 0u;
    check(agxw_kernel_uat_resolve_cpu_span_cached(
              &mapper, &lookup, roots[0].physical_address + 24u,
              sizeof(uint64_t), &cpu_cookie) == AGXW_KERNEL_UAT_OK &&
              cpu_cookie == roots[0].cpu_cookie + 24u &&
              lookup.entries[slot] ==
                  (uint16_t)(root_index + 1u),
          "colliding hint falls back exactly and repairs itself");
    check(agxw_kernel_uat_unconfigure(&mapper) == AGXW_KERNEL_UAT_OK,
          "table-hint mapper unconfigures");
    cpu_cookie = UINT64_MAX;
    check(agxw_kernel_uat_resolve_cpu_span_cached(
              &mapper, &lookup, roots[0].physical_address + 24u,
              sizeof(uint64_t), &cpu_cookie) ==
              AGXW_KERNEL_UAT_ERR_NOT_FOUND &&
              cpu_cookie == 0u && lookup.entries[slot] == 0u,
          "stale external hint fails closed after mapper teardown");
}

static void test_borrowed_l2_owned_l3_absent_leaf_cleanup(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0xc08000);
    uint64_t root_descriptor;
    unsigned select;
    unsigned l1;
    unsigned l2;
    unsigned l3;
    uint32_t index;

    initialize(&mapper, &ops, roots);
    install_borrowed_l2(roots, TEST_DVA_BASE);
    ops.resolve_page = resolve_page;
    agxw_kernel_uat_init(&mapper, &ops);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "hybrid borrowed setup configures");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, &physical, 1u,
              &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK &&
              mapper.table_count == 4u &&
              g_fake.resolve_count == 1u &&
              g_fake.allocate_count == 1u,
          "hybrid path imports L2 and owns only L3");

    select = ntasi_agx_uat_ttbr_sel(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE);
    l1 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE, 1u);
    l2 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE, 2u);
    l3 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE, 3u);
    root_descriptor = g_fake.pages[roots[select].cpu_cookie - 1u].entries[l1];
    for (index = 0u; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        if (mapper.tables[index].in_use != 0u &&
            mapper.tables[index].owned != 0u &&
            mapper.tables[index].level == 3u) {
            g_fake.pages[mapper.tables[index].page.cpu_cookie - 1u].entries[l3] = 0u;
            break;
        }
    }
    check(index != AGXW_KERNEL_UAT_MAX_TABLES,
          "hybrid test finds owned L3 leaf");
    check(agxw_kernel_uat_unmap_pages(
              &mapper, TEST_DVA_BASE, 1u, journal, 1u) ==
              AGXW_KERNEL_UAT_OK,
          "absent leaf still prunes its empty owned L3");
    check(mapper.mapping_count == 0u && mapper.table_count == 3u &&
              g_fake.free_count == 1u &&
              g_fake.pages[2].entries[l2] == 0u &&
              g_fake.pages[roots[select].cpu_cookie - 1u].entries[l1] ==
                  root_descriptor,
          "owned L3 is reclaimed without detaching borrowed L2");
    check(agxw_kernel_uat_unconfigure(&mapper) == AGXW_KERNEL_UAT_OK &&
              mapper.table_count == 0u,
          "hybrid mapper forgets borrowed L2 after owned cleanup");
}

static void test_unconfigure_reclaims_root_orphans(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0xc0c000);
    unsigned select;
    unsigned l1;

    initialize(&mapper, &ops, roots);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "orphan cleanup setup configures");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, &physical, 1u,
              &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK &&
              mapper.table_count == 4u,
          "orphan cleanup setup owns L2 and L3");

    select = ntasi_agx_uat_ttbr_sel(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE);
    l1 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE, 1u);
    g_fake.pages[roots[select].cpu_cookie - 1u].entries[l1] = 0u;
    check(agxw_kernel_uat_unmap_pages(
              &mapper, TEST_DVA_BASE, 1u, journal, 1u) ==
              AGXW_KERNEL_UAT_OK &&
              mapper.mapping_count == 0u && mapper.table_count == 4u,
          "external root replacement leaves tracked lower tables orphaned");
    check(agxw_kernel_uat_unconfigure(&mapper) == AGXW_KERNEL_UAT_OK &&
              mapper.table_count == 0u && g_fake.free_count == 2u &&
              g_fake.sync_count == 3u,
          "unconfigure invalidates and reclaims unreachable owned subtree");
}

static void test_reconcile_repairs_external_parent_replacement(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical_pages[2] = {
        UINT64_C(0xc20000), UINT64_C(0xc24000),
    };
    uint64_t second_dva = TEST_DVA_BASE + UINT64_C(0x8000);
    uint64_t translated = 0u;
    uint64_t leaf = 0u;
    uint64_t l2_physical;
    uint64_t l3_physical;
    uint64_t conflicting_leaf;
    unsigned select;
    unsigned l1;
    unsigned l2;
    unsigned l3;
    uint32_t page_index;
    int reconcile_first;
    int reconcile_second;

    initialize(&mapper, &ops, roots);
    ops.resolve_page = resolve_page;
    agxw_kernel_uat_init(&mapper, &ops);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK &&
              agxw_kernel_uat_map_pages(
                  &mapper, TEST_DVA_BASE, &physical_pages[0], 1u,
                  &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK &&
              agxw_kernel_uat_map_pages(
                  &mapper, second_dva, &physical_pages[1], 1u,
                  &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK,
          "reconcile setup owns two mappings under one parent subtree");
    select = ntasi_agx_uat_ttbr_sel(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE);
    l1 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, TEST_DVA_BASE, 1u);
    /* VidMm replaces the parent with a different live table, not merely zero.
     * The new table is externally owned and intentionally unknown to mapper. */
    memset(&g_fake.pages[4], 0, sizeof(g_fake.pages[4]));
    g_fake.pages[4].in_use = 1u;
    g_fake.pages[4].physical =
        UINT64_C(0x100000) + 4u * NTASI_AGX_UAT_PAGE_SIZE;
    g_fake.pages[roots[select].cpu_cookie - 1u].entries[l1] =
        g_fake.pages[4].physical |
        NTASI_AGX_UAT_PTE_TYPE | NTASI_AGX_UAT_PTE_VALID;
    check(fake_translate(
              &mapper, TEST_DVA_BASE, &translated, &leaf) != 0 &&
              mapper.mapping_count == 2u,
          "external parent replacement orphans leaves but not ownership");
    reconcile_first = agxw_kernel_uat_reconcile_pages(
        &mapper, TEST_DVA_BASE, &physical_pages[0], 1u,
        &g_fw_shared_rw, journal, 1u);
    reconcile_second = agxw_kernel_uat_reconcile_pages(
        &mapper, second_dva, &physical_pages[1], 1u,
        &g_fw_shared_rw, journal, 1u);
    if (reconcile_first != AGXW_KERNEL_UAT_OK ||
        reconcile_second != AGXW_KERNEL_UAT_OK) {
        printf("reconcile results: first=%d second=%d tables=%u maps=%u\n",
               reconcile_first, reconcile_second,
               mapper.table_count, mapper.mapping_count);
    }
    check(reconcile_first == AGXW_KERNEL_UAT_OK &&
              reconcile_second == AGXW_KERNEL_UAT_OK,
          "reconcile rebuilds every exact declared mapping");
    check(fake_translate(
              &mapper, TEST_DVA_BASE, &translated, &leaf) == 0 &&
              translated == physical_pages[0] &&
              fake_translate(
                  &mapper, second_dva,
                  &translated, &leaf) == 0 &&
              translated == physical_pages[1] &&
              mapper.mapping_count == 2u &&
              g_fake.allocate_count == 3u && g_fake.free_count == 2u,
          "reconcile frees unreachable tables and preserves ownership count");

    l2 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, second_dva, 2u);
    l3 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, second_dva, 3u);
    l2_physical = g_fake.pages[4].entries[l2] & NTASI_AGX_UAT_OFFSET_MASK;
    for (page_index = 0u; page_index < TEST_PAGE_COUNT; page_index++) {
        if (g_fake.pages[page_index].in_use != 0u &&
            g_fake.pages[page_index].physical == l2_physical)
            break;
    }
    check(page_index < TEST_PAGE_COUNT,
          "reconcile conflict test resolves the live L3 table");
    l3_physical = g_fake.pages[page_index].physical;
    check(ntasi_agx_uat_pte_encode(
              &ntasi_agx_uat_params_g13g14, UINT64_C(0xd00000),
              &g_fw_shared_rw, &conflicting_leaf) == NTASI_AGX_UAT_OK,
          "reconcile conflict test encodes a valid foreign leaf");
    g_fake.pages[page_index].entries[l3] = conflicting_leaf;
    check(agxw_kernel_uat_reconcile_pages(
              &mapper, second_dva, &physical_pages[1], 1u,
              &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_CONFLICT &&
              fake_translate(
                  &mapper, second_dva, &translated, &leaf) == 0 &&
              translated == UINT64_C(0xd00000) &&
              g_fake.pages[page_index].physical == l3_physical,
          "reconcile refuses and preserves a conflicting live leaf");
    g_fake.pages[page_index].entries[l3] = 0u;
    check(agxw_kernel_uat_reconcile_pages(
              &mapper, second_dva, &physical_pages[1], 1u,
              &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK,
          "reconcile can retry after a non-destructive conflict");

    memset(&g_fake.pages[5], 0, sizeof(g_fake.pages[5]));
    g_fake.pages[5].in_use = 1u;
    g_fake.pages[5].physical =
        UINT64_C(0x100000) + 5u * NTASI_AGX_UAT_PAGE_SIZE;
    g_fake.pages[roots[select].cpu_cookie - 1u].entries[l1] =
        g_fake.pages[5].physical |
        NTASI_AGX_UAT_PTE_TYPE | NTASI_AGX_UAT_PTE_VALID;
    g_fake.fail_write_number = g_fake.write_count + 1u;
    g_fake.fail_write_once = 1u;
    check(agxw_kernel_uat_reconcile_pages(
              &mapper, TEST_DVA_BASE, &physical_pages[0], 1u,
              &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_PLATFORM &&
              mapper.recovery_required == 0u &&
              agxw_kernel_uat_reconcile_pages(
                  &mapper, TEST_DVA_BASE, &physical_pages[0], 1u,
                  &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK,
          "reconcile rolls back an injected write failure and retries");
    check(agxw_kernel_uat_reconcile_pages(
              &mapper, TEST_DVA_BASE + NTASI_AGX_UAT_PAGE_SIZE,
              physical_pages, 1u, &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_NOT_FOUND,
          "reconcile cannot invent a different ownership range");
}

static void test_unconfigure_preserves_reachable_owned_table(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0xc10000);

    initialize(&mapper, &ops, roots);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK &&
              agxw_kernel_uat_map_pages(
                  &mapper, TEST_DVA_BASE, &physical, 1u,
                  &g_fw_shared_rw, journal, 1u) == AGXW_KERNEL_UAT_OK,
          "reachable-owned refusal setup maps");
    memset(mapper.mappings, 0, sizeof(mapper.mappings));
    mapper.mapping_count = 0u;
    check(agxw_kernel_uat_unconfigure(&mapper) ==
              AGXW_KERNEL_UAT_ERR_STATE &&
              mapper.configured != 0u && mapper.table_count == 4u &&
              g_fake.free_count == 0u,
          "unconfigure never reclaims a root-reachable owned table");
}

static void test_borrowed_import_rollback(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0xc04000);

    initialize(&mapper, &ops, roots);
    install_borrowed_path(roots, TEST_DVA_BASE);
    ops.resolve_page = resolve_page;
    agxw_kernel_uat_init(&mapper, &ops);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "borrowed rollback setup configures");
    g_fake.fail_write_number = 1u;
    g_fake.fail_write_once = 1u;
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, &physical, 1u,
              &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_PLATFORM,
          "borrowed leaf write failure is reported");
    check(mapper.recovery_required == 0u &&
              mapper.mapping_count == 0u && mapper.table_count == 2u &&
              g_fake.resolve_count == 2u &&
              g_fake.allocate_count == 0u && g_fake.free_count == 0u &&
              g_fake.sync_count == 1u,
          "rollback restores borrowed path and releases only mapper records");
    check(agxw_kernel_uat_unconfigure(&mapper) == AGXW_KERNEL_UAT_OK,
          "borrowed rollback leaves roots safe to unconfigure");
}

static void test_configure_map_walk_unmap(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[2];
    uint64_t physical_pages[2] = {
        UINT64_C(0x800000), UINT64_C(0x804000),
    };
    uint64_t translated;
    uint64_t leaf;
    struct ntasi_agx_uat_prot decoded;

    initialize(&mapper, &ops, roots);
    ops.write64 = NULL;
    agxw_kernel_uat_init(&mapper, &ops);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_ERR_PLATFORM_UNAVAILABLE,
          "incomplete backend is rejected before ownership");

    initialize(&mapper, &ops, roots);
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, physical_pages, 2u,
              &g_fw_shared_rw, journal, 2u) ==
              AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED,
          "mapping requires configured roots");
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "two external roots configure");
    check(mapper.table_count == 2u && mapper.mapping_count == 0u,
          "configuration owns only external roots");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, physical_pages, 2u,
              &g_fw_shared_rw, journal, 2u) == AGXW_KERNEL_UAT_OK,
          "two RTKit pages map transactionally");
    check(mapper.mapping_count == 1u && mapper.table_count == 4u &&
              g_fake.allocate_count == 2u && g_fake.sync_count == 1u,
          "mapping owns one L2, one L3 and one TLBI");
    check(fake_translate(&mapper, TEST_DVA_BASE, &translated, &leaf) == 0 &&
              translated == physical_pages[0],
          "first page walks to exact physical address");
    check(ntasi_agx_uat_pte_decode(
              &ntasi_agx_uat_params_g13g14, leaf, &translated,
              &decoded) == NTASI_AGX_UAT_OK &&
              decoded.os == g_fw_shared_rw.os &&
              decoded.ap == g_fw_shared_rw.ap &&
              decoded.uxn == g_fw_shared_rw.uxn &&
              decoded.attridx == g_fw_shared_rw.attridx && decoded.ng == 0u,
          "RTKit mapping carries firmware-shared uncached protection");
    check(fake_translate(&mapper,
                         TEST_DVA_BASE + NTASI_AGX_UAT_PAGE_SIZE,
                         &translated, &leaf) == 0 &&
              translated == physical_pages[1],
          "second page walks to exact physical address");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE + NTASI_AGX_UAT_PAGE_SIZE,
              physical_pages, 1u, &g_fw_shared_rw, journal, 2u) ==
              AGXW_KERNEL_UAT_ERR_CONFLICT,
          "overlapping ownership record is rejected");
    check(agxw_kernel_uat_unconfigure(&mapper) ==
              AGXW_KERNEL_UAT_ERR_STATE,
          "live mapping prevents root teardown");
    check(agxw_kernel_uat_unmap_pages(
              &mapper, TEST_DVA_BASE, 2u, journal, 2u) ==
              AGXW_KERNEL_UAT_OK,
          "two RTKit pages unmap transactionally");
    check(mapper.mapping_count == 0u && mapper.table_count == 2u &&
              g_fake.free_count == 2u && g_fake.sync_count == 2u,
          "last unmap invalidates before reclaiming lower tables");
    check(fake_translate(&mapper, TEST_DVA_BASE, &translated, &leaf) != 0,
          "unmapped address no longer walks");
    check(agxw_kernel_uat_unconfigure(&mapper) == AGXW_KERNEL_UAT_OK &&
              mapper.configured == 0u && mapper.table_count == 0u,
          "idle roots unconfigure without freeing external pages");
}

static void test_transaction_rollback(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0x900000);

    initialize(&mapper, &ops, roots);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "rollback setup configures");
    g_fake.fail_write_number = 3u;
    g_fake.fail_write_once = 1u;
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, &physical, 1u,
              &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_PLATFORM,
          "one platform write failure is reported");
    check(mapper.recovery_required == 0u && mapper.mapping_count == 0u &&
              mapper.table_count == 2u &&
              g_fake.allocate_count == g_fake.free_count &&
              g_fake.sync_count == 1u,
          "successful rollback restores roots, invalidates, and frees new tables");
}

static void test_failed_rollback_retains_tables(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0xa00000);

    initialize(&mapper, &ops, roots);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "retained rollback setup configures");
    g_fake.fail_write_number = 2u;
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, &physical, 1u,
              &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_ROLLBACK,
          "restore write failure is distinct");
    check(mapper.recovery_required == 1u && mapper.table_count > 2u &&
              g_fake.allocate_count > g_fake.free_count &&
              g_fake.sync_count == 1u,
          "failed rollback retains every possibly referenced table");
    check(agxw_kernel_uat_unconfigure(&mapper) ==
              AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED,
          "recovery-required mapper refuses root teardown");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE + NTASI_AGX_UAT_PAGE_SIZE,
              &physical, 1u, &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED,
          "recovery-required mapper refuses further mutation");
}

static void test_firmware_graph_mapping_capacity(void)
{
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_page roots[2];
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t physical = UINT64_C(0xb00000);
    uint32_t index;

    initialize(&mapper, &ops, roots);
    check(agxw_kernel_uat_configure(
              &mapper, &roots[0], &roots[1], TEST_DVA_BASE,
              TEST_DVA_LIMIT) == AGXW_KERNEL_UAT_OK,
          "capacity setup configures");
    for (index = 0; index < AGXW_KERNEL_UAT_MAX_MAPPINGS; index++) {
        uint64_t address = TEST_DVA_BASE +
            (uint64_t)index * UINT64_C(0x8000);
        uint64_t page = physical +
            (uint64_t)index * NTASI_AGX_UAT_PAGE_SIZE;

        check(agxw_kernel_uat_map_pages(
                  &mapper, address, &page, 1u, &g_fw_shared_rw,
                  journal, 1u) == AGXW_KERNEL_UAT_OK,
              "each firmware mapping receives one ownership record");
    }
    check(mapper.mapping_count == AGXW_KERNEL_UAT_MAX_MAPPINGS,
          "the complete firmware mapping table can be live");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE, &physical, 1u,
              &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_CONFLICT,
          "overlap remains a conflict even when ownership table is full");
    check(agxw_kernel_uat_map_pages(
              &mapper, TEST_DVA_BASE +
                  (uint64_t)AGXW_KERNEL_UAT_MAX_MAPPINGS *
                      UINT64_C(0x8000),
              &physical,
              1u, &g_fw_shared_rw, journal, 1u) ==
              AGXW_KERNEL_UAT_ERR_NO_SPACE,
          "mapping beyond the bounded ownership table is rejected");
}

int main(void)
{
    test_configure_map_walk_unmap();
    test_borrowed_vidmm_tables();
    test_table_lookup_hint_is_validated();
    test_borrowed_l2_owned_l3_absent_leaf_cleanup();
    test_unconfigure_reclaims_root_orphans();
    test_reconcile_repairs_external_parent_replacement();
    test_unconfigure_preserves_reachable_owned_table();
    test_borrowed_import_rollback();
    test_transaction_rollback();
    test_failed_rollback_retains_tables();
    test_firmware_graph_mapping_capacity();
    printf("agxw-kernel-uat: OK (%d checks)\n", g_checks);
    return 0;
}
