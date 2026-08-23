#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Freeze the rolling render record and pre-rebuild TDR snapshot contract."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CONTRACT = (ROOT / "core" / "agxw_contract.h").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
WDDM = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
PROBE = (ROOT / "tools" / "agxw-memory-probe.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"render-tdr-snapshot: FAIL: {message}")


def body(text: str, start_token: str, end_token: str) -> str:
    start = text.index(start_token)
    end = text.index(end_token, start + len(start_token))
    return text[start:end]


require(
    "#define AGXW_PAGING_DIAGNOSTICS_VERSION 99u" in CONTRACT
    and "sizeof(struct agxw_paging_diagnostics) == 9472" in CONTRACT,
    "current public ABI identity is not pinned",
)
require(
    CONTRACT.index("reserved_v33_tail")
    < CONTRACT.index("render_tdr_generation")
    < CONTRACT.index("render_tdr_fragment_finalize_has_attachments"),
    "v34 fields do not append after the complete v33 prefix",
)
for token in (
    "AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET 0xb40u",
    "AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS 65u",
    "AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS 6u",
):
    require(token in CONTRACT, f"missing exact frozen-layout constant {token}")

materialized = body(
    SUBMIT,
    "static VOID AgxwSubmitDiagCaptureRenderMaterializedLocked(",
    "NTSTATUS AgxwSubmitCaptureLastRenderTdrLocked(",
)
clear = materialized.index(
    "InterlockedExchange(&Adapter->SubmitRenderGeneration, 0)")
micro = materialized.index("SubmitRenderTdrFragmentMicroDvaLow", clear)
topology = materialized.index(
    "AgxwSubmitDiagCaptureRenderTopologyLocked(", micro)
publish_barrier = materialized.index("KeMemoryBarrier();", topology)
generation_read = materialized.index("&Adapter->SubmitDiagGeneration", publish_barrier)
generation_publish = materialized.rindex("&Adapter->SubmitRenderGeneration")
require(
    clear < micro < topology < publish_barrier < generation_read
    < generation_publish,
    "rolling render generation is not cleared/replaced/published atomically",
)
require(
    "SubmitRenderGeneration, 0, 0) != 0" not in materialized,
    "obsolete first-render-only gate is still active",
)

snapshot = body(
    SUBMIT,
    "NTSTATUS AgxwSubmitCaptureLastRenderTdrLocked(",
    "static NTSTATUS AgxwSubmitScenesRollbackLocked(",
)
for token in (
    "AgxwQueueCaptureCompletionProgressLocked(",
    "work_dva + AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET",
    "micro_dva + UINT64_C(0x9c)",
    "micro_dva + UINT64_C(0x19c)",
    "micro_dva + UINT64_C(0x258)",
    "AgxwQueueCopyRetainedSubmissionRangeLocked(",
    "NTASI_AGX_MEMORY_FRAGMENT_WORK",
    "NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ",
    "&Adapter->TdrFirmwareHalted",
    "&Adapter->TdrDmaQuiesced",
    "SubmitRenderTdrFragmentWorkTail[index]",
    "SubmitRenderTdrFragmentAttachmentWord[index]",
):
    require(token in snapshot, f"TDR snapshot misses {token}")
for token in (
    "read_context.VmId = 0u",
    "source.vm_id = 0u",
    "agxw_dma_copy_from_gpu(",
):
    require(token not in snapshot, f"TDR snapshot still uses unsafe {token}")
snapshot_clear = snapshot.index(
    "InterlockedExchange(&Adapter->SubmitRenderTdrGeneration, 0)")
snapshot_barrier = snapshot.rindex("KeMemoryBarrier();")
snapshot_publish = snapshot.rindex(
    "&Adapter->SubmitRenderTdrGeneration, generation")
require(
    snapshot_clear < snapshot_barrier < snapshot_publish,
    "TDR generation is not the final atomic publication",
)

trusted = body(
    QUEUE,
    "int AgxwQueueCopyRetainedSubmissionRangeLocked(",
    "NTSTATUS AgxwQueueCaptureCompletionProgressLocked(",
)
for token in (
    "Role != NTASI_AGX_MEMORY_FRAGMENT_WORK",
    "Role != NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ",
    "heap_base = NTASI_AGX_HEAP_GPU_RO_BASE",
    "heap_end = NTASI_AGX_HEAP_GPU_RO_END",
    "heap_class = NTASI_AGX_HEAP_GPU_RO",
    "heap_base = NTASI_AGX_HEAP_PRIVATE_BASE",
    "heap_end = NTASI_AGX_HEAP_PRIVATE_END",
    "heap_class = NTASI_AGX_HEAP_PRIVATE",
    "Dva < heap_base",
    "end > heap_end",
    "&Adapter->TdrFirmwareHalted",
    "&Adapter->TdrDmaQuiesced",
    "state->PendingBacking[pending]",
    "NTASI_AGX_HEAP_TX_PUBLISHED",
    "NTASI_AGX_MEMORY_LIFETIME_SUBMISSION",
    "allocation->allocation.dva != binding->dva",
    "allocation->allocation.real_size != binding->reserved_size",
    "allocation->heap_class != heap_class",
    "binding->cpu_address != expected_cpu",
    "KeFlushIoBuffers(found_block->Backing.Mdl, TRUE, TRUE)",
):
    require(token in trusted, f"trusted TDR reader misses {token}")

halted = body(
    WDDM,
    "static NTSTATUS AgxwInPlaceTdrHaltedBoundary(",
    "static NTSTATUS AgxwTryInPlaceTdrRecovery(",
)
halt_proof = halted.index("&Adapter->TdrFirmwareHalted, 1")
halt_lock = halted.index("ExAcquirePushLockExclusive(&Adapter->DeviceLock)")
halt_freeze = halted.index("AgxwSubmitCaptureLastRenderTdrLocked(Adapter)")
halt_abandon = halted.index("AgxwCompletionAbandonAfterDmaStopLocked(")
require(
    halt_proof < halt_lock < halt_freeze < halt_abandon,
    "halted recovery does not freeze retained bytes before abandonment",
)

physical = body(
    WDDM,
    "static BOOLEAN AgxwQuiesceGpuDmaFailStop(\n"
    "    PAGXW_ADAPTER Adapter, BOOLEAN RetainPagingTerminals)\n{",
    "static VOID AgxwPersistTdrPagingDiagnostics(",
)
stop_proof = physical.index("&Adapter->TdrDmaQuiesced, 1")
physical_lock = physical.index(
    "ExAcquirePushLockExclusive(&Adapter->DeviceLock)", stop_proof)
physical_freeze = physical.index(
    "AgxwSubmitCaptureLastRenderTdrLocked(Adapter)", physical_lock)
physical_abandon = physical.index(
    "AgxwCompletionAbandonAfterDmaStopLocked(", physical_freeze)
require(
    stop_proof < physical_lock < physical_freeze < physical_abandon,
    "physical-stop recovery does not freeze retained bytes before abandonment",
)

reset = body(
    WDDM,
    "static NTSTATUS AgxwResetFromTimeout(",
    "static NTSTATUS AgxwRestartFromTimeout(",
)
require(
    "AgxwSubmitCaptureLastRenderTdrLocked(adapter)" not in reset,
    "Reset entry still performs a racy pre-halt kernel-DVA snapshot",
)

for token in (
    "SubmitRenderTdrGeneration",
    "SubmitRenderTdrFragmentWorkTail",
    "SubmitRenderTdrFragmentAttachmentWord",
    "SubmitRenderTdrFragmentFinalizeHasAttachments",
):
    require(token in HEADER and token in CAPS, f"KMD/Caps misses {token}")
for token in (
    "diagnostics.version >= 34u",
    "SUBMIT_RENDER_TDR generation=",
    "SUBMIT_RENDER_TDR_WORK_TAIL",
    "SUBMIT_RENDER_TDR_ATTACHMENT",
):
    require(token in PROBE, f"probe misses {token}")

print("render-tdr-snapshot: OK")
