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
 * The WDDM/AGX page-size reconciliation is the whole reason this file exists.
 * A 4 KiB WDDM leaf table needs four physically contiguous entries for each
 * native AGX PTE. A 64 KiB WDDM leaf table is the lossless inverse: one VidMm
 * PTE expands into four contiguous native 16 KiB AGX PTEs. WDDM
 * defines every logical 4 KiB leaf entry separately, while
 * PageTableSizeInBytes is the hardware-specific backing allocation rather than
 * a CPU shadow copy of the separate DXGK_PTE input array. The descriptor can
 * therefore expose 13 logical index bits while allocating the hardware's 16 KiB
 * table. Four logical DXGK_PTEs are compacted into each of the UAT's 2048
 * physical descriptors. That is sound ONLY IF the pages are contiguous and
 *     carry identical protection -- which agxw_pte_group_coalesce() CHECKS
 *     rather than assumes. Windows system-memory PFNs are not guaranteed to
 *     satisfy that property, which is why normal Aurora allocations are
 *     64 KiB aligned/sized and live in a Use64KBPages segment.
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
 *   zero". The WDK wire field contains those high bits (paddr >> 12), not the
 *   reconstructed byte address. km/AppleAgxWddmPaging.c checks and restores
 *   the twelve implicit zero bits before entering this portable core.
 */
struct agxw_dxgk_pte {
    uint64_t page_address; /* reconstructed byte address, low 12 bits zero */
    uint8_t valid;
    uint8_t zero;           /* VidMm asked for a zero page */
    uint8_t cache_coherent; /* retained DXGK policy; not an AGX MAIR selector */
    uint8_t read_only;
    uint8_t no_execute;
    uint8_t large_page;
    uint8_t segment; /* kernel wrapper normalizes valid entries to segment 0 */
    uint8_t physical_adapter_index;
    uint8_t page_table_page_size;
};

/*
 * How many consecutive DXGK_PTEs make up one UAT PTE. Settled at runtime by
 * what VidMm actually does, not at compile time -- see the header comment.
 * Only 1 and AGXW_PAGES_PER_UAT_PAGE (4) are legal.
 */
#define AGXW_PTE_GROUP_NATIVE_16K 1u
#define AGXW_PTE_GROUP_COALESCE_4K AGXW_PAGES_PER_UAT_PAGE
#define AGXW_PAGING_MAX_STAGED_ENTRIES (1u << AGXW_PT_INDEX_BITS)

#define AGXW_SHADOW_UNMAP_PARTIAL (-1)
#define AGXW_SHADOW_UNMAP_DISJOINT 0
#define AGXW_SHADOW_UNMAP_CONTAINED 1

#define AGXW_SHADOW_OWNER_REFUSE (-1)
#define AGXW_SHADOW_OWNER_REUSE 0
#define AGXW_SHADOW_OWNER_RECLAIM 1
#define AGXW_SHADOW_OWNER_COEXIST 2

#define AGXW_ROOT_UPDATE_REFUSE (-1)
#define AGXW_ROOT_UPDATE_KEEP 0
#define AGXW_ROOT_UPDATE_PUBLISH 1

#define AGXW_FLUSH_SLOT_SKIP 0
#define AGXW_FLUSH_SLOT_TARGET 1
#define AGXW_FLUSH_SLOT_FALLBACK_ALL 2

/* Honeykrisp reserves the first 64 KiB at 4 GiB as its fixed zero anchor.
 * It is ordinary non-executable data even when VidMm echoes a stale USC bit
 * from the surrounding reserve operation. */
#define AGXW_HONEYKRISP_ZERO_PAGE_BASE (UINT64_C(1) << 32)
#define AGXW_HONEYKRISP_ZERO_PAGE_SPAN UINT64_C(0x10000)

/* usc_exec_base is the origin of a 32-bit shader offset. */
#define AGXW_USC_EXEC_WINDOW_SIZE (UINT64_C(1) << 32)

enum agxw_update_protection_canonicalization_reason {
    AGXW_UPDATE_PROTECTION_CANONICAL_NONE = 0,
    AGXW_UPDATE_PROTECTION_CANONICAL_FIXED_ZERO = 1,
    AGXW_UPDATE_PROTECTION_CANONICAL_OUTSIDE_LIVE_USC = 2
};

/*
 * Reconstruct a byte physical address from DXGK_PTE.PageAddress's high-52-bit
 * wire representation. This is deliberately portable and checked: accepting a
 * value that overflows when the twelve implicit zero bits are restored would
 * silently select an unrelated DMA address.
 */
int agxw_dxgk_pte_address_to_bytes(uint64_t address_high52,
                                   uint64_t *address_bytes_out);

/*
 * Validate the wire address of a VidMm-owned root page table before the KMD
 * resolves it to the physically contiguous AGX hardware twin.
 *
 * Segment 0 is a canonical system address. VidMm is allowed to back the
 * 16 KiB allocation with four arbitrary 4 KiB PFNs, so its first physical
 * address is only guaranteed to be 4 KiB aligned. Segment 1 is an aperture
 * offset for the complete hardware-sized allocation and retains the stricter
 * 16 KiB alignment. The kernel wrapper must still resolve either form and
 * verify that the resulting AGX address is 16 KiB aligned before use.
 */
int agxw_root_page_table_address_validate(uint32_t segment_id,
                                          uint64_t segment_offset);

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
 * Validate VidMm's handleless paging-DMA mapping before the WDK wrapper
 * substitutes the process-owned contiguous hardware twin. Windows has
 * produced two measured forms: sixteen logical 4 KiB PTEs for a 64 KiB DMA
 * allocation, and four logical 4 KiB PTEs for a 16 KiB allocation. VidMm does
 * not guarantee that either form's source PFNs are physically contiguous.
 * The source fields and addresses remain individually validated, while the
 * process-owned twin is the only physical run encoded into the AGX UAT.
 *
 * `entries` contain reconstructed byte addresses. `twin_physical_address`
 * names a complete 64 KiB per-process twin. Returns 0 only when the original
 * request and every substituted four-PTE group can be encoded losslessly.
 */
int agxw_paging_dma_twin_leaf_span_validate(
    const struct agxw_dxgk_pte *entries,
    uint32_t entry_count, uint32_t start_index,
    uint64_t first_pte_virtual_address,
    uint64_t twin_physical_address,
    uint64_t physical_address_limit);

/* Expand one WDDM 64 KiB leaf PTE into four native 16 KiB AGX PTEs. The
 * physical base must be 64 KiB aligned. Invalid input expands to four zero
 * descriptors. Returns 0 on success, -1 on any violation. */
int agxw_pte_expand_64k(const struct agxw_dxgk_pte *pte,
                        uint64_t driver_protection,
                        uint64_t out_ptes[AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE]);

/*
 * Translate one non-leaf DXGK_PTE into an AGX table descriptor. AGX table
 * descriptors are deliberately only {physical base, TYPE, VALID}; leaf
 * permissions and AF do not belong on a table pointer. An invalid input
 * produces zero. `page_table_level` is a WDDM level and must be 1 or 2.
 */
int agxw_table_pte_from_dxgk(const struct agxw_dxgk_pte *pte,
                             uint32_t page_table_level,
                             uint64_t driver_protection,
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
 * Validate an UPDATE_PAGE_TABLE range and translate VidMm's logical indices
 * into the physical AGX table span. `allow_partial_leaf_groups` is reserved
 * for a caller which has independently proved a repeated, invalid,
 * InitialUpdate PTE: only that first-time table clear can safely round the
 * logical range out to complete 16 KiB hardware entries. Live mappings and
 * invalidations must keep it zero and remain exactly group-aligned.
 */
int agxw_update_page_table_span(uint32_t page_table_level,
                                uint32_t start_index, uint32_t count,
                                uint32_t group_size,
                                uint8_t allow_partial_leaf_groups,
                                uint32_t *destination_index_out,
                                uint32_t *output_count_out);

/* Translate a 64 KiB leaf update into the native AGX table span. A 32 MiB
 * leaf contains 512 WDDM 64 KiB entries, each expanding to four UAT PTEs. */
int agxw_update_page_table_span_64k(uint32_t start_index, uint32_t count,
                                    uint32_t *destination_index_out,
                                    uint32_t *output_count_out);

/* Validate FirstPteVirtualAddress for a leaf update. A normal update must be
 * AGX-addressable and 16 KiB aligned. A caller-proved repeated-invalid
 * InitialUpdate clear may use VidMm's 4 KiB-aligned paging-process scratch VA,
 * which is metadata only and can lie outside the advertised user GPU VA. */
int agxw_leaf_update_va_validate(uint64_t first_pte_virtual_address,
                                 uint32_t count,
                                 uint64_t logical_page_size,
                                 uint8_t partial_initial_clear);

/*
 * Classify VidMm's allocationless paging-process mapping of one page-table
 * allocation into a leaf. The input PTE names the canonical first 4 KiB PFN;
 * the WDK wrapper must replace it with the existing contiguous 16 KiB AGX
 * table twin before encoding. No other allocationless valid leaf mapping is
 * admitted through this exception.
 */
int agxw_initial_table_leaf_span(uint32_t page_table_level,
                                 uint32_t start_index, uint32_t count,
                                 uint8_t initial_update, uint8_t repeat,
                                 uint8_t allocationless, uint8_t pte_valid,
                                 uint32_t *destination_index_out,
                                 uint32_t *output_count_out);

/*
 * Number of physical UAT entries in the page table at `level` (0 = leaf).
 * The leaf has 2048 hardware descriptors while WDDM addresses 8192 logical
 * 4 KiB indices; validation accounts for that four-to-one ratio. Returns 0
 * for an invalid level.
 */
uint32_t agxw_page_table_entry_count(uint32_t level);

/* Classify one four-page hardware-table shadow against an aperture unmap.
 * PARTIAL must be refused before any mapping/shadow state changes; CONTAINED
 * transfers exact ownership to the unmap transaction; DISJOINT is untouched.
 */
int agxw_page_table_shadow_unmap_classify(uint32_t shadow_mdl_offset,
                                          uint64_t first_mdl_page,
                                          uint64_t number_of_pages);

/* VidMm may recycle a canonical page-table PFN before destroying the former
 * KMD process object. Reclaim is legal only for an unbound twin that no
 * device or VM can still reach. Owner zero is the system/unassigned identity
 * and remains adoptable by the first concrete process. */
int agxw_page_table_shadow_owner_action(uint64_t existing_owner,
                                        uint64_t requested_owner,
                                        uint8_t backing_present,
                                        uint32_t device_references,
                                        uint32_t vm_references);

/* Decide whether a level-2 UPDATE may publish its hardware twin as the
 * process's latest desired root. Rebuilding a different valid root publishes
 * that new desired identity, while SetRootPageTable remains the sole operation
 * which moves each targeted live context/ASID to it. */
int agxw_page_table_root_update_action(uint64_t existing_root,
                                       uint32_t existing_entries,
                                       uint64_t update_root,
                                       uint32_t update_entries,
                                       uint32_t expected_entries,
                                       uint8_t initial_update);

/* Classify one retained, unbound table twin as an exact historical Segment-1
 * SetRootPageTable identity. A formerly bound aperture page is accepted only
 * when no live mapping overlaps the requested 16-KiB range and owner, page,
 * generation and desired hardware root all still agree. */
int agxw_page_table_historical_root_match(
    uint32_t segment_id, uint64_t segment_offset,
    uint8_t live_mapping_overlap, uint8_t shadow_in_use,
    uint8_t shadow_prepared, uint8_t backing_bound,
    uint64_t last_backing_page, uint64_t last_backing_generation,
    uint8_t owner_matches, uint64_t hardware_root,
    uint64_t desired_root);

/* Classify one VM slot for a root-scoped FLUSH_TLB.  Any identity/backend
 * inconsistency escalates the complete request to an all-ASID invalidation;
 * extra invalidation is safe, while a missed stale translation is not. */
int agxw_flush_tlb_slot_action(uint8_t slot_free,
                               uint8_t slot_live,
                               uint32_t slot_vm_id,
                               uint32_t expected_vm_id,
                               uint8_t backend_context_valid,
                               uint8_t process_filter,
                               uint8_t process_matches,
                               uint8_t root_owned,
                               uint64_t context_root,
                               uint64_t requested_root);

/* Deterministic page-table transaction fault point. Zero disables injection;
 * otherwise exactly the requested one-based preparation ordinal fails. This
 * tiny portable predicate is shared with the kernel path so host tests can
 * exhaust every kth-resource rollback boundary without WDK dependencies. */
int agxw_page_table_transaction_fault_hit(uint32_t fault_after,
                                          uint32_t prepare_ordinal);

/* Canonicalize the protection attached to an allocation-backed level-zero
 * UPDATE_PAGE_TABLE after the kernel wrapper has inspected every live context
 * belonging to the update's process.  The fixed zero anchor is intrinsically
 * non-USC.  Every other range loses USC only when at least one same-process
 * live window exists, the inventory is complete, and the whole update is
 * disjoint from all of those windows.  Missing/malformed/overlapping evidence
 * deliberately preserves the raw protection.
 *
 * Only AGXW_VAPROT_USC can be cleared.  Unknown and unrelated bits pass
 * through unchanged so their ordinary validators remain fail-closed. */
uint64_t agxw_update_protection_canonicalize(
    uint64_t raw_driver_protection,
    uint64_t update_base,
    uint64_t update_size,
    uint32_t same_process_live_window_count,
    uint8_t live_window_inventory_complete,
    uint8_t overlaps_live_usc_window,
    uint32_t *reason_out);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_PAGING_H */
