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

#define AGXW_SCHEDULER_COMPLETION_DELAY_100NS (5000ll * 1000ll)
#define AGXW_HARDWARE_COMPLETION_POLL_DELAY_100NS (100ll * 1000ll)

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

_Use_decl_annotations_
BOOLEAN AgxwCompletionQueueDpc(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbQueueDpc) ||
        Adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
        Adapter->DxgkInterface.DeviceHandle == NULL)
        return FALSE;
    return Adapter->DxgkInterface.DxgkCbQueueDpc(
        Adapter->DxgkInterface.DeviceHandle);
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

static BOOLEAN AgxwCompletionArmDeferred(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER due;

    /* This timer also completes CPU-virtual paging packets.  Those packets
     * remain legal after a verified TDR stop, when firmware I/O is quiesced and
     * the ASC is physically stopped.  StopDevice, not mailbox state, is the
     * lifetime boundary for this scheduler-only timer. */
    if (Adapter == NULL || Adapter->Stopping)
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

static BOOLEAN AgxwCompletionArmHardwarePoll(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER due;

    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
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
    if (Adapter == NULL || Adapter->Stopping ||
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
    if (adapter->Stopping)
        return;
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
    if (adapter->Stopping || adapter->PnpRetainedStop ||
        InterlockedCompareExchange(
            &adapter->AcceptedSubmissionCount, 0, 0) <= 0)
        return;
    (void)AgxwCompletionQueueDpc(adapter);
    /* Re-arm unconditionally while work is outstanding: the drain the queued
     * DPC runs can return early (either STATUS_RETRY path, or drain-owner
     * contention) without re-arming, and this timer is the SOLE completion
     * drain when firmware advances an Event stamp with no RX doorbell.  The CAS
     * guard in ArmHardwarePoll dedupes concurrent arms, and the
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
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollTimerArmed, 0);
}

_Use_decl_annotations_
VOID AgxwCompletionCancelDeferred(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    (void)KeCancelTimer(&Adapter->SchedulerCompletionTimer);
    (void)KeCancelTimer(&Adapter->HardwareCompletionPollTimer);
    (void)InterlockedExchange(
        &Adapter->SchedulerCompletionTimerArmed, 0);
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollTimerArmed, 0);
    KeFlushQueuedDpcs();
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
    if (Adapter == NULL || Live == NULL || !Adapter->InitdataGraphReady ||
        !Adapter->InitdataPublished || !Adapter->EventChannelReady)
        return STATUS_DEVICE_NOT_READY;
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

static NTSTATUS AgxwCompletionPoisonAcceptedWork(
    PAGXW_ADAPTER Adapter, NTSTATUS Failure)
{
    int result;
    NTSTATUS dispatch_status;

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
    Adapter->FirmwareBooted = FALSE;
    return NT_SUCCESS(dispatch_status) ? Failure :
                                        STATUS_DEVICE_HARDWARE_ERROR;
}

static NTSTATUS AgxwCompletionDrainEventChannelOwned(
    PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    for (;;) {
        struct ntasi_agx_event_channel_live live;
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
                /* Capture before apply clears the transaction and before
                 * fault dispatch can stop firmware or retire backing. */
                (void)AgxwQueueCaptureCompletionProgressLocked(
                    Adapter, &Adapter->CompletionTransaction);
                result = AgxwQueueCompletionEventApplyLocked(
                    Adapter, &live, &Adapter->CompletionStore,
                    &Adapter->CompletionTransaction);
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
            return AgxwCompletionPoisonAcceptedWork(
                Adapter, STATUS_DEVICE_PROTOCOL_ERROR);
        status = AgxwCompletionDrainEventChannelOwned(Adapter);
        if (status == STATUS_RETRY)
            return status;
        if (!NT_SUCCESS(status))
            return AgxwCompletionPoisonAcceptedWork(Adapter, status);
        if (!AgxwApplicationRingCommit(Adapter, &message))
            return AgxwCompletionPoisonAcceptedWork(
                Adapter, STATUS_DEVICE_PROTOCOL_ERROR);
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
        if (!NT_SUCCESS(status))
            return AgxwCompletionPoisonAcceptedWork(Adapter, status);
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
    /* PASSIVE choke point on every completion pump: flush the VA-interlock
     * triage census so DISPATCH-side increments become registry-visible
     * within one worker pass. */
    AgxwVaDiagFlushIfDirty(Adapter);
    if (InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 1, 0) != 0)
        return STATUS_RETRY;
    status = AgxwCompletionDrainApplicationRingOwned(Adapter);
    (void)InterlockedExchange(
        &Adapter->ApplicationCompletionDrainOwner, 0);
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

    if (Adapter == NULL ||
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
    if (Adapter == NULL || Adapter->Stopping)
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
        AgxwCompletionBuildPageFault(
            &data, fence_id, NTASI_AGX_QUEUE_FAULT_TRANSPORT);
    }
    {
        return AgxwCompletionSynchronize(Adapter, &data);
    }
}

_Use_decl_annotations_
VOID AgxwCompletionRetryLegacyNotification(PAGXW_ADAPTER Adapter)
{
    uint64_t packed;
    BOOLEAN notified = FALSE;
    BOOLEAN retained_paging;

    /* The legacy FIFO is a dxgkrnl scheduler channel, not an ASC mailbox.
     * TDR abandonment drains the old epoch before firmware quiescence becomes
     * steady state; subsequent entries are CPU-completed VidMm paging work and
     * must be acknowledged so reset cleanup cannot spin forever. */
    if (Adapter == NULL || Adapter->Stopping)
        return;
    if (InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 1, 0) != 0)
        return;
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
        return;
    }
drain_owned:
    while (AgxwLegacyNotificationPeek(Adapter, &packed)) {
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
    }
    (void)InterlockedExchange(&Adapter->LegacySchedulerDrainOwner, 0);
    KeMemoryBarrier();
    if (AgxwLegacyNotificationPeek(Adapter, &packed) &&
        InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 1, 0) == 0)
        goto drain_owned;
    if (notified || AgxwLegacyNotificationPeek(Adapter, &packed))
        (void)AgxwCompletionQueueDpc(Adapter);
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
VOID AgxwCompletionRetryPreemptNotification(PAGXW_ADAPTER Adapter)
{
    UINT fence_id;
    BOOLEAN notified = FALSE;

    if (Adapter == NULL ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0 ||
        !AgxwPreemptCanAcknowledge(Adapter))
        return;
    if (InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 1, 0) != 0)
        return;
drain_owned:
    while (AgxwPreemptCanAcknowledge(Adapter) &&
           AgxwPreemptNotificationPeek(Adapter, &fence_id)) {
        if (!NT_SUCCESS(AgxwPreemptNotificationTry(Adapter, fence_id)))
            break;
        if (!AgxwPreemptNotificationPopExact(Adapter, fence_id)) {
            (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
            break;
        }
        notified = TRUE;
    }
    (void)InterlockedExchange(&Adapter->PreemptNotificationDrainOwner, 0);
    KeMemoryBarrier();
    if (AgxwPreemptCanAcknowledge(Adapter) &&
        AgxwPreemptNotificationPeek(Adapter, &fence_id) &&
        InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 1, 0) == 0)
        goto drain_owned;
    if (notified || AgxwPreemptNotificationPeek(Adapter, &fence_id))
        (void)AgxwCompletionQueueDpc(Adapter);
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(
    PAGXW_ADAPTER Adapter)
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

        RtlZeroMemory(&notification, sizeof(notification));
        result = AgxwQueueCompletionNotificationBeginLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        if (result == AGXW_COMPLETION_EMPTY)
            break;
        if (result != AGXW_COMPLETION_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        status = AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(
            Adapter, notification.token, FALSE);
        if (!NT_SUCCESS(status))
            return status;
        result = AgxwQueueCompletionNotificationCommitLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        if (result != AGXW_COMPLETION_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        status = AgxwQueueSubmitBackingRetireTokenLocked(
            Adapter, notification.token);
        if (!NT_SUCCESS(status))
            return status;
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

    /* A reset discards old hardware/present/preempt fence state, but not a
     * CPU-completed VidMm paging terminal. RestoreFromPurge is allowed to
     * submit those while firmware remains quiesced and cannot reach
     * RestartFromTimeout until they complete. Claim the drain owner across
     * compaction so a synchronized callback cannot peek the old head while
     * this code moves it. The ring lock serializes a concurrent enqueue on
     * either side of the filter. */
    {
        KIRQL old_irql;
        BOOLEAN retained_paging;

        if (InterlockedCompareExchange(
                &Adapter->LegacySchedulerDrainOwner, 1, 0) != 0)
            return STATUS_DEVICE_BUSY;

        if (!AgxwLegacyNotificationRetainPagingOwned(
                Adapter, &retained_paging)) {
            (void)InterlockedExchange(
                &Adapter->LegacySchedulerDrainOwner, 0);
            return STATUS_DEVICE_HARDWARE_ERROR;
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
    if (!AgxwPreemptNotificationEnqueue(
            adapter, pPreemptCommand->PreemptionFenceId)) {
        (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
        (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        return STATUS_SUCCESS;
    }
    AgxwCompletionRetryPreemptNotification(adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwPatch(CONST HANDLE hAdapter, CONST DXGKARG_PATCH *pPatch)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pPatch);
    /* CPU-virtual BuildPagingBuffer emits only a fixed no-op scheduler token
     * and therefore has no patch locations. This DDI may not fail a valid
     * paging packet; dxgkrnl treats an error as a scheduler-fatal driver
     * contract violation. */
    return STATUS_SUCCESS;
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
    valid_present = !pSubmitCommand->Flags.Paging &&
                    (pSubmitCommand->Flags.Present ||
                     pSubmitCommand->Flags.RedirectedPresent ||
                     pSubmitCommand->Flags.Flip) &&
                    !pSubmitCommand->Flags.ContextSwitch &&
                    !pSubmitCommand->Flags.Resubmission &&
                    pSubmitCommand->NodeOrdinal == 0u &&
                    pSubmitCommand->EngineOrdinal == 0u &&
                    pSubmitCommand->DmaBufferSubmissionStartOffset ==
                        pSubmitCommand->DmaBufferSubmissionEndOffset;
    if (!(pSubmitCommand->Flags.Paging
              ? AgxwCompletionEnqueuePagingFence(
                    adapter, pSubmitCommand->SubmissionFenceId,
                    !valid_paging)
              : AgxwCompletionEnqueueImmediateFence(
                    adapter, pSubmitCommand->SubmissionFenceId,
                    !valid_present))) {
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
