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
ADAPTER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"allocation-zero-copy: FAIL: {message}")


require(
    "info->Alignment = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE" in MEMORY
    and "info->MinimumPageSize" not in MEMORY
    and "info->RecommendedPageSize" not in MEMORY
    and "seg->Flags.Use64KBPages = 1" in CAPS
    and "seg->Flags.CpuVisible" not in CAPS
    and "seg->Flags.CacheCoherent = 0" in CAPS
    and "mmu->CacheCoherentMemorySupported = 0" in CAPS
    and "caps->PresentationCaps.NoCacheCoherentApertureMemory = 1" in CAPS,
    "the WDDM 2.0 allocation/segment contract is not byte-aligned 64 KiB",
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
    and "!Allocation->Plan.primary" in leaf_preflight
    and leaf_preflight.rindex("agxw_pte_group_coalesce(")
    < leaf_preflight.index("!Allocation->Plan.primary")
    < leaf_preflight.rindex("*Direct = TRUE;")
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
require(
    "PrimaryAddress == 0" in MEMORY
    and "allocation-owned physical identity for every native page" in MEMORY
    and "ordinary allocations retain the zero-copy direct encoding" in MEMORY,
    "shared primaries can still leave holes in the complete direct-scanout ledger",
)

gather = MEMORY[
    MEMORY.index("static NTSTATUS AgxwMemoryGatherSourcePageLocked(") :
    MEMORY.index("static NTSTATUS AgxwMemoryCopySourceIntoShadowLocked(")
]
require(
    "AgxwMemorySourceAliasMatches(Alias, SourcePa)" in gather
    and "KeFlushIoBuffers(Alias->Mdl, FALSE, TRUE)" in gather
    and "AgxwMemorySourceAliasMapLocked(" in gather
    and "AgxwMemorySourceAliasUnmapLocked(" in gather
    and gather.index("AgxwMemorySourceAliasMapLocked(")
    < gather.index("RtlCopyMemory(")
    < gather.index("AgxwMemorySourceAliasUnmapLocked(")
    and "MmCopyMemory(" not in gather
    and "MM_COPY_MEMORY_PHYSICAL" not in gather,
    "fragmented source gather can bypass dirty CPU cache lines",
)
direct_copy = MEMORY[
    MEMORY.index("static NTSTATUS AgxwMemoryCopySourceIntoShadowLocked(") :
    MEMORY.index("static NTSTATUS AgxwMemoryCopySourceToShadowPageLocked(")
]
require(
    "AgxwMemorySourceAliasMatches(Alias, SourcePa)" in direct_copy
    and "KeFlushIoBuffers(Alias->Mdl, FALSE, TRUE)" in direct_copy
    and "AgxwMemorySourceAliasMapLocked(" in direct_copy
    and "Backing->CpuAddress" in direct_copy
    and "RtlCopyMemory(" in direct_copy
    and "AgxwMemorySourceAliasUnmapLocked(" in direct_copy
    and "KeFlushIoBuffers(Backing->Mdl, FALSE, TRUE)" in direct_copy
    and "Adapter->AllocationShadowStaging" not in direct_copy
    and direct_copy.index("AgxwMemorySourceAliasMapLocked(")
    < direct_copy.index("RtlCopyMemory(")
    < direct_copy.index("AgxwMemorySourceAliasUnmapLocked(")
    < direct_copy.index("KeFlushIoBuffers(Backing->Mdl, FALSE, TRUE)"),
    "submit shadow sync reintroduced the adapter staging bounce or lost cache ordering",
)
require(
    "static ULONG_PTR AgxwSubmitDrainCpuWriteBuffersIpi(" in SUBMIT
    and "KeFlushWriteBuffer();" in SUBMIT
    and "KeIpiGenericCall(AgxwSubmitDrainCpuWriteBuffersIpi, 0u)" in SUBMIT
    and "&adapter->AllocationFallbackInUse" in SUBMIT
    and SUBMIT.index("KeIpiGenericCall(AgxwSubmitDrainCpuWriteBuffersIpi, 0u)")
    < SUBMIT.index(
        "status = AgxwSubmitApplyShadowRangeLocked(\n"
        "        adapter, &source,\n"
        "        (uint64_t)pSubmitCommand->DmaBufferVirtualAddress"
    ),
    "fragmented submit does not drain remote CPU write-combine buffers once before gathering",
)
require(
    "ExAllocatePool" not in leaf_transaction
    and "IoAllocateMdl" not in leaf_transaction
    and "MmAllocateMappingAddress" not in leaf_transaction
    and "MmAllocatePagesForMdl" not in leaf_transaction,
    "BuildPagingBuffer fallback transaction still performs a fallible allocation",
)
create_allocation = MEMORY[
    MEMORY.index("static NTSTATUS AgxwCreateAllocationImpl(") :
    MEMORY.index("NTSTATUS AgxwCreateAllocation(")
]
require(
    "ExAllocatePool2(" in create_allocation
    and "sizeof(*allocation)" in create_allocation
    and "AgxwMemoryPrimaryArenaReserve(" in create_allocation
    and "AgxwMemoryFallbackRecordsProvision(" in create_allocation
    and "AgxwMemoryPrimaryArenaAttach(" in create_allocation
    and create_allocation.index("AgxwMemoryPrimaryArenaReserve(")
    < create_allocation.index("AgxwMemoryFallbackRecordsProvision(")
    < create_allocation.index("AgxwMemoryPrimaryArenaAttach(")
    and create_allocation.index("AgxwMemoryFallbackRecordsProvision(")
    < create_allocation.index("adapter->AllocationList = allocation")
    and "AgxwMemoryDestroyAllocationFallbackAdmission(" in create_allocation,
    "CreateAllocation does not legally admit every possible fragmented leaf before publication",
)
fallback_provision = MEMORY[
    MEMORY.index("static NTSTATUS AgxwMemoryFallbackRecordsProvision(") :
    MEMORY.index("static VOID AgxwMemoryDestroyAllocationFallbackAdmission(")
]
require(
    "PAGXW_ADAPTER Adapter" in fallback_provision
    and "block->Adapter = Adapter" in fallback_provision
    and "RecordCount > Adapter->BackingPoolPageCount" in fallback_provision
    and "status = AgxwBackingPoolLease(" in fallback_provision
    and fallback_provision.count("AgxwBackingPoolLease(") == 2
    and "if (block->PoolCacheType == MmCached)" in fallback_provision
    and "AgxwBackingPoolElasticAllocate(" in fallback_provision
    and "block->ElasticCpuPages" in fallback_provision
    and "block->PhysicalPages, &lease_cpu," in fallback_provision
    and "block->ElasticCpuPages);" in fallback_provision
    and fallback_provision.index("AgxwBackingPoolElasticAllocate(")
    < fallback_provision.rindex("AgxwBackingPoolLease(")
    and "block->PoolCacheType, FALSE" in fallback_provision
    and "MmNonCached, FALSE" in fallback_provision
    and "block->PoolLeaseActive = TRUE" in fallback_provision
    and "block->PoolFirstPage" in fallback_provision
    and "Adapter->BackingPoolHeader.data_base" in fallback_provision
    and "block->PoolCacheType = Owner->Plan.cached" in fallback_provision
    and "(PUCHAR)lease_cpu" in fallback_provision
    and "MmInitializeMdl(" in fallback_provision
    and "MDL_PAGES_LOCKED" in fallback_provision
    and "MmAllocatePagesForMdl" not in fallback_provision
    and "MmAllocateMappingAddress" not in fallback_provision
    and "IoAllocateMdl(" not in fallback_provision,
    "allocation admission lacks elastic-first cached backing, reserved noncached scanout capacity, or synthetic leaf MDLs",
)
primary_reserve = MEMORY[
    MEMORY.index("static NTSTATUS AgxwMemoryPrimaryArenaReserve(") :
    MEMORY.index("static NTSTATUS AgxwMemoryPrimaryArenaAttach(")
]
primary_attach = MEMORY[
    MEMORY.index("static NTSTATUS AgxwMemoryPrimaryArenaAttach(") :
    MEMORY.index("static VOID AgxwMemoryPrimaryArenaReleaseReservation(")
]
require(
    "AllocationPrimaryArenaFaultMode" in primary_reserve
    and "Allocation->PrimaryArenaReserved = TRUE" in primary_reserve
    and "record->Backing.Mdl" in primary_attach
    and "record->Alias.Mdl" in primary_attach
    and "MmAllocatePagesForMdl" not in create_allocation
    and "MmAllocateMappingAddress" not in create_allocation,
    "primary CreateAllocation does not use the same allocation-owned AGBP lease",
)

remove_ready = MEMORY[
    MEMORY.index("NTSTATUS AgxwValidateAllocationRemoveReadyLocked(") :
    MEMORY.index("static VOID AgxwLeafTransactionSavePreparedBytes(")
]
remove_device = ADAPTER[
    ADAPTER.index("static NTSTATUS AgxwRemoveDevice(") :
    ADAPTER.index("static VOID AgxwUnload(")
]
stop_device = ADAPTER[
    ADAPTER.index("static NTSTATUS AgxwStopDevice(") :
    ADAPTER.index("static NTSTATUS AgxwRemoveDevice(")
]
require(
    "Adapter->AllocationList != NULL" in remove_ready
    and "Adapter->AllocationShadowLookupCount != 0u" in remove_ready
    and "AcceptedSubmissionCount" in remove_ready
    and "SubmissionPublicationInFlight" in remove_ready
    and "AllocationShadowSubmissionOwned" in remove_ready
    and "BackingPoolLeaseCount" in remove_ready
    and "BackingPoolLeasedPages" in remove_ready
    and "AllocationSourceAliasScratchMask" in remove_ready
    and "RtlNumberOfSetBits" in remove_ready
    and "AgxwValidateAllocationRemoveReadyLocked(adapter)" in remove_device
    and remove_device.index("AgxwValidateAllocationRemoveReadyLocked(adapter)")
    < remove_device.index("AgxwDestroyPagingState(adapter)")
    and "AgxwDestroyPagingState" not in stop_device
    and "AgxwDestroyBackingPool(adapter)" in remove_device,
    "Remove can free primary backing before allocation/submission drain proof",
)
fallback_pool = MEMORY[
    MEMORY.index("NTSTATUS AgxwInitializeAllocationFallbackPool(") :
    MEMORY.index("VOID AgxwDestroyAllocationFallbackPool(")
]
require(
    "AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY" in fallback_pool
    and "AGXW_PAGING_MAX_STAGED_ENTRIES" in MEMORY
    and '"fallback scratch must cover the largest paging transaction"'
    in MEMORY
    and '"fallback transaction byte capacity overflow"' in MEMORY
    and "AgxwMemoryFallbackRecordsProvision(" in fallback_pool
    and "AllocationLeafTransactionStorage" in fallback_pool
    and "AllocationLeafTransactionStaging" in fallback_pool
    and "staging_size" in fallback_pool
    and "MmAllocatePagesForMdl" not in fallback_pool
    and "AllocationFallbackArena" not in MEMORY
    and "AllocationFallbackArena" not in HEADER,
    "replacement scratch is not a largest-request CPU-only transaction reserve",
)
fallback_reserve = MEMORY[
    MEMORY.index("static PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackReserveLocked(") :
    MEMORY.index("NTSTATUS AgxwInitializeAllocationFallbackPool(")
]
require(
    "&Allocation->FallbackRecords[PageIndex]" in fallback_reserve
    and fallback_reserve.index("record = &Allocation->FallbackRecords[PageIndex]")
    < fallback_reserve.index("for (index = 0u;")
    and "AllocationFallbackExhaustions" in fallback_reserve,
    "paging does not consume the admitted allocation record before bounded replacement scratch",
)
commit = MEMORY[
    MEMORY.index("VOID AgxwCommitAllocationLeafTransactionLocked(") :
    MEMORY.index(
        "static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(",
        MEMORY.index("VOID AgxwCommitAllocationLeafTransactionLocked("),
    )
]
alias_adopt = MEMORY[
    MEMORY.index("static VOID AgxwMemorySourceAliasAdoptCommitted(") :
    MEMORY.index("static NTSTATUS AgxwMemoryGatherSourcePageLocked(")
]
require(
    "old_record->Backing.CpuAddress" in commit
    and "adapter->AllocationLeafTransactionStaging" in commit
    and "AgxwMemorySourceAliasAdoptCommitted(" in commit
    and "old_record->Alias = publish_record->Alias" not in commit
    and "publish_record->Alias = old_alias" not in commit
    and "old_record->Backing = publish_record->Backing" not in commit
    and "AgxwMemoryFallbackReleaseCommittedLocked(" in commit,
    "replacement does not atomically copy CPU scratch into the stable allocation backing",
)
require(
    "destination_mdl = Destination->Mdl" in alias_adopt
    and "prepared_mdl = Prepared->Mdl" in alias_adopt
    and "Destination->Mdl == Prepared->Mdl" in alias_adopt
    and alias_adopt.index("AgxwMemorySourceAliasRelease(Destination)")
    < alias_adopt.index("AgxwMemorySourceAliasBind(")
    < alias_adopt.index("AgxwMemorySourceAliasRelease(Prepared)")
    and "Destination->Mdl != destination_mdl" in alias_adopt
    and "Prepared->Mdl != prepared_mdl" in alias_adopt
    and "ReservedAddress" not in alias_adopt
    and "CpuAddress" not in alias_adopt
    and "*Destination = *Prepared" not in alias_adopt
    and "*Prepared =" not in alias_adopt,
    "commit can move record-owned MDL identity across alias lifetimes",
)
phase3 = leaf_transaction[
    leaf_transaction.index("Phase 3: prepare every representational fallback") :
    leaf_transaction.index("for (index = 0u; index < GroupCount; index++)\n        EncodedPtes[index]")
]
require(
    "AgxwLeafTransactionSavePreparedBytes(Adapter, index);" in phase3
    and "AgxwAllocationLeafTransactionFaultInjected(Adapter)" in phase3
    and phase3.index("AgxwAllocationLeafTransactionFaultInjected(Adapter)")
    < phase3.index("AgxwMemoryFallbackReserveLocked(")
    and "PreparedRecord->Backing.CpuAddress" not in phase3
    and "old_record->Backing.CpuAddress" not in phase3
    and "canonical->CpuAddress" in phase3
    and "Adapter->AllocationShadowStaging" in phase3
    and "AgxwAllocationOwnsCanonicalBacking(allocation)" in phase3,
    "fallible preparation can modify an allocation's live or admitted backing before commit",
)
require(
    "AllocationLeafTransactionFaultAfter" in HEADER
    and "AllocationLeafTransactionPrepareOrdinal" in HEADER
    and "agxw_page_table_transaction_fault_hit(" in MEMORY
    and "AgxwAbortAllocationLeafTransactionLocked(transaction);" in leaf_transaction,
    "deterministic kth-record fallback failure cannot prove request-wide rollback",
)
shadow_lookup_definition = MEMORY.index(
    "static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(",
    MEMORY.index("static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(") + 1,
)
shadow_lookup = MEMORY[
    shadow_lookup_definition :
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
    SUBMIT.index("static NTSTATUS AgxwSubmitApplyShadowRangePolicyLocked(") :
    SUBMIT.index("static NTSTATUS AgxwSubmitApplyOptionalShadowRangeLocked(")
]
require(
    "ntasi_agx_uat_walk_cached(" in apply_range
    and "struct ntasi_agx_uat_walk_cache walk_cache" in apply_range
    and "ntasi_agx_uat_perm_gpu(leaf)" in apply_range
    and "AgxwLookupAllocationShadowPhysicalLocked(" in apply_range
    and "AgxwSyncAllocationShadowRunForGpuLocked(" in apply_range
    and "run_pages++" in apply_range
    and "AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(" in apply_range
    and "if (status == STATUS_NOT_FOUND)" in apply_range
    and "AgxwFlushDirectPhysicalForDeviceLocked(" in apply_range
    and "AgxwSyncAllocationsToShadowLocked(" not in apply_range,
    "submit lacks bounded mixed direct/shadow coherency handling",
)

direct_flush = MEMORY[
    MEMORY.index("NTSTATUS AgxwFlushDirectPhysicalForDeviceLocked(") :
    MEMORY.index("NTSTATUS AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(")
]
require(
    "AGXW_DIRECT_FLUSH_MDL flush_mdl" in direct_flush
    and "MmInitializeMdl(mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE)" in direct_flush
    and "MmGetMdlPfnArray(mdl)" in direct_flush
    and "MdlFlags |= MDL_PAGES_LOCKED" in direct_flush
    and "MmMapLockedPagesSpecifyCache(" in direct_flush
    and "MdlMappingNoExecute" in direct_flush
    and "mapped_address == NULL" in direct_flush
    and "KeFlushIoBuffers(" in direct_flush
    and "DeviceWritesMemory, TRUE" in direct_flush
    and "KeMemoryBarrier();" in direct_flush
    and "MmUnmapLockedPages(mapped_address, mdl)" in direct_flush,
    "direct UMA leaves lack exact PFN cache maintenance before GPU access",
)

submit = SUBMIT[
    SUBMIT.rindex("static NTSTATUS AgxwSubmitCommandVirtualInner(") :
    SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(")
]
require(
    "if (!AgxwQueueSubmitBackingHasWritebackLocked(backing))" in submit
    and "AllocationShadowGateBypassCount" in submit
    and "AgxwAcquireAllocationShadowSubmission(" in submit
    and "AgxwSyncAllocationsToShadowLocked(" not in submit,
    "direct work does not bypass the fallback-only submission gate",
)
require(
    "agxw_dma_fetch_command(" in submit
    and "AgxwSubmitSyncComputeExecutablesLocked(" in submit
    and submit.count("AgxwSubmitSyncRenderMetaExecutablesLocked(") == 2,
    "zero-copy removed command/executable validation instead of only copying",
)

render_meta_sync = SUBMIT[
    SUBMIT.index("static NTSTATUS AgxwSubmitSyncOneRenderMetaPipelineLocked(") :
    SUBMIT.index("static NTSTATUS AgxwSubmitRetainWritebackRangeLocked(")
]
require(
    "AgxwSubmitDiagUscShaderOffset(pipeline_words)" in render_meta_sync
    and "AgxwSubmitDiagUscTextureRange(" in render_meta_sync
    and "descriptor_count == 0u" in render_meta_sync
    and render_meta_sync.count("AgxwSubmitApplyUscShadowRangeLocked(") == 2
    and render_meta_sync.count("AgxwSubmitApplyShadowRangeLocked(") == 1
    and "if (!code_nonzero)" in render_meta_sync
    and "13u + PipelineIndex" in render_meta_sync
    and "15u + PipelineIndex" in render_meta_sync
    and render_meta_sync.count("AgxwSubmitDiagCaptureRenderBlock(") == 2
    and "STATUS_INVALID_IMAGE_FORMAT" in render_meta_sync,
    "render BG/EOT synchronization lacks linked validation or pre-rejection wire evidence",
)
first_compute_sync = submit.index("AgxwSubmitSyncComputeExecutablesLocked(")
first_render_sync = submit.index("AgxwSubmitSyncRenderMetaExecutablesLocked(")
second_compute_sync = submit.index(
    "AgxwSubmitSyncComputeExecutablesLocked(", first_compute_sync + 1
)
second_render_sync = submit.index(
    "AgxwSubmitSyncRenderMetaExecutablesLocked(", first_render_sync + 1
)
require(
    first_compute_sync < first_render_sync < second_compute_sync < second_render_sync,
    "linked render executable synchronization is missing from initial or post-gate revalidation",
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

require(
    "AgxwCopyDisplayAllocationToFrameBuffer(" not in DISPLAY,
    "display still publishes frames by copying into the inherited framebuffer",
)

aperture_copy = MEMORY[
    MEMORY.index("BOOLEAN AgxwCopyApertureAllocationToBufferLocked(") :
    MEMORY.index("BOOLEAN AgxwReferenceDisplayAllocation(")
]
aperture_copy_entry = aperture_copy[
    : aperture_copy.index(
        "resolve_status = AgxwResolveDisplayApertureOffsetLocked("
    )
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
require(
    "KeGetCurrentIrql() > APC_LEVEL" in aperture_copy_entry
    and "KeGetCurrentIrql() != PASSIVE_LEVEL" not in aperture_copy_entry,
    "inherited-framebuffer copy rejects its APC_LEVEL fast-mutex caller",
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

print("allocation-backing: OK (direct leaves + admitted transactional fallback)")
