/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleIspIovaCore.
 *
 * Three things here are worth more than the rest put together:
 *
 *  1. The six-window decode.  Asahi models three IOMMU devices; the live J414s
 *     ADT has one node with six windows.  If that table is wrong the driver
 *     programs TTBR into an SMMU shadow or the address filter and the ISP DMAs
 *     into nothing.  The table is pinned exactly, including which windows are
 *     translation instances and which are deliberately never touched.
 *
 *  2. The inherited firmware mapping.  ntasi_isp_iova_expected_firmware_mapping()
 *     is the oracle for the single cheapest measurement on this device: walk the
 *     page table iBoot left behind and check IOVA 0 still resolves to
 *     0x100009FC000.  A wrong expectation turns a passing machine into a
 *     "carveout destroyed" false alarm, or worse, the reverse.
 *
 *  3. The allocator's upper clamp.  The reference driver's aperture runs past
 *     apple,dart-vm-size; ours does not.  That difference is deliberate and is
 *     asserted, not merely commented.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleIspIovaCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

/* -- the six windows ----------------------------------------------------- */

static void test_window_table_matches_the_live_adt(void)
{
    static const uint64_t expect_base[NTASI_ISP_DART_WINDOW_COUNT] = {
        0x3860e8000ull, 0x3860f4000ull, 0x3860fc000ull,
        0x3860f0000ull, 0x3860f8000ull, 0x3860ec000ull,
    };
    static const char *const expect_name[NTASI_ISP_DART_WINDOW_COUNT] = {
        "DARTLLT", "DARTBULK", "DARTRT", "SMMUBULK", "SMMURT", "APF",
    };
    uint32_t i;

    check(NTASI_ISP_DART_WINDOW_COUNT == 6u);

    for (i = 0; i < NTASI_ISP_DART_WINDOW_COUNT; i++) {
        const struct ntasi_isp_dart_window *w = &ntasi_isp_dart_windows[i];

        check(w->base == expect_base[i]);
        check(w->size == NTASI_ISP_DART_WINDOW_SIZE);
        check(w->adt_name != NULL && strcmp(w->adt_name, expect_name[i]) == 0);
        /* Every window is one 16 KiB page and page-aligned. */
        check((w->base & (NTASI_ISP_DART_WINDOW_SIZE - 1u)) == 0u);
    }
}

static void test_only_the_three_darts_are_translation_instances(void)
{
    uint32_t translation = 0;
    uint32_t i;

    for (i = 0; i < NTASI_ISP_DART_WINDOW_COUNT; i++) {
        const struct ntasi_isp_dart_window *w = &ntasi_isp_dart_windows[i];

        /*
         * The rule the driver relies on: `translation` is true if and only if
         * the window is a DART.  An SMMU shadow or the DAPF must never be
         * handed a TTBR write.
         */
        check(w->translation == (w->kind == NTASI_ISP_DART_WINDOW_DART));
        if (w->translation)
            translation++;
    }

    check(translation == NTASI_ISP_DART_TRANSLATION_COUNT);
    check(NTASI_ISP_DART_TRANSLATION_COUNT == 3u);
}

static void test_dart_windows_pair_with_asahis_three_devices(void)
{
    /*
     * The three translation instances are exactly Asahi's isp_dart0/1/2, in
     * instance-index order.  This is the assertion that says "one node, six
     * windows" and "three DARTs kept in sync" describe the same silicon.
     */
    static const char *const expect_linux[NTASI_ISP_DART_TRANSLATION_COUNT] = {
        "isp_dart0", "isp_dart1", "isp_dart2",
    };
    uint32_t i;
    uint32_t seen = 0;

    for (i = 0; i < NTASI_ISP_DART_WINDOW_COUNT; i++) {
        const struct ntasi_isp_dart_window *w = &ntasi_isp_dart_windows[i];

        if (!w->translation) {
            /* Nothing Asahi models is outside the three DARTs. */
            check(w->linux_name == NULL);
            continue;
        }

        check(w->instance_index == seen);
        check(w->linux_name != NULL &&
              strcmp(w->linux_name, expect_linux[seen]) == 0);
        seen++;
    }

    check(seen == NTASI_ISP_DART_TRANSLATION_COUNT);
}

static void test_windows_are_distinct_and_do_not_overlap(void)
{
    uint32_t i;
    uint32_t j;

    for (i = 0; i < NTASI_ISP_DART_WINDOW_COUNT; i++) {
        for (j = i + 1u; j < NTASI_ISP_DART_WINDOW_COUNT; j++) {
            const struct ntasi_isp_dart_window *a = &ntasi_isp_dart_windows[i];
            const struct ntasi_isp_dart_window *b = &ntasi_isp_dart_windows[j];

            check(a->base != b->base);
            check(a->base + a->size <= b->base || b->base + b->size <= a->base);
            check(strcmp(a->adt_name, b->adt_name) != 0);
        }
    }
}

/* -- register offsets ---------------------------------------------------- */

static void test_register_offsets(void)
{
    uint32_t sid;

    /* The ISP is stream 0, not the wireless SID 1. */
    check(NTASI_ISP_DART_SID == 0u);

    check(ntasi_isp_dart_tcr_offset(0) == 0x1000u);
    check(ntasi_isp_dart_ttbr_offset(0, 0) == 0x1400u);

    for (sid = 0; sid < NTASI_ISP_DART_SID_COUNT; sid++) {
        check(ntasi_isp_dart_tcr_offset(sid) == 0x1000u + sid * 4u);
        check(ntasi_isp_dart_ttbr_offset(sid, 0) == 0x1400u + sid * 4u);
        /* Every offset stays inside the one-page window. */
        check(ntasi_isp_dart_tcr_offset(sid) < NTASI_ISP_DART_WINDOW_SIZE);
        check(ntasi_isp_dart_ttbr_offset(sid, 0) < NTASI_ISP_DART_WINDOW_SIZE);
    }

    /*
     * T8110 has one TTBR per stream.  `index` exists only so a stray
     * multi-TTBR assumption produces a visibly different offset rather than
     * silently aliasing stream 0.
     */
    check(ntasi_isp_dart_ttbr_offset(0, 1) == 0x1400u + 16u * 4u);
    check(ntasi_isp_dart_ttbr_offset(0, 1) != ntasi_isp_dart_ttbr_offset(0, 0));

    check(ntasi_isp_dart_tlb_flush_command(0) == 0x0100u);
    check(ntasi_isp_dart_tlb_flush_command(1) == 0x0101u);
    check(ntasi_isp_dart_tlb_flush_command(15) == 0x010fu);
    /* The stream index is one byte; nothing above it may leak into the word. */
    check(ntasi_isp_dart_tlb_flush_command(0xffffff00u) == 0x0100u);

    /* Silicon parameters the ADT publishes. */
    check(NTASI_ISP_DART_PAGE_SHIFT == 14u);
    check((1u << NTASI_ISP_DART_PAGE_SHIFT) == NTASI_ISP_DART_PAGE_SIZE);
    check(NTASI_ISP_DART_PA_WIDTH == 42u);
    check(NTASI_ISP_DART_SID_COUNT == 16u);
}

/* -- TTBR encode / decode ------------------------------------------------ */

static void test_ttbr_encode_decode(void)
{
    uint32_t encoded = 0;
    uint64_t decoded = 0;
    uint64_t addr;

    /* A plausible 16 KiB-aligned L1 table. */
    check(ntasi_isp_dart_ttbr_encode(0x8000c000ull, &encoded));
    check((encoded & NTASI_ISP_DART_TTBR_VALID) != 0u);
    check(ntasi_isp_dart_ttbr_decode(encoded, &decoded));
    check(decoded == 0x8000c000ull);

    /* Round trip across the whole representable range, at page granularity. */
    for (addr = 0; addr < 0x400000ull; addr += NTASI_ISP_DART_PAGE_SIZE) {
        check(ntasi_isp_dart_ttbr_encode(addr, &encoded));
        check(ntasi_isp_dart_ttbr_decode(encoded, &decoded));
        check(decoded == addr);
    }

    /*
     * THE REGRESSION THIS FILE EXISTS FOR.
     *
     * This machine's DRAM starts at 0x10000000000 == 1 << 40, so every real L1
     * table lives at or above it.  An earlier revision of AppleIspIovaCore.c
     * used the T8020 shift of 12, whose 28-bit address field tops out at
     * exactly 1 << 40 -- it would have REJECTED every physical address that can
     * actually occur here, and the adopt-the-inherited-table path would have
     * failed 100% of the time with a "range" error nobody could explain.
     *
     * Pin the exact bit pattern, not just the round trip: with shift 14 and
     * field shift 2, 0x10000000000 encodes as ((1 << 40) >> 14) << 2 | 1.
     */
    check(ntasi_isp_dart_ttbr_encode(0x10000000000ull, &encoded));
    check(encoded == (uint32_t)(((0x10000000000ull >> 14) << 2) | 1ull));
    check(ntasi_isp_dart_ttbr_decode(encoded, &decoded));
    check(decoded == 0x10000000000ull);

    /* A plausible L1 in the middle of this machine's 16 GB of DRAM. */
    check(ntasi_isp_dart_ttbr_encode(0x10123454000ull, &encoded));
    check(ntasi_isp_dart_ttbr_decode(encoded, &decoded));
    check(decoded == 0x10123454000ull);

    check(NTASI_ISP_DART_TTBR_SHIFT == 14u);
    check(NTASI_ISP_DART_TTBR_ADDR_FIELD_SHIFT == 2u);

    /* Misaligned is refused rather than truncated. */
    check(!ntasi_isp_dart_ttbr_encode(0x8000c001ull, &encoded));
    check(!ntasi_isp_dart_ttbr_encode(0x1000ull, &encoded));

    /*
     * Too large is refused too.  The field holds paddr >> 14 in bits [29:2],
     * i.e. 28 bits, so the representable span is 2^42 -- which is exactly the
     * pa_width dart-isp0 publishes.  Anything at or above it must not be
     * silently masked: a truncated TTBR points the walker at somebody else's
     * memory.
     */
    check(ntasi_isp_dart_ttbr_encode((1ull << 42) - NTASI_ISP_DART_PAGE_SIZE,
                                     &encoded));
    check(!ntasi_isp_dart_ttbr_encode(1ull << 42, &encoded));

    /* The whole of this machine's DRAM is representable. */
    check(ntasi_isp_dart_ttbr_encode(NTASI_ISP_DRAM_BASE, &encoded));
    check(ntasi_isp_dart_ttbr_encode(NTASI_ISP_DRAM_BASE + 0x400000000ull -
                                         NTASI_ISP_DART_PAGE_SIZE,
                                     &encoded));

    /* NULL is a caller bug, not a crash. */
    check(!ntasi_isp_dart_ttbr_encode(0x8000c000ull, NULL));
    check(!ntasi_isp_dart_ttbr_decode(encoded, NULL));

    /* An invalid TTBR decodes to nothing, whatever address bits it carries. */
    check(!ntasi_isp_dart_ttbr_decode(0u, &decoded));
    check(!ntasi_isp_dart_ttbr_decode(NTASI_ISP_DART_TTBR_ADDRESS_MASK, &decoded));
}

static void test_table_descriptor_codec(void)
{
    uint64_t descriptor = 0;
    uint64_t back = 0;
    uint64_t leaf = 0;

    /*
     * A table descriptor carries the offset field and ONLY the valid bit.  The
     * leaf PTE for the same address additionally carries params->pte_flags --
     * the subpage start/end fields.  Asserting that they differ is what stops a
     * future edit from building an L1 entry with the leaf encoder.
     */
    check(ntasi_isp_dart_table_descriptor_encode(0x10001000000ull, &descriptor));
    check((descriptor & NTASI_ISP_DART_PTE_VALID) != 0u);
    check(ntasi_isp_dart_table_descriptor_decode(descriptor, &back));
    check(back == 0x10001000000ull);

    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8110, 0x10001000000ull, 0u,
                                &leaf) == NTASI_DART_OK);
    check(leaf != descriptor);
    /* Same address field, different flags -- that is the whole distinction. */
    check((leaf & ntasi_dart_params_t8110.offset_mask) ==
          (descriptor & ntasi_dart_params_t8110.offset_mask));
    check((leaf & ~ntasi_dart_params_t8110.offset_mask) != 0u);

    /* The offset field is wide enough for this machine's DRAM. */
    check(ntasi_isp_dart_table_descriptor_encode(NTASI_ISP_DRAM_BASE,
                                                 &descriptor));
    check(ntasi_isp_dart_table_descriptor_decode(descriptor, &back));
    check(back == NTASI_ISP_DRAM_BASE);

    /* Misalignment, invalidity and NULL all refuse rather than corrupt. */
    check(!ntasi_isp_dart_table_descriptor_encode(0x10001000001ull, &descriptor));
    check(!ntasi_isp_dart_table_descriptor_encode(0x4000ull, NULL));
    check(!ntasi_isp_dart_table_descriptor_decode(0u, &back));
    check(!ntasi_isp_dart_table_descriptor_decode(descriptor, NULL));
}

/* -- page-table index arithmetic ----------------------------------------- */

/* The last byte of apple,dart-vm-size, as a local convenience. */
#define NTASI_ISP_DART_VM_LAST (NTASI_ISP_DART_VM_SIZE - 1ull)

static void test_l1_l2_indices(void)
{
    const uint64_t window = NTASI_ISP_DART_L2_WINDOW;

    check(NTASI_ISP_DART_L2_ENTRIES == 2048u);
    check(window == 2048ull * 16384ull);
    check(window == 32ull * 1024ull * 1024ull);

    check(ntasi_isp_dart_l1_index(0) == 0u);
    check(ntasi_isp_dart_l2_index(0) == 0u);

    check(ntasi_isp_dart_l1_index(NTASI_ISP_DART_PAGE_SIZE) == 0u);
    check(ntasi_isp_dart_l2_index(NTASI_ISP_DART_PAGE_SIZE) == 1u);

    /* Last page of the first L2 table, then the first page of the second. */
    check(ntasi_isp_dart_l1_index(window - NTASI_ISP_DART_PAGE_SIZE) == 0u);
    check(ntasi_isp_dart_l2_index(window - NTASI_ISP_DART_PAGE_SIZE) ==
          NTASI_ISP_DART_L2_ENTRIES - 1u);
    check(ntasi_isp_dart_l1_index(window) == 1u);
    check(ntasi_isp_dart_l2_index(window) == 0u);

    /* The whole vm window is addressable. */
    check(ntasi_isp_dart_l1_index(NTASI_ISP_DART_VM_LAST) ==
          (NTASI_ISP_DART_VM_LAST / window));

    /* An address inside a page indexes the same entry as the page base. */
    check(ntasi_isp_dart_l2_index(NTASI_ISP_DART_PAGE_SIZE + 1u) == 1u);
}

/* -- the inherited firmware mapping -------------------------------------- */

static void test_firmware_segments(void)
{
    const struct ntasi_isp_firmware_segment *text =
        &ntasi_isp_firmware_segments[0];
    const struct ntasi_isp_firmware_segment *data =
        &ntasi_isp_firmware_segments[1];

    check(NTASI_ISP_FIRMWARE_SEGMENT_COUNT == 2u);

    check(text->iova == 0u);
    check(text->physical == 0x100009fc000ull);
    check(text->size == 0x934000u);
    check(text->name != NULL && strcmp(text->name, "__TEXT") == 0);

    check(data->iova == 0x934000u);
    check(data->physical == 0x1000196c000ull);
    check(data->size == 0x314000u);
    check(data->name != NULL && strcmp(data->name, "__DATA") == 0);

    /*
     * The IOVA image is contiguous even though the physical backing is not.
     * Both halves of that sentence are load-bearing and both are asserted.
     */
    check(text->iova + text->size == data->iova);
    check(text->physical + text->size != data->physical);
    check(data->physical - (text->physical + text->size) == 0x63c000ull);

    /* Everything is DART-page aligned in both base and size. */
    check((text->physical % NTASI_ISP_DART_PAGE_SIZE) == 0u);
    check((data->physical % NTASI_ISP_DART_PAGE_SIZE) == 0u);
    check((text->size % NTASI_ISP_DART_PAGE_SIZE) == 0u);
    check((data->size % NTASI_ISP_DART_PAGE_SIZE) == 0u);

    /* Both segments live in DRAM. */
    check(text->physical > NTASI_ISP_DRAM_BASE);
    check(data->physical > NTASI_ISP_DRAM_BASE);

    /* And the union is exactly the carveout AppleIspCore.h publishes. */
    check(text->physical == NTASI_ISP_FW_CARVEOUT_PHYS);
    check(data->physical + data->size == NTASI_ISP_FW_CARVEOUT_END);

    /* The whole image fits inside the vm window with room to spare. */
    check(text->size + data->size == NTASI_ISP_FW_IOVA_SPAN);
    check(NTASI_ISP_FW_IOVA_SPAN < NTASI_ISP_DART_VM_SIZE);
}

static void test_expected_firmware_mapping(void)
{
    uint64_t physical = 0;

    /*
     * The measurement this function exists for: IOVA 0 must still resolve to
     * 0x100009FC000 in the table iBoot left behind.
     */
    check(ntasi_isp_iova_expected_firmware_mapping(0u, &physical));
    check(physical == 0x100009fc000ull);

    /* Last page of __TEXT. */
    check(ntasi_isp_iova_expected_firmware_mapping(0x934000u - 0x4000u,
                                                   &physical));
    check(physical == 0x100009fc000ull + 0x934000u - 0x4000u);

    /* The seam: __DATA starts where __TEXT ends, and jumps physically. */
    check(ntasi_isp_iova_expected_firmware_mapping(0x934000u, &physical));
    check(physical == 0x1000196c000ull);

    /* Last byte of __DATA. */
    check(ntasi_isp_iova_expected_firmware_mapping(0x934000u + 0x314000u - 1u,
                                                   &physical));
    check(physical == 0x1000196c000ull + 0x314000u - 1u);

    /* One past the image is not part of it -- that is allocator territory. */
    check(!ntasi_isp_iova_expected_firmware_mapping(0x934000u + 0x314000u,
                                                    &physical));
    check(!ntasi_isp_iova_expected_firmware_mapping(NTASI_ISP_FW_IOVA_SPAN,
                                                    &physical));
    check(!ntasi_isp_iova_expected_firmware_mapping(0xa0000000ull, &physical));

    check(!ntasi_isp_iova_expected_firmware_mapping(0u, NULL));

    /* heap_top is exactly one past the image. */
    check(NTASI_ISP_DEFAULT_HEAP_TOP == NTASI_ISP_FW_IOVA_SPAN);
}

/* -- rounding ------------------------------------------------------------ */

static void test_round_up(void)
{
    check(ntasi_isp_iova_round_up(0u) == 0u);
    check(ntasi_isp_iova_round_up(1u) == 0x4000u);
    check(ntasi_isp_iova_round_up(0x3fffu) == 0x4000u);
    check(ntasi_isp_iova_round_up(0x4000u) == 0x4000u);
    check(ntasi_isp_iova_round_up(0x4001u) == 0x8000u);
    /* The two firmware surface sizes the boot actually asks for. */
    check(ntasi_isp_iova_round_up(NTASI_ISP_FIRMWARE_IPC_SIZE) == 0x1c000u);
    check(ntasi_isp_iova_round_up(NTASI_ISP_FIRMWARE_DATA_SIZE) == 0x28000u);
    /* Overflow returns 0 rather than wrapping to a small allocation. */
    check(ntasi_isp_iova_round_up(UINT64_MAX) == 0u);
    check(ntasi_isp_iova_round_up(UINT64_MAX - 0x3ffeu) == 0u);
}

/* -- the allocator ------------------------------------------------------- */

static void test_allocator_init(void)
{
    struct ntasi_isp_iova_allocator alloc;

    check(ntasi_isp_iova_init(NULL, 0u, NTASI_ISP_DART_VM_SIZE) ==
          NTASI_ISP_IOVA_ERR_ARGUMENT);
    check(ntasi_isp_iova_init(&alloc, 0u, 0u) == NTASI_ISP_IOVA_ERR_ARGUMENT);

    /* heap_top at or above the window leaves nothing to hand out. */
    check(ntasi_isp_iova_init(&alloc, NTASI_ISP_DART_VM_SIZE,
                              NTASI_ISP_DART_VM_SIZE) ==
          NTASI_ISP_IOVA_ERR_RANGE);
    check(ntasi_isp_iova_init(&alloc, NTASI_ISP_DART_VM_SIZE + 1u,
                              NTASI_ISP_DART_VM_SIZE) ==
          NTASI_ISP_IOVA_ERR_RANGE);

    /* The real configuration. */
    check(ntasi_isp_iova_init(&alloc, NTASI_ISP_DEFAULT_HEAP_TOP,
                              NTASI_ISP_DART_VM_SIZE) == NTASI_ISP_IOVA_OK);
    check(alloc.base == NTASI_ISP_DEFAULT_HEAP_TOP);
    check(alloc.limit == NTASI_ISP_DART_VM_SIZE);
    check(alloc.node_count == 1u);
    check(ntasi_isp_iova_available(&alloc) ==
          NTASI_ISP_DART_VM_SIZE - NTASI_ISP_DEFAULT_HEAP_TOP);

    /* A heap_top that is not page-aligned is rounded UP, never down. */
    check(ntasi_isp_iova_init(&alloc, 0x1u, NTASI_ISP_DART_VM_SIZE) ==
          NTASI_ISP_IOVA_OK);
    check(alloc.base == 0x4000u);

    check(ntasi_isp_iova_available(NULL) == 0u);
}

static void test_allocator_never_hands_out_firmware_iova(void)
{
    struct ntasi_isp_iova_allocator alloc;
    uint64_t iova = 0;
    uint32_t i;

    check(ntasi_isp_iova_init(&alloc, NTASI_ISP_DEFAULT_HEAP_TOP,
                              NTASI_ISP_DART_VM_SIZE) == NTASI_ISP_IOVA_OK);

    /*
     * Nothing the allocator returns may collide with the firmware image.  This
     * is the "adopt, do not replace" rule expressed as an allocator property:
     * unmapping the image out from under a coprocessor we are about to reset
     * into it is unrecoverable.
     */
    for (i = 0; i < 32u; i++) {
        uint64_t unused = 0;

        check(ntasi_isp_iova_alloc(&alloc, 0x10000u, &iova) == NTASI_ISP_IOVA_OK);
        check(iova >= NTASI_ISP_DEFAULT_HEAP_TOP);
        check(!ntasi_isp_iova_expected_firmware_mapping(iova, &unused));
    }
}

static void test_allocator_upper_clamp(void)
{
    struct ntasi_isp_iova_allocator alloc;
    uint64_t iova = 0;

    check(ntasi_isp_iova_init(&alloc, NTASI_ISP_DEFAULT_HEAP_TOP,
                              NTASI_ISP_DART_VM_SIZE) == NTASI_ISP_IOVA_OK);

    /*
     * The deliberate divergence from the reference driver.  Its aperture is
     * heap_top + vm_size, which runs to 0xa0c48000 -- past the window the DAPF
     * permits.  Ours ends AT vm_size.  Asking for the whole window must fail,
     * and asking for everything above heap_top must succeed exactly once.
     */
    check(ntasi_isp_iova_alloc(&alloc, NTASI_ISP_DART_VM_SIZE, &iova) ==
          NTASI_ISP_IOVA_ERR_EXHAUSTED);

    check(ntasi_isp_iova_alloc(&alloc,
                               NTASI_ISP_DART_VM_SIZE - NTASI_ISP_DEFAULT_HEAP_TOP,
                               &iova) == NTASI_ISP_IOVA_OK);
    check(iova == NTASI_ISP_DEFAULT_HEAP_TOP);
    check(iova + (NTASI_ISP_DART_VM_SIZE - NTASI_ISP_DEFAULT_HEAP_TOP) ==
          NTASI_ISP_DART_VM_SIZE);
    check(ntasi_isp_iova_available(&alloc) == 0u);

    /* And now nothing at all is left. */
    check(ntasi_isp_iova_alloc(&alloc, 0x4000u, &iova) ==
          NTASI_ISP_IOVA_ERR_EXHAUSTED);
}

static void test_allocator_first_fit_and_rounding(void)
{
    struct ntasi_isp_iova_allocator alloc;
    uint64_t a = 0;
    uint64_t b = 0;
    uint64_t c = 0;

    check(ntasi_isp_iova_init(&alloc, 0x10000u, 0x100000u) == NTASI_ISP_IOVA_OK);

    /* Bottom-up first fit: the first allocation sits at heap_top. */
    check(ntasi_isp_iova_alloc(&alloc, 1u, &a) == NTASI_ISP_IOVA_OK);
    check(a == 0x10000u);

    /* A 1-byte request consumed a whole page, so the next starts a page on. */
    check(ntasi_isp_iova_alloc(&alloc, 0x4000u, &b) == NTASI_ISP_IOVA_OK);
    check(b == 0x14000u);

    check(ntasi_isp_iova_alloc(&alloc, 0x4001u, &c) == NTASI_ISP_IOVA_OK);
    check(c == 0x18000u);
    check(ntasi_isp_iova_available(&alloc) == 0x100000u - 0x20000u);

    /* Zero, and a size that overflows the round-up, are argument errors. */
    check(ntasi_isp_iova_alloc(&alloc, 0u, &a) == NTASI_ISP_IOVA_ERR_ARGUMENT);
    check(ntasi_isp_iova_alloc(&alloc, UINT64_MAX, &a) ==
          NTASI_ISP_IOVA_ERR_ARGUMENT);
    check(ntasi_isp_iova_alloc(&alloc, 0x4000u, NULL) ==
          NTASI_ISP_IOVA_ERR_ARGUMENT);
    check(ntasi_isp_iova_alloc(NULL, 0x4000u, &a) ==
          NTASI_ISP_IOVA_ERR_ARGUMENT);
}

static void test_allocator_free_and_coalesce(void)
{
    struct ntasi_isp_iova_allocator alloc;
    uint64_t a = 0;
    uint64_t b = 0;
    uint64_t c = 0;
    uint64_t big = 0;

    check(ntasi_isp_iova_init(&alloc, 0x10000u, 0x100000u) == NTASI_ISP_IOVA_OK);

    check(ntasi_isp_iova_alloc(&alloc, 0x4000u, &a) == NTASI_ISP_IOVA_OK);
    check(ntasi_isp_iova_alloc(&alloc, 0x4000u, &b) == NTASI_ISP_IOVA_OK);
    check(ntasi_isp_iova_alloc(&alloc, 0x4000u, &c) == NTASI_ISP_IOVA_OK);

    check(ntasi_isp_iova_free(&alloc, b) == NTASI_ISP_IOVA_OK);
    /* Freeing the same IOVA twice is not silently accepted. */
    check(ntasi_isp_iova_free(&alloc, b) == NTASI_ISP_IOVA_ERR_NOT_FOUND);
    /* Nor is freeing something that was never allocated. */
    check(ntasi_isp_iova_free(&alloc, 0x123u) == NTASI_ISP_IOVA_ERR_NOT_FOUND);
    check(ntasi_isp_iova_free(NULL, b) == NTASI_ISP_IOVA_ERR_ARGUMENT);

    /* The hole is reused before the tail. */
    check(ntasi_isp_iova_alloc(&alloc, 0x4000u, &big) == NTASI_ISP_IOVA_OK);
    check(big == b);

    /*
     * Now the real point: free everything and confirm the free list collapses
     * back to one node.  Without coalescing, a start/stop cycle fragments the
     * aperture permanently and eventually returns ERR_CAPACITY on a device that
     * has plenty of IOVA left.
     */
    check(ntasi_isp_iova_free(&alloc, a) == NTASI_ISP_IOVA_OK);
    check(ntasi_isp_iova_free(&alloc, big) == NTASI_ISP_IOVA_OK);
    check(ntasi_isp_iova_free(&alloc, c) == NTASI_ISP_IOVA_OK);
    check(alloc.node_count == 1u);
    check(alloc.nodes[0].start == 0x10000u);
    check(ntasi_isp_iova_available(&alloc) == 0x100000u - 0x10000u);
}

static void test_allocator_survives_repeated_start_stop(void)
{
    struct ntasi_isp_iova_allocator alloc;
    uint32_t cycle;

    check(ntasi_isp_iova_init(&alloc, NTASI_ISP_DEFAULT_HEAP_TOP,
                              NTASI_ISP_DART_VM_SIZE) == NTASI_ISP_IOVA_OK);

    /*
     * A plausible streaming cycle: the IPC surface, the data surface, the
     * meta pool and sixteen frame buffers, allocated and released repeatedly.
     * The node array is fixed-size, so this is the test that says the driver
     * cannot leak its way into ERR_CAPACITY across a camera app restarting.
     */
    for (cycle = 0; cycle < 64u; cycle++) {
        uint64_t iova[19];
        uint32_t i;

        check(ntasi_isp_iova_alloc(&alloc, NTASI_ISP_FIRMWARE_IPC_SIZE,
                                   &iova[0]) == NTASI_ISP_IOVA_OK);
        check(ntasi_isp_iova_alloc(&alloc, NTASI_ISP_FIRMWARE_DATA_SIZE,
                                   &iova[1]) == NTASI_ISP_IOVA_OK);
        check(ntasi_isp_iova_alloc(&alloc, NTASI_ISP_META_SIZE, &iova[2]) ==
              NTASI_ISP_IOVA_OK);
        for (i = 0; i < NTASI_ISP_MAX_BUFFERS; i++) {
            /* 1920x1088 NV12 is the largest frame this driver publishes. */
            check(ntasi_isp_iova_alloc(&alloc, 1920u * 1088u * 3u / 2u,
                                       &iova[3u + i]) == NTASI_ISP_IOVA_OK);
        }

        for (i = 0; i < 19u; i++)
            check(ntasi_isp_iova_free(&alloc, iova[i]) == NTASI_ISP_IOVA_OK);

        check(alloc.node_count == 1u);
        check(ntasi_isp_iova_available(&alloc) ==
              NTASI_ISP_DART_VM_SIZE - NTASI_ISP_DEFAULT_HEAP_TOP);
    }
}

static void test_allocator_capacity_is_bounded_not_corrupting(void)
{
    struct ntasi_isp_iova_allocator alloc;
    uint64_t iova = 0;
    uint64_t first = 0;
    uint32_t granted = 0;
    int status = NTASI_ISP_IOVA_OK;

    check(ntasi_isp_iova_init(&alloc, 0x4000u, 0x4000u * 1024u) ==
          NTASI_ISP_IOVA_OK);

    /*
     * Fill the node array.  Every allocation but the last splits a free node in
     * two, so the array runs out long before the aperture does.  The contract
     * is that this reports ERR_CAPACITY and leaves the table intact -- not that
     * it succeeds.
     */
    while (granted < 4096u) {
        status = ntasi_isp_iova_alloc(&alloc, 0x4000u, &iova);
        if (status != NTASI_ISP_IOVA_OK)
            break;
        if (granted == 0u)
            first = iova;
        granted++;
    }

    check(status == NTASI_ISP_IOVA_ERR_CAPACITY);
    check(granted > 0u);
    check(alloc.node_count <= NTASI_ISP_IOVA_MAX_NODES);
    /* The table still describes a sane aperture after the refusal. */
    check(alloc.nodes[0].start == 0x4000u);
    check(ntasi_isp_iova_free(&alloc, first) == NTASI_ISP_IOVA_OK);
}

int main(void)
{
    test_window_table_matches_the_live_adt();
    test_only_the_three_darts_are_translation_instances();
    test_dart_windows_pair_with_asahis_three_devices();
    test_windows_are_distinct_and_do_not_overlap();
    test_register_offsets();
    test_ttbr_encode_decode();
    test_table_descriptor_codec();
    test_l1_l2_indices();
    test_firmware_segments();
    test_expected_firmware_mapping();
    test_round_up();
    test_allocator_init();
    test_allocator_never_hands_out_firmware_iova();
    test_allocator_upper_clamp();
    test_allocator_first_fit_and_rounding();
    test_allocator_free_and_coalesce();
    test_allocator_survives_repeated_start_stop();
    test_allocator_capacity_is_bounded_not_corrupting();

    if (failures != 0) {
        printf("apple-isp-iova: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-isp-iova: six-window decode, TTBR codec and IOVA allocator passed\n");
    return 0;
}
