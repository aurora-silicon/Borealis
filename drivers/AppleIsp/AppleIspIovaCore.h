/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_IOVA_CORE_H
#define NTASI_APPLE_ISP_IOVA_CORE_H

/*
 * The Apple ISP IOMMU contract for J414s: which DART register instances exist,
 * which of them are load-bearing, and how host IOVA is allocated above the
 * firmware's own image.
 *
 * Reimplemented from the GPL-2.0 Linux drivers
 * drivers/media/platform/apple/isp/isp-iommu.c + isp-drv.c apple_isp_init_iommu()
 * and drivers/iommu/apple-dart.c, at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  Register offsets and the
 * page-table format are hardware facts.  See LICENSES.md.
 *
 * ==========================================================================
 * ONE DART NODE, SIX WINDOWS -- WHAT THEY ACTUALLY ARE
 * ==========================================================================
 * Asahi's device tree models three separate IOMMU devices, isp_dart0/1/2, and
 * its (never-committed) binding says of the ISP's `iommus` property:
 * minItems 3, maxItems 3, "All 3 must be kept in sync".  The live J414s ADT
 * instead has ONE node, /arm-io/dart-isp0, with six `reg` windows.
 *
 * Those six are not three DARTs plus three spares.  The node carries an
 * `instance` property -- a table of six 16-byte records of
 * {FourCC (little-endian), index, 8-char name} -- which names them exactly.
 * Decoded from the pinned capture (sha256 93d96b4a...), paired with `reg` in
 * record order, and cross-checked against Asahi's DT addresses:
 *
 *   reg[0] 0x3860e8000  'DART' idx 0  "DARTLLT"   == Asahi isp_dart0
 *   reg[1] 0x3860f4000  'DART' idx 1  "DARTBULK"  == Asahi isp_dart1
 *   reg[2] 0x3860fc000  'DART' idx 2  "DARTRT"    == Asahi isp_dart2
 *   reg[3] 0x3860f0000  'SMMU' idx 1  "SMMUBULK"  -- not modelled by Asahi
 *   reg[4] 0x3860f8000  'SMMU' idx 2  "SMMURT"    -- not modelled by Asahi
 *   reg[5] 0x3860ec000  'DAPF' idx 0  "APF"       -- address filter, ditto
 *
 * So the answer to "one DART or three?" is: three *translation* instances,
 * named for three traffic classes (low-latency, bulk, real-time), living
 * inside one ADT node, plus two SMMU shadows and one DAPF that the
 * known-working Linux driver never touches.  Asahi's three-device model is a
 * Linux binding convenience over the same three register instances -- it is
 * not describing three separate IOMMUs.
 *
 * ==========================================================================
 * WHAT "KEPT IN SYNC" ACTUALLY COSTS
 * ==========================================================================
 * It is much less than the binding's wording suggests.  apple-dart.c allocates
 * exactly ONE io_pgtable per domain (apple_dart_finalize_domain), and
 * apple_dart_map_pages/unmap_pages go through that single pgtable_ops.  The
 * per-instance work is only:
 *
 *   1. at attach time, write the SAME TTBR physical address into each
 *      instance's SID-0 TTBR registers and enable translation
 *      (apple_dart_setup_translation, called under for_each_stream_map);
 *   2. on every invalidation, issue the TLB command on each instance.
 *
 * Page-table *edits* are therefore inherently shared -- there is one tree in
 * memory and three sets of walker registers pointed at it.  So:
 *
 *   LOAD-BEARING  : programming/validating TTBR + TCR on all three DART
 *                   instances, and broadcasting TLB invalidation to all three.
 *   REDUNDANT     : anything that looks like maintaining three page tables,
 *                   three allocators, or three IOVA spaces.  There is one of
 *                   each.
 *   NOT TOUCHED   : the two SMMU windows and the DAPF window.
 *
 * ==========================================================================
 * ADOPT, DO NOT REPLACE
 * ==========================================================================
 * The ISP firmware is placed in DRAM by iBoot (`pre-loaded = 1`) and iBoot has
 * already installed a SID-0 page table mapping it.  Installing a fresh TTBR
 * would unmap the firmware image out from under a coprocessor we are about to
 * reset into it.  The reference driver handles this through apple-dart's
 * "locked DART" path (apple_dart_setup_translation_locked), which adopts the
 * existing tables instead of replacing them, and then only ever allocates IOVA
 * ABOVE heap_top.
 *
 * That gives a free and extremely valuable measurement, which
 * ntasi_isp_iova_expected_firmware_mapping() exists to support: walk the
 * INHERITED table and check that IOVA 0 still resolves to physical
 * 0x100009FC000.  If it does, the carveout survived the Windows boot chain and
 * blocker #1 of drivers/AppleIsp/README.md is closed -- without powering
 * anything on or resetting the coprocessor.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleIspCore.h"
#include "../AppleDart/AppleDartCore.h"

/* -- the six windows ----------------------------------------------------- */

enum ntasi_isp_dart_window_kind {
    NTASI_ISP_DART_WINDOW_DART = 0, /* a translation instance */
    NTASI_ISP_DART_WINDOW_SMMU,     /* shadow; never programmed by Linux */
    NTASI_ISP_DART_WINDOW_DAPF      /* address filter; ditto */
};

struct ntasi_isp_dart_window {
    uint64_t base;
    uint32_t size;
    uint32_t instance_index;
    enum ntasi_isp_dart_window_kind kind;
    const char *adt_name;   /* the `instance` record's 8-char name */
    const char *linux_name; /* Asahi's DT node, or NULL */
    bool translation;       /* true => TTBR/TCR/TLB must be driven here */
};

#define NTASI_ISP_DART_WINDOW_COUNT 6u
#define NTASI_ISP_DART_TRANSLATION_COUNT 3u
#define NTASI_ISP_DART_WINDOW_SIZE 0x4000u

extern const struct ntasi_isp_dart_window
    ntasi_isp_dart_windows[NTASI_ISP_DART_WINDOW_COUNT];

/* The ISP is stream 0 of dart-isp0 (mapper-isp0's `reg`, and Asahi's
 * `iommus = <&isp_dart0 0>`).  Note this is NOT the wireless SID 1 that
 * drivers/AppleDart's T8110 domain core is specialised for. */
#define NTASI_ISP_DART_SID 0u

/* T8110 register offsets, shared with drivers/AppleDart/AppleDartT8110DomainCore.h.
 * Repeated rather than included because that header hard-codes SID 1 in its
 * offsets and this device is SID 0. */
#define NTASI_ISP_DART_PARAMS1_OFFSET 0x0000u
#define NTASI_ISP_DART_PARAMS2_OFFSET 0x0004u
#define NTASI_ISP_DART_PARAMS3_OFFSET 0x0008u
#define NTASI_ISP_DART_PARAMS4_OFFSET 0x000cu
#define NTASI_ISP_DART_PARAMS1_LOG2_PAGE_SIZE_MASK  0x0f000000u
#define NTASI_ISP_DART_PARAMS1_LOG2_PAGE_SIZE_SHIFT 24u
#define NTASI_ISP_DART_PARAMS3_PA_WIDTH_MASK  0x3f000000u
#define NTASI_ISP_DART_PARAMS3_PA_WIDTH_SHIFT 24u
#define NTASI_ISP_DART_PARAMS4_SID_COUNT_MASK 0x000001ffu
#define NTASI_ISP_DART_PROTECT_OFFSET 0x0200u
#define NTASI_ISP_DART_PROTECT_TCR_TTBR 0x00000001u
#define NTASI_ISP_DART_TLB_COMMAND_OFFSET 0x0080u
#define NTASI_ISP_DART_TLB_COMMAND_BUSY 0x80000000u
/* 0x0100 | sid: "flush this stream". */
#define NTASI_ISP_DART_TLB_COMMAND_FLUSH 0x00000100u
#define NTASI_ISP_DART_TCR_BASE_OFFSET 0x1000u
#define NTASI_ISP_DART_TCR_STRIDE 0x0004u
#define NTASI_ISP_DART_TCR_TRANSLATE_ENABLE 0x00000001u
#define NTASI_ISP_DART_TTBR_BASE_OFFSET 0x1400u
#define NTASI_ISP_DART_TTBR_STRIDE 0x0004u
#define NTASI_ISP_DART_TTBR_ADDRESS_MASK 0x3ffffffcu
#define NTASI_ISP_DART_TTBR_VALID 0x00000001u
/*
 * TTBR = VALID | ((paddr >> 14) << 2).
 *
 * CORRECTED 2026-07-30, and it was not a cosmetic error.  An earlier revision
 * of this file shifted the physical address right by 12 rather than 14 -- the
 * T8020 convention -- while dart-isp0 is `dart,t8110`.  Three independent
 * sources agree on 14:
 *
 *   - Linux drivers/iommu/apple-dart.c:145-148,
 *       DART_T8110_TTBR_SHIFT 14, DART_T8110_TTBR_ADDR_FIELD_SHIFT 2,
 *       DART_T8110_TTBR_VALID BIT(0),
 *     used by apple_dart_hw_set_ttbr() as
 *       ttbr_valid | (paddr >> ttbr_shift) << ttbr_addr_field_shift.
 *   - this repo's own drivers/AppleDart/AppleDartT8110DomainCore.c, which
 *     already shifts by NTASI_DART_T8110_PAGE_SHIFT (14).
 *   - the ADT itself.  The address field is bits [29:2], i.e. 28 bits.  With a
 *     shift of 14 that spans 2^42, which is exactly dart-isp0's published
 *     pa_width of 42; with a shift of 12 it spans only 2^40, which is BELOW
 *     this machine's DRAM base of 0x10000000000.  The old code could not have
 *     encoded any real L1 table address on this machine -- it would have
 *     rejected every one of them.
 */
#define NTASI_ISP_DART_TTBR_SHIFT NTASI_ISP_DART_PAGE_SHIFT
#define NTASI_ISP_DART_TTBR_ADDR_FIELD_SHIFT 2u

/* Silicon parameters the ADT publishes for dart-isp0. */
#define NTASI_ISP_DART_PAGE_SHIFT 14u
#define NTASI_ISP_DART_PA_WIDTH   42u
#define NTASI_ISP_DART_SID_COUNT  16u

uint32_t ntasi_isp_dart_tcr_offset(uint32_t sid);
uint32_t ntasi_isp_dart_ttbr_offset(uint32_t sid, uint32_t index);
uint32_t ntasi_isp_dart_tlb_flush_command(uint32_t sid);
/* Encode a 16 KiB-aligned L1 physical address into a TTBR word. */
bool ntasi_isp_dart_ttbr_encode(uint64_t l1_physical, uint32_t *encoded);
/* And recover it, so an inherited table can be walked. */
bool ntasi_isp_dart_ttbr_decode(uint32_t encoded, uint64_t *l1_physical);

/* -- leaf PTEs ----------------------------------------------------------- *
 *
 * T8110 uses the T6000-style layout: the physical offset lives in bits [39:10]
 * of the PTE, i.e. FIELD_PREP with a field shift of 10 applied to
 * (paddr >> 14).  This repo already has that encoded and host-tested in
 * drivers/AppleDart/AppleDartCore.{c,h} as ntasi_dart_params_t8110, and the
 * driver build compiles that file directly rather than duplicating it (the
 * AppleMcaAudio/AppleI2c precedent).  The two helpers below are the ISP-side
 * shorthand.
 */
#define NTASI_ISP_DART_PTE_VALID 0x1ull
#define NTASI_ISP_DART_L2_ENTRIES 2048u
/* One L2 table covers 2048 * 16 KiB = 32 MiB of IOVA. */
#define NTASI_ISP_DART_L2_WINDOW (2048ull * 16384ull)

uint32_t ntasi_isp_dart_l1_index(uint64_t iova);
uint32_t ntasi_isp_dart_l2_index(uint64_t iova);

/*
 * An L1 entry pointing at an L2 table.  This is NOT a leaf PTE and must not be
 * built with one: m1n1 src/dart.c:512-514 writes a table descriptor as
 * `FIELD_PREP(offset_mask, tbl >> 14) | DART_PTE_VALID` and deliberately omits
 * params->pte_flags, which the leaf at :535-537 does include.  Those flags are
 * the subpage start/end fields; OR-ing them into a pointer makes the walker
 * follow a corrupted address, and the failure looks like random DMA rather than
 * like a bad table.
 */
bool ntasi_isp_dart_table_descriptor_encode(uint64_t table_physical,
                                            uint64_t *descriptor);
bool ntasi_isp_dart_table_descriptor_decode(uint64_t descriptor,
                                            uint64_t *table_physical);

/* -- the firmware image's expected inherited mapping --------------------- *
 *
 * From the live ADT's isp0 `segment-ranges`, already in AppleIspCore.h.  These
 * helpers turn it into the two questions worth asking of an inherited table.
 */
struct ntasi_isp_firmware_segment {
    uint64_t iova;
    uint64_t physical;
    uint64_t size;
    const char *name;
};

#define NTASI_ISP_FIRMWARE_SEGMENT_COUNT 2u
extern const struct ntasi_isp_firmware_segment
    ntasi_isp_firmware_segments[NTASI_ISP_FIRMWARE_SEGMENT_COUNT];

/*
 * Physical address the inherited page table must produce for `iova`, or false
 * if the IOVA is not part of the firmware image.  Compare against what a walk
 * of the live table actually returns.  A mismatch means the carveout was
 * handed to Windows and overwritten: stop, do not reset the coprocessor.
 */
bool ntasi_isp_iova_expected_firmware_mapping(uint64_t iova, uint64_t *physical);

/* heap_top: one past the end of the firmware's contiguous IOVA image. */
#define NTASI_ISP_DEFAULT_HEAP_TOP ((uint64_t)NTASI_ISP_FW_IOVA_SPAN)

/* -- the IOVA allocator --------------------------------------------------- *
 *
 * apple_isp_init_iommu() seeds a drm_mm with [heap_top, heap_top + vm_size)
 * and every surface allocation is a bottom-up first fit at 16 KiB granularity.
 *
 * Two deliberate differences from the reference, both tightening:
 *
 *  1. The reference's aperture is heap_top + (vm_size - (heap_base & 0xffffffff)),
 *     which with heap_base == 0 runs to 0xa0c48000 -- past apple,dart-vm-size.
 *     We clamp the aperture END to vm_size, so nothing is ever handed out above
 *     the window the DAPF actually permits.
 *  2. Allocations are tracked in a fixed-size node array with coalescing on
 *     free, so the allocator cannot itself allocate at IRQL and cannot fail in
 *     a way that leaves the table inconsistent.
 */
#define NTASI_ISP_IOVA_MAX_NODES 64u

struct ntasi_isp_iova_node {
    uint64_t start;
    uint64_t size;
    bool     used;
};

struct ntasi_isp_iova_allocator {
    struct ntasi_isp_iova_node nodes[NTASI_ISP_IOVA_MAX_NODES];
    uint32_t node_count;
    uint64_t base;
    uint64_t limit; /* exclusive */
};

enum ntasi_isp_iova_status {
    NTASI_ISP_IOVA_OK = 0,
    NTASI_ISP_IOVA_ERR_ARGUMENT = -140,
    NTASI_ISP_IOVA_ERR_RANGE = -141,
    NTASI_ISP_IOVA_ERR_CAPACITY = -142,
    NTASI_ISP_IOVA_ERR_EXHAUSTED = -143,
    NTASI_ISP_IOVA_ERR_NOT_FOUND = -144
};

/*
 * `heap_top` is the end of the firmware image's IOVA span and `vm_size` is
 * apple,dart-vm-size.  Rejects a heap_top at or above vm_size.
 */
int ntasi_isp_iova_init(struct ntasi_isp_iova_allocator *alloc, uint64_t heap_top,
                        uint64_t vm_size);

/* Rounds `size` up to a DART page.  Never returns an IOVA below heap_top. */
int ntasi_isp_iova_alloc(struct ntasi_isp_iova_allocator *alloc, uint64_t size,
                         uint64_t *iova);

int ntasi_isp_iova_free(struct ntasi_isp_iova_allocator *alloc, uint64_t iova);

/* Bytes still free, for telemetry. */
uint64_t ntasi_isp_iova_available(const struct ntasi_isp_iova_allocator *alloc);

/* Round up to the 16 KiB DART page.  Returns 0 on overflow. */
uint64_t ntasi_isp_iova_round_up(uint64_t size);

#endif /* NTASI_APPLE_ISP_IOVA_CORE_H */
