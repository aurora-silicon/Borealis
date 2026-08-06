/* SPDX-License-Identifier: MIT */
#ifndef AGXW_PAGING_H
#define AGXW_PAGING_H

/*
 * DxgkDdiBuildPagingBuffer(DXGK_OPERATION_UPDATE_PAGE_TABLE) translation:
 * VidMm's DXGK_PTE array -> AGX UAT page-table entries.
 *
 * THIS FILE REIMPLEMENTS NOTHING. The UAT bit layout, the PTE encoder and the
 * permission matrices all live in drivers/AppleAgxGpu/cores/agx-uat-core, which
 * is already OS-independent and host-tested. This is the translation layer
 * between two page-table models, and only that:
 *
 *      VidMm's model                          AGX UAT's model
 *      -------------                          ---------------
 *      4 KiB PTE granularity                  16 KiB pages (UAT_PGBIT 14)
 *      DXGK_PTE{Valid,ReadOnly,NoExecute,      ntasi_agx_uat_prot{os,ap,uxn,
 *               CacheCoherent,PageAddress}      pxn,attridx,sh,ng}
 *      PageAddress is paddr >> 12              OFFSET field is paddr >> 14
 *
 * The 4 KiB/16 KiB reconciliation is the whole reason this file exists, and it
 * is the largest open risk in CONTRACT.md (SS4.6, SS11 item 1). The design makes
 * the risk invisible to userspace: contract rule G1 forces every bind to 16 KiB
 * granularity, so whichever way VidMm behaves, this layer absorbs it.
 *
 *   - If VidMm honours the 16 KiB page derived from our level descriptors, each
 *     DXGK_PTE is already one UAT PTE and the group size is 1.
 *   - If VidMm insists on 4 KiB, four consecutive DXGK_PTEs coalesce into one
 *     UAT PTE. That is sound ONLY IF the four physical pages are contiguous and
 *     carry identical protection -- which agxw_pte_group_coalesce() CHECKS
 *     rather than assumes. AppleAgxGpu allocates with SkipBytes=0x4000 and
 *     MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS (ioctl_gem.c:166-317), so the
 *     property holds for our allocations; a violation means someone introduced
 *     a differently-backed allocation and must fail loudly, not silently map
 *     the wrong physical page.
 *
 * DEPENDENCIES: agxw_contract.h, agx-uat-core/agx_uat.h, <stdint.h>. No WDK,
 * no windows.h -- so the whole thing is host-testable, which for page-table
 * code is not a luxury.
 */

#include <stdint.h>

#include "agx_uat.h"
#include "agxw_contract.h"

#if defined(__cplusplus)
extern "C" {
#endif

/*
 * Host-side mirror of the DXGK_PTE fields this driver consumes.
 *
 * Deliberately NOT the WDK's DXGK_PTE: including d3dukmdt.h would drag Windows
 * into a core that is host-tested. km/AppleAgxWddmPaging.c converts field by
 * field and _Static_asserts the WDK struct's size, so a WDK change that alters
 * DXGK_PTE fails the build instead of silently mistranslating.
 *
 * Field provenance, MEASURED d3dukmdt.h:315-340:
 *   Valid:1 Zero:1 CacheCoherent:1 ReadOnly:1 NoExecute:1 Segment:5
 *   LargePage:1 PhysicalAdapterIndex:6 PageTablePageSize:2 ...
 *   PageAddress -- "High 52 bits of 64 bit physical address. Low 12 bits are
 *   zero", i.e. the value is paddr >> 12.
 */
struct agxw_dxgk_pte {
    uint64_t page_address_4k; /* paddr >> 12, exactly as DXGK_PTE stores it */
    uint8_t valid;
    uint8_t zero;           /* VidMm asked for a zero page */
    uint8_t cache_coherent; /* map cached rather than device/uncached */
    uint8_t read_only;
    uint8_t no_execute;
    uint8_t large_page;
    uint8_t segment; /* must be AGXW_SEGMENT_APERTURE when valid */
};

/* MAIR indices, from the UAT core's own documentation of uat.py:21-37.
 * Index 0 is Normal (write-back cached), 1 is Device (uncached). */
#define AGXW_UAT_ATTR_NORMAL 0u
#define AGXW_UAT_ATTR_DEVICE 1u

/* ARMv8 AP[2:1] as UAT uses it: 0 = RW, 2 = RO (uat.py:60-71 and the
 * permission matrices at :86-116). */
#define AGXW_UAT_AP_RW 0u
#define AGXW_UAT_AP_RO 2u

/* Inner-shareable. */
#define AGXW_UAT_SH_INNER 3u

/*
 * How many consecutive DXGK_PTEs make up one UAT PTE. Settled at runtime by
 * what VidMm actually does, not at compile time -- see the header comment.
 * Only 1 and AGXW_PAGES_PER_UAT_PAGE (4) are legal.
 */
#define AGXW_PTE_GROUP_NATIVE_16K 1u
#define AGXW_PTE_GROUP_COALESCE_4K AGXW_PAGES_PER_UAT_PAGE

/*
 * Translate one group of DXGK_PTEs into a single UAT PTE.
 *
 * `group` points at `group_size` consecutive entries; `group_size` must be
 * AGXW_PTE_GROUP_NATIVE_16K or AGXW_PTE_GROUP_COALESCE_4K.
 *
 * An all-invalid group produces *pte_out = 0 (an unmapped UAT entry) and
 * returns 0. A group that mixes valid and invalid entries is REFUSED: it means
 * VidMm is mapping at a finer granularity than the UAT can express, and
 * silently rounding would map physical memory the caller did not ask to map.
 *
 * Returns 0 on success, -1 on any violation.
 */
int agxw_pte_group_coalesce(const struct agxw_dxgk_pte *group,
                            uint32_t group_size, uint64_t driver_protection,
                            uint64_t *pte_out);

/*
 * Derive the UAT protection record for a valid PTE. Split out from the above so
 * it can be tested directly, and because the protection mapping is the part
 * most likely to be argued about.
 */
int agxw_pte_prot_from_dxgk(const struct agxw_dxgk_pte *pte,
                            uint64_t driver_protection,
                            struct ntasi_agx_uat_prot *prot_out);

/*
 * Validate a whole UPDATE_PAGE_TABLE request before any of it is applied.
 *
 * `start_index` and `count` are VidMm's PTE-array indices at `page_table_level`
 * (0 = leaf). Writing a partial group would leave a torn UAT entry that the
 * firmware could walk, so a request that does not start and end on a group
 * boundary is refused up front rather than half-applied.
 *
 * Returns 0 on success, -1 on any violation.
 */
int agxw_update_page_table_validate(uint32_t page_table_level,
                                    uint32_t start_index, uint32_t count,
                                    uint32_t group_size);

/*
 * Number of entries in the page table at `level` (0 = leaf), matching the
 * DXGK_PAGE_TABLE_LEVEL_DESC this driver reports. Returns 0 for an invalid
 * level, which callers must treat as a hard error.
 */
uint32_t agxw_page_table_entry_count(uint32_t level);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_PAGING_H */
