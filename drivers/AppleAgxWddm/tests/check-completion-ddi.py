#!/usr/bin/env python3
"""Static scheduler/completion contract for the WDDM event boundary."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(
    encoding="utf-8"
)
PAGING = (ROOT / "km" / "AppleAgxWddmPaging.c").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
CORE_COMPLETION = (ROOT / "core" / "agxw_completion.c").read_text(
    encoding="utf-8"
)
EVENT_DRAIN = (
    ROOT.parent / "AppleAgxGpu" / "cores" / "agx-cmdstream-core" /
    "agx_event_drain.c"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"check-completion-ddi: {message}")


require(
    COMPLETION.count("DxgkCbNotifyInterrupt(") == 1,
    "NotifyInterrupt escaped the synchronized callback",
)
sync_callback = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCompletionSynchronizedNotify") :
    COMPLETION.index("static NTSTATUS AgxwCompletionSynchronize")
]
require(
    "DxgkCbNotifyInterrupt(" in sync_callback,
    "the synchronized callback does not notify dxgkrnl",
)
require(
    "DxgkCbSynchronizeExecution(" in COMPLETION
    and "AgxwCompletionSynchronizedNotify" in COMPLETION,
    "scheduler notification does not use SynchronizeExecution",
)
require(
    "ExTryToAcquireFastMutex(" in COMPLETION
    and "&Adapter->DxgkInterruptSynchronizeMutex" in COMPLETION
    and "ExReleaseFastMutex(&Adapter->DxgkInterruptSynchronizeMutex);" in
        COMPLETION
    and "return STATUS_DEVICE_BUSY;" in COMPLETION
    and "ExAcquireFastMutex(" not in COMPLETION
    and "ExInitializeFastMutex(&adapter->DxgkInterruptSynchronizeMutex);" in
        DRIVER
    and "adapter->DxgkInterruptSynchronizeOwner = 0;" in DRIVER
    and COMPLETION.count("DxgkCbSynchronizeExecution(") == 2
    and COMPLETION.count("&Adapter->DxgkInterruptSynchronizeOwner, 1, 0") == 1
    and COMPLETION.count("&Adapter->DxgkInterruptSynchronizeOwner, 0") == 1
    and "AgxwSynchronizeDxgkInterrupt(" in DISPLAY,
    "driver-originated interrupt synchronization can block or overlap",
)
for token in (
    "AgxwFenceIdIsNewer",
    "notify->TerminalFenceId",
    "notify->Subsumed = TRUE",
    "DRIVER_REPORTED_INVALID_FENCE_ID",
):
    require(token in sync_callback,
            f"serialized stale-fence suppression misses {token}")
require(
    sync_callback.index("LastCompletedFence")
    < sync_callback.index("AgxwFenceIdIsNewer")
    < sync_callback.index("DxgkCbNotifyInterrupt(")
    < sync_callback.rindex("LastCompletedFence"),
    "terminal fence is not checked, notified, then committed atomically",
)

dispatch = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomesOwned") :
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomes(")
]
dispatch_order = (
    "AgxwCompletionNotifyScheduler(",
    "agxw_completion_notification_mark_scheduler_notified(",
    "AgxwQueueSubmitBackingRetireTokenLocked(",
    "AgxwQueueCompletionNotificationCommitLocked(",
    "InterlockedDecrement(",
)
positions = [dispatch.index(token) for token in dispatch_order]
require(
    positions == sorted(positions),
    "post-notify retry boundary/backing/outcome retirement order changed",
)
require(
    "agxw_completion_notification_cancel(" in dispatch
    and "notification.scheduler_notified" in dispatch
    and "CompletionPostNotifyResumeAttempts" in dispatch
    and "CompletionPostNotifyRetireFailures" in dispatch
    and dispatch.count("return STATUS_RETRY;") >= 2,
    "notification or post-notify backing failure is not retained for exact retry",
)

drain = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDrainApplicationRingOwned") :
    COMPLETION.index("static uint64_t AgxwLegacyNotificationPack")
]
require(
    COMPLETION.index("static NTSTATUS AgxwCompletionDrainEventChannelOwned")
    < COMPLETION.index("static NTSTATUS AgxwCompletionDrainApplicationRingOwned"),
    "Event-channel ownership was not factored from mailbox hints",
)
event_drain = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDrainEventChannelOwned") :
    COMPLETION.index("static NTSTATUS AgxwCompletionDrainApplicationRingOwned")
]
require(
    event_drain.index("AgxwQueueCaptureCompletionProgressLocked(")
    < event_drain.index("AgxwQueueCompletionEventApplyLocked("),
    "firmware TIMEOUT progress is not captured before Event apply clears it",
)
require(
    "result == AGXW_COMPLETION_EMPTY" in event_drain
    and "Adapter, NULL" in event_drain,
    "retained owner no longer samples the live queue while Event is empty",
)
timeout_recovery = event_drain[
    event_drain.index("AgxwCompletionTimeoutRecover") :
    event_drain.index("AgxwCompletionTimeoutDefer")
]
require(
    timeout_recovery.index("AgxwRecoveryHaltResume(")
        < timeout_recovery.rindex("agxw_completion_event_abort("),
    "TIMEOUT grace begins before the firmware halt/resume proof",
)
require(
    "NT_SUCCESS(recovery_status) &&" in timeout_recovery
    and "recovery_report.Succeeded != FALSE" in timeout_recovery
    and "timeout_deferred" in timeout_recovery,
    "successful TIMEOUT recovery does not force a fresh acquired snapshot",
)
for token in (
    "KeGetCurrentIrql() == PASSIVE_LEVEL",
    "Adapter->Started",
    "Adapter->FirmwareBooted",
    "Adapter->AscCpuStarted",
    "!Adapter->Stopping",
    "!Adapter->PnpRetainedStop",
    "Adapter->MailboxQuiescing",
    "Adapter->CompletionPoisoned",
    "Adapter->MailboxPoisoned",
):
    require(
        token in COMPLETION[
            COMPLETION.index(
                "AgxwCompletionTimeoutRecoveryAllowedLocked") :
            COMPLETION.index("AgxwCompletionDrainEventChannelOwned")
        ],
        f"TIMEOUT recovery admission misses {token}",
    )
require(
    timeout_recovery.count("AgxwCompletionTimeoutRecoveryAllowedLocked(")
        >= 2
    and "timeout_recovery_raced" in timeout_recovery
    and "agxw_completion_event_abort(" in timeout_recovery,
    "TDR/Stop can race TIMEOUT recovery into a false success terminal",
)
require(
    timeout_recovery.index("AgxwQueueCompletionTimeoutResetLocked(Adapter)")
        < timeout_recovery.rindex("AgxwQueueCompletionEventApplyLocked(")
    and "Preserve the original fatal TIMEOUT" in timeout_recovery,
    "failed firmware recovery no longer applies the original fatal TIMEOUT",
)
timeout_discard_path = event_drain[
    event_drain.index("AgxwCompletionTimeoutDiscard") :
    event_drain.index("} else if (result == AGXW_COMPLETION_OK) {")
]
require(
    "AgxwRecoveryHaltResume(" not in timeout_discard_path
    and "AgxwQueueCompletionTimeoutDiscardLocked(" in timeout_discard_path,
    "proved late success performs a second recovery before discard",
)
require(
    "AgxwCompletionArmHardwarePoll(Adapter)" in event_drain
    and "return STATUS_RETRY;" in event_drain,
    "deferred doorbell TIMEOUT lacks an explicit bounded retry pump",
)
queue_timeout = QUEUE[
    QUEUE.index("int AgxwQueueCompletionTimeoutActionLocked(") :
    QUEUE.index("int AgxwQueueCompletionTimeoutDiscardLocked(")
]
for token in (
    "AGXW_QUEUE_TIMEOUT_INACTIVITY_100NS UINT64_C(2000000)",
    "AGXW_QUEUE_TIMEOUT_ABSOLUTE_100NS UINT64_C(10000000)",
    "DeferredTimeoutQueueId",
    "DeferredTimeoutQueueGeneration",
    "DeferredTimeoutTargetStamp",
    "DeferredTimeoutEventSlot",
    "DeferredTimeoutPipe",
    "DeferredTimeoutToken",
    "DeferredTimeoutPipeMask",
    "DeferredTimeoutPipeTargetStamp",
    "DeferredTimeoutPipeEventSlot",
    "DeferredTimeoutRecoveryStart100ns",
    "DeferredTimeoutLastProgress100ns",
    "DeferredTimeoutRecoveryComplete",
    "state->DeferredTimeoutQueueId != identity.queue_id",
    "state->DeferredTimeoutQueueGeneration !=",
    "state->DeferredTimeoutTargetStamp !=",
    "state->DeferredTimeoutEventSlot != identity.event_slot",
    "state->DeferredTimeoutPipe != identity.pipe",
    "state->DeferredTimeoutToken != identity.token",
    "state->DeferredTimeoutPipeMask != identity.pipe_mask",
):
    require(token in QUEUE if token.startswith("AGXW_") else token in queue_timeout,
            f"deferred TIMEOUT identity/grace misses {token}")
require(
    queue_timeout.index("!state->DeferredTimeoutRecoveryComplete")
        < queue_timeout.index("AgxwCompletionTimeoutRecover")
    and queue_timeout.rindex("!state->DeferredTimeoutRecoveryComplete")
        < queue_timeout.rindex("AgxwCompletionTimeoutRecover")
        < queue_timeout.index("agxw_completion_timeout_grace_update"),
    "eligible TIMEOUT can wait for Flag before its one recovery",
)
same_head_wait = queue_timeout[
    queue_timeout.rindex("if (!state->DeferredTimeoutRecoveryComplete)") :
    queue_timeout.index("*Action = AgxwCompletionTimeoutDefer")
]
require(
    "DeferredTimeoutRecoveryComplete =" not in same_head_wait
    and "DeferredTimeoutRecoveryAttemptCount" not in same_head_wait,
    "same-head grace poll resets or repeats the completed recovery",
)
require(
    queue_timeout.index("decision == AGXW_COMPLETION_TIMEOUT_SUPERSEDED")
        < queue_timeout.index("agxw_completion_timeout_grace_update")
    and "A definitive, identity-pinned Flag" in queue_timeout,
    "an exact timed Flag can lose to grace expiry on the boundary poll",
)
for token in (
    "KeQueryInterruptTime()",
    "AGXW_QUEUE_TIMEOUT_INACTIVITY_100NS",
    "AGXW_QUEUE_TIMEOUT_ABSOLUTE_100NS",
    "grace.last_progress_100ns",
):
    require(token in queue_timeout,
            f"TIMEOUT grace lacks monotonic policy token {token}")
grace_update = CORE_COMPLETION[
    CORE_COMPLETION.index("agxw_completion_timeout_grace_update(") :
    CORE_COMPLETION.index("int agxw_completion_event_timeout_probe(")
]
require(
    "now_100ns - grace->recovery_start_100ns >= absolute_100ns" in
        grace_update
    and "now_100ns - grace->last_progress_100ns >= inactivity_100ns" in
        grace_update
    and "poll_count >=" not in grace_update
    and "idle_poll_count >=" not in grace_update
    and "ntasi_agx_stamp_delta(after, before)" in grace_update
    and "if (delta == 0)" in grace_update
    and "grace->last_progress_100ns = now_100ns" in grace_update,
    "drain-call counts can expire TIMEOUT grace or progress cannot refresh it",
)
recovery_result = QUEUE[
    QUEUE.index("VOID AgxwQueueCompletionTimeoutRecoveryResultLocked(") :
    QUEUE.index("static uint32_t AgxwQueueDiagReadU32")
]
require(
    "state->DeferredTimeoutRecoveryComplete = TRUE" in recovery_result
    and "NT_SUCCESS(Status) && Report->Succeeded != FALSE" in recovery_result,
    "one-shot recovery truth is not retained only from complete success",
)
require(
    timeout_recovery.count("AgxwQueueCompletionEventApplyLocked(") == 1
    and timeout_recovery.index("AgxwQueueCompletionTimeoutResetLocked(Adapter)")
        < timeout_recovery.index("AgxwQueueCompletionEventApplyLocked("),
    "recovery failure cannot apply the prepared fatal TIMEOUT exactly once",
)
for token in (
    "DeferredTimeoutRecoveryAttemptCount",
    "DeferredTimeoutRecoverySuccessCount",
    "DeferredTimeoutRecoveryLastStatus",
    "DeferredTimeoutRecoveryLastSucceeded",
    "DeferredTimeoutRecoveryLastHaltedAtEntry",
    "DeferredTimeoutRecoveryLastPollCount",
    "DeferredTimeoutRecoveryLastHaltCountAtEntry",
    "DeferredTimeoutRecoveryLastHaltCountAtExit",
):
    require(token in QUEUE, f"private TIMEOUT recovery telemetry misses {token}")
timeout_discard = QUEUE[
    QUEUE.index("int AgxwQueueCompletionTimeoutDiscardLocked(") :
    QUEUE.index("VOID AgxwQueueCompletionTimeoutRecoveryResultLocked(")
]
require(
    timeout_discard.index("result == AGXW_COMPLETION_OK")
        < timeout_discard.index("DeferredTimeoutSupersedeCount++"),
    "supersede telemetry advances before strict discard commits",
)
require(
    "transaction->pending_count < 2u" in EVENT_DRAIN,
    "TIMEOUT lookahead can consume a successor outside the acquired snapshot",
)
timeout_probe = CORE_COMPLETION[
    CORE_COMPLETION.index("static int timeout_live_target(") :
    CORE_COMPLETION.index("int agxw_completion_event_timeout_discard(")
]
require(
    "queue_generation" in timeout_probe
    and "target_stamp" in timeout_probe
    and "AGXW_COMPLETION_TIMEOUT_MISMATCH" in timeout_probe,
    "portable TIMEOUT proof no longer binds queue generation/frontier identity",
)
require(
    drain.index("AgxwCompletionDrainEventChannelOwned(Adapter)")
    < drain.index("AgxwApplicationRingCommit("),
    "ApplicationRing is consumed before Event completion commits",
)
publish = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwCompletionOwnerPublishLocked(") :
    COMPLETION.index("NTSTATUS AgxwCompletionOwnerLiveLocked(")
]
require(
    publish.index("InterlockedIncrement(&Adapter->AcceptedSubmissionCount)")
    < publish.index("AgxwCompletionArmHardwarePoll(Adapter)"),
    "published hardware work does not retain a bounded completion poll",
)
post_doorbell_poll = drain[drain.index("Firmware may advance Event stamps") :]
require(
    "AcceptedSubmissionCount" in post_doorbell_poll
    and "AgxwCompletionDrainEventChannelOwned(Adapter)" in post_doorbell_poll
    and "AgxwCompletionArmHardwarePoll(Adapter)" in post_doorbell_poll,
    "lost/coalesced RX doorbells cannot be recovered from Event stamps",
)
hardware_poll = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCompletionArmHardwarePoll") :
    COMPLETION.index("VOID AgxwCompletionNotePagingActivity(")
]
require(
    "AGXW_HARDWARE_COMPLETION_POLL_DELAY_100NS" in COMPLETION
    and "HardwareCompletionPollTimerArmed" in hardware_poll
    and "AcceptedSubmissionCount" in hardware_poll
    and "KeSetTimer(" in hardware_poll,
    "hardware completion does not own an independent bounded timer",
)
poll_worker = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCompletionPollWorkOutstanding") :
    COMPLETION.index("VOID AgxwCompletionNotePagingActivity(")
]
poll_timer_end = COMPLETION.index("VOID AgxwCompletionInitializeDeferred(")
poll_timer = COMPLETION[
    COMPLETION.rindex(
        "static VOID AgxwCompletionHardwarePollTimer(", 0, poll_timer_end
    ) : poll_timer_end
]
require(
    "0 = idle, 1 = queued/running, 2 = queued/running plus one rerun" in
        poll_worker
    and "HardwareCompletionPollWorkQueued, 1, 0" in poll_worker
    and "HardwareCompletionPollWorkQueued, 2, 1" in poll_worker
    and "HardwareCompletionPollWorkFollowup, 1" in poll_worker
    and "CriticalWorkQueue" in poll_worker
    and "AgxwCompletionDrainApplicationRing(adapter)" in poll_worker,
    "Event/stamp polling still depends on the shared dxgkrnl/mailbox pump",
)
require(
    "AgxwVaDiagFlushIfDirty" not in poll_worker,
    "synchronous registry diagnostics can own the Critical completion worker",
)
require(
    poll_timer.index("AgxwCompletionQueueHardwarePollWorker(adapter)")
        < poll_timer.index("AgxwCompletionArmHardwarePoll(adapter)")
    and "AgxwCompletionQueueDpc(adapter)" not in poll_timer,
    "hardware timer does not directly queue and retain the independent worker",
)
require(
    poll_worker.count("HardwareCompletionPollWorkQueued, 1, 2") >= 2
    and "HardwareCompletionPollWorkQueued, 0, 1" in poll_worker
    and "InterlockedExchange(\n        "
        "&adapter->HardwareCompletionPollWorkQueued, 0)" not in poll_worker
    and poll_worker.rindex("HardwareCompletionPollWorkQueued, 1, 2")
        > poll_worker.index("HardwareCompletionPollWorkQueued, 0, 1")
    and "diagnostic mirror only" in poll_worker,
    "poll worker can lose a coalesced request or clear ownership before handoff",
)
completion_entry = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwCompletionDrainApplicationRing(") :
    COMPLETION.index("static uint64_t AgxwLegacyNotificationPack")
]
require(
    "AgxwVaDiagFlushIfDirty" not in completion_entry
    and "ApplicationCompletionDrainEntryCount" in completion_entry
    and "ApplicationCompletionDrainOwnerBusyCount" in completion_entry
    and "ApplicationCompletionDrainOwnedCount" in completion_entry
    and "ApplicationCompletionDrainExitCount" in completion_entry,
    "completion owner remains unobservable or performs registry I/O in hot path",
)
require(
    "ApplicationCompletionDrainOwner" in HEADER
    and "CompletionNotificationDrainOwner" in HEADER,
    "completion drains can race one another",
)

for name in ("AgxwPatch", "AgxwSubmitCommand", "AgxwPreemptCommand"):
    require(
        f"AGXW_UNIMPLEMENTED_DDI({name}" not in DRIVER,
        f"{name} is still the scheduler-fatal refusal stub",
    )
require(
    "DXGK_INTERRUPT_DMA_COMPLETED" in COMPLETION
    and "DXGK_INTERRUPT_DMA_PAGE_FAULTED" in COMPLETION
    and "DXGK_INTERRUPT_DMA_PREEMPTED" in COMPLETION,
    "a legal scheduler terminal notification is missing",
)
require(
    "InterruptType = DXGK_INTERRUPT_DMA_FAULTED" not in COMPLETION,
    "reserved legacy type-4 fault notification can bugcheck dxgmms2",
)
legacy_submit = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwSubmitCommand(") :
    COMPLETION.index("NTSTATUS AgxwQueryCurrentFence(")
]
for token in (
    "pSubmitCommand->Flags.Present",
    "pSubmitCommand->Flags.RedirectedPresent",
    "pSubmitCommand->Flags.Flip",
    "AgxwCompletionEnqueuePagingFence(",
    "AgxwCompletionEnqueueImmediateFence(",
    "!valid_paging",
    "!valid_present",
):
    require(token in legacy_submit,
            f"empty scheduler Present is not completed normally: {token}")
page_fault = COMPLETION[
    COMPLETION.index("static VOID AgxwCompletionBuildPageFault(") :
    COMPLETION.index("static NTSTATUS AgxwCompletionCoreStatus(")
]
for token in (
    "DXGK_INTERRUPT_DMA_PAGE_FAULTED",
    "DXGK_PRIMITIVE_API_SEQUENCE_NUMBER_UNKNOWN",
    "DXGK_RENDER_PIPELINE_STAGE_UNKNOWN",
    "DXGK_BIND_TABLE_ENTRY_UNKNOWN",
    "DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED",
    "D3DGPU_NULL",
    "IsDeviceSpecificCodeReservedBit = 1u",
    "FaultedProcessHandle = NULL",
):
    require(token in page_fault, f"page-fault terminal misses {token}")
require(
    "DXGK_PAGE_FAULT_ENGINE_RESET_REQUIRED" not in page_fault
    and "DXGK_PAGE_FAULT_FATAL_HARDWARE_ERROR" not in page_fault
    and "DXGK_PAGE_FAULT_FENCE_INVALID" not in page_fault,
    "page-fault recovery flags contradict known-fence adapter reset",
)
notify = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwCompletionNotifyScheduler(") :
    COMPLETION.index("BOOLEAN AgxwCompletionQueueDpc(")
]
require(
    "CompletionNotifyInterruptType" in notify
    and "CompletionNotifyPageFaultFlags" in notify
    and notify.index("CompletionNotifyStatus, (LONG)STATUS_PENDING")
        < notify.index("AgxwCompletionSynchronize(Adapter, &data)")
        < notify.index("CompletionNotifyStatus, (LONG)status"),
    "scheduler fault evidence is not captured around notification",
)
require(
    "LastCompletedFence" not in notify,
    "terminal high-water escaped the serialized notification callback",
)
queue_dpc = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCompletionQueueDpcInternal(") :
    COMPLETION.index("static VOID AgxwCompletionDeferredTimer(")
]
require(
    queue_dpc.index("SchedulerDpcRequestGeneration")
        < queue_dpc.index("SchedulerDpcActive")
        < queue_dpc.index("DxgkCbQueueDpc(")
    and "SchedulerDpcQueueFalseCount" in queue_dpc
    and "KeGetCurrentIrql() <= DISPATCH_LEVEL" in queue_dpc
    and "AgxwCompletionArmDeferredInternal(Adapter, TRUE)" in queue_dpc,
    "scheduler DPC FALSE fallback is missing or can call KeSetTimer at DIRQL",
)
arm_deferred_start = COMPLETION.index(
    "static BOOLEAN AgxwCompletionArmDeferredInternal(",
    COMPLETION.index("static BOOLEAN AgxwCompletionArmDeferredInternal(") + 1,
)
arm_deferred = COMPLETION[
    arm_deferred_start :
    COMPLETION.index(
        "static BOOLEAN AgxwCompletionArmDeferred(PAGXW_ADAPTER Adapter)\n{",
        arm_deferred_start,
    )
]
require(
    "Adapter->DisplayStarted" in arm_deferred
    and "!AllowStopping || !Adapter->DisplayStarted" in arm_deferred,
    "retained StopDevice cannot arm the final display-owned DPC retry",
)
require(
    "KeInsertQueueDpc(" in queue_dpc
    and "SchedulerDpcRetryDpc" in queue_dpc
    and "SchedulerDpcRetryQueuedCount" in queue_dpc
    and "SchedulerDpcRetryCoalescedCount" in queue_dpc
    and queue_dpc.index("KeGetCurrentIrql() <= DISPATCH_LEVEL")
        < queue_dpc.index("KeInsertQueueDpc("),
    "DIRQL QueueDpc(FALSE) has no ISR-safe retry handoff",
)
retry_dpc = COMPLETION[
    COMPLETION.index("static VOID AgxwCompletionSchedulerDpcRetry(",
                     COMPLETION.index("static VOID AgxwCompletionSchedulerDpcRetry(") + 1) :
    COMPLETION.index("static VOID AgxwCompletionDeferredTimer(")
]
require(
    "SchedulerDpcRetryFireCount" in retry_dpc
    and "SchedulerDpcRequestGeneration" in retry_dpc
    and "SchedulerDpcAckGeneration" in retry_dpc
    and retry_dpc.index("SchedulerDpcAckGeneration")
        < retry_dpc.index("AgxwCompletionRetryDpc(adapter)")
    and "AgxwCompletionRetryDpc(adapter)" in retry_dpc
    and "AgxwCompletionQueueDpc(adapter)" not in retry_dpc
    and "KeSetTimer" not in retry_dpc,
    "private scheduler retry KDPC is not a bounded common-helper handoff",
)
dpc = DRIVER[
    DRIVER.index("static VOID AgxwDpcRoutine(") :
    DRIVER.index("static NTSTATUS AgxwQueryChildRelations(")
]
require(
    "#define AGXW_SCHEDULER_DPC_MAX_PASSES 2u" in DRIVER
    and dpc.index("SchedulerDpcActive, 1")
        < dpc.index("SchedulerDpcRequestGeneration")
        < dpc.index("DxgkCbNotifyDpc(")
        < dpc.index("SchedulerDpcAckGeneration, request_generation")
        < dpc.index("SchedulerDpcActive, 0")
    and "AgxwCompletionRetryLegacyNotification(adapter)" not in dpc
    and "AgxwCompletionRetryPreemptNotification(adapter)" not in dpc
    and "pass < AGXW_SCHEDULER_DPC_MAX_PASSES" in dpc
    and "goto dpc_again" not in dpc
    and dpc.index("SchedulerDpcActive, 0")
        < dpc.rindex("AgxwCompletionRetryDpc(adapter)")
    and "SchedulerDpcRerunCount" in dpc,
    "scheduler DPC is unbounded or snapshots before local terminal retries",
)
require(
    "adapter->Stopping || adapter->PnpRetainedStop ||" in dpc
    and "!adapter->Started" in dpc
    and dpc.index("AppleDisplayLibraryDpcRoutine(&adapter->Display)")
        < dpc.index("AgxwMailboxQueueWorker(adapter)")
        < dpc.index("if (!stopping)")
        < dpc.index("AgxwQueueDisplayFlipWorker(adapter)"),
    "StopDevice suppresses the mailbox drain before CLOSED or admits flips",
)
require(
    "if (residual_generation)" in dpc
    and "AgxwCompletionRetryDpc(adapter)" in dpc
    and "else if (!stopping" not in dpc,
    "stopping can suppress an already-published residual DPC generation",
)

# Model a worst-case producer that publishes once between every snapshot and
# NotifyDpc return. The DPC must leave after two passes with residual work for
# the ordinary QueueDpc/timer handoff, never spin at DISPATCH_LEVEL.
request_generation = 1
ack_generation = 0
passes = 0
for passes in range(1, 2 + 1):
    snapshot = request_generation
    request_generation += 1
    ack_generation = snapshot
    if request_generation == snapshot:
        break
require(
    passes == 2 and request_generation != ack_generation,
    "sustained scheduler generation churn escaped the bounded-pass model",
)
interrupt = DRIVER[
    DRIVER.index("static BOOLEAN AgxwInterruptRoutine(") :
    DRIVER.index("static VOID AgxwDpcRoutine(")
]
require(
    "AgxwCompletionQueueDpc(adapter)" in interrupt
    and "DxgkCbQueueDpc(" not in interrupt,
    "the hardware ISR bypasses the common scheduler DPC handshake",
)
require(
    DISPLAY.count("AgxwCompletionQueueDpc(") == 6
    and ".DxgkCbQueueDpc(" not in DISPLAY,
    "a display notification bypasses the common scheduler DPC handshake",
)
immediate = COMPLETION[
    COMPLETION.index("BOOLEAN AgxwCompletionEnqueueImmediateFence(") :
    COMPLETION.index("BOOLEAN AgxwCompletionEnqueuePagingFence(")
]
require(
    "AgxwLegacyNotificationPack(" in immediate
    and "AgxwLegacyNotificationEnqueue(" in immediate
    and "AgxwCompletionArmDeferred(Adapter)" in immediate
    and "MailboxQuiescing" in immediate
    and "SubmissionFenceId, Fault, FALSE" in immediate
    and "AgxwCompletionQueueDpc(Adapter)" not in immediate
    and "AgxwCompletionRetryLegacyNotification(" not in immediate,
    "nonpaging scheduler fences escaped the firmware reset epoch gate",
)
paging_immediate = COMPLETION[
    COMPLETION.index("BOOLEAN AgxwCompletionEnqueuePagingFence(") :
    COMPLETION.index("static NTSTATUS AgxwLegacyNotificationTry(")
]
require(
    "MailboxQuiescing" not in paging_immediate
    and "Stopping" in paging_immediate
    and "SubmissionFenceId, Fault, TRUE" in paging_immediate
    and "AgxwLegacyNotificationEnqueue(" in paging_immediate
    and "AgxwCompletionArmDeferred(Adapter)" in paging_immediate,
    "CPU-completed paging terminal cannot survive TDR mailbox quiescence",
)
deferred = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCompletionArmDeferred") :
    COMPLETION.index("static BOOLEAN AgxwApplicationRingPeek")
]
require(
    "AGXW_SCHEDULER_COMPLETION_DELAY_100NS" in COMPLETION
    and "(5000ll * 1000ll)" in COMPLETION
    and "KeSetTimer(" in deferred
    and "KeInitializeTimerEx(" in deferred
    and "KeInitializeDpc(" in deferred
    and "KeCancelTimer(" in deferred
    and "KeFlushQueuedDpcs();" in deferred,
    "the synthetic scheduler terminal is not backed by a bounded cancellable timer",
)
quiet = COMPLETION[
    COMPLETION.index("VOID AgxwCompletionNotePagingActivity(") :
    COMPLETION.index("static VOID AgxwCompletionDeferredTimer(",
                     COMPLETION.index("VOID AgxwCompletionNotePagingActivity("))
]
require(
    "SchedulerCompletionTimerArmed" in quiet
    and "KeSetTimer(" in quiet
    and "AGXW_SCHEDULER_COMPLETION_DELAY_100NS" in quiet
    and "AgxwCompletionNotePagingActivity(adapter);" in PAGING,
    "later CPU paging operations do not extend the retained terminal quiet interval",
)
timer_callback_start = deferred.rindex(
    "static VOID AgxwCompletionDeferredTimer("
)
timer_callback = deferred[
    timer_callback_start :
    deferred.index(
        "static VOID AgxwCompletionHardwarePollTimer(",
        timer_callback_start,
    )
]
require(
    timer_callback.index("SchedulerCompletionTimerArmed, 0")
    < timer_callback.index("AgxwCompletionQueueHardwarePollWorker(adapter)")
    and "AgxwCompletionQueueDpc(adapter)" not in timer_callback,
    "the deferred callback does not hand scheduler terminals to PASSIVE work",
)
require(
    "residual_generation =" in timer_callback
    and "SchedulerDpcRequestGeneration" in timer_callback
    and "SchedulerDpcAckGeneration" in timer_callback
    and "!adapter->PnpRetainedStop && adapter->Started" in timer_callback
    and "adapter->DisplayStarted" in timer_callback
    and "adapter->PnpRetainedStop" in timer_callback
    and "AgxwCompletionRetryDpc(adapter)" in timer_callback
    and timer_callback.index("if (residual_generation &&")
        < timer_callback.index("AgxwCompletionQueueHardwarePollWorker(adapter)"),
    "deferred timer strands a callback-tail scheduler generation",
)
require(
    "AgxwCompletionInitializeDeferred(adapter);" in DRIVER
    and DRIVER.index("AgxwCompletionInitializeDeferred(adapter);")
    < DRIVER.index("agxw_completion_store_init(&adapter->CompletionStore);")
    and "!AgxwCompletionCancelDeferred(adapter)" in DRIVER
    and DRIVER.index("!AgxwCompletionCancelDeferred(adapter)")
    < DRIVER.index("AgxwDestroyQueueBackend(adapter);"),
    "adapter lifetime does not initialize/cancel deferred completion safely",
)
cancel_start = COMPLETION.index("BOOLEAN AgxwCompletionCancelDeferred(")
cancel_end = COMPLETION.index("static BOOLEAN AgxwApplicationRingPeek(")
cancel = COMPLETION[cancel_start:cancel_end]
require(
    cancel.index("AgxwCompletionCancelTimerProducers(Adapter)")
        < cancel.index("KeFlushQueuedDpcs()")
        < cancel.index("AgxwCompletionWaitHardwarePollWorker(Adapter)")
    and "AgxwCompletionWaitSchedulerDpc(Adapter)" in cancel
    and "return FALSE" in cancel,
    "final removal can free the adapter behind a late timer DPC/work item",
)
quiesce_deferred = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCompletionWaitSchedulerDpc(") :
    COMPLETION.index("static BOOLEAN AgxwApplicationRingPeek(")
]
require(
    "SchedulerDpcActive" in quiesce_deferred
    and "SchedulerDpcRequestGeneration" in quiesce_deferred
    and "SchedulerDpcAckGeneration" in quiesce_deferred
    and "AgxwCompletionWaitHardwarePollWorker(Adapter) &&" in
        quiesce_deferred
    and "AgxwCompletionWaitSchedulerDpc(Adapter)" in quiesce_deferred,
    "StopDevice can cross a queued/active scheduler DPC generation",
)
require(
    "AcceptedSubmissionCount" in COMPLETION
    and "SubmissionPublicationInFlight" in COMPLETION
    and "AgxwImmediateFenceQueueEmpty(Adapter)" in COMPLETION,
    "drain-to-idle preempt ignores live or publishing work",
)
dispatch = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomesOwned(") :
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomes(")
]
require(
    "accepted == 0" in dispatch
    and dispatch.index("ExReleasePushLockExclusive(&Adapter->DeviceLock)")
        < dispatch.rindex("AgxwCompletionWakePreemptIfPending(Adapter)")
    and dispatch.index("accepted == 0")
        < dispatch.rindex("AgxwCompletionWakePreemptIfPending(Adapter)"),
    "the last accepted submission can retire without waking queued preemption",
)
preempt_ddi = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwPreemptNotificationTryDdi(") :
    COMPLETION.index("NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(")
]
preempt_entry = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwPreemptCommand(") :
    COMPLETION.index("static NTSTATUS AgxwCddPatchPublicStatus(")
]
require(
    "KeGetCurrentIrql() > DISPATCH_LEVEL" in preempt_ddi
    and "DxgkCbSynchronizeExecution(" in preempt_ddi
    and "AgxwCompletionSynchronizedNotify" in preempt_ddi
    and "DxgkInterruptSynchronizeMutex" not in preempt_ddi
    and "DxgkInterruptSynchronizeOwner" not in preempt_ddi
    and "PreemptImmediateSyncAttempts" in preempt_ddi
    and "PreemptImmediateSyncStatus" in preempt_ddi
    and "PreemptImmediateCallbackResult" in preempt_ddi
    and "PreemptImmediateNotified" in preempt_ddi
    and "DXGK_INTERRUPT_DMA_PREEMPTED" in preempt_ddi,
    "idle preemption is not acknowledged through the DISPATCH-safe synchronized path",
)
require(
    preempt_entry.index("AgxwPreemptNotificationEnqueue(")
        < preempt_entry.index("AgxwPreemptNotificationTryDdi(")
        < preempt_entry.index("AgxwPreemptNotificationPopExact(")
    and preempt_entry.index("AgxwSubmitDrainGateAcquire(adapter)")
        < preempt_entry.index("PreemptCommandCount")
    and "&drain_owned" in preempt_entry
    and preempt_entry.count("AgxwSubmitDrainGateRelease(adapter)") == 3
    and "AgxwPreemptCanAcknowledge(adapter)" in preempt_entry
    and "AgxwCompletionQueueDpc(adapter)" in preempt_entry
    and "AgxwCompletionArmDeferred(adapter)" in preempt_entry
    and preempt_entry.index("AgxwPreemptDrainRelease(adapter)")
        < preempt_entry.rindex("AgxwSubmitDrainGateRelease(adapter)")
    and "PreemptImmediateCanAcknowledge" in preempt_entry
    and "PreemptImmediatePopFailures" in preempt_entry,
    "preempt DDI can reorder, duplicate, or strand a synchronized terminal",
)
abandon = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(") :
    COMPLETION.index("NTSTATUS AgxwPreemptCommand(")
]
abandon_order = (
    "AgxwQueueCompletionFailAllLocked(",
    "AgxwQueueCompletionNotificationBeginLocked(",
    "AgxwQueueSubmitBackingRetireTokenLocked(",
    "AgxwQueueCompletionNotificationCommitLocked(",
    "InterlockedDecrement(\n            &Adapter->AcceptedSubmissionCount)",
    "agxw_completion_store_init(",
)
positions = [abandon.index(token) for token in abandon_order]
require(
    positions == sorted(positions)
    and abandon.count("agxw_completion_notification_cancel(") == 2
    and abandon.index("AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(")
        < abandon.index("agxw_completion_notification_cancel(")
        < abandon.index("AgxwQueueSubmitBackingRetireTokenLocked(")
        < abandon.rindex("agxw_completion_notification_cancel(")
        < abandon.index("AgxwQueueCompletionNotificationCommitLocked(")
    and "AgxwCompletionSynchronize(" not in abandon
    and "AgxwCompletionNotifyScheduler(" not in abandon,
    "post-ASC-STOP abandonment can tear retryable backing from its owner",
)
require(
    "notification.succeeded ? TRUE : FALSE" in abandon
    and "notification.token, FALSE" not in abandon,
    "TDR abandonment can rewrite an already-terminal success as failed backing",
)

# Fail-all changes only hardware-live outcomes.  A success already retired by
# firmware remains the ordered head and must retain success polarity while a
# later live token becomes RESET-failed; otherwise idempotent completion retry
# observes a success/finalized-failure mismatch forever.
outcomes = [(6, True), (7, None)]
after_fail_all = [
    (token, succeeded if succeeded is not None else False)
    for token, succeeded in outcomes
]
finalized = [
    (token, succeeded) for token, succeeded in after_fail_all
]
require(
    finalized == [(6, True), (7, False)],
    "reset polarity model rewrote the pre-existing terminal success",
)
require(
    "AgxwLegacyNotificationRetainPagingOwned(" in abandon
    and abandon.index("AgxwLegacyDrainAcquireOrWake(Adapter)")
        < abandon.index("AgxwLegacyNotificationRetainPagingOwned(")
    and abandon.index("if (RetainPagingTerminals)")
        < abandon.index("AgxwLegacyNotificationRetainPagingOwned(")
        < abandon.index("} else {")
        < abandon.index(
            "RtlZeroMemory(\n                Adapter->LegacySchedulerNotifications")
    and abandon.index("AgxwCompletionArmDeferred(Adapter)")
        < abandon.rindex("AgxwLegacyDrainRelease(Adapter)"),
    "TDR abandonment can erase or race a reset-recovery paging terminal",
)
require(
    abandon.count("MailboxQuiescing") >= 1
    and "TdrDmaQuiesced" in abandon
    and COMPLETION.count("&Adapter->MailboxQuiescing, 0, 0) != 0") >= 2,
    "notification retry can escape TDR mailbox quiescence",
)
quiesce = DRIVER[
    DRIVER.index("static BOOLEAN AgxwQuiesceGpuDmaFailStop(") :
    DRIVER.index("static NTSTATUS AgxwSetPowerState(")
]
require(
    quiesce.index("ntasi_asc_cpu_running(")
    < quiesce.index("AgxwCompletionAbandonAfterDmaStopLocked(")
    < quiesce.index("Adapter->InitdataPublished = FALSE"),
    "TDR abandonment escaped ASC STOP/Initdata ownership order",
)
require(
    "ntasi_asc_cpu_status(" not in quiesce,
    "TDR gates on AppleAscCore's diagnostic-only CPU_STATUS encoding",
)
query = COMPLETION[COMPLETION.index("NTSTATUS AgxwQueryCurrentFence(") :]
require(
    query.index("AgxwCompletionRetryLegacyNotification(adapter)")
    < query.index("LastCompletedFence"),
    "QueryCurrentFence snapshots before retrying retained completions",
)
legacy_retry = COMPLETION[
    COMPLETION.index("BOOLEAN AgxwCompletionRetryLegacyNotification(") :
    COMPLETION.index("static BOOLEAN AgxwPreemptNotificationEnqueue(")
]
require(
    "PreemptNotificationWakePending" in COMPLETION
    and "LONG AgxwCompletionPublicationRelease(" in COMPLETION
    and "AgxwCompletionWakePreemptIfPending(Adapter)" in legacy_retry
    and "AgxwCompletionPublicationRelease" in SUBMIT,
    "a publication or legacy-fence gate can strand queued preemption",
)
require(
    "Stopping" in legacy_retry
    and "MailboxQuiescing" in legacy_retry
    and "AgxwLegacyNotificationRetainPagingOwned(" in legacy_retry
    and legacy_retry.index("AgxwLegacyNotificationRetainPagingOwned(")
        < legacy_retry.index("AgxwLegacyNotificationTry("),
    "post-TDR retry can leak old nonpaging state or discard paging terminals",
)
preempt_retry = COMPLETION[
    COMPLETION.index("BOOLEAN AgxwCompletionRetryPreemptNotification(") :
    COMPLETION.index("NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(")
]
for retry, label, release in (
    (legacy_retry, "legacy", "AgxwLegacyDrainRelease(Adapter)"),
    (preempt_retry, "preempt", "AgxwPreemptDrainRelease(Adapter)"),
):
    require(
        "KeGetCurrentIrql() != PASSIVE_LEVEL" in retry
        and "completed < AGXW_SCHEDULER_DPC_NOTIFICATION_BUDGET" in retry
        and "completed++" in retry
        and "if (notified)" in retry
        and retry.index("AgxwCompletionQueueDpc(Adapter)")
            < retry.rindex(release)
        and retry.index("AgxwCompletionArmDeferred(Adapter)")
            < retry.rindex(release)
        and "return pending;" in retry,
        f"{label} scheduler drain is not PASSIVE-only and progress-bounded",
    )

# Both scheduler FIFOs use one atomic ACTIVE/WAKE word. A producer which beats
# ACTIVE->0 forces a rerun; a producer which loses that race acquires ACTIVE and
# owns its own timer publication. A timer spent while ACTIVE also leaves WAKE.
ACTIVE = 1
WAKE = 2


def acquire_or_wake(state: int) -> tuple[int, bool]:
    if state & ACTIVE:
        return state | WAKE, False
    return ACTIVE, True


state, owned = acquire_or_wake(ACTIVE)  # producer before release
require(state == ACTIVE | WAKE and not owned,
        "scheduler producer did not transfer a durable rerun")
state &= ~WAKE                         # owner consumes rerun and re-arms
require(state == ACTIVE,
        "scheduler owner dropped ACTIVE while consuming rerun")
state = 0                              # final ACTIVE->0
state, owned = acquire_or_wake(state)  # producer after release
require(state == ACTIVE and owned,
        "post-release scheduler producer did not acquire publication")

for prefix in ("Legacy", "Preempt"):
    require(
        f"#define AGXW_{prefix.upper()}_DRAIN_ACTIVE 0x1L" in COMPLETION
        and f"#define AGXW_{prefix.upper()}_DRAIN_WAKE 0x2L" in COMPLETION
        and f"Agxw{prefix}DrainAcquireOrWake" in COMPLETION
        and f"Agxw{prefix}DrainRelease" in COMPLETION,
        f"{prefix.lower()} drain lacks atomic ACTIVE/WAKE handoff",
    )

# Continuous refill cannot extend one retry invocation past the fixed budget;
# the residual FIFO is explicitly handed to the next PASSIVE worker run.
budget = 64
queued = 256
completed = 0
while completed < budget and queued:
    queued -= 1
    queued += 1  # adversarial producer refills every consumed entry
    completed += 1
require(
    completed == budget and queued != 0,
    "continuous-refill model did not stop at the notification budget",
)
require(
    "MailboxQuiescing" not in timer_callback and "Stopping" in timer_callback,
    "the paging completion timer is incorrectly coupled to firmware mailbox state",
)
require(
    "Transaction.allocations[0]" in QUEUE
    and "NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS" in QUEUE
    and "Config.driver_stamps_dva" in QUEUE,
    "Event completion is not reading the driver-owned firmware stamps",
)
require(
    "AgxwCompletionRetryLegacyNotification(adapter)" not in DRIVER
    and "AgxwCompletionRetryPreemptNotification(adapter)" not in DRIVER
    and "DxgkCbNotifyDpc(" in DRIVER,
    "DPC still delivers scheduler notifications instead of only NotifyDpc",
)

passive_worker = COMPLETION[
    COMPLETION.index("static VOID AgxwCompletionHardwarePollWorker(PVOID Context)") :
    COMPLETION.index("VOID AgxwCompletionNotePagingActivity(")
]
require(
    passive_worker.index("AgxwCompletionRetryLegacyNotification(adapter)")
    < passive_worker.index("AgxwCompletionDrainApplicationRing(adapter)")
    < passive_worker.index("AgxwCompletionRetryPreemptNotification(adapter)"),
    "PASSIVE completion worker does not own every scheduler terminal source",
)

print("check-completion-ddi: PASS")
