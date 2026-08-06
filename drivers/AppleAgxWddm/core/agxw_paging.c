/* SPDX-License-Identifier: MIT */
/*
 * DXGK_PTE -> AGX UAT PTE translation. See agxw_paging.h for the model
 * mismatch this file exists to absorb.
 *
 * Everything here is total and side-effect-free: no allocation, no OS calls,
 * no undefined behaviour on any input including NULL. Page-table code that
 * cannot be exercised on a host is page-table code that gets debugged on
 * hardware, which for a GPU MMU means a machine that stops responding.
 */

#include "agxw_paging.h"

uint32_t agxw_page_table_entry_count(uint32_t level)
{
    /* Must agree with the DXGK_PAGE_TABLE_LEVEL_DESC reported from
     * km/AppleAgxWddmCaps.c. Level 0 is the leaf. */
    switch (level) {
    case 0: /* UAT L3, 11 index bits */
    case 1: /* UAT L2, 11 index bits */
        return 1u << AGXW_PT_INDEX_BITS;
    case 2: /* UAT L1, only 3 index bits are decoded at a 39-bit IAS */
        return 1u << AGXW_PT_ROOT_INDEX_BITS;
    default:
        return 0;
    }
}

int agxw_pte_prot_from_dxgk(const struct agxw_dxgk_pte *pte,
                            uint64_t driver_protection,
                            struct ntasi_agx_uat_prot *prot_out)
{
    if (pte == NULL || prot_out == NULL) {
        return -1;
    }
    if (!pte->valid) {
        return -1;
    }
    if ((driver_protection & ~(uint64_t)AGXW_VAPROT_ALL) != 0) {
        return -1;
    }
    /* One segment exists (CONTRACT.md SS5.3). A PTE naming any other segment is
     * VidMm describing memory this driver never reported. */
    if (pte->segment != AGXW_SEGMENT_APERTURE) {
        return -1;
    }
    /* We report LargePageSupported = 0, so VidMm must never set this. If it
     * does, our geometry assumptions are wrong and mapping anyway would map the
     * wrong amount of memory. */
    if (pte->large_page) {
        return -1;
    }

    prot_out->os = 1;  /* host OS owns the page; firmware pages are context 0 */
    prot_out->ng = 1;  /* per-ASID TLB entry: every user VM is its own ASID */
    prot_out->sh = AGXW_UAT_SH_INNER;

    /* Cacheability. DXGK_PTE.CacheCoherent is VidMm's request; the allocation's
     * AGXW_ALLOC_WRITEBACK decided the CPU-side mapping at create time and the
     * two must agree, which the miniport checks at CreateAllocation. */
    prot_out->attridx =
        pte->cache_coherent ? AGXW_UAT_ATTR_NORMAL : AGXW_UAT_ATTR_DEVICE;

    /*
     * Read/write. AGXW_VAPROT_WRITE_ONLY exists because WDDM's protection has
     * no write-only encoding and AGX's AP bits do; it cannot combine with
     * ReadOnly, which would be a direct contradiction.
     */
    if ((driver_protection & AGXW_VAPROT_WRITE_ONLY) != 0) {
        if (pte->read_only) {
            return -1;
        }
        prot_out->ap = AGXW_UAT_AP_RW;
    } else {
        prot_out->ap = pte->read_only ? AGXW_UAT_AP_RO : AGXW_UAT_AP_RW;
    }

    /*
     * Execute. UXN/PXN are "execute NEVER", so they are the inverse of
     * permission -- an easy sign error, hence the explicit spelling.
     *
     * Only a USC range is executable. Everything else is data, and marking data
     * executable on a GPU whose shader fetch shares this page table is exactly
     * the mistake worth refusing by construction.
     */
    if ((driver_protection & AGXW_VAPROT_USC) != 0) {
        if (pte->no_execute) {
            return -1; /* the caller asked for both executable and not */
        }
        prot_out->uxn = 0;
        prot_out->pxn = 0;
    } else {
        prot_out->uxn = 1;
        prot_out->pxn = 1;
    }

    return 0;
}

int agxw_pte_group_coalesce(const struct agxw_dxgk_pte *group,
                            uint32_t group_size, uint64_t driver_protection,
                            uint64_t *pte_out)
{
    struct ntasi_agx_uat_prot prot;
    uint64_t paddr;
    uint32_t i;

    if (group == NULL || pte_out == NULL) {
        return -1;
    }
    if (group_size != AGXW_PTE_GROUP_NATIVE_16K &&
        group_size != AGXW_PTE_GROUP_COALESCE_4K) {
        return -1;
    }

    /* An entirely invalid group is a legitimate unmap. */
    if (!group[0].valid) {
        for (i = 1; i < group_size; i++) {
            /* Mixed valid/invalid means VidMm is mapping at finer granularity
             * than the UAT can express. Rounding either way would map or unmap
             * memory the caller did not ask about. */
            if (group[i].valid) {
                return -1;
            }
        }
        *pte_out = 0;
        return 0;
    }

    if (agxw_pte_prot_from_dxgk(&group[0], driver_protection, &prot) != 0) {
        return -1;
    }

    /*
     * The coalescing safety check. Four 4 KiB PTEs may become one 16 KiB UAT
     * PTE only if they describe four physically contiguous pages with identical
     * attributes. AppleAgxGpu's MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS backing
     * guarantees that for our allocations -- but "guaranteed elsewhere" is not
     * a reason to skip the check here, because the failure mode is mapping the
     * wrong physical page into a GPU address space.
     */
    for (i = 1; i < group_size; i++) {
        struct ntasi_agx_uat_prot other;

        if (!group[i].valid) {
            return -1;
        }
        if (group[i].page_address_4k != group[0].page_address_4k + i) {
            return -1; /* not physically contiguous */
        }
        if (agxw_pte_prot_from_dxgk(&group[i], driver_protection, &other) != 0) {
            return -1;
        }
        if (other.os != prot.os || other.ap != prot.ap || other.uxn != prot.uxn ||
            other.pxn != prot.pxn || other.attridx != prot.attridx ||
            other.sh != prot.sh || other.ng != prot.ng) {
            return -1; /* attributes differ across the group */
        }
    }

    /* DXGK_PTE stores paddr >> 12. Recover the byte address, then require it to
     * be 16 KiB aligned -- the UAT OFFSET field simply cannot express less. */
    if (group[0].page_address_4k > (UINT64_MAX >> 12)) {
        return -1;
    }
    paddr = group[0].page_address_4k << 12;
    if ((paddr & AGXW_PAGE_MASK) != 0) {
        return -1;
    }

    /* Delegate the actual bit layout to the core that owns it. G13/G14 params:
     * the L0 select sits at bit 39 on this generation (agx_uat.h:24-27). */
    if (ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, paddr, &prot,
                                 pte_out) != NTASI_AGX_UAT_OK) {
        return -1;
    }
    return 0;
}

int agxw_update_page_table_validate(uint32_t page_table_level,
                                    uint32_t start_index, uint32_t count,
                                    uint32_t group_size)
{
    uint32_t entries;
    uint64_t end;

    if (group_size != AGXW_PTE_GROUP_NATIVE_16K &&
        group_size != AGXW_PTE_GROUP_COALESCE_4K) {
        return -1;
    }
    entries = agxw_page_table_entry_count(page_table_level);
    if (entries == 0) {
        return -1;
    }
    if (count == 0) {
        return -1;
    }

    /*
     * Coalescing only applies to the leaf level; the upper levels are
     * table-pointer entries and are 1:1 regardless.
     */
    if (page_table_level != 0 && group_size != AGXW_PTE_GROUP_NATIVE_16K) {
        return -1;
    }

    /*
     * A partial group would leave a torn UAT entry that the firmware could walk
     * between our two writes. Refuse the whole request rather than apply half
     * of it.
     */
    if (page_table_level == 0 && group_size != AGXW_PTE_GROUP_NATIVE_16K) {
        if ((start_index % group_size) != 0 || (count % group_size) != 0) {
            return -1;
        }
    }

    /* Range check in 64-bit so a huge count cannot wrap into looking valid. */
    end = (uint64_t)start_index + (uint64_t)count;
    if (page_table_level == 0 && group_size != AGXW_PTE_GROUP_NATIVE_16K) {
        /* VidMm indexes 4 KiB entries; the UAT table holds `entries` 16 KiB
         * entries, so the addressable 4 KiB index space is that much larger. */
        if (end > (uint64_t)entries * group_size) {
            return -1;
        }
    } else {
        if (end > (uint64_t)entries) {
            return -1;
        }
    }
    return 0;
}
