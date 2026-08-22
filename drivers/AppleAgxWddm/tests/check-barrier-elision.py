#!/usr/bin/env python3
"""Pin the fail-closed WDDM-only redundant-barrier integration seam."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
POLICY = (ROOT / "core" / "agxw_barrier_elision.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(encoding="utf-8")
PUBLIC = (ROOT / "core" / "agxw_contract.h").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
PROBE = (ROOT / "tools" / "agxw-memory-probe.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"barrier-elision: FAIL: {message}")


wait_helper = SUBMIT.index(
    "static NTSTATUS AgxwSubmitWaitForPriorEventsRetirementLocked(")
wait_end = SUBMIT.index("\nstatic ", wait_helper + 1)
wait_body = SUBMIT[wait_helper:wait_end]
call = SUBMIT.index(
    "status = AgxwSubmitWaitForPriorEventsRetirementLocked(", wait_end)
preflight = SUBMIT.index("result = agxw_submit_preflight_build(", call)
memory = SUBMIT.index("ntasi_agx_submission_memory_plan_build(", preflight)
reserve = SUBMIT.index("AgxwQueueSubmitTransactionReserveLocked(", call)
require(
    call < preflight < memory < reserve,
    "prior-event wait must precede immutable preflight, memory plan and reservation",
)
require(
    wait_body.index("AgxwQueueQueryPriorEventsLocked(")
    < wait_body.index("ExReleasePushLockExclusive(&Adapter->DeviceLock)")
    # AgxwSubmitDelayCounted wraps the sleep so its elapsed time is counted
    # apart from real work; the bounded-wait ordering pinned here is unchanged.
    < wait_body.index("AgxwSubmitDelayCounted(")
    < wait_body.index("ExAcquirePushLockExclusive(&Adapter->DeviceLock)")
    < wait_body.index("AgxwResolveSubmitContextLocked("),
    "pending prior event must yield DeviceLock, wait boundedly, reacquire and revalidate",
)
require(
    "(!PriorEvents[0] && !PriorEvents[1])" in wait_body,
    "retired source must be observed before immutable preflight",
)
for identity in (
    "refreshed.ContextId != context_id",
    "refreshed.ContextGeneration != context_generation",
    "refreshed.QueueGeneration != queue_generation",
    "refreshed.VmId != vm_id",
):
    require(identity in wait_body, f"post-wait context proof missing {identity}")
require(
    "AgxwSubmitWaitForPriorBarrierRetirementLocked" not in SUBMIT
    and "AgxwSubmitPlanHasPriorBarrier" not in SUBMIT,
    "post-plan waiting must not survive and strand a freed source Event slot",
)
require(
    "command->explicit_barrier_index[kind] == 0u" in QUEUE,
    "kernel collector must sample only prior-submission barriers",
)
require(
    "AgxwQueueBarrierStampBackingInvalidatableLocked" in QUEUE
    and "AgxwQueueDiagReadEventStampPairLocked" in QUEUE
    and "KeFlushIoBuffers(block[index]->Backing.Mdl, TRUE, TRUE)" in QUEUE,
    "paired stamp sample must follow a real firmware-cache invalidation",
)
for needle in (
    "pipe->submitted_stamp == snapshot->source_target_stamp",
    "pipe->event_slot == snapshot->source_slot",
    "slot->queue_generation == snapshot->source_queue_generation",
    "receipt->token == snapshot->source_terminal_token",
    "receipt->scheduler_fence_id ==",
    "receipt->queue_generation ==",
    "receipt->target_stamp == snapshot->source_target_stamp",
    "snapshot->driver_stamp",
    "snapshot->firmware_stamp",
    "ntasi_agx_stamp_reached",
):
    require(needle in POLICY, f"missing exact proof: {needle}")
notify = COMPLETION.index("AgxwCompletionNotifyScheduler(Adapter, &notification)")
snapshot = COMPLETION.index("AgxwQueueSnapshotBarrierTerminalLocked(")
commit = COMPLETION.index("AgxwQueueCompletionNotificationCommitLocked(", snapshot)
retire = COMPLETION.index("AgxwQueueSubmitBackingRetireTokenLocked(", notify)
publish = COMPLETION.index("AgxwQueuePublishBarrierTerminalReceiptsLocked(", commit)
require(
    snapshot < notify < retire < commit < publish,
    "receipt must snapshot live terminal, notify scheduler, retire backing, commit/release ledgers, then publish",
)
require(
    "Notification->succeeded" in QUEUE
    and "Notification->fault != NTASI_AGX_QUEUE_FAULT_NONE" in QUEUE
    and "owner->state != NTASI_AGX_SUBMISSION_OWNER_TERMINAL" in QUEUE
    and "!owner->succeeded" in QUEUE
    and "!fence->published || !fence->notification_in_progress" in QUEUE
    and "fence->submission_fence_id != Notification->submission_fence_id" in QUEUE
    and "SchedulerNotified ? true : false" in QUEUE
    and "LedgerCommitted ? true : false" in QUEUE,
    "receipt snapshot/publication must prove the exact terminal owner, fence, notification, commit and fault state",
)
require(
    QUEUE.count("BarrierTerminalReceipts") >= 8
    and "ntasi_agx_queue_fail_all" in QUEUE
    and "AgxwQueuePrepareInPlaceFirmwareEpochLocked" in QUEUE,
    "receipt clear paths must cover destroy/reuse/fault/reset",
)
require(
    "command->explicit_barrier_index[barrier_kind] != 0u" in POLICY,
    "same-submit barriers must fail closed",
)
require(
    "command->explicit_barrier_mask &= (uint8_t)~barrier_bit" in POLICY
    and "plan->command_count[destination_pipe]--" in POLICY,
    "mask and destination ring reservation must change atomically",
)
for field in (
    "SubmitBarrierElisionAttemptCount",
    "SubmitBarrierElisionCount",
    "SubmitBarrierElisionOriginalMask",
    "SubmitBarrierElisionPostMask",
    "SubmitBarrierElisionLastReason",
    "SubmitBarrierElisionSourceTargetStamp",
    "SubmitBarrierElisionSourceDriverStamp",
    "SubmitBarrierElisionSourceFirmwareStamp",
):
    require(field in HEADER and field in QUEUE, f"missing sticky diagnostic {field}")
require(
    "#define AGXW_PAGING_DIAGNOSTICS_VERSION 119u" in PUBLIC
    and "sizeof(struct agxw_paging_diagnostics) == 11384" in PUBLIC
    and PUBLIC.index("tdr_recovery_restart_status")
        < PUBLIC.index("barrier_elision_attempt_count")
        < PUBLIC.index("barrier_elision_source_firmware_stamp")
        < PUBLIC.index("barrier_elision_source_token_low")
        < PUBLIC.index("barrier_elision_source_scheduler_fence")
        < PUBLIC.index("reserved_v33_tail"),
    "v32/v33 diagnostics must append atomically after the complete v31 prefix",
)
for field in (
    "barrier_elision_attempt_count",
    "barrier_elision_count",
    "barrier_elision_original_mask",
    "barrier_elision_post_mask",
    "barrier_elision_last_reason",
    "barrier_elision_source_target_stamp",
    "barrier_elision_source_driver_stamp",
    "barrier_elision_source_firmware_stamp",
    "barrier_elision_source_token_low",
    "barrier_elision_source_token_high",
    "barrier_elision_source_scheduler_fence",
):
    require(field in PUBLIC and field in CAPS, f"public diagnostic missing {field}")
require(
    'diagnostics.version >= 32u' in PROBE and '"BARRIER_ELISION attempts=%"' in PROBE,
    "memory probe must decode the v32 proof record",
)
require(
    'diagnostics.version >= 33u' in PROBE
    and '"BARRIER_ELISION_TERMINAL token=0x%08"' in PROBE,
    "memory probe must decode the v33 scheduler terminal identity",
)

print("barrier-elision: PASS")
