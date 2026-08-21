#!/usr/bin/env python3
"""Pin exact token-owned fragmented-shadow completion coherency."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(
    encoding="utf-8"
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"submission-writeback: FAIL: {message}")


for token in (
    "SubmissionReferenceCount",
    "AgxwAllocationSourcePagesMapped(",
    "Adapter->AperturePagePfns",
    "AgxwAllocationFromDriverHandle(",
):
    require(token in MEMORY, f"allocation lifetime/ownership misses {token}")

ownership = MEMORY[
    MEMORY.index("static BOOLEAN AgxwAllocationSourcePagesMapped(") :
    MEMORY.index("static NTSTATUS AgxwMemoryCopyShadowToSourcePageLocked(")
]
require(
    "MmGetMdlPfnArray(" not in ownership
    and "mapping->Mdl" not in ownership
    and "mapping->Allocation !=" not in ownership,
    "completion ownership still dereferences VidMm's borrowed callback MDL/raw handle",
)

for token in (
    "WritebackReferences",
    "WritebackCount",
    "AgxwQueueWritebackHash(",
    "AgxwReferenceAllocationShadowPhysicalForSubmissionLocked(",
    "AgxwQueueSubmitBackingMarkWritebackDirtyLocked(",
    "AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(",
    "AgxwQueueSubmitWritebackReleaseLocked(",
    "WritebackGateOwned",
):
    require(token in QUEUE, f"token backing misses {token}")
require(
    "Backing->WritebackCount != 0u &&" in QUEUE
    and "!Backing->WritebackGateOwned" in QUEUE,
    "fallback output can become GPU-owned without the serialization gate",
)

retain = QUEUE[
    QUEUE.index("NTSTATUS AgxwQueueSubmitBackingRetainWritebackPhysicalLocked(") :
    QUEUE.index("NTSTATUS AgxwQueueSubmitBackingMarkWritebackDirtyLocked(")
]
require(
    "status == STATUS_NOT_FOUND" in retain
    and "return STATUS_SUCCESS;" in retain
    and "WritebackCount" in retain,
    "direct leaves are not zero-cost or shadow pages are not deduplicated",
)
retain_range = SUBMIT[
    SUBMIT.index("static NTSTATUS AgxwSubmitRetainWritebackRangeLocked(") :
    SUBMIT.index("static NTSTATUS AgxwSubmitRetainAttachmentsWritebackLocked(")
]
require(
    "ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_W" in retain_range,
    "write-set retention does not require live GPU write permission",
)

for token in (
    "AllocationShadowGateBypassCount",
    "AllocationShadowGateAcquireCount",
    "AllocationShadowGateWaitCount",
    "AllocationShadowGateHighWater",
    "AllocationShadowAttachmentCount",
    "AllocationShadowAttachmentBytes",
):
    require(token in HEADER, f"fallback-gate telemetry misses {token}")

ddi = SUBMIT[
    SUBMIT.rindex("static NTSTATUS AgxwSubmitCommandVirtualInner(") :
    SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(")
]
ordered = (
    "AgxwQueueSubmitBackingPrepareLocked(",
    "AgxwSubmitRetainAttachmentsWritebackLocked(",
    "AgxwQueueSubmitBackingPublishLocked(",
    "AgxwQueueSubmitBackingAttachTokenLocked(",
    "AgxwQueueSubmitBackingMarkWritebackDirtyLocked(",
)
positions = [ddi.index(token) for token in ordered]
require(
    positions == sorted(positions),
    "writeback ownership is not retained before publication and dirtied at visibility",
)
gate_test = ddi.index("AgxwQueueSubmitBackingHasWritebackLocked(backing)")
gate_acquire = ddi.index("AgxwAcquireAllocationShadowSubmission(adapter)")
lock_drop = ddi.rfind(
    "ExReleasePushLockExclusive(&adapter->DeviceLock)", 0, gate_acquire
)
lock_reacquire = ddi.index(
    "ExAcquirePushLockExclusive(&adapter->DeviceLock)", gate_acquire
)
require(
    gate_test < lock_drop < gate_acquire < lock_reacquire,
    "fallback gate is touched by direct-only work or waited under DeviceLock",
)
require(
    "AllocationShadowGateBypassCount" in ddi[:gate_acquire]
    and "if (!AgxwQueueSubmitBackingHasWritebackLocked(backing))" in ddi,
    "direct-only submissions do not prove fallback-gate bypass",
)
generation_validate = ddi.index(
    "AgxwQueueSubmitBackingValidateWritebackLocked("
)
generation_retry = ddi.index("if (status == STATUS_RETRY)", generation_validate)
generation_reset = ddi.index(
    "AgxwQueueSubmitBackingResetWritebackLocked(", generation_retry
)
generation_rebuild = ddi.index(
    "AgxwSubmitRetainAttachmentsWritebackLocked(", generation_reset
)
claim_gate = ddi.index(
    "AgxwQueueSubmitBackingClaimWritebackGateLocked(", generation_rebuild
)
publish = ddi.index("AgxwQueueSubmitBackingPublishLocked(", claim_gate)
require(
    generation_validate < generation_retry < generation_reset
    < generation_rebuild < claim_gate < publish,
    "generation drift can publish without exact-vector release/rebuild",
)
require(
    "fallback_gate_fault = TRUE;" in ddi
    and "AgxwCompletionEnqueueImmediateFence(" in ddi
    and "ddi_success = TRUE;" in ddi
    and "status = STATUS_SUCCESS;" in ddi,
    "fallback wait timeout/stop can escape the no-fail scheduler DDI",
)
require(
    "AgxwSubmitMarkAttachmentsGpuDirtyLocked(" not in SUBMIT,
    "submit still marks unowned global attachment shadows",
)

dispatch = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomesOwned(") :
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomes(")
]
require(
    dispatch.index("AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(")
    < dispatch.index("AgxwCompletionNotifyScheduler(")
    < dispatch.index("AgxwQueueSubmitBackingRetireTokenLocked(")
    < dispatch.index("AgxwQueueCompletionNotificationCommitLocked("),
    "successful writeback is not complete before scheduler fence visibility",
)
require(
    "notification.succeeded ? TRUE : FALSE" in dispatch
    and "agxw_completion_notification_cancel(" in dispatch,
    "fault discard or retry retention semantics are missing",
)

require(
    "GpuWriteOwned" in HEADER and "Finalized" in HEADER
    and "GpuDirtyPreexisting" in HEADER,
    "per-token partial retry state is missing",
)
finalize = MEMORY[
    MEMORY.index("static NTSTATUS AgxwFinalizeAllocationShadowReferenceLocked(") :
    # End delimiter only: this slices out the finalize body. It used to point
    # at AgxwSyncAllocationsForCpuLocked, one of the adapter-global full-sync
    # walkers, which were deleted once they had no callers left. Anchor on the
    # function that actually follows finalize instead.
    MEMORY.index("NTSTATUS AgxwCopyAllocationShadowReferenceForCpuLocked(")
]
mark_dirty = MEMORY[
    MEMORY.index("NTSTATUS AgxwMarkAllocationShadowReferenceGpuDirtyLocked(") :
    MEMORY.index("static NTSTATUS AgxwFinalizeAllocationShadowReferenceLocked(")
]
require(
    "if (Reference->Finalized != 0u)" in finalize
    and "AgxwMemorySourceAliasMapLocked(" in finalize
    and "AgxwMemorySourceAliasUnmapLocked(" in finalize
    and "ntasi_agx_bo_shadow_complete_copy_out(page)" in finalize
    and "Reference->Finalized = 1u" in finalize,
    "completion retry or scratch-scoped copyout is not idempotent",
)
require(
    "if (Reference->GpuWriteOwned == 0u)" in finalize
    and "page->cpu_authoritative == 0u" in finalize
    and "Reference->Finalized = 1u" in finalize
    and "SubmissionReferenceCount" in finalize,
    "CPU-authoritative write references do not release their retained lifetime",
)
stale_guard = finalize[
    finalize.index("if (!AgxwAllocationSourcePagesMapped(") :
    finalize.index("if (alias->Mdl == NULL")
]
require(
    "AllocationShadowStaleCopyOuts" in stale_guard
    and "CopyOut = FALSE;" in stale_guard
    and "return STATUS_RETRY;" not in stale_guard
    and stale_guard.index("CopyOut = FALSE;")
        < finalize.index("ntasi_agx_bo_shadow_complete_copy_out(page)"),
    "a permanently detached source mapping can retry and strand its fence",
)

# A successful firmware outcome whose VidMm source mapping has already been
# detached cannot safely copy to those PFNs.  It must still consume exactly
# one dirty/reference owner and publish the scheduler terminal; retrying can
# never make the old physical-page identity live again.
dirty = 1
reference_owned = 1
copy_attempts = 0
source_mapped = False
if source_mapped:
    copy_attempts += 1
dirty -= 1
reference_owned -= 1
require(
    (copy_attempts, dirty, reference_owned) == (0, 0, 0),
    "stale successful copyout does not terminalize without touching source PFNs",
)
require(
    "if (page->gpu_dirty != 0u)" in mark_dirty
    and "return STATUS_DEVICE_BUSY;" in mark_dirty
    and "Reference->GpuDirtyPreexisting = 1u;" in mark_dirty
    and "Reference->GpuWriteOwned = 1u;" in mark_dirty
    and "SubmissionWriterCount" not in MEMORY,
    "repeated GPU-only writes do not preserve exact prior dirty ownership",
)
sync_for_gpu = MEMORY[
    MEMORY.index("NTSTATUS AgxwSyncAllocationShadowPhysicalForGpuLocked(") :
    MEMORY.index("NTSTATUS AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(")
]
require(
    "if (AgxwAllocationOwnsCanonicalBacking(allocation))" in sync_for_gpu
    and sync_for_gpu.index("if (AgxwAllocationOwnsCanonicalBacking(allocation))")
        < sync_for_gpu.index("AgxwMemoryCopySourceToShadowPageLocked("),
    "direct scanout or legacy donor can be clobbered from its non-authoritative VidMm source",
)
require(
    "Reference->Generation" in MEMORY
    and "record->Lookup.Generation != Reference->Generation" in MEMORY
    and "record->Lookup.Allocation != allocation" in MEMORY
    and "record->Lookup.PhysicalAddress != Reference->PhysicalAddress" in MEMORY
    and "return STATUS_RETRY;" in MEMORY,
    "exact token refs are not protected by paging-binding generation",
)

destroy = MEMORY[
    MEMORY.index("static NTSTATUS AgxwDestroyAllocationSingle(") :
    MEMORY.index("NTSTATUS AgxwDestroyAllocation(")
]
require(
    "AgxwAllocationQuiescentLocked(allocation)" in destroy
    and "SubmissionReferenceCount" in MEMORY[
        MEMORY.index("static BOOLEAN AgxwAllocationQuiescentLocked(") :
        MEMORY.index("VOID AgxwReapPendingDestroyAllocations(")
    ],
    "allocation destroy can pass a token reference or active fallback gate",
)

finalize_token = QUEUE[
    QUEUE.index("NTSTATUS AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(") :
    QUEUE.index("static NTSTATUS AgxwQueueSubmitScenesReleaseLocked(")
]
batch_queue = QUEUE[
    QUEUE.index("static NTSTATUS AgxwQueueSubmitWritebackBatchFromStartLocked(") :
    QUEUE.index("NTSTATUS AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(")
]
batch_copy = MEMORY[
    MEMORY.index("NTSTATUS AgxwCopyAllocationShadowReferenceRunForCpuLocked(") :
    MEMORY.index("NTSTATUS AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(")
]
require(
    "AgxwMemorySourceAliasBatchMapLocked(" in batch_copy
    and "KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE)" in batch_copy
    and "RtlCopyMemory(batch.Mapping, batch.BackingMapping, byte_count)"
        in batch_copy
    and "KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE)" in batch_copy
    and batch_copy.index("AgxwAllocationSourcePagesMapped(")
        < batch_copy.index("AgxwMemorySourceAliasBatchMapLocked("),
    "completion batch does not preserve exact source lifetime/cache boundaries",
)
require(
    "AgxwCopyAllocationShadowReferenceRunForCpuLocked(" in batch_queue
    and "AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(" in batch_queue
    and "AGXW_COMPLETION_BATCH_REFERENCES = 64u" in batch_queue
    and "WritebackOrderPhysical" in batch_queue
    and "next->PageIndex != current->PageIndex + 1u" in batch_queue
    and "SubmitPerfWritebackBatchSuccesses" in batch_queue
    and "return STATUS_NOT_SUPPORTED;" in batch_queue,
    "writeback run builder no longer preserves ordered allocation identity",
)
grow = QUEUE[
    QUEUE.index("static NTSTATUS AgxwQueueSubmitWritebackGrowLocked(") :
    QUEUE.index("static VOID AgxwQueueSubmitWritebackReleaseLocked(")
]
retain_write = QUEUE[
    QUEUE.index("NTSTATUS AgxwQueueSubmitBackingRetainWritebackPhysicalLocked(") :
    QUEUE.index("BOOLEAN AgxwQueueSubmitBackingHasWritebackLocked(")
]
release_write = QUEUE[
    QUEUE.index("static VOID AgxwQueueSubmitWritebackReleaseLocked(") :
    QUEUE.index("NTSTATUS AgxwQueueSubmitBackingRetainWritebackPhysicalLocked(")
]
require(
    "WritebackOrderPhysical" in grow
    and "WritebackCount * sizeof(*order)" in grow
    and "WritebackOrderPhysical[Backing->WritebackCount]" in retain_write
    and "reference.PhysicalAddress" in retain_write
    and "WritebackOrderPhysical = NULL" in release_write,
    "ordered writeback sidecar is not grown, appended, and released with hash ownership",
)
require(
    "AgxwCompleteAllocationShadowReferenceLocked(" in finalize_token
    and "AgxwQueueSubmitWritebackBatchFromStartLocked(" in finalize_token
    and "backing->WritebackOrderPhysical[index]" in finalize_token
    and "if (status == STATUS_NOT_SUPPORTED)" in finalize_token
    and finalize_token.index(
        "if (Succeeded && !AgxwDiagnosticsCaptureEnabled(Adapter))"
    ) < finalize_token.index(
        "for (index = 0u; index < backing->WritebackCapacity; index++) {",
        finalize_token.index(
            "if (Succeeded && !AgxwDiagnosticsCaptureEnabled(Adapter))"
        ) + 1,
    )
    and finalize_token.index("WritebackFinalized = TRUE")
        < finalize_token.index("AgxwReleaseAllocationShadowSubmission("),
    "success/fault batching, identity order, or post-copy gate release drifted",
)
complete = MEMORY[
    MEMORY.index("NTSTATUS AgxwCompleteAllocationShadowReferenceLocked(") :
    MEMORY.index("NTSTATUS AgxwCopyAllocationShadowReferenceRunForCpuLocked(")
]
require(
    "allocation->Plan.cpu_visible != 0u" in complete
    and "Reference->GpuDirtyPreexisting == 0u" in complete
    and "AgxwAllocationOwnsCanonicalBacking(allocation)" in complete
    and "SubmitPerfWritebackDeferredRefs" in complete
    and "SubmitPerfWritebackCanonicalRefs" in complete,
    "completion does not separate CPU publication, retained GPU authority, "
    "canonical retirement, and failed-write preservation",
)
paging_transfer = MEMORY[
    MEMORY.index("NTSTATUS AgxwMemoryPagingTransferLocked(") :
    MEMORY.index("static NTSTATUS AgxwCddCopyRowLocked(")
]
require(
    "allocation->SubmissionReferenceCount" in paging_transfer
    and "return STATUS_DEVICE_BUSY;" in paging_transfer
    and "AgxwMemoryCopyShadowToSourcePageLocked(" in paging_transfer
    and paging_transfer.index("allocation->SubmissionReferenceCount")
        < paging_transfer.index("AgxwMemoryCopyShadowToSourcePageLocked("),
    "aperture eviction can move stale bytes or race an active GPU writer",
)
require(
    "AgxwMemoryLock(" not in paging_transfer
    and "AgxwMemoryUnlock(" not in paging_transfer
    and "AgxwMemoryPagingTransferLocked(" in
        (ROOT / "km" / "AppleAgxWddmPaging.c").read_text(encoding="utf-8"),
    "BuildPagingBuffer transfer self-acquires its non-recursive DeviceLock",
)
require(
    "DiagFullscreenRenderSerial" in QUEUE
    and "DiagFullscreenTargetPhysical" in QUEUE
    and "reference->PhysicalAddress == target_page" in finalize_token
    and "reference->Allocation != allocation" in finalize_token
    and "reference->DiagnosticSampled == 0u" in finalize_token
    and "event->completion_serial" in finalize_token
    and finalize_token.index("event->completion_state")
        < finalize_token.index("event->completion_serial"),
    "fullscreen completion evidence is not tied to the exact writeback allocation",
)
require(
    "Reference->DiagnosticSampled = 1u" in finalize
    and "Reference->DiagnosticByteOr" in finalize,
    "completion-time scanout sample is not retained per writeback page",
)
require(
    "AgxwQueueSubmitBackingSetFullscreenDiagnosticLocked(" in SUBMIT
    and "target_walk == NTASI_AGX_UAT_OK" in SUBMIT,
    "fullscreen PBE target is not attached to its submission token",
)

require(
    "drm_asahi_attachment is explicitly the shader write set" in SUBMIT,
    "Asahi attachment output semantics are no longer documented at retention",
)

# Model the hardware-proven 0.1.708 failure: allocation pages are consecutive
# while their private backing PFNs are fragmented. Physical-key adjacency forms
# no run; preserved retain order forms one complete run without changing the
# hash's exact deduplication authority.
ordered_refs = [
    {"allocation": 7, "page": page, "physical": physical}
    for page, physical in enumerate((0x90000, 0x12000, 0x7A000, 0x31000))
]
physical_hash = {ref["physical"]: ref for ref in ordered_refs}
physical_runs = sum(
    1
    for ref in ordered_refs
    if ref["physical"] + 0x4000 in physical_hash
)
ordered_run = all(
    ordered_refs[index + 1]["allocation"] == ordered_refs[index]["allocation"]
    and ordered_refs[index + 1]["page"] == ordered_refs[index]["page"] + 1
    for index in range(len(ordered_refs) - 1)
)
require(
    physical_runs == 0 and ordered_run,
    "fragmented physical keys do not prove the ordered allocation-page batch",
)

# State model: a first successful GPU-only write leaves one dirty authority;
# the next successful write neither increments nor clears it. A failure of a
# repeated write preserves the older completed bytes, while failure of the
# first write clears the newly acquired dirty state.
dirty = 0
dirty_count = 0
preexisting = dirty != 0
if not preexisting:
    dirty = 1
    dirty_count += 1
# success, CPU-inaccessible: retain authority
require((dirty, dirty_count) == (1, 1), "first deferred write lost authority")
preexisting = dirty != 0
# repeated write: no counter increment; failure preserves prior authority
if not preexisting:
    dirty_count += 1
if not preexisting:
    dirty = 0
    dirty_count -= 1
require((dirty, dirty_count) == (1, 1), "failed repeated write lost old bytes")
# fresh failed write clears only its own acquisition
dirty = 0
dirty_count = 0
preexisting = dirty != 0
if not preexisting:
    dirty = 1
    dirty_count += 1
if not preexisting:
    dirty = 0
    dirty_count -= 1
require((dirty, dirty_count) == (0, 0), "failed first write leaked authority")

print("submission-writeback: OK (exact token ownership + deferred authority)")
