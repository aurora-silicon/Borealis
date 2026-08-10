#!/usr/bin/env python3
"""Static lifetime contract for the WDDM SubmitCommandVirtual path."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
CORE = (ROOT / "core" / "agxw_submit.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"check-submit-ddi: {message}")


require(
    "AGXW_UNIMPLEMENTED_DDI(AgxwSubmitCommandVirtual" not in DRIVER,
    "SubmitCommandVirtual is still the refusal stub",
)
require(
    "init.DxgkDdiSubmitCommandVirtual = AgxwSubmitCommandVirtual;" in DRIVER,
    "SubmitCommandVirtual is not registered",
)
require(
    "NTSTATUS AgxwSubmitCommandVirtual(" in HEADER,
    "the typed DDI declaration is missing",
)

tokens = (
    "AgxwResolveUserUatCpuSpanLocked(",
    "AgxwResolveGpuReadbackCpuSpanLocked(",
    "InterlockedCompareExchange(&adapter->PagingPoisoned",
    "AgxwResolveSubmitContextLocked(",
    "NTASI_AGX_RESOURCE_TTBS",
    "AgxwQueueQueryPriorEventsLocked(",
    "agxw_dma_fetch_command(",
    "agxw_submit_preflight_build(",
    "ntasi_agx_submission_memory_plan_build(",
)
for token in tokens:
    require(token in SUBMIT, f"missing submit boundary token: {token}")

ddi = SUBMIT[SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(") :]
ordered = (
    "ExAcquirePushLockExclusive(&adapter->DeviceLock)",
    "AgxwResolveSubmitContextLocked(",
    "AgxwQueueQueryPriorEventsLocked(",
    "agxw_dma_fetch_command(",
    "agxw_submit_preflight_build(",
    "ntasi_agx_submission_memory_plan_build(",
)
positions = [ddi.index(token) for token in ordered]
require(positions == sorted(positions), "submit operations escape DeviceLock order")
require(
    "AgxwQueueMarkFirmwareObserved(" in SUBMIT
    and "ntasi_agx_queue_prepare(" not in SUBMIT,
    "submit does not mark the exact accepted-transport visibility boundary",
)
ddi_returns = re.findall(r"\breturn\s+([^;]+);", ddi)
require(
    ddi_returns == [
        "STATUS_SUCCESS",
        "STATUS_INVALID_PARAMETER",
        "STATUS_SUCCESS",
        "STATUS_INVALID_PARAMETER",
    ],
    f"SubmitCommandVirtual exposes forbidden returns: {ddi_returns}",
)
require(
    "Submit->Flags.ContextSwitch" in SUBMIT
    and "Submit->Flags.Resubmission" in SUBMIT
    and "Submit->Flags.Paging" in SUBMIT
    and "if (pure_paging)" in SUBMIT
    and "dxgkrnl owns their exact shape" in SUBMIT
    and "Submit->DmaBufferSize != 0u" in SUBMIT
    and "AgxwCompletionEnqueueImmediateFence(" in SUBMIT,
    "paging/ContextSwitch/Resubmission scheduler packets are rejected",
)
require(
    "Submit->Flags.Value != expected.Value" not in SUBMIT
    and "free to carry incidental command flags" in SUBMIT,
    "paging packets are still rejected for scheduler-owned incidental flags",
)
require(
    "Any error status escaping an accepted scheduler packet is bugcheck" in ddi
    and "if (!NT_SUCCESS(status) && adapter != NULL)" in ddi
    and ddi.index("if (!NT_SUCCESS(status) && adapter != NULL)") <
        ddi.index("return STATUS_SUCCESS;"),
    "accepted scheduler packets can leak a bugcheck-fatal error return",
)
require(
    "private_data->out_sync_count != 0u" in CORE
    and "private_data->result_allocation != 0u" in CORE,
    "dxgkrnl handles are not rejected before firmware planning",
)
require(
    "NTSTATUS AgxwQueueQueryPriorEventsLocked(" in QUEUE
    and "ntasi_agx_queue_query_prior_events(" in QUEUE,
    "prior-event snapshot is not backed by the live queue ledger",
)
require(
    "memory_options.existing_tpc_size = has_render ?" in ddi
    and ddi.index("has_render = AgxwSubmitPlanContainsRender(")
        < ddi.index("memory_options.existing_tpc_size = has_render ?")
        < ddi.index("ntasi_agx_submission_memory_plan_build("),
    "compute-only work can inherit render TPC backing and fail before copy",
)
for token in (
    "AgxwQueueSubmitBackingPrepareLocked(",
    "ntasi_agx_vm_heap_set_init(",
    "AgxwUserUatMapPagesLocked(",
    "ntasi_agx_submission_binding_set_build(",
    "AgxwQueueSubmitTransactionReserveLocked(",
    "AgxwQueueSubmitTransactionMaterializeLocked(",
    "agxw_submit_transaction_reserve(",
    "agxw_submit_transaction_materialize(",
    "AgxwQueueSubmitTransactionAbortLocked(",
    "ntasi_agx_operation_prepare(",
    "ntasi_agx_operation_commit(",
    "ntasi_agx_operation_release(",
):
    require(token in QUEUE, f"missing reversible backing token: {token}")
for token in (
    "AgxwQueuePredictInitBufferLocked(",
    "AgxwQueueEnsureTvbForRenderLocked(",
    "AgxwQueueSceneBeginLocked(",
    "AgxwQueueTpcCurrentSizeLocked(",
    "AgxwQueueSubmitTransactionReserveLocked(",
    "AgxwQueueSubmitBackingPrepareLocked(",
    "AgxwQueueSubmitTransactionMaterializeLocked(",
    "AgxwQueueSubmitBackingPublishLocked(",
    "AgxwQueueSubmitBackingAttachTokenLocked(",
    "AgxwCompletionOwnerRegisterLocked(",
    "AgxwQueueSubmitTransactionArmLocked(",
    "AgxwCompletionOwnerArmLocked(",
    "AgxwQueueSubmitBackingOperationAcquireLocked(",
    "AgxwSubmitPublicationPrepareLocked(",
    "AgxwSubmitPublicationTransportOnceLocked(",
    "AgxwSubmitPublicationConsumeLocked(",
    "AgxwQueueSubmitTransactionPublishLocked(",
    "AgxwCompletionOwnerPublishLocked(",
):
    require(token in ddi, f"submit success path omits: {token}")
render_order = (
    "AgxwQueuePredictInitBufferLocked(",
    "AgxwQueueSubmitTransactionReserveLocked(",
    "AgxwQueueEnsureTvbForRenderLocked(",
    "AgxwQueueSceneBeginLocked(",
    "AgxwQueueSubmitBackingPrepareLocked(",
    "AgxwQueueSubmitTransactionMaterializeLocked(",
)
render_positions = [ddi.index(token) for token in render_order]
require(
    render_positions == sorted(render_positions),
    "render InitBuffer/reservation/Scene/materialization order drifted",
)
require(
    "AGXW_SUBMIT_TRANSACTION_RESERVED" in ddi
    and "AgxwSubmitScenesRollbackLocked(" in ddi,
    "pre-publication render failure cannot release reservation and Scenes",
)
require(
    "ntasi_agx_publication_coordinator_prepare(" in SUBMIT
    and "ntasi_agx_publication_coordinator_stage(" in SUBMIT
    and "ntasi_agx_publication_coordinator_rollback(" in SUBMIT
    and "ntasi_agx_publication_coordinator_consume_irreversible(" in SUBMIT
    and "ntasi_agx_transport_commit(" in SUBMIT
    and "ntasi_agx_notifier_threshold_raise(" in SUBMIT
    and "ntasi_agx_notifier_threshold_restore(" in SUBMIT,
    "submit does not use the proven reversible publication coordinator",
)
require(
    "AGXW_SUBMIT_ASC_RETRY_BUDGET_100NS" in SUBMIT
    and "AGXW_SUBMIT_ASC_RETRY_DELAY_100NS" in SUBMIT
    and "KeQueryInterruptTime() >= deadline" in SUBMIT
    and "KeDelayExecutionThread(" in SUBMIT,
    "ASC pre-write backpressure is not using a bounded passive retry",
)
require(
    "SubmissionPublicationInFlight" in HEADER
    and "InterlockedIncrement(&adapter->SubmissionPublicationInFlight)" in SUBMIT
    and "InterlockedDecrement(" in SUBMIT,
    "preempt can race a submission crossing publication visibility",
)
require(
    "adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS]" in SUBMIT
    and "arbitrary physical remapping is" in SUBMIT
    and SUBMIT.index("ApertureBases[NTASI_AGX_RESOURCE_TTBS]")
        < SUBMIT.index("return AgxwSubmitResolveRetainedPhysical("),
    "submit UAT walk bypasses the proven TTBAT aperture mapping",
)
require(
    "AGXW_SUBMIT_READ_CONTEXT" in SUBMIT
    and "read_context.VmId = view.VmId;" in ddi,
    "submit does not bind reads to the resolved VM",
)
retained_read = SUBMIT[
    SUBMIT.index("static int AgxwSubmitResolveRetainedPhysical("):
    SUBMIT.index("static int AgxwSubmitReadPhysical(")
]
payload_read = SUBMIT[
    SUBMIT.index("static int AgxwSubmitReadPhysical("):
    SUBMIT.index("static int AgxwSubmitRead64(")
]
table_read = SUBMIT[
    SUBMIT.index("static int AgxwSubmitRead64("):
    SUBMIT.index("static NTSTATUS AgxwSubmitDmaStatus(")
]
require(
    "AgxwResolveUserUatCpuSpanLocked(" in retained_read
    and "AgxwResolveGpuReadbackCpuSpanLocked(" in retained_read
    and "MmCopyMemory(" not in retained_read
    and "AgxwSubmitResolveRetainedPhysical(" in payload_read
    and "MmCopyMemory(" in payload_read
    and "MM_COPY_MEMORY_PHYSICAL" in payload_read
    and payload_read.index("AgxwSubmitResolveRetainedPhysical(")
        < payload_read.index("MmCopyMemory(")
    and "AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT" in payload_read
    and "KeGetCurrentIrql() > APC_LEVEL" in payload_read
    and "return AgxwSubmitResolveRetainedPhysical(" in table_read
    and "AgxwSubmitReadPhysical(" not in table_read,
    "DMA payload fallback is not isolated from retained UAT table reads",
)
require(
    "POOL_FLAG_NON_PAGED, cmdbuf_capacity, AGXW_SUBMIT_CMDBUF_TAG" in ddi,
    "MmCopyMemory DMA destination is not guaranteed nonpaged",
)
require(
    "AgxwQueueSubmitTransactionFailIrreversibleLocked(" in QUEUE
    and "AgxwQueueSubmitTransactionFailIrreversibleLocked(" in ddi
    and "ddi_success = TRUE;" in ddi
    and "NTASI_AGX_QUEUE_FAULT_TRANSPORT" in ddi,
    "accepted/uncertain transport lacks a durable scheduler-fault fail-stop",
)
for token in (
    "SubmitTransportAttempts",
    "SubmitTransportStatus",
    "SubmitTransportCommitted",
    "SubmitTransportIrreversible",
    "SubmitTerminalFaulted",
    "SubmitPublishStatus",
):
    require(token in SUBMIT and token in HEADER,
            f"submit publication diagnostics miss {token}")
require(
    "observed_shader_offset = (uint32_t)InterlockedCompareExchange(" in SUBMIT
    and "&Adapter->SubmitDiagCdmWord[1], 0, 0" in SUBMIT
    and "View->UscExecBase + observed_shader_offset" in SUBMIT,
    "compute shader diagnostic must walk the executable named by CDM word[1]",
)
require(
    "View->UscExecBase +\n                 (uint64_t)command->payload.compute.helper.binary" not in SUBMIT,
    "optional compute helper was misidentified as the main shader executable",
)
require(
    "AgxwQueueSubmitBackingRetainOrphanLocked(" in QUEUE
    and "Backing->VmPublished ?" in QUEUE
    and "Backing->GlobalPublished ?" in QUEUE,
    "partial VM/global backing publication can become unreachable",
)
retire = QUEUE[QUEUE.index("NTSTATUS AgxwQueueSubmitBackingRetireTokenLocked(") :]
require(
    retire.index("AgxwQueueSubmitBackingOperationReleaseLocked(")
    < retire.index("AgxwQueueSubmitBackingRetireLocked("),
    "completion retires heap backing before releasing pending_submissions",
)
require(
    "AgxwQueueVmHeapDestroyLocked(" in (
        ROOT / "km" / "AppleAgxWddmDevice.c"
    ).read_text(encoding="utf-8"),
    "device teardown does not release its per-VM submission heap",
)

print("check-submit-ddi: PASS")
