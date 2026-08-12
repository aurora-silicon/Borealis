#!/usr/bin/env python3
"""Pin direct 64K leaves and the measured fragmented-4K shadow fallback."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
PAGING = (ROOT / "km" / "AppleAgxWddmPaging.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(
    encoding="utf-8"
)
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"allocation-zero-copy: FAIL: {message}")


require(
    "info->MinimumPageSize = AGXW_DXGK_PAGESIZE_64KB" in MEMORY
    and "info->RecommendedPageSize = AGXW_DXGK_PAGESIZE_64KB" in MEMORY
    and "seg->Flags.Use64KBPages = 1" in CAPS
    and "seg->Flags.CpuVisible" not in CAPS
    and "seg->Flags.CacheCoherent = 1" in CAPS,
    "the allocation and aperture segment no longer guarantee coherent 64-KiB UMA pages",
)

leaf64 = PAGING[
    PAGING.index("static NTSTATUS AgxwPrepareLeafEntries64K(") :
    PAGING.index("static NTSTATUS AgxwPrepareLeafEntries(")
]
require(
    "agxw_pte_expand_64k(" in leaf64
    and "AgxwPrepareAllocationLeafTransactionLocked(" in leaf64
    and "PagingLeafSourceGroups" in leaf64
    and "AgxwPrepareAllocationLeafShadow64KLocked(" not in leaf64,
    "64-KiB allocation leaves are not encoded directly from VidMm's source PA",
)

leaf4 = PAGING[
    PAGING.index("static NTSTATUS AgxwPrepareLeafEntries(") :
    PAGING.index("static NTSTATUS AgxwPrepareTableEntries(")
]
require(
    "agxw_pte_group_coalesce(" in leaf4
    and "AgxwPrepareAllocationLeafTransactionLocked(" in leaf4
    and "if (HasPlan)" in leaf4
    and "AgxwAllocationLeafTransactionDirectValidCount(" in leaf4
    and "STATUS_DATATYPE_MISALIGNMENT" in leaf4,
    "allocation-backed fragmented 4-KiB leaves lack their native shadow fallback",
)

leaf_preflight = MEMORY[
    MEMORY.index("static NTSTATUS AgxwValidateOneAllocationShadowPageLocked(") :
    MEMORY.index("#if 0 /* Superseded by sparse-record identity classification. */")
]
leaf_transaction = MEMORY[
    MEMORY.index("NTSTATUS AgxwPrepareAllocationLeafTransactionLocked(") :
    MEMORY.index("uint32_t AgxwAllocationLeafTransactionDirectValidCount(")
]
require(
    "agxw_pte_group_coalesce(" in leaf_preflight
    and "AgxwMemorySourceAliasBind(" not in leaf_preflight
    and "AgxwMemoryGatherSourcePageLocked(" not in leaf_preflight
    and "ntasi_agx_bo_shadow_bind(" not in leaf_preflight
    and "Phase 1: validate and classify the complete request" in leaf_transaction
    and "Phase 2: prove every live binding" in leaf_transaction
    and "Phase 3: prepare every representational fallback" in leaf_transaction
    and leaf_transaction.index("AgxwValidateOneAllocationShadowPageLocked(")
    < leaf_transaction.index("AgxwMemoryFallbackReserveLocked(")
    < leaf_transaction.index("AgxwMemorySourceAliasBind(")
    < leaf_transaction.index("AgxwMemoryGatherSourcePageLocked("),
    "request-wide semantic validation does not precede every fallback side effect",
)
create_allocation = MEMORY[
    MEMORY.index("static NTSTATUS AgxwCreateAllocationImpl(") :
    MEMORY.index("NTSTATUS AgxwCreateAllocation(")
]
require(
    "ExAllocatePool2(" in create_allocation
    and "sizeof(*allocation)" in create_allocation
    and "ShadowPages" not in create_allocation
    and "SourceAliases" not in create_allocation
    and "ShadowBackings" not in create_allocation
    and "ShadowLookupEntries" not in create_allocation,
    "direct allocations still allocate dense per-native-page shadow metadata",
)
fallback_pool = MEMORY[
    MEMORY.index("NTSTATUS AgxwInitializeAllocationFallbackPool(") :
    MEMORY.index("VOID AgxwDestroyAllocationFallbackPool(")
]
require(
    "AGXW_ALLOCATION_FALLBACK_CAPACITY" in fallback_pool
    and "AgxwMemoryShadowBackingAllocate(" in fallback_pool
    and "IoAllocateMdl(" in fallback_pool
    and "MmAllocateMappingAddress(" in fallback_pool
    and "AllocationLeafTransactionStorage" in fallback_pool
    and "STATUS_OBJECT_NAME_COLLISION" in fallback_pool,
    "fragmented fallback resources are not bounded, pre-reserved, and PA-unique",
)
shadow_lookup = MEMORY[
    MEMORY.index("static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(") :
    MEMORY.index("NTSTATUS AgxwSyncAllocationShadowPhysicalForGpuLocked(")
]
require(
    "AllocationShadowLookupBuckets" in shadow_lookup
    and "AgxwMemoryShadowLookupBucket(" in shadow_lookup
    and "AllocationList" not in shadow_lookup
    and "ShadowPageCount; page_index++" not in shadow_lookup,
    "submit shadow lookup still scans every allocation/native page",
)
require(
    "AgxwMemoryShadowLookupPublishCommittedLocked(" in MEMORY
    and "AgxwMemoryShadowLookupRemoveCommittedLocked(" in MEMORY
    and "PAGXW_ALLOCATION_FALLBACK_RECORD OldRecord" in MEMORY
    and "PAGXW_ALLOCATION_FALLBACK_RECORD PreparedRecord" in MEMORY
    and "AllocationShadowLookupBuckets" in HEADER,
    "sparse fallback publication is not indexed by embedded prepared records",
)
update = PAGING[PAGING.index("static NTSTATUS AgxwUpdatePageTable(") :]
require(
    "AgxwCommitAllocationLeafTransactionLocked(leaf_transaction);" in update
    and update.index("status = AgxwPrepareLeafEntries")
    < update.index("status = AgxwPageTableTransactionBeginLocked(")
    < update.index("status = AgxwPageTableTransactionPrepareCpuShadowLocked(")
    < update.index("AgxwCommitAllocationLeafTransactionLocked(leaf_transaction);")
    < update.index("AgxwPageTableTransactionCommitLocked(table_transaction);")
    < update.index("canonical_destination[index] = (LONG64)staged[index];"),
    "allocation leaf state or destination PTEs can publish before whole-request preparation",
)

apply_range = SUBMIT[
    SUBMIT.index("static NTSTATUS AgxwSubmitApplyShadowRangeLocked(") :
    SUBMIT.index("static NTSTATUS AgxwSubmitApplyOptionalShadowRangeLocked(")
]
require(
    "ntasi_agx_uat_walk(" in apply_range
    and "ntasi_agx_uat_perm_gpu(leaf)" in apply_range
    and "AgxwSyncAllocationShadowPhysicalForGpuLocked(" in apply_range
    and "AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(" in apply_range
    and "status != STATUS_NOT_FOUND && !NT_SUCCESS(status)" in apply_range
    and "AgxwSyncAllocationsToShadowLocked(" not in apply_range,
    "submit lacks bounded mixed direct/shadow ownership handling",
)

submit = SUBMIT[SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(") :]
require(
    "if (!AgxwQueueSubmitBackingHasWritebackLocked(backing))" in submit
    and "AllocationShadowGateBypassCount" in submit
    and "AgxwAcquireAllocationShadowSubmission(" in submit
    and "AgxwSyncAllocationsToShadowLocked(" not in submit,
    "direct work does not bypass the fallback-only submission gate",
)
require(
    "agxw_dma_fetch_command(" in submit
    and "AgxwSubmitSyncComputeExecutablesLocked(" in submit,
    "zero-copy removed command/executable validation instead of only copying",
)

dispatch = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomesOwned(") :
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomes(")
]
require(
    "AgxwSyncAllocationsForCpuLocked(" not in dispatch
    and "AgxwCompletionNotifyScheduler(" in dispatch,
    "completion still copies GPU output through the obsolete shadow",
)

display_copy = DISPLAY[
    DISPLAY.index("NTSTATUS AgxwCopyDisplayAllocationToFrameBuffer(") :
    DISPLAY.index("static BOOLEAN AgxwDisplayNotifyVsyncSynchronized(")
]
require(
    "AgxwCopyAllocationShadowToBufferLocked(" not in display_copy
    and "AgxwCopyApertureAllocationToBufferLocked(" in display_copy
    and "PrimaryAddress" in display_copy,
    "display scanout does not forward the exact VidMm aperture address",
)

aperture_copy = MEMORY[
    MEMORY.index("BOOLEAN AgxwCopyApertureAllocationToBufferLocked(") :
    MEMORY.index("BOOLEAN AgxwReferenceDisplayAllocation(")
]
require(
    "AperturePagePfns" in aperture_copy
    and "ApertureMappings" in aperture_copy
    and "AgxwAllocationFromDriverHandle(" in aperture_copy
    and "MmCopyMemory(" in aperture_copy
    and "mapping->Mdl" not in aperture_copy
    and "mapping->CpuAddress" not in aperture_copy,
    "deferred scanout does not use the lifetime-safe aperture PFN snapshot",
)

map_aperture = PAGING[
    PAGING.index("static NTSTATUS AgxwMapApertureSegment(") :
    PAGING.index("static NTSTATUS AgxwUnmapApertureSegment(")
]
unmap_aperture = PAGING[
    PAGING.index("static NTSTATUS AgxwUnmapApertureSegment(") :
    PAGING.index("static BOOLEAN AgxwNormalizeDxgkPteLocked(")
]
require(
    "AgxwApertureSnapshotMapLocked(" in map_aperture
    and "AgxwApertureSnapshotUnmapLocked(" in unmap_aperture
    and "AperturePagePfns" in HEADER,
    "MAP/UNMAP do not publish a persistent per-aperture PFN snapshot",
)

require(
    "ZcLeaf64KValidCount" in HEADER and "ZcLeaf4KValidCount" in HEADER,
    "live zero-copy page-size census disappeared",
)
require(
    "AllocationFallbackCapacity" in HEADER
    and "AllocationFallbackInUse" in HEADER
    and "AllocationFallbackHighWater" in HEADER
    and "AllocationFallbackExhaustions" in HEADER,
    "bounded fallback capacity/high-water/exhaustion diagnostics disappeared",
)

print("allocation-backing: OK (zero-metadata direct leaves + transactional sparse fallback)")
