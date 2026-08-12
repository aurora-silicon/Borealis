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
    "AgxwQueueCompletionNotificationCommitLocked(",
    "AgxwQueueSubmitBackingRetireTokenLocked(",
    "InterlockedDecrement(",
)
positions = [dispatch.index(token) for token in dispatch_order]
require(
    positions == sorted(positions),
    "post-notify outcome/operation/backing retirement order changed",
)
require(
    "agxw_completion_notification_cancel(" in dispatch
    and "return STATUS_RETRY;" in dispatch,
    "a failed synchronized notification is not retained for retry",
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
    "DXGK_INTERRUPT_DMA_FAULTED" not in COMPLETION,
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
timer_callback = deferred[
    deferred.index("static VOID AgxwCompletionDeferredTimer(", 1) :
    deferred.index("VOID AgxwCompletionInitializeDeferred(")
]
require(
    timer_callback.index("SchedulerCompletionTimerArmed, 0")
    < timer_callback.index("AgxwCompletionQueueDpc(adapter)"),
    "the deferred callback queues dxgkrnl before releasing timer ownership",
)
require(
    "AgxwCompletionInitializeDeferred(adapter);" in DRIVER
    and DRIVER.index("AgxwCompletionInitializeDeferred(adapter);")
    < DRIVER.index("agxw_completion_store_init(&adapter->CompletionStore);")
    and "AgxwCompletionCancelDeferred(adapter);" in DRIVER
    and DRIVER.index("AgxwCompletionCancelDeferred(adapter);")
    < DRIVER.index("AgxwDestroyQueueBackend(adapter);"),
    "adapter lifetime does not initialize/cancel deferred completion safely",
)
require(
    "AcceptedSubmissionCount" in COMPLETION
    and "SubmissionPublicationInFlight" in COMPLETION
    and "AgxwImmediateFenceQueueEmpty(Adapter)" in COMPLETION,
    "drain-to-idle preempt ignores live or publishing work",
)
abandon = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(") :
    COMPLETION.index("NTSTATUS AgxwPreemptCommand(")
]
abandon_order = (
    "AgxwQueueCompletionFailAllLocked(",
    "AgxwQueueCompletionNotificationBeginLocked(",
    "AgxwQueueCompletionNotificationCommitLocked(",
    "AgxwQueueSubmitBackingRetireTokenLocked(",
    "agxw_completion_store_init(",
)
positions = [abandon.index(token) for token in abandon_order]
require(
    positions == sorted(positions)
    and "AgxwCompletionSynchronize(" not in abandon
    and "AgxwCompletionNotifyScheduler(" not in abandon,
    "post-ASC-STOP abandonment notifies or releases ledgers out of order",
)
require(
    "AgxwLegacyNotificationRetainPagingOwned(" in abandon
    and abandon.index("LegacySchedulerDrainOwner, 1, 0")
        < abandon.index("AgxwLegacyNotificationRetainPagingOwned(")
    and "RtlZeroMemory(\n            Adapter->LegacySchedulerNotifications" not in abandon
    and "AgxwCompletionArmDeferred(Adapter)" in abandon,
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
    COMPLETION.index("VOID AgxwCompletionRetryLegacyNotification(") :
    COMPLETION.index("static BOOLEAN AgxwPreemptNotificationEnqueue(")
]
require(
    "Stopping" in legacy_retry
    and "MailboxQuiescing" in legacy_retry
    and "AgxwLegacyNotificationRetainPagingOwned(" in legacy_retry
    and legacy_retry.index("AgxwLegacyNotificationRetainPagingOwned(")
        < legacy_retry.index("AgxwLegacyNotificationTry("),
    "post-TDR retry can leak old nonpaging state or discard paging terminals",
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
    "AgxwCompletionRetryLegacyNotification(adapter);" in DRIVER
    and "AgxwCompletionRetryPreemptNotification(adapter);" in DRIVER
    and "DxgkCbNotifyDpc(" in DRIVER,
    "DPC does not retry notifications before NotifyDpc",
)

print("check-completion-ddi: PASS")
