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
 * VidMm always supplies logical 4 KiB entries in this non-large-page mode.
 * Four physically contiguous entries with identical protection form one UAT
 * entry. The DDI validates this condition on every update; the KMDF allocator
 * cannot guarantee the backing chosen by VidMm. Incomplete groups are refused.
 * See integration/agx-wddm-paging/FAILURE-MODEL.md for the tested boundary.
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
 * field. The integration replay compiles and executes the real WDK structure.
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
    uint8_t segment; /* zero: physical system memory; other segments unresolved */
};

/* Public Linux pgtable.rs memory attributes for cached/shared system RAM. */
#define AGXW_UAT_ATTR_NORMAL 0u
#define AGXW_UAT_ATTR_SHARED 2u

/* Inner-shareable. */
#define AGXW_UAT_SH_INNER 3u

/*
 * Number of entries in an encoding group. The production DDI always uses
 * four for leaf updates and one for non-leaf table-pointer validation.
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
