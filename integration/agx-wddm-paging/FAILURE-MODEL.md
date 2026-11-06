# WDDM CPU page-table update failure model

Written before implementation. This is an offline integration gate, not evidence
that dxgkrnl or an Apple GPU has run the miniport. Full start remains disabled.

The existing DDI refuses every paging request. Its portable converter is not
connected to VidMm; capability geometry also assumes native 16 KiB DDI entries.
The next integration accepts CPU-virtual UpdatePageTable requests only, stages
all descriptors, then publishes complete 64-bit descriptors. Other paging
operations continue to fail explicitly, including FlushTlb until a real ASID /
firmware invalidation path is connected. No submission is enabled by this work.

Failure cases to exercise through the production DDI and real WDK structures:

- Disabled/probe/unprepared adapters must not write a page table or allocate.
- Logical leaf indices must cover 8192 4 KiB entries, coalesced four-to-one into
  2048 hardware entries; a high index must not be truncated or overrun a table.
- Root storage must be at least one CPU page, even though only eight descriptors
  are used on G13/G14. The reported bit sum plus 12 must equal the GPU VA width.
- Incomplete groups, noncontiguous PFNs, differing permissions, a later bad
  group, or allocation failure must leave the entire destination unchanged.
- Invalid repeated PTEs must initialize/unmap a table while reading only one
  source entry. Repeated valid 4 KiB PFNs cannot form a 16 KiB physical page.
- Unsupported Zero/large-page/64 KiB/linked-adapter/reserved flags and unknown
  driver protections must fail; segment-relative addresses must never be
  interpreted as system physical addresses before a segment resolver exists.
- Table pointers require 16 KiB physical alignment and bounded address width;
  they must not accidentally receive leaf permissions. All levels are bounded.
- GPU read-only / write-only / read-write behavior must match the existing UAT
  permission decoder, not ordinary ARM AP/XN interpretations. Linux uses AP=2
  and UXN/PXN=00/01/10 for GPU-only RO/WO/RW. No proven shader-execute permission
  exists in this ABI, so do not advertise GPU NoExecute support or accept it.
- CPU publication consumes no DMA bytes and emits no invented fence completion.
  No callback pretends that the GPU TLB was flushed. Page-table writes require
  a quiescent address space; full mode stays blocked pending the hardware path.

The replay compiles actual production code with the pinned ARM64 WDK, links a
freestanding ARM64 image, and executes it under QEMU TCG. Only Windows kernel
allocation/registry callbacks and the test serial console are supplied by the
harness. A three-level table is updated by the DDI and walked by the existing
UAT core. Failure injections check byte-for-byte preservation of table contents.
The runner retains source/header hashes, build commands, PE/raw images, console,
and a JSON result. It never opens an Apple device or installs a driver.

Primary contracts:

- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_buildpagingbuffer_updatepagetable
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_page_table_level_desc
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_updatepagetableflags
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dukmdt/ns-d3dukmdt-_dxgk_pte

Public Linux reference: AuroraSilicon/linux J813 checkout 78828af3d92757f15a2fae3eeac3ed1e31d17970,
`drivers/gpu/drm/asahi/{pgtable,uat}.rs`. Mesa reference:
53f997baa341d4c1604f9bb128ce3409bb5097f0, `src/asahi/lib/agx_device.c`.
The WDDM memory allocator is not the KMDF allocator; physical 16 KiB contiguity
must be checked, not inferred from AppleAgxGpu's MmAllocatePagesForMdlEx calls.

Review follow-up, before change: invalid PTEs may retain address, segment or
protection metadata. Such metadata must not block a normal unmap. Replay a
repeated invalid PTE with poisoned nonsemantic fields and require a complete
unmap. Zero remains unsupported: do not silently replace a requested zero
mapping with a faulting mapping. Zero-count requests must still reject before
allocation.
