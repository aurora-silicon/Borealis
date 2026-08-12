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
    "SubmissionWriterCount",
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

ddi = SUBMIT[SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(") :]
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
    < dispatch.index("AgxwQueueCompletionNotificationCommitLocked(")
    < dispatch.index("AgxwQueueSubmitBackingRetireTokenLocked("),
    "successful writeback is not complete before scheduler fence visibility",
)
require(
    "notification.succeeded ? TRUE : FALSE" in dispatch
    and "agxw_completion_notification_cancel(" in dispatch,
    "fault discard or retry retention semantics are missing",
)

require(
    "GpuWriteOwned" in HEADER and "Finalized" in HEADER,
    "per-token partial retry state is missing",
)
finalize = MEMORY[
    MEMORY.index("static NTSTATUS AgxwFinalizeAllocationShadowReferenceLocked(") :
    MEMORY.index("NTSTATUS AgxwSyncAllocationsForCpuLocked(")
]
require(
    "if (Reference->Finalized != 0u)" in finalize
    and "InterlockedDecrement(&alias->SubmissionWriterCount)" in finalize
    and "writers == 0" in finalize
    and "Reference->Finalized = 1u" in finalize,
    "completion retry or overlapping-writer retirement is not idempotent",
)
require(
    "Reference->Generation" in MEMORY
    and "record->Lookup.Generation != Reference->Generation" in MEMORY
    and "record->Lookup.Allocation != allocation" in MEMORY
    and "record->Lookup.PhysicalAddress != Reference->PhysicalAddress" in MEMORY
    and "return STATUS_RETRY;" in MEMORY,
    "exact token refs are not protected by paging-binding generation",
)

destroy = MEMORY[MEMORY.index("NTSTATUS AgxwDestroyAllocation(") :]
require(
    "SubmissionReferenceCount" in destroy
    and "AllocationShadowSubmissionOwned" in destroy,
    "allocation destroy can pass a token reference or active fallback gate",
)

finalize_token = QUEUE[
    QUEUE.index("NTSTATUS AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(") :
    QUEUE.index("static NTSTATUS AgxwQueueSubmitScenesReleaseLocked(")
]
require(
    "Succeeded ?" in finalize_token
    and "AgxwCopyAllocationShadowReferenceForCpuLocked(" in finalize_token
    and "AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(" in finalize_token
    and finalize_token.index("WritebackFinalized = TRUE")
        < finalize_token.index("AgxwReleaseAllocationShadowSubmission("),
    "success/fault finalization or post-copy gate release drifted",
)

require(
    "drm_asahi_attachment is explicitly the shader write set" in SUBMIT,
    "Asahi attachment output semantics are no longer documented at retention",
)

print("submission-writeback: OK (exact token ownership + pre-fence copyout)")
