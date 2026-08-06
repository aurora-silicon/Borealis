/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the DXGK_PTE -> AGX UAT page-table translation.
 *
 * These matter more than most: a wrong PTE maps the wrong physical page into a
 * GPU address space. That is not a rendering artefact, it is memory corruption
 * with a DMA engine behind it, and it is the single worst thing this driver can
 * get wrong. So every encoded PTE here is decoded again through the UAT core
 * and checked field by field, rather than compared against a magic constant
 * that could have been copied from the same mistaken assumption.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_paging.h"

static int g_checks;

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        printf("agxw-paging: FAIL: %s\n", what);
        exit(1);
    }
}

/* A 16 KiB-aligned physical address, expressed as DXGK_PTE stores it. */
#define PA_4K(bytes) ((uint64_t)(bytes) >> 12)

static struct agxw_dxgk_pte make_pte(uint64_t paddr_bytes)
{
    struct agxw_dxgk_pte p;
    memset(&p, 0, sizeof(p));
    p.valid = 1;
    p.page_address_4k = PA_4K(paddr_bytes);
    p.cache_coherent = 1;
    p.segment = AGXW_SEGMENT_APERTURE;
    return p;
}

static void fill_group(struct agxw_dxgk_pte *g, uint64_t base_bytes, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        g[i] = make_pte(base_bytes + (uint64_t)i * 4096u);
    }
}

/* ---------------------------------------------------------------------- */

static void test_entry_counts(void)
{
    /* Must match the DXGK_PAGE_TABLE_LEVEL_DESC reported in Caps.c, and the
     * level bit budget must reconstruct the 39-bit input address size. */
    check(agxw_page_table_entry_count(0) == 2048, "leaf level has 2048 entries");
    check(agxw_page_table_entry_count(1) == 2048, "mid level has 2048 entries");
    check(agxw_page_table_entry_count(2) == 8, "root level decodes 8 entries");
    check(agxw_page_table_entry_count(3) == 0, "level 3 does not exist");
    check(agxw_page_table_entry_count(0xFFFFFFFFu) == 0, "huge level rejected");
}

static void test_prot_mapping(void)
{
    struct agxw_dxgk_pte p = make_pte(0x100000);
    struct ntasi_agx_uat_prot prot;

    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "baseline prot derived");
    check(prot.os == 1, "host OS owns the page");
    check(prot.ng == 1, "mapping is non-global (per-ASID)");
    check(prot.ap == AGXW_UAT_AP_RW, "default is read-write");
    check(prot.attridx == AGXW_UAT_ATTR_NORMAL, "cache-coherent maps as Normal");
    /* Execute-never is the DEFAULT. Getting this backwards would make every
     * data page shader-executable. */
    check(prot.uxn == 1 && prot.pxn == 1, "data pages are execute-never");

    p.cache_coherent = 0;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "uncached prot derived");
    check(prot.attridx == AGXW_UAT_ATTR_DEVICE, "non-coherent maps as Device");

    p = make_pte(0x100000);
    p.read_only = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "read-only prot derived");
    check(prot.ap == AGXW_UAT_AP_RO, "ReadOnly maps to AP=RO");

    /* USC is the only executable case. */
    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_USC, &prot) == 0,
          "USC prot derived");
    check(prot.uxn == 0 && prot.pxn == 0, "USC ranges are executable");

    /* Contradiction: executable and NoExecute at once. */
    p.no_execute = 1;
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_USC, &prot) == -1,
          "USC + NoExecute is a contradiction and is refused");

    /* WRITE_ONLY cannot combine with ReadOnly. */
    p = make_pte(0x100000);
    p.read_only = 1;
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_WRITE_ONLY, &prot) == -1,
          "write-only + read-only is refused");

    /* Rejections. */
    p = make_pte(0x100000);
    p.valid = 0;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1, "invalid PTE refused");

    p = make_pte(0x100000);
    p.segment = AGXW_SEGMENT_APERTURE + 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "a PTE naming an unreported segment is refused");

    p = make_pte(0x100000);
    p.large_page = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "LargePage is refused -- we report LargePageSupported = 0");

    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, UINT64_C(1) << 40, &prot) == -1,
          "unknown DriverProtection bit refused");
    check(agxw_pte_prot_from_dxgk(NULL, 0, &prot) == -1, "NULL pte refused");
    check(agxw_pte_prot_from_dxgk(&p, 0, NULL) == -1, "NULL out refused");
}

static void test_native_16k_group(void)
{
    struct agxw_dxgk_pte g[1];
    uint64_t pte = 0;
    uint64_t paddr = 0;
    struct ntasi_agx_uat_prot prot;

    g[0] = make_pte(0x200000);
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_NATIVE_16K, 0, &pte) == 0,
          "a native 16 KiB group encodes");

    /* Decode through the core that owns the layout, rather than comparing to a
     * constant we might have derived from the same wrong assumption. */
    check(ntasi_agx_uat_pte_valid_page(pte), "encoded leaf PTE is a valid page");
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, pte, &paddr,
                                   &prot) == NTASI_AGX_UAT_OK,
          "encoded PTE decodes");
    check(paddr == 0x200000, "decoded physical address round-trips");
    check(prot.os == 1 && prot.ng == 1, "decoded ownership round-trips");
    check(prot.uxn == 1 && prot.pxn == 1, "decoded execute-never round-trips");
}

static void test_4k_coalescing(void)
{
    struct agxw_dxgk_pte g[AGXW_PTE_GROUP_COALESCE_4K];
    uint64_t pte = 0;
    uint64_t paddr = 0;
    struct ntasi_agx_uat_prot prot;

    /* Four physically contiguous 4 KiB pages -> one 16 KiB UAT PTE. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "four contiguous 4 KiB PTEs coalesce");
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, pte, &paddr,
                                   &prot) == NTASI_AGX_UAT_OK,
          "coalesced PTE decodes");
    check(paddr == 0x400000, "coalesced PTE points at the group's base page");

    /* THE safety check. A discontiguous group must never be coalesced: doing so
     * would map three physical pages the caller never asked for. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[2].page_address_4k += 1;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a physically discontiguous group is REFUSED, not silently coalesced");

    /* Differing attributes within a group cannot be represented by one PTE. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[1].read_only = 1;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a group with mixed protections is refused");

    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[3].cache_coherent = 0;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a group with mixed cacheability is refused");

    /* Mixed valid/invalid: VidMm mapping finer than the UAT can express. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[2].valid = 0;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a partially-valid group is refused");

    /* An all-invalid group is a legitimate unmap. */
    memset(g, 0, sizeof(g));
    pte = 0xdeadbeef;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "an all-invalid group is a legitimate unmap");
    check(pte == 0, "unmap produces a zero PTE");

    /* A 16 KiB-misaligned physical base cannot be expressed by the UAT OFFSET
     * field at all. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[0].page_address_4k = PA_4K(0x401000);
    g[1].page_address_4k = PA_4K(0x402000);
    g[2].page_address_4k = PA_4K(0x403000);
    g[3].page_address_4k = PA_4K(0x404000);
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a 16 KiB-misaligned contiguous group is refused");

    /* Bad arguments. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    check(agxw_pte_group_coalesce(g, 2, 0, &pte) == -1, "group size 2 refused");
    check(agxw_pte_group_coalesce(g, 0, 0, &pte) == -1, "group size 0 refused");
    check(agxw_pte_group_coalesce(NULL, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "NULL group refused");
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, NULL) == -1,
          "NULL out refused");
}

static void test_update_validate(void)
{
    const uint32_t n16 = AGXW_PTE_GROUP_NATIVE_16K;
    const uint32_t n4 = AGXW_PTE_GROUP_COALESCE_4K;

    check(agxw_update_page_table_validate(0, 0, 2048, n16) == 0,
          "a full native leaf update is valid");
    check(agxw_update_page_table_validate(0, 0, 2049, n16) == -1,
          "one entry past the native leaf table is refused");
    check(agxw_update_page_table_validate(2, 0, 8, n16) == 0,
          "a full root update is valid");
    check(agxw_update_page_table_validate(2, 0, 9, n16) == -1,
          "one entry past the root table is refused");
    check(agxw_update_page_table_validate(3, 0, 1, n16) == -1,
          "an invalid level is refused");
    check(agxw_update_page_table_validate(0, 0, 0, n16) == -1,
          "a zero-count update is refused");

    /* Coalescing mode: partial groups would leave a torn UAT entry the
     * firmware could walk between our two writes. */
    check(agxw_update_page_table_validate(0, 0, 4, n4) == 0,
          "an aligned coalescing update is valid");
    check(agxw_update_page_table_validate(0, 1, 4, n4) == -1,
          "a coalescing update starting mid-group is refused");
    check(agxw_update_page_table_validate(0, 0, 3, n4) == -1,
          "a coalescing update ending mid-group is refused");
    check(agxw_update_page_table_validate(0, 0, 2048 * 4, n4) == 0,
          "a full leaf table in 4 KiB units is valid");
    check(agxw_update_page_table_validate(0, 0, 2048 * 4 + 4, n4) == -1,
          "one group past the leaf table is refused");

    /* Coalescing applies to the leaf only; upper levels are table pointers. */
    check(agxw_update_page_table_validate(1, 0, 4, n4) == -1,
          "coalescing at a non-leaf level is refused");

    /* A count large enough to wrap 32-bit arithmetic must not look valid. */
    check(agxw_update_page_table_validate(0, 0xFFFFFFF0u, 0x20u, n16) == -1,
          "a wrapping index range is refused");

    check(agxw_update_page_table_validate(0, 0, 4, 3) == -1,
          "an illegal group size is refused");
}

int main(void)
{
    test_entry_counts();
    test_prot_mapping();
    test_native_16k_group();
    test_4k_coalescing();
    test_update_validate();

    printf("agxw-paging: OK (%d checks)\n", g_checks);
    return 0;
}
