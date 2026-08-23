/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * ISP IOMMU contract.  See AppleIspIovaCore.h for the six-window decode and
 * for the adopt-do-not-replace rule.
 */

#include "AppleIspIovaCore.h"

/*
 * Order is ADT `reg` order, which is also `instance` record order.  The two
 * are paired positionally; that pairing is what lets us name each window.
 */
const struct ntasi_isp_dart_window
    ntasi_isp_dart_windows[NTASI_ISP_DART_WINDOW_COUNT] = {
        { 0x3860e8000ull, NTASI_ISP_DART_WINDOW_SIZE, 0u,
          NTASI_ISP_DART_WINDOW_DART, "DARTLLT", "isp_dart0", true },
        { 0x3860f4000ull, NTASI_ISP_DART_WINDOW_SIZE, 1u,
          NTASI_ISP_DART_WINDOW_DART, "DARTBULK", "isp_dart1", true },
        { 0x3860fc000ull, NTASI_ISP_DART_WINDOW_SIZE, 2u,
          NTASI_ISP_DART_WINDOW_DART, "DARTRT", "isp_dart2", true },
        { 0x3860f0000ull, NTASI_ISP_DART_WINDOW_SIZE, 1u,
          NTASI_ISP_DART_WINDOW_SMMU, "SMMUBULK", NULL, false },
        { 0x3860f8000ull, NTASI_ISP_DART_WINDOW_SIZE, 2u,
          NTASI_ISP_DART_WINDOW_SMMU, "SMMURT", NULL, false },
        { 0x3860ec000ull, NTASI_ISP_DART_WINDOW_SIZE, 0u,
          NTASI_ISP_DART_WINDOW_DAPF, "APF", NULL, false },
};

const struct ntasi_isp_firmware_segment
    ntasi_isp_firmware_segments[NTASI_ISP_FIRMWARE_SEGMENT_COUNT] = {
        { NTASI_ISP_FW_TEXT_IOVA, NTASI_ISP_FW_TEXT_PHYS, NTASI_ISP_FW_TEXT_SIZE,
          "__TEXT" },
        { NTASI_ISP_FW_DATA_IOVA, NTASI_ISP_FW_DATA_PHYS, NTASI_ISP_FW_DATA_SIZE,
          "__DATA" },
};

uint32_t ntasi_isp_dart_tcr_offset(uint32_t sid)
{
    return NTASI_ISP_DART_TCR_BASE_OFFSET + sid * NTASI_ISP_DART_TCR_STRIDE;
}

uint32_t ntasi_isp_dart_ttbr_offset(uint32_t sid, uint32_t index)
{
    /*
     * T8110 has one TTBR per stream (ttbr_count == 1), so `index` exists only
     * to make an accidental multi-TTBR assumption loud rather than silent.
     */
    return NTASI_ISP_DART_TTBR_BASE_OFFSET +
           (sid + index * NTASI_ISP_DART_SID_COUNT) * NTASI_ISP_DART_TTBR_STRIDE;
}

uint32_t ntasi_isp_dart_tlb_flush_command(uint32_t sid)
{
    return NTASI_ISP_DART_TLB_COMMAND_FLUSH | (sid & 0xffu);
}

bool ntasi_isp_dart_ttbr_encode(uint64_t l1_physical, uint32_t *encoded)
{
    uint64_t page;

    if (encoded == NULL)
        return false;
    if ((l1_physical & ((1ull << NTASI_ISP_DART_PAGE_SHIFT) - 1ull)) != 0u)
        return false;

    /*
     * TTBR = VALID | ((paddr >> ttbr_shift) << ttbr_addr_field_shift), with
     * ttbr_shift 14 and ttbr_addr_field_shift 2 on T8110.  See the header for
     * why the shift is 14 and not 12 -- an earlier revision of this file had
     * 12, which cannot represent any address in this machine's DRAM at all.
     *
     * Reject rather than truncate an address that does not fit: a truncated
     * TTBR points the walker at somebody else's memory.
     */
    page = l1_physical >> NTASI_ISP_DART_PAGE_SHIFT;
    if (page > (uint64_t)(NTASI_ISP_DART_TTBR_ADDRESS_MASK >> 2))
        return false;

    *encoded = (uint32_t)((page << 2) & NTASI_ISP_DART_TTBR_ADDRESS_MASK) |
               NTASI_ISP_DART_TTBR_VALID;
    return true;
}

bool ntasi_isp_dart_ttbr_decode(uint32_t encoded, uint64_t *l1_physical)
{
    if (l1_physical == NULL)
        return false;
    if ((encoded & NTASI_ISP_DART_TTBR_VALID) == 0u)
        return false;

    *l1_physical = ((uint64_t)(encoded & NTASI_ISP_DART_TTBR_ADDRESS_MASK) >> 2)
                   << NTASI_ISP_DART_PAGE_SHIFT;
    return true;
}

bool ntasi_isp_dart_table_descriptor_encode(uint64_t table_physical,
                                            uint64_t *descriptor)
{
    uint64_t pte = 0;

    if (descriptor == NULL)
        return false;

    /*
     * An L1 entry points at an L2 table using the SAME offset field as a leaf
     * PTE, but carrying ONLY the valid bit -- m1n1 src/dart.c:512-514 builds it
     * as `FIELD_PREP(offset_mask, tbl >> 14) | DART_PTE_VALID`, deliberately
     * without params->pte_flags, whereas the leaf at :535-537 does include
     * them.  Copying the leaf flags into a table descriptor writes the subpage
     * start/end fields into a pointer, and the walker then follows a corrupted
     * address.
     */
    if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, table_physical, 0u,
                              &pte) != NTASI_DART_OK)
        return false;

    *descriptor = (pte & ntasi_dart_params_t8110.offset_mask) |
                  NTASI_ISP_DART_PTE_VALID;
    return true;
}

bool ntasi_isp_dart_table_descriptor_decode(uint64_t descriptor,
                                            uint64_t *table_physical)
{
    if (table_physical == NULL)
        return false;
    if ((descriptor & NTASI_ISP_DART_PTE_VALID) == 0u)
        return false;

    return ntasi_dart_pte_decode(&ntasi_dart_params_t8110, descriptor,
                                 table_physical) == NTASI_DART_OK;
}

uint32_t ntasi_isp_dart_l1_index(uint64_t iova)
{
    return (uint32_t)(iova / NTASI_ISP_DART_L2_WINDOW);
}

uint32_t ntasi_isp_dart_l2_index(uint64_t iova)
{
    return (uint32_t)((iova % NTASI_ISP_DART_L2_WINDOW) >>
                      NTASI_ISP_DART_PAGE_SHIFT);
}

bool ntasi_isp_iova_expected_firmware_mapping(uint64_t iova, uint64_t *physical)
{
    uint32_t i;

    if (physical == NULL)
        return false;

    for (i = 0; i < NTASI_ISP_FIRMWARE_SEGMENT_COUNT; i++) {
        const struct ntasi_isp_firmware_segment *seg =
            &ntasi_isp_firmware_segments[i];

        if (iova >= seg->iova && iova - seg->iova < seg->size) {
            *physical = seg->physical + (iova - seg->iova);
            return true;
        }
    }

    return false;
}

uint64_t ntasi_isp_iova_round_up(uint64_t size)
{
    const uint64_t page = 1ull << NTASI_ISP_DART_PAGE_SHIFT;
    uint64_t rounded;

    if (size == 0u)
        return 0u;
    if (size > UINT64_MAX - (page - 1ull))
        return 0u;

    rounded = (size + page - 1ull) & ~(page - 1ull);
    return rounded;
}

int ntasi_isp_iova_init(struct ntasi_isp_iova_allocator *alloc, uint64_t heap_top,
                        uint64_t vm_size)
{
    uint64_t base;
    uint32_t i;

    if (alloc == NULL)
        return NTASI_ISP_IOVA_ERR_ARGUMENT;

    for (i = 0; i < NTASI_ISP_IOVA_MAX_NODES; i++) {
        alloc->nodes[i].start = 0u;
        alloc->nodes[i].size = 0u;
        alloc->nodes[i].used = false;
    }
    alloc->node_count = 0u;
    alloc->base = 0u;
    alloc->limit = 0u;

    if (vm_size == 0u)
        return NTASI_ISP_IOVA_ERR_ARGUMENT;

    base = ntasi_isp_iova_round_up(heap_top);
    if (heap_top != 0u && base == 0u)
        return NTASI_ISP_IOVA_ERR_RANGE;
    if (base >= vm_size)
        return NTASI_ISP_IOVA_ERR_RANGE;

    alloc->base = base;
    /*
     * Clamped to vm_size, unlike the reference's heap_top + vm_size.  The DAPF
     * only permits the 0xa0000000 window; handing out an IOVA above it produces
     * a translation fault at DMA time, which is a very expensive way to learn
     * about an off-by-a-heap arithmetic slip.
     */
    alloc->limit = vm_size;

    alloc->nodes[0].start = base;
    alloc->nodes[0].size = vm_size - base;
    alloc->nodes[0].used = false;
    alloc->node_count = 1u;

    return NTASI_ISP_IOVA_OK;
}

static int isp_iova_insert(struct ntasi_isp_iova_allocator *alloc, uint32_t at)
{
    uint32_t i;

    if (alloc->node_count >= NTASI_ISP_IOVA_MAX_NODES)
        return NTASI_ISP_IOVA_ERR_CAPACITY;

    for (i = alloc->node_count; i > at; i--)
        alloc->nodes[i] = alloc->nodes[i - 1u];

    alloc->node_count++;
    return NTASI_ISP_IOVA_OK;
}

static void isp_iova_remove(struct ntasi_isp_iova_allocator *alloc, uint32_t at)
{
    uint32_t i;

    for (i = at; i + 1u < alloc->node_count; i++)
        alloc->nodes[i] = alloc->nodes[i + 1u];

    alloc->node_count--;
    alloc->nodes[alloc->node_count].start = 0u;
    alloc->nodes[alloc->node_count].size = 0u;
    alloc->nodes[alloc->node_count].used = false;
}

int ntasi_isp_iova_alloc(struct ntasi_isp_iova_allocator *alloc, uint64_t size,
                         uint64_t *iova)
{
    uint64_t want;
    uint32_t i;

    if (alloc == NULL || iova == NULL || alloc->node_count == 0u)
        return NTASI_ISP_IOVA_ERR_ARGUMENT;

    want = ntasi_isp_iova_round_up(size);
    if (want == 0u)
        return NTASI_ISP_IOVA_ERR_ARGUMENT;

    /* Bottom-up first fit, matching drm_mm_insert_node_generic's default. */
    for (i = 0; i < alloc->node_count; i++) {
        struct ntasi_isp_iova_node *node = &alloc->nodes[i];

        if (node->used || node->size < want)
            continue;

        if (node->size == want) {
            node->used = true;
            *iova = node->start;
            return NTASI_ISP_IOVA_OK;
        }

        if (isp_iova_insert(alloc, i + 1u) != NTASI_ISP_IOVA_OK)
            return NTASI_ISP_IOVA_ERR_CAPACITY;

        /* node may have been shifted by the insert; re-derive it. */
        node = &alloc->nodes[i];
        alloc->nodes[i + 1u].start = node->start + want;
        alloc->nodes[i + 1u].size = node->size - want;
        alloc->nodes[i + 1u].used = false;
        node->size = want;
        node->used = true;
        *iova = node->start;
        return NTASI_ISP_IOVA_OK;
    }

    return NTASI_ISP_IOVA_ERR_EXHAUSTED;
}

int ntasi_isp_iova_free(struct ntasi_isp_iova_allocator *alloc, uint64_t iova)
{
    uint32_t i;

    if (alloc == NULL)
        return NTASI_ISP_IOVA_ERR_ARGUMENT;

    for (i = 0; i < alloc->node_count; i++) {
        if (!alloc->nodes[i].used || alloc->nodes[i].start != iova)
            continue;

        alloc->nodes[i].used = false;

        /* Coalesce forward, then backward, so the free list cannot fragment
         * permanently across a start/stop cycle. */
        if (i + 1u < alloc->node_count && !alloc->nodes[i + 1u].used) {
            alloc->nodes[i].size += alloc->nodes[i + 1u].size;
            isp_iova_remove(alloc, i + 1u);
        }
        if (i > 0u && !alloc->nodes[i - 1u].used) {
            alloc->nodes[i - 1u].size += alloc->nodes[i].size;
            isp_iova_remove(alloc, i);
        }

        return NTASI_ISP_IOVA_OK;
    }

    return NTASI_ISP_IOVA_ERR_NOT_FOUND;
}

uint64_t ntasi_isp_iova_available(const struct ntasi_isp_iova_allocator *alloc)
{
    uint64_t total = 0u;
    uint32_t i;

    if (alloc == NULL)
        return 0u;

    for (i = 0; i < alloc->node_count; i++)
        if (!alloc->nodes[i].used)
            total += alloc->nodes[i].size;

    return total;
}
