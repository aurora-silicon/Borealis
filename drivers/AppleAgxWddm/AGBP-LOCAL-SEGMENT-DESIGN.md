# AGBP native-page local segment

## Decision

Keep the existing aperture and add a second, CPU-visible VidMm segment over a
physically disjoint part of AGBP. Route only ordinary private Honeykrisp BOs to
the new segment. Aperture residency and sparse allocation shadows remain the
eviction and correctness fallback.

This removes steady 4-KiB-to-16-KiB repair without coupling page tables,
display, sharing, or imported memory to the first hardware iteration.

## Measured baseline

The live `.834` capture recorded:

- 1,105 GPU submissions;
- 172 allocation shadows, 1,452 shadow bindings;
- 808,484,864 bytes copied into shadows, 731,661 bytes (0.698 MiB) per submit;
- zero shadow copy-out bytes and zero shadow failures;
- 3,278,466,624 bytes of VM structure clearing, 2.829 MiB per submit.

The last figure is a separate workstream. This change targets the allocation
shadow bandwidth and reports local-leaf admission independently.

## Asahi invariant

AGX UAT leaves are fixed at 16 KiB. Asahi rounds GEM object size to
`mmu::UAT_PGSZ`, maps the object SG table directly, and rejects physical pages
that do not satisfy `UAT_PGMSK`. The allocator supplies native physical
granules; the mapper validates them. It does not repair arbitrary 4-KiB PFNs on
every submission.

The Windows equivalent is a VidMm storage segment whose placements are natively
representable by AGX, while retaining the existing shadow path when residency
moves back to arbitrary system pages.

## Physical ownership

AGBP v1 has a 1-GiB data extent containing 65,536 16-KiB pages. The pilot split
is:

| Owner | Size |
| --- | ---: |
| KMD cached | 512 MiB |
| unowned 64-KiB alignment gap | 0-48 KiB |
| VidMm local | 256 MiB |
| KMD noncached/DCP tail | 255.95-256 MiB |

The local base is rounded to 64 KiB because the segment advertises
`Use64KBPages`. The tail retains 16,381-16,384 native pages, above the existing
5,808-page four-donor reserve and the noncached pressure observed in the
accepted sparse-shadow lineage. Capacity misses fall back to aperture; they
must reduce optimization coverage rather than destabilize KMD/DCP backing.

Ownership rules:

1. `AgxwAcquireBackingPool` derives the split from the authenticated header
   before mapping data.
2. The local range never receives a permanent KMD mapping.
3. KMD bitmap allocation, cached spill, statistics, and teardown operate only
   on the cached and noncached KMD ranges.
4. The alignment gap belongs to neither allocator.
5. Paging transfers create a bounded temporary I/O mapping over the exact
   local PFNs, with a matching MDL description for cache maintenance, then
   unmap it.

These rules prevent cached/noncached ARM64 aliases over the same physical page.

## WDDM topology

Segment 1 stays unchanged as the aperture. Segment 2 is:

- non-aperture, CPU-visible, non-coherent;
- `Use64KBPages=1`, `LocalBudgetGroup=1`, `DirectFlip=0`;
- base and CPU-translated address equal to the reserved physical base;
- size 256 MiB;
- commit limit zero, because that field applies only to aperture segments.

`PopulatedFromSystemMemory` remains clear. AGBP is firmware-reserved memory
excluded from Windows' system-memory total; that flag is only for driver-
allocated system memory. `PopulatedByReservedDDRByFirmware` is the exact later
classification, but it is unavailable at the current WDDM 2.1 interface.

Page directories, paging-process tables, DMA buffers, primaries, scanout,
shared/imported allocations, and DCP donors remain aperture-only.

## Allocation and paging path

The first admission class is the write-combined subset of the existing
`sparse_shadow` policy: VM-private, non-shareable, non-primary, non-scanout,
non-donor, non-adopted, and without reserved flags. This is the default
Honeykrisp/Asahi render-BO class. It prefers local and supports local plus
aperture. Explicit writeback allocations remain aperture-only until direct
cache maintenance over firmware-reserved PFNs passes a separate hardware gate.

For a local PTE, page-table construction validates the segment-relative range,
adds the local physical base, and feeds the resulting contiguous PFNs into the
unchanged allocation-leaf transaction. A correct local placement must commit a
direct leaf. Any local shadow or mixed local group is counted as a failed
iteration.

Residency transfer supports local, aperture, and system memory. It refuses a
non-system source while a GPU submission retains the allocation, advances the
VidMm MDL offset on every chunk, and performs the same clean/invalidate ordering
used by the proven CDD copy path for cached aliases. WC mappings avoid cache
maintenance.

## Migration gates

Each gate is a separate hardware iteration:

1. QuerySegment reports exactly two non-overlapping segments, and no KMD
   permanent mapping resolves inside the local range.
2. Boot through LogonUI and exercise DWM, Start, Search, Control Center, cursor,
   Steam, and two minutes of mixed interaction without TDR, paging poison,
   corruption, or verifier error.
3. `local_segment_native_leaf_pages` grows while unexpected-shadow, mixed,
   range-reject, and busy-reject counters remain zero.
4. Force local-memory pressure and observe byte-correct local-to-aperture/system
   eviction and restoration with D3D11, D3D12, and Vulkan readback.
5. Confirm shared/imported and all display allocations stay on aperture.
6. Compare identical captures. Acceptance is at least a 90% reduction from the
   808,484,864-byte baseline, over 95% local-direct leaf admission, and no
   submit-latency, idle-DPC, or residency regression.
7. Repeat eviction, device restart/TDR recovery, sleep/resume, and cold boot
   before making the route a permanent default.

Do not remove sparse shadows until these gates prove that every intended class
retains native residency or performs a correct eviction transfer.
