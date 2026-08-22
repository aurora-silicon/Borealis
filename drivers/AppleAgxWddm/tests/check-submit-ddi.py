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
PROBE = (ROOT / "tools" / "agxw-memory-probe.c").read_text(encoding="utf-8")
PROCESS = (ROOT / "km" / "AppleAgxWddmProcess.c").read_text(encoding="utf-8")
MATERIALIZE_HEADER = (
    ROOT.parent
    / "AppleAgxGpu"
    / "cores"
    / "agx-cmdstream-core"
    / "agx_submission_materialize.h"
).read_text(encoding="utf-8")
MATERIALIZE = (
    ROOT.parent
    / "AppleAgxGpu"
    / "cores"
    / "agx-cmdstream-core"
    / "agx_submission_materialize.c"
).read_text(encoding="utf-8")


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
    "AgxwSubmitWaitForPriorEventsRetirementLocked(",
    "agxw_dma_fetch_command(",
    "agxw_submit_preflight_build(",
    "ntasi_agx_submission_memory_plan_build(",
)
for token in tokens:
    require(token in SUBMIT, f"missing submit boundary token: {token}")

for token in (
    "1200u + CommandIndex * 100u",
    "1300u + index * 100u",
    "1400u + index * 100u",
    "1500u + index * 100u",
    "*FailureVa =",
    "SubmitDiagDdiFirstFailureOwnerPid",
    "SubmitDiagDdiFirstFailurePlanVaLow",
    "SubmitDiagDdiFirstFailurePlanVaHigh",
    "#define AGXW_SUBMIT_SCISSOR_DESCRIPTOR_SIZE 16u",
    "#define AGXW_SUBMIT_DEPTH_BIAS_DESCRIPTOR_SIZE 12u",
    "render->isp_scissor_base,\n                  AGXW_SUBMIT_SCISSOR_DESCRIPTOR_SIZE",
    "render->isp_dbias_base,\n                  AGXW_SUBMIT_DEPTH_BIAS_DESCRIPTOR_SIZE",
):
    require(token in SUBMIT, f"strict-plan failure attribution missing: {token}")
require(
    SUBMIT.count("AGXW_SUBMIT_SCISSOR_DESCRIPTOR_SIZE") == 2
    and "ranges[address_index].Length" in SUBMIT,
    "render plan still invents a page-sized scissor-table extent",
)
require(
    SUBMIT.count("AGXW_SUBMIT_DEPTH_BIAS_DESCRIPTOR_SIZE") == 2,
    "render plan still invents a page-sized depth-bias-table extent",
)
require(
    "process->OwnerProcessId = PsGetCurrentProcessId();" in PROCESS
    and "HANDLE AgxwProcessOwnerPidLocked(" in PROCESS
    and "return process->OwnerProcessId;" in PROCESS,
    "submit attribution does not preserve the owning DXGPROCESS PID",
)

ddi = SUBMIT[
    SUBMIT.rindex("static NTSTATUS AgxwSubmitCommandVirtualInner(") :
    SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(")
]
ordered = (
    "ExAcquirePushLockExclusive(&adapter->DeviceLock)",
    "AgxwResolveSubmitContextLocked(",
    "AgxwSubmitWaitForPriorEventsRetirementLocked(",
    "agxw_dma_fetch_command(",
    "agxw_submit_preflight_build(",
    "ntasi_agx_submission_memory_plan_build(",
)
positions = [ddi.index(token) for token in ordered]
require(positions == sorted(positions), "submit operations escape DeviceLock order")
require(
    "AgxwQueueQueryPriorEventsLocked(" in SUBMIT[
        SUBMIT.index("static NTSTATUS AgxwSubmitWaitForPriorEventsRetirementLocked(") :
        SUBMIT.index("\nstatic ", SUBMIT.index("static NTSTATUS AgxwSubmitWaitForPriorEventsRetirementLocked(") + 1)
    ],
    "bounded preflight wait must refresh the prior-event snapshot",
)
require(
    "AgxwQueueMarkFirmwareObserved(" in SUBMIT
    and "ntasi_agx_queue_prepare(" not in SUBMIT,
    "submit does not mark the exact accepted-transport visibility boundary",
)
ddi_returns = re.findall(r"\breturn\s+([^;]+);", ddi)
require(
    ddi_returns == [
        "STATUS_SUCCESS",
        "STATUS_SUCCESS",
        "STATUS_INVALID_PARAMETER",
        "STATUS_SUCCESS",
        "STATUS_INVALID_PARAMETER",
    ],
    f"SubmitCommandVirtual exposes forbidden returns: {ddi_returns}",
)
require(
    ddi.index("AgxwSubmitCddPresentPacket(")
        < ddi.index("AgxwSubmitSchedulerPacket(")
        < ddi.index("AgxwSubmitArgumentsValidate("),
    "GDI Present reaches the ordinary GPUVA validator",
)
cdd_dispatch = ddi[
    ddi.index("status = AgxwSubmitCddPresentPacket(") :
    ddi.index("status = AgxwSubmitSchedulerPacket(")
]
require(
    "AgxwCompletionEnqueueImmediateFence(" in SUBMIT[
        SUBMIT.index("static NTSTATUS AgxwSubmitCddPresentPacket(") :
        SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(")
    ]
    and "return STATUS_SUCCESS;" in cdd_dispatch
    and "return STATUS_INVALID_PARAMETER;" not in cdd_dispatch,
    "handled GDI Present can leak a 0x119/arg1=2 submit error",
)
require(
    "if (!NT_SUCCESS(status) && adapter != NULL)" in cdd_dispatch
    and "&adapter->CompletionPoisoned" in cdd_dispatch
    and "&adapter->MailboxPoisoned" in cdd_dispatch,
    "CDD terminal queue failure neither poisons nor returns safely",
)
cdd_helper = SUBMIT[
    SUBMIT.index("static NTSTATUS AgxwSubmitCddPresentPacket(") :
    SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(")
]
require(
    "Submit->DmaBufferUmdPrivateDataSize ==\n                    sizeof(AGXW_CDD_DMA_PRIVATE)" in cdd_helper
    and "Adapter, Submit->SubmissionFenceId, FALSE" in cdd_helper
    and "dropped frame, not evidence of a GPU MMU/engine fault" in cdd_helper,
    ".304 GDI private shape or CPU-only nonfault terminal regressed",
)
require(
    "!Submit->Flags.Present" in cdd_helper
    and cdd_helper.index("*Handled = FALSE;")
        < cdd_helper.index("!Submit->Flags.Present")
        < cdd_helper.index("*Handled = TRUE;"),
    "CDD routing intercepts a non-Present submission",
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
pure_paging = SUBMIT[
    SUBMIT.index("if (pure_paging) {") :
    SUBMIT.index("RtlZeroMemory(&view", SUBMIT.index("if (pure_paging) {"))
]
require(
    "AgxwCompletionEnqueuePagingFence(" in pure_paging
    and "AgxwCompletionEnqueueImmediateFence(" not in pure_paging
    and pure_paging.index("VaDiagPagingVirtCount")
        < pure_paging.index("AgxwCompletionEnqueuePagingFence("),
    "virtual paging still routes through the TDR-quiesced hardware terminal",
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
require(
    "memory_options.debug_disable_clustering = true;" not in ddi,
    "disproven non-clustered render override remains forced in production",
)
for token in (
    "AgxwQueueSubmitBackingPrepareLocked(",
    "ntasi_agx_vm_heap_set_init(",
    "AgxwQueueVmHeapBlockMapAllGenerationsLocked(",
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
    "#define AGXW_DEBUG_SUPPRESS_INIT_BUFFER 0" in SUBMIT
    and ddi.count("#if AGXW_DEBUG_SUPPRESS_INIT_BUFFER") == 2
    and "need_init_buffer = FALSE;" in ddi
    and "actual_init_mask = 0u;" in ddi,
    ".246 production InitBuffer restore is not applied to both reservation and materialization",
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
    and "ntasi_agx_buffer_counter_stage(" in SUBMIT
    and "ntasi_agx_buffer_counter_rollback(" in SUBMIT
    and "ntasi_agx_buffer_counter_commit(" in SUBMIT
    and "ntasi_agx_notifier_threshold_raise(" in SUBMIT
    and "ntasi_agx_notifier_threshold_restore(" in SUBMIT,
    "submit does not use the proven reversible publication coordinator",
)
require(
    SUBMIT.index("ntasi_agx_buffer_counter_stage(")
        < SUBMIT.index("ntasi_agx_transport_commit(")
    and SUBMIT.index("ntasi_agx_buffer_counter_commit(")
        > SUBMIT.index("*Irreversible = ntasi_agx_transport_is_irreversible(")
    and "Transaction->materialized.render_count != 0u" in SUBMIT
    and "AgxwQueuePublicationBufferCounterFlushLocked(" in SUBMIT
    and "current > UINT32_MAX - render_count" in (
        ROOT.parent / "AppleAgxGpu" / "cores" / "agx-cmdstream-core" /
        "agx_buffer_backing.c"
    ).read_text(encoding="utf-8"),
    "persistent TVB generation is not staged exactly once before visibility",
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
    and "MmCopyMemory(" not in payload_read
    and "MmMapLockedPagesSpecifyCache(" in payload_read
    and "KeFlushIoBuffers(mdl, FALSE, TRUE)" in payload_read
    and "MmUnmapLockedPages(mapped_address, mdl)" in payload_read
    and payload_read.index("AgxwSubmitResolveRetainedPhysical(")
        < payload_read.index("MmMapLockedPagesSpecifyCache(")
    and "AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT" in payload_read
    and "KeGetCurrentIrql() > APC_LEVEL" in payload_read
    and "return AgxwSubmitResolveRetainedPhysical(" in table_read
    and "AgxwSubmitReadPhysical(" not in table_read,
    "DMA payload fallback is not isolated from retained UAT table reads",
)
require(
    "POOL_FLAG_NON_PAGED, cmdbuf_capacity, AGXW_SUBMIT_CMDBUF_TAG" in ddi,
    "DMA destination scratch is not guaranteed nonpaged",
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

# The serializer retains an isolated diagnostic attachment-suppression seam,
# but production WDDM must pass the exact current Honeykrisp attachment set.
# Both suppression and non-clustered A/Bs consumed the full fragment ring and
# failed to terminalize, so forcing either would confound the scene/lifetime
# evidence collected by v34.
require(
    "uint8_t suppress_fragment_attachments;" in MATERIALIZE_HEADER
    and "resources.suppress_fragment_attachments = 1u;" not in QUEUE,
    "WDDM still forces the disproven fragment-attachment compatibility A/B",
)
fragment_materialize = MATERIALIZE[
    MATERIALIZE.index("static int process_render(") :
    MATERIALIZE.index("static int validate_topology(")
]
require(
    "const struct ntasi_agx_submit_attachment_set empty_fragment_attachments" in
        fragment_materialize
    and "fragment.attachments = resources->suppress_fragment_attachments != 0u ?"
        in fragment_materialize
    and "&empty_fragment_attachments : &command->attachments[1];" in
        fragment_materialize
    and "vertex.attachments = &command->attachments[0];" in fragment_materialize,
    "compatibility A/B is not isolated to the serialized fragment attachment table",
)
require(
    ddi.index("AgxwSubmitRetainAttachmentsWritebackLocked(") <
        ddi.index("AgxwQueueSubmitTransactionMaterializeLocked("),
    "fragment attachments do not retain their exact completion write set",
)
require(
    "SubmitRenderFragmentAttachmentCount" in SUBMIT
    and ddi.index("AgxwQueueSubmitTransactionMaterializeLocked(") <
        ddi.index("AgxwSubmitDiagCaptureRenderMaterializedLocked(") <
        ddi.index("AgxwQueueSubmitTransactionPublishLocked("),
    "the original plan attachment is not captured before firmware publication",
)

# A fragment hang never reaches the retirement snapshot. Keep the USC flag bits
# out of diagnostic addresses and preserve the pre-publication chain from the
# BG/EOT control streams through shaders, the EOT PBE, and its render target.
render_diag = SUBMIT[
    SUBMIT.index("static VOID AgxwSubmitDiagCaptureRenderMaterializedLocked(") :
    SUBMIT.index("static NTSTATUS AgxwSubmitScenesRollbackLocked(")
]
for token in (
    "render->bg.usc & ~UINT32_C(7)",
    "render->eot.usc & ~UINT32_C(7)",
    "render->partial_bg.usc & ~UINT32_C(7)",
    "render->partial_eot.usc & ~UINT32_C(7)",
):
    require(token in render_diag, f"render USC diagnostic retains flag bits: {token}")
for token in (
    "static uint64_t AgxwSubmitDiagUscTextureBuffer(",
    "((raw >> 27) &",
    "((UINT64_C(1) << 36) - UINT64_C(1))) << 3",
    "static uint64_t AgxwSubmitDiagPbeTarget(",
    "(raw & ((UINT64_C(1) << 36) - UINT64_C(1))) << 4",
):
    require(token in SUBMIT, f"missing USC/PBE diagnostic decode: {token}")
for token in (
    "Adapter, Source, 13u,",
    "Adapter, Source, 14u,",
    "Adapter, Source, 15u, bg_shader_dva,",
    "Adapter, Source, 16u, eot_shader_dva,",
    "Adapter, Source, 17u, eot_pbe_dva, 6u, eot_pbe_word",
    "Adapter, Source, 18u, eot_pbe_target,",
):
    require(token in render_diag, f"missing pre-publication render block: {token}")
require(
    ddi.index("AgxwSubmitDiagCaptureRenderMaterializedLocked(") <
        ddi.index("AgxwSubmitPublicationPrepareLocked("),
    "render failure-chain telemetry is captured after firmware publication",
)
retire_snapshot = QUEUE[
    QUEUE.index("static const uint16_t post_role[") :
    QUEUE.index(
        "SubmitRenderPostGeneration",
        QUEUE.index("static const uint16_t post_role["),
    )
]
require(
    "SubmitRenderBlockDvaLow" not in retire_snapshot
    and "SubmitRenderBlockWord" not in retire_snapshot,
    "completion overwrites pre-publication render failure-chain blocks",
)
for label in (
    '"bg_pipeline_full"',
    '"eot_pipeline_full"',
    '"bg_code"',
    '"eot_code"',
    '"eot_pbe"',
    '"eot_pbe_target"',
    '"bg_source_shadow"',
):
    require(label in PROBE, f"memory probe omits render block role {label}")

for token in (
    "AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(",
    "Adapter, physical, words, &words[16],",
    "16u * sizeof(uint32_t), &source_physical",
):
    require(token in SUBMIT, f"missing exact source/shadow discriminator: {token}")

print("check-submit-ddi: PASS")
