/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_MULTI_CORE_H
#define NTASI_APPLE_DART_MULTI_CORE_H

#include "AppleDartRuntimeCore.h"

/*
 * A T8110 two-level domain that spans MORE THAN ONE 32-MiB L1 window.
 *
 * ntasi_dart_runtime (AppleDartRuntimeCore) owns exactly one L2 table at one
 * L1 index -- perfect for a device whose buffers all live in a single 32-MiB
 * aperture (wireless, HCI).  The cold-booted AOP does not: it reaches its
 * dynamically allocated AFK buffers around DVA 0x0200_0000 (L1 index 1) AND a
 * fixed nub/bootargs region iBoot handed it at a high DVA (0x9E24_0000 is L1
 * index 79 on J414s).  Those two live in different L1 windows, so one runtime
 * window cannot describe both.
 *
 * This core owns the L1 table and up to NTASI_DART_MULTI_MAX_WINDOWS L2 tables,
 * each keyed by its L1 index.  A caller:
 *   1. init(l1)                       -- zero the L1, adopt it,
 *   2. add_window(l1_index, l2)       -- once per L1 index it will touch; the
 *                                        L1 entry is written to point at l2,
 *   3. map_fixed(dva, pa, len)        -- pin a region at a caller-chosen DVA
 *                                        (the nub: DVA=va -> phys), or
 *      map_dynamic(l1_index, pa, len) -- allocate a free DVA inside one window
 *                                        (the AFK buffers),
 *   4. unmap(dva, len).
 *
 * Every table the caller passes is its own 16-KiB page (driver side:
 * MmNonCached-backed, physically contiguous).  The core never allocates.  It
 * rejects -- never truncates -- unaligned or oversized inputs, mirroring
 * ntasi_dart_runtime's status contract (NTASI_DART_RUNTIME_*).  PTE encoding is
 * identical to the runtime: an L1 entry is (encoded & offset_mask) | VALID; a
 * leaf PTE is the full ntasi_dart_pte_encode() result.
 */

#define NTASI_DART_MULTI_MAX_WINDOWS 16u

struct ntasi_dart_multi_window {
    uint64_t *l2;
    uint64_t l2_physical;
    uint32_t l1_index;
    uint8_t present;
    uint8_t used[NTASI_DART_USED_BYTES];
};

struct ntasi_dart_multi {
    uint64_t *l1;
    uint64_t l1_physical;
    uint32_t window_count;
    struct ntasi_dart_multi_window windows[NTASI_DART_MULTI_MAX_WINDOWS];
};

/*
 * Adopt a caller-owned 16-KiB L1 table (zeroed here) and its physical address.
 * No window is mapped yet.
 */
int ntasi_dart_multi_init(struct ntasi_dart_multi *multi,
                          uint64_t *l1, uint64_t l1_physical);

/*
 * Register a caller-owned 16-KiB L2 table for one L1 index and write that L1
 * entry.  The L2 is zeroed here.  Rejects a duplicate L1 index, a table that
 * virtually or physically aliases the L1 or an already-registered L2, an L1
 * index whose L1 slot is already non-zero, or a full window array.
 */
int ntasi_dart_multi_add_window(struct ntasi_dart_multi *multi,
                                uint32_t l1_index,
                                uint64_t *l2, uint64_t l2_physical);

/*
 * Map [physical, physical+length) at the EXACT device address `dva`.  Every
 * page the span covers must fall in an L1 index that has a registered window,
 * and every target leaf must currently be free; otherwise nothing is written
 * and an error is returned.  Used for the nub: DVA=va -> phys.
 */
int ntasi_dart_multi_map_fixed(struct ntasi_dart_multi *multi,
                               uint64_t dva, uint64_t physical,
                               uint64_t length);

/*
 * Map `length` bytes of `physical` at a freely chosen DVA inside the window at
 * `l1_index`, returning the DVA in *dva_out.  Used for the AFK buffers, which
 * only need to be somewhere in the AOP aperture.
 */
int ntasi_dart_multi_map_dynamic(struct ntasi_dart_multi *multi,
                                 uint32_t l1_index,
                                 uint64_t physical, uint64_t length,
                                 uint64_t *dva_out);

/*
 * Clear the leaf PTEs for [dva, dva+length).  Every page must be currently
 * mapped in a registered window; otherwise nothing is cleared.
 */
int ntasi_dart_multi_unmap(struct ntasi_dart_multi *multi,
                           uint64_t dva, uint64_t length);

#endif
