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

int agxw_dxgk_pte_address_to_bytes(uint64_t address_high52,
                                   uint64_t *address_bytes_out)
{
    if (address_bytes_out == NULL) {
        return -1;
    }
    *address_bytes_out = 0u;
    if (address_high52 > (UINT64_MAX >> 12)) {
        return -1;
    }
    *address_bytes_out = address_high52 << 12;
    return 0;
}

int agxw_root_page_table_address_validate(uint32_t segment_id,
                                          uint64_t segment_offset)
{
    uint64_t alignment;

    if (segment_id == 0u) {
        alignment = AGXW_WDDM_PAGE_SIZE;
    } else if (segment_id == AGXW_SEGMENT_APERTURE) {
        alignment = AGXW_PAGE_SIZE;
    } else {
        return -1;
    }
    if ((segment_id == 0u && segment_offset == 0u) ||
        segment_offset >= (UINT64_C(1) << 48) ||
        (segment_offset & (alignment - 1u)) != 0u) {
        return -1;
    }
    return 0;
}

uint32_t agxw_page_table_entry_count(uint32_t level)
{
    /* Must agree with the DXGK_PAGE_TABLE_LEVEL_DESC reported from
     * km/AppleAgxWddmCaps.c. Level 0 is the leaf. */
    switch (level) {
    case 0: /* UAT L3, 11 hardware index bits */
    case 1: /* UAT L2, 11 index bits */
        return 1u << AGXW_PT_INDEX_BITS;
    case 2: /* UAT L1, only 3 index bits are decoded at a 39-bit IAS */
        return 1u << AGXW_PT_ROOT_INDEX_BITS;
    default:
        return 0;
    }
}

int agxw_page_table_shadow_unmap_classify(uint32_t shadow_mdl_offset,
                                          uint64_t first_mdl_page,
                                          uint64_t number_of_pages)
{
    uint64_t shadow_start = shadow_mdl_offset;
    uint64_t shadow_end =
        shadow_start + (uint64_t)AGXW_PAGES_PER_UAT_PAGE;
    uint64_t unmap_end;

    if (number_of_pages == 0u ||
        number_of_pages > UINT64_MAX - first_mdl_page) {
        return AGXW_SHADOW_UNMAP_PARTIAL;
    }
    unmap_end = first_mdl_page + number_of_pages;
    if (first_mdl_page >= shadow_end || shadow_start >= unmap_end) {
        return AGXW_SHADOW_UNMAP_DISJOINT;
    }
    if (shadow_start >= first_mdl_page && shadow_end <= unmap_end) {
        return AGXW_SHADOW_UNMAP_CONTAINED;
    }
    return AGXW_SHADOW_UNMAP_PARTIAL;
}

int agxw_page_table_shadow_owner_action(uint64_t existing_owner,
                                        uint64_t requested_owner,
                                        uint8_t backing_present,
                                        uint32_t device_references,
                                        uint32_t vm_references)
{
    if (requested_owner == 0u || existing_owner == 0u ||
        existing_owner == requested_owner) {
        return AGXW_SHADOW_OWNER_REUSE;
    }
    if (backing_present != 0u || device_references != 0u ||
        vm_references != 0u) {
        /* Canonical PFNs are VidMm allocation identities, not adapter-global
         * identities. VidMm may recycle one for a new process while an older
         * device/UAT root retains its independent AGX hardware twin. Keep
         * both objects and require owner-qualified lookup. */
        return AGXW_SHADOW_OWNER_COEXIST;
    }
    return AGXW_SHADOW_OWNER_RECLAIM;
}

int agxw_page_table_root_update_action(uint64_t existing_root,
                                       uint32_t existing_entries,
                                       uint64_t update_root,
                                       uint32_t update_entries,
                                       uint32_t expected_entries,
                                       uint8_t initial_update)
{
    if (update_root == 0u || (update_root >> 48) != 0u ||
        (update_root & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        expected_entries == 0u || update_entries != expected_entries) {
        return AGXW_ROOT_UPDATE_REFUSE;
    }
    if (existing_root == 0u) {
        return existing_entries == 0u ? AGXW_ROOT_UPDATE_PUBLISH
                                      : AGXW_ROOT_UPDATE_REFUSE;
    }
    if ((existing_root >> 48) != 0u ||
        (existing_root & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        existing_entries != expected_entries) {
        return AGXW_ROOT_UPDATE_REFUSE;
    }
    if (existing_root == update_root)
        return AGXW_ROOT_UPDATE_PUBLISH;
    /* A different level-2 table becomes the desired root only at VidMm's
     * InitialUpdate boundary. Ordinary updates to the old root may continue
     * while SetRootPageTable migrates multiple contexts one at a time and
     * must not oscillate desired identity back from B to A. */
    return initial_update != 0u ? AGXW_ROOT_UPDATE_PUBLISH
                                : AGXW_ROOT_UPDATE_KEEP;
}

int agxw_page_table_historical_root_match(
    uint32_t segment_id, uint64_t segment_offset,
    uint8_t live_mapping_overlap, uint8_t shadow_in_use,
    uint8_t shadow_prepared, uint8_t backing_bound,
    uint64_t last_backing_page, uint64_t last_backing_generation,
    uint8_t owner_matches, uint64_t hardware_root,
    uint64_t desired_root)
{
    if (segment_id != AGXW_SEGMENT_APERTURE ||
        segment_offset >= (UINT64_C(1) << 48) ||
        (segment_offset & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        live_mapping_overlap != 0u || shadow_in_use == 0u ||
        shadow_prepared != 0u || backing_bound != 0u ||
        last_backing_generation == 0u || owner_matches == 0u ||
        hardware_root == 0u || hardware_root != desired_root ||
        (hardware_root & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (hardware_root >> 48) != 0u) {
        return 0;
    }
    return last_backing_page ==
           segment_offset / (uint64_t)AGXW_WDDM_PAGE_SIZE;
}

int agxw_flush_tlb_slot_action(uint8_t slot_free,
                               uint8_t slot_live,
                               uint32_t slot_vm_id,
                               uint32_t expected_vm_id,
                               uint8_t backend_context_valid,
                               uint8_t process_filter,
                               uint8_t process_matches,
                               uint8_t root_owned,
    uint64_t context_root,
    uint64_t requested_root)
{
    if (slot_free != 0u) {
        return slot_vm_id == 0u && backend_context_valid == 0u
                   ? AGXW_FLUSH_SLOT_SKIP
                   : AGXW_FLUSH_SLOT_FALLBACK_ALL;
    }
    if (slot_live == 0u || expected_vm_id == 0u ||
        slot_vm_id != expected_vm_id || backend_context_valid == 0u) {
        return AGXW_FLUSH_SLOT_FALLBACK_ALL;
    }
    if (requested_root == 0u || (requested_root >> 48) != 0u ||
        (requested_root & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        context_root == 0u || (context_root >> 48) != 0u ||
        (context_root & (AGXW_PAGE_SIZE - 1u)) != 0u) {
        return AGXW_FLUSH_SLOT_FALLBACK_ALL;
    }
    if (process_filter != 0u && process_matches == 0u) {
        return AGXW_FLUSH_SLOT_SKIP;
    }
    if (root_owned != 0u || context_root != requested_root) {
        return AGXW_FLUSH_SLOT_SKIP;
    }
    return AGXW_FLUSH_SLOT_TARGET;
}

int agxw_page_table_transaction_fault_hit(uint32_t fault_after,
                                          uint32_t prepare_ordinal)
{
    return fault_after != 0u && prepare_ordinal == fault_after ? 1 : 0;
}

uint64_t agxw_update_protection_canonicalize(
    uint64_t raw_driver_protection,
    uint64_t update_base,
    uint64_t update_size,
    uint32_t same_process_live_window_count,
    uint8_t live_window_inventory_complete,
    uint8_t overlaps_live_usc_window,
    uint32_t *reason_out)
{
    uint64_t update_end;
    uint32_t reason = AGXW_UPDATE_PROTECTION_CANONICAL_NONE;

    if (reason_out != NULL) {
        *reason_out = reason;
    }
    /* Keep this paging primitive self-contained: the paging host/sanitizer
     * target intentionally does not link the wider contract validator TU. */
    if ((raw_driver_protection & AGXW_VAPROT_USC) == 0u ||
        update_size == 0u ||
        (update_base & AGXW_PAGE_MASK) != 0u ||
        (update_size & AGXW_PAGE_MASK) != 0u ||
        update_base > UINT64_MAX - update_size) {
        return raw_driver_protection;
    }

    update_end = update_base + update_size;
    if (update_base >= AGXW_HONEYKRISP_ZERO_PAGE_BASE &&
        update_end <= AGXW_HONEYKRISP_ZERO_PAGE_BASE +
                          AGXW_HONEYKRISP_ZERO_PAGE_SPAN) {
        reason = AGXW_UPDATE_PROTECTION_CANONICAL_FIXED_ZERO;
    } else if (live_window_inventory_complete != 0u &&
               same_process_live_window_count != 0u &&
               overlaps_live_usc_window == 0u) {
        reason = AGXW_UPDATE_PROTECTION_CANONICAL_OUTSIDE_LIVE_USC;
    }

    if (reason_out != NULL) {
        *reason_out = reason;
    }
    return reason != AGXW_UPDATE_PROTECTION_CANONICAL_NONE
               ? raw_driver_protection & ~(uint64_t)AGXW_VAPROT_USC
               : raw_driver_protection;
}

int agxw_pte_prot_from_dxgk(const struct agxw_dxgk_pte *pte,
                            uint64_t driver_protection,
                            struct ntasi_agx_uat_prot *prot_out)
{
    bool read = true;
    bool write = true;

    if (pte == NULL || prot_out == NULL) {
        return -1;
    }
    if (!pte->valid) {
        return -1;
    }
    /* The driver reports ZeroInPteSupported=0 and only one physical adapter.
     * Accepting either field would reinterpret a mapping VidMm believes has
     * different hardware semantics. */
    if (pte->zero || pte->physical_adapter_index != 0u) {
        return -1;
    }
    if ((driver_protection & ~(uint64_t)AGXW_VAPROT_ALL) != 0) {
        return -1;
    }
    /* Segment zero is a system physical address. The WDK-facing wrapper
     * resolves aperture offsets through its live MDL/PFN ledger and
     * normalizes them to this same representation before entering the
     * portable encoder. Refusing every other segment here makes it impossible
     * to accidentally encode an unresolved VidMm segment offset as a bus
     * address. */
    if (pte->segment != 0u) {
        return -1;
    }
    /* We report LargePageSupported = 0, so VidMm must never set this. If it
     * does, our geometry assumptions are wrong and mapping anyway would map the
     * wrong amount of memory. */
    if (pte->large_page) {
        return -1;
    }

    /* AGX AP/UXN/PXN are one combined GPU/firmware permission matrix, not
     * conventional ARM AP and execute-never fields. Keep this derivation in
     * the shared UAT core used by AppleAgxGpu. CacheCoherent describes VidMm's
     * GPU mapping policy, but the proven user-UAT class always uses Asahi's
     * Shared/uncached AttrIndex 2 and non-shareable encoding. */
    if ((driver_protection & AGXW_VAPROT_WRITE_ONLY) != 0) {
        if (pte->read_only) {
            return -1;
        }
        read = false;
    } else if (pte->read_only) {
        write = false;
    }

    /* USC remains a WDDM range-contract signal. It must not contradict
     * NoExecute, but it does not select a different AGX permission word. */
    if ((driver_protection & AGXW_VAPROT_USC) != 0) {
        if (pte->no_execute) {
            return -1; /* the caller asked for both executable and not */
        }
    }

    return ntasi_agx_uat_user_protection(read, write, prot_out) ==
                   NTASI_AGX_UAT_OK
               ? 0
               : -1;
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
        for (i = 0; i < group_size; i++) {
            if (group[i].zero || group[i].physical_adapter_index != 0u ||
                group[i].large_page) {
                return -1;
            }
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
     * attributes. Windows system-memory allocations do not guarantee that;
     * ordinary allocations therefore use the explicit 64 KiB expansion path.
     */
    for (i = 1; i < group_size; i++) {
        struct ntasi_agx_uat_prot other;

        if (!group[i].valid) {
            return -1;
        }
        if (group[i].page_address !=
            group[0].page_address + (uint64_t)i * UINT64_C(4096)) {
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

    /* The WDK wrapper has already restored DXGK_PTE's twelve implicit zero
     * bits. The UAT OFFSET field requires the stricter 16 KiB alignment. */
    paddr = group[0].page_address;
    if ((paddr & UINT64_C(0xfff)) != 0u) {
        return -1;
    }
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

int agxw_paging_dma_twin_leaf_span_validate(
    const struct agxw_dxgk_pte *entries,
    uint32_t entry_count, uint32_t start_index,
    uint64_t first_pte_virtual_address,
    uint64_t twin_physical_address,
    uint64_t physical_address_limit)
{
    struct agxw_dxgk_pte substituted[AGXW_PTE_GROUP_COALESCE_4K];
    uint64_t encoded;
    uint64_t span;
    uint32_t group_index;
    uint32_t index;

    if (entries == NULL ||
        (entry_count != AGXW_PTE_GROUP_COALESCE_4K &&
         entry_count != AGXW_WDDM_LARGE_PAGE_SIZE /
                            AGXW_WDDM_PAGE_SIZE) ||
        physical_address_limit == 0u) {
        return -1;
    }
    span = (uint64_t)entry_count * AGXW_WDDM_PAGE_SIZE;
    if ((start_index % entry_count) != 0u ||
        (first_pte_virtual_address & (span - 1u)) != 0u ||
        ((first_pte_virtual_address >> 12) &
         ((AGXW_PAGING_MAX_STAGED_ENTRIES *
           AGXW_PTE_GROUP_COALESCE_4K) - 1u)) != start_index ||
        (twin_physical_address &
         (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        twin_physical_address >= physical_address_limit ||
        AGXW_WDDM_LARGE_PAGE_SIZE >
            physical_address_limit - twin_physical_address) {
        return -1;
    }

    for (index = 0u; index < entry_count; index++) {
        const struct agxw_dxgk_pte *pte = &entries[index];

        if (!pte->valid || pte->zero || pte->large_page ||
            pte->segment != 0u || pte->physical_adapter_index != 0u ||
            pte->page_table_page_size != 0u ||
            (pte->page_address & (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
            pte->page_address == 0u ||
            pte->page_address >= physical_address_limit ||
            AGXW_WDDM_PAGE_SIZE >
                physical_address_limit - pte->page_address) {
            return -1;
        }
    }

    /* The four-entry form observed during the failed .835 boot already names
     * one exact native page. Prove that fact before replacing its identity
     * with the isolated twin; this exception must never become a general
     * shadow for discontiguous Windows pages. */
    if (entry_count == AGXW_PTE_GROUP_COALESCE_4K &&
        agxw_pte_group_coalesce(
            entries, AGXW_PTE_GROUP_COALESCE_4K, 0u, &encoded) != 0) {
        return -1;
    }

    for (index = 0u; index < entry_count;
         index += AGXW_PTE_GROUP_COALESCE_4K) {
        for (group_index = 0u;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            substituted[group_index] = entries[index + group_index];
            substituted[group_index].page_address =
                twin_physical_address +
                (uint64_t)(index + group_index) * AGXW_WDDM_PAGE_SIZE;
            substituted[group_index].segment = 0u;
        }
        if (agxw_pte_group_coalesce(
                substituted, AGXW_PTE_GROUP_COALESCE_4K,
                0u, &encoded) != 0) {
            return -1;
        }
    }
    return 0;
}

int agxw_pte_expand_64k(const struct agxw_dxgk_pte *pte,
                        uint64_t driver_protection,
                        uint64_t out_ptes[AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE])
{
    struct agxw_dxgk_pte native;
    uint32_t index;

    if (pte == NULL || out_ptes == NULL) {
        return -1;
    }
    for (index = 0u; index < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE; index++) {
        out_ptes[index] = 0u;
    }
    if (pte->valid &&
        (pte->page_address & AGXW_WDDM_LARGE_PAGE_MASK) != 0u) {
        return -1;
    }

    native = *pte;
    for (index = 0u; index < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE; index++) {
        if (native.valid) {
            native.page_address =
                pte->page_address + (uint64_t)index * AGXW_PAGE_SIZE;
        }
        if (agxw_pte_group_coalesce(
                &native, AGXW_PTE_GROUP_NATIVE_16K,
                driver_protection, &out_ptes[index]) != 0) {
            return -1;
        }
    }
    return 0;
}

int agxw_table_pte_from_dxgk(const struct agxw_dxgk_pte *pte,
                             uint32_t page_table_level,
                             uint64_t driver_protection,
                             uint64_t *pte_out)
{
    uint64_t address;

    if (pte == NULL || pte_out == NULL || page_table_level == 0u ||
        page_table_level >= AGXW_PAGE_TABLE_LEVELS ||
        driver_protection != 0u) {
        return -1;
    }
    if (!pte->valid) {
        if (pte->zero || pte->large_page ||
            pte->physical_adapter_index != 0u) {
            return -1;
        }
        *pte_out = 0;
        return 0;
    }
    if (pte->zero || pte->large_page ||
        pte->segment != 0u ||
        pte->physical_adapter_index != 0u ||
        pte->page_table_page_size > 1u ||
        (page_table_level != 1u && pte->page_table_page_size != 0u)) {
        return -1;
    }
    address = pte->page_address;
    if ((address & (uint64_t)AGXW_PAGE_MASK) != 0u ||
        (address >> 48) != 0u) {
        return -1;
    }

    /* agx_uat's mutable walker emits this exact descriptor for its L1/L2
     * pointers. AF and leaf permission fields intentionally stay clear. */
    *pte_out = address | NTASI_AGX_UAT_PTE_TYPE |
               NTASI_AGX_UAT_PTE_VALID;
    return 0;
}

int agxw_update_page_table_span(uint32_t page_table_level,
                                uint32_t start_index, uint32_t count,
                                uint32_t group_size,
                                uint8_t allow_partial_leaf_groups,
                                uint32_t *destination_index_out,
                                uint32_t *output_count_out)
{
    uint32_t entries;
    uint64_t end;
    uint64_t destination_index;
    uint64_t output_count;

    if (destination_index_out != NULL) {
        *destination_index_out = 0u;
    }
    if (output_count_out != NULL) {
        *output_count_out = 0u;
    }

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

    /* Coalescing only applies to the leaf level; upper levels remain one-to-one
     * table pointers. Keep native grouping accepted by the portable helper,
     * although the WDK wrapper uses fixed 4 KiB logical leaf entries. */
    if (page_table_level != 0 && group_size != AGXW_PTE_GROUP_NATIVE_16K) {
        return -1;
    }

    /* Range check in 64-bit so a huge count cannot wrap into looking valid. */
    end = (uint64_t)start_index + (uint64_t)count;
    if (page_table_level == 0 &&
        group_size != AGXW_PTE_GROUP_NATIVE_16K) {
        if (end > (uint64_t)entries * group_size) {
            return -1;
        }
        /* A live partial group would tear one 16 KiB UAT mapping. The sole
         * exception is a caller-proved first-time repeated-invalid clear;
         * rounding that span out cannot destroy a pre-existing mapping. */
        if (!allow_partial_leaf_groups &&
            ((start_index % group_size) != 0 ||
             (count % group_size) != 0)) {
            return -1;
        }
        destination_index = start_index / group_size;
        output_count =
            (end + (uint64_t)group_size - 1u) / group_size -
            destination_index;
    } else if (end > (uint64_t)entries) {
        return -1;
    } else {
        destination_index = start_index;
        output_count = count;
    }
    if (output_count == 0u || destination_index > UINT32_MAX ||
        output_count > UINT32_MAX) {
        return -1;
    }
    if (destination_index_out != NULL) {
        *destination_index_out = (uint32_t)destination_index;
    }
    if (output_count_out != NULL) {
        *output_count_out = (uint32_t)output_count;
    }
    return 0;
}

int agxw_update_page_table_validate(uint32_t page_table_level,
                                    uint32_t start_index, uint32_t count,
                                    uint32_t group_size)
{
    return agxw_update_page_table_span(
        page_table_level, start_index, count, group_size, 0u, NULL, NULL);
}

int agxw_update_page_table_span_64k(uint32_t start_index, uint32_t count,
                                    uint32_t *destination_index_out,
                                    uint32_t *output_count_out)
{
    const uint32_t native_entries = agxw_page_table_entry_count(0u);
    const uint32_t expansion = AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
    uint64_t end;
    uint64_t destination;
    uint64_t output_count;

    if (destination_index_out != NULL) {
        *destination_index_out = 0u;
    }
    if (output_count_out != NULL) {
        *output_count_out = 0u;
    }
    if (count == 0u || native_entries == 0u ||
        native_entries % expansion != 0u) {
        return -1;
    }
    end = (uint64_t)start_index + (uint64_t)count;
    if (end > (uint64_t)native_entries / expansion) {
        return -1;
    }
    destination = (uint64_t)start_index * expansion;
    output_count = (uint64_t)count * expansion;
    if (destination > UINT32_MAX || output_count == 0u ||
        output_count > UINT32_MAX) {
        return -1;
    }
    if (destination_index_out != NULL) {
        *destination_index_out = (uint32_t)destination;
    }
    if (output_count_out != NULL) {
        *output_count_out = (uint32_t)output_count;
    }
    return 0;
}

int agxw_leaf_update_va_validate(uint64_t first_pte_virtual_address,
                                 uint32_t count,
                                 uint64_t logical_page_size,
                                 uint8_t partial_initial_clear)
{
    uint64_t alignment;
    uint64_t length;

    if (logical_page_size != AGXW_WDDM_PAGE_SIZE &&
        logical_page_size != AGXW_WDDM_LARGE_PAGE_SIZE) {
        return -1;
    }
    if (partial_initial_clear && logical_page_size != AGXW_WDDM_PAGE_SIZE) {
        return -1;
    }
    alignment = partial_initial_clear ? AGXW_WDDM_PAGE_SIZE
                                      : logical_page_size > AGXW_PAGE_SIZE
                                            ? logical_page_size
                                            : AGXW_PAGE_SIZE;
    if (count == 0u ||
        (first_pte_virtual_address & (alignment - 1u)) != 0u) {
        return -1;
    }
    if ((uint64_t)count > UINT64_MAX / logical_page_size) {
        return -1;
    }
    length = (uint64_t)count * logical_page_size;
    if (length > UINT64_MAX - first_pte_virtual_address) {
        return -1;
    }

    /* No VA from this proved clear is encoded into a UAT descriptor. VidMm's
     * paging-process scratch range is therefore intentionally not constrained
     * by the user GPU VA width in this one case. */
    if (!partial_initial_clear &&
        (first_pte_virtual_address >= (UINT64_C(1) << AGXW_VA_BITS) ||
         length > (UINT64_C(1) << AGXW_VA_BITS) -
                      first_pte_virtual_address)) {
        return -1;
    }
    return 0;
}

int agxw_initial_table_leaf_span(uint32_t page_table_level,
                                 uint32_t start_index, uint32_t count,
                                 uint8_t initial_update, uint8_t repeat,
                                 uint8_t allocationless, uint8_t pte_valid,
                                 uint32_t *destination_index_out,
                                 uint32_t *output_count_out)
{
    uint64_t logical_entries =
        (uint64_t)agxw_page_table_entry_count(0u) *
        (uint64_t)AGXW_PTE_GROUP_COALESCE_4K;

    if (destination_index_out != NULL) {
        *destination_index_out = 0u;
    }
    if (output_count_out != NULL) {
        *output_count_out = 0u;
    }

    /* Windows 26200 emits this exact shape while constructing the paging
     * process: one valid logical PTE at the beginning of a 16 KiB group. The
     * page belongs to VidMm's page-table allocator rather than a KMD resource,
     * hence hAllocation is intentionally NULL. */
    if (page_table_level != 0u || count != 1u || initial_update == 0u ||
        repeat != 0u || allocationless == 0u || pte_valid == 0u ||
        (start_index % AGXW_PTE_GROUP_COALESCE_4K) != 0u ||
        (uint64_t)start_index >= logical_entries) {
        return -1;
    }

    if (destination_index_out != NULL) {
        *destination_index_out =
            start_index / AGXW_PTE_GROUP_COALESCE_4K;
    }
    if (output_count_out != NULL) {
        *output_count_out = 1u;
    }
    return 0;
}
