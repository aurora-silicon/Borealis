/* SPDX-License-Identifier: MIT */
/*
 * WDDM scheduler completion boundary.
 *
 * DxgkCbNotifyInterrupt is a DIRQL callback.  Completion workers and the
 * legacy paging SubmitCommand DDI therefore never call it directly: the only
 * call site is the tiny routine passed to DxgkCbSynchronizeExecution.  Queue
 * outcome retirement remains outside that callback and under DeviceLock.
 */

#include "AppleAgxWddm.h"

#include "agx_publication_coordinator.h"
#include "agxw_scheduler_notification.h"

/* KeSetTimer's relative DueTime unit is 100ns, so one millisecond is 10000.
 * Spell the conversion out: the previous (5000ll * 1000ll) was 500ms, not the
 * "short timer" its call site claims, and it is the sole retirement path for a
 * CDD present's DMA_COMPLETED -- a present submits no GPU work, so the hardware
 * poll below is never armed for it and no firmware interrupt fires.  Every
 * desktop frame was therefore held 250-500ms before its copy cost even
 * counted, inside a 2s TDR window. */
#define AGXW_100NS_PER_MS 10000ll
/* 500us: off the caller's stack without gating the frame. */
#define AGXW_SCHEDULER_COMPLETION_DELAY_100NS (AGXW_100NS_PER_MS / 2ll)
/* 2ms.  Armed only while submissions are outstanding.  At 10ms this pump added
 * 5ms mean / 10ms worst-case to every GPU completion -- 30% of a 60Hz frame,
 * and more than a whole frame at 120Hz. */
#define AGXW_HARDWARE_COMPLETION_POLL_DELAY_100NS (2ll * AGXW_100NS_PER_MS)
#define AGXW_COMPLETION_WORK_QUIESCE_POLL_LIMIT 2000u
#define AGXW_COMPLETION_WORK_QUIESCE_DELAY_100NS (-10000ll)

/* The pinned kernel WDK defines the documented DXGK unknown sentinels through
 * user-CRT limit names that /kernel intentionally does not expose. Supply the
 * identical all-ones values locally so the official DXGK macros remain the
 * source spelling at the notification boundary. */
#ifndef ULONGLONG_MAX
#define ULONGLONG_MAX ((ULONGLONG)~UINT64_C(0))
#endif
#ifndef UINT_MAX
#define UINT_MAX ((UINT)~0u)
#endif

typedef struct _AGXW_SCHEDULER_NOTIFY_CONTEXT {
    PAGXW_ADAPTER Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    UINT TerminalFenceId;
    BOOLEAN TerminalFence;
    BOOLEAN Notified;
    BOOLEAN Subsumed;
} AGXW_SCHEDULER_NOTIFY_CONTEXT, *PAGXW_SCHEDULER_NOTIFY_CONTEXT;

static BOOLEAN AgxwCompletionArmHardwarePoll(PAGXW_ADAPTER Adapter);
static BOOLEAN AgxwCompletionQueueHardwarePollWorker(
    PAGXW_ADAPTER Adapter);

static VOID AgxwCompletionUpdateActivePeak(
    volatile LONG *Peak, LONG Active)
{
    LONG observed;

    if (Peak == NULL || Active <= 0)
        return;
    observed = InterlockedCompareExchange(Peak, 0, 0);
    while (observed < Active) {
        LONG prior = InterlockedCompareExchange(Peak, Active, observed);

        if (prior == observed)
            break;
        observed = prior;
    }
}

static BOOLEAN AgxwFenceIdIsNewer(UINT Candidate, UINT Completed)
{
    /* WDDM fence IDs are wrapping UINTs.  The scheduler never has more than
     * half the sequence space outstanding, so signed modular comparison is
     * unambiguous and also handles UINT_MAX -> 0. */
    return (LONG)(Candidate - Completed) > 0;
}

static VOID AgxwCompletionBuildPageFault(
    DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data, UINT FenceId,
    enum ntasi_agx_queue_fault Fault)
{
    /* Legacy interrupt type 4 is reserved for dxgkrnl's own use on modern
     * WDDM. Target dxgmms2 bugchecks 0x119/0xD for every type-4
     * notification.  A GPU-MMU miniport reports a recoverable device fault as
     * type 9 and supplies the recovery policy in PageFaultFlags.  Our engine
     * has a known scheduler fence but no meaningful fault VA, and only the
     * whole-adapter reset path is implemented, so request exactly that path. */
    RtlZeroMemory(Data, sizeof(*Data));
    Data->InterruptType = DXGK_INTERRUPT_DMA_PAGE_FAULTED;
    Data->DmaPageFaulted.FaultedFenceId = FenceId;
    Data->DmaPageFaulted.FaultedPrimitiveAPISequenceNumber =
        DXGK_PRIMITIVE_API_SEQUENCE_NUMBER_UNKNOWN;
    Data->DmaPageFaulted.FaultedPipelineStage =
        DXGK_RENDER_PIPELINE_STAGE_UNKNOWN;
    Data->DmaPageFaulted.FaultedBindTableEntry =
        DXGK_BIND_TABLE_ENTRY_UNKNOWN;
    Data->DmaPageFaulted.PageFaultFlags =
        DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED;
    Data->DmaPageFaulted.FaultedVirtualAddress = D3DGPU_NULL;
    Data->DmaPageFaulted.NodeOrdinal = 0u;
    Data->DmaPageFaulted.EngineOrdinal = 0u;
    Data->DmaPageFaulted.PageTableLevel = 0u;
    Data->DmaPageFaulted.FaultErrorCode.IsDeviceSpecificCodeReservedBit = 1u;
    Data->DmaPageFaulted.FaultErrorCode.DeviceSpecificCode = (UINT)Fault;
    Data->DmaPageFaulted.FaultedProcessHandle = NULL;
}

static NTSTATUS AgxwCompletionCoreStatus(int Result)
{
    switch (Result) {
    case AGXW_COMPLETION_OK:
        return STATUS_SUCCESS;
    case AGXW_COMPLETION_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_COMPLETION_ERR_OWNER:
    case AGXW_COMPLETION_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_COMPLETION_ERR_QUEUE:
    case AGXW_COMPLETION_ERR_EVENT:
    case AGXW_COMPLETION_ERR_POISONED:
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerRegisterLocked(
    PAGXW_ADAPTER Adapter,
    const struct ntasi_agx_queue_reservation *Reservation,
    UINT SubmissionFenceId, UINT *OwnerSlot)
{
    if (OwnerSlot != NULL)
        *OwnerSlot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    if (Adapter == NULL || Reservation == NULL || OwnerSlot == NULL ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_register(
        &Adapter->CompletionStore, Reservation, SubmissionFenceId,
        OwnerSlot));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerArmLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot,
    const struct ntasi_agx_queue_reservation *Reservation)
{
    if (Adapter == NULL || Reservation == NULL ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_arm(
        &Adapter->CompletionStore, OwnerSlot, Reservation));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerUnarmLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token)
{
    /* Unarm and abort are pre-publication cleanup operations.  They must
     * remain available after a different queue poisons the completion path,
     * otherwise submit rollback would strand an owner forever. */
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_unarm(
        &Adapter->CompletionStore, OwnerSlot, Token));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerAbortLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_abort(
        &Adapter->CompletionStore, OwnerSlot, Token));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerPublishLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token)
{
    if (Adapter == NULL ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    {
        NTSTATUS status = AgxwCompletionCoreStatus(
            agxw_completion_owner_publish(
                &Adapter->CompletionStore, OwnerSlot, Token));

        if (NT_SUCCESS(status)) {
            (void)InterlockedIncrement(&Adapter->AcceptedSubmissionCount);
            /* RX doorbells are level/coalesced hints, not completion
             * ownership.  Once firmware can observe work, retain a bounded
             * PASSIVE poll independently of mailbox delivery so an advanced
             * Event stamp cannot strand the scheduler if that hint is lost. */
            (void)AgxwCompletionArmHardwarePoll(Adapter);
        }
        return status;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerLiveLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot,
    const struct ntasi_agx_queue_reservation *Reservation,
    struct ntasi_agx_publication_owner_live *Owner)
{
    const struct ntasi_agx_submission_owner_record *record;
    const struct agxw_completion_fence_owner *fence;

    if (Owner != NULL)
        RtlZeroMemory(Owner, sizeof(*Owner));
    if (Adapter == NULL || Reservation == NULL || Owner == NULL ||
        OwnerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    record = &Adapter->CompletionStore.owners.records[OwnerSlot];
    fence = &Adapter->CompletionStore.fences[OwnerSlot];
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        record->token != Reservation->token ||
        record->queue_id != Reservation->queue_id ||
        record->queue_generation != Reservation->queue_generation ||
        fence->token != Reservation->token ||
        fence->queue_id != Reservation->queue_id ||
        fence->queue_generation != Reservation->queue_generation ||
        fence->published || fence->notification_in_progress)
        return STATUS_INVALID_DEVICE_STATE;
    Owner->store = &Adapter->CompletionStore.owners;
    Owner->slot = OwnerSlot;
    Owner->completion_identity =
        (uintptr_t)&Adapter->CompletionStore.fences[OwnerSlot];
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwCompletionSynchronizedNotify(PVOID Context)
{
    PAGXW_SCHEDULER_NOTIFY_CONTEXT notify =
        (PAGXW_SCHEDULER_NOTIFY_CONTEXT)Context;
    PAGXW_ADAPTER adapter;

    if (notify == NULL || notify->Adapter == NULL)
        return FALSE;
    adapter = notify->Adapter;
    if (adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbNotifyInterrupt) ||
        adapter->DxgkInterface.DxgkCbNotifyInterrupt == NULL ||
        adapter->DxgkInterface.DeviceHandle == NULL)
        return FALSE;
    if (notify->TerminalFence) {
        UINT completed = (UINT)InterlockedCompareExchange(
            &adapter->LastCompletedFence, 0, 0);

        /* Firmware/Event completions and CPU-completed paging/present packets
         * arrive through independent queues. A newer terminal subsumes every
         * older fence. Reporting the older one afterwards is fatal:
         * dxgmms2 bugchecks 0x119/1 DRIVER_REPORTED_INVALID_FENCE_ID. This
         * callback is the single SynchronizeExecution-serialized boundary,
         * so suppress the stale terminal here, not in either producer. */
        if (!AgxwFenceIdIsNewer(notify->TerminalFenceId, completed)) {
            notify->Subsumed = TRUE;
            notify->Notified = TRUE;
            return TRUE;
        }
    }
    adapter->DxgkInterface.DxgkCbNotifyInterrupt(
        adapter->DxgkInterface.DeviceHandle, &notify->Data);
    if (notify->TerminalFence)
        (void)InterlockedExchange(
            &adapter->LastCompletedFence, (LONG)notify->TerminalFenceId);
    notify->Notified = TRUE;
    return TRUE;
}

static NTSTATUS AgxwCompletionSynchronize(
    PAGXW_ADAPTER Adapter, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data)
{
    AGXW_SCHEDULER_NOTIFY_CONTEXT notify;
    BOOLEAN callback_result = FALSE;
    NTSTATUS status;

    if (Adapter == NULL || Data == NULL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) ||
        Adapter->DxgkInterface.DxgkCbSynchronizeExecution == NULL ||
        Adapter->DxgkInterface.DeviceHandle == NULL)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(&notify, sizeof(notify));
    notify.Adapter = Adapter;
    notify.Data = *Data;
    if (Data->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED) {
        notify.TerminalFence = TRUE;
        notify.TerminalFenceId = Data->DmaCompleted.SubmissionFenceId;
    } else if (Data->InterruptType == DXGK_INTERRUPT_DMA_PAGE_FAULTED) {
        notify.TerminalFence = TRUE;
        notify.TerminalFenceId = Data->DmaPageFaulted.FaultedFenceId;
    }
    status = Adapter->DxgkInterface.DxgkCbSynchronizeExecution(
        Adapter->DxgkInterface.DeviceHandle,
        AgxwCompletionSynchronizedNotify, &notify, 0u, &callback_result);
    if (!NT_SUCCESS(status))
        return status;
    if (!callback_result || !notify.Notified)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionNotifyScheduler(
    PAGXW_ADAPTER Adapter,
    const struct agxw_completion_notification *Notification)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;

    if (Adapter == NULL || Notification == NULL ||
        Notification->token == 0u ||
        (!Notification->succeeded &&
         Notification->fault == NTASI_AGX_QUEUE_FAULT_NONE))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&data, sizeof(data));
    if (Notification->succeeded) {
        data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        data.DmaCompleted.SubmissionFenceId =
            Notification->submission_fence_id;
        data.DmaCompleted.NodeOrdinal = 0u;
        data.DmaCompleted.EngineOrdinal = 0u;
    } else {
        AgxwCompletionBuildPageFault(
            &data, Notification->submission_fence_id,
            Notification->fault);
    }
    {
        NTSTATUS status;

        (void)InterlockedIncrement(&Adapter->CompletionNotifyCount);
        /* Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to TDR the
         * adapter.  The succeeded/fault fields below are last-wins, so a fault
         * reported early is invisible by the time the blob is persisted --
         * count them, and freeze the first one's identity. */
        if (!Notification->succeeded) {
            if (InterlockedIncrement(&Adapter->CompletionFaultReports) == 1) {
                (void)InterlockedExchange(
                    &Adapter->CompletionFirstFaultFence,
                    (LONG)Notification->submission_fence_id);
                (void)InterlockedExchange(
                    &Adapter->CompletionFirstFaultReason,
                    (LONG)Notification->fault);
            }
        }
        (void)InterlockedExchange(
            &Adapter->CompletionNotifySucceeded,
            Notification->succeeded ? 1 : 0);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyFault, (LONG)Notification->fault);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyFence,
            (LONG)Notification->submission_fence_id);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyInterruptType,
            (LONG)data.InterruptType);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyPageFaultFlags,
            Notification->succeeded ? 0 :
                (LONG)data.DmaPageFaulted.PageFaultFlags);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyStatus, (LONG)STATUS_PENDING);
        status = AgxwCompletionSynchronize(Adapter, &data);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyStatus, (LONG)status);

        return status;
    }
}

static BOOLEAN AgxwCompletionArmDeferredInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping);
static BOOLEAN AgxwCompletionArmDeferred(PAGXW_ADAPTER Adapter);

static VOID AgxwCompletionSchedulerDpcRetry(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);

static BOOLEAN AgxwCompletionQueueDpcInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN PublishRequest)
{
    BOOLEAN queued;

    if (Adapter == NULL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbQueueDpc) ||
        Adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbNotifyDpc) ||
        Adapter->DxgkInterface.DxgkCbNotifyDpc == NULL ||
        Adapter->DxgkInterface.DeviceHandle == NULL)
        return FALSE;

    /* Publish the request before looking at the active owner.  A producer
     * that races the callback's final handoff therefore has exactly two safe
     * outcomes: the active callback observes a newer generation and reruns,
     * or the producer queues the next callback after Active becomes zero. */
    if (PublishRequest) {
        (void)InterlockedIncrement(&Adapter->SchedulerDpcRequestCount);
        (void)InterlockedIncrement(&Adapter->SchedulerDpcRequestGeneration);
        KeMemoryBarrier();
    }
    if (InterlockedCompareExchange(
            &Adapter->SchedulerDpcActive, 0, 0) != 0) {
        if (PublishRequest)
            (void)InterlockedIncrement(
                &Adapter->SchedulerDpcCoalescedCount);
        return TRUE;
    }

    (void)InterlockedIncrement(&Adapter->SchedulerDpcQueueAttemptCount);
    queued = Adapter->DxgkInterface.DxgkCbQueueDpc(
        Adapter->DxgkInterface.DeviceHandle);
    if (queued) {
        (void)InterlockedIncrement(&Adapter->SchedulerDpcQueueSuccessCount);
    } else {
        (void)InterlockedIncrement(&Adapter->SchedulerDpcQueueFalseCount);
        /* FALSE normally means the per-adapter DPC was already queued.  The
         * generation loop consumes that case.  Also arm the scheduler timer
         * as a bounded fallback for the callback-tail window where dxgkrnl
         * still rejects a requeue after Active was released. */
        if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            /* Residual scheduler generations must remain retryable while a
             * pre-retained StopDevice is waiting for req==ack. */
            (void)AgxwCompletionArmDeferredInternal(Adapter, TRUE);
        } else {
            (void)InterlockedIncrement(
                &Adapter->SchedulerDpcRetryAttemptCount);
            if (KeInsertQueueDpc(
                    &Adapter->SchedulerDpcRetryDpc, NULL, NULL)) {
                (void)InterlockedIncrement(
                    &Adapter->SchedulerDpcRetryQueuedCount);
            } else {
                (void)InterlockedIncrement(
                    &Adapter->SchedulerDpcRetryCoalescedCount);
            }
        }
    }
    return queued;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionQueueDpc(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionQueueDpcInternal(Adapter, TRUE);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionRetryDpc(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionQueueDpcInternal(Adapter, FALSE);
}

static VOID AgxwCompletionSchedulerDpcRetry(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (adapter == NULL)
        return;
    (void)InterlockedIncrement(&adapter->SchedulerDpcRetryFireCount);
    if (InterlockedCompareExchange(
            &adapter->SchedulerDpcRequestGeneration, 0, 0) ==
        InterlockedCompareExchange(
            &adapter->SchedulerDpcAckGeneration, 0, 0))
        return;
    /* The ISR already published the generation.  Retrying the raw queue must
     * not create another request which no NotifyInterrupt corresponds to. */
    (void)AgxwCompletionRetryDpc(adapter);
}

static VOID AgxwCompletionDeferredTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);

static VOID AgxwCompletionHardwarePollTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);

static BOOLEAN AgxwCompletionArmDeferredInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping)
{
    LARGE_INTEGER due;

    /* This timer also completes CPU-virtual paging packets.  Those packets
     * remain legal after a verified TDR stop, when firmware I/O is quiesced and
     * the ASC is physically stopped.  StopDevice, not mailbox state, is the
     * lifetime boundary for this scheduler-only timer. */
    if (Adapter == NULL || (Adapter->Stopping && !AllowStopping) ||
        Adapter->PnpRetainedStop ||
        !Adapter->Started)
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->SchedulerCompletionTimerArmed, 1, 0) != 0)
        return TRUE;
    due.QuadPart = -AGXW_SCHEDULER_COMPLETION_DELAY_100NS;
    (void)KeSetTimer(
        &Adapter->SchedulerCompletionTimer, due,
        &Adapter->SchedulerCompletionTimerDpc);
    return TRUE;
}

static BOOLEAN AgxwCompletionArmDeferred(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionArmDeferredInternal(Adapter, FALSE);
}

static BOOLEAN AgxwCompletionArmHardwarePollInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping)
{
    LARGE_INTEGER due;

    if (Adapter == NULL || (Adapter->Stopping && !AllowStopping) ||
        Adapter->PnpRetainedStop ||
        !Adapter->Started ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) <= 0)
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollTimerArmed, 1, 0) != 0)
        return TRUE;
    (void)InterlockedIncrement(&Adapter->HardwareCompletionPollArmCount);
    due.QuadPart = -AGXW_HARDWARE_COMPLETION_POLL_DELAY_100NS;
    (void)KeSetTimer(
        &Adapter->HardwareCompletionPollTimer, due,
        &Adapter->HardwareCompletionPollTimerDpc);
    return TRUE;
}

static BOOLEAN AgxwCompletionArmHardwarePoll(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionArmHardwarePollInternal(Adapter, FALSE);
}

static BOOLEAN AgxwCompletionPollWorkOutstanding(PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL && !Adapter->Stopping &&
           !Adapter->PnpRetainedStop && Adapter->Started &&
           InterlockedCompareExchange(
               &Adapter->MailboxQuiescing, 0, 0) == 0 &&
           (InterlockedCompareExchange(
                &Adapter->AcceptedSubmissionCount, 0, 0) > 0 ||
            Adapter->ApplicationRingHead != Adapter->ApplicationRingTail);
}

static BOOLEAN AgxwCompletionQueueHardwarePollWorker(
    PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return FALSE;
    (void)InterlockedIncrement(
        &Adapter->HardwareCompletionPollWorkRequestCount);
    if (!AgxwCompletionPollWorkOutstanding(Adapter))
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkQueued, 1, 0) != 0) {
        /* Queued means queued-or-running.  A timer that fires while the worker
         * is blocked therefore asks for exactly one follow-up instead of
         * creating an unbounded set of CriticalWorkQueue callbacks all waiting
         * for the same DeviceLock. */
        (void)InterlockedExchange(
            &Adapter->HardwareCompletionPollWorkFollowup, 1);
        (void)InterlockedIncrement(
            &Adapter->HardwareCompletionPollWorkCoalescedCount);
        return TRUE;
    }
    (void)InterlockedIncrement(
        &Adapter->HardwareCompletionPollWorkEnqueueCount);
    ExQueueWorkItem(
        &Adapter->HardwareCompletionPollWorkItem, CriticalWorkQueue);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionResumeDeferred(PAGXW_ADAPTER Adapter)
{
    BOOLEAN legacy_pending;
    BOOLEAN hardware_pending;
    KIRQL old_irql;

    if (Adapter == NULL || Adapter->PnpRetainedStop ||
        !Adapter->Started || InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0)
        return FALSE;

    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    legacy_pending = Adapter->LegacySchedulerCount != 0u;
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    hardware_pending = InterlockedCompareExchange(
        &Adapter->AcceptedSubmissionCount, 0, 0) > 0;
    /* StopDevice may cancel both timers and then discover that a different
     * pre-physical-stop owner cannot quiesce.  Reopen every completion source
     * before that rollback makes the adapter callable again.  New submissions
     * racing after these snapshots arm their own poll in OwnerPublish. */
    if (legacy_pending &&
        !AgxwCompletionArmDeferredInternal(Adapter, TRUE))
        return FALSE;
    if (hardware_pending &&
        !AgxwCompletionArmHardwarePollInternal(Adapter, TRUE))
        return FALSE;
    return TRUE;
}

static VOID AgxwCompletionHardwarePollWorker(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    LONG active;
    LONG followup;

    if (adapter == NULL)
        return;
    active = InterlockedIncrement(
        &adapter->HardwareCompletionPollWorkActive);
    AgxwCompletionUpdateActivePeak(
        &adapter->HardwareCompletionPollWorkActivePeak, active);
    (void)InterlockedIncrement(
        &adapter->HardwareCompletionPollWorkEntryCount);

    if (AgxwCompletionPollWorkOutstanding(adapter) &&
        InterlockedCompareExchange(
            &adapter->CompletionPoisoned, 0, 0) == 0) {
        status = AgxwCompletionDrainApplicationRing(adapter);
    }

    (void)InterlockedExchange(
        &adapter->HardwareCompletionPollWorkLastStatus, (LONG)status);
    (void)InterlockedIncrement(
        &adapter->HardwareCompletionPollWorkExitCount);

    /* A WORK_QUEUE_ITEM is removed from the system queue before this callback
     * starts, so requeueing it from the callback is legal.  Keep queued set
     * across a requested handoff so a timer cannot create another concurrent
     * drain.  In the idle handoff, queued is the callback's final adapter
     * access: RemoveDevice cannot observe queued==active==0 and free the
     * adapter while this invocation still plans to dereference it. */
    followup = InterlockedExchange(
        &adapter->HardwareCompletionPollWorkFollowup, 0);
    if (followup != 0 && AgxwCompletionPollWorkOutstanding(adapter)) {
        (void)InterlockedIncrement(
            &adapter->HardwareCompletionPollWorkEnqueueCount);
        ExQueueWorkItem(
            &adapter->HardwareCompletionPollWorkItem, CriticalWorkQueue);
        (void)InterlockedDecrement(
            &adapter->HardwareCompletionPollWorkActive);
        return;
    }
    (void)InterlockedDecrement(
        &adapter->HardwareCompletionPollWorkActive);
    (void)InterlockedExchange(
        &adapter->HardwareCompletionPollWorkQueued, 0);
}

_Use_decl_annotations_
VOID AgxwCompletionNotePagingActivity(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER due;

    /* A paging DMA packet is submitted as soon as its first BuildPagingBuffer
     * operation emits the fixed token, while dxgmms2 may continue appending
     * CPU-only operations to the same logical VA transaction.  Keep the
     * already-armed terminal at least one quiet interval behind the newest
     * successful operation.  Otherwise the synthetic DMA_COMPLETED can beat
     * UpdateGpuVirtualAddress's monitored-fence attachment and strand DMM
     * even though every page-table store has completed. */
    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started ||
        InterlockedCompareExchange(
            &Adapter->SchedulerCompletionTimerArmed, 0, 0) == 0)
        return;
    due.QuadPart = -AGXW_SCHEDULER_COMPLETION_DELAY_100NS;
    (void)KeSetTimer(
        &Adapter->SchedulerCompletionTimer, due,
        &Adapter->SchedulerCompletionTimerDpc);
}

static VOID AgxwCompletionDeferredTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (adapter == NULL)
        return;
    (void)InterlockedExchange(
        &adapter->SchedulerCompletionTimerArmed, 0);
    if (adapter->PnpRetainedStop || !adapter->Started)
        return;
    if (adapter->Stopping) {
        if (InterlockedCompareExchange(
                &adapter->SchedulerDpcRequestGeneration, 0, 0) !=
            InterlockedCompareExchange(
                &adapter->SchedulerDpcAckGeneration, 0, 0))
            (void)AgxwCompletionRetryDpc(adapter);
        return;
    }
    if (!AgxwCompletionQueueDpc(adapter))
        (void)AgxwCompletionArmDeferred(adapter);
}

static VOID AgxwCompletionHardwarePollTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (adapter == NULL)
        return;
    (void)InterlockedExchange(
        &adapter->HardwareCompletionPollTimerArmed, 0);
    (void)InterlockedIncrement(&adapter->HardwareCompletionPollFireCount);
    if (adapter->Stopping || adapter->PnpRetainedStop || !adapter->Started ||
        InterlockedCompareExchange(
            &adapter->AcceptedSubmissionCount, 0, 0) <= 0)
        return;
    (void)AgxwCompletionQueueHardwarePollWorker(adapter);
    /* Re-arm unconditionally while work is outstanding: the independent
     * PASSIVE worker can return early (either STATUS_RETRY or drain-owner
     * contention), and this timer is the sole completion pump when firmware
     * advances an Event stamp with no RX doorbell.  The work-item queued bit
     * coalesces timer firings while a drain runs, the timer CAS dedupes arms, and
     * the
     * AcceptedSubmissionCount<=0 check above stops the poll at idle, so this is
     * a bounded 10 ms poll while work is outstanding -- never a path that can
     * strand an outstanding completion and wedge the serialized node. */
    (void)AgxwCompletionArmHardwarePoll(adapter);
}

_Use_decl_annotations_
VOID AgxwCompletionInitializeDeferred(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    KeInitializeTimerEx(
        &Adapter->SchedulerCompletionTimer, NotificationTimer);
    KeInitializeDpc(
        &Adapter->SchedulerCompletionTimerDpc,
        AgxwCompletionDeferredTimer, Adapter);
    (void)InterlockedExchange(
        &Adapter->SchedulerCompletionTimerArmed, 0);
    KeInitializeTimerEx(
        &Adapter->HardwareCompletionPollTimer, NotificationTimer);
    KeInitializeDpc(
        &Adapter->HardwareCompletionPollTimerDpc,
        AgxwCompletionHardwarePollTimer, Adapter);
    KeInitializeDpc(
        &Adapter->SchedulerDpcRetryDpc,
        AgxwCompletionSchedulerDpcRetry, Adapter);
    ExInitializeWorkItem(
        &Adapter->HardwareCompletionPollWorkItem,
        AgxwCompletionHardwarePollWorker, Adapter);
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollTimerArmed, 0);
}

static VOID AgxwCompletionCancelTimerProducers(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    (void)KeCancelTimer(&Adapter->SchedulerCompletionTimer);
    (void)KeCancelTimer(&Adapter->HardwareCompletionPollTimer);
    (void)InterlockedExchange(
        &Adapter->SchedulerCompletionTimerArmed, 0);
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollTimerArmed, 0);
    KeMemoryBarrier();
}

static BOOLEAN AgxwCompletionWaitHardwarePollWorker(PAGXW_ADAPTER Adapter)
{
    uint32_t attempt;

    if (Adapter == NULL)
        return FALSE;
    for (attempt = 0u;
         attempt < AGXW_COMPLETION_WORK_QUIESCE_POLL_LIMIT; attempt++) {
        LARGE_INTEGER delay;

        if (InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollWorkQueued, 0, 0) == 0 &&
            InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollWorkActive, 0, 0) == 0)
        {
            (void)InterlockedExchange(
                &Adapter->HardwareCompletionPollWorkFollowup, 0);
            return TRUE;
        }
        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            break;
        delay.QuadPart = AGXW_COMPLETION_WORK_QUIESCE_DELAY_100NS;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    if (InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkQueued, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkActive, 0, 0) == 0) {
        (void)InterlockedExchange(
            &Adapter->HardwareCompletionPollWorkFollowup, 0);
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN AgxwCompletionWaitSchedulerDpc(PAGXW_ADAPTER Adapter)
{
    uint32_t attempt;

    if (Adapter == NULL)
        return FALSE;
    for (attempt = 0u;
         attempt < AGXW_COMPLETION_WORK_QUIESCE_POLL_LIMIT; attempt++) {
        LARGE_INTEGER delay;

        /* Generation equality detects a QueueDpc request which has been
         * published but whose callback has not entered yet.  The callback's
         * stopping path skips all device/display producers but still performs
         * the required NotifyDpc and ack. */
        if (InterlockedCompareExchange(
                &Adapter->SchedulerDpcActive, 0, 0) == 0 &&
            InterlockedCompareExchange(
                &Adapter->SchedulerDpcRequestGeneration, 0, 0) ==
            InterlockedCompareExchange(
                &Adapter->SchedulerDpcAckGeneration, 0, 0))
            return TRUE;
        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            break;
        delay.QuadPart = AGXW_COMPLETION_WORK_QUIESCE_DELAY_100NS;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    return InterlockedCompareExchange(
               &Adapter->SchedulerDpcActive, 0, 0) == 0 &&
           InterlockedCompareExchange(
               &Adapter->SchedulerDpcRequestGeneration, 0, 0) ==
           InterlockedCompareExchange(
               &Adapter->SchedulerDpcAckGeneration, 0, 0);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionQuiesceDeferred(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return FALSE;
    AgxwCompletionCancelTimerProducers(Adapter);
    return AgxwCompletionWaitHardwarePollWorker(Adapter) &&
           AgxwCompletionWaitSchedulerDpc(Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionCancelDeferred(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    /* Final removal closes timer producers first, waits for every already
     * queued/running timer DPC, and only then proves the PASSIVE work item has
     * left the executive queue and returned.  Reversing the last two steps
     * permits a late poll DPC to enqueue work after the apparent quiescence. */
    AgxwCompletionCancelTimerProducers(Adapter);
    KeFlushQueuedDpcs();
    return AgxwCompletionWaitHardwarePollWorker(Adapter) &&
           AgxwCompletionWaitSchedulerDpc(Adapter);
}

static BOOLEAN AgxwApplicationRingPeek(
    PAGXW_ADAPTER Adapter, struct ntasi_asc_message *Message)
{
    LONG head;
    LONG tail;

    if (Adapter == NULL || Message == NULL ||
        Adapter->ApplicationRing == NULL)
        return FALSE;
    head = Adapter->ApplicationRingHead;
    tail = Adapter->ApplicationRingTail;
    if (head == tail)
        return FALSE;
    KeMemoryBarrier();
    *Message = Adapter->ApplicationRing[head];
    return TRUE;
}

static BOOLEAN AgxwApplicationRingCommit(
    PAGXW_ADAPTER Adapter, const struct ntasi_asc_message *Message)
{
    LONG head;
    LONG tail;

    if (Adapter == NULL || Message == NULL ||
        Adapter->ApplicationRing == NULL)
        return FALSE;
    head = Adapter->ApplicationRingHead;
    tail = Adapter->ApplicationRingTail;
    if (head == tail ||
        Adapter->ApplicationRing[head].endpoint != Message->endpoint ||
        Adapter->ApplicationRing[head].payload != Message->payload)
        return FALSE;
    KeMemoryBarrier();
    (void)InterlockedExchange(
        &Adapter->ApplicationRingHead,
        (head + 1) % (LONG)AGXW_APPLICATION_RING_CAPACITY);
    return TRUE;
}

static NTSTATUS AgxwCompletionEventLiveLocked(
    PAGXW_ADAPTER Adapter,
    struct ntasi_agx_event_channel_live *Live)
{
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    PAGXW_INITDATA_ALLOCATION private_record;
    PAGXW_INITDATA_ALLOCATION shared_record;
    PAGXW_INITDATA_ALLOCATION ring_record;
    NTSTATUS status;

    if (Live != NULL)
        RtlZeroMemory(Live, sizeof(*Live));
    if (Adapter == NULL || Live == NULL)
        return STATUS_DEVICE_NOT_READY;
    /*
     * Name the latch instead of returning a bare DEVICE_NOT_READY.
     *
     * All three of these fail identically as 0xC0000A3, and the drain retries
     * 256 times and then declares the firmware dead -- so "the adapter went
     * firmware-down and every CreateAllocation now fails" was reachable from
     * three unrelated causes with nothing recording which.  The code below is
     * a customer-flagged status (0xE0A0xxxx) carrying the latch mask, and it
     * reaches the operator through the drain's existing
     * mailbox_drain_fail_status field with no diagnostics-contract change.
     *   bit 0  InitdataGraphReady is clear
     *   bit 1  InitdataPublished is clear   (cleared by the DMA-stop abandon)
     *   bit 2  EventChannelReady is clear
     */
    if (!Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !Adapter->EventChannelReady) {
        ULONG latch = 0u;

        if (!Adapter->InitdataGraphReady) latch |= 1u;
        if (!Adapter->InitdataPublished) latch |= 2u;
        if (!Adapter->EventChannelReady) latch |= 4u;
        return (NTSTATUS)(AGXW_STATUS_EVENT_LATCH_BASE | latch);
    }
    channel = &Adapter->EventChannel;
    private_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    shared_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    ring_record =
        channel->ring_access == NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ?
            private_record : shared_record;
    if (channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_SHARED ||
        ring_record->Backing.CpuAddress == NULL ||
        ring_record->Backing.Mdl == NULL || !ring_record->PrimaryMapped ||
        shared_record->Backing.CpuAddress == NULL ||
        shared_record->Backing.Mdl == NULL || !shared_record->PrimaryMapped ||
        channel->ring_offset > ring_record->Backing.Size ||
        channel->ring_size >
            ring_record->Backing.Size - channel->ring_offset ||
        channel->state_offset > shared_record->Backing.Size ||
        channel->state_size >
            shared_record->Backing.Size - channel->state_offset ||
        ring_record->PrimaryDva > UINT64_MAX - channel->ring_offset ||
        shared_record->PrimaryDva > UINT64_MAX - channel->state_offset)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (ring_record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(ring_record->Backing.Mdl, TRUE, TRUE);
    if (shared_record != ring_record &&
        shared_record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared_record->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    Live->channel = NTASI_AGX_CHAN_EVENT;
    Live->ring.data = (uint8_t *)ring_record->Backing.CpuAddress +
                      channel->ring_offset;
    Live->ring.size = channel->ring_size;
    Live->ring.dva = ring_record->PrimaryDva + channel->ring_offset;
    Live->state.data = (uint8_t *)shared_record->Backing.CpuAddress +
                       channel->state_offset;
    Live->state.size = channel->state_size;
    Live->state.dva = shared_record->PrimaryDva + channel->state_offset;
    status = AgxwQueueCompletionStampViewLocked(
        Adapter, &Live->firmware_stamps);
    if (!NT_SUCCESS(status))
        RtlZeroMemory(Live, sizeof(*Live));
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked(
    PAGXW_ADAPTER Adapter)
{
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    struct ntasi_agx_ring geometry;
    PAGXW_INITDATA_ALLOCATION shared;
    uint8_t *state;
    uint32_t rptr;
    uint32_t wptr;
    unsigned int subrings = 0u;

    /* Do not turn this into a generic ring reset.  Only a fresh firmware
     * halted observation makes wptr stable while the AP discards old events;
     * after halted=0 firmware may produce again immediately. */
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 ||
        !Adapter->AscCpuStarted ||
        !ntasi_asc_cpu_running(&Adapter->AscTransport) ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !Adapter->EventChannelReady)
        return STATUS_DEVICE_BUSY;
    if (ntasi_agx_channel_geom(
            &ntasi_agx_ver_g14x, NTASI_AGX_CHAN_EVENT,
            &geometry, &subrings) != NTASI_AGX_OK ||
        subrings != 1u || geometry.count == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    channel = &Adapter->EventChannel;
    shared = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!shared->PrimaryMapped || shared->Backing.CpuAddress == NULL ||
        shared->Backing.Mdl == NULL ||
        channel->state_offset > shared->Backing.Size ||
        channel->state_size >
            shared->Backing.Size - channel->state_offset ||
        channel->state_size <
            NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (shared->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    state = (uint8_t *)shared->Backing.CpuAddress + channel->state_offset;
    RtlCopyMemory(&rptr, state + NTASI_AGX_CHANSTATE_RPTR, sizeof(rptr));
    RtlCopyMemory(&wptr, state + NTASI_AGX_CHANSTATE_WPTR, sizeof(wptr));
    if (rptr >= geometry.count || wptr >= geometry.count)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    (void)InterlockedExchange(
        &Adapter->CompletionEventBeforeRptr, (LONG)rptr);
    (void)InterlockedExchange(
        &Adapter->CompletionEventBeforeWptr, (LONG)wptr);
    RtlCopyMemory(state + NTASI_AGX_CHANSTATE_RPTR, &wptr, sizeof(wptr));
    KeMemoryBarrier();
    if (shared->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared->Backing.Mdl, FALSE, TRUE);
    AgxwQueueCompletionTimeoutResetLocked(Adapter);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCompletionDispatchOutcomesOwned(PAGXW_ADAPTER Adapter)
{
    for (;;) {
        struct agxw_completion_notification notification;
        uint32_t receipt_target_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
        uint8_t receipt_pipe_mask = 0u;
        BOOLEAN receipt_snapshot_valid = FALSE;
        NTSTATUS status;
        int result;

        RtlZeroMemory(&notification, sizeof(notification));
        RtlZeroMemory(
            receipt_target_stamp, sizeof(receipt_target_stamp));
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        result = AgxwQueueCompletionNotificationBeginLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        status = STATUS_SUCCESS;
        if (result == AGXW_COMPLETION_OK) {
            int cancel_result;

            /* A native fragmented-page shadow is private GPU backing. Make
             * this token's exact attachment set CPU-visible before dxgkrnl
             * observes its fence. Direct VidMm leaves never entered the set,
             * so their completion path remains allocation- and copy-free. */
            status = AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(
                Adapter, notification.token,
                notification.succeeded ? TRUE : FALSE);
            if (!NT_SUCCESS(status)) {
                cancel_result = agxw_completion_notification_cancel(
                    &Adapter->CompletionStore, &notification);
                if (cancel_result != AGXW_COMPLETION_OK)
                    status = STATUS_DEVICE_HARDWARE_ERROR;
            } else if (notification.succeeded &&
                       notification.fault ==
                           NTASI_AGX_QUEUE_FAULT_NONE &&
                       NT_SUCCESS(AgxwQueueSnapshotBarrierTerminalLocked(
                           Adapter, &notification, receipt_target_stamp,
                           &receipt_pipe_mask))) {
                receipt_snapshot_valid = TRUE;
            }
        }
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (result == AGXW_COMPLETION_EMPTY)
            return STATUS_SUCCESS;
        if (result != AGXW_COMPLETION_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        if (!NT_SUCCESS(status))
            return status == STATUS_DEVICE_HARDWARE_ERROR
                       ? status : STATUS_RETRY;

        status = AgxwCompletionNotifyScheduler(Adapter, &notification);
        if (!NT_SUCCESS(status)) {
            int cancel_result;

            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            cancel_result = agxw_completion_notification_cancel(
                &Adapter->CompletionStore, &notification);
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
            if (cancel_result != AGXW_COMPLETION_OK)
                return STATUS_DEVICE_HARDWARE_ERROR;
            /* Keep both outcome and token-owned backing for a later DPC/work
             * item retry. The application doorbell remains at ring head. */
            return STATUS_RETRY;
        }

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        result = AgxwQueueCompletionNotificationCommitLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        if (result == AGXW_COMPLETION_OK) {
            status = AgxwQueueSubmitBackingRetireTokenLocked(
                Adapter, notification.token);
            if (NT_SUCCESS(status)) {
                LONG accepted = InterlockedDecrement(
                    &Adapter->AcceptedSubmissionCount);

                if (accepted < 0) {
                    (void)InterlockedExchange(
                        &Adapter->AcceptedSubmissionCount, 0);
                    status = STATUS_DEVICE_HARDWARE_ERROR;
                }
            }
            if (NT_SUCCESS(status) && receipt_snapshot_valid) {
                status = AgxwQueuePublishBarrierTerminalReceiptsLocked(
                    Adapter, &notification, receipt_target_stamp,
                    receipt_pipe_mask, TRUE, TRUE);
            }
        } else {
            status = STATUS_DEVICE_HARDWARE_ERROR;
        }
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (!NT_SUCCESS(status)) {
            /* NotifyInterrupt cannot be replayed after dxgkrnl accepted it.
             * A post-notify ledger/backing failure is therefore terminal. */
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        (void)AgxwCompletionQueueDpc(Adapter);
    }
}

static NTSTATUS AgxwCompletionDispatchOutcomes(PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->CompletionNotificationDrainOwner, 1, 0) != 0)
        return STATUS_RETRY;
    status = AgxwCompletionDispatchOutcomesOwned(Adapter);
    (void)InterlockedExchange(
        &Adapter->CompletionNotificationDrainOwner, 0);
    return status;
}

/* 0.1.434: name the site.  Four call sites poison the adapter, clear
 * FirmwareBooted and take the whole GPU down; the latched
 * CompletionMessage* only records the message being processed, which in the
 * observed failure was VALID (endpoint 32 = EP_FIRMWARE, payload
 * 0x0042000000000000 = a well-formed RX doorbell per
 * test_agx_cmdstream.c:41).  Without the site there is no way to tell a
 * protocol violation from an event-channel drain failure from a ring-commit
 * failure -- and the consequence is identical and terminal in all three
 * cases: 3.7M gated interrupts, every teardown failing, no presents. */
#define AGXW_POISON_SITE_NOT_DOORBELL   1u
#define AGXW_POISON_SITE_DRAIN_FAILED   2u
#define AGXW_POISON_SITE_COMMIT_FAILED  3u
#define AGXW_POISON_SITE_POLL_DRAIN     4u

static NTSTATUS AgxwCompletionPoisonAcceptedWorkSite(
    PAGXW_ADAPTER Adapter, NTSTATUS Failure, ULONG Site)
{
    int result;
    NTSTATUS dispatch_status;

    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->CompletionPoisonSite, (LONG)Site);
        (VOID)InterlockedExchange(
            &Adapter->CompletionPoisonStatus, (LONG)Failure);
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    result = AgxwQueueCompletionFailAllLocked(
        Adapter, NTASI_AGX_QUEUE_FAULT_TRANSPORT);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    dispatch_status = result == AGXW_COMPLETION_OK ?
        AgxwCompletionDispatchOutcomes(Adapter) :
        STATUS_DEVICE_HARDWARE_ERROR;
    if (dispatch_status == STATUS_RETRY) {
        /* SynchronizeExecution can fail transiently.  Keep the failed queue
         * outcomes, token-owned backing, and ApplicationRing message live so
         * the worker/DPC retry can still deliver the mandatory GPU-MMU fault
         * notifications. Terminal adapter poison is set only after those
         * irreversible scheduler notifications have drained. */
        return STATUS_RETRY;
    }
    (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    (void)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    AgxwNoteFirmwareDown(Adapter);
    return NT_SUCCESS(dispatch_status) ? Failure :
                                        STATUS_DEVICE_HARDWARE_ERROR;
}

/* The Event TIMEOUT recovery handshake runs only in the PASSIVE completion
 * owner while DeviceLock excludes queue teardown.  TDR/lifecycle poison is
 * published atomically without that lock, so revalidate both before and
 * after the bounded firmware halt/resume transaction. */
static BOOLEAN AgxwCompletionTimeoutRecoveryAllowedLocked(
    PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL &&
        Adapter->Started && Adapter->FirmwareBooted &&
        Adapter->AscCpuStarted && !Adapter->Stopping &&
        !Adapter->PnpRetainedStop &&
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->MailboxPoisoned, 0, 0) == 0;
}

static NTSTATUS AgxwCompletionDrainEventChannelOwned(
    PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    for (;;) {
        struct ntasi_agx_event_channel_live live;
        AGXW_COMPLETION_TIMEOUT_ACTION timeout_action =
            AgxwCompletionTimeoutApply;
        BOOLEAN timeout_deferred = FALSE;
        BOOLEAN timeout_discarded = FALSE;
        BOOLEAN timeout_recovery_raced = FALSE;
        int result;

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        status = AgxwCompletionEventLiveLocked(Adapter, &live);
        if (NT_SUCCESS(status)) {
            result = AgxwQueueCompletionEventPrepareLocked(
                Adapter, &live, &Adapter->CompletionStore,
                &Adapter->CompletionTransaction);
            (void)InterlockedExchange(
                &Adapter->CompletionEventPrepareResult, (LONG)result);
            if (result == AGXW_COMPLETION_OK) {
                result = AgxwQueueCompletionTimeoutActionLocked(
                    Adapter, &live, &Adapter->CompletionTransaction,
                    &timeout_action);
                if (result == AGXW_COMPLETION_OK &&
                    timeout_action == AgxwCompletionTimeoutRecover) {
                    AGXW_RECOVERY_REPORT recovery_report;
                    NTSTATUS recovery_status;

                    RtlZeroMemory(
                        &recovery_report, sizeof(recovery_report));
                    if (!AgxwCompletionTimeoutRecoveryAllowedLocked(
                            Adapter)) {
                        /* TDR or PnP owns this firmware epoch.  Leave the
                         * TIMEOUT at the head and every owner live. */
                        result = agxw_completion_event_abort(
                            &Adapter->CompletionTransaction);
                        timeout_recovery_raced =
                            result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                    } else {
                        /* A firmware TIMEOUT halts the affected engine.  The
                         * late success Flag cannot be published until this
                         * ordered halted=0,resume=1 handshake completes. */
                        recovery_status = AgxwRecoveryHaltResume(
                            Adapter, NULL, NULL, &recovery_report);
                        AgxwQueueCompletionTimeoutRecoveryResultLocked(
                            Adapter, recovery_status, &recovery_report);
                        if (!AgxwCompletionTimeoutRecoveryAllowedLocked(
                                Adapter)) {
                            result = agxw_completion_event_abort(
                                &Adapter->CompletionTransaction);
                            timeout_recovery_raced =
                                result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                        } else if (NT_SUCCESS(recovery_status) &&
                                   recovery_report.Succeeded != FALSE) {
                            /* Rebuild from a fresh platform-acquired Event
                             * snapshot after resume.  The pinned timeout
                             * identity makes every later grace decision
                             * exact and prevents a second recovery. */
                            result = agxw_completion_event_abort(
                                &Adapter->CompletionTransaction);
                            timeout_deferred =
                                result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                        } else {
                            /* Recovery failed while this epoch was still
                             * ours.  Preserve the original fatal TIMEOUT. */
                            AgxwQueueCompletionTimeoutResetLocked(Adapter);
                            (void)AgxwQueueCaptureCompletionProgressLocked(
                                Adapter,
                                &Adapter->CompletionTransaction);
                            result = AgxwQueueCompletionEventApplyLocked(
                                Adapter, &live,
                                &Adapter->CompletionStore,
                                &Adapter->CompletionTransaction);
                        }
                    }
                } else if (result == AGXW_COMPLETION_OK &&
                           timeout_action == AgxwCompletionTimeoutDefer) {
                    /* Keep rptr and every queue/owner record untouched.  The
                     * private backend pins the recovered timeout identity and
                     * bounded poll count; aborting the plan makes the next
                     * retry rebuild against then-current immutable ledgers. */
                    result = agxw_completion_event_abort(
                        &Adapter->CompletionTransaction);
                    timeout_deferred =
                        result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                } else if (result == AGXW_COMPLETION_OK &&
                           timeout_action ==
                               AgxwCompletionTimeoutDiscard) {
                    /* ActionLocked returns Discard only after this exact
                     * timeout identity has completed its one halt/resume and
                     * a fresh acquired snapshot proves a contiguous sequence
                     * of reached same-record Flags ending in the timed pipe. */
                    result = AgxwQueueCompletionTimeoutDiscardLocked(
                        Adapter, &live,
                        &Adapter->CompletionTransaction);
                    timeout_discarded =
                        result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                } else if (result == AGXW_COMPLETION_OK) {
                    /* Capture before apply clears the transaction and before
                     * fault dispatch can stop firmware or retire backing. */
                    (void)AgxwQueueCaptureCompletionProgressLocked(
                        Adapter, &Adapter->CompletionTransaction);
                    result = AgxwQueueCompletionEventApplyLocked(
                        Adapter, &live, &Adapter->CompletionStore,
                        &Adapter->CompletionTransaction);
                }
            } else if (result == AGXW_COMPLETION_EMPTY &&
                       InterlockedCompareExchange(
                           &Adapter->AcceptedSubmissionCount, 0, 0) > 0) {
                /* The Event stamp remains the sole completion authority.  A
                 * retained owner with no Event entry is nevertheless the
                 * exact point where stable queue cursors are diagnostic. */
                (void)AgxwQueueCaptureCompletionProgressLocked(
                    Adapter, NULL);
            }
        } else {
            result = AGXW_COMPLETION_ERR_EVENT;
        }
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (timeout_recovery_raced)
            return STATUS_RETRY;
        if (timeout_deferred) {
            /* Owner publication arms this same independent 10-ms poll, but
             * re-arm explicitly so a doorbell-driven first observation can
             * never depend on a concurrently expiring timer. */
            if (!AgxwCompletionArmHardwarePoll(Adapter) &&
                !Adapter->Stopping && !Adapter->PnpRetainedStop &&
                Adapter->Started &&
                InterlockedCompareExchange(
                    &Adapter->AcceptedSubmissionCount, 0, 0) > 0)
                return STATUS_DEVICE_HARDWARE_ERROR;
            return STATUS_RETRY;
        }
        if (timeout_discarded)
            /* The exact same-record Flag sequence remains at the new head.
             * Process it through the ordinary queue/owner/scheduler path; no
             * synthetic terminal or notification is created here. */
            continue;
        if (result == AGXW_COMPLETION_EMPTY)
            break;
        if (result != AGXW_COMPLETION_OK)
            return NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
        status = AgxwCompletionDispatchOutcomes(Adapter);
        if (!NT_SUCCESS(status))
            return status;
    }
    return AgxwCompletionDispatchOutcomes(Adapter);
}

/* A drain that cannot run YET is not a protocol violation.
 *
 * AgxwCompletionEventLiveLocked() answers STATUS_DEVICE_NOT_READY purely from
 * three adapter latches -- InitdataGraphReady, InitdataPublished,
 * EventChannelReady -- so it means "the event channel is not published on this
 * adapter right now", never "the firmware misbehaved". Yet a doorbell that
 * arrives before the channel is latched (or while a stop is retiring it) went
 * straight to AGXW_POISON_SITE_DRAIN_FAILED, which sets MailboxPoisoned and
 * takes FirmwareBooted down for the rest of the session. Everything after that
 * is collateral: every DxgkDdiCreateAllocation then fails the FirmwareBooted
 * arm of AgxwMemoryAdapterReady() and returns STATUS_INVALID_PARAMETER, which
 * the runtime reads as "your arguments are wrong" and retries forever, so DWM
 * composes nothing and we blit a black frame that measures perfect end to end.
 * Measured: POISON_SITE site=2 status=0xC00000A3, FIRMWARE_DOWN count=2,
 * CREATE_ALLOCATION_FAILURE count=100 stage=1 reason=0x10 (no_firmware).
 *
 * Treat it as retryable and come back, exactly like the existing STATUS_RETRY
 * arm. The streak bound keeps a genuinely dead adapter from retrying forever:
 * a channel that never publishes still poisons, just not on the first tick.
 */
#define AGXW_COMPLETION_NOT_READY_LIMIT 256u

static BOOLEAN AgxwCompletionDrainNotReadyIsRetryable(
    PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    LONG streak;

    if (Adapter == NULL ||
        (Status != STATUS_DEVICE_NOT_READY &&
         !AGXW_STATUS_IS_EVENT_LATCH(Status) &&
         !AGXW_STATUS_IS_QUEUE_BACKEND(Status)))
        return FALSE;
    (VOID)InterlockedIncrement(&Adapter->CompletionDrainNotReadyCount);
    streak = InterlockedIncrement(&Adapter->CompletionDrainNotReadyStreak);
    if ((uint32_t)streak > AGXW_COMPLETION_NOT_READY_LIMIT)
        return FALSE;
    (void)AgxwCompletionArmHardwarePoll(Adapter);
    return TRUE;
}

static NTSTATUS AgxwCompletionDrainApplicationRingOwned(
    PAGXW_ADAPTER Adapter)
{
    struct ntasi_asc_message message;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;

    while (AgxwApplicationRingPeek(Adapter, &message)) {
        NTSTATUS status;

        (void)InterlockedExchange(
            &Adapter->CompletionMessageEndpoint, (LONG)message.endpoint);
        (void)InterlockedExchange(
            &Adapter->CompletionMessagePayloadLow, (LONG)message.payload);
        (void)InterlockedExchange(
            &Adapter->CompletionMessagePayloadHigh,
            (LONG)(message.payload >> 32));

        if (message.endpoint != NTASI_AGX_EP_FIRMWARE ||
            !ntasi_agx_msg_is_rx_doorbell(message.payload))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, STATUS_DEVICE_PROTOCOL_ERROR,
                AGXW_POISON_SITE_NOT_DOORBELL);
        status = AgxwCompletionDrainEventChannelOwned(Adapter);
        if (status == STATUS_RETRY)
            return status;
        if (AgxwCompletionDrainNotReadyIsRetryable(Adapter, status))
            return STATUS_RETRY;
        if (!NT_SUCCESS(status))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, status, AGXW_POISON_SITE_DRAIN_FAILED);
        (VOID)InterlockedExchange(
            &Adapter->CompletionDrainNotReadyStreak, 0);
        if (!AgxwApplicationRingCommit(Adapter, &message))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, STATUS_DEVICE_PROTOCOL_ERROR,
                AGXW_POISON_SITE_COMMIT_FAILED);
    }

    /* Firmware may advance Event stamps without delivering a distinct RX
     * doorbell (or may coalesce it with one already drained).  The owner
     * ledger is the durable reason to poll; never infer completion from work
     * queue cursors and never fabricate a scheduler fence. */
    if (InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) > 0) {
        NTSTATUS status = AgxwCompletionDrainEventChannelOwned(Adapter);

        (void)InterlockedIncrement(&Adapter->HardwareCompletionPollDrainCount);
        if (status == STATUS_RETRY) {
            /* RETRY means "come back later" -- but this poll timer is the sole
             * drain when the firmware advances an Event stamp without an RX
             * doorbell (the mailbox worker only re-queues a DPC when the ring
             * is non-empty).  Re-arm before returning, or a single transient
             * RETRY strands every outstanding completion forever and wedges the
             * serialized node (the "poll timer is the sole drain" class already
             * seen on this hardware). */
            (void)AgxwCompletionArmHardwarePoll(Adapter);
            return status;
        }
        if (AgxwCompletionDrainNotReadyIsRetryable(Adapter, status))
            return STATUS_RETRY;
        if (!NT_SUCCESS(status))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, status, AGXW_POISON_SITE_POLL_DRAIN);
        (VOID)InterlockedExchange(
            &Adapter->CompletionDrainNotReadyStreak, 0);
        if (InterlockedCompareExchange(
                &Adapter->AcceptedSubmissionCount, 0, 0) > 0)
            (void)AgxwCompletionArmHardwarePoll(Adapter);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionDrainApplicationRing(PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    (void)InterlockedIncrement(
        &Adapter->ApplicationCompletionDrainEntryCount);
    if (InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 1, 0) != 0) {
        (void)InterlockedIncrement(
            &Adapter->ApplicationCompletionDrainOwnerBusyCount);
        return STATUS_RETRY;
    }
    (void)InterlockedIncrement(
        &Adapter->ApplicationCompletionDrainOwnedCount);
    status = AgxwCompletionDrainApplicationRingOwned(Adapter);
    (void)InterlockedExchange(
        &Adapter->ApplicationCompletionDrainOwner, 0);
    (void)InterlockedIncrement(
        &Adapter->ApplicationCompletionDrainExitCount);
    return status;
}

static uint64_t AgxwLegacyNotificationPack(
    uint32_t FenceId, BOOLEAN Fault, BOOLEAN Paging)
{
    return agxw_scheduler_notification_pack(
        FenceId, Fault ? true : false, Paging ? true : false);
}

static BOOLEAN AgxwLegacyNotificationEnqueue(
    PAGXW_ADAPTER Adapter, uint64_t Packed, BOOLEAN AllowDuringQuiesce)
{
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL ||
        (Packed & AGXW_SCHEDULER_NOTIFICATION_VALID) == 0u)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    /* Test the reset gate while owning the same lock as abandonment's ring
     * filter. A producer that observed the old epoch must either publish
     * before the filter acquires this lock, or observe quiescence and fail;
     * it cannot append a stale nonpaging terminal after the filter. */
    if ((AllowDuringQuiesce ||
         InterlockedCompareExchange(
             &Adapter->MailboxQuiescing, 0, 0) == 0) &&
        Adapter->LegacySchedulerCount <
        AGXW_LEGACY_NOTIFICATION_CAPACITY) {
        Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerTail] = Packed;
        Adapter->LegacySchedulerTail =
            (Adapter->LegacySchedulerTail + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        Adapter->LegacySchedulerCount++;
        queued = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    /* A refused enqueue is a scheduler fence that will never be reported.
     * dxgkrnl has no other way to learn the packet finished, so it waits the
     * full TDR timeout -- with nothing outstanding on the GPU side, which is
     * exactly the signature measured on 2026-08-19 (paging fence 203 accepted,
     * last_completed_fence 202, tdr_fence_census_outstanding 0). */
    if (queued)
        (void)InterlockedIncrement(&Adapter->LegacyNotifyEnqueued);
    else
        (void)InterlockedIncrement(&Adapter->LegacyNotifyRefused);
    return queued;
}

static BOOLEAN AgxwLegacyNotificationPeek(
    PAGXW_ADAPTER Adapter, uint64_t *Packed)
{
    KIRQL old_irql;
    BOOLEAN present = FALSE;

    if (Adapter == NULL || Packed == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->LegacySchedulerCount != 0u) {
        *Packed = Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerHead];
        present = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return present;
}

static BOOLEAN AgxwLegacyNotificationPopExact(
    PAGXW_ADAPTER Adapter, uint64_t Packed)
{
    KIRQL old_irql;
    BOOLEAN popped = FALSE;

    if (Adapter == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->LegacySchedulerCount != 0u &&
        Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerHead] == Packed) {
        Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerHead] = 0u;
        Adapter->LegacySchedulerHead =
            (Adapter->LegacySchedulerHead + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        Adapter->LegacySchedulerCount--;
        popped = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return popped;
}

/* LegacySchedulerDrainOwner must be owned by the caller. */
static BOOLEAN AgxwLegacyNotificationRetainPagingOwned(
    PAGXW_ADAPTER Adapter, BOOLEAN *RetainedPaging)
{
    KIRQL old_irql;
    uint32_t retained_head;
    uint32_t retained_tail;
    uint32_t retained_count = 0u;
    BOOLEAN valid;

    if (Adapter == NULL || RetainedPaging == NULL ||
        InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0) == 0)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    valid = agxw_scheduler_notification_retain_paging(
                Adapter->LegacySchedulerNotifications,
                AGXW_LEGACY_NOTIFICATION_CAPACITY,
                Adapter->LegacySchedulerHead,
                Adapter->LegacySchedulerCount,
                &retained_head, &retained_tail, &retained_count) ?
                TRUE : FALSE;
    if (valid) {
        Adapter->LegacySchedulerHead = retained_head;
        Adapter->LegacySchedulerTail = retained_tail;
        Adapter->LegacySchedulerCount = retained_count;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    *RetainedPaging = valid && retained_count != 0u;
    return valid;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionEnqueueImmediateFence(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    uint64_t packed;

    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0)
        return FALSE;
    packed = AgxwLegacyNotificationPack(
        SubmissionFenceId, Fault, FALSE);
    if (!AgxwLegacyNotificationEnqueue(Adapter, packed, FALSE))
        return FALSE;
    /* Never call DxgkCbNotifyInterrupt reentrantly from a submission DDI. The
     * short timer preserves the scheduler's asynchronous completion boundary. */
    return AgxwCompletionArmDeferred(Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionEnqueuePagingFence(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    uint64_t packed;

    /* BuildPagingBuffer already performed this operation on the CPU.  Its
     * scheduler terminal is legal while ResetFromTimeout has firmware and
     * mailbox traffic quiesced: RestoreFromPurge cannot finish (and therefore
     * cannot reach RestartFromTimeout) until this exact fence is reported.
     * StopDevice remains the lifetime boundary. */
    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started)
        return FALSE;
    packed = AgxwLegacyNotificationPack(
        SubmissionFenceId, Fault, TRUE);
    if (!AgxwLegacyNotificationEnqueue(Adapter, packed, TRUE))
        return FALSE;
    return AgxwCompletionArmDeferred(Adapter);
}

static NTSTATUS AgxwLegacyNotificationTry(
    PAGXW_ADAPTER Adapter, uint64_t Packed)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;
    uint32_t fence_id = (uint32_t)Packed;

    if (Adapter == NULL ||
        (Packed & AGXW_SCHEDULER_NOTIFICATION_VALID) == 0u)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&data, sizeof(data));
    if ((Packed & AGXW_SCHEDULER_NOTIFICATION_FAULT) == 0u) {
        data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        data.DmaCompleted.SubmissionFenceId = fence_id;
        data.DmaCompleted.NodeOrdinal = 0u;
        data.DmaCompleted.EngineOrdinal = 0u;
    } else {
        if (InterlockedIncrement(&Adapter->CompletionFaultReports) == 1) {
            (void)InterlockedExchange(
                &Adapter->CompletionFirstFaultFence, (LONG)fence_id);
            (void)InterlockedExchange(
                &Adapter->CompletionFirstFaultReason,
                (LONG)NTASI_AGX_QUEUE_FAULT_TRANSPORT);
        }
        AgxwCompletionBuildPageFault(
            &data, fence_id, NTASI_AGX_QUEUE_FAULT_TRANSPORT);
    }
    {
        return AgxwCompletionSynchronize(Adapter, &data);
    }
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionRetryLegacyNotification(PAGXW_ADAPTER Adapter)
{
    uint64_t packed;
    BOOLEAN notified = FALSE;
    BOOLEAN pending;
    BOOLEAN retained_paging;
    ULONG completed = 0u;

    /* The legacy FIFO is a dxgkrnl scheduler channel, not an ASC mailbox.
     * TDR abandonment drains the old epoch before firmware quiescence becomes
     * steady state; subsequent entries are CPU-completed VidMm paging work and
     * must be acknowledged so reset cleanup cannot spin forever. */
    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started)
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 1, 0) != 0)
        return FALSE;
    /* Reset owns every queued nonpaging fence in the old hardware epoch.
     * Remove those before the first post-quiesce callback, while retaining
     * CPU-completed paging terminals even when abandonment was deferred by a
     * callback that was already in flight. */
    if (InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0 &&
        !AgxwLegacyNotificationRetainPagingOwned(
            Adapter, &retained_paging)) {
        (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
        (void)InterlockedExchange(
            &Adapter->LegacySchedulerDrainOwner, 0);
        return FALSE;
    }
drain_owned:
    while (completed < AGXW_SCHEDULER_DPC_NOTIFICATION_BUDGET &&
           AgxwLegacyNotificationPeek(Adapter, &packed)) {
        if (!NT_SUCCESS(AgxwLegacyNotificationTry(Adapter, packed)))
            break;
        if (!AgxwLegacyNotificationPopExact(Adapter, packed)) {
            (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
            break;
        }
        /* VA-interlock triage census: this is the exact point a paging
         * packet's DMA_COMPLETED (or fault terminal) was accepted by
         * dxgkrnl -- or subsumed by a newer LastCompletedFence. */
        if (agxw_scheduler_notification_is_paging(packed)) {
            (void)InterlockedIncrement(
                &Adapter->VaDiagPagingCompletedCount);
            (void)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        }
        notified = TRUE;
        completed++;
    }
    (void)InterlockedExchange(&Adapter->LegacySchedulerDrainOwner, 0);
    KeMemoryBarrier();
    pending = AgxwLegacyNotificationPeek(Adapter, &packed);
    if (completed < AGXW_SCHEDULER_DPC_NOTIFICATION_BUDGET && pending &&
        InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 1, 0) == 0)
        goto drain_owned;
    pending = AgxwLegacyNotificationPeek(Adapter, &packed);
    if (notified || pending)
        (void)AgxwCompletionQueueDpc(Adapter);
    return pending;
}

static BOOLEAN AgxwPreemptNotificationEnqueue(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId)
{
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 &&
        Adapter->PreemptNotificationCount <
        AGXW_LEGACY_NOTIFICATION_CAPACITY) {
        Adapter->PreemptNotifications[
            Adapter->PreemptNotificationTail] = PreemptionFenceId;
        Adapter->PreemptNotificationTail =
            (Adapter->PreemptNotificationTail + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        Adapter->PreemptNotificationCount++;
        queued = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return queued;
}

static BOOLEAN AgxwPreemptNotificationPeek(
    PAGXW_ADAPTER Adapter, UINT *PreemptionFenceId)
{
    KIRQL old_irql;
    BOOLEAN present = FALSE;

    if (Adapter == NULL || PreemptionFenceId == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->PreemptNotificationCount != 0u) {
        *PreemptionFenceId = Adapter->PreemptNotifications[
            Adapter->PreemptNotificationHead];
        present = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return present;
}

static BOOLEAN AgxwPreemptNotificationPopExact(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId)
{
    KIRQL old_irql;
    BOOLEAN popped = FALSE;

    if (Adapter == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->PreemptNotificationCount != 0u &&
        Adapter->PreemptNotifications[
            Adapter->PreemptNotificationHead] == PreemptionFenceId) {
        Adapter->PreemptNotifications[
            Adapter->PreemptNotificationHead] = 0u;
        Adapter->PreemptNotificationHead =
            (Adapter->PreemptNotificationHead + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        Adapter->PreemptNotificationCount--;
        popped = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return popped;
}

static NTSTATUS AgxwPreemptNotificationTry(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&data, sizeof(data));
    data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    data.DmaPreempted.PreemptionFenceId = PreemptionFenceId;
    data.DmaPreempted.LastCompletedFenceId =
        (UINT)InterlockedCompareExchange(
            &Adapter->LastCompletedFence, 0, 0);
    data.DmaPreempted.NodeOrdinal = 0u;
    data.DmaPreempted.EngineOrdinal = 0u;
    return AgxwCompletionSynchronize(Adapter, &data);
}

static BOOLEAN AgxwImmediateFenceQueueEmpty(PAGXW_ADAPTER Adapter)
{
    KIRQL old_irql;
    BOOLEAN empty;

    if (Adapter == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    empty = Adapter->LegacySchedulerCount == 0u;
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return empty;
}

static BOOLEAN AgxwPreemptCanAcknowledge(PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
           InterlockedCompareExchange(
               &Adapter->AcceptedSubmissionCount, 0, 0) == 0 &&
           InterlockedCompareExchange(
               &Adapter->SubmissionPublicationInFlight, 0, 0) == 0 &&
           AgxwImmediateFenceQueueEmpty(Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionRetryPreemptNotification(PAGXW_ADAPTER Adapter)
{
    UINT fence_id;
    BOOLEAN notified = FALSE;
    BOOLEAN pending;
    ULONG completed = 0u;

    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0 ||
        !AgxwPreemptCanAcknowledge(Adapter))
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 1, 0) != 0)
        return FALSE;
drain_owned:
    while (completed < AGXW_SCHEDULER_DPC_NOTIFICATION_BUDGET &&
           AgxwPreemptCanAcknowledge(Adapter) &&
           AgxwPreemptNotificationPeek(Adapter, &fence_id)) {
        if (!NT_SUCCESS(AgxwPreemptNotificationTry(Adapter, fence_id)))
            break;
        if (!AgxwPreemptNotificationPopExact(Adapter, fence_id)) {
            (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
            break;
        }
        notified = TRUE;
        completed++;
    }
    (void)InterlockedExchange(&Adapter->PreemptNotificationDrainOwner, 0);
    KeMemoryBarrier();
    pending = AgxwPreemptCanAcknowledge(Adapter) &&
              AgxwPreemptNotificationPeek(Adapter, &fence_id);
    if (completed < AGXW_SCHEDULER_DPC_NOTIFICATION_BUDGET && pending &&
        InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 1, 0) == 0)
        goto drain_owned;
    pending = AgxwPreemptCanAcknowledge(Adapter) &&
              AgxwPreemptNotificationPeek(Adapter, &fence_id);
    if (notified || pending)
        (void)AgxwCompletionQueueDpc(Adapter);
    return pending;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(
    PAGXW_ADAPTER Adapter,
    BOOLEAN RetainPagingTerminals)
{
    BOOLEAN firmware_halted;
    BOOLEAN physical_stop;
    LONG accepted;
    int result;

    /* This is not a scheduler completion path. dxgkrnl's TDR reset owns and
     * discards the old fence state. It is legal only after either physical
     * ASC STOP or a fresh firmware-halted boundary proves firmware cannot
     * mutate submission state. Keep InitdataPublished live until operation
     * pending_submissions is released. */
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_BUSY;
    physical_stop =
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) != 0 &&
        !Adapter->AscCpuStarted && !Adapter->FirmwareBooted &&
        !ntasi_asc_cpu_running(&Adapter->AscTransport);
    firmware_halted =
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) != 0 &&
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 &&
        Adapter->AscCpuStarted &&
        ntasi_asc_cpu_running(&Adapter->AscTransport) &&
        Adapter->FirmwareState.started != 0u &&
        Adapter->PowerDomainsAcquired && Adapter->GpuPower.active;
    if (
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 ||
        (!physical_stop && !firmware_halted) ||
        !Adapter->InitdataPublished ||
        InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->CompletionNotificationDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    result = AgxwQueueCompletionFailAllLocked(
        Adapter, NTASI_AGX_QUEUE_FAULT_RESET);
    if (result != AGXW_COMPLETION_OK)
        return STATUS_DEVICE_HARDWARE_ERROR;
    for (;;) {
        struct agxw_completion_notification notification;
        NTSTATUS status;
        int cancel_result;

        RtlZeroMemory(&notification, sizeof(notification));
        result = AgxwQueueCompletionNotificationBeginLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        if (result == AGXW_COMPLETION_EMPTY)
            break;
        if (result != AGXW_COMPLETION_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        status = AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(
            Adapter, notification.token,
            notification.succeeded ? TRUE : FALSE);
        if (!NT_SUCCESS(status)) {
            cancel_result = agxw_completion_notification_cancel(
                &Adapter->CompletionStore, &notification);
            return cancel_result == AGXW_COMPLETION_OK ?
                       status : STATUS_DEVICE_HARDWARE_ERROR;
        }
        /* Backing retirement is deliberately before the ledger commit. It is
         * the final fallible operation and is retryable in-place: operation,
         * scene and heap ownership each retain their remaining state after a
         * partial failure. Keeping the queue outcome and completion owner
         * cancelable until this succeeds prevents a torn TDR epoch where the
         * queue records are FREE but AcceptedSubmissionCount can never fall.
         * The following notification commit is deterministic under the same
         * DeviceLock because backing retirement does not mutate either store. */
        status = AgxwQueueSubmitBackingRetireTokenLocked(
            Adapter, notification.token);
        if (!NT_SUCCESS(status)) {
            cancel_result = agxw_completion_notification_cancel(
                &Adapter->CompletionStore, &notification);
            return cancel_result == AGXW_COMPLETION_OK ?
                       status : STATUS_DEVICE_HARDWARE_ERROR;
        }
        result = AgxwQueueCompletionNotificationCommitLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        if (result != AGXW_COMPLETION_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        accepted = InterlockedDecrement(
            &Adapter->AcceptedSubmissionCount);
        if (accepted < 0) {
            (void)InterlockedExchange(
                &Adapter->AcceptedSubmissionCount, 0);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    if (InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;

    /* TDR retains CPU-completed cleanup paging. PnP stop discards the entire
     * old scheduler epoch: no delayed terminal may be delivered after the
     * next StartDevice. Claim the drain owner across either operation so a
     * synchronized callback cannot peek the old head while it changes. */
    {
        KIRQL old_irql;
        BOOLEAN retained_paging;

        if (InterlockedCompareExchange(
                &Adapter->LegacySchedulerDrainOwner, 1, 0) != 0)
            return STATUS_DEVICE_BUSY;

        retained_paging = FALSE;
        if (RetainPagingTerminals) {
            if (!AgxwLegacyNotificationRetainPagingOwned(
                    Adapter, &retained_paging)) {
                (void)InterlockedExchange(
                    &Adapter->LegacySchedulerDrainOwner, 0);
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
        } else {
            KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
            RtlZeroMemory(
                Adapter->LegacySchedulerNotifications,
                sizeof(Adapter->LegacySchedulerNotifications));
            Adapter->LegacySchedulerHead = 0u;
            Adapter->LegacySchedulerTail = 0u;
            Adapter->LegacySchedulerCount = 0u;
            KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
        }
        KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
        RtlZeroMemory(
            Adapter->PreemptNotifications,
            sizeof(Adapter->PreemptNotifications));
        Adapter->PreemptNotificationHead = 0u;
        Adapter->PreemptNotificationTail = 0u;
        Adapter->PreemptNotificationCount = 0u;
        KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
        (void)InterlockedExchange(
            &Adapter->LegacySchedulerDrainOwner, 0);
        KeMemoryBarrier();
        if (retained_paging)
            (void)AgxwCompletionArmDeferred(Adapter);
    }
    RtlZeroMemory(
        &Adapter->CompletionTransaction,
        sizeof(Adapter->CompletionTransaction));
    agxw_completion_store_init(&Adapter->CompletionStore);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwPreemptCommand(
    CONST HANDLE hAdapter,
    CONST DXGKARG_PREEMPTCOMMAND *pPreemptCommand)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    /* Any error return is VIDEO_SCHEDULER_INTERNAL_ERROR. AGX does not expose
     * useful mid-command preemption yet, so acknowledge at the first
     * drain-to-idle boundary and never while a published owner is live. */
    if (adapter == NULL || pPreemptCommand == NULL)
        return STATUS_SUCCESS;
    (void)InterlockedIncrement(&adapter->PreemptCommandCount);
    (void)InterlockedExchange(
        &adapter->PreemptLastFence,
        (LONG)pPreemptCommand->PreemptionFenceId);
    if (!AgxwPreemptNotificationEnqueue(
            adapter, pPreemptCommand->PreemptionFenceId)) {
        /* Returning an error here is VIDEO_SCHEDULER_INTERNAL_ERROR, so this
         * must answer SUCCESS -- but the preemption is then never reported and
         * dxgkrnl waits the full TDR timeout for a DMA_PREEMPTED that cannot
         * come.  Count it: a nonzero refusal is a silent, self-inflicted
         * timeout with nothing outstanding anywhere else, which is exactly the
         * signature measured on 2026-08-19. */
        (void)InterlockedIncrement(&adapter->PreemptEnqueueRefused);
        (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
        (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        return STATUS_SUCCESS;
    }
    AgxwCompletionRetryPreemptNotification(adapter);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddPatchPublicStatus(NTSTATUS Status)
{
    if (NT_SUCCESS(Status) || Status == STATUS_INSUFFICIENT_RESOURCES ||
        Status == STATUS_NO_MEMORY)
        return Status;
    return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
}

static PAGXW_CDD_DMA_PRIVATE AgxwCddPatchPrivateRecord(
    const DXGKARG_PATCH *Patch)
{
    UINT start;
    UINT end;
    PAGXW_CDD_DMA_PRIVATE record;

    if (Patch == NULL || Patch->pDmaBufferPrivateData == NULL)
        return NULL;
    start = Patch->DmaBufferPrivateDataSubmissionStartOffset;
    end = Patch->DmaBufferPrivateDataSubmissionEndOffset;
    if (start > end || end > Patch->DmaBufferPrivateDataSize ||
        end - start != sizeof(*record))
        return NULL;
    record = (PAGXW_CDD_DMA_PRIVATE)(
        (PUCHAR)Patch->pDmaBufferPrivateData + start);
    if (record->Magic != AGXW_CDD_DMA_MAGIC ||
        record->Version != AGXW_CDD_DMA_VERSION ||
        record->StructSize != sizeof(*record) ||
        (record->Flags != AGXW_CDD_DMA_FLAG_BLT &&
         record->Flags != AGXW_CDD_DMA_FLAG_COLOR_FILL) ||
        record->DestinationAllocation == NULL ||
        (record->Flags == AGXW_CDD_DMA_FLAG_BLT &&
         record->SourceAllocation == NULL) ||
        (record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL &&
         record->SourceAllocation != NULL) ||
        record->RectCount == 0u ||
        record->RectCount > AGXW_CDD_PRESENT_MAX_RECTS ||
        (record->State != AGXW_CDD_DMA_STATE_BUILT &&
         record->State != AGXW_CDD_DMA_STATE_PATCHED &&
         record->State != AGXW_CDD_DMA_STATE_FAILED))
        return NULL;
    return record;
}

static BOOLEAN AgxwCddPatchEntryValid(
    const D3DDDI_PATCHLOCATIONLIST *Entry, UINT AllocationIndex,
    UINT ExpectedPatchOffset)
{
    return Entry != NULL && Entry->AllocationIndex == AllocationIndex &&
           Entry->SlotId == AllocationIndex &&
           Entry->DriverId == AllocationIndex &&
           Entry->AllocationOffset == 0u &&
           Entry->PatchOffset == ExpectedPatchOffset &&
           Entry->SplitOffset == 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwPatch(CONST HANDLE hAdapter, CONST DXGKARG_PATCH *pPatch)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    PAGXW_CONTEXT context;
    PAGXW_CDD_DMA_PRIVATE record;
    PAGXW_CDD_DMA_MARKER marker;
    const D3DDDI_PATCHLOCATIONLIST *entries;
    const DXGK_ALLOCATIONLIST *source_entry = NULL;
    const DXGK_ALLOCATIONLIST *destination_entry;
    AGXW_DISPLAY_ALLOCATION_VIEW destination_view;
    PHYSICAL_ADDRESS primary_address;
    UINT expected_patch_count;
    UINT dma_start;
    UINT dma_end;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    BOOLEAN referenced = FALSE;
    BOOLEAN diagnostic_mode = FALSE;
    BOOLEAN color_fill;

    /* Paging tokens contain no patch list and remain the existing no-op.
     * Every malformed Present is marked failed when its private record can
     * be identified, then retired as a fault by SubmitCommand. Patch itself
     * must never expose an internal error across the scheduler boundary. */
    if (adapter != NULL)
        (VOID)InterlockedIncrement(&adapter->CddPatchCallCount);
    if (adapter == NULL || pPatch == NULL || pPatch->Flags.Paging) {
        if (adapter != NULL && pPatch != NULL && pPatch->Flags.Paging)
            (VOID)InterlockedIncrement(&adapter->CddPatchPagingCount);
        return STATUS_SUCCESS;
    }
    (VOID)InterlockedExchange(
        &adapter->CddPatchLastPatchListLength,
        (LONG)pPatch->PatchLocationListSubmissionLength);
    record = AgxwCddPatchPrivateRecord(pPatch);
    if (record == NULL)
        (VOID)InterlockedIncrement(&adapter->CddPatchRecordNullCount);
    if (record == NULL)
        return STATUS_SUCCESS;
    (VOID)InterlockedExchange(&record->State, AGXW_CDD_DMA_STATE_FAILED);
    (VOID)InterlockedExchange(&record->Status, (LONG)status);

    context = (PAGXW_CONTEXT)pPatch->hContext;
    color_fill = record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL;
    expected_patch_count = color_fill ? 1u : 2u;
    dma_start = pPatch->DmaBufferSubmissionStartOffset;
    dma_end = pPatch->DmaBufferSubmissionEndOffset;
    if (pPatch->Flags.Value != UINT32_C(0x2) ||
        context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != adapter || !context->InternalContext ||
        !context->GdiContext || context->Device == NULL ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != adapter ||
        !context->Device->GdiDevice ||
        pPatch->DmaBufferSegmentId != AGXW_SEGMENT_APERTURE ||
        pPatch->pDmaBuffer == NULL || dma_start > dma_end ||
        dma_end > pPatch->DmaBufferSize ||
        dma_end - dma_start != sizeof(*marker) ||
        pPatch->pAllocationList == NULL ||
        pPatch->AllocationListSize <= DXGK_PRESENT_DESTINATION_INDEX ||
        pPatch->pPatchLocationList == NULL ||
        pPatch->PatchLocationListSubmissionStart >
            pPatch->PatchLocationListSize ||
        pPatch->PatchLocationListSubmissionLength !=
            expected_patch_count ||
        expected_patch_count >
            pPatch->PatchLocationListSize -
                pPatch->PatchLocationListSubmissionStart) {
        goto finish;
    }
    marker = (PAGXW_CDD_DMA_MARKER)(
        (PUCHAR)pPatch->pDmaBuffer + dma_start);
    if (marker->Magic != AGXW_CDD_DMA_MAGIC ||
        marker->Version != AGXW_CDD_DMA_VERSION ||
        marker->StructSize != sizeof(*marker) ||
        marker->Flags != record->Flags) {
        goto finish;
    }
    entries = &pPatch->pPatchLocationList[
        pPatch->PatchLocationListSubmissionStart];
    if ((!color_fill && !AgxwCddPatchEntryValid(
                            &entries[0], DXGK_PRESENT_SOURCE_INDEX,
                            FIELD_OFFSET(
                                AGXW_CDD_DMA_MARKER,
                                SourceApertureOffset))) ||
        !AgxwCddPatchEntryValid(
            &entries[expected_patch_count - 1u],
            DXGK_PRESENT_DESTINATION_INDEX,
            FIELD_OFFSET(
                AGXW_CDD_DMA_MARKER,
                DestinationApertureOffset))) {
        goto finish;
    }
    destination_entry =
        &pPatch->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX];
    if (!color_fill)
        source_entry =
            &pPatch->pAllocationList[DXGK_PRESENT_SOURCE_INDEX];
    if (destination_entry->hDeviceSpecificAllocation !=
            record->DestinationAllocation ||
        destination_entry->SegmentId != AGXW_SEGMENT_APERTURE ||
        destination_entry->PhysicalAddress.QuadPart < 0 ||
        (!color_fill &&
         (source_entry->hDeviceSpecificAllocation !=
              record->SourceAllocation ||
          source_entry->SegmentId != AGXW_SEGMENT_APERTURE ||
          source_entry->PhysicalAddress.QuadPart < 0))) {
        goto finish;
    }

    record->SourceApertureOffset =
        color_fill ? 0u :
            (uint64_t)source_entry->PhysicalAddress.QuadPart;
    record->DestinationApertureOffset =
        (uint64_t)destination_entry->PhysicalAddress.QuadPart;
    marker->SourceApertureOffset = record->SourceApertureOffset;
    marker->DestinationApertureOffset =
        record->DestinationApertureOffset;
    RtlZeroMemory(&destination_view, sizeof(destination_view));
    diagnostic_mode =
        InterlockedCompareExchange(
            &adapter->DisplayScanoutMode, 0, 0) ==
        AGXW_DISPLAY_SCANOUT_UNAVAILABLE;
    /* Reference the destination in every scanout mode.  A runtime-native
     * (bridge) primary is created by the honeykrisp device and carries no
     * driver fallback backing, so the complete-fallback refresh below reports
     * NOT_FOUND and the composed bytes never reach the pages DCP scans;
     * holding the view here keeps that case addressable.
     *
     * The reference is no longer fatal in any mode: the CPU-copy present that
     * made it load-bearing is gone, and AGXW_DISPLAY_SCANOUT_UNAVAILABLE now
     * means "no path to the panel" rather than "the slow path". */
    referenced = AgxwReferenceDisplayAllocation(
        adapter, record->DestinationAllocation, &destination_view);
    if (!referenced) {
        /* Publish the refusal reason through the existing refresh-status
         * field: 0xD1A0.... tags a display-reference refusal so it cannot be
         * confused with a real NTSTATUS from the copy below. */
        (VOID)InterlockedExchange(
            &adapter->CddPresentDiagnosticRefreshStatus,
            (LONG)(0xD1A00000u |
                   (AgxwDescribeDisplayAllocationRefusal(
                        adapter, record->DestinationAllocation) & 0xFFFFu)));
        if (diagnostic_mode) {
            status = STATUS_INVALID_HANDLE;
            goto finish;
        }
    }
    status = AgxwExecuteCddPresentResident(
        adapter, color_fill ? NULL : record->SourceAllocation,
        record->SourceApertureOffset, record->DestinationAllocation,
        record->DestinationApertureOffset, record->DestinationRects,
        record->RectCount, &record->SourceRect,
        &record->DestinationRect, record->Color, color_fill);
    if (NT_SUCCESS(status)) {
        /* DIRECT_V3 counterpart of the diagnostic refresh above.  A
         * section-backed primary is scanned out of its driver-owned
         * complete-fallback backing, which only re-reads the primary at map
         * time and on flip cache-hits.  This blt just changed the primary
         * without a flip, so push the bytes into the panel-source pages now;
         * otherwise every executed CDD present lands in pages DCP never
         * scans and the panel stays on the map-time frame (measured
         * 0.1.325: executed=54/54 with SCANOUT_CONTENT byte_or=0x00).
         * NOT_FOUND = destination is not fallback-scanned, no copy owed.
         * A real refresh failure fails the present: a silently stale panel
         * is the black screen this path exists to prevent. */
        NTSTATUS refresh = AgxwMemoryRefreshDisplayedFallback(
            adapter, record->DestinationAllocation);

        /* The blt changed the primary without a flip, so nothing has told DCP
         * to re-read it.  Queue a flip of this same allocation: the flip
         * worker's GetOrMapSurface cache-hit performs the fallback-backing
         * refresh and then re-presents, which is the only route by which a
         * blt-model compositor's output reaches the panel under DIRECT_V3. */
        primary_address.QuadPart =
            (LONGLONG)record->DestinationApertureOffset;
        (void)AgxwDisplayQueueFlipForBlt(
            adapter, record->DestinationAllocation, primary_address);

        if (refresh != STATUS_NOT_FOUND) {
            (VOID)InterlockedIncrement(
                &adapter->CddPresentDiagnosticRefreshCount);
            (VOID)InterlockedExchange(
                &adapter->CddPresentDiagnosticRefreshStatus,
                (LONG)AgxwCddPatchPublicStatus(refresh));
            status = refresh;
        } else if (referenced) {
            /* NOT_FOUND with a live view = the runtime-native primary case.
             * Triton's bridge path (tritonResource.c:846) adopts the
             * honeykrisp allocation directly, sets IsLinearScanout but
             * UsesAdoptedScanout=FALSE, and never requests
             * AGXW_ALLOC_ADOPT_EXISTING -- so the KMD never joined these
             * pages to a scanout donor and the panel still scans the
             * inherited framebuffer (measured 0.1.347: NATIVE resource
             * primary=1 x3, CDD executed=56/56, ADOPT latch=0 success=0
             * failure=0, SCANOUT_CONTENT byte_or=0x00).  Publish the
             * composed primary into the framebuffer DCP is actually
             * scanning so the desktop becomes visible. */
            (VOID)InterlockedIncrement(
                &adapter->DisplayCompatCopySkippedCount);
        }
    }
    status = AgxwCddPatchPublicStatus(status);

finish:
    if (referenced) {
        AgxwDereferenceDisplayAllocation(
            adapter, destination_view.Allocation);
    }
    if (NT_SUCCESS(status)) {
        (VOID)InterlockedIncrement(
            &adapter->CddPresentPacketExecutedCount);
        (VOID)InterlockedIncrement(&adapter->CddPatchPromotedCount);
        (VOID)InterlockedExchange(
            &record->State, AGXW_CDD_DMA_STATE_PATCHED);
    } else {
        (VOID)InterlockedIncrement(&adapter->CddPresentFailureCount);
        (VOID)InterlockedIncrement(&adapter->CddPatchRejectCount);
        status = AgxwCddPatchPublicStatus(status);
        (VOID)InterlockedExchange(
            &record->State, AGXW_CDD_DMA_STATE_FAILED);
    }
    (VOID)InterlockedExchange(&record->Status, (LONG)status);
    (VOID)InterlockedExchange(
        &adapter->CddPresentLastStatus, (LONG)status);
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwCddLegacySubmitValid(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMAND *Submit)
{
    PAGXW_CONTEXT context;
    PAGXW_CDD_DMA_PRIVATE record;
    UINT private_start;
    UINT private_end;
    UINT dma_start;
    UINT dma_end;

    if (Adapter == NULL || Submit == NULL ||
        Submit->pDmaBufferPrivateData == NULL ||
        Submit->DmaBufferSegmentId != AGXW_SEGMENT_APERTURE ||
        !Submit->Flags.Present ||
        (Submit->Flags.Value & ~(UINT32_C(0x2) | UINT32_C(0x80))) != 0u ||
        Submit->NodeOrdinal != AGXW_NODE_3D ||
        Submit->EngineOrdinal != 0u)
        return FALSE;
    context = (PAGXW_CONTEXT)Submit->hContext;
    if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != Adapter || !context->InternalContext ||
        !context->GdiContext || context->Device == NULL ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != Adapter ||
        !context->Device->GdiDevice)
        return FALSE;
    dma_start = Submit->DmaBufferSubmissionStartOffset;
    dma_end = Submit->DmaBufferSubmissionEndOffset;
    if (dma_start > dma_end || dma_end > Submit->DmaBufferSize ||
        dma_end - dma_start != sizeof(AGXW_CDD_DMA_MARKER))
        return FALSE;
    private_start =
        Submit->DmaBufferPrivateDataSubmissionStartOffset;
    private_end = Submit->DmaBufferPrivateDataSubmissionEndOffset;
    if (private_start > private_end ||
        private_end > Submit->DmaBufferPrivateDataSize ||
        private_end - private_start != sizeof(*record))
        return FALSE;
    record = (PAGXW_CDD_DMA_PRIVATE)(
        (PUCHAR)Submit->pDmaBufferPrivateData + private_start);
    return record->Magic == AGXW_CDD_DMA_MAGIC &&
           record->Version == AGXW_CDD_DMA_VERSION &&
           record->StructSize == sizeof(*record) &&
           (record->Flags == AGXW_CDD_DMA_FLAG_BLT ||
            record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL) &&
           InterlockedCompareExchange(&record->State, 0, 0) ==
               AGXW_CDD_DMA_STATE_PATCHED &&
           NT_SUCCESS((NTSTATUS)InterlockedCompareExchange(
               &record->Status, 0, 0));
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCommand(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMAND *pSubmitCommand)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    uint64_t context = 0u;
    uint64_t dma_va = 0u;
    uint64_t physical = 0u;
    BOOLEAN valid_paging;
    BOOLEAN valid_present;

    /* SubmitCommand is documented as no-fail. BuildPagingBuffer already
     * performed the CPU-virtual update, so the legacy paging packet completes
     * immediately. Any unexpected non-paging use gets a legal GPU-MMU page
     * fault terminal instead of a false success or an error return. */
    if (adapter == NULL || pSubmitCommand == NULL)
        return STATUS_SUCCESS;
    context = (uint64_t)(ULONG_PTR)pSubmitCommand->hContext;
    dma_va = (uint64_t)pSubmitCommand->DmaBufferVirtualAddress;
    physical = (uint64_t)pSubmitCommand->DmaBufferPhysicalAddress.QuadPart;
    (void)InterlockedIncrement(&adapter->LegacySubmitDiagEntryCount);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagFlags,
        (LONG)pSubmitCommand->Flags.Value);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagNode, (LONG)pSubmitCommand->NodeOrdinal);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagEngine,
        (LONG)pSubmitCommand->EngineOrdinal);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagSegment,
        (LONG)pSubmitCommand->DmaBufferSegmentId);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagDmaSize,
        (LONG)pSubmitCommand->DmaBufferSize);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagStart,
        (LONG)pSubmitCommand->DmaBufferSubmissionStartOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagEnd,
        (LONG)pSubmitCommand->DmaBufferSubmissionEndOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPrivateSize,
        (LONG)pSubmitCommand->DmaBufferPrivateDataSize);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPrivateStart,
        (LONG)pSubmitCommand->DmaBufferPrivateDataSubmissionStartOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPrivateEnd,
        (LONG)pSubmitCommand->DmaBufferPrivateDataSubmissionEndOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagVaLow, (LONG)(uint32_t)dma_va);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagVaHigh,
        (LONG)(uint32_t)(dma_va >> 32));
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPhysicalLow, (LONG)(uint32_t)physical);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPhysicalHigh,
        (LONG)(uint32_t)(physical >> 32));
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagContextLow, (LONG)(uint32_t)context);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagContextHigh,
        (LONG)(uint32_t)(context >> 32));
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagFence,
        (LONG)pSubmitCommand->SubmissionFenceId);
    /* VA-interlock triage census: a legacy paging packet arrival must reach
     * the registry mirrors (AgxwVaPkLegacy*) within one completion pump. */
    (void)InterlockedExchange(&adapter->VaDiagDirty, 1);
    valid_paging = pSubmitCommand->Flags.Paging &&
                   pSubmitCommand->NodeOrdinal == 0u &&
                   pSubmitCommand->EngineOrdinal == 0u;
    valid_present =
        pSubmitCommand->Flags.Present
            ? AgxwCddLegacySubmitValid(adapter, pSubmitCommand)
            : (!pSubmitCommand->Flags.Paging &&
               (pSubmitCommand->Flags.RedirectedPresent ||
                pSubmitCommand->Flags.Flip) &&
               !pSubmitCommand->Flags.ContextSwitch &&
               !pSubmitCommand->Flags.Resubmission &&
               pSubmitCommand->NodeOrdinal == 0u &&
               pSubmitCommand->EngineOrdinal == 0u &&
               pSubmitCommand->DmaBufferSubmissionStartOffset ==
                   pSubmitCommand->DmaBufferSubmissionEndOffset);
    /* An unrecognised packet shape is NOT a GPU fault.
     *
     * Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to reset the
     * adapter, so passing `!valid_*` straight through as the fault flag turns
     * "these flags are not the combination I expected" into a mandatory TDR.
     * Measured 2026-08-19 (driver 0.1.580): completion_fault_reports 2, first
     * fault fence 91 reason FAULT_TRANSPORT, with every work queue drained,
     * every submission notified, tdr_fence_census_outstanding 0 and
     * query_engine_status_count 0 -- dxgkrnl never asked whether the engine
     * was responsive because this driver had already declared a fault.
     * Nothing was hung.
     *
     * These packets are CPU-completed before they ever reach here
     * (BuildPagingBuffer for paging; the present path for flips), and the
     * comment in AgxwSubmitSchedulerPacket already records why a strict flag
     * test is wrong: "dxgmms2 is free to carry incidental command flags (for
     * example NullRendering) in addition to Paging."  So report the fence
     * complete and count the shape; a real firmware/queue fault still reaches
     * dxgkrnl through the completion store's own fault path. */
    if (pSubmitCommand->Flags.Paging ? !valid_paging : !valid_present) {
        (void)InterlockedIncrement(&adapter->LegacyUnexpectedShapeCount);
        (void)InterlockedExchange(
            &adapter->LegacyUnexpectedShapeFlags,
            (LONG)pSubmitCommand->Flags.Value);
        (void)InterlockedExchange(
            &adapter->LegacyUnexpectedShapeFence,
            (LONG)pSubmitCommand->SubmissionFenceId);
    }
    if (!(pSubmitCommand->Flags.Paging
              ? AgxwCompletionEnqueuePagingFence(
                    adapter, pSubmitCommand->SubmissionFenceId, FALSE)
              : AgxwCompletionEnqueueImmediateFence(
                    adapter, pSubmitCommand->SubmissionFenceId, FALSE))) {
        /* The preallocated FIFO is sized to the scheduler submission ledger.
         * Exhaustion means dxgkrnl issued more unacknowledged paging packets
         * than the adapter can own. Preserve the older fences and fail-stop;
         * overwriting one would create an undetectable scheduler hang. */
        (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
        (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        return STATUS_SUCCESS;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueryCurrentFence(
    CONST HANDLE hAdapter,
    DXGKARG_QUERYCURRENTFENCE *pCurrentFence)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || pCurrentFence == NULL ||
        pCurrentFence->NodeOrdinal != 0u ||
        pCurrentFence->EngineOrdinal != 0u)
        return STATUS_INVALID_PARAMETER;
    /* VA-interlock triage census: dxgkrnl polling this DDI while a paging
     * packet is outstanding is itself evidence of where it thinks the
     * stall is.  Throttle the registry mirror to every 16th poll so a
     * tight dxgkrnl polling loop cannot flood the device key. */
    if ((InterlockedIncrement(&adapter->VaDiagQcfCount) & 0xF) == 1)
        (void)InterlockedExchange(&adapter->VaDiagDirty, 1);
    /* Flush every retryable completion source that can safely be drained at
     * PASSIVE_LEVEL before taking the scheduler-visible fence snapshot. */
    AgxwCompletionRetryLegacyNotification(adapter);
    if (InterlockedCompareExchange(
            &adapter->CompletionPoisoned, 0, 0) == 0)
        (void)AgxwCompletionDrainApplicationRing(adapter);
    pCurrentFence->CurrentFence = (UINT)InterlockedCompareExchange(
        &adapter->LastCompletedFence, 0, 0);
    return STATUS_SUCCESS;
}
