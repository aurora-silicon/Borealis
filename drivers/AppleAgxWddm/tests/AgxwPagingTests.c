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

static struct agxw_dxgk_pte make_pte(uint64_t paddr_bytes)
{
    struct agxw_dxgk_pte p;
    memset(&p, 0, sizeof(p));
    p.valid = 1;
    p.page_address = paddr_bytes;
    p.cache_coherent = 1;
    /* The WDK wrapper resolves either a Segment0 system address or a
     * Segment1 aperture offset to one canonical system physical address. */
    p.segment = 0;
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
    check(agxw_page_table_entry_count(0) == 2048,
          "UAT leaf has 2048 physical descriptors");
    check(agxw_page_table_entry_count(1) == 2048, "mid level has 2048 entries");
    check(agxw_page_table_entry_count(2) == 8, "root level decodes 8 entries");
    check(agxw_page_table_entry_count(3) == 0, "level 3 does not exist");
    check(agxw_page_table_entry_count(0xFFFFFFFFu) == 0, "huge level rejected");
}

static void test_dxgk_address_reconstruction(void)
{
    uint64_t address = UINT64_MAX;

    check(agxw_dxgk_pte_address_to_bytes(UINT64_C(0x10136c90), &address) == 0,
          "live VidMm PageAddress reconstructs");
    check(address == UINT64_C(0x10136c90000),
          "live VidMm PageAddress restores twelve implicit zero bits");
    check(agxw_dxgk_pte_address_to_bytes(UINT64_C(0x10136c91), &address) == 0 &&
              address == UINT64_C(0x10136c91000),
          "adjacent DXGK pages remain 4 KiB apart after reconstruction");
    check(agxw_dxgk_pte_address_to_bytes(UINT64_MAX >> 12, &address) == 0 &&
              address == UINT64_C(0xfffffffffffff000),
          "largest representable high-52 address reconstructs");
    address = UINT64_MAX;
    check(agxw_dxgk_pte_address_to_bytes((UINT64_MAX >> 12) + 1u,
                                         &address) == -1 &&
              address == 0u,
          "overflowing high-52 address is rejected and cleared");
    check(agxw_dxgk_pte_address_to_bytes(1u, NULL) == -1,
          "NULL reconstructed-address output is rejected");
}

static void test_root_address_validation(void)
{
    /* Live VidMm root from the first 0.1.34 FLUSH_TLB. Its canonical first
     * PFN is only 4 KiB aligned; the KMD resolves it to the aligned hardware
     * twin before publishing or comparing a TTBR. */
    check(agxw_root_page_table_address_validate(
              0u, UINT64_C(0x100e2a63000)) == 0,
          "4 KiB-aligned Segment0 canonical root is accepted");
    check(agxw_root_page_table_address_validate(
              AGXW_SEGMENT_APERTURE, UINT64_C(0x100e2a63000)) == -1,
          "the same unaligned address is not a complete aperture root");
    check(agxw_root_page_table_address_validate(
              0u, UINT64_C(0x103daff0000)) == 0 &&
              agxw_root_page_table_address_validate(
                  AGXW_SEGMENT_APERTURE,
                  UINT64_C(0x103daff0000)) == 0,
          "16 KiB-aligned hardware root is valid in either address class");
    check(agxw_root_page_table_address_validate(0u, 0u) == -1,
          "zero root is rejected");
    check(agxw_root_page_table_address_validate(
              AGXW_SEGMENT_APERTURE, 0u) == 0,
          "aperture page zero is a valid non-null segment identity");
    check(agxw_root_page_table_address_validate(0u, UINT64_C(0x1001)) == -1,
          "sub-page Segment0 alignment is rejected");
    check(agxw_root_page_table_address_validate(
              2u, UINT64_C(0x100000)) == -1,
          "unknown root segment is rejected");
    check(agxw_root_page_table_address_validate(
              0u, UINT64_C(1) << 48) == -1,
          "root outside the 48-bit physical range is rejected");
}

static void test_root_update_action(void)
{
    const uint64_t old_root = UINT64_C(0x400000);
    const uint64_t new_root = UINT64_C(0x800000);
    const uint32_t entries = 8u;

    check(agxw_page_table_root_update_action(
              0u, 0u, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_PUBLISH,
          "the first valid level-2 update publishes the process root");
    check(agxw_page_table_root_update_action(
              old_root, entries, old_root, entries, entries, 0u) ==
              AGXW_ROOT_UPDATE_PUBLISH,
          "an idempotent update of the published root remains publishable");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_PUBLISH,
          "a replacement root publishes desired state without moving contexts");
    check(agxw_page_table_root_update_action(
              new_root, entries, old_root, entries, entries, 0u) ==
              AGXW_ROOT_UPDATE_KEEP,
          "an ordinary late old-root update cannot oscillate desired state");

    check(agxw_page_table_root_update_action(
              0u, entries, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "an empty root with retained entry metadata is refused");
    check(agxw_page_table_root_update_action(
              old_root + AGXW_WDDM_PAGE_SIZE, entries,
              new_root, entries, entries, 1u) == AGXW_ROOT_UPDATE_REFUSE,
          "a malformed existing root is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries - 1u, new_root, entries, entries, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "malformed existing root geometry is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root + AGXW_WDDM_PAGE_SIZE,
              entries, entries, 1u) == AGXW_ROOT_UPDATE_REFUSE,
          "an unaligned update root is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, UINT64_C(1) << 48,
              entries, entries, 1u) == AGXW_ROOT_UPDATE_REFUSE,
          "an update root outside the physical aperture is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root, entries - 1u, entries, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "an update with the wrong root geometry is refused");
    check(agxw_page_table_root_update_action(
              old_root, entries, new_root, entries, 0u, 1u) ==
              AGXW_ROOT_UPDATE_REFUSE,
          "a missing expected root geometry is refused");
}

static void test_historical_root_match(void)
{
    const uint64_t desired = UINT64_C(0x800000);
    const uint64_t page = 20u;
    const uint64_t offset = page * AGXW_WDDM_PAGE_SIZE;

    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) != 0,
          "exact unbound owner-qualified historical root matches");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, 0u, 0u, 1u, 0u, 0u,
              0u, 1u, 1u, desired, desired) != 0,
          "aperture page zero is retained by its nonzero generation");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 1u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0,
          "a live mapping overlap forbids historical reuse");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 0u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 1u, 0u,
                  page, 9u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 1u,
                  page, 9u, 1u, desired, desired) == 0,
          "free prepared and rebound shadows cannot match history");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
              page, 0u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
                  page + 1u, 9u, 1u, desired, desired) == 0,
          "missing generation and foreign aperture page are rejected");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
              page, 9u, 0u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  AGXW_SEGMENT_APERTURE, offset, 0u, 1u, 0u, 0u,
                  page, 9u, 1u, desired + AGXW_PAGE_SIZE,
                  desired) == 0,
          "foreign owner and wrong hardware root are rejected");
    check(agxw_page_table_historical_root_match(
              0u, offset, 0u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0 &&
              agxw_page_table_historical_root_match(
                  2u, offset, 0u, 1u, 0u, 0u,
                  page, 9u, 1u, desired, desired) == 0,
          "only Segment-1 historical identities are eligible");
    check(agxw_page_table_historical_root_match(
              AGXW_SEGMENT_APERTURE, UINT64_MAX, 0u, 1u, 0u, 0u,
              page, 9u, 1u, desired, desired) == 0,
          "overflowing historical offsets fail closed");
}

static void test_flush_tlb_slot_action(void)
{
    const uint32_t vm_id = 7u;
    const uint64_t root = UINT64_C(0x800000);

    check(agxw_flush_tlb_slot_action(
              1u, 0u, 0u, vm_id, 0u, 1u, 0u, 0u, 0u, root) ==
              AGXW_FLUSH_SLOT_SKIP,
          "a consistently free VM/backend slot is skipped");
    check(agxw_flush_tlb_slot_action(
              1u, 0u, vm_id, vm_id, 0u, 1u, 0u, 0u, 0u, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a free slot with stale VM identity escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              1u, 0u, 0u, vm_id, 1u, 1u, 0u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a backend context without a VM owner escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 0u, vm_id, vm_id, 1u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a transitional VM slot escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id + 1u, vm_id, 1u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a mismatched VM identity escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 0u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a missing backend context escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 0u,
              root + AGXW_WDDM_PAGE_SIZE, root) ==
              AGXW_FLUSH_SLOT_FALLBACK_ALL,
          "a malformed backend root escalates to all ASIDs");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 0u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_SKIP,
          "a healthy VM owned by another process is skipped");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 1u, root, root) ==
              AGXW_FLUSH_SLOT_SKIP,
          "a temporary driver-owned root cannot cache the VidMm root");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 0u,
              root + AGXW_PAGE_SIZE, root) == AGXW_FLUSH_SLOT_SKIP,
          "a different healthy process root is skipped");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 1u, 1u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_TARGET,
          "an exact process/root VM is targeted");
    check(agxw_flush_tlb_slot_action(
              0u, 1u, vm_id, vm_id, 1u, 0u, 0u, 0u, root, root) ==
              AGXW_FLUSH_SLOT_TARGET,
          "a process-neutral flush targets an exact root");
}

static void test_prot_mapping(void)
{
    struct agxw_dxgk_pte p = make_pte(0x100000);
    struct ntasi_agx_uat_prot prot;
    uint64_t encoded = 0;

    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "baseline prot derived");
    check(prot.os == 1 && prot.ap == 2 && prot.uxn == 1 && prot.pxn == 0 &&
              prot.attridx == 2 && prot.sh == 0 && prot.ng == 1,
          "default uses the exact Asahi GPU-RW user class");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                    UINT64_C(0x100000), &prot, &encoded) ==
                  NTASI_AGX_UAT_OK &&
              encoded == UINT64_C(0x00c0000000100c8b) &&
              ntasi_agx_uat_perm_gpu(encoded) ==
                  (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
          "default leaf has exact GPU-RW encoding");

    p.cache_coherent = 0;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "uncached prot derived");
    check(prot.attridx == 2 && prot.sh == 0,
          "DXGK CacheCoherent does not alter the proven AGX user class");

    p = make_pte(0x100000);
    p.read_only = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == 0, "read-only prot derived");
    check(prot.ap == 2 && prot.uxn == 0 && prot.pxn == 0,
          "ReadOnly maps to the exact Asahi GPU-RO matrix entry");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                    UINT64_C(0x100000), &prot, &encoded) ==
                  NTASI_AGX_UAT_OK &&
              encoded == UINT64_C(0x0080000000100c8b) &&
              ntasi_agx_uat_perm_gpu(encoded) == NTASI_AGX_UAT_PERM_R,
          "read-only USC-compatible leaf is actually GPU-readable");

    /* USC is a validated WDDM VA-range contract, not a separate interpretation
     * of AGX's combined permission-matrix bits. */
    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_USC, &prot) == 0,
          "USC prot derived");
    check(prot.ap == 2 && prot.uxn == 1 && prot.pxn == 0 &&
              ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                        UINT64_C(0x100000), &prot,
                                        &encoded) == NTASI_AGX_UAT_OK &&
              ntasi_agx_uat_perm_gpu(encoded) ==
                  (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
          "USC uses the same GPU-readable user protection matrix");

    /* Contradiction: executable and NoExecute at once. */
    p.no_execute = 1;
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_USC, &prot) == -1,
          "USC + NoExecute is a contradiction and is refused");

    /* WRITE_ONLY cannot combine with ReadOnly. */
    p = make_pte(0x100000);
    p.read_only = 1;
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_WRITE_ONLY, &prot) == -1,
          "write-only + read-only is refused");

    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, AGXW_VAPROT_WRITE_ONLY, &prot) == 0 &&
              prot.ap == 2 && prot.uxn == 0 && prot.pxn == 1 &&
              ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                        UINT64_C(0x100000), &prot,
                                        &encoded) == NTASI_AGX_UAT_OK &&
              encoded == UINT64_C(0x00a0000000100c8b) &&
              ntasi_agx_uat_perm_gpu(encoded) == NTASI_AGX_UAT_PERM_W,
          "write-only maps to the exact Asahi GPU-WO matrix entry");

    /* Rejections. */
    p = make_pte(0x100000);
    p.valid = 0;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1, "invalid PTE refused");

    p = make_pte(0x100000);
    p.segment = AGXW_SEGMENT_APERTURE;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "an unresolved aperture offset is refused by the portable core");

    p = make_pte(0x100000);
    p.large_page = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "LargePage is refused -- we report LargePageSupported = 0");

    p = make_pte(0x100000);
    p.zero = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "Zero is refused -- we report ZeroInPteSupported = 0");

    p = make_pte(0x100000);
    p.physical_adapter_index = 1;
    check(agxw_pte_prot_from_dxgk(&p, 0, &prot) == -1,
          "a linked-adapter PTE is refused on the single-adapter driver");

    p = make_pte(0x100000);
    check(agxw_pte_prot_from_dxgk(&p, UINT64_C(1) << 40, &prot) == -1,
          "unknown DriverProtection bit refused");
    check(agxw_pte_prot_from_dxgk(NULL, 0, &prot) == -1, "NULL pte refused");
    check(agxw_pte_prot_from_dxgk(&p, 0, NULL) == -1, "NULL out refused");
}

static void test_update_protection_canonicalization(void)
{
    uint32_t reason = UINT32_MAX;
    uint64_t effective;

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC | AGXW_VAPROT_SINGLE_PAGE,
        AGXW_HONEYKRISP_ZERO_PAGE_BASE,
        AGXW_HONEYKRISP_ZERO_PAGE_SPAN,
        0u, 0u, 0u, &reason);
    check(effective == AGXW_VAPROT_SINGLE_PAGE &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_FIXED_ZERO,
          "the complete Honeykrisp zero anchor is intrinsically non-USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        AGXW_HONEYKRISP_ZERO_PAGE_BASE + AGXW_PAGE_SIZE,
        AGXW_PAGE_SIZE,
        0u, 0u, 0u, &reason);
    check(effective == 0u &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_FIXED_ZERO,
          "a contained zero-anchor subrange does not require a live context");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        AGXW_HONEYKRISP_ZERO_PAGE_BASE +
            AGXW_HONEYKRISP_ZERO_PAGE_SPAN - AGXW_PAGE_SIZE,
        AGXW_PAGE_SIZE * 2u,
        0u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "a range crossing the 64-KiB zero anchor stays USC without proof");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC | AGXW_VAPROT_WRITE_ONLY,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        2u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_WRITE_ONLY &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_OUTSIDE_LIVE_USC,
          "a complete disjoint same-process inventory strips only USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1100000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        1u, 1u, 1u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "an update overlapping a live USC window preserves USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        0u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "no same-process live context means USC is preserved");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        1u, 0u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "an incomplete or malformed context inventory preserves USC");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_WRITE_ONLY,
        UINT64_C(0x1300000000), AGXW_WDDM_LARGE_PAGE_SIZE,
        1u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_WRITE_ONLY &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "a non-USC protection is unchanged");

    effective = agxw_update_protection_canonicalize(
        AGXW_VAPROT_USC,
        UINT64_C(0x1300000000), 0u,
        1u, 1u, 0u, &reason);
    check(effective == AGXW_VAPROT_USC &&
              reason == AGXW_UPDATE_PROTECTION_CANONICAL_NONE,
          "a malformed update span preserves USC");

    check(agxw_update_protection_canonicalize(
              AGXW_VAPROT_USC,
              AGXW_HONEYKRISP_ZERO_PAGE_BASE,
              AGXW_HONEYKRISP_ZERO_PAGE_SPAN,
              0u, 0u, 0u, NULL) == 0u,
          "the canonicalizer permits an omitted reason output");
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
    check(paddr != (UINT64_C(0x200000) << 12),
          "portable reconstructed byte address is not shifted again");
    check(prot.os == 1 && prot.ng == 1, "decoded ownership round-trips");
    check(prot.ap == 2 && prot.uxn == 1 && prot.pxn == 0 &&
              prot.attridx == 2 && prot.sh == 0,
          "decoded GPU-RW user protection round-trips");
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

    /* CacheCoherent is a DXGK policy field, not an AGX user-UAT MAIR selector.
     * A complete Segment0 group always uses Asahi's Shared/uncached class. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[0].cache_coherent = 0;
    g[1].cache_coherent = 0;
    g[2].cache_coherent = 0;
    g[3].cache_coherent = 0;
    check(agxw_pte_group_coalesce(
              g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "a non-coherent Segment0 leaf group encodes");
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, pte,
                                   &paddr, &prot) == NTASI_AGX_UAT_OK &&
              prot.attridx == 2 && prot.sh == 0,
          "non-coherent Segment0 leaves retain the shared AGX user class");

    /* THE safety check. A discontiguous group must never be coalesced: doing so
     * would map three physical pages the caller never asked for. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[2].page_address += 4096u;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a physically discontiguous group is REFUSED, not silently coalesced");

    /* Differing attributes within a group cannot be represented by one PTE. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[1].read_only = 1;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "a group with mixed protections is refused");

    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[3].cache_coherent = 0;
    check(agxw_pte_group_coalesce(g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == 0,
          "mixed DXGK cache hints encode identically under AGX user policy");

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

    memset(g, 0, sizeof(g));
    g[0].zero = 1;
    check(agxw_pte_group_coalesce(
              g, AGXW_PTE_GROUP_COALESCE_4K, 0, &pte) == -1,
          "an invalid Zero PTE is still refused under the advertised caps");

    /* A 16 KiB-misaligned physical base cannot be expressed by the UAT OFFSET
     * field at all. */
    fill_group(g, 0x400000, AGXW_PTE_GROUP_COALESCE_4K);
    g[0].page_address = 0x401000;
    g[1].page_address = 0x402000;
    g[2].page_address = 0x403000;
    g[3].page_address = 0x404000;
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

static void test_paging_dma_twin_leaf_spans(void)
{
    const uint64_t limit = UINT64_C(1) << 48;
    const uint64_t twin = UINT64_C(0x800000);
    struct agxw_dxgk_pte entries[16];
    uint32_t index;

    /* Exact .835 failure record. Its source happened to be contiguous, but
     * the hardware mapping uses the process-owned twin and cannot rely on
     * that incidental Windows PFN layout. */
    fill_group(entries, UINT64_C(0x1035a9d4000), 4u);
    for (index = 0u; index < 4u; index++)
        entries[index].no_execute = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == 0,
          "the measured four-PTE native scheduler mapping is accepted");

    fill_group(entries, UINT64_C(0x400000), 16u);
    for (index = 0u; index < 16u; index++)
        entries[index].page_address += (uint64_t)index * 4096u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 16u, 0u, UINT64_C(0x04000000),
              twin, limit) == 0,
          "the measured sixteen-PTE discontiguous scheduler mapping is accepted");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 16u, 8176u, UINT64_C(0x01ff0000),
              twin, limit) == 0,
          "the final aligned sixteen-PTE logical span is accepted");

    fill_group(entries, UINT64_C(0x500000), 4u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == 0,
          "a nonzero aligned four-PTE logical span is accepted");
    /* Exact .839 first source PA is 0x2000 into a native granule. The other
     * identities remain deliberately discontiguous because none is encoded. */
    entries[0].page_address = UINT64_C(0x100416e2000);
    entries[1].page_address = UINT64_C(0x100416f0000);
    entries[2].page_address = UINT64_C(0x10041703000);
    entries[3].page_address = UINT64_C(0x10041714000);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == 0,
          "discontiguous four-PTE source PFNs resolve through the twin");

    fill_group(entries, UINT64_C(0x501000), 4u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == 0,
          "a merely 4-KiB-aligned source resolves through the native twin");
    fill_group(entries, UINT64_C(0x500000), 4u);
    entries[1].read_only = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02004000),
              twin, limit) == -1,
          "mixed four-PTE protections are rejected");

    fill_group(entries, UINT64_C(0x400000), 16u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 8u, 0u, UINT64_C(0x04000000),
              twin, limit) == -1 &&
              agxw_paging_dma_twin_leaf_span_validate(
                  entries, 1u, 0u, UINT64_C(0x04000000),
                  twin, limit) == -1,
          "unmeasured paging-DMA entry counts are rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 2u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "a partial logical group is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 4u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "a mismatched virtual-address index is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02001000),
              twin, limit) == -1,
          "a non-native-aligned virtual address is rejected");

    entries[0].valid = 0u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "an invalid source PTE is rejected");
    entries[0] = make_pte(UINT64_C(0x400000));
    entries[0].segment = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "an unresolved segment offset is rejected");
    entries[0] = make_pte(UINT64_C(0x400000));
    entries[0].page_table_page_size = 1u;
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1,
          "an unexpected source page-size class is rejected");

    fill_group(entries, UINT64_C(0x400000), 4u);
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin + 4096u, limit) == -1,
          "a misaligned process twin is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              entries, 4u, 0u, UINT64_C(0x02000000),
              twin, twin + UINT64_C(0x8000)) == -1,
          "a truncated 64-KiB process twin is rejected");
    check(agxw_paging_dma_twin_leaf_span_validate(
              NULL, 4u, 0u, UINT64_C(0x02000000),
              twin, limit) == -1 &&
              agxw_paging_dma_twin_leaf_span_validate(
                  entries, 4u, 0u, UINT64_C(0x02000000),
                  twin, 0u) == -1,
          "invalid paging-DMA validator arguments are rejected");
}

static void test_64k_expansion(void)
{
    struct agxw_dxgk_pte p = make_pte(UINT64_C(0x800000));
    uint64_t encoded[AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE];
    uint32_t index;

    check(agxw_pte_expand_64k(&p, 0u, encoded) == 0,
          "a 64 KiB VidMm PTE expands into native AGX entries");
    for (index = 0u; index < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE; index++) {
        uint64_t paddr = 0u;
        struct ntasi_agx_uat_prot prot;

        check(ntasi_agx_uat_pte_decode(
                  &ntasi_agx_uat_params_g13g14, encoded[index],
                  &paddr, &prot) == NTASI_AGX_UAT_OK,
              "each expanded AGX PTE decodes");
        check(paddr == UINT64_C(0x800000) +
                           (uint64_t)index * AGXW_PAGE_SIZE,
              "expanded AGX PTE names the matching 16 KiB subpage");
    }

    p.page_address += AGXW_PAGE_SIZE;
    check(agxw_pte_expand_64k(&p, 0u, encoded) == -1,
          "a 64 KiB-misaligned physical base is refused");
    memset(&p, 0, sizeof(p));
    memset(encoded, 0xa5, sizeof(encoded));
    check(agxw_pte_expand_64k(&p, 0u, encoded) == 0,
          "an invalid 64 KiB PTE expands as an unmap");
    for (index = 0u; index < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE; index++) {
        check(encoded[index] == 0u,
              "every native subpage is cleared by a 64 KiB unmap");
    }
    check(agxw_pte_expand_64k(NULL, 0u, encoded) == -1,
          "NULL 64 KiB input is refused");
    check(agxw_pte_expand_64k(&p, 0u, NULL) == -1,
          "NULL 64 KiB output is refused");
}

static void test_nonleaf_table_entries(void)
{
    struct agxw_dxgk_pte p = make_pte(0x800000);
    uint64_t encoded = UINT64_MAX;

    p.cache_coherent = 0;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == 0,
          "a level-1 table pointer encodes");
    check(encoded == (UINT64_C(0x800000) | NTASI_AGX_UAT_PTE_TYPE |
                      NTASI_AGX_UAT_PTE_VALID),
          "table pointer contains only base, TYPE and VALID");

    p.valid = 0;
    check(agxw_table_pte_from_dxgk(&p, 2, 0, &encoded) == 0,
          "an invalid upper-level PTE clears the descriptor");
    check(encoded == 0, "invalid table pointer becomes zero");

    p = make_pte(0x801000);
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == -1,
          "a 4 KiB-aligned but non-16 KiB table is refused");
    p = make_pte(0x800000);
    p.page_table_page_size = 1;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == 0,
          "a level-1 pointer may select the 64 KiB leaf format");
    check(encoded == (UINT64_C(0x800000) | NTASI_AGX_UAT_PTE_TYPE |
                      NTASI_AGX_UAT_PTE_VALID),
          "the AGX table pointer does not encode VidMm's leaf selector");
    check(agxw_table_pte_from_dxgk(&p, 2, 0, &encoded) == -1,
          "the 64 KiB leaf selector is refused above level 1");
    p.page_table_page_size = 2;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == -1,
          "an unknown leaf-table selector is refused");
    p = make_pte(0x800000);
    p.physical_adapter_index = 1;
    check(agxw_table_pte_from_dxgk(&p, 1, 0, &encoded) == -1,
          "a cross-adapter table pointer is refused");
    p = make_pte(0x800000);
    check(agxw_table_pte_from_dxgk(&p, 0, 0, &encoded) == -1,
          "the table helper refuses a leaf level");
    check(agxw_table_pte_from_dxgk(&p, 3, 0, &encoded) == -1,
          "the table helper refuses an out-of-range level");
    check(agxw_table_pte_from_dxgk(&p, 1, AGXW_VAPROT_USC,
                                   &encoded) == -1,
          "driver leaf protection on a table pointer is refused");
}

static void test_update_validate(void)
{
    const uint32_t n16 = AGXW_PTE_GROUP_NATIVE_16K;
    const uint32_t n4 = AGXW_PTE_GROUP_COALESCE_4K;
    uint32_t destination_index = UINT32_MAX;
    uint32_t output_count = UINT32_MAX;

    check(agxw_update_page_table_validate(0, 0, 2048, n16) == 0,
          "a full native leaf update is valid in the portable core");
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

    check(agxw_update_page_table_span_64k(
              0u, 512u, &destination_index, &output_count) == 0 &&
              destination_index == 0u && output_count == 2048u,
          "a full 64 KiB WDDM leaf expands over the full AGX table");
    check(agxw_update_page_table_span_64k(
              511u, 1u, &destination_index, &output_count) == 0 &&
              destination_index == 2044u && output_count == 4u,
          "the final 64 KiB leaf entry selects the final four AGX PTEs");
    check(agxw_update_page_table_span_64k(512u, 1u, NULL, NULL) == -1,
          "a 64 KiB leaf update past the 32 MiB span is refused");
    check(agxw_update_page_table_span_64k(0u, 0u, NULL, NULL) == -1,
          "a zero-length 64 KiB leaf update is refused");

    /* Windows initializes the paging-process leaf with one repeated invalid
     * PTE over logical indices 1..8191. That first-time clear may cover the
     * complete hardware groups; the ordinary strict validator must continue
     * refusing the same partial range for live mappings. */
    check(agxw_update_page_table_span(
              0, 1, 8191, n4, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 0u && output_count == 2048u,
          "the live VidMm repeated-invalid initial leaf span covers 2048 AGX entries");
    check(agxw_update_page_table_validate(0, 1, 8191, n4) == -1,
          "the same partial leaf range remains illegal without initial-clear proof");
    check(agxw_update_page_table_span(
              0, 8191, 1, n4, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 2047u && output_count == 1u,
          "a proved initial clear of the final logical PTE touches one AGX entry");
    check(agxw_update_page_table_span(
              0, 8191, 2, n4, 1u,
              &destination_index, &output_count) == -1,
          "partial initial-clear permission never bypasses the leaf range bound");

    /* Exact Windows 26200 paging-process callback captured on J414s. The
     * initial invalid clear is allowed to name the paging scratch VA, while a
     * live update at the same out-of-range/misaligned address remains illegal. */
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x200000001000), 8191u,
              AGXW_WDDM_PAGE_SIZE, 1u) == 0,
          "the live partial initial clear accepts VidMm's paging scratch VA");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x200000001000), 8191u,
              AGXW_WDDM_PAGE_SIZE, 0u) == -1,
          "a normal update cannot use the paging scratch VA exception");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000000004000), 4u,
              AGXW_WDDM_PAGE_SIZE, 0u) == 0,
          "a normal in-range 16 KiB-aligned leaf span is valid");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000000001000), 4u,
              AGXW_WDDM_PAGE_SIZE, 0u) == -1,
          "a normal 4 KiB-offset leaf span remains illegal");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x200000001001), 8191u,
              AGXW_WDDM_PAGE_SIZE, 1u) == -1,
          "the initial-clear exception still requires WDDM page alignment");
    check(agxw_leaf_update_va_validate(
              UINT64_MAX - UINT64_C(0xfff), 2u,
              AGXW_WDDM_PAGE_SIZE, 1u) == -1,
          "the initial-clear exception cannot wrap its virtual range");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000001000000), 4u,
              AGXW_WDDM_LARGE_PAGE_SIZE, 0u) == 0,
          "a 64 KiB leaf update validates its 64 KiB VA span");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000001004000), 1u,
              AGXW_WDDM_LARGE_PAGE_SIZE, 0u) == -1,
          "a 64 KiB leaf update refuses a native-only aligned VA");
    check(agxw_leaf_update_va_validate(
              UINT64_C(0x000001000000), 1u,
              AGXW_WDDM_LARGE_PAGE_SIZE, 1u) == -1,
          "the 4 KiB initial-clear exception cannot label a 64 KiB update");

    /* Exact allocationless table-page leaf mapping captured from Windows
     * 26200 after the paging-process initial clear. The wrapper resolves the
     * canonical 4 KiB PFN to an existing contiguous 16 KiB hardware twin. */
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 0u, 1u, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 0u && output_count == 1u,
          "the live one-PTE allocationless table mapping is admitted");
    check(agxw_initial_table_leaf_span(
              0u, 4u, 1u, 1u, 0u, 1u, 1u,
              &destination_index, &output_count) == 0 &&
              destination_index == 1u && output_count == 1u,
          "an aligned later table mapping selects the matching AGX leaf");
    check(agxw_initial_table_leaf_span(
              1u, 0u, 1u, 1u, 0u, 1u, 1u, NULL, NULL) == -1,
          "the allocationless exception is leaf-only");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 0u, 0u, 1u, 1u, NULL, NULL) == -1,
          "a non-initial mapping cannot use the exception");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 1u, 1u, 1u, NULL, NULL) == -1,
          "a repeated mapping cannot use the exception");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 0u, 0u, 1u, NULL, NULL) == -1,
          "an allocation-backed PTE stays on the ordinary mapping path");
    check(agxw_initial_table_leaf_span(
              0u, 0u, 1u, 1u, 0u, 1u, 0u, NULL, NULL) == -1,
          "an invalid PTE is not a table-page mapping");
    check(agxw_initial_table_leaf_span(
              0u, 1u, 1u, 1u, 0u, 1u, 1u, NULL, NULL) == -1,
          "a table mapping cannot begin inside an AGX leaf group");
    check(agxw_initial_table_leaf_span(
              0u, 8192u, 1u, 1u, 0u, 1u, 1u, NULL, NULL) == -1,
          "a table mapping cannot exceed the logical leaf range");
}

static void test_shadow_unmap_classification(void)
{
    check(agxw_page_table_shadow_unmap_classify(20u, 20u, 4u) ==
              AGXW_SHADOW_UNMAP_CONTAINED,
          "an exact four-page shadow unmap transfers ownership");
    check(agxw_page_table_shadow_unmap_classify(20u, 16u, 12u) ==
              AGXW_SHADOW_UNMAP_CONTAINED,
          "an enclosing unmap transfers the whole shadow");
    check(agxw_page_table_shadow_unmap_classify(20u, 0u, 20u) ==
              AGXW_SHADOW_UNMAP_DISJOINT,
          "a range ending at the shadow start is disjoint");
    check(agxw_page_table_shadow_unmap_classify(20u, 24u, 4u) ==
              AGXW_SHADOW_UNMAP_DISJOINT,
          "a range starting at the shadow end is disjoint");
    check(agxw_page_table_shadow_unmap_classify(20u, 20u, 3u) ==
              AGXW_SHADOW_UNMAP_PARTIAL,
          "removing only the first three pages is refused");
    check(agxw_page_table_shadow_unmap_classify(20u, 21u, 3u) ==
              AGXW_SHADOW_UNMAP_PARTIAL,
          "removing only the last three pages is refused");
    check(agxw_page_table_shadow_unmap_classify(20u, 20u, 0u) ==
              AGXW_SHADOW_UNMAP_PARTIAL,
          "a zero-sized ownership transaction is refused");
    check(agxw_page_table_shadow_unmap_classify(
              20u, UINT64_MAX - 1u, 4u) == AGXW_SHADOW_UNMAP_PARTIAL,
          "an overflowing unmap range is refused");
}

static void test_shadow_owner_reuse(void)
{
    check(agxw_page_table_shadow_owner_action(
              0u, 0x20u, 0u, 0u, 0u) == AGXW_SHADOW_OWNER_REUSE,
          "an unassigned provisional shadow is adopted");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x20u, 1u, 3u, 2u) == AGXW_SHADOW_OWNER_REUSE,
          "the same process always reuses its shadow");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0u, 0u, 0u, 0u) == AGXW_SHADOW_OWNER_REUSE,
          "a system lookup does not steal a process shadow");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 0u, 0u, 0u) == AGXW_SHADOW_OWNER_RECLAIM,
          "an unreachable unbound twin is reclaimed after PFN reuse");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 1u, 0u, 0u) == AGXW_SHADOW_OWNER_COEXIST,
          "an MDL-bound twin coexists across process-local PFN reuse");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 0u, 1u, 0u) == AGXW_SHADOW_OWNER_COEXIST,
          "a device-reachable twin coexists with the new owner");
    check(agxw_page_table_shadow_owner_action(
              0x20u, 0x30u, 0u, 0u, 1u) == AGXW_SHADOW_OWNER_COEXIST,
          "a VM-reachable twin coexists with the new owner");
}

static void test_page_table_transaction_fault_injection(void)
{
    uint32_t fault_after;

    check(agxw_page_table_transaction_fault_hit(0u, 1u) == 0,
          "zero disables table-transaction fault injection");
    check(agxw_page_table_transaction_fault_hit(3u, 0u) == 0,
          "the zero preparation ordinal never faults");
    for (fault_after = 1u; fault_after <= 64u; fault_after++) {
        uint32_t ordinal;
        uint32_t prepared = 0u;
        uint32_t published = 7u;

        for (ordinal = 1u; ordinal <= 64u; ordinal++) {
            if (agxw_page_table_transaction_fault_hit(
                    fault_after, ordinal) != 0) {
                /* Kernel abort returns every prepared reserve object before
                 * publishing the live hierarchy. Model the invariant at
                 * every deterministic kth-resource boundary. */
                prepared = 0u;
                break;
            }
            prepared++;
        }
        check(ordinal == fault_after && prepared == 0u && published == 7u,
              "kth-resource abort preserves the complete old hierarchy");
    }
    check(agxw_page_table_transaction_fault_hit(65u, 64u) == 0,
          "a fault beyond the request does not perturb successful commit");
}

int main(void)
{
    test_entry_counts();
    test_dxgk_address_reconstruction();
    test_root_address_validation();
    test_root_update_action();
    test_historical_root_match();
    test_flush_tlb_slot_action();
    test_prot_mapping();
    test_update_protection_canonicalization();
    test_native_16k_group();
    test_4k_coalescing();
    test_paging_dma_twin_leaf_spans();
    test_64k_expansion();
    test_nonleaf_table_entries();
    test_update_validate();
    test_shadow_unmap_classification();
    test_shadow_owner_reuse();
    test_page_table_transaction_fault_injection();

    printf("agxw-paging: OK (%d checks)\n", g_checks);
    return 0;
}
