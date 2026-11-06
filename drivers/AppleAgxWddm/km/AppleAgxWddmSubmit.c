/* SPDX-License-Identifier: MIT */
/*
 * DxgkDdiSubmitCommandVirtual -- first truthful WDDM execution boundary.
 *
 * DeviceLock is deliberately held from context resolution through UAT walk
 * and submit planning.  It is the sole VM/queue lock today, so BuildPaging-
 * Buffer cannot replace a leaf while this file copies the GPU-VA command.
 * Compute and render submissions use persistent per-VM submission memory and
 * the proven queue/channel publication coordinator. Render additionally owns
 * the queue-persistent Buffer/TVB scene and TPC generations until completion.
 * DXGKDDI_SUBMITCOMMANDVIRTUAL permits only STATUS_SUCCESS or
 * STATUS_INVALID_PARAMETER. Pre-publication refusals are normalized to
 * INVALID_PARAMETER; accepted or uncertain transport is durably represented
 * by a completion owner and returns SUCCESS so dxgkrnl can observe the later
 * DMA_COMPLETED or GPU-MMU page-fault notification.
 */

#include "AppleAgxWddm.h"

#include "agx_buffer_backing.h"
#include "agx_notifier_threshold.h"
#include "agx_publication_coordinator.h"
#include "agxw_scheduler_notification.h"
#include "agx_submission_memory.h"
#include "agx_transport_commit.h"
#include "agxw_dma_copy.h"
#include "agxw_submit.h"

#define AGXW_SUBMIT_FENCE_QUEUE_TAG 'FSGA'
#define AGXW_SUBMIT_PREEMPT_HOLD_TAG 'HSGA'
#define AGXW_SUBMIT_PREEMPT_HOLD_CAPACITY 256u
#define AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
#define AGXW_SUBMIT_ASC_RETRY_BUDGET_100NS (200ull * 10ull * 1000ull)
#define AGXW_SUBMIT_ASC_RETRY_DELAY_100NS (1ll * 10ll * 1000ll)
/*
 * Hardware A/B for the first non-progress point measured on .244.  The
 * firmware consumed {InitBuffer, RunVertex}, but neither vertex timestamp nor
 * the private vertex stamp changed; fragment then waited forever on that
 * missing stamp.  Suppress InitBuffer in both the pre-reservation prediction
 * and the final memory plan so the ring topology remains internally exact.
 * .245 used this compile-time switch to distinguish InitBuffer from
 * StartVertex without adding a runtime escape.  It still hung after consuming
 * RunVertex, so production restores the required InitBuffer command.
 */
#define AGXW_DEBUG_SUPPRESS_INIT_BUFFER 0
/* m1n1 kboot_gpu.c pins nclusters=2 for T6020; agx_initdata.h documents
 * why this is the G14X selector for every M2 Pro bin. */
#define AGXW_T6020_CLUSTER_COUNT 2u
/* Mesa's AGX genxml defines one hardware Scissor descriptor as 16 bytes.
 * The UAPI publishes only the array base, not its allocation extent. */
#define AGXW_SUBMIT_SCISSOR_DESCRIPTOR_SIZE 16u
/* Mesa's AGX genxml explicitly says Depth Bias is an unpadded 12-byte
 * descriptor. The render UAPI likewise carries only the array base. */
#define AGXW_SUBMIT_DEPTH_BIAS_DESCRIPTOR_SIZE 12u

typedef struct _AGXW_SUBMIT_PUBLICATION {
    PAGXW_ADAPTER Adapter;
    struct agxw_submit_transaction *Submit;
    struct ntasi_agx_submission_ring_live Rings;
    struct ntasi_agx_pipe_channel_live
        Channels[NTASI_AGX_QUEUE_PIPE_COUNT];
    struct ntasi_agx_run_cmdqueue_publication
        Publications[NTASI_AGX_QUEUE_PIPE_COUNT];
    struct ntasi_agx_publication_owner_live Owner;
    struct ntasi_agx_publication_coordinator_transaction Coordinator;
    struct ntasi_agx_publication_coordinator_transaction CoordinatorScratch;
    struct ntasi_agx_transport_identity TransportIdentity;
    struct ntasi_agx_transport_transaction Transport;
    struct ntasi_agx_buffer_counter_txn BufferCounter;
    struct ntasi_agx_notifier_threshold_txn Threshold;
    uint8_t *BufferCounterData;
    SIZE_T BufferCounterSize;
    uint8_t *ThresholdData;
    SIZE_T ThresholdSize;
    uint8_t Priority;
    BOOLEAN Prepared;
    BOOLEAN Staged;
    BOOLEAN BufferCounterStaged;
    BOOLEAN BufferCounterCommitted;
    BOOLEAN ThresholdRaised;
    BOOLEAN TransportPrepared;
    BOOLEAN Consumed;
} AGXW_SUBMIT_PUBLICATION, *PAGXW_SUBMIT_PUBLICATION;

typedef struct _AGXW_SUBMIT_READ_CONTEXT {
    PAGXW_ADAPTER Adapter;
    uint32_t VmId;
} AGXW_SUBMIT_READ_CONTEXT, *PAGXW_SUBMIT_READ_CONTEXT;

typedef struct _AGXW_SUBMIT_RESOLUTION_EPOCH {
    struct agxw_submit_resolution_cache Cache;
    struct ntasi_agx_uat_walk_cache WalkCache;
} AGXW_SUBMIT_RESOLUTION_EPOCH, *PAGXW_SUBMIT_RESOLUTION_EPOCH;

typedef struct _AGXW_FENCE_DEPENDENCY_SUBMIT {
    LIST_ENTRY AdapterLink;
    struct _AGXW_FENCE_DEPENDENCY_SUBMIT *ContextNext;
    PAGXW_CONTEXT Context;
    DXGKARG_SUBMITCOMMANDVIRTUAL Submit;
    LONG ProbeGeneration;
    ULONG AdmissionEpoch;
    UCHAR PrivateData[1];
} AGXW_FENCE_DEPENDENCY_SUBMIT, *PAGXW_FENCE_DEPENDENCY_SUBMIT;

typedef struct _AGXW_PREEMPT_HELD_SUBMIT {
    LIST_ENTRY AdapterLink;
    DXGKARG_SUBMITCOMMANDVIRTUAL Submit;
    ULONG AdmissionEpoch;
    UCHAR PrivateData[1];
} AGXW_PREEMPT_HELD_SUBMIT, *PAGXW_PREEMPT_HELD_SUBMIT;

typedef struct _AGXW_SUBMIT_FENCE_READ_CONTEXT {
    PAGXW_ADAPTER Adapter;
    AGXW_SUBMIT_READ_CONTEXT Physical;
    struct agxw_dma_copy_source Source;
} AGXW_SUBMIT_FENCE_READ_CONTEXT, *PAGXW_SUBMIT_FENCE_READ_CONTEXT;

static NTSTATUS AgxwSubmitCommandVirtualInner(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand);
static NTSTATUS AgxwSubmitCommandVirtualAdmitted(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    ULONG AdmissionEpoch);
static VOID AgxwSubmitFenceDependencyFree(
    PAGXW_FENCE_DEPENDENCY_SUBMIT Record);
static VOID AgxwSubmitFenceDependencyFaultAccepted(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId);

enum agxw_submit_shadow_action {
    AGXW_SUBMIT_SHADOW_SYNC_TO_GPU = 0,
    AGXW_SUBMIT_SHADOW_MARK_GPU_DIRTY = 1,
};

struct agxw_submit_shadow_perf {
    uint64_t pages;
    uint64_t shadow_pages;
    uint64_t direct_pages;
    uint64_t unmapped_pages;
    uint64_t writeback_pages;
    uint64_t write_combined_pages;
    uint64_t backing_signature_a;
    uint64_t backing_signature_b;
};

/* Observation-only signatures. Two independent accumulators make an
 * accidental match vanishingly unlikely without storing 256 ranges and every
 * resolved page for each of 64 VMs in the adapter. No correctness or cache
 * decision consumes these values. */
static __forceinline uint64_t AgxwSubmitSignatureMix(uint64_t Value)
{
    Value ^= Value >> 30;
    Value *= UINT64_C(0xbf58476d1ce4e5b9);
    Value ^= Value >> 27;
    Value *= UINT64_C(0x94d049bb133111eb);
    return Value ^ (Value >> 31);
}

static __forceinline VOID AgxwSubmitSignatureAdd(
    uint64_t *SignatureA, uint64_t *SignatureB,
    uint64_t First, uint64_t Second)
{
    *SignatureA = AgxwSubmitSignatureMix(
        *SignatureA ^ First ^ UINT64_C(0x9e3779b97f4a7c15));
    *SignatureB = AgxwSubmitSignatureMix(
        *SignatureB + Second + UINT64_C(0xd1b54a32d192ed03));
}

static VOID AgxwSubmitPerfMaximum64(
    _Inout_ volatile LONG64 *Target, uint64_t Value)
{
    LONG64 previous;

    if (Target == NULL || Value > (uint64_t)MAXLONGLONG)
        return;
    for (;;) {
        previous = InterlockedCompareExchange64(Target, 0, 0);
        if ((uint64_t)previous >= Value ||
            InterlockedCompareExchange64(
                Target, (LONG64)Value, previous) == previous) {
            return;
        }
    }
}

static __forceinline VOID AgxwSubmitPerfPublishInterval(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_perf_interval *Interval)
{
    if (Adapter == NULL || Interval == NULL ||
        Interval->phase >= AGXW_SUBMIT_PERF_PHASE_COUNT ||
        Interval->ticks > (uint64_t)MAXLONGLONG) {
        return;
    }
    if (Interval->first_sample != 0u) {
        (VOID)InterlockedIncrement64(
            &Adapter->SubmitPerfPhaseCalls[Interval->phase]);
    }
    (VOID)InterlockedExchangeAdd64(
        &Adapter->SubmitPerfPhaseTicks[Interval->phase],
        (LONG64)Interval->ticks);
}

static __forceinline LARGE_INTEGER AgxwSubmitPerfTransition(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_perf_scope *Scope,
    uint32_t NextPhase)
{
    struct agxw_perf_interval interval;
    LARGE_INTEGER now;

    now.QuadPart = 0;
    if (Adapter == NULL || Scope == NULL || Scope->active == 0u)
        return now;
    now = KeQueryPerformanceCounter(NULL);
    if (now.QuadPart >= 0 &&
        agxw_perf_scope_transition(
            Scope, (uint64_t)now.QuadPart, NextPhase, &interval) == 0) {
        AgxwSubmitPerfPublishInterval(Adapter, &interval);
    }
    return now;
}

static __forceinline LARGE_INTEGER AgxwSubmitPerfFinish(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_perf_scope *Scope)
{
    struct agxw_perf_interval interval;
    LARGE_INTEGER now;

    now.QuadPart = 0;
    if (Adapter == NULL || Scope == NULL || Scope->active == 0u)
        return now;
    now = KeQueryPerformanceCounter(NULL);
    if (now.QuadPart >= 0 &&
        agxw_perf_scope_finish(
            Scope, (uint64_t)now.QuadPart, &interval) == 0) {
        AgxwSubmitPerfPublishInterval(Adapter, &interval);
    }
    return now;
}

static uint64_t AgxwSubmitMaterializeClock(void *Context)
{
    LARGE_INTEGER now;

    UNREFERENCED_PARAMETER(Context);
    now = KeQueryPerformanceCounter(NULL);
    return now.QuadPart >= 0 ? (uint64_t)now.QuadPart : 0u;
}

static __forceinline VOID AgxwSubmitPerfAdd64(
    _Inout_ volatile LONG64 *Target, uint64_t Value)
{
    if (Target != NULL && Value <= (uint64_t)MAXLONGLONG)
        (VOID)InterlockedExchangeAdd64(Target, (LONG64)Value);
}

/*
 * VidMm can back one logical 64-KiB allocation with fragmented 4-KiB pages.
 * Those pages are CPU-mapped write-combined by the UMD, while AGX consumes a
 * driver-owned native 16-KiB shadow. KeFlushIoBuffers on the shadow alias is
 * the per-range cache operation, but it does not by itself prove that a write
 * combining buffer still owned by another processor has drained. Broadcast
 * the architectural write-buffer barrier once before any exact source gather.
 *
 * This is intentionally once per submission, never once per native page, and
 * is skipped entirely for the normal direct-only allocation path.
 */
static ULONG_PTR AgxwSubmitDrainCpuWriteBuffersIpi(ULONG_PTR Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeFlushWriteBuffer();
    KeMemoryBarrier();
    return 0u;
}

static NTSTATUS AgxwSubmitPublicationStatus(int Result)
{
    switch (Result) {
    case NTASI_AGX_PUBLICATION_COORDINATOR_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_OWNER:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_PLATFORM:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_TRANSPORT:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL:
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

static int AgxwSubmitPublicationBoundary(
    void *Context, enum ntasi_agx_publication_boundary Boundary,
    uint8_t PipeMask)
{
    PAGXW_SUBMIT_PUBLICATION runtime =
        (PAGXW_SUBMIT_PUBLICATION)Context;
    NTSTATUS status;

    if (runtime == NULL || runtime->Adapter == NULL ||
        runtime->Submit == NULL)
        return -1;
    status = AgxwQueuePublicationBoundaryLocked(
        runtime->Adapter, runtime->Submit, Boundary, PipeMask);
    return NT_SUCCESS(status) ? 0 : -1;
}

static enum ntasi_agx_transport_send_result AgxwSubmitPublicationSend(
    void *Context, uint8_t Endpoint, uint64_t Message)
{
    PAGXW_SUBMIT_PUBLICATION runtime =
        (PAGXW_SUBMIT_PUBLICATION)Context;
    struct ntasi_asc_transport one_attempt;
    struct ntasi_asc_message message;
    int result;

    if (runtime == NULL || runtime->Adapter == NULL ||
        Endpoint != NTASI_AGX_EP_DOORBELL)
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    if (!runtime->Adapter->FirmwareBooted ||
        !runtime->Adapter->InitdataPublished ||
        !runtime->Adapter->RtkitInitialized ||
        !runtime->Adapter->AscCpuStarted ||
        !ntasi_asc_cpu_running(&runtime->Adapter->AscTransport))
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    one_attempt = runtime->Adapter->AscTransport;
    one_attempt.poll_limit = 1u;
    message.endpoint = Endpoint;
    message.payload = Message;
    result = ntasi_asc_send(&one_attempt, &message);
    return ntasi_agx_transport_classify_apple_asc_send_result(result);
}

static NTSTATUS AgxwSubmitPublicationChannels(
    _In_ PAGXW_ADAPTER Adapter, uint32_t Priority, uint8_t PipeMask,
    _Out_writes_(NTASI_AGX_QUEUE_PIPE_COUNT)
        struct ntasi_agx_pipe_channel_live *Channels)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXW_INITDATA_ALLOCATION private_record;
    PAGXW_INITDATA_ALLOCATION shared_record;
    uint32_t pipe;
    int result;

    if (Adapter == NULL || Channels == NULL ||
        Priority >= NTASI_AGX_CHANNEL_PUBLISH_PRIORITY_COUNT ||
        PipeMask == 0u ||
        (PipeMask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0u ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !Adapter->FirmwareBooted)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(
        Channels,
        sizeof(*Channels) * NTASI_AGX_QUEUE_PIPE_COUNT);
    result = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (result != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    private_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    shared_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!private_record->PrimaryMapped || !shared_record->PrimaryMapped ||
        private_record->Backing.CpuAddress == NULL ||
        private_record->Backing.Mdl == NULL ||
        shared_record->Backing.CpuAddress == NULL ||
        private_record->PrimaryDva == 0u ||
        shared_record->PrimaryDva == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        const struct ntasi_agx_initdata_channel_layout_entry *channel;
        uint32_t channel_index;

        if ((PipeMask & (1u << pipe)) == 0u)
            continue;
        channel_index = Priority * NTASI_AGX_QUEUE_PIPE_COUNT + pipe;
        if (channel_index > NTASI_AGX_INITDATA_CHAN_CL3)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        channel = &layout.channels[channel_index];
        if (channel->ring_access !=
                NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
            channel->ring_offset > private_record->Backing.Size ||
            channel->ring_size >
                private_record->Backing.Size - channel->ring_offset ||
            channel->state_offset > shared_record->Backing.Size ||
            channel->state_size >
                shared_record->Backing.Size - channel->state_offset ||
            private_record->PrimaryDva >
                UINT64_MAX - channel->ring_offset ||
            shared_record->PrimaryDva >
                UINT64_MAX - channel->state_offset)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Channels[pipe].channel = channel_index;
        Channels[pipe].ring.data =
            (uint8_t *)private_record->Backing.CpuAddress +
            channel->ring_offset;
        Channels[pipe].ring.size = channel->ring_size;
        Channels[pipe].ring.dva =
            private_record->PrimaryDva + channel->ring_offset;
        Channels[pipe].state.data =
            (uint8_t *)shared_record->Backing.CpuAddress +
            channel->state_offset;
        Channels[pipe].state.size = channel->state_size;
        Channels[pipe].state.dva =
            shared_record->PrimaryDva + channel->state_offset;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitPublicationPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _Inout_ struct agxw_submit_transaction *Transaction,
    UINT OwnerSlot,
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime)
{
    struct ntasi_agx_publication_platform platform;
    uint32_t pipe;
    int result;
    NTSTATUS status;

    if (Adapter == NULL || View == NULL || Transaction == NULL ||
        Runtime == NULL || Transaction->state !=
            AGXW_SUBMIT_TRANSACTION_ARMED)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Runtime, sizeof(*Runtime));
    Runtime->Adapter = Adapter;
    Runtime->Submit = Transaction;
    Runtime->Rings = View->Rings;
    Runtime->Priority = (uint8_t)View->Priority;
    status = AgxwCompletionOwnerLiveLocked(
        Adapter, OwnerSlot, &Transaction->reservation, &Runtime->Owner);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwSubmitPublicationChannels(
        Adapter, View->Priority, Transaction->reservation.pipe_mask,
        Runtime->Channels);
    if (!NT_SUCCESS(status))
        return status;
    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_run_cmdqueue_publication *publication =
            &Runtime->Publications[pipe];

        if ((Transaction->reservation.pipe_mask & (1u << pipe)) == 0u)
            continue;
        publication->token = Transaction->reservation.token;
        publication->queue_id = Transaction->reservation.queue_id;
        publication->queue_generation =
            Transaction->reservation.queue_generation;
        publication->pipe = (uint8_t)pipe;
        publication->priority = (uint8_t)View->Priority;
        publication->cmdqueue_dva = View->Queue.pipes[pipe].queue_info;
        publication->head = Transaction->reservation.end_wptr[pipe];
        publication->event_number =
            Transaction->reservation.event_slot[pipe];
        publication->new_queue =
            (Transaction->reservation.new_pipe_mask & (1u << pipe)) != 0u;
    }
    result = ntasi_agx_publication_coordinator_prepare(
        &ntasi_agx_ver_g14x, &Transaction->shadow, &Runtime->Rings,
        Runtime->Publications, Runtime->Channels, &Runtime->Owner,
        &Runtime->Coordinator, &Runtime->CoordinatorScratch);
    if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return AgxwSubmitPublicationStatus(result);
    Runtime->Prepared = TRUE;
    RtlZeroMemory(&platform, sizeof(platform));
    platform.context = Runtime;
    platform.boundary = AgxwSubmitPublicationBoundary;
    result = ntasi_agx_publication_coordinator_stage(
        &ntasi_agx_ver_g14x, &Transaction->shadow, &Runtime->Rings,
        Runtime->Publications, Runtime->Channels, &Runtime->Owner,
        &platform, &Runtime->Coordinator);
    if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
        if (ntasi_agx_publication_coordinator_abort(
                &Runtime->Owner, &Runtime->Coordinator) ==
            NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            Runtime->Prepared = FALSE;
        return AgxwSubmitPublicationStatus(result);
    }
    Runtime->Staged = TRUE;
    if (Transaction->materialized.render_count != 0u) {
        status = AgxwQueuePublicationBufferCounterLocked(
            Adapter, Transaction, &Runtime->BufferCounterData,
            &Runtime->BufferCounterSize);
        if (!NT_SUCCESS(status))
            return status;
        ntasi_agx_buffer_counter_txn_init(&Runtime->BufferCounter);
        result = ntasi_agx_buffer_counter_stage(
            Runtime->BufferCounterData, Runtime->BufferCounterSize,
            Transaction->materialized.render_count,
            &Runtime->BufferCounter);
        if (result != NTASI_AGX_BUFFER_BACKING_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Runtime->BufferCounterStaged = TRUE;
        status = AgxwQueuePublicationBufferCounterFlushLocked(
            Adapter, Transaction);
        if (!NT_SUCCESS(status))
            return status;
    }
    status = AgxwQueuePublicationThresholdLocked(
        Adapter, Transaction, &Runtime->ThresholdData,
        &Runtime->ThresholdSize);
    if (!NT_SUCCESS(status))
        return status;
    ntasi_agx_notifier_threshold_txn_init(&Runtime->Threshold);
    result = ntasi_agx_notifier_threshold_raise(
        Runtime->ThresholdData, Runtime->ThresholdSize,
        Transaction->materialized.notification_count,
        &Runtime->Threshold);
    if (result != NTASI_AGX_NOTIFIER_THRESHOLD_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Runtime->ThresholdRaised = TRUE;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitPublicationRollbackLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime)
{
    struct ntasi_agx_publication_platform platform;
    int result;

    if (Runtime == NULL || Runtime->Adapter == NULL ||
        Runtime->Submit == NULL || Runtime->Consumed)
        return STATUS_INVALID_PARAMETER;
    if (Runtime->ThresholdRaised) {
        result = ntasi_agx_notifier_threshold_restore(
            Runtime->ThresholdData, Runtime->ThresholdSize,
            &Runtime->Threshold);
        if (result != NTASI_AGX_NOTIFIER_THRESHOLD_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->ThresholdRaised = FALSE;
        KeMemoryBarrier();
    }
    if (Runtime->BufferCounterStaged) {
        result = ntasi_agx_buffer_counter_rollback(
            Runtime->BufferCounterData, Runtime->BufferCounterSize,
            &Runtime->BufferCounter);
        if (result != NTASI_AGX_BUFFER_BACKING_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->BufferCounterStaged = FALSE;
        if (!NT_SUCCESS(AgxwQueuePublicationBufferCounterFlushLocked(
                Runtime->Adapter, Runtime->Submit)))
            return STATUS_DEVICE_HARDWARE_ERROR;
    }
    RtlZeroMemory(&platform, sizeof(platform));
    platform.context = Runtime;
    platform.boundary = AgxwSubmitPublicationBoundary;
    if (Runtime->Staged) {
        result = ntasi_agx_publication_coordinator_rollback(
            &ntasi_agx_ver_g14x, &Runtime->Submit->shadow,
            &Runtime->Rings, Runtime->Publications, Runtime->Channels,
            &Runtime->Owner, &platform, &Runtime->Coordinator);
        if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            return AgxwSubmitPublicationStatus(result);
        Runtime->Staged = FALSE;
    }
    if (Runtime->Prepared) {
        result = ntasi_agx_publication_coordinator_abort(
            &Runtime->Owner, &Runtime->Coordinator);
        if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            return AgxwSubmitPublicationStatus(result);
        Runtime->Prepared = FALSE;
    }
    if (Runtime->TransportPrepared) {
        result = ntasi_agx_transport_abort(
            &Runtime->TransportIdentity, &Runtime->Transport);
        if (result != NTASI_AGX_TRANSPORT_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->TransportPrepared = FALSE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitPublicationTransportOnceLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime,
    _Out_ BOOLEAN *Irreversible,
    _Out_ BOOLEAN *Committed)
{
    struct ntasi_agx_transport_platform platform;
    int result;

    if (Irreversible != NULL)
        *Irreversible = FALSE;
    if (Committed != NULL)
        *Committed = FALSE;
    if (Runtime == NULL || Runtime->Adapter == NULL ||
        Runtime->Submit == NULL || Irreversible == NULL ||
        Committed == NULL ||
        ((!Runtime->Prepared || !Runtime->Staged) && !Runtime->Consumed))
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->TransportPrepared) {
        RtlZeroMemory(
            &Runtime->TransportIdentity,
            sizeof(Runtime->TransportIdentity));
        Runtime->TransportIdentity.token =
            Runtime->Submit->reservation.token;
        Runtime->TransportIdentity.queue_id =
            Runtime->Submit->reservation.queue_id;
        Runtime->TransportIdentity.queue_generation =
            Runtime->Submit->reservation.queue_generation;
        Runtime->TransportIdentity.pipe_mask =
            Runtime->Submit->reservation.pipe_mask;
        Runtime->TransportIdentity.priority = Runtime->Priority;
        result = ntasi_agx_transport_prepare(
            &Runtime->TransportIdentity, &Runtime->Transport);
        if (result != NTASI_AGX_TRANSPORT_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Runtime->TransportPrepared = TRUE;
    }
    RtlZeroMemory(&platform, sizeof(platform));
    platform.context = Runtime;
    platform.send = AgxwSubmitPublicationSend;
    result = ntasi_agx_transport_commit(
        &Runtime->TransportIdentity, &platform, &Runtime->Transport);
    *Irreversible = ntasi_agx_transport_is_irreversible(
        &Runtime->TransportIdentity, &Runtime->Transport) ? TRUE : FALSE;
    if (*Irreversible && Runtime->BufferCounterStaged) {
        if (ntasi_agx_buffer_counter_commit(&Runtime->BufferCounter) !=
            NTASI_AGX_BUFFER_BACKING_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->BufferCounterStaged = FALSE;
        Runtime->BufferCounterCommitted = TRUE;
    }
    if (result == NTASI_AGX_TRANSPORT_OK) {
        *Committed = TRUE;
        return STATUS_SUCCESS;
    }
    if (ntasi_agx_transport_can_rollback(
            &Runtime->TransportIdentity, &Runtime->Transport))
        return STATUS_IO_TIMEOUT;
    if (result == NTASI_AGX_TRANSPORT_ERR_PLATFORM && *Irreversible)
        return STATUS_IO_TIMEOUT;
    return STATUS_DEVICE_HARDWARE_ERROR;
}

static NTSTATUS AgxwSubmitPublicationConsumeLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime)
{
    int result;

    if (Runtime == NULL || Runtime->Submit == NULL ||
        !Runtime->Prepared || !Runtime->Staged ||
        Runtime->Consumed ||
        (Runtime->Submit->materialized.render_count != 0u &&
         !Runtime->BufferCounterCommitted) ||
        !ntasi_agx_transport_is_irreversible(
            &Runtime->TransportIdentity, &Runtime->Transport))
        return STATUS_INVALID_PARAMETER;
    result = ntasi_agx_publication_coordinator_consume_irreversible(
        &Runtime->Owner, &Runtime->TransportIdentity, &Runtime->Transport,
        &Runtime->Coordinator, &Runtime->CoordinatorScratch);
    if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return AgxwSubmitPublicationStatus(result);
    Runtime->Prepared = FALSE;
    Runtime->Staged = FALSE;
    Runtime->Consumed = TRUE;
    return STATUS_SUCCESS;
}

static int AgxwSubmitResolveRetainedPhysical(
    void *Context, uint64_t PhysicalAddress, void *Destination, size_t Size)
{
    PAGXW_SUBMIT_READ_CONTEXT context =
        (PAGXW_SUBMIT_READ_CONTEXT)Context;
    uint64_t cpu_cookie = 0u;

    if (context == NULL || context->Adapter == NULL || Destination == NULL ||
        Size == 0u ||
        (!AgxwResolveUserUatCpuSpanLocked(
             context->Adapter, context->VmId, PhysicalAddress,
             (SIZE_T)Size, &cpu_cookie) &&
         !AgxwResolveGpuReadbackCpuSpanLocked(
             context->Adapter, PhysicalAddress, (SIZE_T)Size,
             &cpu_cookie))) {
        return -1;
    }
    KeMemoryBarrier();
    RtlCopyMemory(Destination, (const void *)(ULONG_PTR)cpu_cookie, Size);
    KeMemoryBarrier();
    return 0;
}

/*
 * Broadcast IPIs on the present path, made optional.
 *
 * Every CDD present issues KeIpiGenericCall to drain CPU write buffers on all
 * ten cores.  At 60Hz that is a continuous stream of all-core rendezvous
 * through the AIC Fast-IPI emulation -- the same per-line mask and IRQL
 * bookkeeping whose races this project has already recorded as bugcheck 0xC8,
 * and the same call an earlier IPI_WATCHDOG (0x1DB) was traced to.
 *
 * Measured 2026-08-17: with the GPU devnode stopped this machine runs
 * indefinitely; with the GPU running and compositing it dies with
 * IRQL_UNEXPECTED_VALUE (0xC8, all parameters zero) in about eighty seconds.
 * The present path is the only thing that broadcasts at that rate.
 *
 * AgxwCddIpiDrain in the devnode's driver key controls it: 1 keeps the
 * historical behaviour, 0 (the default) skips the broadcast.  Skipping can
 * only cost freshness of a source the copy already reads as entirely zero, so
 * nothing observable is traded away while the stability question is open.
 */
static volatile LONG AgxwCddIpiDrainState = 0;

static BOOLEAN AgxwSubmitCddIpiDrainEnabled(PAGXW_ADAPTER Adapter)
{
    LONG cached = InterlockedCompareExchange(&AgxwCddIpiDrainState, 0, 0);

    if (cached == 0) {
        ULONG value = 0;

        cached = (Adapter != NULL &&
                  AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                         L"AgxwCddIpiDrain", &value) &&
                  value != 0u)
                     ? 1
                     : -1;
        (VOID)InterlockedExchange(&AgxwCddIpiDrainState, cached);
    }
    return cached > 0;
}

static int AgxwSubmitReadPhysical(
    void *Context, uint64_t PhysicalAddress, void *Destination, size_t Size)
{
    typedef struct _AGXW_SUBMIT_READ_MDL {
        MDL Mdl;
        PFN_NUMBER Pfn[NTASI_AGX_UAT_PAGE_SIZE / PAGE_SIZE];
    } AGXW_SUBMIT_READ_MDL;
    AGXW_SUBMIT_READ_MDL read_mdl;
    PMDL mdl = &read_mdl.Mdl;
    const uint64_t page_mask = PAGE_SIZE - 1u;
    uint64_t page_base;
    SIZE_T page_offset;
    SIZE_T span;
    ULONG page_count;
    ULONG page;
    PPFN_NUMBER pfns;
    PVOID mapped_address;

    if (AgxwSubmitResolveRetainedPhysical(
            Context, PhysicalAddress, Destination, Size) == 0) {
        return 0;
    }
    /*
     * A SubmitCommandVirtual DMA buffer is a VidMm-owned system-memory
     * allocation.  Its GPU mapping is present in the process UAT, but unlike
     * imported page tables and KMD-owned submission backing it has no durable
     * aperture MDL/CPU alias.  The UAT walk has already authenticated the
     * exact physical span and GPU read permission before this callback is
     * reached.  A physical MmCopyMemory alias bypasses dirty write-back cache
     * lines in the UMD's persistent Lock2 mapping and therefore cannot be an
     * admission oracle on UMA.  Build a bounded cached alias for the already
     * authenticated PFNs instead, matching the CPU view AGX coherently owns.
     *
     * Keep table reads on AgxwSubmitResolveRetainedPhysical below.  Only the
     * translated DMA payload is allowed through this fallback.
     */
    if (Context == NULL || Destination == NULL || Size == 0u ||
        KeGetCurrentIrql() > APC_LEVEL || PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Size >
            AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress) {
        return -1;
    }
    page_offset = (SIZE_T)(PhysicalAddress & page_mask);
    if (Size > SIZE_MAX - page_offset)
        return -1;
    span = page_offset + Size;
    page_count = (ULONG)((span + PAGE_SIZE - 1u) >> PAGE_SHIFT);
    if (page_count == 0u ||
        page_count > NTASI_AGX_UAT_PAGE_SIZE / PAGE_SIZE)
        return -1;
    page_base = PhysicalAddress & ~page_mask;
    RtlZeroMemory(&read_mdl, sizeof(read_mdl));
    MmInitializeMdl(mdl, NULL, (SIZE_T)page_count * PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    if (pfns == NULL)
        return -1;
    for (page = 0u; page < page_count; page++) {
        pfns[page] = (PFN_NUMBER)(
            (page_base + (uint64_t)page * PAGE_SIZE) >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    mapped_address = MmMapLockedPagesSpecifyCache(
        mdl, KernelMode, MmCached, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (mapped_address == NULL)
        return -1;
    KeFlushIoBuffers(mdl, FALSE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(
        Destination,
        (const uint8_t *)mapped_address + page_offset,
        Size);
    KeMemoryBarrier();
    MmUnmapLockedPages(mapped_address, mdl);
    return 0;
}

static int AgxwSubmitRead64(
    void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    PAGXW_SUBMIT_READ_CONTEXT context =
        (PAGXW_SUBMIT_READ_CONTEXT)Context;
    PAGXW_ADAPTER adapter = context != NULL ? context->Adapter : NULL;
    const struct ntasi_agx_resource_range *ttbs;
    uint64_t offset;

    /* TTBS is firmware-reserved DRAM mapped through the validated _CRS
     * aperture. Descendant tables are read only through mapper/table-shadow
     * CPU cookies retained under DeviceLock; arbitrary physical remapping is
     * neither necessary nor safe during a concurrent VidMm lifetime. */
    if (adapter != NULL && Value != NULL &&
        adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS] != NULL) {
        ttbs = &adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS];
        if (ttbs->start != 0u && PhysicalAddress >= ttbs->start) {
            offset = PhysicalAddress - ttbs->start;
            if (offset <= ttbs->length &&
                sizeof(*Value) <= ttbs->length - offset) {
                KeMemoryBarrier();
                RtlCopyMemory(
                    Value,
                    (const uint8_t *)adapter->ApertureBases[
                        NTASI_AGX_RESOURCE_TTBS] + (SIZE_T)offset,
                    sizeof(*Value));
                KeMemoryBarrier();
                return 0;
            }
        }
    }
    return AgxwSubmitResolveRetainedPhysical(
        Context, PhysicalAddress, Value, sizeof(*Value));
}

static NTSTATUS AgxwSubmitDmaStatus(int Result)
{
    switch (Result) {
    case AGXW_DMA_COPY_OK:
        return STATUS_SUCCESS;
    case AGXW_DMA_COPY_ERR_ARGUMENT:
    case AGXW_DMA_COPY_ERR_RANGE:
    case AGXW_DMA_COPY_ERR_HEADER:
        return STATUS_INVALID_PARAMETER;
    case AGXW_DMA_COPY_ERR_PERMISSION:
        return STATUS_ACCESS_DENIED;
    case AGXW_DMA_COPY_ERR_TRANSLATION:
        return STATUS_INVALID_ADDRESS;
    case AGXW_DMA_COPY_ERR_READ:
    default:
        return STATUS_DEVICE_DATA_ERROR;
    }
}

static NTSTATUS AgxwSubmitArgumentsValidate(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    uint64_t total;

    if (Adapter == NULL || Submit == NULL || Submit->hContext == NULL ||
        Submit->pDmaBufferPrivateData == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Submit->NodeOrdinal != AGXW_NODE_3D ||
        Submit->EngineOrdinal != 0u || Submit->Flags.Value != 0u)
        return STATUS_INVALID_PARAMETER;
    if (Submit->DmaBufferSize <= sizeof(struct agxw_dma_header) ||
        Submit->DmaBufferSize >
            AGXW_MAX_CMDBUF_BYTES + sizeof(struct agxw_dma_header) ||
        Submit->DmaBufferVirtualAddress == 0u)
        return STATUS_INVALID_PARAMETER;
    if (Submit->DmaBufferUmdPrivateDataSize <
            sizeof(struct agxw_submit_private) ||
        Submit->DmaBufferUmdPrivateDataSize >
            Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize ||
        Submit->DmaBufferPrivateDataSize <
            Submit->DmaBufferUmdPrivateDataSize ||
        Submit->DmaBufferPrivateDataSize >
            Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize)
        return STATUS_INVALID_PARAMETER;
    total = (uint64_t)Submit->DmaBufferVirtualAddress +
            (uint64_t)Submit->DmaBufferSize;
    if (total < (uint64_t)Submit->DmaBufferVirtualAddress)
        return STATUS_INTEGER_OVERFLOW;
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwSubmitPlanContainsRender(
    const struct ntasi_agx_submit_plan *Plan)
{
    uint32_t index;

    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type ==
            NTASI_KMD_UAPI_CMD_RENDER)
            return TRUE;
    }
    return FALSE;
}

/*
 * DeviceLock-held on entry and return.  Wait before building the immutable
 * submit plan, not after it.  The .243 hardware run proved why: the prior
 * compute retired while the old post-plan wait had DeviceLock dropped, so its
 * Event slot was released but the already-built render plan still contained
 * an index-zero CDM barrier.  Materialization then correctly rejected that
 * stale slot with STATUS_DEVICE_CONFIGURATION_ERROR and DWM stayed black.
 *
 * Give the completion worker a bounded DeviceLock-free window, re-resolve the
 * exact context after every drop, and re-query the queue's prior-event state.
 * Preflight consumes only that final lock-consistent snapshot.  A source
 * still executing at the deadline retains its byte-exact firmware barrier;
 * a retired source never leaves a stale barrier referring to a freed slot.
 */
VOID AgxwSubmitScratchRelease(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    /* Only ever released at teardown, where no submission can be in flight. */
    if (Adapter->SubmitScratchCmdbuf != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchCmdbuf,
                          AGXW_SUBMIT_CMDBUF_TAG);
        Adapter->SubmitScratchCmdbuf = NULL;
    }
    if (Adapter->SubmitScratchPreflight != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchPreflight,
                          AGXW_SUBMIT_PREFLIGHT_TAG);
        Adapter->SubmitScratchPreflight = NULL;
    }
    if (Adapter->SubmitScratchMemoryPlan != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchMemoryPlan,
                          AGXW_SUBMIT_MEMORY_TAG);
        Adapter->SubmitScratchMemoryPlan = NULL;
    }
    if (Adapter->SubmitScratchTransaction != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchTransaction,
                          AGXW_SUBMIT_TRANSACTION_TAG);
        Adapter->SubmitScratchTransaction = NULL;
    }
    if (Adapter->SubmitScratchPublication != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchPublication,
                          AGXW_SUBMIT_PUBLICATION_TAG);
        Adapter->SubmitScratchPublication = NULL;
    }
    if (Adapter->SubmitResolutionScratch != NULL) {
        if (Adapter->SubmitResolutionScratch->owner_storage != NULL) {
            RtlZeroMemory(
                Adapter->SubmitResolutionScratch->owner_storage,
                sizeof(*Adapter->SubmitResolutionScratch->owner_storage));
            ExFreePoolWithTag(
                Adapter->SubmitResolutionScratch->owner_storage,
                AGXW_SUBMIT_OWNER_TAG);
            Adapter->SubmitResolutionScratch->owner_storage = NULL;
        }
        RtlZeroMemory(
            Adapter->SubmitResolutionScratch,
            sizeof(*Adapter->SubmitResolutionScratch));
        ExFreePoolWithTag(
            Adapter->SubmitResolutionScratch,
            AGXW_SUBMIT_RESOLUTION_TAG);
        Adapter->SubmitResolutionScratch = NULL;
    }
    Adapter->SubmitScratchCmdbufBytes = 0u;
    (VOID)InterlockedExchange(&Adapter->SubmitScratchInUse, 0);
}

/* One reusable set of the five per-submission buffers. Allocation failure is
 * not fatal: a NULL member simply leaves every submission on the original pool
 * path. */
VOID AgxwSubmitScratchProvision(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    Adapter->SubmitScratchCmdbufBytes = (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE;
    Adapter->SubmitScratchCmdbuf = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, Adapter->SubmitScratchCmdbufBytes,
        AGXW_SUBMIT_CMDBUF_TAG);
    Adapter->SubmitScratchPreflight = ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(struct agxw_submit_preflight),
        AGXW_SUBMIT_PREFLIGHT_TAG);
    Adapter->SubmitScratchMemoryPlan = ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(struct ntasi_agx_submission_memory_plan),
        AGXW_SUBMIT_MEMORY_TAG);
    Adapter->SubmitScratchTransaction = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(struct agxw_submit_transaction),
        AGXW_SUBMIT_TRANSACTION_TAG);
    Adapter->SubmitScratchPublication = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AGXW_SUBMIT_PUBLICATION),
        AGXW_SUBMIT_PUBLICATION_TAG);
    if (Adapter->SubmitScratchCmdbuf == NULL ||
        Adapter->SubmitScratchPreflight == NULL ||
        Adapter->SubmitScratchMemoryPlan == NULL ||
        Adapter->SubmitScratchTransaction == NULL ||
        Adapter->SubmitScratchPublication == NULL) {
        AgxwSubmitScratchRelease(Adapter);
        return;
    }
    /* Optional optimization storage. Its absence does not withdraw the five
     * established scratch buffers or change submission behavior. */
    Adapter->SubmitResolutionScratch =
        (struct agxw_submit_resolution_scratch *)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(*Adapter->SubmitResolutionScratch),
            AGXW_SUBMIT_RESOLUTION_TAG);
    if (Adapter->SubmitResolutionScratch != NULL) {
        /* Stamps make per-submit reset O(1), but the first epoch still needs
         * a known-empty table. Pool contents are not implicitly zeroed. */
        agxw_submit_resolution_storage_reset(
            &Adapter->SubmitResolutionScratch->resolution);
        /* Ownership reuse is independently optional. A failure here keeps
         * the established VA translation cache fully enabled. Owner slots do
         * not need a bulk reset: publishing a current-stamp VA clears its
         * corresponding owner slot before that slot can be observed. */
        Adapter->SubmitResolutionScratch->owner_storage =
            (struct agxw_submit_owner_storage *)ExAllocatePool2(
                POOL_FLAG_PAGED,
                sizeof(*Adapter->SubmitResolutionScratch->owner_storage),
                AGXW_SUBMIT_OWNER_TAG);
    }
}


/* Every blocking wait in the submit DDI goes through here.
 *
 * SUBMIT_PERF ticks is QPC wall-clock over the whole DDI, so a 1 ms
 * KeDelayExecutionThread is indistinguishable in it from 1 ms of real work.
 * That made "the driver computes too much" and "the driver waits on the
 * previous submit" the same number, and they have completely different fixes.
 * Count the sleeps and their elapsed time separately. */
static VOID AgxwSubmitDelayCounted(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ PLARGE_INTEGER Delay,
    _Inout_ volatile LONG64 *Ticks, _Inout_ volatile LONG64 *Sleeps,
    _In_opt_ PKEVENT Event)
{
    LARGE_INTEGER start;
    BOOLEAN measure = Adapter != NULL &&
                      AgxwDiagnosticsCountersEnabled(Adapter);

    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;
    /* With an event, wake on the completion itself and use Delay only as the
     * upper bound. KeDelayExecutionThread rounds a 1 ms request up to system
     * timer granularity -- measured 8.15 ms -- so a pure sleep here waits on a
     * timer to notice a retirement the firmware doorbell interrupt already
     * delivered. Callers that sleep while HOLDING DeviceLock must pass NULL:
     * the signaller needs that same lock, so waiting on the event there would
     * deadlock rather than merely stall. */
    if (Event != NULL)
        (void)KeWaitForSingleObject(
            Event, Executive, KernelMode, FALSE, Delay);
    else
        (void)KeDelayExecutionThread(KernelMode, FALSE, Delay);
    if (!measure)
        return;
    {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        if (end.QuadPart >= start.QuadPart)
            (void)InterlockedExchangeAdd64(Ticks, end.QuadPart - start.QuadPart);
    }
    (void)InterlockedIncrement64(Sleeps);
}

/* Poisoning completion is how a submit failure becomes a WHOLE-ADAPTER
 * failure: the next mailbox drain sees CompletionPoisoned and answers
 * STATUS_DEVICE_HARDWARE_ERROR, which used to mark the firmware down and turn
 * every CreateAllocation into STATUS_INVALID_PARAMETER (measured 119 refusals
 * and a black desktop from ONE stage-15 backing-prepare failure).  There are
 * sixteen places in this file that set that latch and not one of them recorded
 * which, so POISON_SITE read 0 and the first mover was unknowable.  Record it,
 * first-wins, using site codes above the AGXW_POISON_SITE_* range owned by
 * AppleAgxWddmCompletion.c so the two never collide. */
static VOID AgxwSubmitNotePoison(PAGXW_ADAPTER Adapter, LONG Site)
{
    /* The site is forensics only -- CompletionPoisoned is the flag that
     * actually changes behaviour, and it is set by the caller regardless. */
    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    (void)InterlockedCompareExchange(
        &Adapter->CompletionPoisonSite, Site, 0);
}

/* ---------------------------------------------------------------------------
 * The runtime diagnostics gate
 *
 * Everything below named AgxwSubmitDiagCapture* is per-submission forensics,
 * and it is not free.  A single submission walks the UAT for the CDM stream,
 * the USC exec base, up to twenty render blocks and the compute pipeline/code
 * pages, then copies 124 compute words and roughly 250 render words out of GPU
 * memory -- every array preceded by its own page walk and physical read.  On
 * the DWM/D3D11 hot path that dominates DxgkDdiSubmitCommandVirtual.
 *
 * AgxwDiagnosticsLevel in the devnode driver key (see AGXW_DIAG_LEVEL_* in
 * agxw_contract.h) now selects how much of it runs, snapshotted once at
 * StartDevice and tested here with a plain volatile load. The default is OFF;
 * a full capture must be requested explicitly for one diagnostic boot.
 *
 * NOTHING in this file is unconditional.  AGXW_DIAG_LEVEL_OFF means exactly
 * that: not a walk, not a copy, not a single InterlockedIncrement of a
 * counter.  Level 1 keeps only the stores that are already-in-a-register
 * scalars (entry/failure counts, plan facts, transport status) for a machine
 * that still wants to know submissions are arriving; level 0 gives that up
 * too.  Counters that this driver READS to decide what to do -- SubmitInFlight,
 * SubmissionPublicationInFlight, the poison latches, Started/Stopping,
 * AllocationFallbackInUse -- are control state, not diagnostics, and are
 * deliberately untouched by the gate.
 * ------------------------------------------------------------------------- */

/* Byte spans of the AGXW_ADAPTER ranges owned exclusively by the capture
 * family.  Pinned: a field inserted into any of them that is NOT capture-owned
 * would otherwise be silently stamped "not captured" by the seed below. */
#define AGXW_DIAG_SPAN(First, Limit)                                        \
    ((SIZE_T)(FIELD_OFFSET(AGXW_ADAPTER, Limit) -                           \
              FIELD_OFFSET(AGXW_ADAPTER, First)))

_Static_assert(
    AGXW_DIAG_SPAN(SubmitDiagVmId, SubmitDiagWorkDvaLow) == 108u,
    "plan capture span");
_Static_assert(
    AGXW_DIAG_SPAN(SubmitDiagDmaVmId, SubmitTransportAttempts) == 92u,
    "dma path capture span");
_Static_assert(
    AGXW_DIAG_SPAN(SubmitComputeHelperBinary, SubmitRenderGeneration) == 808u,
    "compute capture span");
_Static_assert(
    AGXW_DIAG_SPAN(SubmitRenderGeneration, SubmitBarrierElisionAttemptCount) ==
        4760u,
    "render capture span");

/* Say "never measured", once.
 *
 * A gated boot must not leave zeroes where a measurement used to be: a zero
 * walk status reads as NTASI_AGX_UAT_OK and a zero captured word reads as an
 * observed zero, and this project has already lost time to exactly that
 * confusion.  Stamp every capture-owned range with AGXW_DIAG_NOT_CAPTURED_BYTE
 * the first time a capture is refused, then never again -- so the cost is one
 * InterlockedCompareExchange per submission, not one memset.
 *
 * DeviceLock is held by every caller. */
static VOID AgxwSubmitDiagSeedNotCapturedLocked(
    _Inout_opt_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    if (InterlockedCompareExchange(
            &Adapter->SubmitDiagNotCapturedSeeded, 1, 0) != 0)
        return;
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitDiagVmId,
        AGXW_DIAG_SPAN(SubmitDiagVmId, SubmitDiagWorkDvaLow),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitDiagDmaVmId,
        AGXW_DIAG_SPAN(SubmitDiagDmaVmId, SubmitTransportAttempts),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitComputeHelperBinary,
        AGXW_DIAG_SPAN(SubmitComputeHelperBinary, SubmitRenderGeneration),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitRenderGeneration,
        AGXW_DIAG_SPAN(SubmitRenderGeneration,
                       SubmitBarrierElisionAttemptCount),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    KeMemoryBarrier();
}

/* May the expensive capture family run?  On the first refusal this also
 * stamps the "not captured" sentinel, so a caller never has to remember to. */
static BOOLEAN AgxwSubmitDiagCaptureAllowed(_Inout_opt_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return FALSE;
    if (AgxwDiagnosticsCaptureEnabled(Adapter))
        return TRUE;
    AgxwSubmitDiagSeedNotCapturedLocked(Adapter);
    return FALSE;
}

static VOID AgxwSubmitDiagStore64(
    _Out_ volatile LONG *Low, _Out_ volatile LONG *High, uint64_t Value)
{
    (void)InterlockedExchange(Low, (LONG)(uint32_t)Value);
    (void)InterlockedExchange(High, (LONG)(uint32_t)(Value >> 32));
}

static LONG AgxwSubmitDiagRecordFullscreenRender(
    _Inout_ PAGXW_ADAPTER Adapter, uint32_t SubmitGeneration,
    uint32_t Width, uint32_t Height, uint64_t TargetDva,
    uint64_t TargetPa, int WalkStatus)
{
    LONG serial;
    struct agxw_fullscreen_render_event *event;

    serial = InterlockedIncrement(&Adapter->FullscreenRenderEventCount);
    if (serial <= 0) {
        (void)InterlockedExchange(&Adapter->FullscreenRenderEventCount, 1);
        serial = 1;
    }
    event = &Adapter->FullscreenRenderEvents[
        ((uint32_t)serial - 1u) % AGXW_SCANOUT_EVENT_RING_COUNT];
    RtlZeroMemory(event, sizeof(*event));
    event->submit_generation = SubmitGeneration;
    event->width = Width;
    event->height = Height;
    event->target_dva_low = (uint32_t)TargetDva;
    event->target_dva_high = (uint32_t)(TargetDva >> 32);
    event->target_pa_low = (uint32_t)TargetPa;
    event->target_pa_high = (uint32_t)(TargetPa >> 32);
    event->walk_status = WalkStatus;
    KeMemoryBarrier();
    (void)InterlockedExchange((volatile LONG *)&event->serial, serial);
    return serial;
}

/* Name the GPU VA that failed a submission-validation UAT walk.  Sticky-first:
 * the earliest rejection explains the cause, and later ones are usually the
 * same range re-declared by the next frame. */
static VOID AgxwSubmitDiagNoteWalkFailure(
    _Inout_opt_ PAGXW_ADAPTER Adapter, uint32_t Site, uint32_t VmId,
    uint64_t GpuVa)
{
    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    if (InterlockedCompareExchange(
            &Adapter->SubmitDiagWalkFailSite, (LONG)Site, 0) != 0)
        return;
    (void)InterlockedExchange(&Adapter->SubmitDiagWalkFailVm, (LONG)VmId);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagWalkFailVaLow,
        &Adapter->SubmitDiagWalkFailVaHigh, GpuVa);
}

static VOID AgxwSubmitDiagDdiEnter(
    _Inout_opt_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    uint64_t context = 0u;
    uint64_t dma_va = 0u;

    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter) ||
        (Submit != NULL && Submit->Flags.Paging))
        return;
    (void)InterlockedIncrement(&Adapter->SubmitDiagDdiEntryCount);
    (void)InterlockedExchange(&Adapter->SubmitDiagDdiStage, 1);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDdiStatus, (LONG)STATUS_PENDING);
    if (Submit != NULL) {
        context = (uint64_t)(ULONG_PTR)Submit->hContext;
        dma_va = (uint64_t)Submit->DmaBufferVirtualAddress;
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFlags, (LONG)Submit->Flags.Value);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiNode, (LONG)Submit->NodeOrdinal);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiEngine, (LONG)Submit->EngineOrdinal);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiDmaSize, (LONG)Submit->DmaBufferSize);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiUmdPrivateSize,
            (LONG)Submit->DmaBufferUmdPrivateDataSize);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiPrivateSize,
            (LONG)Submit->DmaBufferPrivateDataSize);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDdiVaLow,
        &Adapter->SubmitDiagDdiVaHigh, dma_va);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDdiContextLow,
        &Adapter->SubmitDiagDdiContextHigh, context);
}

static VOID AgxwSubmitDiagDdiFinish(
    _Inout_opt_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    uint32_t VmId, uint32_t OwnerPid, uint64_t PlanVa,
    LONG Stage, NTSTATUS Status)
{
    /* A zero entry count means this callback is completing a paging packet;
     * leave the sticky user-submit record untouched.  It is also what a gated
     * DdiEnter leaves behind, so the level test below is belt and braces. */
    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter) ||
        InterlockedCompareExchange(
            &Adapter->SubmitDiagDdiEntryCount, 0, 0) == 0)
        return;
    (void)InterlockedExchange(&Adapter->SubmitDiagDdiStatus, (LONG)Status);
    KeMemoryBarrier();
    (void)InterlockedExchange(&Adapter->SubmitDiagDdiStage, Stage);
    if (NT_SUCCESS(Status)) {
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiLastSuccessEntry,
            InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEntryCount, 0, 0));
        return;
    }
    /* Latch the FIRST failure separately: a submit path that starts failing
     * and never recovers is indistinguishable from a single late failure when
     * only the last one is kept, and the two have opposite diagnoses. */
    if (InterlockedIncrement(&Adapter->SubmitDiagDdiFailureCount) == 1) {
        uint64_t context = Submit != NULL ?
            (uint64_t)(ULONG_PTR)Submit->hContext : 0u;
        uint64_t fence = Submit != NULL ?
            (uint64_t)Submit->SubmissionFenceId : 0u;

        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureStatus, (LONG)Status);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureEntry,
            InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEntryCount, 0, 0));
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailurePid,
            (LONG)(ULONG_PTR)PsGetCurrentProcessId());
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDdiFirstFailureContextLow,
            &Adapter->SubmitDiagDdiFirstFailureContextHigh, context);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDdiFirstFailureFenceLow,
            &Adapter->SubmitDiagDdiFirstFailureFenceHigh, fence);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureVm, (LONG)VmId);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureOwnerPid, (LONG)OwnerPid);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDdiFirstFailurePlanVaLow,
            &Adapter->SubmitDiagDdiFirstFailurePlanVaHigh, PlanVa);
        KeMemoryBarrier();
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureStage, Stage);
    }
}

static VOID AgxwSubmitDiagCaptureDmaPathLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t DmaVa)
{
    struct ntasi_agx_uat_pt_ops ops;
    struct ntasi_agx_uat_path_snapshot snapshot;
    uint64_t ttbr[2] = {0u, 0u};
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    int walk_status;
    int path_status = NTASI_AGX_UAT_ERR_READ;
    uint32_t index;

    if (Adapter == NULL || Source == NULL)
        return;
    /* Wholly expensive: two TTBAT reads, a full path snapshot and a UAT walk,
     * for a record nothing but the diagnostics blob consumes. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    RtlZeroMemory(&ops, sizeof(ops));
    RtlZeroMemory(&snapshot, sizeof(snapshot));
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaVmId, (LONG)Source->vm_id);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaFetchStatus, AGXW_DMA_COPY_ERR_ARGUMENT);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDmaFailureVaLow,
        &Adapter->SubmitDiagDmaFailureVaHigh, DmaVa);

    if (Source->read64(
            Source->context,
            Source->ttbat_physical + ntasi_agx_uat_ttbat_off(
                Source->vm_id, NTASI_AGX_UAT_TTBR0),
            &ttbr[0]) == 0 &&
        Source->read64(
            Source->context,
            Source->ttbat_physical + ntasi_agx_uat_ttbat_off(
                Source->vm_id, NTASI_AGX_UAT_TTBR1),
            &ttbr[1]) == 0) {
        ops.read64 = Source->read64;
        path_status = ntasi_agx_uat_snapshot_path(
            &ntasi_agx_uat_params_g13g14, &ops, Source->context,
            ttbr, DmaVa, &snapshot);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDmaTtbr0Low,
        &Adapter->SubmitDiagDmaTtbr0High, ttbr[0]);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDmaTtbr1Low,
        &Adapter->SubmitDiagDmaTtbr1High, ttbr[1]);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaPathStatus, (LONG)path_status);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaPathCount, (LONG)snapshot.entry_count);
    for (index = 0u; index < 3u; index++) {
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDmaPathPaLow[index],
            &Adapter->SubmitDiagDmaPathPaHigh[index],
            snapshot.entries[index].pa);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDmaPathValueLow[index],
            &Adapter->SubmitDiagDmaPathValueHigh[index],
            snapshot.entries[index].value);
    }

    walk_status = ntasi_agx_uat_walk(
        &ntasi_agx_uat_params_g13g14, Source->read64,
        Source->context, Source->ttbat_physical, Source->vm_id,
        DmaVa, &physical, &leaf);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaWalkStatus, (LONG)walk_status);
}

static VOID AgxwSubmitDiagCapturePlanLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan)
{
    uint32_t index;
    uint32_t pipe_mask = 0u;
    uint64_t cdm_base = 0u;
    uint64_t cdm_end = 0u;
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    uint32_t words[4] = {0u, 0u, 0u, 0u};
    int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    BOOLEAN capture;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL)
        return;
    capture = AgxwDiagnosticsCaptureEnabled(Adapter);
    if (!AgxwDiagnosticsCountersEnabled(Adapter)) {
        AgxwSubmitDiagSeedNotCapturedLocked(Adapter);
        return;
    }
    /* The per-submission RESET half of the transport/publish record.  Its
     * other half (the real status, committed and terminal-fault stores near
     * the end of the DDI) is gated on the same cached level, because reset and
     * record must never be gated apart: SubmitTerminalFaulted would otherwise
     * turn from "this submission faulted" into "some submission faulted, once,
     * at an unknown time". */
    (void)InterlockedExchange(&Adapter->SubmitDiagWorkDvaLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagWorkDvaHigh, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagComputeRingCount, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagTargetStamp, 0);
    (void)InterlockedExchange(&Adapter->SubmitTransportAttempts, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitTransportStatus, (LONG)STATUS_PENDING);
    (void)InterlockedExchange(&Adapter->SubmitTransportCommitted, 0);
    (void)InterlockedExchange(&Adapter->SubmitTransportIrreversible, 0);
    (void)InterlockedExchange(&Adapter->SubmitTerminalFaulted, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitPublishStatus, (LONG)STATUS_PENDING);
    if (!capture) {
        /* Seed BEFORE the free scalars below, so the one-shot stamp can never
         * overwrite a value this call is about to publish. */
        AgxwSubmitDiagSeedNotCapturedLocked(Adapter);
    }
    (void)InterlockedExchange(&Adapter->SubmitDiagPhase, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagVmId, (LONG)View->VmId);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagQueueId, (LONG)View->ContextId);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagHardwareCommandCount,
        (LONG)Plan->hardware_command_count);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagNotificationCount,
        (LONG)Plan->notification_count);
    for (index = 0u; index < 3u; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitDiagCommandCount[index],
            (LONG)Plan->command_count[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagEventCount[index],
            (LONG)Plan->event_count[index]);
        if (Plan->command_count[index] != 0u)
            pipe_mask |= 1u << index;
    }
    (void)InterlockedExchange(
        &Adapter->SubmitDiagPipeMask, (LONG)pipe_mask);
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type ==
            NTASI_KMD_UAPI_CMD_COMPUTE) {
            cdm_base =
                Plan->commands[index].payload.compute.cdm_ctrl_stream_base;
            cdm_end =
                Plan->commands[index].payload.compute.cdm_ctrl_stream_end;
            break;
        }
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagCdmBaseLow,
        &Adapter->SubmitDiagCdmBaseHigh, cdm_base);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagCdmEndLow,
        &Adapter->SubmitDiagCdmEndHigh, cdm_end);
    if (!capture) {
        /* Level 1 stops here.  Everything above was already in a register;
         * everything below walks the UAT, reads physical memory, or clears a
         * multi-word capture array that is now stamped "not captured". */
        (void)InterlockedIncrement(&Adapter->SubmitDiagGeneration);
        (void)InterlockedExchange(&Adapter->SubmitDiagPhase, 1);
        return;
    }
    (void)InterlockedExchange(&Adapter->SubmitDiagCdmPhysicalLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagCdmPhysicalHigh, 0);
    if (cdm_base != 0u) {
        walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            cdm_base, &physical, &leaf);
        if (walk_status == NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagStore64(
                &Adapter->SubmitDiagCdmPhysicalLow,
                &Adapter->SubmitDiagCdmPhysicalHigh, physical);
            (void)agxw_dma_copy_from_gpu(
                Source, cdm_base, words, sizeof(words), NULL);
        }
    }
    (void)InterlockedExchange(
        &Adapter->SubmitDiagCdmWalkStatus, (LONG)walk_status);
    for (index = 0u; index < 4u; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitDiagCdmWord[index], (LONG)words[index]);

    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagUscBaseLow,
        &Adapter->SubmitDiagUscBaseHigh, View->UscExecBase);
    physical = 0u;
    leaf = 0u;
    walk_status = ntasi_agx_uat_walk(
        &ntasi_agx_uat_params_g13g14, Source->read64,
        Source->context, Source->ttbat_physical, Source->vm_id,
        View->UscExecBase, &physical, &leaf);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagUscWalkStatus, (LONG)walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagUscPhysicalLow,
        &Adapter->SubmitDiagUscPhysicalHigh,
        walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperBinary, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperCfg, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeSamplerCount, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperDataLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperDataHigh, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeSamplerHeapLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeSamplerHeapHigh, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeShaderDvaLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeShaderDvaHigh, 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_POINTER_COUNT; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerDvaLow[index], 0);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerDvaHigh[index], 0);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerWalkStatus[index],
            NTASI_AGX_UAT_ERR_ARGUMENT);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerPhysicalLow[index], 0);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerPhysicalHigh[index], 0);
    }
    for (index = 0u; index < AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeWorkHead[index], 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeWorkTail[index], 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_WORK_META_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeWorkMeta[index], 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeMicroHead[index], 0);
    (void)InterlockedIncrement(&Adapter->SubmitDiagGeneration);
    (void)InterlockedExchange(&Adapter->SubmitDiagPhase, 1);
}

static VOID AgxwSubmitDiagCopyWords(
    _Out_writes_(WordCount) volatile LONG *Destination,
    _In_ const struct ntasi_agx_submission_binding *Binding,
    SIZE_T Offset, uint32_t WordCount)
{
    uint32_t index;
    uint64_t byte_count = (uint64_t)WordCount * sizeof(uint32_t);

    if (Destination == NULL || Binding == NULL ||
        Binding->cpu_address == 0u || Offset > Binding->size ||
        byte_count > Binding->size - Offset)
        return;
    for (index = 0u; index < WordCount; index++) {
        uint32_t word;

        RtlCopyMemory(
            &word,
            (const uint8_t *)(uintptr_t)Binding->cpu_address + Offset +
                (SIZE_T)index * sizeof(word),
            sizeof(word));
        (void)InterlockedExchange(&Destination[index], (LONG)word);
    }
}

static uint32_t AgxwSubmitDiagUscShaderOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words);
static uint64_t AgxwSubmitDiagUscTextureBuffer(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words);
static uint64_t AgxwSubmitDiagUscTextureRange(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words,
    _Out_ uint32_t *Count);
static VOID AgxwSubmitDiagCaptureRenderBlock(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint32_t BlockIndex, uint64_t Dva, uint32_t DeclaredWords,
    _Out_writes_opt_(AGXW_RENDER_DIAG_BLOCK_WORDS) uint32_t *CapturedWords);
static VOID AgxwSubmitDiagCaptureShadowCompareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t Dva);

static VOID AgxwSubmitDiagCaptureComputeMaterializedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _In_ const struct agxw_submit_transaction *Transaction)
{
    struct ntasi_agx_submission_binding work;
    struct ntasi_agx_submission_binding micro;
    struct ntasi_agx_submission_binding timestamps;
    struct ntasi_agx_submission_binding preempt;
    struct ntasi_agx_event_slot_addresses event;
    const struct ntasi_agx_submission_binding_set *bindings;
    const struct ntasi_agx_submit_hw_command *command = NULL;
    uint64_t pointer[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    uint64_t shader = 0u;
    uint64_t code_dva = 0u;
    uint64_t code_physical = 0u;
    uint64_t code_leaf = 0u;
    uint32_t pipeline_words[AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    uint32_t code_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t observed_shader_offset = 0u;
    uint32_t code_offset = 0u;
    uint32_t code_nonzero = 0u;
    uint32_t command_index = 0u;
    uint32_t index;
    int pipeline_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int code_walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    int code_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL ||
        Backing == NULL || Transaction == NULL)
        return;
    /* 124 words of compute capture, each array preceded by a page walk and a
     * physical read.  Nothing in the submission path consumes any of it. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            command = &Plan->commands[index];
            command_index = index;
            break;
        }
    }
    if (command == NULL)
        return;
    RtlZeroMemory(pipeline_words, sizeof(pipeline_words));
    RtlZeroMemory(code_words, sizeof(code_words));
    bindings = AgxwQueueSubmitBackingBindingsLocked(Backing);
    if (bindings == NULL ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_WORK, &work) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_MICROSEQ, &micro) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS, &timestamps) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_PREEMPT, &preempt) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_event_slot_query(
            &View->Events, Transaction->reservation.event_slot[2],
            &event) != NTASI_AGX_EVENT_BACKING_OK)
        return;

    /* helper.binary is an optional scratch helper, not the main executable.
     * The CDM stream carries the shader offset in its second word; this is
     * the same source-pinned address derivation used by AppleAgxGpu and the
     * Honeykrisp linked-executable readback. CapturePlan ran first under the
     * same DeviceLock and stored these GPU-read bytes atomically. */
    observed_shader_offset = (uint32_t)InterlockedCompareExchange(
        &Adapter->SubmitDiagCdmWord[1], 0, 0);
    if (observed_shader_offset != 0u &&
        View->UscExecBase <= UINT64_MAX - observed_shader_offset)
        shader = View->UscExecBase + observed_shader_offset;
    (void)InterlockedExchange(
        &Adapter->SubmitComputeHelperBinary,
        (LONG)command->payload.compute.helper.binary);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeHelperCfg,
        (LONG)command->payload.compute.helper.cfg);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeSamplerCount,
        (LONG)command->payload.compute.sampler_count);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeHelperDataLow,
        &Adapter->SubmitComputeHelperDataHigh,
        command->payload.compute.helper.data);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeSamplerHeapLow,
        &Adapter->SubmitComputeSamplerHeapHigh,
        command->payload.compute.sampler_heap);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeShaderDvaLow,
        &Adapter->SubmitComputeShaderDvaHigh, shader);

    pointer[0] = work.dva;
    pointer[1] = micro.dva;
    pointer[2] = View->Queue.notifier;
    pointer[3] = View->Queue.pipes[2].queue_info;
    pointer[4] = Adapter->InitdataAddresses.stats_comp;
    pointer[5] = preempt.dva;
    pointer[6] = timestamps.dva;
    pointer[7] = event.driver_stamp_dva;
    pointer[8] = event.firmware_stamp_dva;
    pointer[9] = shader;
    pointer[10] = command->payload.compute.helper.data;
    pointer[11] = command->payload.compute.sampler_heap;
    for (index = 0u; index < AGXW_COMPUTE_DIAG_POINTER_COUNT; index++) {
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;

        if (pointer[index] != 0u)
            walk_status = ntasi_agx_uat_walk(
                &ntasi_agx_uat_params_g13g14, Source->read64,
                Source->context, Source->ttbat_physical, Source->vm_id,
                pointer[index], &physical, &leaf);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitComputePointerDvaLow[index],
            &Adapter->SubmitComputePointerDvaHigh[index], pointer[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerWalkStatus[index],
            (LONG)walk_status);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitComputePointerPhysicalLow[index],
            &Adapter->SubmitComputePointerPhysicalHigh[index],
            walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    }
    if (shader != 0u) {
        pipeline_copy_status = agxw_dma_copy_from_gpu(
            Source, shader, pipeline_words, sizeof(pipeline_words), NULL);
        if (pipeline_copy_status == AGXW_DMA_COPY_OK)
            code_offset = AgxwSubmitDiagUscShaderOffset(pipeline_words);
    }
    if (code_offset != 0u &&
        View->UscExecBase <= UINT64_MAX - code_offset) {
        code_dva = View->UscExecBase + code_offset;
        code_walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            code_dva, &code_physical, &code_leaf);
        code_copy_status = agxw_dma_copy_from_gpu(
            Source, code_dva, code_words, sizeof(code_words), NULL);
        if (code_copy_status == AGXW_DMA_COPY_OK) {
            for (index = 0u; index < AGXW_COMPUTE_DIAG_CODE_WORDS;
                 index++) {
                if (code_words[index] != 0u)
                    code_nonzero++;
            }
        }
    }
    (void)InterlockedExchange(
        &Adapter->SubmitComputePipelineCopyStatus,
        (LONG)pipeline_copy_status);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_PIPELINE_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputePipelineWord[index],
            (LONG)pipeline_words[index]);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeOffset, (LONG)code_offset);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeCodeDvaLow,
        &Adapter->SubmitComputeCodeDvaHigh, code_dva);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeWalkStatus, (LONG)code_walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeCodePhysicalLow,
        &Adapter->SubmitComputeCodePhysicalHigh,
        code_walk_status == NTASI_AGX_UAT_OK ? code_physical : 0u);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeCopyStatus, (LONG)code_copy_status);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeNonzeroWords, (LONG)code_nonzero);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeCodeWord[index], (LONG)code_words[index]);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeWorkHead, &work, 0u,
        AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeWorkTail, &work,
        NTASI_AGX_G14X_CP_REGISTERS_ADDR,
        AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeWorkMeta, &work,
        NTASI_AGX_G14X_CP_JOB_META,
        AGXW_COMPUTE_DIAG_WORK_META_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeMicroHead, &micro, 0u,
        AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS);
}

static NTSTATUS AgxwSubmitResolvePageLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *Source,
    struct ntasi_agx_uat_walk_cache *FallbackWalkCache,
    uint64_t GpuVa,
    struct agxw_submit_va_resolution *Resolution,
    struct agxw_submit_resolution_token *Token,
    int *WalkStatus, uint64_t *Physical, uint64_t *Leaf);

static NTSTATUS AgxwSubmitDirectClassifyCachedLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    enum agxw_direct_cache_class *CacheClass);

/* DeviceLock is held. Walk the exact queue VM first, then use the translated
 * native leaf as the allocation-shadow identity. This is deliberately not an
 * adapter allocation scan: DWM commonly has dozens of live allocations from
 * several processes, and copying all of them on every submission both moved
 * gigabytes and allowed unrelated GPU output to be copied over CPU pages. */
static NTSTATUS AgxwSubmitApplyShadowRangePolicyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    BOOLEAN SkipUnmapped,
    _Inout_opt_ uint64_t *UnmappedPages,
    _Inout_opt_ struct agxw_submit_shadow_perf *Perf,
    _Inout_opt_ PAGXW_DIRECT_FLUSH_RUN FlushRun)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    struct ntasi_agx_uat_walk_cache walk_cache;
    /* Open run of consecutive shadow pages awaiting one batched copy. */
    AGXW_ALLOCATION *run_owner = NULL;
    SIZE_T run_first = 0u;
    SIZE_T run_pages = 0u;
    uint64_t first;
    uint64_t end;
    uint64_t current;

    /* A 64-KiB VidMm leaf names source UMA directly, but the measured
     * fragmented 4-KiB fallback names an allocation-owned native shadow.
     * Walk only the submitted VM range and refresh/mark a shadow when the
     * resolved physical page belongs to one. STATUS_NOT_FOUND means the page
     * has no representational shadow. The direct-binding registry must then
     * authenticate its allocation and CPU cache class. Handleless or stale
     * leaves fail closed. The adapter-global gather remains disabled. */
    if (Adapter == NULL || Source == NULL || Length == 0u ||
        GpuVa > UINT64_MAX - Length ||
        (SyncMode != AGXW_SUBMIT_INPUT_SYNC_PUBLISH &&
         SyncMode != AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY) ||
        (SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY &&
         Action != AGXW_SUBMIT_SHADOW_SYNC_TO_GPU))
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    first = GpuVa & ~page_mask;
    /* One walk cache for the whole range.
     *
     * Every page in this range resolves through the same TTBAT, L1 and L2
     * entries until it crosses an L3 window, so the uncached walk was paying
     * four physical reads per page to re-derive three constants. Measured on a
     * live desktop: 9,909 pages walked per submit across 135 ranges, so about
     * 39,600 reads where roughly 10,000 will do.
     *
     * This caches the L3 table base only. Every page still reads its own leaf
     * entry, so nothing about the result is inferred, and the cache is
     * keyed by exact context, TTBAT base and L3 window. DeviceLock is held
     * across the whole read-set sync, which is what makes the tables stable
     * for its lifetime. */
    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    for (current = first; current < end;) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS status;
        int walk_status;

        status = AgxwSubmitResolvePageLocked(
            Adapter, Source, &walk_cache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(status))
            return status;

        if (walk_status == NTASI_AGX_UAT_ERR_UNMAPPED && SkipUnmapped) {
            if (UnmappedPages != NULL && *UnmappedPages != UINT64_MAX)
                (*UnmappedPages)++;
            if (Perf != NULL) {
                Perf->pages++;
                Perf->unmapped_pages++;
                AgxwSubmitSignatureAdd(
                    &Perf->backing_signature_a,
                    &Perf->backing_signature_b,
                    current, UINT64_MAX);
            }
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
            if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                return STATUS_INTEGER_OVERFLOW;
            current += NTASI_AGX_UAT_PAGE_SIZE;
            continue;
        }
        if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_SHADOW_SYNC, Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if ((ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_R) == 0u)
            return STATUS_ACCESS_DENIED;
        if (Perf != NULL) {
            Perf->pages++;
            AgxwSubmitSignatureAdd(
                &Perf->backing_signature_a,
                &Perf->backing_signature_b,
                current ^ leaf, physical & ~page_mask);
        }
        /* A complete v5 clean vector already transferred ownership for every
         * CPU-dirty input. Derived plan and executable passes must still prove
         * that a leaf is the exact live direct binding before omitting its
         * second publication. A registry miss is not such proof: shadow leaves
         * are deliberately absent from the direct registry, so they retain the
         * full allocation-shadow lookup and source-to-shadow fallback below.
         * Stale and conflicting direct identities remain hard failures. */
        if (SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY) {
            enum agxw_direct_cache_class cache_class =
                AGXW_DIRECT_CACHE_UNKNOWN;
            enum agxw_submit_direct_probe_result direct_probe;
            enum agxw_submit_input_page_action page_action;

            status = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, current, &resolution, &token,
                &cache_class);
            direct_probe = NT_SUCCESS(status)
                               ? AGXW_SUBMIT_DIRECT_PROBE_MATCH
                               : status == STATUS_NOT_FOUND
                                     ? AGXW_SUBMIT_DIRECT_PROBE_MISSING
                                     : AGXW_SUBMIT_DIRECT_PROBE_INVALID;
            page_action = agxw_submit_derived_page_action(
                SyncMode, direct_probe);
            if (page_action == AGXW_SUBMIT_INPUT_PAGE_VALIDATED) {
                if (run_pages != 0u) {
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, run_owner, run_first, run_pages);
                    run_owner = NULL;
                    run_pages = 0u;
                    if (!NT_SUCCESS(status))
                        return status;
                }
                if (Perf != NULL)
                    Perf->direct_pages++;
                if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                    return STATUS_INTEGER_OVERFLOW;
                current += NTASI_AGX_UAT_PAGE_SIZE;
                continue;
            }
            if (page_action != AGXW_SUBMIT_INPUT_PAGE_SHADOW_FALLBACK)
                return status;
        }
        if (Action == AGXW_SUBMIT_SHADOW_SYNC_TO_GPU) {
            AGXW_ALLOCATION *owner = NULL;
            SIZE_T owner_page = 0u;

            /* Group consecutive pages of one allocation and copy the group
             * through a SINGLE mapping.
             *
             * Page-at-a-time was costing a map and an unmap per 16 KiB, and
             * MmUnmapReservedMapping is a multi-CPU TLB shootdown. Measured
             * on a live desktop, this sync touches ~2,237 shadow pages per
             * submit, so that was ~2,237 shootdowns per submit, each IPI-ing
             * every processor. Runs are flushed as soon as the allocation or
             * the page index stops being consecutive, so nothing is deferred
             * past the point the per-page path would have done it. */
            status = AgxwLookupAllocationShadowPhysicalCachedLocked(
                Adapter, physical, Adapter->SubmitActiveResolutionCache,
                &resolution, &token, &owner, &owner_page);
            if (NT_SUCCESS(status)) {
                if (run_owner == owner &&
                    run_pages != 0u &&
                    owner_page == run_first + run_pages) {
                    run_pages++;
                } else {
                    if (run_pages != 0u) {
                        status = AgxwSyncAllocationShadowRunForGpuLocked(
                            Adapter, run_owner, run_first, run_pages);
                        if (!NT_SUCCESS(status))
                            return status;
                    }
                    run_owner = owner;
                    run_first = owner_page;
                    run_pages = 1u;
                }
                if (Perf != NULL)
                    Perf->shadow_pages++;
                if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                    return STATUS_INTEGER_OVERFLOW;
                current += NTASI_AGX_UAT_PAGE_SIZE;
                continue;
            }
            /* Not a shadow page: close any open run before classifying it. */
            if (run_pages != 0u) {
                NTSTATUS run_status =
                    AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, run_owner, run_first, run_pages);

                run_owner = NULL;
                run_pages = 0u;
                if (!NT_SUCCESS(run_status))
                    return run_status;
            }
        } else {
            status = AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(
                Adapter, physical);
        }
        if (status == STATUS_NOT_FOUND) {
            enum agxw_direct_cache_class cache_class =
                AGXW_DIRECT_CACHE_UNKNOWN;

            if (Perf != NULL)
                Perf->direct_pages++;
            /* A shadow miss proves only that this is a direct leaf. Cache
             * maintenance is legal only after the committed binding registry
             * authenticates process generation, exact VA, physical page and
             * allocation cache class. Unknown and stale identities block the
             * submit. They never fall through to an MmCached PFN alias. */
            status = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, current, &resolution, &token,
                &cache_class);
            if (!NT_SUCCESS(status))
                return status;
            if (Perf != NULL) {
                if (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED)
                    Perf->write_combined_pages++;
                else if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK)
                    Perf->writeback_pages++;
                else
                    return STATUS_INVALID_DEVICE_STATE;
            }
            /* With a staged run the clean is deferred to the end of the walk,
             * which costs one mapping per run instead of one per page.  No GPU
             * work can start in between: DeviceLock is held across the whole
             * read-set sync and the firmware is not kicked until well after
             * it returns. */
            /* Prefer the submit-scoped run when this caller brought none:
             * the plan and attachment passes run inside the same submit as
             * the declared read set, under the same DeviceLock, and cleaning
             * one page at a time there costs a TLB shootdown per page. */
            if (FlushRun == NULL)
                FlushRun = Adapter->SubmitDirectFlushRun;
            if (FlushRun == NULL) {
                /* Every production wrapper owns a run. Refuse a WC page here
                 * because a per-page cached fallback would violate its CPU
                 * mapping class. The WB fallback remains exact. */
                status = cache_class == AGXW_DIRECT_CACHE_WRITEBACK
                             ? AgxwFlushDirectPhysicalForDeviceLocked(
                                   Adapter, physical & ~page_mask,
                                   Action ==
                                       AGXW_SUBMIT_SHADOW_MARK_GPU_DIRTY)
                             : STATUS_INVALID_DEVICE_STATE;
            } else if (cache_class ==
                       AGXW_DIRECT_CACHE_WRITECOMBINED) {
                status = AgxwDirectFlushRunAddWriteCombined(
                    Adapter, FlushRun, physical & ~page_mask);
                if (NT_SUCCESS(status) &&
                    FlushRun->WcCertificateDevice != NULL) {
                    BOOLEAN inserted = FALSE;
                    NTSTATUS certificate_status =
                        AgxwUserUatWcCertificatePublishPageLocked(
                            (PAGXW_DEVICE)
                                FlushRun->WcCertificateDevice,
                            current, physical & ~page_mask,
                            &inserted);

                    if (NT_SUCCESS(certificate_status)) {
                        if (inserted)
                            FlushRun->WcCertificatePublished = TRUE;
                    } else {
                        /* Cache population is optional. This page already
                         * completed the exact UAT, ownership and cache-class
                         * checks, so disable capture and keep that result. */
                        FlushRun->WcCertificatePublishFailed = TRUE;
                        FlushRun->WcCertificateDevice = NULL;
                    }
                }
            } else {
                if (InterlockedCompareExchange(
                        &Adapter->TunableDirectFlushPolicy, 0, 0) != 0) {
                    /* Experiment only, off by default. The page is still
                     * walked, classified and counted; only the clean is
                     * skipped, and only for the whole-device advisory set. */
                    status = STATUS_SUCCESS;
                } else {
                    status = AgxwDirectFlushRunAdd(
                        Adapter, FlushRun, physical & ~page_mask);
                }
            }
        } else if (NT_SUCCESS(status) && Perf != NULL) {
            Perf->shadow_pages++;
        }
        if (!NT_SUCCESS(status))
            return status;
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    /* Flush the run the range ended on. Error paths above return without
     * flushing on purpose: they fail the whole submit, so pages they did not
     * sync are pages no GPU work will read. */
    if (run_pages != 0u) {
        NTSTATUS run_status = AgxwSyncAllocationShadowRunForGpuLocked(
            Adapter, run_owner, run_first, run_pages);

        if (!NT_SUCCESS(run_status))
            return run_status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitApplyInputRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode);

static NTSTATUS AgxwSubmitApplyShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action)
{
    return AgxwSubmitApplyInputRangeLocked(
        Adapter, Source, GpuVa, Length, Action,
        AGXW_SUBMIT_INPUT_SYNC_PUBLISH);
}

static NTSTATUS AgxwSubmitApplyInputRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode)
{
    AGXW_DIRECT_FLUSH_RUN local_flush_run;
    PAGXW_DIRECT_FLUSH_RUN flush_run;
    NTSTATUS status;
    NTSTATUS flush_status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    flush_run = Adapter->SubmitDirectFlushRun;
    if (flush_run != NULL) {
        return AgxwSubmitApplyShadowRangePolicyLocked(
            Adapter, Source, GpuVa, Length, Action,
            SyncMode, FALSE, NULL, NULL, flush_run);
    }
    AgxwDirectFlushRunBeginAccounted(
        Adapter, &local_flush_run,
        Action == AGXW_SUBMIT_SHADOW_MARK_GPU_DIRTY,
        AgxwDirectFlushAccountingNone);
    status = AgxwSubmitApplyShadowRangePolicyLocked(
        Adapter, Source, GpuVa, Length, Action,
        SyncMode, FALSE, NULL, NULL, &local_flush_run);
    /* Finish on failure too. Nothing reaches firmware, but every page already
     * accepted by the synchronization phase keeps its promised publication. */
    flush_status = AgxwDirectFlushRunFinish(
        Adapter, &local_flush_run);
    return NT_SUCCESS(status) ? flush_status : status;
}

/* The complete v5 clean pass already walked, permission-checked and published
 * every page in its vector. A derived range covered by that vector and the
 * same locked VM epoch needs only bounded containment validation. Anything
 * uncovered or stale takes the unchanged exact page path. */
static NTSTATUS AgxwSubmitApplyDerivedInputRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof)
{
    const struct agxw_submit_resolution_cache *cache;

    if (Adapter == NULL || Source == NULL)
        return STATUS_INVALID_PARAMETER;
    cache = Adapter->SubmitActiveResolutionCache;
    if (SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY &&
        Action == AGXW_SUBMIT_SHADOW_SYNC_TO_GPU && cache != NULL &&
        agxw_submit_clean_set_proof_covers(
            CleanSetProof,
            CleanSetProof != NULL ? CleanSetProof->submit : NULL,
            cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id, GpuVa, Length))
        return STATUS_SUCCESS;
    return AgxwSubmitApplyInputRangeLocked(
        Adapter, Source, GpuVa, Length, Action, SyncMode);
}

/* The declared read set is a WHOLE-DEVICE advisory set: the UMD walks its
 * entire BO table and names every live BO, because the KMD needs it to decide
 * which CPU-written shadows to sync.  It is NOT the set of addresses the GPU
 * will fetch -- that comes from the plan, which is validated strictly above.
 *
 * A range in that set whose pages are not mapped in the submitting VM cannot
 * have been read by the GPU, so there is nothing to sync and nothing unsafe
 * about it.  Rejecting the whole submission for one such range is what made
 * SubmitCommandVirtual answer STATUS_CONFLICTING_ADDRESSES and silently drop
 * frames: measured 5 rejections in 37 submits, all naming the USC exec-window
 * base (0x1100000000) -- an address the context contract explicitly documents
 * as "the upper-half register window base, not itself a GPU fetch address".
 *
 * Skip the unmapped page, count it, and carry on with the rest of the range.
 */
static NTSTATUS AgxwSubmitApplyAdvisoryShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    _Inout_opt_ uint64_t *UnmappedPages,
    _Inout_opt_ struct agxw_submit_shadow_perf *Perf,
    _Inout_opt_ PAGXW_DIRECT_FLUSH_RUN FlushRun)
{
    return AgxwSubmitApplyShadowRangePolicyLocked(
        Adapter, Source, GpuVa, Length, Action,
        AGXW_SUBMIT_INPUT_SYNC_PUBLISH, TRUE, UnmappedPages, Perf, FlushRun);
}

/* Shadow-sync a range derived from the USC exec window.
 *
 * View->UscExecBase is 0x1100000000, which the context contract documents as
 * "the upper-half register window base, not itself a GPU fetch address".
 * Offsets from it are frequently mapped, but not always, and a range that is
 * NOT mapped in the submitting VM cannot be fetched by the GPU either -- so
 * there is nothing to sync to it and nothing unsafe about skipping it.  This
 * is the same reasoning that already governs the advisory read set above.
 *
 * Rejecting the submission instead is not a small error.  Measured
 * 2026-08-19 with driver 0.1.575: one submission in 107 walked a USC address
 * while it was unmapped (submit_usc_walk_status = -5 ERR_UNMAPPED, walk site
 * SHADOW_SYNC, vm 3, va 0x11xxxxxxxx), SubmitCommandVirtual returned
 * STATUS_CONFLICTING_ADDRESSES at DDI stage 10, and that stranded the DMA
 * buffer's scheduler fence.  dxgkrnl TDR'd it 2s later, recovery could not
 * halt the firmware (poll_count 100000), FirmwareBooted was cleared, and DWM
 * exited because CreateDevice was then refused -- while every GPU work queue
 * was drained (doneptr == rptr == wptr) and the firmware had posted a normal
 * completion FLAG.  One skipped diagnostic sync took down the desktop.
 *
 * `Skipped` reports the unmapped case.  A caller that intended to READ the
 * range afterwards must stop when it is set: there is nothing mapped to read.
 * Every other failure still propagates unchanged. */
static NTSTATUS AgxwSubmitApplyUscShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ BOOLEAN *Skipped)
{
    NTSTATUS status;

    *Skipped = FALSE;
    status = AgxwSubmitApplyDerivedInputRangeLocked(
        Adapter, Source, GpuVa, Length, Action, SyncMode, CleanSetProof);
    if (status == STATUS_CONFLICTING_ADDRESSES) {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->SubmitDiagAdvisoryUnmappedCount);
        }
        *Skipped = TRUE;
        return STATUS_SUCCESS;
    }
    return status;
}

static NTSTATUS AgxwSubmitApplyOptionalShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof)
{
    if (GpuVa == 0u)
        return STATUS_SUCCESS;
    return AgxwSubmitApplyDerivedInputRangeLocked(
        Adapter, Source, GpuVa, Length, Action, SyncMode, CleanSetProof);
}

static NTSTATUS AgxwSubmitApplyAttachmentSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct ntasi_agx_submit_attachment_set *Set,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    uint32_t CommandIndex, uint32_t SetIndex,
    _Out_ LONG *FailureStage, _Out_ uint64_t *FailureVa)
{
    uint32_t index;

    if (Set == NULL || Set->count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS ||
        FailureStage == NULL || FailureVa == NULL)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Set->count; index++) {
        uint64_t length = (uint64_t)Set->items[index].cache_lines << 7;
        NTSTATUS status;

        if (length == 0u)
            continue;
        *FailureStage = (LONG)(1200u + CommandIndex * 100u +
                               SetIndex * 20u + index);
        *FailureVa = Set->items[index].address;
        status = AgxwSubmitApplyDerivedInputRangeLocked(
            Adapter, Source, Set->items[index].address, length,
            Action, SyncMode, CleanSetProof);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* Validate every GPU input named by this parsed submit. Attachments remain the
 * authoritative complete BO set; the direct command fields below cover
 * control streams and firmware-read tables even if userspace omitted a
 * redundant attachment record. SyncMode publishes v3/v4 inputs. For strict
 * v5, clean-derived bytes use the earlier exact publication proof. Every
 * uncovered byte keeps its mapping, permission and provenance checks. */
static NTSTATUS AgxwSubmitSyncPlanForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ LONG *FailureStage, _Out_ uint64_t *FailureVa)
{
    uint32_t index;

    if (View == NULL || Plan == NULL || FailureStage == NULL ||
        FailureVa == NULL)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        const struct ntasi_agx_submit_hw_command *command =
            &Plan->commands[index];
        uint32_t set_index;

        for (set_index = 0u; set_index < 2u; set_index++) {
            NTSTATUS status = AgxwSubmitApplyAttachmentSetLocked(
                Adapter, Source, &command->attachments[set_index],
                AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                CleanSetProof,
                index, set_index,
                FailureStage, FailureVa);
            if (!NT_SUCCESS(status))
                return status;
        }
        if (command->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            const struct ntasi_kmd_uapi_cmd_compute *compute =
                &command->payload.compute;
            uint64_t stream_length;
            NTSTATUS status;

            if (compute->cdm_ctrl_stream_end <=
                compute->cdm_ctrl_stream_base)
                return STATUS_INVALID_PARAMETER;
            stream_length = compute->cdm_ctrl_stream_end -
                            compute->cdm_ctrl_stream_base;
            *FailureStage = (LONG)(1300u + index * 100u + 1u);
            *FailureVa = compute->cdm_ctrl_stream_base;
            status = AgxwSubmitApplyDerivedInputRangeLocked(
                Adapter, Source, compute->cdm_ctrl_stream_base,
                stream_length, AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                CleanSetProof);
            if (!NT_SUCCESS(status))
                return status;
            *FailureStage = (LONG)(1300u + index * 100u + 2u);
            *FailureVa = compute->sampler_heap;
            status = AgxwSubmitApplyOptionalShadowRangeLocked(
                Adapter, Source, compute->sampler_heap,
                NTASI_AGX_UAT_PAGE_SIZE,
                AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof);
            if (!NT_SUCCESS(status))
                return status;
            *FailureStage = (LONG)(1300u + index * 100u + 3u);
            *FailureVa = compute->helper.data;
            status = AgxwSubmitApplyOptionalShadowRangeLocked(
                Adapter, Source, compute->helper.data,
                NTASI_AGX_UAT_PAGE_SIZE,
                AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof);
            if (!NT_SUCCESS(status))
                return status;
            if (compute->helper.binary != 0u) {
                uint64_t helper;

                if (View->UscExecBase >
                    UINT64_MAX - compute->helper.binary)
                    return STATUS_INTEGER_OVERFLOW;
                BOOLEAN helper_skipped;

                helper = View->UscExecBase + compute->helper.binary;
                *FailureStage = (LONG)(1300u + index * 100u + 4u);
                *FailureVa = helper;
                status = AgxwSubmitApplyUscShadowRangeLocked(
                    Adapter, Source, helper, NTASI_AGX_UAT_PAGE_SIZE,
                    AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                    CleanSetProof,
                    &helper_skipped);
                if (!NT_SUCCESS(status))
                    return status;
            }
        } else if (command->cmd_type == NTASI_KMD_UAPI_CMD_RENDER) {
            const struct ntasi_kmd_uapi_cmd_render *render =
                &command->payload.render;
            const struct {
                uint64_t Address;
                uint64_t Length;
            } ranges[] = {
                { render->vdm_ctrl_stream_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->vertex_helper.data, NTASI_AGX_UAT_PAGE_SIZE },
                { render->fragment_helper.data, NTASI_AGX_UAT_PAGE_SIZE },
                { render->isp_scissor_base,
                  AGXW_SUBMIT_SCISSOR_DESCRIPTOR_SIZE },
                { render->isp_dbias_base,
                  AGXW_SUBMIT_DEPTH_BIAS_DESCRIPTOR_SIZE },
                { render->isp_oclqry_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->depth.base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->depth.comp_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->stencil.base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->stencil.comp_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->sampler_heap, NTASI_AGX_UAT_PAGE_SIZE },
            };
            const uint32_t usc_offsets[] = {
                render->vertex_helper.binary,
                render->fragment_helper.binary,
                render->bg.usc,
                render->eot.usc,
                render->partial_bg.usc,
                render->partial_eot.usc,
            };
            uint32_t address_index;

            for (address_index = 0u;
                 address_index < RTL_NUMBER_OF(ranges);
                 address_index++) {
                NTSTATUS status;

                *FailureStage = (LONG)(1400u + index * 100u +
                                       address_index);
                *FailureVa = ranges[address_index].Address;
                status =
                    AgxwSubmitApplyOptionalShadowRangeLocked(
                        Adapter, Source, ranges[address_index].Address,
                        ranges[address_index].Length,
                        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                        CleanSetProof);
                if (!NT_SUCCESS(status))
                    return status;
            }
            for (address_index = 0u;
                 address_index < RTL_NUMBER_OF(usc_offsets);
                 address_index++) {
                uint64_t usc;
                NTSTATUS status;

                if (usc_offsets[address_index] == 0u)
                    continue;
                if (View->UscExecBase >
                    UINT64_MAX - usc_offsets[address_index])
                    return STATUS_INTEGER_OVERFLOW;
                BOOLEAN usc_skipped;

                usc = View->UscExecBase + usc_offsets[address_index];
                *FailureStage = (LONG)(1500u + index * 100u +
                                       address_index);
                *FailureVa = usc;
                status = AgxwSubmitApplyUscShadowRangeLocked(
                    Adapter, Source, usc, NTASI_AGX_UAT_PAGE_SIZE,
                    AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                    CleanSetProof,
                    &usc_skipped);
                if (!NT_SUCCESS(status))
                    return status;
            }
        } else {
            return STATUS_INVALID_PARAMETER;
        }
    }
    return STATUS_SUCCESS;
}

static VOID AgxwSubmitExecFingerprint(
    _In_reads_(WordCount) const uint32_t *Words, uint32_t WordCount,
    _Out_ uint32_t *NonzeroWords, _Out_ uint32_t *FirstNonzeroWord,
    _Out_ uint32_t *Hash);

static __declspec(noinline) VOID
AgxwSubmitDiagCaptureComputeExecFailureLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    enum agxw_submit_input_sync_mode SyncMode, uint32_t CommandIndex,
    enum agxw_submit_compute_exec_failure_boundary Boundary,
    NTSTATUS FailureStatus, uint64_t CdmCursor, uint64_t CdmEnd,
    uint64_t PipelineVa, uint64_t CodeVa, uint32_t CdmBlockType,
    uint32_t CodeOffset, int CdmCopyStatus, int PipelineCopyStatus,
    int CodeCopyStatus);

/* The main compute executable is indirect: a CDM launch's second word names a
 * USC pipeline, and its USC Shader record names the linked code BO. A legal
 * Honeykrisp stream can start with one or more 4-byte CDM barriers, notably
 * the query-pool helper paths. Locate the first launch instead of treating the
 * byte at stream + 4 as a pipeline unconditionally. */
static NTSTATUS AgxwSubmitSyncComputeExecutablesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ uint64_t *FailureVa)
{
    uint32_t index;

    for (index = 0u; index < Plan->hardware_command_count; index++) {
        const struct ntasi_agx_submit_hw_command *command =
            &Plan->commands[index];
        uint32_t cdm_words[2] = {0u, 0u};
        uint32_t pipeline_words[AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
        uint32_t code_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
        uint64_t cdm_cursor;
        uint64_t cdm_end;
        uint64_t pipeline = 0u;
        uint64_t code = 0u;
        uint32_t cdm_block_type = UINT32_MAX;
        uint32_t code_offset = 0u;
        uint32_t word;
        uint32_t failure_range;
        int cdm_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
        int pipeline_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
        int code_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
        BOOLEAN has_pipeline = FALSE;
        BOOLEAN nonzero = FALSE;
        BOOLEAN skipped = FALSE;
        enum agxw_submit_compute_exec_failure_boundary boundary =
            AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_UNATTRIBUTED;
        NTSTATUS status = STATUS_SUCCESS;

        if (command->cmd_type != NTASI_KMD_UAPI_CMD_COMPUTE)
            continue;
        cdm_cursor = command->payload.compute.cdm_ctrl_stream_base;
        cdm_end = command->payload.compute.cdm_ctrl_stream_end;
        while (cdm_cursor < cdm_end) {
            uint64_t remaining = cdm_end - cdm_cursor;

            if (remaining < sizeof(cdm_words[0])) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_TRUNCATED;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            cdm_copy_status = agxw_dma_copy_from_gpu(
                Source, cdm_cursor, cdm_words,
                sizeof(cdm_words[0]), NULL);
            if (cdm_copy_status != AGXW_DMA_COPY_OK) {
                boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_READ;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            cdm_block_type = cdm_words[0] >> 29;
            if (cdm_block_type == 3u) { /* CDM Barrier */
                cdm_cursor += sizeof(cdm_words[0]);
                continue;
            }
            if (cdm_block_type == 2u || /* CDM Stream Terminate */
                cdm_block_type == 4u || /* CDM Stream Return */
                cdm_block_type == 1u) { /* CDM Stream Link */
                break;
            }
            if (cdm_block_type != 0u) { /* CDM Launch */
                boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_BLOCK_TYPE;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            if (remaining < sizeof(cdm_words)) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_TRUNCATED;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            cdm_copy_status = agxw_dma_copy_from_gpu(
                Source, cdm_cursor, cdm_words, sizeof(cdm_words), NULL);
            if (cdm_copy_status != AGXW_DMA_COPY_OK) {
                boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_READ;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            if (cdm_words[1] == 0u) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_ZERO;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            if (View->UscExecBase > UINT64_MAX - cdm_words[1]) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_OVERFLOW;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            has_pipeline = TRUE;
            break;
        }
        if (!has_pipeline)
            continue;
        pipeline = View->UscExecBase + cdm_words[1];
        status = AgxwSubmitApplyUscShadowRangeLocked(
            Adapter, Source, pipeline, sizeof(pipeline_words),
            AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof,
            &skipped);
        if (!NT_SUCCESS(status)) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_SYNC;
            goto capture_failure;
        }
        if (skipped)
            return STATUS_SUCCESS;
        RtlZeroMemory(pipeline_words, sizeof(pipeline_words));
        pipeline_copy_status = agxw_dma_copy_from_gpu(
            Source, pipeline, pipeline_words, sizeof(pipeline_words), NULL);
        if (pipeline_copy_status != AGXW_DMA_COPY_OK) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_READ;
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto capture_failure;
        }
        code_offset = AgxwSubmitDiagUscShaderOffset(pipeline_words);
        if (code_offset == 0u) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_ZERO;
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto capture_failure;
        }
        if (View->UscExecBase > UINT64_MAX - code_offset) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_OVERFLOW;
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto capture_failure;
        }
        code = View->UscExecBase + code_offset;
        status = AgxwSubmitApplyUscShadowRangeLocked(
            Adapter, Source, code, sizeof(code_words),
            AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof,
            &skipped);
        if (!NT_SUCCESS(status)) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_SYNC;
            goto capture_failure;
        }
        if (skipped)
            return STATUS_SUCCESS;
        RtlZeroMemory(code_words, sizeof(code_words));
        code_copy_status = agxw_dma_copy_from_gpu(
            Source, code, code_words, sizeof(code_words), NULL);
        if (code_copy_status != AGXW_DMA_COPY_OK) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_READ;
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto capture_failure;
        }
        for (word = 0u; word < RTL_NUMBER_OF(code_words); word++) {
            if (code_words[word] != 0u) {
                nonzero = TRUE;
                break;
            }
        }
        if (!nonzero) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_ALL_ZERO;
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto capture_failure;
        }
        continue;

capture_failure:
        failure_range = agxw_submit_compute_exec_failure_range(boundary);
        if (failure_range == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM)
            *FailureVa = cdm_cursor;
        else if (failure_range == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE)
            *FailureVa = pipeline;
        else if (failure_range == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE)
            *FailureVa = code;
        AgxwSubmitDiagCaptureComputeExecFailureLocked(
            Adapter, Source, CleanSetProof, SyncMode, index, boundary,
            status, cdm_cursor, cdm_end, pipeline, code, cdm_block_type,
            code_offset, cdm_copy_status, pipeline_copy_status,
            code_copy_status);
        return status;
    }
    return STATUS_SUCCESS;
}

/* Render BG/EOT programs are indirect twice: the render command names a USC
 * control stream and that stream names a separate executable page.  EOT (and
 * commonly BG) also names a separate PBE/texture descriptor array.  Flushing
 * only the control-stream page leaves late CPU-generated meta-shader bytes in
 * the CPU cache; the measured failure presented valid GPU mappings but 128
 * zero executable bytes and firmware consumed the fragment ring forever.
 *
 * Follow this fixed, bounded graph before publication. Publish mode reduces
 * each range to exact native 16-KiB leaves for cache maintenance or fallback
 * copy. Validate-only mode still parses the graph. Ranges outside the proven
 * v5 clean vector retain their exact leaf and provenance walks. */
static VOID AgxwSubmitExecFingerprint(
    _In_reads_(WordCount) const uint32_t *Words, uint32_t WordCount,
    _Out_ uint32_t *NonzeroWords, _Out_ uint32_t *FirstNonzeroWord,
    _Out_ uint32_t *Hash)
{
    const uint8_t *bytes = (const uint8_t *)Words;
    uint32_t nonzero = 0u;
    uint32_t first = UINT32_MAX;
    uint32_t hash = UINT32_C(2166136261);
    uint32_t index;

    for (index = 0u; index < WordCount; index++) {
        if (Words[index] != 0u) {
            nonzero++;
            if (first == UINT32_MAX)
                first = index;
        }
    }
    for (index = 0u; index < WordCount * sizeof(uint32_t); index++) {
        hash ^= bytes[index];
        hash *= UINT32_C(16777619);
    }
    *NonzeroWords = nonzero;
    *FirstNonzeroWord = first;
    *Hash = hash;
}

/* Record the first exact stage-1003 return without changing it.  Every
 * boundary gets a bounded reread and current provenance for its three-link
 * CDM -> USC pipeline -> code chain.  The all-zero code boundary alone forces
 * one exact publish/reread, matching v141.  SubmitDirectFlushRun has already
 * been finished and detached before this parser runs, so the PUBLISH call
 * creates and finishes its own local WC run before the post-copy. */
static __declspec(noinline) VOID
AgxwSubmitDiagCaptureComputeExecFailureLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    enum agxw_submit_input_sync_mode SyncMode, uint32_t CommandIndex,
    enum agxw_submit_compute_exec_failure_boundary Boundary,
    NTSTATUS FailureStatus, uint64_t CdmCursor, uint64_t CdmEnd,
    uint64_t PipelineVa, uint64_t CodeVa, uint32_t CdmBlockType,
    uint32_t CodeOffset, int CdmCopyStatus, int PipelineCopyStatus,
    int CodeCopyStatus)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    const uint64_t range_va[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT] = {
        CdmCursor, PipelineVa, CodeVa};
    const uint64_t range_length[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT] = {
        sizeof(uint32_t) * 2u,
        AGXW_COMPUTE_DIAG_PIPELINE_WORDS * sizeof(uint32_t),
        AGXW_COMPUTE_DIAG_CODE_WORDS * sizeof(uint32_t)};
    struct agxw_submit_exec_failure_evidence evidence = {0};
    struct ntasi_agx_uat_walk_cache walk_cache;
    struct agxw_submit_resolution_cache *cache;
    PAGXW_DEVICE device = NULL;
    uint32_t cdm_words[2];
    uint32_t pipeline_words[AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    uint32_t code_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t source_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t shadow_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t post_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint64_t range_physical[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint64_t range_leaf[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    int range_walk[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    NTSTATUS range_shadow[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    NTSTATUS range_direct[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    enum agxw_direct_cache_class range_cache[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint32_t range_clean[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint64_t shadow_source_physical = 0u;
    uint64_t direct_generation = 0u;
    uint32_t source_nonzero = 0u;
    uint32_t shadow_nonzero = 0u;
    uint32_t post_nonzero = 0u;
    uint32_t ignored_first = UINT32_MAX;
    uint32_t post_first = UINT32_MAX;
    uint32_t source_hash = 0u;
    uint32_t shadow_hash = 0u;
    uint32_t post_hash = 0u;
    uint32_t zero_attribution = AGXW_SUBMIT_EXEC_BOUNDARY_UNATTRIBUTED;
    uint32_t index;
    int cdm_snapshot_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int pipeline_snapshot_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int code_snapshot_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int post_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    NTSTATUS shadow_capture_status = STATUS_INVALID_PARAMETER;
    NTSTATUS republish_status = STATUS_NOT_SUPPORTED;
    BOOLEAN skipped = FALSE;

    if (Adapter == NULL || Source == NULL ||
        !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    if (InterlockedCompareExchange(
            &Adapter->SubmitComputeExecFailureCount, 0, 0) != 0) {
        (void)InterlockedIncrement(&Adapter->SubmitComputeExecFailureCount);
        return;
    }

    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    RtlZeroMemory(cdm_words, sizeof(cdm_words));
    RtlZeroMemory(pipeline_words, sizeof(pipeline_words));
    RtlZeroMemory(code_words, sizeof(code_words));
    RtlZeroMemory(source_words, sizeof(source_words));
    RtlZeroMemory(shadow_words, sizeof(shadow_words));
    RtlZeroMemory(post_words, sizeof(post_words));
    for (index = 0u; index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT;
         index++) {
        range_physical[index] = 0u;
        range_leaf[index] = 0u;
        range_walk[index] = NTASI_AGX_UAT_ERR_ARGUMENT;
        range_shadow[index] = STATUS_INVALID_PARAMETER;
        range_direct[index] = STATUS_NOT_FOUND;
        range_cache[index] = AGXW_DIRECT_CACHE_UNKNOWN;
        range_clean[index] = 0u;
    }

    if (CdmCursor < CdmEnd && CdmEnd - CdmCursor >= sizeof(uint32_t)) {
        SIZE_T cdm_bytes = CdmEnd - CdmCursor >= sizeof(cdm_words)
                               ? sizeof(cdm_words)
                               : sizeof(uint32_t);

        cdm_snapshot_status = agxw_dma_copy_from_gpu(
            Source, CdmCursor, cdm_words, cdm_bytes, NULL);
    }
    if (PipelineVa != 0u)
        pipeline_snapshot_status = agxw_dma_copy_from_gpu(
            Source, PipelineVa, pipeline_words, sizeof(pipeline_words),
            NULL);
    if (CodeVa != 0u)
        code_snapshot_status = agxw_dma_copy_from_gpu(
            Source, CodeVa, code_words, sizeof(code_words), NULL);

    cache = Adapter->SubmitActiveResolutionCache;
    for (index = 0u; index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT;
         index++) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        AGXW_ALLOCATION *shadow_owner = NULL;
        SIZE_T shadow_page = 0u;
        uint64_t physical = 0u;
        NTSTATUS resolve_status;

        if (range_va[index] == 0u)
            continue;
        range_clean[index] =
            cache != NULL && agxw_submit_clean_set_proof_covers(
                CleanSetProof,
                CleanSetProof != NULL ? CleanSetProof->submit : NULL,
                cache->vm_identity, cache->mapping_generation,
                Source->ttbat_physical, Source->vm_id,
                range_va[index], range_length[index]);
        resolve_status = AgxwSubmitResolvePageLocked(
            Adapter, Source, &walk_cache, range_va[index] & ~page_mask,
            &resolution, &token, &range_walk[index], &physical,
            &range_leaf[index]);
        if (!NT_SUCCESS(resolve_status) ||
            range_walk[index] != NTASI_AGX_UAT_OK)
            continue;
        range_physical[index] = physical + (range_va[index] & page_mask);
        range_shadow[index] =
            AgxwLookupAllocationShadowPhysicalCachedLocked(
                Adapter, physical, cache, &resolution, &token,
                &shadow_owner, &shadow_page);
        if (NT_SUCCESS(range_shadow[index]) &&
            index == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE) {
            shadow_capture_status =
                AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
                    Adapter, range_physical[index], source_words,
                    shadow_words, sizeof(source_words),
                    &shadow_source_physical);
        } else if (range_shadow[index] == STATUS_NOT_FOUND) {
            range_direct[index] = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, range_va[index] & ~page_mask,
                &resolution, &token, &range_cache[index]);
        }
        AGXW_UNUSED(shadow_owner);
        AGXW_UNUSED(shadow_page);
    }

    AgxwSubmitExecFingerprint(
        source_words, RTL_NUMBER_OF(source_words), &source_nonzero,
        &ignored_first, &source_hash);
    AgxwSubmitExecFingerprint(
        shadow_words, RTL_NUMBER_OF(shadow_words), &shadow_nonzero,
        &ignored_first, &shadow_hash);

    if (agxw_submit_compute_exec_failure_republishes(Boundary)) {
        republish_status = AgxwSubmitApplyUscShadowRangeLocked(
            Adapter, Source, CodeVa, sizeof(post_words),
            AGXW_SUBMIT_SHADOW_SYNC_TO_GPU,
            AGXW_SUBMIT_INPUT_SYNC_PUBLISH, NULL, &skipped);
        if (NT_SUCCESS(republish_status) && skipped)
            republish_status = STATUS_CONFLICTING_ADDRESSES;
        post_copy_status = agxw_dma_copy_from_gpu(
            Source, CodeVa, post_words, sizeof(post_words), NULL);
        AgxwSubmitExecFingerprint(
            post_words, RTL_NUMBER_OF(post_words), &post_nonzero,
            &post_first, &post_hash);

        evidence.mapping_live =
            range_walk[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM] ==
                NTASI_AGX_UAT_OK &&
            range_walk[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE] ==
                NTASI_AGX_UAT_OK &&
            range_walk[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE] ==
                NTASI_AGX_UAT_OK;
        evidence.shadow_owner =
            NT_SUCCESS(range_shadow[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE])
                ? 1u : 0u;
        evidence.owner_valid =
            evidence.shadow_owner != 0u ||
            NT_SUCCESS(range_direct[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE]);
        evidence.clean_code_covered =
            range_clean[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE] != 0u;
        evidence.source_nonzero = source_nonzero != 0u;
        evidence.shadow_nonzero = shadow_nonzero != 0u;
        evidence.republish_succeeded =
            NT_SUCCESS(republish_status) ? 1u : 0u;
        evidence.post_nonzero =
            post_copy_status == AGXW_DMA_COPY_OK && post_nonzero != 0u;
        evidence.validate_only =
            SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY ? 1u : 0u;
        if (evidence.shadow_owner == 0u ||
            NT_SUCCESS(shadow_capture_status))
            zero_attribution =
                agxw_submit_exec_failure_classify(&evidence);
    }

    if (Source->vm_id != 0u && Source->vm_id < AGXW_VM_CONTEXT_COUNT)
        device = Adapter->UserDevices[Source->vm_id];
    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC &&
        device->Adapter == Adapter && device->KmdProcess != NULL) {
        direct_generation = AgxwDirectBindingMutationGenerationLocked(
            Adapter, device->KmdProcess);
    }

#define AGXW_STORE_COMPUTE_EXEC32(Field, Value) \
    (void)InterlockedExchange(&Adapter->Field, (LONG)(Value))
#define AGXW_STORE_COMPUTE_EXEC64(Field, Value) \
    (void)InterlockedExchange64(&Adapter->Field, (LONG64)(Value))
    AGXW_STORE_COMPUTE_EXEC32(SubmitComputeExecFailureBoundary, Boundary);
    AGXW_STORE_COMPUTE_EXEC32(SubmitComputeExecFailureStatus, FailureStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCommandIndex, CommandIndex);
    AGXW_STORE_COMPUTE_EXEC32(SubmitComputeExecFailureSyncMode, SyncMode);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCdmBlockType, CdmBlockType);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCodeOffset, CodeOffset);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureZeroAttribution, zero_attribution);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCdmCopyStatus, CdmCopyStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePipelineCopyStatus, PipelineCopyStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCodeCopyStatus, CodeCopyStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCdmSnapshotStatus, cdm_snapshot_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePipelineSnapshotStatus,
        pipeline_snapshot_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCodeSnapshotStatus, code_snapshot_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureShadowCaptureStatus,
        shadow_capture_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureRepublishStatus, republish_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostCopyStatus, post_copy_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureSourceNonzeroWords, source_nonzero);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureShadowNonzeroWords, shadow_nonzero);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostNonzeroWords, post_nonzero);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureSourceHash, source_hash);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureShadowHash, shadow_hash);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostHash, post_hash);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostFirstNonzeroWord, post_first);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureCdmCursor, CdmCursor);
    AGXW_STORE_COMPUTE_EXEC64(SubmitComputeExecFailureCdmEnd, CdmEnd);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureShadowSourcePhysical,
        shadow_source_physical);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureMappingGeneration,
        cache != NULL ? cache->mapping_generation : 0u);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureDirectBindingGeneration,
        direct_generation);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailurePfnConflictGeneration,
        AgxwDirectBindingPfnConflictGenerationLocked(Adapter));
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureShadowGeneration,
        Adapter->AllocationShadowLookupGeneration);
    for (index = 0u; index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT;
         index++) {
        AGXW_STORE_COMPUTE_EXEC64(
            SubmitComputeExecFailureRangeVa[index], range_va[index]);
        AGXW_STORE_COMPUTE_EXEC64(
            SubmitComputeExecFailureRangePhysical[index],
            range_physical[index]);
        AGXW_STORE_COMPUTE_EXEC64(
            SubmitComputeExecFailureRangeLeaf[index], range_leaf[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeWalkStatus[index],
            range_walk[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeShadowStatus[index],
            range_shadow[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeDirectStatus[index],
            range_direct[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeCacheClass[index],
            range_cache[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeCleanCovered[index],
            range_clean[index]);
    }
    for (index = 0u; index < RTL_NUMBER_OF(cdm_words); index++)
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureCdmWords[index], cdm_words[index]);
    for (index = 0u; index < RTL_NUMBER_OF(pipeline_words); index++)
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailurePipelineWords[index],
            pipeline_words[index]);
    for (index = 0u; index < RTL_NUMBER_OF(code_words); index++) {
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureCodeWords[index], code_words[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailurePostWords[index], post_words[index]);
    }
#undef AGXW_STORE_COMPUTE_EXEC64
#undef AGXW_STORE_COMPUTE_EXEC32
    KeMemoryBarrier();
    (void)InterlockedExchange(&Adapter->SubmitComputeExecFailureCount, 1);
}

/* Preserve the original all-zero rejection, but use that rare path to answer
 * the question the rolling render capture cannot: did the exact live backing
 * become nonzero after one forced publication under the same DeviceLock and VM
 * generation?  A nonzero reread proves publication; a zero reread with a live
 * owner leaves the producer-versus-plan question open instead of guessing. */
static VOID AgxwSubmitDiagCaptureExecFailureLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    enum agxw_submit_input_sync_mode SyncMode,
    uint32_t CommandIndex, uint32_t PipelineIndex,
    uint64_t PipelineVa, uint64_t CodeVa)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    struct agxw_submit_exec_failure_evidence evidence = {0};
    struct agxw_submit_va_resolution pipeline_resolution;
    struct agxw_submit_va_resolution code_resolution;
    struct agxw_submit_resolution_token pipeline_token;
    struct agxw_submit_resolution_token code_token;
    struct ntasi_agx_uat_walk_cache walk_cache;
    struct agxw_submit_resolution_cache *cache;
    AGXW_ALLOCATION *shadow_owner = NULL;
    SIZE_T shadow_page = 0u;
    PAGXW_DEVICE device = NULL;
    enum agxw_direct_cache_class cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    uint32_t source_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t shadow_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t post_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t source_nonzero = 0u;
    uint32_t shadow_nonzero = 0u;
    uint32_t post_nonzero = 0u;
    uint32_t ignored_first = UINT32_MAX;
    uint32_t post_first = UINT32_MAX;
    uint32_t source_hash = 0u;
    uint32_t shadow_hash = 0u;
    uint32_t post_hash = 0u;
    uint64_t pipeline_physical = 0u;
    uint64_t pipeline_leaf = 0u;
    uint64_t code_physical = 0u;
    uint64_t code_leaf = 0u;
    uint64_t shadow_source_physical = 0u;
    uint64_t direct_generation = 0u;
    int pipeline_walk = NTASI_AGX_UAT_ERR_ARGUMENT;
    int code_walk = NTASI_AGX_UAT_ERR_ARGUMENT;
    int post_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    NTSTATUS pipeline_status;
    NTSTATUS code_status;
    NTSTATUS shadow_status = STATUS_INVALID_PARAMETER;
    NTSTATUS direct_status = STATUS_NOT_FOUND;
    NTSTATUS republish_status;
    BOOLEAN skipped = FALSE;

    if (Adapter == NULL || Source == NULL ||
        !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    /* DeviceLock serializes writers. Keep Count zero until the first record is
     * complete so a concurrent diagnostics read sees either absent or whole. */
    if (InterlockedCompareExchange(
            &Adapter->SubmitExecFailureCount, 0, 0) != 0) {
        (void)InterlockedIncrement(&Adapter->SubmitExecFailureCount);
        return;
    }

    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    RtlZeroMemory(source_words, sizeof(source_words));
    RtlZeroMemory(shadow_words, sizeof(shadow_words));
    RtlZeroMemory(post_words, sizeof(post_words));
    pipeline_status = AgxwSubmitResolvePageLocked(
        Adapter, Source, &walk_cache, PipelineVa & ~page_mask,
        &pipeline_resolution, &pipeline_token, &pipeline_walk,
        &pipeline_physical, &pipeline_leaf);
    code_status = AgxwSubmitResolvePageLocked(
        Adapter, Source, &walk_cache, CodeVa & ~page_mask,
        &code_resolution, &code_token, &code_walk,
        &code_physical, &code_leaf);
    if (NT_SUCCESS(code_status) && code_walk == NTASI_AGX_UAT_OK) {
        shadow_status = AgxwLookupAllocationShadowPhysicalCachedLocked(
            Adapter, code_physical, Adapter->SubmitActiveResolutionCache,
            &code_resolution, &code_token, &shadow_owner, &shadow_page);
        if (NT_SUCCESS(shadow_status)) {
            shadow_status =
                AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
                    Adapter,
                    code_physical + (CodeVa & page_mask),
                    source_words, shadow_words, sizeof(source_words),
                    &shadow_source_physical);
        } else if (shadow_status == STATUS_NOT_FOUND) {
            direct_status = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, CodeVa & ~page_mask,
                &code_resolution, &code_token, &cache_class);
        }
    }

    AgxwSubmitExecFingerprint(
        source_words, RTL_NUMBER_OF(source_words), &source_nonzero,
        &ignored_first, &source_hash);
    AgxwSubmitExecFingerprint(
        shadow_words, RTL_NUMBER_OF(shadow_words), &shadow_nonzero,
        &ignored_first, &shadow_hash);

    republish_status = AgxwSubmitApplyUscShadowRangeLocked(
        Adapter, Source, CodeVa, sizeof(post_words),
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
        NULL, &skipped);
    if (NT_SUCCESS(republish_status) && skipped)
        republish_status = STATUS_CONFLICTING_ADDRESSES;
    post_copy_status = agxw_dma_copy_from_gpu(
        Source, CodeVa, post_words, sizeof(post_words), NULL);
    AgxwSubmitExecFingerprint(
        post_words, RTL_NUMBER_OF(post_words), &post_nonzero,
        &post_first, &post_hash);

    cache = Adapter->SubmitActiveResolutionCache;
    if (Source->vm_id != 0u && Source->vm_id < AGXW_VM_CONTEXT_COUNT)
        device = Adapter->UserDevices[Source->vm_id];
    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC &&
        device->Adapter == Adapter && device->KmdProcess != NULL) {
        direct_generation = AgxwDirectBindingMutationGenerationLocked(
            Adapter, device->KmdProcess);
    }
    evidence.mapping_live =
        NT_SUCCESS(pipeline_status) && NT_SUCCESS(code_status) &&
        pipeline_walk == NTASI_AGX_UAT_OK && code_walk == NTASI_AGX_UAT_OK;
    evidence.shadow_owner = NT_SUCCESS(shadow_status) ? 1u : 0u;
    evidence.owner_valid =
        evidence.shadow_owner != 0u || NT_SUCCESS(direct_status);
    evidence.clean_code_covered =
        cache != NULL &&
        agxw_submit_clean_set_proof_covers(
            CleanSetProof,
            CleanSetProof != NULL ? CleanSetProof->submit : NULL,
            cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id,
            CodeVa, sizeof(post_words));
    evidence.source_nonzero = source_nonzero != 0u;
    evidence.shadow_nonzero = shadow_nonzero != 0u;
    evidence.republish_succeeded = NT_SUCCESS(republish_status) ? 1u : 0u;
    evidence.post_nonzero =
        post_copy_status == AGXW_DMA_COPY_OK && post_nonzero != 0u;
    evidence.validate_only =
        SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY ? 1u : 0u;

#define AGXW_STORE_EXEC32(Field, Value) \
    (void)InterlockedExchange(&Adapter->Field, (LONG)(Value))
#define AGXW_STORE_EXEC64(Field, Value) \
    (void)InterlockedExchange64(&Adapter->Field, (LONG64)(Value))
    AGXW_STORE_EXEC32(
        SubmitExecFailureBoundary,
        agxw_submit_exec_failure_classify(&evidence));
    AGXW_STORE_EXEC32(SubmitExecFailureCommandIndex, CommandIndex);
    AGXW_STORE_EXEC32(SubmitExecFailurePipelineIndex, PipelineIndex);
    AGXW_STORE_EXEC32(SubmitExecFailureSyncMode, SyncMode);
    AGXW_STORE_EXEC32(
        SubmitExecFailureCleanPipelineCovered,
        cache != NULL && agxw_submit_clean_set_proof_covers(
            CleanSetProof,
            CleanSetProof != NULL ? CleanSetProof->submit : NULL,
            cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id,
            PipelineVa, AGXW_RENDER_DIAG_BLOCK_WORDS * sizeof(uint32_t)));
    AGXW_STORE_EXEC32(
        SubmitExecFailureCleanCodeCovered, evidence.clean_code_covered);
    AGXW_STORE_EXEC32(SubmitExecFailurePipelineWalkStatus, pipeline_walk);
    AGXW_STORE_EXEC32(SubmitExecFailureCodeWalkStatus, code_walk);
    AGXW_STORE_EXEC32(SubmitExecFailureRepublishStatus, republish_status);
    AGXW_STORE_EXEC32(SubmitExecFailurePostCopyStatus, post_copy_status);
    AGXW_STORE_EXEC32(SubmitExecFailureShadowStatus, shadow_status);
    AGXW_STORE_EXEC32(SubmitExecFailureDirectStatus, direct_status);
    AGXW_STORE_EXEC32(SubmitExecFailureDirectCacheClass, cache_class);
    AGXW_STORE_EXEC32(SubmitExecFailureSourceNonzeroWords, source_nonzero);
    AGXW_STORE_EXEC32(SubmitExecFailureShadowNonzeroWords, shadow_nonzero);
    AGXW_STORE_EXEC32(SubmitExecFailurePostNonzeroWords, post_nonzero);
    AGXW_STORE_EXEC32(SubmitExecFailurePostFirstNonzeroWord, post_first);
    AGXW_STORE_EXEC32(SubmitExecFailurePostHash, post_hash);
    AGXW_STORE_EXEC32(SubmitExecFailureSourceHash, source_hash);
    AGXW_STORE_EXEC32(SubmitExecFailureShadowHash, shadow_hash);
    AGXW_STORE_EXEC64(SubmitExecFailurePipelineVa, PipelineVa);
    AGXW_STORE_EXEC64(SubmitExecFailureCodeVa, CodeVa);
    AGXW_STORE_EXEC64(
        SubmitExecFailurePipelinePhysical,
        pipeline_walk == NTASI_AGX_UAT_OK
            ? pipeline_physical + (PipelineVa & page_mask) : 0u);
    AGXW_STORE_EXEC64(SubmitExecFailurePipelineLeaf, pipeline_leaf);
    AGXW_STORE_EXEC64(
        SubmitExecFailureCodePhysical,
        code_walk == NTASI_AGX_UAT_OK
            ? code_physical + (CodeVa & page_mask) : 0u);
    AGXW_STORE_EXEC64(SubmitExecFailureCodeLeaf, code_leaf);
    AGXW_STORE_EXEC64(
        SubmitExecFailureShadowSourcePhysical, shadow_source_physical);
    AGXW_STORE_EXEC64(
        SubmitExecFailureMappingGeneration,
        cache != NULL ? cache->mapping_generation : 0u);
    AGXW_STORE_EXEC64(
        SubmitExecFailureDirectBindingGeneration, direct_generation);
    AGXW_STORE_EXEC64(
        SubmitExecFailurePfnConflictGeneration,
        AgxwDirectBindingPfnConflictGenerationLocked(Adapter));
    AGXW_STORE_EXEC64(
        SubmitExecFailureShadowGeneration,
        Adapter->AllocationShadowLookupGeneration);
#undef AGXW_STORE_EXEC64
#undef AGXW_STORE_EXEC32
    KeMemoryBarrier();
    (void)InterlockedExchange(&Adapter->SubmitExecFailureCount, 1);
}

static NTSTATUS AgxwSubmitSyncOneRenderMetaPipelineLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    uint32_t RawPipelineOffset, uint32_t CommandIndex,
    uint32_t PipelineIndex,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ uint32_t *FailureReason, _Out_ uint64_t *FailureVa)
{
    uint32_t pipeline_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t code_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t pipeline_offset = RawPipelineOffset & ~UINT32_C(7);
    uint32_t code_offset;
    uint32_t descriptor_count = 0u;
    uint64_t pipeline;
    uint64_t code;
    uint64_t descriptor;
    uint64_t descriptor_length;
    uint32_t index;
    BOOLEAN code_nonzero = FALSE;
    BOOLEAN skipped = FALSE;
    NTSTATUS status;

    if (FailureReason == NULL || FailureVa == NULL)
        return STATUS_INVALID_PARAMETER;
    *FailureReason = 0u;
    *FailureVa = 0u;
    if (pipeline_offset == 0u)
        return STATUS_SUCCESS;
    if (Adapter == NULL || Source == NULL || View == NULL ||
        View->UscExecBase > UINT64_MAX - pipeline_offset)
        return STATUS_INVALID_PARAMETER;
    pipeline = View->UscExecBase + pipeline_offset;
    *FailureVa = pipeline;
    status = AgxwSubmitApplyUscShadowRangeLocked(
        Adapter, Source, pipeline, sizeof(pipeline_words),
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof, &skipped);
    if (!NT_SUCCESS(status)) {
        *FailureReason = 1u;
        return status;
    }
    if (skipped)
        return STATUS_SUCCESS;
    RtlZeroMemory(pipeline_words, sizeof(pipeline_words));
    if (agxw_dma_copy_from_gpu(
            Source, pipeline, pipeline_words, sizeof(pipeline_words),
            NULL) != AGXW_DMA_COPY_OK) {
        *FailureReason = 1u;
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    /* A rejected plan never reaches the materialized-render snapshot.  Keep
     * the exact BG/EOT control stream in its existing diagnostic slot before
     * parsing it so a fail-closed return does not erase the only wire proof. */
    if (PipelineIndex < 2u) {
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 13u + PipelineIndex, pipeline,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }

    code_offset = AgxwSubmitDiagUscShaderOffset(pipeline_words);
    if (code_offset == 0u ||
        View->UscExecBase > UINT64_MAX - code_offset) {
        *FailureReason = 2u;
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    code = View->UscExecBase + code_offset;
    *FailureVa = code;
    status = AgxwSubmitApplyUscShadowRangeLocked(
        Adapter, Source, code, sizeof(code_words),
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof, &skipped);
    if (!NT_SUCCESS(status)) {
        *FailureReason = 3u;
        return status;
    }
    if (skipped)
        return STATUS_SUCCESS;
    RtlZeroMemory(code_words, sizeof(code_words));
    if (agxw_dma_copy_from_gpu(
            Source, code, code_words, sizeof(code_words), NULL) !=
        AGXW_DMA_COPY_OK) {
        *FailureReason = 3u;
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    if (PipelineIndex < 2u) {
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 15u + PipelineIndex, code,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        if (PipelineIndex == 0u)
            AgxwSubmitDiagCaptureShadowCompareLocked(
                Adapter, Source, code);
    }
    for (index = 0u; index < RTL_NUMBER_OF(code_words); index++) {
        if (code_words[index] != 0u) {
            code_nonzero = TRUE;
            break;
        }
    }
    if (!code_nonzero) {
        AgxwSubmitDiagCaptureExecFailureLocked(
            Adapter, Source, CleanSetProof, SyncMode,
            CommandIndex, PipelineIndex, pipeline, code);
        *FailureReason = 4u;
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    descriptor = AgxwSubmitDiagUscTextureRange(
        pipeline_words, &descriptor_count);
    if (descriptor_count == 0u)
        return STATUS_SUCCESS;
    if (descriptor == 0u) {
        *FailureReason = 5u;
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    descriptor_length =
        (uint64_t)descriptor_count * 6u * sizeof(uint32_t);
    *FailureVa = descriptor;
    status = AgxwSubmitApplyDerivedInputRangeLocked(
        Adapter, Source, descriptor, descriptor_length,
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof);
    if (!NT_SUCCESS(status)) {
        *FailureReason = 5u;
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitSyncRenderMetaExecutablesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_opt_ LONG *FailureStage, _Out_opt_ uint64_t *FailureVa)
{
    uint32_t command_index;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL)
        return STATUS_INVALID_PARAMETER;
    for (command_index = 0u;
         command_index < Plan->hardware_command_count; command_index++) {
        const struct ntasi_agx_submit_hw_command *command =
            &Plan->commands[command_index];
        uint32_t offsets[4];
        uint32_t index;

        if (command->cmd_type != NTASI_KMD_UAPI_CMD_RENDER)
            continue;
        offsets[0] = command->payload.render.bg.usc;
        offsets[1] = command->payload.render.eot.usc;
        offsets[2] = command->payload.render.partial_bg.usc;
        offsets[3] = command->payload.render.partial_eot.usc;
        for (index = 0u; index < RTL_NUMBER_OF(offsets); index++) {
            uint32_t failure_reason = 0u;
            uint64_t failure_va = 0u;
            NTSTATUS status = AgxwSubmitSyncOneRenderMetaPipelineLocked(
                Adapter, Source, View, offsets[index], command_index, index,
                SyncMode, CleanSetProof, &failure_reason, &failure_va);

            if (!NT_SUCCESS(status)) {
                if (FailureStage != NULL) {
                    *FailureStage = (LONG)(1100u + command_index * 100u +
                                           index * 10u + failure_reason);
                }
                if (FailureVa != NULL)
                    *FailureVa = failure_va;
                return status;
            }
        }
    }
    return STATUS_SUCCESS;
}

/* A submit resolution epoch owns no mapping lifetime. DeviceLock is its exact
 * lifetime: every lock drop ends it, and every reacquire starts a fresh epoch
 * only after the context has been validated or resolved again. */
static NTSTATUS AgxwSubmitResolutionBeginLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_opt_ struct agxw_submit_resolution_storage *Storage,
    _Out_ PAGXW_SUBMIT_RESOLUTION_EPOCH Epoch)
{
    uintptr_t vm_identity = 0u;
    uint64_t mapping_generation = 0u;
    LONG64 next_stamp;
    NTSTATUS status;

    if (Adapter == NULL || Device == NULL || Source == NULL || Epoch == NULL ||
        Source->ttbat_physical == 0u || Source->vm_id == 0u ||
        Device->VmId != Source->vm_id ||
        Adapter->SubmitActiveResolutionCache != NULL ||
        Adapter->SubmitActiveUatWalkCache != NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Epoch, sizeof(*Epoch));
    status = AgxwUserUatSubmitEpochLocked(
        Device, &vm_identity, &mapping_generation);
    if (!NT_SUCCESS(status))
        return status;
    if (Storage != NULL) {
        next_stamp = InterlockedIncrement64(
            &Adapter->SubmitResolutionScratchEpoch);
        if (next_stamp <= 0) {
            agxw_submit_resolution_storage_reset(Storage);
            (VOID)InterlockedExchange64(
                &Adapter->SubmitResolutionScratchEpoch, 1);
            next_stamp = 1;
        }
        if (agxw_submit_resolution_cache_begin(
                &Epoch->Cache, Storage,
                Adapter->SubmitResolutionScratch != NULL
                    ? Adapter->SubmitResolutionScratch->owner_storage
                    : NULL,
                (uint64_t)next_stamp,
                vm_identity, mapping_generation, Source->ttbat_physical,
                Source->vm_id) != AGXW_SUBMIT_RESOLUTION_HIT)
            return STATUS_INVALID_DEVICE_STATE;
    } else {
        Epoch->Cache.vm_identity = vm_identity;
        Epoch->Cache.mapping_generation = mapping_generation;
        Epoch->Cache.ttbat_physical = Source->ttbat_physical;
        Epoch->Cache.vm_id = Source->vm_id;
    }
    Adapter->SubmitActiveResolutionCache = &Epoch->Cache;
    Adapter->SubmitActiveUatWalkCache = &Epoch->WalkCache;
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        (VOID)InterlockedIncrement64(
            &Adapter->SubmitVaCacheEpochStarts);
    }
    return STATUS_SUCCESS;
}

static VOID AgxwSubmitResolutionEndLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_RESOLUTION_EPOCH Epoch)
{
    struct agxw_submit_resolution_cache *cache;

    if (Adapter == NULL || Epoch == NULL ||
        Adapter->SubmitActiveResolutionCache != &Epoch->Cache ||
        Adapter->SubmitActiveUatWalkCache != &Epoch->WalkCache)
        return;
    cache = &Epoch->Cache;
    Adapter->SubmitActiveResolutionCache = NULL;
    Adapter->SubmitActiveUatWalkCache = NULL;
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
#define AGXW_ADD_VA_STAT(Target, Value) \
        (VOID)InterlockedExchangeAdd64(&(Adapter->Target), (LONG64)(Value))
        AGXW_ADD_VA_STAT(SubmitUatWalkCacheHits, Epoch->WalkCache.hits);
        AGXW_ADD_VA_STAT(SubmitUatWalkCacheMisses, Epoch->WalkCache.misses);
        AGXW_ADD_VA_STAT(SubmitVaCacheHits, cache->translation_hits);
        AGXW_ADD_VA_STAT(SubmitVaCacheMisses, cache->translation_misses);
        AGXW_ADD_VA_STAT(SubmitVaCacheBypasses, cache->translation_bypasses);
        AGXW_ADD_VA_STAT(SubmitVaCachePublishes, cache->translation_publishes);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheLookupProbes, cache->translation_lookup_probes);
        AGXW_ADD_VA_STAT(
            SubmitVaCachePublishProbes, cache->translation_publish_probes);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheLookupProbeExhaustions,
            cache->lookup_probe_exhaustions);
        AGXW_ADD_VA_STAT(
            SubmitVaCachePublishProbeExhaustions,
            cache->publish_probe_exhaustions);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheLoadRejects, cache->load_cap_rejects);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheCachedUnmappedHits, cache->cached_unmapped_hits);
        AGXW_ADD_VA_STAT(SubmitVaCacheExactWalks, cache->exact_walks);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassHits, cache->direct_class_hits);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassMisses, cache->direct_class_misses);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassBypasses,
            cache->direct_class_bypasses);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassPublishes,
            cache->direct_class_publishes);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassSlotValidations,
            cache->direct_class_slot_validations);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheExactClassifies, cache->exact_classifies);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheHits, cache->owner_hits);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheMisses, cache->owner_misses);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheStale, cache->owner_stale);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheOverflows, cache->owner_bypasses);
        AGXW_ADD_VA_STAT(
            SubmitResolutionCacheBypassPages, cache->owner_bypasses);
#undef AGXW_ADD_VA_STAT
        AgxwSubmitPerfMaximum64(
            &Adapter->SubmitVaCacheMaxProbe,
            cache->translation_max_probe);
        AgxwSubmitPerfMaximum64(
            &Adapter->SubmitVaCacheOccupancyHighWater,
            cache->occupancy_high_water);
        (VOID)InterlockedIncrement64(&Adapter->SubmitVaCacheEpochEnds);
    }
    agxw_submit_resolution_cache_end(cache);
    RtlZeroMemory(&Epoch->WalkCache, sizeof(Epoch->WalkCache));
}

static NTSTATUS AgxwSubmitResolvePageLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ struct ntasi_agx_uat_walk_cache *FallbackWalkCache,
    uint64_t GpuVa,
    _Out_ struct agxw_submit_va_resolution *Resolution,
    _Out_ struct agxw_submit_resolution_token *Token,
    _Out_ int *WalkStatus,
    _Out_ uint64_t *Physical,
    _Out_ uint64_t *Leaf)
{
    struct agxw_submit_resolution_cache *cache;
    struct ntasi_agx_uat_walk_cache *walk_cache;
    int cache_result;

    if (Resolution != NULL)
        RtlZeroMemory(Resolution, sizeof(*Resolution));
    if (Token != NULL)
        RtlZeroMemory(Token, sizeof(*Token));
    if (WalkStatus != NULL)
        *WalkStatus = NTASI_AGX_UAT_ERR_ARGUMENT;
    if (Physical != NULL)
        *Physical = 0u;
    if (Leaf != NULL)
        *Leaf = 0u;
    if (Adapter == NULL || Source == NULL || FallbackWalkCache == NULL ||
        Resolution == NULL || Token == NULL || WalkStatus == NULL ||
        Physical == NULL || Leaf == NULL ||
        (GpuVa & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_PARAMETER;
    cache = Adapter->SubmitActiveResolutionCache;
    walk_cache = Adapter->SubmitActiveUatWalkCache != NULL
                     ? Adapter->SubmitActiveUatWalkCache
                     : FallbackWalkCache;
    if (cache != NULL && cache->storage != NULL) {
        cache_result = agxw_submit_resolution_lookup(
            cache, cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id, GpuVa,
            Resolution, Token);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT) {
            *WalkStatus = Resolution->walk_status;
            *Physical = Resolution->physical;
            *Leaf = Resolution->leaf;
            return STATUS_SUCCESS;
        }
        if (cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
            return cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE
                       ? STATUS_RETRY
                       : STATUS_INVALID_DEVICE_STATE;
    } else if (cache != NULL) {
        cache->translation_bypasses++;
    }
    if (cache != NULL)
        cache->exact_walks++;
    *WalkStatus = ntasi_agx_uat_walk_cached(
        &ntasi_agx_uat_params_g13g14, Source->read64,
        Source->context, Source->ttbat_physical, Source->vm_id,
        GpuVa, walk_cache, Physical, Leaf);
    Resolution->gpu_va = GpuVa;
    Resolution->physical = *Physical;
    Resolution->leaf = *Leaf;
    Resolution->walk_status = *WalkStatus;
    Resolution->direct_cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    if (cache != NULL && cache->storage != NULL && Token->valid != 0u &&
        Token->insertion_reserved != 0u &&
        (*WalkStatus == NTASI_AGX_UAT_OK ||
         *WalkStatus == NTASI_AGX_UAT_ERR_UNMAPPED)) {
        cache_result = agxw_submit_resolution_publish(
            cache, Resolution, Token);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
            return STATUS_RETRY;
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitDirectClassifyCachedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa,
    _In_ const struct agxw_submit_va_resolution *Resolution,
    _In_ const struct agxw_submit_resolution_token *Token,
    _Out_ enum agxw_direct_cache_class *CacheClass)
{
    struct agxw_submit_resolution_cache *cache;
    NTSTATUS status;
    int cache_result;

    if (Adapter == NULL || Source == NULL || Resolution == NULL ||
        Token == NULL || CacheClass == NULL ||
        Resolution->walk_status != NTASI_AGX_UAT_OK)
        return STATUS_INVALID_PARAMETER;
    *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
    cache = Adapter->SubmitActiveResolutionCache;
    if (cache != NULL && cache->storage != NULL && Token->valid != 0u) {
        cache_result = agxw_submit_resolution_lookup_direct_class(
            cache, Resolution, Token, CacheClass);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT)
            return STATUS_SUCCESS;
        if (cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
            return cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE
                       ? STATUS_RETRY
                       : STATUS_INVALID_DEVICE_STATE;
    } else if (cache != NULL) {
        cache->direct_class_bypasses++;
    }
    if (cache != NULL)
        cache->exact_classifies++;
    status = AgxwDirectBindingClassifyLocked(
        Adapter, Source->vm_id, GpuVa, Resolution->physical,
        CacheClass);
    if (NT_SUCCESS(status) && cache != NULL && cache->storage != NULL &&
        Token->valid != 0u) {
        cache_result = agxw_submit_resolution_publish_direct_class(
            cache, Resolution, Token, *CacheClass);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
            return STATUS_RETRY;
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return status;
}

static NTSTATUS AgxwSubmitRetainWritebackRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache,
    _Inout_opt_ uint64_t *VisitedPages)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    uint64_t end;
    uint64_t current;

    if (Adapter == NULL || Source == NULL || Backing == NULL ||
        WalkCache == NULL ||
        Length == 0u || GpuVa > UINT64_MAX - Length)
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    /* The caller owns one cache for the complete locked retention phase.
     * Keeping it across attachment ranges avoids re-reading TTBAT/L1/L2 at
     * every short-range boundary. The cached walker still reads the live leaf
     * for every page and keys each borrowed base by exact VM/L3 window. */
    current = GpuVa & ~page_mask;
    while (current < end) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS status;
        int walk_status;

        status = AgxwSubmitResolvePageLocked(
            Adapter, Source, WalkCache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(status))
            return status;

        if (VisitedPages != NULL)
            (*VisitedPages)++;

        if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_RETAIN_WRITE, Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        }
        /* Attachment records are the GPU write set. A readable mapping is
         * insufficient proof that firmware may modify it; reject the packet
         * before publication unless the live leaf grants GPU write access. */
        if ((ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_W) == 0u)
            return STATUS_ACCESS_DENIED;
        status = AgxwQueueSubmitBackingRetainWritebackPhysicalCachedLocked(
            Adapter, Backing, physical, ResolutionCache,
            &resolution, &token);
        if (!NT_SUCCESS(status))
            return status;
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitRetainAttachmentsWritebackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache)
{
    LARGE_INTEGER start;
    BOOLEAN measure;
    uint64_t visited_pages = 0u;
    uint32_t command_index;
    NTSTATUS result = STATUS_SUCCESS;

    if (Adapter == NULL || Device == NULL || Source == NULL || Plan == NULL ||
        Backing == NULL || WalkCache == NULL)
        return STATUS_INVALID_PARAMETER;
    if (ResolutionCache != NULL &&
        !AgxwUserUatSubmitEpochCurrentLocked(
            Device, ResolutionCache->vm_identity,
            ResolutionCache->mapping_generation)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitResolutionCacheEpochStale);
        }
        return STATUS_RETRY;
    }
    measure = AgxwDiagnosticsCountersEnabled(Adapter);
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;

    for (command_index = 0u;
         command_index < Plan->hardware_command_count; command_index++) {
        uint32_t set_index;

        for (set_index = 0u; set_index < 2u; set_index++) {
            const struct ntasi_agx_submit_attachment_set *set =
                &Plan->commands[command_index].attachments[set_index];
            uint32_t attachment_index;

            /* drm_asahi_attachment is explicitly the shader write set; its
             * flags are MBZ, not an unspecified access mode. Conservatively
             * retain every named page until this token completes. */
            if (set->count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS) {
                result = STATUS_INVALID_PARAMETER;
                goto finish;
            }
            for (attachment_index = 0u;
                 attachment_index < set->count; attachment_index++) {
                uint64_t length =
                    (uint64_t)set->items[attachment_index].cache_lines << 7;
                NTSTATUS status;

                if (length == 0u)
                    continue;
                status = AgxwSubmitRetainWritebackRangeLocked(
                    Adapter, Source, Backing,
                    set->items[attachment_index].address, length,
                    WalkCache, ResolutionCache,
                    measure ? &visited_pages : NULL);
                if (!NT_SUCCESS(status)) {
                    result = status;
                    goto finish;
                }
            }
        }
    }
finish:
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        (void)InterlockedIncrement64(&Adapter->SubmitPerfWriteRetainCalls);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfWriteRetainPages, (LONG64)visited_pages);
        if (end.QuadPart >= start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfWriteRetainTicks,
                end.QuadPart - start.QuadPart);
        }
        AgxwPerfRecordQpcInterval(
            &Adapter->SubmitBackingStageCalls[
                AGXW_SUBMIT_BACKING_PERF_WRITE_RETENTION],
            &Adapter->SubmitBackingStageTicks[
                AGXW_SUBMIT_BACKING_PERF_WRITE_RETENTION],
            start, end);
    }
    return result;
}

static VOID AgxwSubmitObserveReadSetReuseLocked(
    _Inout_ PAGXW_ADAPTER Adapter, uint32_t VmId,
    uint64_t LogicalSignatureA, uint64_t LogicalSignatureB,
    uint32_t RangeCount, uint64_t Bytes,
    _In_ const struct agxw_submit_shadow_perf *Perf)
{
    uint64_t bit;
    BOOLEAN primed;

    if (Adapter == NULL || Perf == NULL || VmId >= AGXW_VM_CONTEXT_COUNT)
        return;
    bit = UINT64_C(1) << VmId;
    primed = (Adapter->SubmitReadSetValidVmMask & bit) != 0u;
    (void)InterlockedIncrement64(&Adapter->SubmitReadSetReuseSamples);
    if (!primed) {
        (void)InterlockedIncrement64(&Adapter->SubmitReadSetReusePrimed);
        Adapter->SubmitReadSetLogicalStreak[VmId] = 0u;
    } else if (
        Adapter->SubmitReadSetLastLogicalSignatureA[VmId] ==
                LogicalSignatureA &&
        Adapter->SubmitReadSetLastLogicalSignatureB[VmId] ==
                LogicalSignatureB) {
        uint32_t streak = Adapter->SubmitReadSetLogicalStreak[VmId];

        if (streak != UINT32_MAX)
            streak++;
        Adapter->SubmitReadSetLogicalStreak[VmId] = streak;
        (void)InterlockedIncrement64(&Adapter->SubmitReadSetLogicalMatches);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedRanges, (LONG64)RangeCount);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedPages, (LONG64)Perf->pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedDirectPages,
            (LONG64)Perf->direct_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedShadowPages,
            (LONG64)Perf->shadow_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedBytes, (LONG64)Bytes);
        AgxwSubmitPerfMaximum64(
            &Adapter->SubmitReadSetMaxLogicalStreak, streak);

        if (Adapter->SubmitReadSetLastBackingSignatureA[VmId] ==
                    Perf->backing_signature_a &&
            Adapter->SubmitReadSetLastBackingSignatureB[VmId] ==
                    Perf->backing_signature_b) {
            (void)InterlockedIncrement64(
                &Adapter->SubmitReadSetBackingMatches);
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitReadSetStableBackingPages,
                (LONG64)Perf->pages);
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitReadSetStableBackingDirectPages,
                (LONG64)Perf->direct_pages);
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitReadSetStableBackingShadowPages,
                (LONG64)Perf->shadow_pages);
        } else {
            (void)InterlockedIncrement64(
                &Adapter->SubmitReadSetBackingChanges);
        }
    } else {
        (void)InterlockedIncrement64(&Adapter->SubmitReadSetLogicalChanges);
        Adapter->SubmitReadSetLogicalStreak[VmId] = 0u;
    }

    Adapter->SubmitReadSetLastLogicalSignatureA[VmId] = LogicalSignatureA;
    Adapter->SubmitReadSetLastLogicalSignatureB[VmId] = LogicalSignatureB;
    Adapter->SubmitReadSetLastBackingSignatureA[VmId] =
        Perf->backing_signature_a;
    Adapter->SubmitReadSetLastBackingSignatureB[VmId] =
        Perf->backing_signature_b;
    Adapter->SubmitReadSetValidVmMask |= bit;
}

static NTSTATUS AgxwSubmitSyncDeclaredReadSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_private *Private,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Out_ BOOLEAN *AllPagesMapped)
{
    const struct agxw_submit_read_range *ranges;
    struct agxw_submit_shadow_perf perf;
    AGXW_SUBMIT_PUBLICATION_VIEW publication_view;
    AGXW_DIRECT_FLUSH_RUN local_flush_run;
    PAGXW_DIRECT_FLUSH_RUN flush_run;
    PAGXW_DEVICE device = NULL;
    enum agxw_wc_binding_certificate_match certificate_match =
        AGXW_WC_CERTIFICATE_INVALID;
    enum agxw_read_range_certificate_match range_certificate_match =
        AGXW_READ_RANGE_CERTIFICATE_INVALID;
    BOOLEAN certificate_enabled;
    BOOLEAN certificate_ready = FALSE;
    BOOLEAN certificate_any_hit = FALSE;
    BOOLEAN range_certificate_ready = FALSE;
    BOOLEAN range_certificate_any_hit = FALSE;
    BOOLEAN range_certificate_all_hit = TRUE;
    BOOLEAN publication_prepare_attempted = FALSE;
    BOOLEAN publication_ready = FALSE;
    BOOLEAN owns_flush_run;
    LARGE_INTEGER start;
    BOOLEAN measure;
    uint64_t bytes = 0u;
    uint64_t unmapped_pages = 0u;
    uint64_t logical_signature_a;
    uint64_t logical_signature_b;
    uint32_t read_range_count;
    uint32_t index;
    NTSTATUS result = STATUS_SUCCESS;

    if (AllPagesMapped != NULL)
        *AllPagesMapped = FALSE;
    if (Adapter == NULL || Source == NULL || Private == NULL ||
        Backing == NULL || AllPagesMapped == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V5)
        return STATUS_SUCCESS;
    if (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5) {
        read_range_count = agxw_submit_private_clean_range_count(Private);
        ranges = agxw_submit_private_clean_ranges(Private);
    } else {
        read_range_count = agxw_submit_private_read_range_count(Private);
        ranges = agxw_submit_private_read_ranges(Private);
    }
    if ((Private->flags & AGXW_SUBMIT_READ_SET_COMPLETE) == 0u ||
        (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
         (Private->flags & AGXW_SUBMIT_CLEAN_SET_COMPLETE) == 0u) ||
        read_range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (read_range_count != 0u && ranges == NULL))
        return STATUS_INVALID_PARAMETER;
    measure = AgxwDiagnosticsCountersEnabled(Adapter);
    RtlZeroMemory(&perf, sizeof(perf));
    RtlZeroMemory(&publication_view, sizeof(publication_view));
    logical_signature_a = UINT64_C(0x243f6a8885a308d3) ^
        ((uint64_t)Source->vm_id << 32) ^ read_range_count;
    logical_signature_b = UINT64_C(0x13198a2e03707344) ^
        ((uint64_t)read_range_count << 32) ^ Source->vm_id;
    perf.backing_signature_a = UINT64_C(0xa4093822299f31d0) ^
        ((uint64_t)Source->vm_id << 32);
    perf.backing_signature_b = UINT64_C(0x082efa98ec4e6c89) ^
        Source->vm_id;
    /* Join the submit-wide publisher when the caller owns one. Otherwise keep
     * the standalone contract used by diagnostics and compatibility callers.
     * One publisher spans declared, plan, and executable inputs, so a tail
     * from one class is not mapped and torn down merely because the next
     * class begins. */
    flush_run = Adapter->SubmitDirectFlushRun;
    owns_flush_run = flush_run == NULL;
    if (owns_flush_run) {
        AgxwDirectFlushRunBegin(Adapter, &local_flush_run, FALSE);
        flush_run = &local_flush_run;
    }
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;

    /* Range bytes are a small, exact key. Compute their logical accounting
     * before the certificate lookup so a hit preserves the old diagnostics
     * without touching any leaf or direct-binding slot. */
    for (index = 0u; index < read_range_count; index++) {
        if (measure) {
            AgxwSubmitSignatureAdd(
                &logical_signature_a, &logical_signature_b,
                ranges[index].gpu_va, ranges[index].length);
        }
        if ((uint64_t)MAXLONGLONG - bytes < ranges[index].length)
            bytes = (uint64_t)MAXLONGLONG;
        else
            bytes += ranges[index].length;
    }

    if (Source->vm_id != 0u && Source->vm_id < AGXW_VM_CONTEXT_COUNT)
        device = Adapter->UserDevices[Source->vm_id];
    certificate_enabled =
        Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
        agxw_submit_private_host_writes_released(Private) &&
        read_range_count != 0u && device != NULL &&
        device->Magic == AGXW_DEVICE_MAGIC && device->Adapter == Adapter &&
        device->VmId == Source->vm_id && device->KmdProcess != NULL &&
        flush_run->PageCount == 0u && flush_run->CandidatePages == 0u &&
        flush_run->UniquePages == 0u && flush_run->DuplicatePages == 0u &&
        flush_run->OverflowPages == 0u &&
        flush_run->WriteCombinedPages == 0u;
    if (certificate_enabled) {
        NTSTATUS prepare_status;

        if (measure)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificateLookups);
        prepare_status = AgxwUserUatWcCertificatePrepareLocked(
            device, &certificate_match);
        certificate_ready = NT_SUCCESS(prepare_status);
        if (measure && certificate_ready) {
            if (certificate_match == AGXW_WC_CERTIFICATE_UAT_CHANGED ||
                certificate_match == AGXW_WC_CERTIFICATE_PROCESS_CHANGED) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateUatEpochMisses);
            } else if (certificate_match ==
                       AGXW_WC_CERTIFICATE_BINDING_CHANGED) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateBindingEpochMisses);
            }
        }
        if (!certificate_ready && measure)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificatePublishFailures);
    }
    if (certificate_enabled) {
        /* The RANGE certificate is the O(1) layer above the per-page WC
         * certificate: same binding authority plus the adapter-wide shadow
         * publish generation. Its prepare failing never blocks the submit;
         * every range then simply takes the layers below. */
        NTSTATUS range_prepare_status =
            AgxwUserUatReadRangeCertificatePrepareLocked(
                device, Source->ttbat_physical,
                &range_certificate_match);

        range_certificate_ready = NT_SUCCESS(range_prepare_status);
        if (measure && range_certificate_ready &&
            range_certificate_match ==
                AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED) {
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRangeCertificateShadowEpochMisses);
        }
        if (!range_certificate_ready && measure)
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRangeCertificatePublishFailures);
    }

    for (index = 0u; index < read_range_count; index++) {
        AGXW_DIRECT_RANGE_PUBLICATION publication;
        uint64_t pages_before = perf.pages;
        uint64_t direct_before = perf.direct_pages;
        uint64_t shadow_before = perf.shadow_pages;
        uint64_t unmapped_before = perf.unmapped_pages;
        uint64_t writeback_before = perf.writeback_pages;
        uint64_t write_combined_before = perf.write_combined_pages;
        ULONG staged_before = flush_run->PageCount;
        BOOLEAN publication_hit = FALSE;

        if (range_certificate_ready) {
            uint64_t range_pages = 0u;
            NTSTATUS range_status =
                AgxwUserUatReadRangeCertificateReplayRangeLocked(
                    device, &ranges[index], flush_run, &range_pages);

            if (measure)
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRangeCertificateLookups);
            if (NT_SUCCESS(range_status)) {
                /* The whole range replays in O(1): the census outcome was
                 * all-WC-direct and every authority that could change it is
                 * pinned by the key. Account exactly what the walk would
                 * have accounted; the run's one local publication barrier
                 * still covers these pages. */
                perf.pages += range_pages;
                perf.direct_pages += range_pages;
                perf.write_combined_pages += range_pages;
                range_certificate_any_hit = TRUE;
                if (measure) {
                    /* Deterministic per-range contribution keeps the reuse
                     * observer's backing signature stable across two warm
                     * submits, which is what it is measuring. */
                    AgxwSubmitSignatureAdd(
                        &perf.backing_signature_a,
                        &perf.backing_signature_b,
                        ranges[index].gpu_va ^ range_pages,
                        ranges[index].length);
                    (VOID)InterlockedIncrement64(
                        &Adapter->ReadRangeCertificateHits);
                    (VOID)InterlockedExchangeAdd64(
                        &Adapter->ReadRangeCertificateHitPages,
                        (LONG64)range_pages);
                }
                continue;
            }
            range_certificate_all_hit = FALSE;
            if (range_status != STATUS_NOT_FOUND) {
                /* Table integrity failed; it was already invalidated.
                 * Certification is over for this submit, the exact walk
                 * is not. */
                range_certificate_ready = FALSE;
                if (measure)
                    (VOID)InterlockedIncrement64(
                        &Adapter->ReadRangeCertificateStaleDrops);
            } else if (measure) {
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRangeCertificateMisses);
            }
        } else {
            range_certificate_all_hit = FALSE;
        }

        /* After a shadow publish retired the range table, the per-page WC
         * replay must sit out one submit: it does not consult the shadow
         * map, so only the exact census can prove the new shadow owner is
         * not inside these ranges -- and only the census can republish
         * range entries under the new shadow generation. */
        if (certificate_ready &&
            !(range_certificate_ready &&
              range_certificate_match ==
                  AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED)) {
            uint64_t replay_pages = 0u;
            NTSTATUS replay_status =
                AgxwUserUatWcCertificateReplayRangeLocked(
                    device, &ranges[index], flush_run,
                    &replay_pages);

            if (NT_SUCCESS(replay_status)) {
                perf.pages += replay_pages;
                perf.direct_pages += replay_pages;
                perf.write_combined_pages += replay_pages;
                certificate_any_hit = TRUE;
                if (measure) {
                    (VOID)InterlockedIncrement64(
                        &Adapter->WcBindingCertificateHitRanges);
                    (VOID)InterlockedExchangeAdd64(
                        &Adapter->WcBindingCertificateHitPages,
                        (LONG64)replay_pages);
                }
                continue;
            }
            if (measure) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateRangeMisses);
                if (replay_status != STATUS_NOT_FOUND)
                    (VOID)InterlockedIncrement64(
                        &Adapter->WcBindingCertificatePublishFailures);
            }
            if (replay_status != STATUS_NOT_FOUND)
                certificate_ready = FALSE;
        }

        if (certificate_ready)
            flush_run->WcCertificateDevice = device;
        if (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
            agxw_submit_private_host_writes_released(Private)) {
            NTSTATUS publication_status = STATUS_NOT_FOUND;

            if (!publication_prepare_attempted) {
                publication_status =
                    AgxwQueueSubmitBackingPreparePublicationLocked(
                        Adapter, Backing, &publication_view);
                publication_prepare_attempted = TRUE;
                publication_ready = NT_SUCCESS(publication_status);
                if (!publication_ready &&
                    publication_status != STATUS_NOT_FOUND) {
                    flush_run->WcCertificateDevice = NULL;
                    result = publication_status;
                    break;
                }
            }
            if (publication_ready) {
                publication_status =
                    AgxwQueueSubmitPublicationStageRangeLocked(
                        Adapter, &publication_view,
                        ranges[index].gpu_va, ranges[index].length,
                        flush_run, &publication);
            }

            if (NT_SUCCESS(publication_status)) {
                perf.pages += publication.Pages;
                perf.direct_pages += publication.Pages;
                perf.writeback_pages += publication.WritebackPages;
                perf.write_combined_pages +=
                    publication.WriteCombinedPages;
                publication_hit = TRUE;
                if (measure) {
                    AgxwSubmitSignatureAdd(
                        &perf.backing_signature_a,
                        &perf.backing_signature_b,
                        ranges[index].gpu_va ^ publication.Pages,
                        ranges[index].length);
                }
            } else if (publication_status != STATUS_NOT_FOUND) {
                flush_run->WcCertificateDevice = NULL;
                result = publication_status;
                break;
            }
        }
        if (!publication_hit) {
            NTSTATUS status = AgxwSubmitApplyAdvisoryShadowRangeLocked(
                Adapter, Source, ranges[index].gpu_va,
                ranges[index].length, AGXW_SUBMIT_SHADOW_SYNC_TO_GPU,
                &unmapped_pages, &perf, flush_run);

            flush_run->WcCertificateDevice = NULL;
            if (!NT_SUCCESS(status)) {
                result = status;
                break;
            }
        }

        if (certificate_ready || range_certificate_ready) {
            BOOLEAN counters_monotonic =
                perf.pages >= pages_before &&
                perf.direct_pages >= direct_before &&
                perf.shadow_pages >= shadow_before &&
                perf.unmapped_pages >= unmapped_before &&
                perf.writeback_pages >= writeback_before &&
                perf.write_combined_pages >= write_combined_before;

            BOOLEAN eligible = counters_monotonic &&
                flush_run->PageCount == staged_before &&
                agxw_wc_binding_certificate_pages_eligible(
                    perf.pages - pages_before,
                    perf.direct_pages - direct_before,
                    perf.shadow_pages - shadow_before,
                    perf.unmapped_pages - unmapped_before,
                    perf.writeback_pages - writeback_before,
                    perf.write_combined_pages - write_combined_before);

            if (!eligible && measure && certificate_ready) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateEligibilityRejects);
            }
            if (eligible && range_certificate_ready) {
                /* The exact census just proved this whole range all-WC
                 * direct under the current key snapshot; keep that proof
                 * so the next warm submit replays it in O(1). Publication
                 * is optional: failing it keeps the walk's result. */
                BOOLEAN range_inserted = FALSE;
                NTSTATUS range_publish_status =
                    AgxwUserUatReadRangeCertificatePublishRangeLocked(
                        device, &ranges[index],
                        perf.pages - pages_before, &range_inserted);

                if (NT_SUCCESS(range_publish_status)) {
                    if (measure && range_inserted) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->ReadRangeCertificatePublishes);
                        AgxwSubmitPerfMaximum64(
                            &Adapter->
                                ReadRangeCertificateOccupancyHighWater,
                            AgxwUserUatReadRangeCertificateOccupancyLocked(
                                device));
                    }
                } else {
                    if (range_publish_status == STATUS_DATA_ERROR)
                        range_certificate_ready = FALSE;
                    if (measure)
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRangeCertificatePublishFailures);
                }
            }
        }
    }
    flush_run->WcCertificateDevice = NULL;
    if (measure && certificate_enabled) {
        if (range_certificate_any_hit) {
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRangeCertificateSubmitHits);
            if (range_certificate_all_hit)
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRangeCertificateFullSubmitHits);
        }
        if (certificate_any_hit)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificateHits);
        else
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificateMisses);
        if (flush_run->WcCertificatePublished)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificatePublishes);
        if (flush_run->WcCertificatePublishFailed)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificatePublishFailures);
    }
    /* Publish the tail even on failure: pages already staged were cleaned for
     * the device by contract, and leaving them unpublished would silently drop
     * maintenance the walk promised. */
    if (owns_flush_run) {
        NTSTATUS flush_status =
            AgxwDirectFlushRunFinish(Adapter, flush_run);

        if (NT_SUCCESS(result) && !NT_SUCCESS(flush_status))
            result = flush_status;
    }
    if (NT_SUCCESS(result))
        *AllPagesMapped = unmapped_pages == 0u;
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        (void)InterlockedIncrement64(&Adapter->SubmitPerfReadSetCalls);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetRanges, read_range_count);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetBytes, (LONG64)bytes);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetPages, (LONG64)perf.pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetShadowPages,
            (LONG64)perf.shadow_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetDirectPages,
            (LONG64)perf.direct_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetUnmappedPages,
            (LONG64)perf.unmapped_pages);
        if (end.QuadPart >= start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfReadSetTicks,
                end.QuadPart - start.QuadPart);
        }
        if (NT_SUCCESS(result)) {
            AgxwSubmitObserveReadSetReuseLocked(
                Adapter, Source->vm_id,
                logical_signature_a, logical_signature_b,
                read_range_count, bytes, &perf);
        }
    }
    return result;
}

static NTSTATUS AgxwSubmitRetainReadRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ uint64_t *VisitedPages)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    uint64_t end;
    uint64_t current;

    if (Adapter == NULL || Source == NULL || Backing == NULL ||
        WalkCache == NULL ||
        Length == 0u || GpuVa > UINT64_MAX - Length)
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    current = GpuVa & ~page_mask;
    while (current < end) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS status;
        int walk_status;

        status = AgxwSubmitResolvePageLocked(
            Adapter, Source, WalkCache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(status))
            return status;

        if (VisitedPages != NULL)
            (*VisitedPages)++;

        if (walk_status == NTASI_AGX_UAT_ERR_UNMAPPED) {
            /* The UMD read declaration is a conservative whole-device
             * coherency census, not the command's validated fetch set.  A BO
             * may be retired after that census and before this callback.  We
             * hold DeviceLock here, so an unmapped leaf is a stable snapshot:
             * there is no page for firmware to read and no lifetime to retain.
             * Keep walking because a stale range can straddle other mappings.
             * Command-stream and attachment addresses remain fail-closed in
             * their strict validators. */
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
            if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                return STATUS_INTEGER_OVERFLOW;
            current += NTASI_AGX_UAT_PAGE_SIZE;
            continue;
        }
        if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_RETAIN_READ, Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if ((ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_R) == 0u)
            return STATUS_ACCESS_DENIED;
        status = AgxwQueueSubmitBackingRetainReadPhysicalLocked(
            Adapter, Backing, physical);
        if (!NT_SUCCESS(status))
            return status;
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitBuildReadSnapshotRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    uint64_t end;
    uint64_t current;

    if (Adapter == NULL || Source == NULL || Snapshot == NULL ||
        WalkCache == NULL ||
        Length == 0u || GpuVa > UINT64_MAX - Length)
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    current = GpuVa & ~page_mask;
    while (current < end) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS resolve_status;
        int walk_status;

        resolve_status = AgxwSubmitResolvePageLocked(
            Adapter, Source, WalkCache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(resolve_status))
            return resolve_status;

        AgxwReadRetentionSnapshotNoteVisitedPageLocked(Snapshot);
        if (walk_status == NTASI_AGX_UAT_ERR_UNMAPPED) {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
        } else if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_RETAIN_READ,
                Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        } else {
            NTSTATUS status;
            BOOLEAN retained_new = FALSE;
            BOOLEAN shadow_owned = FALSE;

            if ((ntasi_agx_uat_perm_gpu(leaf) &
                 NTASI_AGX_UAT_PERM_R) == 0u)
                return STATUS_ACCESS_DENIED;
            status = AgxwReadRetentionSnapshotVisitPhysicalCachedLocked(
                Adapter, Snapshot, physical,
                Adapter->SubmitActiveResolutionCache,
                &resolution, &token, &retained_new, &shadow_owned);
            if (!NT_SUCCESS(status))
                return status;
            if (!shadow_owned &&
                AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(
                    Snapshot)) {
                enum agxw_direct_cache_class cache_class =
                    AGXW_DIRECT_CACHE_UNKNOWN;
                NTSTATUS plan_status =
                    AgxwSubmitDirectClassifyCachedLocked(
                        Adapter, Source, current, &resolution, &token,
                        &cache_class);

                if (NT_SUCCESS(plan_status)) {
                    plan_status =
                        AgxwReadRetentionSnapshotRecordDirectPageLocked(
                            Snapshot, current,
                            physical & ~page_mask, cache_class);
                }
                if (!NT_SUCCESS(plan_status)) {
                    /* The plan is optional. Exact final sync retains the same
                     * failure semantics if provenance cannot be captured. */
                    AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(
                        Snapshot);
                }
            }
            if (retained_new && AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement64(
                    &Adapter->SubmitPerfReadRetainRefs);
            }
        }
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitRetainDeclaredReadSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_private *Private,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache)
{
    const struct agxw_submit_read_range *ranges;
    PAGXW_READ_RETENTION_SNAPSHOT snapshot = NULL;
    LARGE_INTEGER start;
    BOOLEAN measure;
    uint64_t visited_pages = 0u;
    uintptr_t vm_identity = 0u;
    uint64_t mapping_generation = 0u;
    uint32_t read_range_count;
    uint32_t index;
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS lookup_status;
    BOOLEAN legacy_fallback = FALSE;
    BOOLEAN range_certificate_ready = FALSE;
    BOOLEAN snapshot_active = FALSE;

    if (Adapter == NULL || Device == NULL || Source == NULL ||
        Device->Adapter != Adapter || Device->VmId != Source->vm_id ||
        Private == NULL || Backing == NULL || WalkCache == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V5)
        return STATUS_SUCCESS;
    if (ResolutionCache != NULL &&
        !AgxwUserUatSubmitEpochCurrentLocked(
            Device, ResolutionCache->vm_identity,
            ResolutionCache->mapping_generation)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitResolutionCacheEpochStale);
        }
        return STATUS_RETRY;
    }
    read_range_count = agxw_submit_private_read_range_count(Private);
    ranges = agxw_submit_private_read_ranges(Private);
    measure = AgxwDiagnosticsCountersEnabled(Adapter);
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;
    if (measure)
        (VOID)InterlockedIncrement64(
            &Adapter->ReadRetentionCacheLookups);
    lookup_status = AgxwUserUatReadRetentionLookupLocked(
        Device, ranges, read_range_count, &vm_identity,
        &mapping_generation, &snapshot);
    if (ResolutionCache != NULL &&
        (NT_SUCCESS(lookup_status) || lookup_status == STATUS_NOT_FOUND) &&
        (vm_identity != ResolutionCache->vm_identity ||
         mapping_generation != ResolutionCache->mapping_generation)) {
        if (snapshot != NULL)
            AgxwReadRetentionSnapshotReleaseLocked(Adapter, snapshot);
        if (measure) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitResolutionCacheEpochStale);
        }
        result = STATUS_RETRY;
        goto finish;
    }
    if (NT_SUCCESS(lookup_status)) {
        result = AgxwReadRetentionSnapshotAcquireSubmissionLocked(
            Adapter, snapshot);
        snapshot_active = NT_SUCCESS(result) ? TRUE : FALSE;
        if (NT_SUCCESS(result)) {
            result = AgxwQueueSubmitBackingAdoptReadSnapshotLocked(
                Backing, snapshot);
        }
        if (!NT_SUCCESS(result)) {
            if (snapshot != NULL) {
                if (snapshot_active) {
                    (VOID)AgxwReadRetentionSnapshotReleaseSubmissionLocked(
                        Adapter, snapshot);
                }
                AgxwReadRetentionSnapshotReleaseLocked(Adapter, snapshot);
            }
            if (measure) {
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRetentionCacheAcquireFailures);
            }
            goto finish;
        }
        snapshot_active = FALSE;
        if (measure) {
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRetentionCacheHits);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRetentionCacheHitRanges,
                (LONG64)read_range_count);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRetentionCacheHitPages,
                (LONG64)AgxwReadRetentionSnapshotVisitedPagesLocked(
                    snapshot));
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRetentionCacheHitAllocations,
                (LONG64)AgxwReadRetentionSnapshotAllocationCountLocked(
                    snapshot));
        }
        snapshot = NULL;
        goto finish;
    }
    if (lookup_status != STATUS_NOT_FOUND) {
        result = lookup_status;
        goto finish;
    }
    if (measure)
        (VOID)InterlockedIncrement64(
            &Adapter->ReadRetentionCacheMisses);
    result = AgxwReadRetentionSnapshotCreateLocked(
        Adapter, vm_identity, mapping_generation,
        ranges, read_range_count, &snapshot);
    if (result == STATUS_INSUFFICIENT_RESOURCES) {
        legacy_fallback = TRUE;
    } else if (NT_SUCCESS(result)) {
        if (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5) {
            NTSTATUS plan_status =
                AgxwReadRetentionSnapshotBeginPublicationPlanLocked(
                    snapshot,
                    AgxwDirectBindingMutationGenerationLocked(
                        Adapter, Device->KmdProcess),
                    AgxwDirectBindingPfnConflictGenerationLocked(Adapter),
                    Adapter->AllocationShadowLookupGeneration);

            /* Capture is optional. Allocation pressure, missing provenance,
             * or an oversized vector leaves retention intact and final sync
             * on its unchanged exact path. */
            AGXW_UNUSED(plan_status);
        }
        if (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
            agxw_submit_private_host_writes_released(Private) &&
            (Private->flags & AGXW_SUBMIT_READ_SET_COMPLETE) != 0u &&
            (Private->flags & AGXW_SUBMIT_CLEAN_SET_COMPLETE) != 0u &&
            read_range_count != 0u) {
            enum agxw_read_range_certificate_match match_reason =
                AGXW_READ_RANGE_CERTIFICATE_INVALID;

            range_certificate_ready = NT_SUCCESS(
                AgxwUserUatReadRangeCertificatePrepareLocked(
                    Device, Source->ttbat_physical, &match_reason));
        }
        if (measure)
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRetentionCacheBuilds);
        for (index = 0u; index < read_range_count; index++) {
            if (range_certificate_ready) {
                uint64_t certified_pages = 0u;
                NTSTATUS certificate_status =
                    AgxwUserUatReadRangeCertificateProveDirectRangeLocked(
                        Device, &ranges[index], &certified_pages);

                if (measure) {
                    (VOID)InterlockedIncrement64(
                        &Adapter->
                            ReadRetentionRangeCertificateLookups);
                }
                if (NT_SUCCESS(certificate_status)) {
                    result =
                        AgxwReadRetentionSnapshotBindShadowGenerationLocked(
                            snapshot,
                            Adapter->AllocationShadowLookupGeneration);
                    if (!NT_SUCCESS(result))
                        break;
                    AgxwReadRetentionSnapshotNoteVisitedPagesLocked(
                        snapshot, certified_pages);
                    if (measure) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRetentionRangeCertificateHits);
                        (VOID)InterlockedExchangeAdd64(
                            &Adapter->
                                ReadRetentionRangeCertificateHitPages,
                            (LONG64)certified_pages);
                    }
                    continue;
                }
                if (certificate_status == STATUS_NOT_FOUND) {
                    if (measure) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRetentionRangeCertificateMisses);
                    }
                } else {
                    range_certificate_ready = FALSE;
                    if (measure) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRetentionRangeCertificateStaleDrops);
                    }
                }
            }
            result = AgxwSubmitBuildReadSnapshotRangeLocked(
                Adapter, Source, snapshot, ranges[index].gpu_va,
                ranges[index].length, WalkCache);
            if (!NT_SUCCESS(result))
                break;
        }
        if (NT_SUCCESS(result) &&
            AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(
                snapshot)) {
            NTSTATUS seal_status =
                AgxwReadRetentionSnapshotSealPublicationPlanLocked(
                    snapshot);

            if (!NT_SUCCESS(seal_status))
                AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(
                    snapshot);
        }
        if (result == STATUS_INSUFFICIENT_RESOURCES) {
            legacy_fallback = TRUE;
        } else if (NT_SUCCESS(result)) {
            result = AgxwReadRetentionSnapshotAcquireSubmissionLocked(
                Adapter, snapshot);
            snapshot_active = NT_SUCCESS(result) ? TRUE : FALSE;
            if (NT_SUCCESS(result)) {
                result = AgxwUserUatReadRetentionPublishLocked(
                    Device, snapshot, ranges, read_range_count);
            }
            if (NT_SUCCESS(result)) {
                result = AgxwQueueSubmitBackingAdoptReadSnapshotLocked(
                    Backing, snapshot);
            }
            if (NT_SUCCESS(result)) {
                visited_pages =
                    AgxwReadRetentionSnapshotVisitedPagesLocked(snapshot);
                if (measure) {
                    (VOID)InterlockedIncrement64(
                        &Adapter->ReadRetentionCachePublishes);
                }
                snapshot = NULL;
                snapshot_active = FALSE;
                goto finish;
            }
        }
    }
    if (snapshot != NULL) {
        if (snapshot_active) {
            if (AgxwReadRetentionSnapshotReleaseSubmissionLocked(
                    Adapter, snapshot) != STATUS_SUCCESS) {
                result = STATUS_INVALID_DEVICE_STATE;
                goto finish;
            }
            snapshot_active = FALSE;
        }
        AgxwReadRetentionSnapshotReleaseLocked(Adapter, snapshot);
        snapshot = NULL;
    }
    if (!legacy_fallback) {
        if (measure)
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRetentionCacheBuildFailures);
        goto finish;
    }
    result = STATUS_SUCCESS;
    if (measure)
        (VOID)InterlockedIncrement64(
            &Adapter->ReadRetentionCacheLegacyFallbacks);
    for (index = 0u; index < read_range_count; index++) {
        NTSTATUS status = AgxwSubmitRetainReadRangeLocked(
            Adapter, Source, Backing, ranges[index].gpu_va,
            ranges[index].length, WalkCache,
            measure ? &visited_pages : NULL);

        if (!NT_SUCCESS(status)) {
            result = status;
            break;
        }
    }
finish:
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        (void)InterlockedIncrement64(&Adapter->SubmitPerfReadRetainCalls);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadRetainPages, (LONG64)visited_pages);
        if (end.QuadPart >= start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfReadRetainTicks,
                end.QuadPart - start.QuadPart);
        }
        AgxwPerfRecordQpcInterval(
            &Adapter->SubmitBackingStageCalls[
                AGXW_SUBMIT_BACKING_PERF_READ_RETENTION],
            &Adapter->SubmitBackingStageTicks[
                AGXW_SUBMIT_BACKING_PERF_READ_RETENTION],
            start, end);
    }
    return result;
}

static VOID AgxwSubmitCountAttachmentWriteSet(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_submit_plan *Plan)
{
    LONG64 count = 0;
    LONG64 bytes = 0;
    uint32_t command_index;

    if (Adapter == NULL || Plan == NULL)
        return;
    for (command_index = 0u;
         command_index < Plan->hardware_command_count; command_index++) {
        uint32_t set_index;

        for (set_index = 0u; set_index < 2u; set_index++) {
            const struct ntasi_agx_submit_attachment_set *set =
                &Plan->commands[command_index].attachments[set_index];
            uint32_t index;

            for (index = 0u; index < set->count; index++) {
                uint64_t length =
                    (uint64_t)set->items[index].cache_lines << 7;

                if (count != MAXLONGLONG)
                    count++;
                if (length <= (uint64_t)(MAXLONGLONG - bytes))
                    bytes += (LONG64)length;
                else
                    bytes = MAXLONGLONG;
            }
        }
    }
    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowAttachmentCount, count);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowAttachmentBytes, bytes);
}

static uint32_t AgxwSubmitDiagFirstNonzero(
    _In_ const struct ntasi_agx_submission_binding *Binding)
{
    const uint8_t *bytes;
    uint64_t index;

    if (Binding == NULL || Binding->cpu_address == 0u || Binding->size == 0u)
        return UINT32_MAX - 1u;
    bytes = (const uint8_t *)(uintptr_t)Binding->cpu_address;
    for (index = 0u; index < Binding->size && index <= UINT32_MAX; index++) {
        if (bytes[index] != 0u)
            return (uint32_t)index;
    }
    return UINT32_MAX;
}

static VOID AgxwSubmitDiagCaptureRenderBlock(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint32_t BlockIndex, uint64_t Dva, uint32_t DeclaredWords,
    _Out_writes_opt_(AGXW_RENDER_DIAG_BLOCK_WORDS) uint32_t *CapturedWords)
{
    uint32_t words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    uint32_t index;
    int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    int copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;

    if (Adapter == NULL || Source == NULL ||
        BlockIndex >= AGXW_RENDER_DIAG_BLOCK_COUNT)
        return;
    /* One UAT walk plus a 32-word GPU read per block, and the render paths ask
     * for up to twenty of them per submission.  CapturedWords is diagnostics-
     * only at every call site, so refusing here changes nothing functional --
     * but zero it anyway rather than hand a caller an uninitialised array. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter)) {
        if (CapturedWords != NULL)
            RtlZeroMemory(CapturedWords, sizeof(words));
        return;
    }
    RtlZeroMemory(words, sizeof(words));
    if (Dva != 0u) {
        walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            Dva, &physical, &leaf);
        copy_status = agxw_dma_copy_from_gpu(
            Source, Dva, words, sizeof(words), NULL);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockDvaLow[BlockIndex],
        &Adapter->SubmitRenderBlockDvaHigh[BlockIndex], Dva);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockWalkStatus[BlockIndex],
        (LONG)walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockPhysicalLow[BlockIndex],
        &Adapter->SubmitRenderBlockPhysicalHigh[BlockIndex],
        walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockLeafLow[BlockIndex],
        &Adapter->SubmitRenderBlockLeafHigh[BlockIndex],
        walk_status == NTASI_AGX_UAT_OK ? leaf : 0u);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockCopyStatus[BlockIndex],
        (LONG)copy_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockDeclaredWords[BlockIndex],
        (LONG)DeclaredWords);
    for (index = 0u; index < AGXW_RENDER_DIAG_BLOCK_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBlockWord[BlockIndex][index],
            (LONG)words[index]);
    if (CapturedWords != NULL)
        RtlCopyMemory(CapturedWords, words, sizeof(words));
}

/* Slot 19 was reserved for exactly this kind of bounded pre-publication
 * discriminator. Its first 16 words are the VidMm source alias and its last
 * 16 words are the native fallback CPU backing at the same byte offset. */
static VOID AgxwSubmitDiagCaptureShadowCompareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t Dva)
{
    uint32_t words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    uint64_t source_physical = 0u;
    uint32_t index;
    int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    NTSTATUS copy_status = STATUS_INVALID_PARAMETER;

    if (Adapter == NULL || Source == NULL)
        return;
    /* A UAT walk plus two 16-word reads (VidMm alias and native shadow). */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    RtlZeroMemory(words, sizeof(words));
    if (Dva != 0u) {
        walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            Dva, &physical, &leaf);
        if (walk_status == NTASI_AGX_UAT_OK) {
            copy_status =
                AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
                    Adapter, physical, words, &words[16],
                    16u * sizeof(uint32_t), &source_physical);
        }
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockDvaLow[19],
        &Adapter->SubmitRenderBlockDvaHigh[19], Dva);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockWalkStatus[19], (LONG)walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockPhysicalLow[19],
        &Adapter->SubmitRenderBlockPhysicalHigh[19], source_physical);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockLeafLow[19],
        &Adapter->SubmitRenderBlockLeafHigh[19],
        walk_status == NTASI_AGX_UAT_OK ? leaf : 0u);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockCopyStatus[19], (LONG)copy_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockDeclaredWords[19],
        AGXW_RENDER_DIAG_BLOCK_WORDS);
    for (index = 0u; index < AGXW_RENDER_DIAG_BLOCK_WORDS; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBlockWord[19][index],
            (LONG)words[index]);
    }
}

static uint32_t AgxwSubmitDiagUscShaderOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    const uint8_t *bytes;
    const SIZE_T byte_count = AGXW_RENDER_DIAG_BLOCK_WORDS * sizeof(uint32_t);
    SIZE_T offset = 0u;

    if (Words == NULL)
        return 0u;
    bytes = (const uint8_t *)Words;
    while (offset < byte_count) {
        SIZE_T command_size;

        switch (bytes[offset]) {
        case 0x0d: /* USC Shader, 48 bits; code is the trailing u32. */
            if (byte_count - offset >= 6u) {
                uint32_t code;

                RtlCopyMemory(&code, bytes + offset + 2u, sizeof(code));
                return code;
            }
            return 0u;
        case 0x1d: /* Uniform */
        case 0x3d: /* Uniform high */
        case 0x9d: /* Sampler */
        case 0xdd: /* Texture */
        case 0x38: /* Preshader */
            command_size = 8u;
            break;
        case 0x4d: /* Shared */
        case 0x8d: /* Registers */
        case 0x58: /* Fragment properties */
            command_size = 4u;
            break;
        case 0x88: /* No preshader */
            command_size = 2u;
            break;
        default:
            return 0u;
        }
        if (command_size > byte_count - offset)
            return 0u;
        offset += command_size;
    }
    return 0u;
}

static uint32_t AgxwSubmitDiagUscUniformBuffers(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words,
    _Out_writes_(2) uint64_t Buffer[2])
{
    const uint8_t *bytes;
    const SIZE_T byte_count = AGXW_RENDER_DIAG_BLOCK_WORDS * sizeof(uint32_t);
    SIZE_T offset = 0u;
    uint32_t count = 0u;

    if (Words == NULL || Buffer == NULL)
        return 0u;
    Buffer[0] = 0u;
    Buffer[1] = 0u;
    bytes = (const uint8_t *)Words;
    while (offset < byte_count) {
        SIZE_T command_size;

        switch (bytes[offset]) {
        case 0x1d: /* Uniform */
        case 0x3d: /* Uniform high */
            command_size = 8u;
            if (command_size <= byte_count - offset && count < 2u) {
                uint64_t raw;

                RtlCopyMemory(&raw, bytes + offset, sizeof(raw));
                Buffer[count++] =
                    ((raw >> 26) & ((UINT64_C(1) << 38) - 1u)) << 2;
            }
            break;
        case 0x9d: /* Sampler */
        case 0xdd: /* Texture */
        case 0x38: /* Preshader */
            command_size = 8u;
            break;
        case 0x4d: /* Shared */
        case 0x8d: /* Registers */
        case 0x58: /* Fragment properties */
            command_size = 4u;
            break;
        case 0x88: /* No preshader */
            command_size = 2u;
            break;
        case 0x0d: /* Shader terminates the control stream. */
            return count;
        default:
            return count;
        }
        if (command_size > byte_count - offset)
            return count;
        offset += command_size;
    }
    return count;
}

static uint64_t AgxwSubmitDiagUscTextureBuffer(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint32_t count = 0u;

    return AgxwSubmitDiagUscTextureRange(Words, &count);
}

static uint64_t AgxwSubmitDiagUscTextureRange(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words,
    _Out_ uint32_t *Count)
{
    const uint8_t *bytes;
    const SIZE_T byte_count = AGXW_RENDER_DIAG_BLOCK_WORDS * sizeof(uint32_t);
    SIZE_T offset = 0u;

    if (Count == NULL)
        return 0u;
    *Count = 0u;
    if (Words == NULL)
        return 0u;
    bytes = (const uint8_t *)Words;
    while (offset < byte_count) {
        SIZE_T command_size;

        switch (bytes[offset]) {
        case 0xdd: /* Texture/PBE descriptor array. */
            command_size = 8u;
            if (command_size <= byte_count - offset) {
                uint64_t raw;

                RtlCopyMemory(&raw, bytes + offset, sizeof(raw));
                *Count = (uint32_t)((raw >> 20) & UINT64_C(0x7f));
                return ((raw >> 27) &
                        ((UINT64_C(1) << 36) - UINT64_C(1))) << 3;
            }
            return 0u;
        case 0x1d: /* Uniform */
        case 0x3d: /* Uniform high */
        case 0x9d: /* Sampler */
        case 0x38: /* Preshader */
            command_size = 8u;
            break;
        case 0x4d: /* Shared */
        case 0x8d: /* Registers */
        case 0x58: /* Fragment properties */
            command_size = 4u;
            break;
        case 0x88: /* No preshader */
            command_size = 2u;
            break;
        case 0x0d: /* Shader terminates the control stream. */
        default:
            return 0u;
        }
        if (command_size > byte_count - offset)
            return 0u;
        offset += command_size;
    }
    return 0u;
}

static uint64_t AgxwSubmitDiagPbeTarget(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint64_t raw;

    if (Words == NULL)
        return 0u;
    RtlCopyMemory(&raw, (const uint8_t *)Words + 8u, sizeof(raw));
    return (raw & ((UINT64_C(1) << 36) - UINT64_C(1))) << 4;
}

static uint32_t AgxwSubmitDiagFragmentPipelineOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint32_t header;
    uint32_t at = 1u;
    uint32_t bit;

    if (Words == NULL)
        return 0u;
    header = Words[0];
    for (bit = 0u; bit <= 8u; bit++) {
        if ((header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 10)) != 0u)
        at += 2u;
    if ((header & (UINT32_C(1) << 11)) != 0u)
        at += 1u + 6u * (((header >> 12) & 0xfu) + 1u);
    for (bit = 16u; bit <= 22u; bit++) {
        if (bit != 20u && (header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 23)) == 0u ||
        at + 1u >= AGXW_RENDER_DIAG_BLOCK_WORDS)
        return 0u;
    return Words[at + 1u] & ~UINT32_C(0x3f);
}

static uint32_t AgxwSubmitDiagFragmentCfBindingsOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint32_t header;
    uint32_t at = 1u;
    uint32_t bit;

    if (Words == NULL)
        return 0u;
    header = Words[0];
    for (bit = 0u; bit <= 8u; bit++) {
        if ((header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 10)) != 0u)
        at += 2u;
    if ((header & (UINT32_C(1) << 11)) != 0u)
        at += 1u + 6u * (((header >> 12) & 0xfu) + 1u);
    for (bit = 16u; bit <= 22u; bit++) {
        if (bit != 20u && (header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 23)) == 0u ||
        at + 2u >= AGXW_RENDER_DIAG_BLOCK_WORDS)
        return 0u;
    return Words[at + 2u] & ~UINT32_C(0x3);
}

static uint32_t AgxwSubmitDiagStampAdvance(uint32_t Stamp, uint32_t Count)
{
    while (Count-- != 0u)
        Stamp = ntasi_agx_stamp_next(Stamp);
    return Stamp;
}

static uint32_t AgxwSubmitDiagRenderRingRole(
    _In_ const struct ntasi_agx_submission_binding_set *Bindings,
    uint16_t CommandIndex, uint64_t Dva)
{
    static const uint16_t roles[] = {
        NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER,
        NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER,
        NTASI_AGX_MEMORY_INIT_BUFFER,
        NTASI_AGX_MEMORY_VERTEX_WORK,
    };
    struct ntasi_agx_submission_binding binding;
    uint32_t index;

    if (Bindings == NULL || Dva == 0u)
        return 0u;
    for (index = 0u; index < ARRAYSIZE(roles); index++) {
        RtlZeroMemory(&binding, sizeof(binding));
        if (ntasi_agx_submission_binding_find(
                Bindings, CommandIndex, roles[index], &binding) ==
                NTASI_AGX_SUBMISSION_BINDINGS_OK &&
            binding.dva == Dva)
            return roles[index];
    }
    return 0u;
}

static VOID AgxwSubmitDiagCaptureRenderTopologyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _In_ const struct ntasi_agx_submission_binding_set *Bindings,
    _In_ const struct agxw_submit_transaction *Transaction,
    uint32_t CommandIndex, uint64_t SchedulerFence,
    uint32_t InitPredictionValid, uint32_t InitPredicted,
    uint64_t ActualInitMask)
{
    const struct ntasi_agx_submit_hw_command *command;
    uint32_t index;

    if (Adapter == NULL || Plan == NULL || Memory == NULL ||
        Bindings == NULL || Transaction == NULL ||
        CommandIndex >= Plan->hardware_command_count ||
        CommandIndex >= Memory->command_count)
        return;
    command = &Plan->commands[CommandIndex];
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPlanCommandIndex, (LONG)CommandIndex);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPlanExplicitBarrierMask,
        (LONG)command->explicit_barrier_mask);
    for (index = 0u; index < AGXW_RENDER_DIAG_BARRIER_KIND_COUNT; index++) {
        uint32_t source_pipe = index == 0u ? 1u : 2u;
        uint32_t source_slot = NTASI_AGX_QUEUE_NO_SLOT;
        uint32_t source_target = 0u;
        uint32_t driver_stamp = 0u;
        uint32_t firmware_stamp = 0u;
        NTSTATUS stamp_status = STATUS_NOT_FOUND;

        (void)InterlockedExchange(
            &Adapter->SubmitRenderPlanExplicitBarrierIndex[index],
            (LONG)command->explicit_barrier_index[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceOwnerQueue[index],
            (LONG)Transaction->reservation.queue_id);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceOwnerGeneration[index],
            (LONG)Transaction->reservation.queue_generation);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourcePipe[index],
            (LONG)source_pipe);
        if ((command->explicit_barrier_mask & (1u << index)) != 0u) {
            uint16_t source_index =
                command->explicit_barrier_index[index];

            if (source_index == 0u) {
                if (Transaction->reservation.prior_event_valid[index]) {
                    source_slot =
                        Transaction->reservation.prior_event_slot[index];
                    source_target =
                        Transaction->reservation.prior_event_stamp[index];
                }
            } else {
                source_slot =
                    Transaction->reservation.event_slot[source_pipe];
                source_target = AgxwSubmitDiagStampAdvance(
                    Transaction->reservation.start_stamp[source_pipe],
                    source_index);
            }
            if (source_slot < NTASI_AGX_EVENT_SLOT_COUNT) {
                stamp_status = AgxwQueueDiagReadEventStampPairLocked(
                    Adapter, source_slot, &driver_stamp, &firmware_stamp);
            } else {
                stamp_status = STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceSlot[index],
            (LONG)source_slot);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceTargetStamp[index],
            (LONG)source_target);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceStampStatus[index],
            (LONG)stamp_status);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceDriverStamp[index],
            (LONG)driver_stamp);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceFirmwareStamp[index],
            (LONG)firmware_stamp);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationPipe[index],
            (LONG)(((command->explicit_barrier_mask & (1u << index)) != 0u) ?
                0u : UINT32_MAX));
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationSlot[index],
            (LONG)(((command->explicit_barrier_mask & (1u << index)) != 0u) ?
                Transaction->reservation.event_slot[0] :
                NTASI_AGX_QUEUE_NO_SLOT));
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationStartStamp[index],
            (LONG)Transaction->reservation.start_stamp[0]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationTargetStamp[index],
            (LONG)Transaction->reservation.target_stamp[0]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationBarrierStamp[index],
            (LONG)Transaction->materialized.commands[CommandIndex].stamp[0]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderInitPredictionValid,
        (LONG)InitPredictionValid);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderInitPredicted, (LONG)InitPredicted);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderInitActualMaskLow,
        &Adapter->SubmitRenderInitActualMaskHigh, ActualInitMask);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderInitEmitted,
        Memory->commands[CommandIndex].emit_init_buffer ? 1 : 0);
    for (index = 0u; index < NTASI_AGX_QUEUE_PIPE_COUNT; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderReservedRingCount[index],
            (LONG)Transaction->reservation.command_count[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderMaterializedRingCount[index],
            (LONG)Transaction->materialized.ring_count[index]);
    }
    for (index = 0u;
         index < AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT; index++) {
        uint64_t dva = index < Transaction->materialized.ring_count[0] ?
            Transaction->materialized.ring_dva[0][index] : 0u;

        (void)InterlockedExchange(
            &Adapter->SubmitRenderVertexRingRole[index],
            (LONG)AgxwSubmitDiagRenderRingRole(
                Bindings, (uint16_t)CommandIndex, dva));
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderVertexRingDvaLow[index],
            &Adapter->SubmitRenderVertexRingDvaHigh[index], dva);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderSchedulerFenceLow,
        &Adapter->SubmitRenderSchedulerFenceHigh, SchedulerFence);
}

static VOID AgxwSubmitDiagCaptureRenderMaterializedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ const struct agxw_submit_transaction *Transaction,
    uint64_t SchedulerFence, uint32_t InitPredictionValid,
    uint32_t InitPredicted, uint64_t ActualInitMask)
{
    static const uint16_t zero_role[AGXW_RENDER_DIAG_ZERO_ROLE_COUNT] = {
        NTASI_AGX_MEMORY_CONTROL_WORD,
        NTASI_AGX_MEMORY_USER_BUFFER,
        NTASI_AGX_MEMORY_TVB_TILEMAP,
        NTASI_AGX_MEMORY_TVB_HEAPMETA,
        NTASI_AGX_MEMORY_RENDER_PREEMPT,
        NTASI_AGX_MEMORY_CLUSTER_TILEMAPS,
        NTASI_AGX_MEMORY_CLUSTER_META,
    };
    struct ntasi_agx_submission_binding vertex_work;
    struct ntasi_agx_submission_binding fragment_work;
    struct ntasi_agx_submission_binding vertex_micro;
    struct ntasi_agx_submission_binding fragment_micro;
    struct ntasi_agx_submission_binding scene;
    struct ntasi_agx_submission_binding tilemap;
    struct ntasi_agx_submission_binding heapmeta;
    struct ntasi_agx_submission_binding preempt;
    struct ntasi_agx_submission_binding binding;
    const struct ntasi_agx_submission_binding_set *bindings;
    const struct ntasi_kmd_uapi_cmd_render *render = NULL;
    const struct ntasi_agx_submission_command_memory *command_memory = NULL;
    uint64_t pointer[AGXW_RENDER_DIAG_POINTER_COUNT];
    uint64_t pipeline_dva = 0u;
    uint64_t fragment_pipeline_dva = 0u;
    uint64_t ppp_dva[3] = { 0u, 0u, 0u };
    uint32_t ppp_words[3] = { 0u, 0u, 0u };
    uint32_t pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t bg_pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t eot_pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t fragment_pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t ppp2_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t eot_pbe_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t vdm_word[AGXW_RENDER_DIAG_VDM_WORDS];
    uint64_t vertex_uniform[2] = { 0u, 0u };
    uint64_t fragment_uniform[2] = { 0u, 0u };
    uint32_t command_index = 0u;
    uint32_t index;
    int copy_status;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL ||
        Memory == NULL || Backing == NULL || Transaction == NULL)
        return;
    /* The single most expensive capture in the driver: ~250 words across the
     * VDM stream, six pipeline/PBE roles and both work/micro heads, plus the
     * render topology tail.  Gating this also gates every nested
     * AgxwSubmitDiagCaptureRenderBlock and the topology record. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type == NTASI_KMD_UAPI_CMD_RENDER) {
            command_index = index;
            render = &Plan->commands[index].payload.render;
            break;
        }
    }
    if (render == NULL || command_index >= Memory->command_count)
        return;
    command_memory = &Memory->commands[command_index];
    bindings = AgxwQueueSubmitBackingBindingsLocked(Backing);
    if (bindings == NULL)
        return;

    RtlZeroMemory(&vertex_work, sizeof(vertex_work));
    RtlZeroMemory(&fragment_work, sizeof(fragment_work));
    RtlZeroMemory(&vertex_micro, sizeof(vertex_micro));
    RtlZeroMemory(&fragment_micro, sizeof(fragment_micro));
    RtlZeroMemory(&scene, sizeof(scene));
    RtlZeroMemory(&tilemap, sizeof(tilemap));
    RtlZeroMemory(&heapmeta, sizeof(heapmeta));
    RtlZeroMemory(&preempt, sizeof(preempt));
    if (ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_VERTEX_WORK, &vertex_work) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_FRAGMENT_WORK, &fragment_work) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_VERTEX_MICROSEQ, &vertex_micro) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ, &fragment_micro) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_SCENE, &scene) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_TVB_TILEMAP, &tilemap) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_TVB_HEAPMETA, &heapmeta) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_RENDER_PREEMPT, &preempt) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK)
        return;

    /* This used to be a first-render-only record.  That made every desktop
     * TDR after the first frame opaque: retained restart rebuilt the queue
     * store before a debugger could recover the failing work item.  Publish
     * zero while replacing the complete record, then publish the exact
     * rolling submit generation last.  DeviceLock serializes writers; a
     * crash therefore preserves either a complete latest render or the
     * explicit zero/incomplete sentinel. */
    (void)InterlockedExchange(&Adapter->SubmitRenderGeneration, 0);
    KeMemoryBarrier();

    (void)InterlockedExchange(
        &Adapter->SubmitRenderVmId, (LONG)View->VmId);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderQueueId, (LONG)View->ContextId);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPipeMask,
        (LONG)Transaction->reservation.pipe_mask);
    for (index = 0u; index < 3u; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderEventSlot[index],
            (LONG)Transaction->reservation.event_slot[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderStartStamp[index],
            (LONG)Transaction->reservation.start_stamp[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderTargetStamp[index],
            (LONG)Transaction->reservation.target_stamp[index]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderFlags, (LONG)render->flags);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderIspZlsPixels,
        (LONG)render->isp_zls_pixels);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderVdmBaseLow,
        &Adapter->SubmitRenderVdmBaseHigh,
        render->vdm_ctrl_stream_base);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderVertexHelperBinary,
        (LONG)render->vertex_helper.binary);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderVertexHelperCfg,
        (LONG)render->vertex_helper.cfg);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderVertexHelperDataLow,
        &Adapter->SubmitRenderVertexHelperDataHigh,
        render->vertex_helper.data);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderFragmentHelperBinary,
        (LONG)render->fragment_helper.binary);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderFragmentHelperCfg,
        (LONG)render->fragment_helper.cfg);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderFragmentHelperDataLow,
        &Adapter->SubmitRenderFragmentHelperDataHigh,
        render->fragment_helper.data);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBgUsc, (LONG)render->bg.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBgRsrcSpec, (LONG)render->bg.rsrc_spec);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderEotUsc, (LONG)render->eot.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderEotRsrcSpec, (LONG)render->eot.rsrc_spec);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialBgUsc,
        (LONG)render->partial_bg.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialBgRsrcSpec,
        (LONG)render->partial_bg.rsrc_spec);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialEotUsc,
        (LONG)render->partial_eot.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialEotRsrcSpec,
        (LONG)render->partial_eot.rsrc_spec);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderDepthBaseLow,
        &Adapter->SubmitRenderDepthBaseHigh, render->depth.base);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderDepthStride, (LONG)render->depth.stride);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderStencilBaseLow,
        &Adapter->SubmitRenderStencilBaseHigh, render->stencil.base);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderStencilStride, (LONG)render->stencil.stride);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderZlsCtrlLow,
        &Adapter->SubmitRenderZlsCtrlHigh, render->zls_ctrl);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderWidthPx, (LONG)render->width_px);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderHeightPx, (LONG)render->height_px);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderLayers, (LONG)render->layers);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderSamples, (LONG)render->samples);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderSampleSizeB, (LONG)render->sample_size_B);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderUscBaseLow,
        &Adapter->SubmitRenderUscBaseHigh, View->UscExecBase);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTvbBlockCount,
        (LONG)View->Buffer.tvb_block_count);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderClustering,
        command_memory->tile_info.clustering ? 1 : 0);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTileCount,
        (LONG)command_memory->tile_info.tiles);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTilesX,
        (LONG)command_memory->tile_info.tiles_x);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTilesY,
        (LONG)command_memory->tile_info.tiles_y);

    pointer[0] = render->vdm_ctrl_stream_base;
    pointer[1] = View->UscExecBase + render->vertex_helper.binary;
    pointer[2] = View->UscExecBase + render->fragment_helper.binary;
    pointer[3] = View->UscExecBase + (render->bg.usc & ~UINT32_C(7));
    pointer[4] = View->UscExecBase + (render->eot.usc & ~UINT32_C(7));
    pointer[5] = View->UscExecBase +
                 (render->partial_bg.usc & ~UINT32_C(7));
    pointer[6] = View->UscExecBase +
                 (render->partial_eot.usc & ~UINT32_C(7));
    pointer[7] = render->vertex_helper.data;
    pointer[8] = render->fragment_helper.data;
    pointer[9] = render->sampler_heap;
    pointer[10] = render->depth.base;
    pointer[11] = render->stencil.base;
    pointer[12] = scene.dva;
    pointer[13] = tilemap.dva;
    pointer[14] = heapmeta.dva;
    pointer[15] = preempt.dva;
    for (index = 0u; index < AGXW_RENDER_DIAG_POINTER_COUNT; index++) {
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;

        if (pointer[index] != 0u)
            walk_status = ntasi_agx_uat_walk(
                &ntasi_agx_uat_params_g13g14, Source->read64,
                Source->context, Source->ttbat_physical, Source->vm_id,
                pointer[index], &physical, &leaf);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderPointerDvaLow[index],
            &Adapter->SubmitRenderPointerDvaHigh[index], pointer[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderPointerWalkStatus[index],
            (LONG)walk_status);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderPointerPhysicalLow[index],
            &Adapter->SubmitRenderPointerPhysicalHigh[index],
            walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    }

    RtlZeroMemory(vdm_word, sizeof(vdm_word));
    copy_status = agxw_dma_copy_from_gpu(
        Source, render->vdm_ctrl_stream_base,
        vdm_word, sizeof(vdm_word), NULL);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderVdmCopyStatus, (LONG)copy_status);
    for (index = 0u; index < AGXW_RENDER_DIAG_VDM_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitRenderVdmWord[index], (LONG)vdm_word[index]);
    if (copy_status == AGXW_DMA_COPY_OK) {
        uint32_t ppp_count = 0u;

        for (index = 0u; index < AGXW_RENDER_DIAG_VDM_WORDS; index++) {
            uint32_t header = vdm_word[index];

            if ((header >> 29) == 2u && (header & (1u << 2)) != 0u) {
                uint32_t at = index + 1u;
                uint32_t payload_words = 0u;
                uint64_t offset;

                if ((header & (1u << 0)) != 0u) {
                    at++;
                    payload_words++;
                }
                if ((header & (1u << 1)) != 0u) {
                    at++;
                    payload_words++;
                }
                if (at < AGXW_RENDER_DIAG_VDM_WORDS) {
                    offset = (uint64_t)(vdm_word[at] & ~UINT32_C(0x3f));
                    if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
                        pipeline_dva = View->UscExecBase + offset;
                }
                if ((header & (1u << 2)) != 0u)
                    payload_words++;
                if ((header & (1u << 3)) != 0u)
                    payload_words++;
                if ((header & (1u << 4)) != 0u)
                    payload_words++;
                if ((header & (1u << 5)) != 0u)
                    payload_words++;
                if ((header & (1u << 7)) != 0u)
                    payload_words++;
                if (payload_words < AGXW_RENDER_DIAG_VDM_WORDS - index)
                    index += payload_words;
                continue;
            }
            if ((header >> 29) == 0u &&
                ((header >> 8) & 0xffu) != 0u &&
                index + 1u < AGXW_RENDER_DIAG_VDM_WORDS &&
                ppp_count < 3u) {
                ppp_dva[ppp_count] =
                    ((uint64_t)(header & 0xffu) << 32) |
                    (uint64_t)vdm_word[index + 1u];
                ppp_words[ppp_count] = (header >> 8) & 0xffu;
                ppp_count++;
                index++;
            }
        }
    }
    AgxwSubmitDiagCaptureRenderBlock(
        Adapter, Source, 0u, pipeline_dva,
        AGXW_RENDER_DIAG_BLOCK_WORDS, pipeline_word);
    AgxwSubmitDiagCaptureRenderBlock(
        Adapter, Source, 1u,
        View->UscExecBase +
            (uint64_t)(render->bg.usc & ~UINT32_C(7)),
        AGXW_RENDER_DIAG_BLOCK_WORDS, bg_pipeline_word);
    AgxwSubmitDiagCaptureRenderBlock(
        Adapter, Source, 2u,
        View->UscExecBase +
            (uint64_t)(render->eot.usc & ~UINT32_C(7)),
        AGXW_RENDER_DIAG_BLOCK_WORDS, eot_pipeline_word);
    for (index = 0u; index < 3u; index++)
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 3u + index, ppp_dva[index], ppp_words[index],
            index == 2u ? ppp2_word : NULL);
    {
        uint32_t offset = AgxwSubmitDiagUscShaderOffset(pipeline_word);
        uint64_t dva = 0u;

        (void)AgxwSubmitDiagUscUniformBuffers(
            pipeline_word, vertex_uniform);
        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            dva = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 6u, dva, AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }
    {
        uint32_t offset = AgxwSubmitDiagFragmentPipelineOffset(ppp2_word);

        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            fragment_pipeline_dva = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 7u, fragment_pipeline_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, fragment_pipeline_word);
        (void)AgxwSubmitDiagUscUniformBuffers(
            fragment_pipeline_word, fragment_uniform);
        offset = AgxwSubmitDiagUscShaderOffset(fragment_pipeline_word);
        fragment_pipeline_dva = 0u;
        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            fragment_pipeline_dva = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 8u, fragment_pipeline_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }
    {
        uint64_t root_push = 0u;
        uint64_t cf_bindings = 0u;
        uint32_t offset;

        /* Mesa's current hk_root_descriptor_table push region is at +488;
         * this read-only diagnostic follows the exact UMD layout to prove the
         * vkcube MVP reached GPU-visible memory.  It is not a KMD ABI. */
        if (vertex_uniform[0] != 0u &&
            vertex_uniform[0] <= UINT64_MAX - UINT64_C(488))
            root_push = vertex_uniform[0] + UINT64_C(488);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 9u, root_push,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 10u, vertex_uniform[1],
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 11u, fragment_uniform[1],
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        offset = AgxwSubmitDiagFragmentCfBindingsOffset(ppp2_word);
        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            cf_bindings = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 12u, cf_bindings,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }
    {
        uint32_t bg_shader_offset =
            AgxwSubmitDiagUscShaderOffset(bg_pipeline_word);
        uint32_t eot_shader_offset =
            AgxwSubmitDiagUscShaderOffset(eot_pipeline_word);
        uint64_t bg_shader_dva = 0u;
        uint64_t eot_shader_dva = 0u;
        uint64_t eot_pbe_dva =
            AgxwSubmitDiagUscTextureBuffer(eot_pipeline_word);
        uint64_t eot_pbe_target;

        /* Slots 13..18 are deliberately pre-publication state.  The post-
         * completion summary has dedicated fields and must not overwrite the
         * only evidence available when a fragment job hangs before retiring. */
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 13u,
            View->UscExecBase +
                (uint64_t)(render->bg.usc & ~UINT32_C(7)),
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 14u,
            View->UscExecBase +
                (uint64_t)(render->eot.usc & ~UINT32_C(7)),
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        if (bg_shader_offset != 0u &&
            View->UscExecBase <= UINT64_MAX - bg_shader_offset)
            bg_shader_dva = View->UscExecBase + bg_shader_offset;
        if (eot_shader_offset != 0u &&
            View->UscExecBase <= UINT64_MAX - eot_shader_offset)
            eot_shader_dva = View->UscExecBase + eot_shader_offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 15u, bg_shader_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 16u, eot_shader_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 17u, eot_pbe_dva, 6u, eot_pbe_word);
        eot_pbe_target = AgxwSubmitDiagPbeTarget(eot_pbe_word);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 18u, eot_pbe_target,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        if (Adapter->DisplayScanoutCaps.width != 0u &&
            Adapter->DisplayScanoutCaps.height != 0u &&
            render->width_px >= Adapter->DisplayScanoutCaps.width &&
            render->width_px <= Adapter->DisplayScanoutCaps.width + 64u &&
            render->height_px >= Adapter->DisplayScanoutCaps.height &&
            render->height_px <= Adapter->DisplayScanoutCaps.height + 64u) {
            uint64_t target_physical = 0u;
            uint64_t target_leaf = 0u;
            int target_walk = NTASI_AGX_UAT_ERR_ARGUMENT;

            if (eot_pbe_target != 0u) {
                target_walk = ntasi_agx_uat_walk(
                    &ntasi_agx_uat_params_g13g14, Source->read64,
                    Source->context, Source->ttbat_physical, Source->vm_id,
                    eot_pbe_target, &target_physical, &target_leaf);
            }
            AGXW_UNUSED(target_leaf);
            (void)InterlockedIncrement(&Adapter->FullscreenRenderCount);
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderGeneration,
                InterlockedCompareExchange(
                    &Adapter->SubmitDiagGeneration, 0, 0));
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderWidth, (LONG)render->width_px);
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderHeight, (LONG)render->height_px);
            AgxwSubmitDiagStore64(
                &Adapter->FullscreenRenderTargetDvaLow,
                &Adapter->FullscreenRenderTargetDvaHigh,
                eot_pbe_target);
            AgxwSubmitDiagStore64(
                &Adapter->FullscreenRenderTargetPaLow,
                &Adapter->FullscreenRenderTargetPaHigh,
                target_walk == NTASI_AGX_UAT_OK ? target_physical : 0u);
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderTargetWalkStatus,
                (LONG)target_walk);
            {
                LONG render_serial = AgxwSubmitDiagRecordFullscreenRender(
                    Adapter,
                    (uint32_t)InterlockedCompareExchange(
                        &Adapter->SubmitDiagGeneration, 0, 0),
                    render->width_px, render->height_px, eot_pbe_target,
                    target_walk == NTASI_AGX_UAT_OK ? target_physical : 0u,
                    target_walk);

                if (target_walk == NTASI_AGX_UAT_OK) {
                    AgxwQueueSubmitBackingSetFullscreenDiagnosticLocked(
                        Backing, (uint32_t)render_serial, target_physical);
                }
            }
        }
    }
    {
        const struct ntasi_agx_submit_attachment_set *fragment_set =
            &Plan->commands[command_index].attachments[1];
        uint32_t words[AGXW_RENDER_DIAG_ATTACHMENT_WORDS];
        uint64_t dva = 0u;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        uint32_t cache_lines = 0u;
        uint32_t attributes = 0u;
        int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
        int attachment_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;

        RtlZeroMemory(words, sizeof(words));
        if (fragment_set->count != 0u) {
            dva = fragment_set->items[0].address;
            cache_lines = fragment_set->items[0].cache_lines;
            attributes =
                (uint32_t)fragment_set->items[0].unk_c |
                ((uint32_t)fragment_set->items[0].unk_e << 16);
            if (dva != 0u) {
                walk_status = ntasi_agx_uat_walk(
                    &ntasi_agx_uat_params_g13g14, Source->read64,
                    Source->context, Source->ttbat_physical, Source->vm_id,
                    dva, &physical, &leaf);
                attachment_copy_status = agxw_dma_copy_from_gpu(
                    Source, dva, words, sizeof(words), NULL);
            }
        }
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentCount,
            (LONG)fragment_set->count);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderFragmentAttachmentDvaLow,
            &Adapter->SubmitRenderFragmentAttachmentDvaHigh, dva);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentCacheLines,
            (LONG)cache_lines);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentFlags,
            (LONG)attributes);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentWalkStatus,
            (LONG)walk_status);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderFragmentAttachmentPhysicalLow,
            &Adapter->SubmitRenderFragmentAttachmentPhysicalHigh,
            walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderFragmentAttachmentLeafLow,
            &Adapter->SubmitRenderFragmentAttachmentLeafHigh,
            walk_status == NTASI_AGX_UAT_OK ? leaf : 0u);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentCopyStatus,
            (LONG)attachment_copy_status);
        for (index = 0u; index < AGXW_RENDER_DIAG_ATTACHMENT_WORDS;
             index++) {
            (void)InterlockedExchange(
                &Adapter->SubmitRenderFragmentAttachmentWord[index],
                (LONG)words[index]);
        }
    }
    for (index = 0u; index < AGXW_RENDER_DIAG_ZERO_ROLE_COUNT; index++) {
        uint32_t first_nonzero = UINT32_MAX - 1u;

        RtlZeroMemory(&binding, sizeof(binding));
        if (ntasi_agx_submission_binding_find(
                bindings, (uint16_t)command_index, zero_role[index],
                &binding) == NTASI_AGX_SUBMISSION_BINDINGS_OK)
            first_nonzero = AgxwSubmitDiagFirstNonzero(&binding);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderZeroFirstNonzero[index],
            (LONG)first_nonzero);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderVertexWorkDvaLow,
        &Adapter->SubmitRenderVertexWorkDvaHigh, vertex_work.dva);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderFragmentWorkDvaLow,
        &Adapter->SubmitRenderFragmentWorkDvaHigh, fragment_work.dva);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderTdrFragmentMicroDvaLow,
        &Adapter->SubmitRenderTdrFragmentMicroDvaHigh,
        fragment_micro.dva);
    (void)InterlockedExchange(&Adapter->SubmitRenderTdrGeneration, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrProgressStatus, (LONG)STATUS_PENDING);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentAttachmentCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentCountCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentFinalizeCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderVertexWorkHead, &vertex_work, 0u,
        AGXW_RENDER_DIAG_WORK_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderFragmentWorkHead, &fragment_work, 0u,
        AGXW_RENDER_DIAG_WORK_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderVertexMicroHead, &vertex_micro, 0u,
        AGXW_RENDER_DIAG_MICRO_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderFragmentMicroHead, &fragment_micro, 0u,
        AGXW_RENDER_DIAG_MICRO_HEAD_WORDS);
    AgxwSubmitDiagCaptureRenderTopologyLocked(
        Adapter, Plan, Memory, bindings, Transaction, command_index,
        SchedulerFence, InitPredictionValid, InitPredicted, ActualInitMask);
    KeMemoryBarrier();
    {
        LONG generation = InterlockedCompareExchange(
            &Adapter->SubmitDiagGeneration, 0, 0);

        (void)InterlockedExchange(
            &Adapter->SubmitRenderGeneration,
            generation > 0 ? generation : 1);
    }
}

static NTSTATUS AgxwSubmitCaptureLastRenderTdrCoreLocked(
    PAGXW_ADAPTER Adapter, BOOLEAN FirmwareHaltProven)
{
    uint32_t work_tail[AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS];
    uint32_t attachment[AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS];
    uint32_t attachment_count = 0u;
    uint32_t finalize_has_attachments = 0u;
    uint64_t work_dva;
    uint64_t micro_dva;
    LONG generation;
    uint32_t vm_id;
    uint32_t index;
    NTSTATUS progress_status;
    int work_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int attachment_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int count_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int finalize_status = AGXW_DMA_COPY_ERR_ARGUMENT;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    /* TDR-time forensics: four physical GPU reads of firmware-owned work
     * bytes.  Not on the hot path, but it is still diagnostics, and OFF means
     * off.  It also reads SubmitRender* fields the seed has already stamped
     * "not captured", so running it below FULL would only record the
     * sentinel. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(
            &Adapter->SubmitRenderTdrGeneration, 0, 0) != 0)
        return STATUS_SUCCESS;
    /* Firmware-owned work bytes are stable only after the bounded recovery
     * halt handshake or physical ASC STOP.  Do not turn an early Reset entry
     * into a racy context-0 read merely to collect diagnostics. */
    if (!FirmwareHaltProven &&
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0)
        return STATUS_DEVICE_BUSY;
    generation = InterlockedCompareExchange(
        &Adapter->SubmitRenderGeneration, 0, 0);
    vm_id = (uint32_t)InterlockedCompareExchange(
        &Adapter->SubmitRenderVmId, 0, 0);
    work_dva =
        (uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderFragmentWorkDvaLow, 0, 0) |
        ((uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderFragmentWorkDvaHigh, 0, 0) << 32);
    micro_dva =
        (uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderTdrFragmentMicroDvaLow, 0, 0) |
        ((uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderTdrFragmentMicroDvaHigh, 0, 0) << 32);
    if (generation <= 0 || vm_id == 0u ||
        vm_id >= AGXW_VM_CONTEXT_COUNT || work_dva == 0u ||
        micro_dva == 0u)
        return STATUS_NOT_FOUND;

    (void)InterlockedExchange(&Adapter->SubmitRenderTdrGeneration, 0);
    /* Freeze what this capture is about to read, and how much ledger there is
     * to read it from.  Without both, a NOT_RETAINED/RANGE result cannot be
     * attributed: the separate SubmitRenderFragmentWorkDva* pair belongs to
     * the most recent render and keeps moving after the capture. */
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkDvaLow, (LONG)(uint32_t)work_dva);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkDvaHigh,
        (LONG)(uint32_t)(work_dva >> 32));
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrRetainedBackingCount,
        (LONG)AgxwQueueCountRetainedSubmissionsLocked(Adapter));
    RtlZeroMemory(work_tail, sizeof(work_tail));
    RtlZeroMemory(attachment, sizeof(attachment));

    progress_status = AgxwQueueCaptureCompletionProgressLocked(
        Adapter, NULL);
    if (work_dva <= UINT64_MAX -
            AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET) {
        work_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_WORK,
            work_dva + AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET,
            work_tail, sizeof(work_tail));
    }
    if (micro_dva <= UINT64_MAX - UINT64_C(0x9c)) {
        attachment_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
            micro_dva + UINT64_C(0x9c), attachment,
            sizeof(attachment));
    }
    if (micro_dva <= UINT64_MAX - UINT64_C(0x19c)) {
        count_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
            micro_dva + UINT64_C(0x19c), &attachment_count,
            sizeof(attachment_count));
    }
    if (micro_dva <= UINT64_MAX - UINT64_C(0x258)) {
        finalize_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
            micro_dva + UINT64_C(0x258),
            &finalize_has_attachments,
            sizeof(finalize_has_attachments));
    }

    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrProgressStatus, (LONG)progress_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkCopyStatus,
        (LONG)work_status);
    for (index = 0u;
         index < AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderTdrFragmentWorkTail[index],
            (LONG)work_tail[index]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentAttachmentCopyStatus,
        (LONG)attachment_status);
    for (index = 0u;
         index < AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderTdrFragmentAttachmentWord[index],
            (LONG)attachment[index]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentCountCopyStatus,
        (LONG)count_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentCount,
        (LONG)attachment_count);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentFinalizeCopyStatus,
        (LONG)finalize_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentFinalizeHasAttachments,
        (LONG)finalize_has_attachments);
    KeMemoryBarrier();
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrGeneration, generation);

    if (!NT_SUCCESS(progress_status))
        return progress_status;
    if (work_status != AGXW_DMA_COPY_OK ||
        attachment_status != AGXW_DMA_COPY_OK ||
        count_status != AGXW_DMA_COPY_OK ||
        finalize_status != AGXW_DMA_COPY_OK)
        return STATUS_DATA_ERROR;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCaptureLastRenderTdrLocked(PAGXW_ADAPTER Adapter)
{
    return AgxwSubmitCaptureLastRenderTdrCoreLocked(Adapter, FALSE);
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCaptureLastRenderFirmwareHaltedLocked(
    PAGXW_ADAPTER Adapter)
{
    return AgxwSubmitCaptureLastRenderTdrCoreLocked(Adapter, TRUE);
}

static NTSTATUS AgxwSubmitScenesRollbackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _Inout_updates_(NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
        uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    _Inout_ uint64_t *SceneMask,
    _Inout_ uint64_t *RebindMask)
{
    uint32_t index;
    NTSTATUS status;

    if (Adapter == NULL || View == NULL || SceneSlot == NULL ||
        SceneMask == NULL || RebindMask == NULL)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++) {
        uint64_t bit = UINT64_C(1) << index;

        if ((*SceneMask & bit) == 0u)
            continue;
        status = AgxwQueueSceneCompleteLocked(
            Adapter, View->ContextId, View->QueueGeneration,
            SceneSlot[index]);
        if (!NT_SUCCESS(status))
            return status;
        *SceneMask &= ~bit;
        SceneSlot[index] = UINT32_MAX;
    }
    if (*RebindMask != 0u) {
        status = AgxwQueueSceneInvalidateLocked(
            Adapter, View->ContextId, View->QueueGeneration);
        if (!NT_SUCCESS(status))
            return status;
        *RebindMask = 0u;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitSchedulerPacket(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    _Out_ BOOLEAN *Handled)
{
    AGXW_SUBMIT_CONTEXT_VIEW view;
    BOOLEAN pure_paging;
    BOOLEAN fault;
    NTSTATUS status;

    if (Handled != NULL)
        *Handled = FALSE;
    if (Adapter == NULL || Submit == NULL || Handled == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Submit->Flags.Paging && !Submit->Flags.ContextSwitch)
        return STATUS_SUCCESS;
    *Handled = TRUE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    pure_paging = Submit->Flags.Paging &&
                  !Submit->Flags.ContextSwitch;
    if (pure_paging) {
        /*
         * Paging packets are scheduler-owned.  In particular, dxgmms2 is
         * free to carry incidental command flags (for example
         * NullRendering) in addition to Paging.  Requiring Flags.Value to
         * equal a locally reconstructed one-bit value turns a valid paging
         * packet into a silent no-op: the public DDI must still return
         * SUCCESS, but no DMA_COMPLETED is queued and the paging-queue fence
         * can never advance.  The operation was already validated and
         * completed by BuildPagingBuffer, so only the semantic discriminator
         * matters here.
         */
    } else if (Submit->Flags.ContextSwitch) {
        if (Submit->hContext == NULL)
            return STATUS_INVALID_PARAMETER;
        if (Submit->DmaBufferSize != 0u)
            return STATUS_INVALID_PARAMETER;
    } else if (Submit->DmaBufferSize <= sizeof(struct agxw_dma_header) ||
               Submit->DmaBufferSize >
                   AGXW_MAX_CMDBUF_BYTES +
                       sizeof(struct agxw_dma_header) ||
               Submit->DmaBufferVirtualAddress == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Dxgmms2 submits the CPU-completed WDDM2 paging token through the
     * virtual DDI, not the legacy SubmitCommand callback. No GPU context or
     * command fetch is involved: retain the scheduler fence and let the DPC
     * report it terminal. Do not reject incidental buffer/private fields;
     * dxgkrnl owns their exact shape and BuildPagingBuffer already validated
     * and completed the operation. */
    if (pure_paging) {
        /* VA-interlock triage census: every scheduler paging packet and its
         * fence, so a missing packet after a zero-page UPDATE_PAGE_TABLE is
         * distinguishable from a packet whose completion never delivered. */
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (void)InterlockedIncrement(&Adapter->VaDiagPagingVirtCount);
            (void)InterlockedExchange(
                &Adapter->VaDiagPagingVirtLastFence,
                (LONG)Submit->SubmissionFenceId);
            /* VaDiagDirty is what schedules the registry flush of the whole
             * AgxwVa* census.  Leaving it set with diagnostics off would keep
             * paying for ~40 ZwSetValueKey calls per context create. */
            (void)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        }
        (void)InterlockedIncrement(&Adapter->SubmissionPublicationInFlight);
        /* An unexpected node/engine on a CPU-completed paging token is NOT a
         * GPU fault.
         *
         * Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to reset the
         * adapter, so answering "I did not recognise this packet shape" with a
         * fault is a mandatory, self-inflicted TDR.  Measured 2026-08-19 with
         * driver 0.1.580: completion_fault_reports 2, first fault fence 91
         * reason FAULT_TRANSPORT, while every work queue was drained, every
         * submission notified, and tdr_fence_census_outstanding was 0 --
         * nothing was hung.  query_engine_status_count 0 confirms dxgkrnl
         * never even asked whether the engine was responsive; it did not need
         * to, because this driver had already declared a fault.
         *
         * BuildPagingBuffer already performed the operation on the CPU, so the
         * packet IS complete regardless of which node dxgkrnl labelled it
         * with, and this driver exposes exactly one node.  Report it complete
         * and count the shape instead.  The same lesson as the comment above:
         * dxgkrnl owns the packet's exact shape, not this driver. */
        fault = FALSE;
        if ((Submit->NodeOrdinal != AGXW_NODE_3D ||
             Submit->EngineOrdinal != 0u) &&
            AgxwDiagnosticsCountersEnabled(Adapter)) {
            (void)InterlockedIncrement(
                &Adapter->PagingUnexpectedNodeCount);
            (void)InterlockedExchange(
                &Adapter->PagingUnexpectedNodeLast,
                (LONG)Submit->NodeOrdinal);
            (void)InterlockedExchange(
                &Adapter->PagingUnexpectedEngineLast,
                (LONG)Submit->EngineOrdinal);
        }
        status = AgxwCompletionEnqueuePagingFence(
            Adapter, Submit->SubmissionFenceId, fault) ?
                 STATUS_SUCCESS : STATUS_DEVICE_BUSY;
        if (AgxwCompletionPublicationRelease(Adapter) < 0) {
            (void)InterlockedExchange(
                &Adapter->SubmissionPublicationInFlight, 0);
            AgxwSubmitNotePoison(Adapter, 11);
            status = STATUS_DEVICE_HARDWARE_ERROR;
        }
        return status;
    }

    RtlZeroMemory(&view, sizeof(view));
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(&Adapter->MailboxPoisoned, 0, 0) != 0 ||
        Adapter->Stopping || !Adapter->Started ||
        !Adapter->HardwarePrepared || !Adapter->FirmwareBooted ||
        !Adapter->ContextBackendInstalled) {
        status = STATUS_DEVICE_NOT_READY;
        goto unlock;
    }
    status = AgxwResolveSubmitContextLocked(
        Submit->hContext, Adapter, &view);
    if (!NT_SUCCESS(status))
        goto unlock;
    (void)InterlockedIncrement(&Adapter->SubmissionPublicationInFlight);
    /* Context-switch packets contain no GPU DMA and retire at the scheduler
     * boundary.  Nonpaging resubmissions never reach this branch: the public
     * DDI clears only their scheduler marker and executes the original DMA
     * through normal materialization/publication. */
    fault = FALSE;
    status = AgxwCompletionEnqueueImmediateFence(
        Adapter, Submit->SubmissionFenceId, fault) ?
             STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    if (AgxwCompletionPublicationRelease(Adapter) < 0) {
        (void)InterlockedExchange(
            &Adapter->SubmissionPublicationInFlight, 0);
        AgxwSubmitNotePoison(Adapter, 12);
        status = STATUS_DEVICE_HARDWARE_ERROR;
    }
unlock:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

static BOOLEAN AgxwSubmitCddPrivateRecordValid(
    _In_ const AGXW_CDD_DMA_PRIVATE *Record)
{
    if (Record == NULL || Record->Magic != AGXW_CDD_DMA_MAGIC ||
        Record->Version != AGXW_CDD_DMA_VERSION ||
        Record->StructSize != sizeof(*Record) ||
        (Record->Flags != AGXW_CDD_DMA_FLAG_BLT &&
         Record->Flags != AGXW_CDD_DMA_FLAG_COLOR_FILL) ||
        Record->RectCount == 0u ||
        Record->RectCount > AGXW_CDD_PRESENT_MAX_RECTS ||
        Record->DestinationAllocation == NULL ||
        (Record->Flags == AGXW_CDD_DMA_FLAG_BLT &&
         Record->SourceAllocation == NULL) ||
        (Record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL &&
         Record->SourceAllocation != NULL)) {
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN AgxwSubmitCddContextValid(
    _In_ PAGXW_ADAPTER Adapter, _In_ PAGXW_CONTEXT Context)
{
    return Adapter != NULL && Context != NULL &&
           Context->Magic == AGXW_CONTEXT_MAGIC &&
           Context->Adapter == Adapter && Context->InternalContext &&
           Context->GdiContext && Context->Device != NULL &&
           Context->Device->Magic == AGXW_DEVICE_MAGIC &&
           Context->Device->Adapter == Adapter &&
           Context->Device->GdiDevice;
}

static NTSTATUS AgxwSubmitCddPresentPacket(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    _Out_ BOOLEAN *Handled)
{
    PAGXW_CONTEXT context;
    PAGXW_CDD_DMA_PRIVATE record;
    AGXW_DISPLAY_ALLOCATION_VIEW destination_view;
    BOOLEAN execute_record = FALSE;
    BOOLEAN rollover_packet = FALSE;
    BOOLEAN record_packet = FALSE;
    BOOLEAN record_terminal = FALSE;
    BOOLEAN failure_recorded = FALSE;
    BOOLEAN referenced = FALSE;
    BOOLEAN diagnostic = FALSE;
    NTSTATUS status;
    NTSTATUS execute_status = STATUS_INVALID_PARAMETER;

    if (Handled != NULL)
        *Handled = FALSE;
    if (Adapter == NULL || Submit == NULL || Handled == NULL ||
        !Submit->Flags.Present)
        return STATUS_INVALID_PARAMETER;
    context = (PAGXW_CONTEXT)Submit->hContext;
    if (!AgxwSubmitCddContextValid(Adapter, context))
        return STATUS_INVALID_PARAMETER;
    *Handled = TRUE;

    /* A failed Present build leaves the current GDI DMA pool empty. Dxgmms2
     * still submits that zero-length rollover token before retrying Present
     * with a fresh buffer. It is scheduler-owned work with no GPU access and
     * must retire normally; returning INVALID_PARAMETER here is an immediate
     * VIDEO_SCHEDULER_INTERNAL_ERROR (0x119/arg1=2). */
    /* CLASSIFY BY THE RECORD, NOT BY THE DMA LENGTH.
     *
     * The rollover test used to run FIRST and keyed purely on
     * DmaBufferSize == 0, before the private record was ever examined -- and
     * it is the ONLY exit in this function that touches neither the executed
     * counter nor the failure counter.  A CPU-only CDD present legitimately
     * carries a zero-length DMA buffer (DXGKARG_SUBMITCOMMANDVIRTUAL has only
     * DmaBufferVirtualAddress and DmaBufferSize; there are no GPU commands to
     * describe), so every such present was swallowed in complete silence.
     *
     * MEASURED 0.1.596/0.1.597 on a live desktop: CDD_PRESENT entry=8 blt=8
     * accepted=8 with executed=0 AND failures=0, copy=0/0, and every content
     * counter still at its RtlZeroMemory value because the samplers live
     * inside the copy loop that never ran.  LEGACY_SUBMIT entries=0 proved the
     * packets arrive here on the virtual path rather than the legacy one.  The
     * user-visible symptom was a desktop that rendered in patches: the blts
     * that happened to carry a marker-sized buffer executed, the rest -- the
     * majority -- were dropped.
     *
     * A rollover token is DEFINED by carrying no executable record, so test
     * for that instead.  The State CAS below is already one-shot, so a token
     * that reuses a stale private buffer cannot re-run a finished blt. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
               (Submit->Flags.Value &
                ~(UINT32_C(0x2) | UINT32_C(0x80))) == 0u &&
               Submit->NodeOrdinal == AGXW_NODE_3D &&
               Submit->EngineOrdinal == 0u &&
               (Submit->DmaBufferSize == sizeof(AGXW_CDD_DMA_MARKER) ||
                Submit->DmaBufferSize == 0u) &&
               (Submit->DmaBufferUmdPrivateDataSize == 0u ||
                Submit->DmaBufferUmdPrivateDataSize ==
                    sizeof(AGXW_CDD_DMA_PRIVATE)) &&
               Submit->DmaBufferPrivateDataSize ==
                   sizeof(AGXW_CDD_DMA_PRIVATE) &&
               Submit->pDmaBufferPrivateData != NULL) {
        record_packet = TRUE;
        record = (PAGXW_CDD_DMA_PRIVATE)
            Submit->pDmaBufferPrivateData;
        if (AgxwSubmitCddPrivateRecordValid(record)) {
            LONG state = InterlockedCompareExchange(
                &record->State, 0, 0);
            NTSTATUS record_status = (NTSTATUS)InterlockedCompareExchange(
                &record->Status, 0, 0);

            if (state == AGXW_CDD_DMA_STATE_PATCHED &&
                NT_SUCCESS(record_status)) {
                record_terminal = TRUE;
            } else if (state == AGXW_CDD_DMA_STATE_BUILT &&
                       record_status == STATUS_PENDING &&
                       InterlockedCompareExchange(
                           &record->State, AGXW_CDD_DMA_STATE_FAILED,
                           AGXW_CDD_DMA_STATE_BUILT) ==
                           AGXW_CDD_DMA_STATE_BUILT) {
                /* Windows uses this bounded copy as a transition after it
                 * withdraws a direct primary.  The executor now preflights
                 * the shape, uses a small number of large aperture batches,
                 * and drops work that exceeds its mapping or time budget;
                 * admit the packet so Windows can establish the next direct
                 * presentation chain without reviving the per-row path. */
                execute_record = TRUE;
            }
        }
        /* Nothing executable in it: this really is the zero-length rollover
         * token dxgmms2 emits after a failed Present build.  Retire it exactly
         * as before -- returning INVALID_PARAMETER here is an immediate
         * VIDEO_SCHEDULER_INTERNAL_ERROR (0x119/arg1=2). */
        if (!record_terminal && !execute_record && !failure_recorded &&
            Submit->DmaBufferSize == 0u) {
            record_packet = FALSE;
            rollover_packet = TRUE;
        }
    } else if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
               Submit->Flags.Value == UINT32_C(0x2) &&
               Submit->NodeOrdinal == AGXW_NODE_3D &&
               Submit->EngineOrdinal == 0u &&
               Submit->DmaBufferSize == 0u) {
        /* Rollover token whose private area is absent or the wrong size, so
         * the record branch above could not have looked at it. */
        rollover_packet = TRUE;
    }

    RtlZeroMemory(&destination_view, sizeof(destination_view));
    if (execute_record) {
        BOOLEAN color_fill =
            record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL;

        /* The virtual GDI submission is the first callback after VidMm's
         * explicit Present residency boundary.  It has no patch list.  Run
         * the bounded CPU operation before publishing the scheduler fence;
         * Memory.c uses only pre-existing complete fallback records and never
         * allocates or maps at this boundary. */
        diagnostic = InterlockedCompareExchange(
                         &Adapter->DisplayScanoutMode, 0, 0) ==
                     AGXW_DISPLAY_SCANOUT_UNAVAILABLE;
        /* Reference the destination in EVERY scanout mode.  In
         * bridge/runtime-native mode DWM composes into a honeykrisp-owned
         * primary that was never joined to a scanout donor, so DCP keeps
         * scanning the inherited framebuffer and every executed CDD blit lands
         * in pages the panel never reads (measured 0.1.348: executed=71/71
         * failures=0, refresh=0, SCANOUT_CONTENT byte_or=0x00).
         *
         * The donor join fails upstream of this file: the BO's shared-handle
         * export is refused, so it is never tagged AGXW_ALLOC_SCANOUT_DONOR
         * and ADOPT never latches.  See agx_d3dkmt_bo_export_external(); do not
         * try to fix the symptom here. */
        referenced = AgxwReferenceDisplayAllocation(
            Adapter, record->DestinationAllocation, &destination_view);
        if (!referenced) {
            /* 0xD1A0.... tags a display-reference refusal so it can never be
             * confused with a real NTSTATUS from the copy.  Describing the
             * refusal is itself a walk of the display allocation tables, so it
             * does not run at all with diagnostics off. */
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedExchange(
                    &Adapter->CddPresentDiagnosticRefreshStatus,
                    (LONG)(0xD1A00000u |
                           (AgxwDescribeDisplayAllocationRefusal(
                                Adapter, record->DestinationAllocation) &
                            0xFFFFu)));
            }
            if (diagnostic)
                execute_status = STATUS_INVALID_HANDLE;
        }
        if (!diagnostic || referenced) {
            struct agxw_dma_copy_source cdd_source;
            AGXW_SUBMIT_READ_CONTEXT cdd_read_context;
            const struct agxw_dma_copy_source *cdd_copy_source = NULL;

            /* The CDD blit source is addressed by GPU VA, so give the executor
             * a reader for this context's page tables.  Only the GDI device's
             * VM can translate it. */
            RtlZeroMemory(&cdd_source, sizeof(cdd_source));
            RtlZeroMemory(&cdd_read_context, sizeof(cdd_read_context));
            if (!color_fill && record->SourceVirtualAddress != 0u &&
                context->Device != NULL &&
                Adapter->ResourceInventory.ranges[
                    NTASI_AGX_RESOURCE_TTBS].start != 0u) {
                cdd_read_context.Adapter = Adapter;
                cdd_read_context.VmId = context->Device->VmId;
                cdd_source.read64 = AgxwSubmitRead64;
                cdd_source.read = AgxwSubmitReadPhysical;
                cdd_source.context = &cdd_read_context;
                cdd_source.ttbat_physical =
                    Adapter->ResourceInventory.ranges[
                        NTASI_AGX_RESOURCE_TTBS].start;
                cdd_source.vm_id = context->Device->VmId;
                cdd_copy_source = &cdd_source;

                /*
                 * WHICH ADDRESS SPACE HOLDS THE COMPOSED PIXELS?
                 *
                 * The blit resolves its source purely by GPU VA in this
                 * context's VM -- there is no patch list on the GDI
                 * submission -- and that read SUCCEEDS every time (65/65,
                 * status 0) while returning byte-zero, which is precisely what
                 * translating a valid VA in the WRONG address space looks
                 * like.  Rather than assume, walk the same VA through every
                 * live VM once and record which ones translate it and which
                 * ones hold non-zero bytes.  Read-only, bounded to the first
                 * few blits, and it either names the correct VM or proves the
                 * pixels are in none of them.
                 */
                if (AgxwDiagnosticsCaptureEnabled(Adapter) &&
                    InterlockedIncrement(&Adapter->CddVmSweepCount) <= 4) {
                    struct agxw_dma_copy_source sweep = cdd_source;
                    AGXW_SUBMIT_READ_CONTEXT sweep_context = cdd_read_context;
                    uint32_t vm;

                    sweep.context = &sweep_context;
                    for (vm = 0u; vm < AGXW_VM_MAX_USER_CONTEXTS && vm < 32u;
                         vm++) {
                        UCHAR probe[64];
                        uint64_t failure = 0u;
                        ULONG probe_or = 0u;
                        SIZE_T i;

                        sweep_context.VmId = vm;
                        sweep.vm_id = vm;
                        RtlZeroMemory(probe, sizeof(probe));
                        if (agxw_dma_copy_from_gpu(
                                &sweep, record->SourceVirtualAddress, probe,
                                sizeof(probe), &failure) != AGXW_DMA_COPY_OK)
                            continue;
                        (VOID)InterlockedOr(
                            &Adapter->CddVmTranslateMask, (LONG)(1u << vm));
                        for (i = 0u; i < sizeof(probe); i++)
                            probe_or |= probe[i];
                        if (probe_or != 0u)
                            (VOID)InterlockedOr(
                                &Adapter->CddVmContentMask, (LONG)(1u << vm));
                    }
                    (VOID)InterlockedExchange(
                        &Adapter->CddVmSweepUsedVm,
                        (LONG)context->Device->VmId);
                }
            }
            if (cdd_copy_source != NULL) {
                /* CDD authors this surface with the CPU, and the VA route
                 * reads PHYSICAL memory -- which bypasses dirty write-back
                 * cache lines exactly as AgxwSubmitReadPhysical warns. Without
                 * this the copy succeeds and returns stale/blank bytes. Same
                 * drain the render submit path performs, and for the same
                 * reason. */
                if (AgxwSubmitCddIpiDrainEnabled(Adapter)) {
                    (VOID)KeIpiGenericCall(
                        AgxwSubmitDrainCpuWriteBuffersIpi, 0u);
                }
                KeMemoryBarrier();
            }
            execute_status = AgxwExecuteCddPresent(
                Adapter, color_fill ? NULL : record->SourceAllocation,
                record->DestinationAllocation, record->DestinationRects,
                record->RectCount, &record->SourceRect,
                &record->DestinationRect, record->Color, color_fill,
                color_fill ? 0u : record->SourceVirtualAddress,
                cdd_copy_source);
        }
        if (NT_SUCCESS(execute_status) && referenced) {
            /* Drain again BEFORE reading the destination back.  The drain
             * above exists so the blit's SOURCE read does not miss dirty
             * write-back lines; the publish below has exactly the same hazard
             * on the DESTINATION, which AgxwExecuteCddPresent just wrote with
             * the CPU.  Without this the framebuffer copy reads partially
             * visible bytes and drops rows: measured 0.1.358 on the boot
             * spinner, a solid arc came out with blank rows at y=1532..1534,
             * 1539, 1544 and 1550 -- roughly every fifth row missing -- which
             * is the "torn / blank lines in between" the panel shows. */
            /* Same knob as the source drain above.  The destination was
             * written by THIS thread and the copy helper already issues
             * KeFlushIoBuffers over the destination MDL, so the broadcast is
             * redundant for visibility on a coherent interconnect; it is kept
             * only as an opt-in for the torn-row case it was added for. */
            if (AgxwSubmitCddIpiDrainEnabled(Adapter)) {
                (VOID)KeIpiGenericCall(
                    AgxwSubmitDrainCpuWriteBuffersIpi, 0u);
            }
            KeMemoryBarrier();
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddPresentDiagnosticRefreshCount);
            }
            /* Full-frame publish.  A dirty-rect publish is NOT possible
             * through this helper: AgxwCopyApertureAllocationToBufferLocked
             * resolves the aperture range itself and its NOT_FOUND fallback
             * only engages when the supplied offset is ZERO, so every
             * sub-range call fails at stage 2 with 0xc0000225 regardless of
             * alignment (measured 0.1.361 sub-row 324B, 0.1.362 whole-row
             * 1016064B, 0.1.363 page-aligned 1019904B -- all successes=0).
             * Shrinking the copy would not have fixed the tearing anyway: this
             * writes into the buffer DCP is scanning at 60 Hz, so the CPU-copy
             * path tears by construction.  The real fix is a real flip. */
            /* No CPU publish, ever.  DCP scans the primary's own pages; the
             * only thing the full-frame copy into the inherited framebuffer
             * ever did for a scanned surface was move 23,756,544 bytes into
             * memory nothing displays, and for the surface DCP *is* scanning
             * it wrote underneath an active 60 Hz scanout -- which is why the
             * pre-DWM boot spinner came out in bands with torn rows.  The
             * flip queued below is the publish. */
            execute_status = STATUS_SUCCESS;
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->DisplayCompatCopySkippedCount);
                (VOID)InterlockedExchange(
                    &Adapter->CddPresentDiagnosticRefreshStatus,
                    (LONG)execute_status);
            }
        }
        if (NT_SUCCESS(execute_status)) {
            /* The comment above is right that "the real fix is a real flip",
             * and this is where to ask for one.  A blt present does not change
             * the primary address, so dxgkrnl calls
             * DxgkDdiSetVidPnSourceAddress only at mode set (measured
             * DISPLAY_SCANOUT presents=2/2 against CDD_PRESENT executed=69)
             * and DCP never re-reads the primary.  Queue a flip of the SAME
             * allocation: the flip worker's GetOrMapSurface hits the surface
             * cache, and that path already refreshes a fallback-backed
             * scanout surface before re-presenting.  Advisory -- it never
             * fails the present. */
            PHYSICAL_ADDRESS flip_address;

            flip_address.QuadPart =
                (LONGLONG)record->DestinationApertureOffset;
            (void)AgxwDisplayQueueFlipForBlt(
                Adapter, record->DestinationAllocation, flip_address);
        }
        if (referenced) {
            AgxwDereferenceDisplayAllocation(
                Adapter, destination_view.Allocation);
        }
        if (NT_SUCCESS(execute_status)) {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddPresentPacketExecutedCount);
            }
            (VOID)InterlockedExchange(
                &record->State, AGXW_CDD_DMA_STATE_PATCHED);
            record_terminal = TRUE;
        } else {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddPresentFailureCount);
            }
            (VOID)InterlockedExchange(
                &record->State, AGXW_CDD_DMA_STATE_FAILED);
            failure_recorded = TRUE;
        }
        /* record->Status is the shared terminal the runtime reads: functional,
         * never gated.  CddPresentLastStatus is the adapter's census copy. */
        (VOID)InterlockedExchange(
            &record->Status, (LONG)execute_status);
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedExchange(
                &Adapter->CddPresentLastStatus, (LONG)execute_status);
        }
    }

    /* This packet is a bounded CPU copy/fill request; no GPU command buffer
     * is submitted. A malformed record or a failed compatibility copy is a
     * dropped frame, not evidence of a GPU MMU/engine fault. Preserve the
     * private-record terminal where its header is recognizable, retain the
     * adapter failure census for every rejected shape, and always retire the
     * scheduler packet with a normal DMA_COMPLETED terminal. The .303 live
     * WDDM2 shape carries the same 0x460-byte record in both private-size
     * fields, while older source-backed paths report zero UMD-private bytes. */
    if (!rollover_packet && !record_terminal && !failure_recorded) {
        execute_status = STATUS_INVALID_PARAMETER;
        if (record_packet && record->Magic == AGXW_CDD_DMA_MAGIC &&
            record->Version == AGXW_CDD_DMA_VERSION &&
            record->StructSize == sizeof(*record)) {
            (VOID)InterlockedExchange(
                &record->State, AGXW_CDD_DMA_STATE_FAILED);
            (VOID)InterlockedExchange(
                &record->Status, (LONG)execute_status);
        }
        (VOID)InterlockedIncrement(&Adapter->CddPresentFailureCount);
        (VOID)InterlockedExchange(
            &Adapter->CddPresentLastStatus, (LONG)execute_status);
    }

    /* The Present allocation references retain the GDI context through this
     * callback. Revalidate its adapter/device ownership under DeviceLock and
     * publish exactly one asynchronous scheduler terminal. CPU-only record
     * failures retire normally; only inability to own/queue that terminal is
     * poisonous. No accepted Present can leak an error status across
     * SubmitCommandVirtual's bugcheck-fatal boundary. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (!AgxwSubmitCddContextValid(Adapter, context)) {
        status = STATUS_INVALID_HANDLE;
        goto unlock;
    }
    (void)InterlockedIncrement(&Adapter->SubmissionPublicationInFlight);
    status = AgxwCompletionEnqueueImmediateFence(
        Adapter, Submit->SubmissionFenceId, FALSE) ?
             STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    if (AgxwCompletionPublicationRelease(Adapter) < 0) {
        (void)InterlockedExchange(
            &Adapter->SubmissionPublicationInFlight, 0);
        AgxwSubmitNotePoison(Adapter, 13);
        status = STATUS_DEVICE_HARDWARE_ERROR;
    }
unlock:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitDrainGateAcquire(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || InterlockedCompareExchange(
            &Adapter->SubmitStopping, 0, 0) != 0 ||
        !AgxwTdrSubmitAdmissionOpen(Adapter))
        return FALSE;
    (void)InterlockedIncrement(&Adapter->SubmitInFlight);
    /* Pair the pre-increment test with stop's publish-then-drain sequence. */
    if (InterlockedCompareExchange(
            &Adapter->SubmitStopping, 0, 0) != 0 ||
        !AgxwTdrSubmitAdmissionOpen(Adapter)) {
        (void)InterlockedDecrement(&Adapter->SubmitInFlight);
        return FALSE;
    }
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwSubmitDrainGateRelease(PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL)
        (void)InterlockedDecrement(&Adapter->SubmitInFlight);
}

_Use_decl_annotations_
ULONG AgxwSubmitPreemptAdmissionClose(PAGXW_ADAPTER Adapter)
{
    LONG64 observed;

    if (Adapter == NULL)
        return 0u;
    for (;;) {
        ULONGLONG next;

        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, 0, 0);
        next = agxw_preempt_admission_close((ULONGLONG)observed);
        if (InterlockedCompareExchange64(
                &Adapter->PreemptAdmissionRundown, (LONG64)next,
                observed) == observed) {
            (void)InterlockedIncrement(
                &Adapter->PreemptAdmissionCloseCount);
            KeMemoryBarrier();
            return agxw_preempt_admission_epoch(next);
        }
    }
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptAdmissionAcquire(
    PAGXW_ADAPTER Adapter, ULONG *Epoch)
{
    LONG64 observed;

    if (Epoch != NULL)
        *Epoch = 0u;
    if (Adapter == NULL || Epoch == NULL)
        return FALSE;
    for (;;) {
        ULONGLONG desired;

        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, 0, 0);
        desired = agxw_preempt_admission_acquire((ULONGLONG)observed);
        if (InterlockedCompareExchange64(
                &Adapter->PreemptAdmissionRundown, (LONG64)desired,
                observed) != observed)
            continue;
        *Epoch = agxw_preempt_admission_epoch((ULONGLONG)observed);
        if (!agxw_preempt_admission_is_closed((ULONGLONG)observed)) {
            (void)InterlockedIncrement(
                &Adapter->PreemptAdmissionAcquireCount);
            return TRUE;
        }
        return FALSE;
    }
}

static VOID AgxwSubmitPreemptAdmissionReleaseInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN WakeOnZero)
{
    LONG64 observed;

    if (Adapter == NULL)
        return;
    for (;;) {
        ULONGLONG desired;

        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, 0, 0);
        if (agxw_preempt_admission_references((ULONGLONG)observed) == 0u) {
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionInvariantFailures);
            return;
        }
        desired = agxw_preempt_admission_release((ULONGLONG)observed);
        if (InterlockedCompareExchange64(
                &Adapter->PreemptAdmissionRundown, (LONG64)desired,
                observed) != observed)
            continue;
        if (WakeOnZero &&
            agxw_preempt_admission_references(desired) == 0u &&
            agxw_preempt_admission_is_closed(desired)) {
            (void)InterlockedIncrement(
                &Adapter->PreemptAdmissionReleaseWakeCount);
            (void)AgxwCompletionKickSchedulerWorker(Adapter);
        }
        return;
    }
}

_Use_decl_annotations_
VOID AgxwSubmitPreemptAdmissionRelease(PAGXW_ADAPTER Adapter)
{
    AgxwSubmitPreemptAdmissionReleaseInternal(Adapter, TRUE);
}

static VOID AgxwSubmitPreemptAdmissionReleaseNoWake(
    PAGXW_ADAPTER Adapter)
{
    AgxwSubmitPreemptAdmissionReleaseInternal(Adapter, FALSE);
}

_Use_decl_annotations_
ULONG AgxwSubmitPreemptAdmissionReferenceCount(PAGXW_ADAPTER Adapter)
{
    LONG64 state;

    if (Adapter == NULL)
        return 0u;
    state = InterlockedCompareExchange64(
        &Adapter->PreemptAdmissionRundown, 0, 0);
    return agxw_preempt_admission_references((ULONGLONG)state);
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptAdmissionIsClosed(PAGXW_ADAPTER Adapter)
{
    LONG64 state;

    if (Adapter == NULL)
        return FALSE;
    state = InterlockedCompareExchange64(
        &Adapter->PreemptAdmissionRundown, 0, 0);
    return agxw_preempt_admission_is_closed((ULONGLONG)state) ? TRUE : FALSE;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptAdmissionReopen(
    PAGXW_ADAPTER Adapter, ULONG BoundaryEpoch)
{
    LONG64 observed;

    if (Adapter == NULL)
        return FALSE;
    observed = InterlockedCompareExchange64(
        &Adapter->PreemptAdmissionRundown, 0, 0);
    for (;;) {
        ULONGLONG state = (ULONGLONG)observed;
        ULONGLONG desired;

        if (!agxw_preempt_admission_can_reopen(
                state, BoundaryEpoch,
                InterlockedCompareExchange(
                    &Adapter->PreemptHeldSubmitCount, 0, 0) == 0))
            return FALSE;
        desired = agxw_preempt_admission_reopen(state);
        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, (LONG64)desired,
            observed);
        if ((ULONGLONG)observed == state) {
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionReopenCount);
            KeMemoryBarrier();
            (void)AgxwCompletionKickSchedulerWorker(Adapter);
            return TRUE;
        }
    }
}

_Use_decl_annotations_
VOID AgxwSubmitFenceDependencyInitialize(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    KeInitializeSpinLock(&Adapter->FenceDependencyLock);
    InitializeListHead(&Adapter->FenceDependencyList);
    InitializeListHead(&Adapter->PreemptHeldSubmitList);
    (void)InterlockedExchange(&Adapter->FenceDependencyPendingCount, 0);
    (void)InterlockedExchange(&Adapter->FenceDependencyPumpGeneration, 0);
    (void)InterlockedExchange(&Adapter->PreemptHeldSubmitCount, 0);
    (void)InterlockedExchange64(&Adapter->PreemptAdmissionRundown, 0);
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitFenceDependencyContextIdle(
    PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    KIRQL old_irql;
    BOOLEAN idle;

    if (Adapter == NULL || Context == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    idle = Context->FenceDependencyHead == NULL &&
           Context->FenceDependencyTail == NULL &&
           !Context->FenceDependencyActive;
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    return idle;
}

static BOOLEAN AgxwSubmitIsOrderedPacket(
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    const struct agxw_submit_private *private_data;

    if (Submit == NULL || Submit->Flags.Value != 0u ||
        Submit->pDmaBufferPrivateData == NULL ||
        Submit->DmaBufferUmdPrivateDataSize <
            sizeof(struct agxw_submit_private))
        return FALSE;
    private_data = (const struct agxw_submit_private *)
        Submit->pDmaBufferPrivateData;
    return private_data->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 ||
           private_data->version == AGXW_SUBMIT_PRIVATE_VERSION_V4 ||
           private_data->version == AGXW_SUBMIT_PRIVATE_VERSION_V5;
}

static NTSTATUS AgxwSubmitFenceDependencyResolveContext(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    PAGXW_CONTEXT *Context)
{
    AGXW_SUBMIT_CONTEXT_VIEW view;
    PAGXW_CONTEXT context;
    NTSTATUS status;

    if (Context != NULL)
        *Context = NULL;
    if (Adapter == NULL || Submit == NULL || Context == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwSubmitArgumentsValidate(Adapter, Submit);
    if (!NT_SUCCESS(status) || agxw_submit_private_validate(
            (const struct agxw_submit_private *)
                Submit->pDmaBufferPrivateData,
            Submit->DmaBufferUmdPrivateDataSize) != 0)
        return STATUS_INVALID_PARAMETER;
    context = (PAGXW_CONTEXT)Submit->hContext;
    RtlZeroMemory(&view, sizeof(view));
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwResolveSubmitContextLocked(
        Submit->hContext, Adapter, &view);
    if (NT_SUCCESS(status) &&
        (context->Magic != AGXW_CONTEXT_MAGIC ||
         context->Adapter != Adapter || context->SystemContext ||
         context->InternalContext))
        status = STATUS_INVALID_HANDLE;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (NT_SUCCESS(status))
        *Context = context;
    return status;
}

static int AgxwSubmitFenceDependencyRead(
    void *Context, uint64_t GpuVa, uint64_t *Value)
{
    PAGXW_SUBMIT_FENCE_READ_CONTEXT context =
        (PAGXW_SUBMIT_FENCE_READ_CONTEXT)Context;
    uint64_t failure_va = 0u;
    NTSTATUS status;

    if (context == NULL || context->Adapter == NULL || Value == NULL)
        return -1;
    /* CPU signals must be gathered into a fallback shadow before it is read;
     * a GPU-dirty shadow is already authoritative and the gather helper leaves
     * it untouched.  Direct leaves receive the matching DMA cache clean. */
    status = AgxwSubmitApplyShadowRangeLocked(
        context->Adapter, &context->Source, GpuVa, sizeof(*Value),
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU);
    if (!NT_SUCCESS(status))
        return -1;
    return agxw_dma_copy_from_gpu(
               &context->Source, GpuVa, Value, sizeof(*Value),
               &failure_va) == AGXW_DMA_COPY_OK ? 0 : -1;
}

static int AgxwSubmitFenceDependencyEvaluate(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    AGXW_SUBMIT_FENCE_READ_CONTEXT read_context;
    AGXW_SUBMIT_CONTEXT_VIEW view;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || Submit == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return AGXW_SUBMIT_FENCE_ERR_ARGUMENT;
    RtlZeroMemory(&read_context, sizeof(read_context));
    RtlZeroMemory(&view, sizeof(view));
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (Adapter->Stopping || !Adapter->Started ||
        !Adapter->HardwarePrepared || !Adapter->FirmwareBooted ||
        !Adapter->ResourceContractValid ||
        !Adapter->ContextBackendInstalled ||
        Adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].start == 0u) {
        result = AGXW_SUBMIT_FENCE_ERR_READ;
        goto unlock;
    }
    status = AgxwResolveSubmitContextLocked(
        Submit->hContext, Adapter, &view);
    if (!NT_SUCCESS(status)) {
        result = AGXW_SUBMIT_FENCE_ERR_READ;
        goto unlock;
    }
    read_context.Adapter = Adapter;
    read_context.Physical.Adapter = Adapter;
    read_context.Physical.VmId = view.VmId;
    read_context.Source.read64 = AgxwSubmitRead64;
    read_context.Source.read = AgxwSubmitReadPhysical;
    read_context.Source.context = &read_context.Physical;
    read_context.Source.ttbat_physical =
        Adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].start;
    read_context.Source.vm_id = view.VmId;
    result = agxw_submit_fence_waits_ready(
        (const struct agxw_submit_private *)
            Submit->pDmaBufferPrivateData,
        Submit->DmaBufferUmdPrivateDataSize,
        AgxwSubmitFenceDependencyRead, &read_context);
unlock:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return result;
}

static PAGXW_FENCE_DEPENDENCY_SUBMIT
AgxwSubmitFenceDependencyAllocate(
    PAGXW_CONTEXT Context,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    ULONG AdmissionEpoch)
{
    const SIZE_T prefix = FIELD_OFFSET(
        AGXW_FENCE_DEPENDENCY_SUBMIT, PrivateData);
    SIZE_T size;
    PAGXW_FENCE_DEPENDENCY_SUBMIT record;

    if (Context == NULL || Submit == NULL ||
        Submit->pDmaBufferPrivateData == NULL ||
        (SIZE_T)Submit->DmaBufferPrivateDataSize > SIZE_MAX - prefix)
        return NULL;
    size = prefix + (SIZE_T)Submit->DmaBufferPrivateDataSize;
    record = (PAGXW_FENCE_DEPENDENCY_SUBMIT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, size, AGXW_SUBMIT_FENCE_QUEUE_TAG);
    if (record == NULL)
        return NULL;
    RtlZeroMemory(record, prefix);
    InitializeListHead(&record->AdapterLink);
    record->Context = Context;
    record->Submit = *Submit;
    record->AdmissionEpoch = AdmissionEpoch;
    RtlCopyMemory(
        record->PrivateData, Submit->pDmaBufferPrivateData,
        Submit->DmaBufferPrivateDataSize);
    record->Submit.pDmaBufferPrivateData = record->PrivateData;
    return record;
}

static PAGXW_PREEMPT_HELD_SUBMIT AgxwSubmitPreemptHeldAllocate(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit, ULONG AdmissionEpoch)
{
    const SIZE_T prefix = FIELD_OFFSET(
        AGXW_PREEMPT_HELD_SUBMIT, PrivateData);
    SIZE_T size;
    PAGXW_PREEMPT_HELD_SUBMIT record;

    if (Adapter == NULL || Submit == NULL ||
        (Submit->DmaBufferPrivateDataSize != 0u &&
         Submit->pDmaBufferPrivateData == NULL) ||
        Submit->DmaBufferPrivateDataSize >
            Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize ||
        (SIZE_T)Submit->DmaBufferPrivateDataSize > SIZE_MAX - prefix)
        return NULL;
    size = prefix + (SIZE_T)Submit->DmaBufferPrivateDataSize;
    record = (PAGXW_PREEMPT_HELD_SUBMIT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, size, AGXW_SUBMIT_PREEMPT_HOLD_TAG);
    if (record == NULL)
        return NULL;
    RtlZeroMemory(record, prefix);
    InitializeListHead(&record->AdapterLink);
    record->Submit = *Submit;
    record->AdmissionEpoch = AdmissionEpoch;
    if (Submit->DmaBufferPrivateDataSize != 0u) {
        RtlCopyMemory(
            record->PrivateData, Submit->pDmaBufferPrivateData,
            Submit->DmaBufferPrivateDataSize);
        record->Submit.pDmaBufferPrivateData = record->PrivateData;
    } else {
        record->Submit.pDmaBufferPrivateData = NULL;
    }
    return record;
}

static VOID AgxwSubmitPreemptHeldFree(PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    SIZE_T size;

    if (Record == NULL)
        return;
    size = FIELD_OFFSET(AGXW_PREEMPT_HELD_SUBMIT, PrivateData) +
           (SIZE_T)Record->Submit.DmaBufferPrivateDataSize;
    RtlZeroMemory(Record, size);
    ExFreePoolWithTag(Record, AGXW_SUBMIT_PREEMPT_HOLD_TAG);
}

static BOOLEAN AgxwSubmitPreemptHeldEnqueue(
    PAGXW_ADAPTER Adapter, PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL || Record == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (!Adapter->Stopping && !Adapter->PnpRetainedStop &&
        Adapter->Started && InterlockedCompareExchange(
            &Adapter->PreemptHeldSubmitCount, 0, 0) <
            (LONG)AGXW_SUBMIT_PREEMPT_HOLD_CAPACITY) {
        InsertTailList(
            &Adapter->PreemptHeldSubmitList, &Record->AdapterLink);
        (void)InterlockedIncrement(&Adapter->PreemptHeldSubmitCount);
        (void)InterlockedIncrement(&Adapter->PreemptAdmissionHeldCount);
        queued = TRUE;
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    if (queued)
        (void)AgxwCompletionKickSchedulerWorker(Adapter);
    return queued;
}

static VOID AgxwSubmitPreemptHeldRequeueHead(
    PAGXW_ADAPTER Adapter, PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    KIRQL old_irql;

    if (Adapter == NULL || Record == NULL)
        return;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    InsertHeadList(
        &Adapter->PreemptHeldSubmitList, &Record->AdapterLink);
    (void)InterlockedIncrement(&Adapter->PreemptHeldSubmitCount);
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptBoundaryDetach(
    PAGXW_ADAPTER Adapter, ULONG BoundaryEpoch)
{
    LIST_ENTRY discarded_dependencies;
    LIST_ENTRY discarded_held;
    PLIST_ENTRY link;
    KIRQL old_irql;
    BOOLEAN exact = TRUE;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        AgxwSubmitPreemptAdmissionReferenceCount(Adapter) != 0u)
        return FALSE;
    InitializeListHead(&discarded_dependencies);
    InitializeListHead(&discarded_held);
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    link = Adapter->FenceDependencyList.Flink;
    while (link != &Adapter->FenceDependencyList) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = CONTAINING_RECORD(
            link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);
        PLIST_ENTRY next = link->Flink;
        PAGXW_CONTEXT context = record->Context;

        if (agxw_preempt_epoch_before(
                record->AdmissionEpoch, BoundaryEpoch)) {
            if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
                context->Adapter != Adapter ||
                context->FenceDependencyHead != record ||
                context->FenceDependencyActive) {
                exact = FALSE;
                break;
            }
            RemoveEntryList(&record->AdapterLink);
            context->FenceDependencyHead = record->ContextNext;
            if (record->ContextNext == NULL)
                context->FenceDependencyTail = NULL;
            record->ContextNext = NULL;
            InsertTailList(
                &discarded_dependencies, &record->AdapterLink);
            (void)InterlockedDecrement(
                &Adapter->FenceDependencyPendingCount);
        }
        link = next;
    }
    if (exact) {
        link = Adapter->PreemptHeldSubmitList.Flink;
        while (link != &Adapter->PreemptHeldSubmitList) {
            PAGXW_PREEMPT_HELD_SUBMIT record = CONTAINING_RECORD(
                link, AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
            PLIST_ENTRY next = link->Flink;

            if (agxw_preempt_epoch_before(
                    record->AdmissionEpoch, BoundaryEpoch)) {
                RemoveEntryList(&record->AdapterLink);
                InsertTailList(&discarded_held, &record->AdapterLink);
                (void)InterlockedDecrement(
                    &Adapter->PreemptHeldSubmitCount);
            }
            link = next;
        }
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);

    while (!IsListEmpty(&discarded_dependencies)) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = CONTAINING_RECORD(
            RemoveHeadList(&discarded_dependencies),
            AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);

        (void)InterlockedIncrement(
            &Adapter->PreemptBoundaryDependencyDiscardCount);
        AgxwSubmitFenceDependencyFree(record);
    }
    while (!IsListEmpty(&discarded_held)) {
        PAGXW_PREEMPT_HELD_SUBMIT record = CONTAINING_RECORD(
            RemoveHeadList(&discarded_held),
            AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);

        (void)InterlockedIncrement(
            &Adapter->PreemptBoundaryHeldDiscardCount);
        AgxwSubmitPreemptHeldFree(record);
    }
    if (!exact)
        (void)InterlockedIncrement(
            &Adapter->PreemptTransactionInvariantFailures);
    return exact;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitDeferredResetDiscard(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        AgxwSubmitPreemptAdmissionReferenceCount(Adapter) != 0u)
        return FALSE;

    for (;;) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT dependency = NULL;
        PAGXW_PREEMPT_HELD_SUBMIT held = NULL;
        PLIST_ENTRY link;
        KIRQL old_irql;

        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        for (link = Adapter->FenceDependencyList.Flink;
             link != &Adapter->FenceDependencyList; link = link->Flink) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT candidate = CONTAINING_RECORD(
                link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);

            if (candidate->Context != NULL &&
                candidate->Context->FenceDependencyHead == candidate &&
                !candidate->Context->FenceDependencyActive) {
                dependency = candidate;
                RemoveEntryList(&dependency->AdapterLink);
                dependency->Context->FenceDependencyHead =
                    dependency->ContextNext;
                if (dependency->ContextNext == NULL)
                    dependency->Context->FenceDependencyTail = NULL;
                dependency->ContextNext = NULL;
                (void)InterlockedDecrement(
                    &Adapter->FenceDependencyPendingCount);
                break;
            }
        }
        if (dependency == NULL && InterlockedCompareExchange(
                &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
            !IsListEmpty(&Adapter->PreemptHeldSubmitList)) {
            held = CONTAINING_RECORD(
                RemoveHeadList(&Adapter->PreemptHeldSubmitList),
                AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
            (void)InterlockedDecrement(&Adapter->PreemptHeldSubmitCount);
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (dependency != NULL) {
            AgxwSubmitFenceDependencyFree(dependency);
            continue;
        }
        if (held != NULL) {
            AgxwSubmitPreemptHeldFree(held);
            continue;
        }
        return InterlockedCompareExchange(
                   &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
               InterlockedCompareExchange(
                   &Adapter->PreemptHeldSubmitCount, 0, 0) == 0;
    }
}

_Use_decl_annotations_
ULONG AgxwSubmitPreemptHeldPump(PAGXW_ADAPTER Adapter)
{
    PAGXW_PREEMPT_HELD_SUBMIT record = NULL;
    KIRQL old_irql;
    ULONG transaction_epoch;
    ULONG epoch;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->PreemptTransactionState, 0, 0) !=
                AGXW_PREEMPT_TRANSACTION_REPLAYING ||
        !AgxwSubmitDrainGateAcquire(Adapter))
        return 0u;
    transaction_epoch = (ULONG)InterlockedCompareExchange(
        &Adapter->PreemptTransactionEpoch, 0, 0);
    if (!AgxwSubmitPreemptAdmissionAcquire(Adapter, &epoch)) {
        if (epoch != transaction_epoch) {
            /* A newer close won after the prior FIFO became empty.  Its DDI
             * enqueue owns the next boundary; do not replay its held work
             * under the completed epoch. */
            AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionState,
                AGXW_PREEMPT_TRANSACTION_DRAINING);
            AgxwSubmitDrainGateRelease(Adapter);
            return 0u;
        }
    } else {
        /* REPLAYING is an admission-closed phase.  Observing open means the
         * state machine reopened before its held FIFO was staged. */
        AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
        (void)InterlockedIncrement(
            &Adapter->PreemptTransactionInvariantFailures);
        (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
        AgxwSubmitDrainGateRelease(Adapter);
        return 0u;
    }
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (!IsListEmpty(&Adapter->PreemptHeldSubmitList)) {
        record = CONTAINING_RECORD(
            RemoveHeadList(&Adapter->PreemptHeldSubmitList),
            AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
        (void)InterlockedDecrement(&Adapter->PreemptHeldSubmitCount);
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    if (record == NULL) {
        AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
        if (AgxwSubmitPreemptAdmissionReopen(
                Adapter, transaction_epoch)) {
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionState,
                AGXW_PREEMPT_TRANSACTION_DRAINING);
        }
        AgxwSubmitDrainGateRelease(Adapter);
        return 0u;
    }
    if (record->AdmissionEpoch != transaction_epoch) {
        ULONG record_epoch = record->AdmissionEpoch;

        AgxwSubmitPreemptHeldRequeueHead(Adapter, record);
        record = NULL;
        if (agxw_preempt_epoch_before(
                transaction_epoch, record_epoch)) {
            /* A newer preempt closed while this replay owner held its old
             * epoch reference.  Hand the untouched record to that boundary. */
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionState,
                AGXW_PREEMPT_TRANSACTION_DRAINING);
        } else {
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionInvariantFailures);
            (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
        }
    } else {
        status = AgxwSubmitCommandVirtualAdmitted(
            Adapter, &record->Submit, transaction_epoch);
        if (!NT_SUCCESS(status))
            AgxwSubmitFenceDependencyFaultAccepted(
                Adapter, record->Submit.SubmissionFenceId);
    }
    if (record != NULL)
        AgxwSubmitPreemptHeldFree(record);
    AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
    if (record != NULL && InterlockedCompareExchange(
            &Adapter->PreemptHeldSubmitCount, 0, 0) == 0 &&
        AgxwSubmitPreemptAdmissionReopen(
            Adapter, transaction_epoch)) {
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionState,
            AGXW_PREEMPT_TRANSACTION_DRAINING);
    }
    AgxwSubmitDrainGateRelease(Adapter);
    if (InterlockedCompareExchange(
            &Adapter->PreemptHeldSubmitCount, 0, 0) > 0)
        (void)AgxwCompletionKickSchedulerWorker(Adapter);
    return 1u;
}

static VOID AgxwSubmitFenceDependencyFree(
    PAGXW_FENCE_DEPENDENCY_SUBMIT Record)
{
    SIZE_T size;

    if (Record == NULL)
        return;
    size = FIELD_OFFSET(AGXW_FENCE_DEPENDENCY_SUBMIT, PrivateData) +
           (SIZE_T)Record->Submit.DmaBufferPrivateDataSize;
    RtlZeroMemory(Record, size);
    ExFreePoolWithTag(Record, AGXW_SUBMIT_FENCE_QUEUE_TAG);
}

static BOOLEAN AgxwSubmitFenceDependencyClaimFast(
    PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    KIRQL old_irql;
    BOOLEAN claimed = FALSE;

    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (Context->Magic == AGXW_CONTEXT_MAGIC &&
        Context->Adapter == Adapter &&
        Context->FenceDependencyHead == NULL &&
        !Context->FenceDependencyActive) {
        Context->FenceDependencyActive = TRUE;
        claimed = TRUE;
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    return claimed;
}

static VOID AgxwSubmitFenceDependencyReleaseActive(
    PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    KIRQL old_irql;

    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (Context->Magic == AGXW_CONTEXT_MAGIC && Context->Adapter == Adapter)
        Context->FenceDependencyActive = FALSE;
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
}

static BOOLEAN AgxwSubmitFenceDependencyEnqueue(
    PAGXW_ADAPTER Adapter, PAGXW_FENCE_DEPENDENCY_SUBMIT Record,
    BOOLEAN AtContextHead, BOOLEAN ReleaseActive)
{
    PAGXW_CONTEXT context;
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL || Record == NULL || Record->Context == NULL)
        return FALSE;
    context = Record->Context;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (context->Magic == AGXW_CONTEXT_MAGIC &&
        context->Adapter == Adapter) {
        if (AtContextHead) {
            Record->ContextNext = context->FenceDependencyHead;
            context->FenceDependencyHead = Record;
            if (context->FenceDependencyTail == NULL)
                context->FenceDependencyTail = Record;
            InsertHeadList(&Adapter->FenceDependencyList,
                           &Record->AdapterLink);
        } else {
            Record->ContextNext = NULL;
            if (context->FenceDependencyTail != NULL)
                context->FenceDependencyTail->ContextNext = Record;
            else
                context->FenceDependencyHead = Record;
            context->FenceDependencyTail = Record;
            InsertTailList(&Adapter->FenceDependencyList,
                           &Record->AdapterLink);
        }
        if (ReleaseActive)
            context->FenceDependencyActive = FALSE;
        (void)InterlockedIncrement(
            &Adapter->FenceDependencyPendingCount);
        queued = TRUE;
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    if (queued)
        (void)AgxwCompletionKickFenceDependencies(Adapter);
    return queued;
}

static VOID AgxwSubmitFenceDependencyFaultAccepted(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId)
{
    (void)InterlockedIncrement(&Adapter->FenceDependencyFaultCount);
    if (!AgxwCompletionEnqueueImmediateFence(
            Adapter, SubmissionFenceId, TRUE)) {
        AgxwSubmitNotePoison(Adapter, 26);
        (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    }
}

_Use_decl_annotations_
ULONG AgxwSubmitFenceDependencyPump(PAGXW_ADAPTER Adapter)
{
    const ULONG budget = AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT;
    LONG generation;
    ULONG processed = 0u;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->FenceDependencyPendingCount, 0, 0) <= 0 ||
        AgxwSubmitPreemptAdmissionIsClosed(Adapter) ||
        !AgxwSubmitDrainGateAcquire(Adapter))
        return 0u;
    (void)InterlockedIncrement(&Adapter->FenceDependencyPumpCount);
    generation = InterlockedIncrement(
        &Adapter->FenceDependencyPumpGeneration);
    if (generation == 0)
        generation = InterlockedIncrement(
            &Adapter->FenceDependencyPumpGeneration);

    while (processed < budget) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = NULL;
        PLIST_ENTRY link;
        KIRQL old_irql;
        ULONG admission_epoch;
        int gate;
        BOOLEAN removed = FALSE;

        if (!AgxwSubmitPreemptAdmissionAcquire(
                Adapter, &admission_epoch)) {
            AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
            break;
        }
        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        for (link = Adapter->FenceDependencyList.Flink;
             link != &Adapter->FenceDependencyList; link = link->Flink) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT candidate = CONTAINING_RECORD(
                link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);
            PAGXW_CONTEXT context = candidate->Context;

            if (context != NULL &&
                context->Magic == AGXW_CONTEXT_MAGIC &&
                context->Adapter == Adapter &&
                context->FenceDependencyHead == candidate &&
                !context->FenceDependencyActive &&
                candidate->ProbeGeneration != generation) {
                context->FenceDependencyActive = TRUE;
                candidate->ProbeGeneration = generation;
                record = candidate;
                break;
            }
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (record == NULL) {
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            break;
        }
        if (record->AdmissionEpoch != admission_epoch) {
            AgxwSubmitFenceDependencyReleaseActive(
                Adapter, record->Context);
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionInvariantFailures);
            (void)InterlockedExchange(
                &Adapter->CompletionPoisoned, 1);
            break;
        }

        gate = AgxwSubmitFenceDependencyEvaluate(
            Adapter, &record->Submit);
        if (gate == AGXW_SUBMIT_FENCE_PENDING) {
            (void)InterlockedIncrement(
                &Adapter->FenceDependencyWaitCount);
            AgxwSubmitFenceDependencyReleaseActive(
                Adapter, record->Context);
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            continue;
        }

        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        if (record->Context != NULL &&
            record->Context->Magic == AGXW_CONTEXT_MAGIC &&
            record->Context->Adapter == Adapter &&
            record->Context->FenceDependencyHead == record &&
            record->Context->FenceDependencyActive) {
            RemoveEntryList(&record->AdapterLink);
            record->Context->FenceDependencyHead = record->ContextNext;
            if (record->ContextNext == NULL)
                record->Context->FenceDependencyTail = NULL;
            record->ContextNext = NULL;
            (void)InterlockedDecrement(
                &Adapter->FenceDependencyPendingCount);
            removed = TRUE;
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (!removed) {
            AgxwSubmitFenceDependencyReleaseActive(
                Adapter, record->Context);
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            break;
        }

        if (gate == AGXW_SUBMIT_FENCE_READY) {
            NTSTATUS status = AgxwSubmitCommandVirtualInner(
                Adapter, &record->Submit);

            if (!NT_SUCCESS(status))
                AgxwSubmitFenceDependencyFaultAccepted(
                    Adapter, record->Submit.SubmissionFenceId);
            else
                (void)InterlockedIncrement(
                    &Adapter->FenceDependencyReadyCount);
        } else {
            AgxwSubmitFenceDependencyFaultAccepted(
                Adapter, record->Submit.SubmissionFenceId);
        }
        AgxwSubmitFenceDependencyReleaseActive(Adapter, record->Context);
        AgxwSubmitFenceDependencyFree(record);
        AgxwSubmitPreemptAdmissionRelease(Adapter);
        processed++;
    }
    AgxwSubmitDrainGateRelease(Adapter);
    return processed;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitFenceDependencyAbort(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;

    for (;;) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = NULL;
        PAGXW_PREEMPT_HELD_SUBMIT held = NULL;
        PLIST_ENTRY link;
        KIRQL old_irql;

        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        for (link = Adapter->FenceDependencyList.Flink;
             link != &Adapter->FenceDependencyList; link = link->Flink) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT candidate = CONTAINING_RECORD(
                link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);

            if (candidate->Context != NULL &&
                candidate->Context->FenceDependencyHead == candidate &&
                !candidate->Context->FenceDependencyActive) {
                record = candidate;
                RemoveEntryList(&record->AdapterLink);
                record->Context->FenceDependencyHead = record->ContextNext;
                if (record->ContextNext == NULL)
                    record->Context->FenceDependencyTail = NULL;
                record->ContextNext = NULL;
                (void)InterlockedDecrement(
                    &Adapter->FenceDependencyPendingCount);
                break;
            }
        }
        if (record == NULL && InterlockedCompareExchange(
                &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
            !IsListEmpty(&Adapter->PreemptHeldSubmitList)) {
            held = CONTAINING_RECORD(
                RemoveHeadList(&Adapter->PreemptHeldSubmitList),
                AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
            (void)InterlockedDecrement(
                &Adapter->PreemptHeldSubmitCount);
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (record == NULL && held == NULL)
            return InterlockedCompareExchange(
                       &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
                   InterlockedCompareExchange(
                       &Adapter->PreemptHeldSubmitCount, 0, 0) == 0;

        if (held != NULL) {
            if (!AgxwCompletionEnqueueImmediateFence(
                    Adapter, held->Submit.SubmissionFenceId, TRUE)) {
                (void)AgxwCompletionRetryLegacyNotification(Adapter);
                if (!AgxwCompletionEnqueueImmediateFence(
                        Adapter, held->Submit.SubmissionFenceId, TRUE)) {
                    AgxwSubmitPreemptHeldRequeueHead(Adapter, held);
                    return FALSE;
                }
            }
            (void)InterlockedIncrement(
                &Adapter->FenceDependencyFaultCount);
            (void)AgxwCompletionRetryLegacyNotification(Adapter);
            AgxwSubmitPreemptHeldFree(held);
            continue;
        }

        if (!AgxwCompletionEnqueueImmediateFence(
                Adapter, record->Submit.SubmissionFenceId, TRUE)) {
            (void)AgxwCompletionRetryLegacyNotification(Adapter);
            if (!AgxwCompletionEnqueueImmediateFence(
                    Adapter, record->Submit.SubmissionFenceId, TRUE)) {
                /* Preserve ownership and ordering if dxgkrnl's terminal FIFO
                 * cannot accept the fault yet; the caller can retry stop. */
                (void)AgxwSubmitFenceDependencyEnqueue(
                    Adapter, record, TRUE, FALSE);
                return FALSE;
            }
        }
        (void)InterlockedIncrement(&Adapter->FenceDependencyFaultCount);
        (void)AgxwCompletionRetryLegacyNotification(Adapter);
        AgxwSubmitFenceDependencyFree(record);
    }
}

/* Synchronize every GPU-readable input exactly once, after the last possible
 * DeviceLock drop and before materialization can make firmware work visible.
 *
 * The fallback write gate used to force a second copy of this entire block:
 * the DDI synchronized before preparing backing, dropped DeviceLock to wait,
 * then synchronized again. A matched 0.1.788 Start run recorded 376 broad
 * syncs for 249 queue-backed submissions; the 127 surplus calls matched the
 * gated path exactly and moved about 29 GB. Retention still happens before the
 * wait so paging can be detected and rebuilt, but cache ownership is published
 * only here, against the final live mappings.
 *
 * One direct-flush publisher spans every range for v3/v4. For v5, the complete
 * clean vector is the sole publisher. Derived bytes covered by its exact
 * locked-epoch proof need no second walk. Uncovered bytes retain the normal
 * direct-registry validation and shadow lookup/copy fallback.
 * The run is finished on every exit before the caller can publish or kick
 * firmware; a partially staged failure is therefore never silently dropped. */
static NTSTATUS AgxwSubmitSyncAllInputsForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct agxw_submit_private *Private,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Inout_ LONG *FailureStage,
    _Out_ uint64_t *FailureVa)
{
    struct agxw_submit_clean_set_proof clean_set_proof = {0};
    const struct agxw_submit_resolution_cache *cache;
    AGXW_DIRECT_FLUSH_RUN flush_run;
    LARGE_INTEGER source_start;
    uint64_t shadow_epoch = 0u;
    enum agxw_submit_input_sync_mode derived_sync_mode;
    BOOLEAN clean_set_all_mapped = FALSE;
    NTSTATUS status;
    NTSTATUS flush_status;
    NTSTATUS epoch_status;

    if (Adapter == NULL || Source == NULL || View == NULL ||
        Private == NULL || Plan == NULL || Backing == NULL ||
        FailureStage == NULL ||
        FailureVa == NULL || Adapter->SubmitDirectFlushRun != NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    *FailureStage = 1000;
    status = AgxwBeginAllocationShadowCopyEpochLocked(
        Adapter, &shadow_epoch);
    if (!NT_SUCCESS(status))
        return status;

    AgxwDirectFlushRunBegin(Adapter, &flush_run, FALSE);
    flush_run.HostWritesReleased =
        agxw_submit_private_host_writes_released(Private) ? TRUE : FALSE;
    Adapter->SubmitDirectFlushRun = &flush_run;
    derived_sync_mode =
        agxw_submit_private_derived_sync_mode(Private);

    *FailureStage = 1001;
    source_start = AgxwPerfCounterStart(Adapter);
    status = AgxwSubmitSyncDeclaredReadSetLocked(
        Adapter, Source, Private, Backing, &clean_set_all_mapped);
    AgxwFinalSyncPerfStop(
        Adapter, AGXW_FINAL_SYNC_PERF_DECLARED, source_start);
    cache = Adapter->SubmitActiveResolutionCache;
    if (NT_SUCCESS(status) && cache != NULL) {
        (void)agxw_submit_clean_set_proof_arm(
            &clean_set_proof, Private, cache->vm_identity,
            cache->mapping_generation, Source->ttbat_physical,
            Source->vm_id, clean_set_all_mapped ? 1 : 0);
    }
    if (NT_SUCCESS(status)) {
        *FailureStage = 1002;
        source_start = AgxwPerfCounterStart(Adapter);
        status = AgxwSubmitSyncPlanForGpuLocked(
            Adapter, Source, View, Plan, derived_sync_mode,
            &clean_set_proof,
            FailureStage, FailureVa);
        AgxwFinalSyncPerfStop(
            Adapter, AGXW_FINAL_SYNC_PERF_PLAN, source_start);
    }

    /* KMD parses indirect executable records below. Those reads must observe
     * the same bytes this clean/plan pass promises to AGX. Finishing only
     * after validation let a WC executable read as its old zero contents, so
     * the valid all-zero guard rejected the submit at stage 1104. Publish the
     * already-collected batch here without another walk, then detach it. A
     * v5 derived range covered by the clean proof is already visible; every
     * uncovered or legacy range takes its local publish-before-read path. */
    source_start = AgxwPerfCounterStart(Adapter);
    flush_status = AgxwDirectFlushRunFinish(Adapter, &flush_run);
    AgxwFinalSyncPerfStop(
        Adapter, AGXW_FINAL_SYNC_PERF_DIRECT_PUBLISH, source_start);
    Adapter->SubmitDirectFlushRun = NULL;
    if (NT_SUCCESS(status) && !NT_SUCCESS(flush_status)) {
        *FailureStage = 1007;
        status = flush_status;
    }
    if (NT_SUCCESS(status)) {
        *FailureStage = 1003;
        source_start = AgxwPerfCounterStart(Adapter);
        status = AgxwSubmitSyncComputeExecutablesLocked(
            Adapter, Source, View, Plan, derived_sync_mode,
            &clean_set_proof, FailureVa);
        AgxwFinalSyncPerfStop(
            Adapter, AGXW_FINAL_SYNC_PERF_COMPUTE_EXECUTABLES,
            source_start);
    }
    if (NT_SUCCESS(status)) {
        *FailureStage = 1004;
        source_start = AgxwPerfCounterStart(Adapter);
        status = AgxwSubmitSyncRenderMetaExecutablesLocked(
            Adapter, Source, View, Plan, derived_sync_mode,
            &clean_set_proof, FailureStage, FailureVa);
        AgxwFinalSyncPerfStop(
            Adapter, AGXW_FINAL_SYNC_PERF_RENDER_EXECUTABLES,
            source_start);
    }

    epoch_status = AgxwEndAllocationShadowCopyEpochLocked(
        Adapter, shadow_epoch);
    if (NT_SUCCESS(status) && !NT_SUCCESS(epoch_status)) {
        *FailureStage = 1006;
        status = epoch_status;
    }

    AgxwSubmitDiagCapturePlanLocked(Adapter, Source, View, Plan);
    return status;
}

/*
 * The real DDI body.  Reached only through AgxwSubmitCommandVirtual below,
 * which holds the drain gate for its entire duration.
 */
_Use_decl_annotations_
static NTSTATUS AgxwSubmitCommandVirtualInner(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    BOOLEAN scratch_owned = FALSE;
    struct agxw_submit_preflight *preflight = NULL;
    struct ntasi_agx_submission_memory_plan *memory = NULL;
    struct agxw_submit_transaction *transaction = NULL;
    PAGXW_SUBMIT_PUBLICATION publication = NULL;
    PAGXW_SUBMIT_BACKING backing = NULL;
    PAGXW_DEVICE device = NULL;
    uint8_t *cmdbuf = NULL;
    SIZE_T cmdbuf_capacity;
    AGXW_SUBMIT_CONTEXT_VIEW view;
    struct agxw_dma_copy_source source;
    AGXW_SUBMIT_RESOLUTION_EPOCH resolution_epoch = {0};
    struct agxw_submit_resolution_storage *resolution_storage = NULL;
    AGXW_SUBMIT_READ_CONTEXT read_context;
    struct agxw_dma_header header;
    const struct agxw_submit_private *submit_private = NULL;
    struct ntasi_agx_submission_memory_options memory_options;
    uint32_t reserve_command_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    bool prior_events[2] = { false, false };
    uint64_t failure_va = 0u;
    uint64_t diag_plan_failure_va = 0u;
    uint64_t scene_mask = 0u;
    uint64_t rebind_mask = 0u;
    uint64_t actual_init_mask = 0u;
    uint32_t required_tvb_blocks = 0u;
    uint32_t first_render = UINT32_MAX;
    UINT owner_slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    BOOLEAN backing_prepared = FALSE;
    BOOLEAN backing_published = FALSE;
    BOOLEAN backing_attached = FALSE;
    BOOLEAN owner_registered = FALSE;
    BOOLEAN owner_armed = FALSE;
    BOOLEAN queue_armed = FALSE;
    BOOLEAN queue_published = FALSE;
    BOOLEAN owner_published = FALSE;
    BOOLEAN visibility_irreversible = FALSE;
    BOOLEAN publication_in_flight = FALSE;
    BOOLEAN ddi_success = FALSE;
    BOOLEAN scheduler_packet = FALSE;
    BOOLEAN has_render = FALSE;
    BOOLEAN scenes_transferred = FALSE;
    BOOLEAN fallback_gate_acquired = FALSE;
    BOOLEAN fallback_gate_fault = FALSE;
    BOOLEAN need_init_buffer = FALSE;
    BOOLEAN tvb_grew = FALSE;
    BOOLEAN perf_measure = FALSE;
    BOOLEAN perf_lock_held = FALSE;
    struct agxw_perf_scope perf_scope = { 0 };
    LARGE_INTEGER perf_start;
    LARGE_INTEGER perf_end;
    LARGE_INTEGER perf_lock_hold_start;
    LARGE_INTEGER perf_lock_hold_end;
    LARGE_INTEGER backing_stage_start;
    LONG diag_stage = 1;
    uint32_t diag_vm_id = UINT32_MAX;
    uint32_t diag_owner_pid = 0u;
    NTSTATUS status;
    int result;

    AgxwSubmitDiagDdiEnter(adapter, pSubmitCommand);
    status = AgxwSubmitCddPresentPacket(
        adapter, pSubmitCommand, &scheduler_packet);
    if (scheduler_packet) {
        if (!NT_SUCCESS(status) && adapter != NULL) {
            AgxwSubmitNotePoison(adapter, 14);
            (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
            (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        }
        AgxwSubmitDiagDdiFinish(
            adapter, pSubmitCommand, UINT32_MAX, 0u, 0u, 101, status);
        return STATUS_SUCCESS;
    }
    status = AgxwSubmitSchedulerPacket(
        adapter, pSubmitCommand, &scheduler_packet);
    if (scheduler_packet) {
        /* Any error status escaping an accepted scheduler packet is bugcheck
         * 0x119/arg1=2. Retain a legal terminal whenever possible; if a fixed
         * ledger invariant failed, poison for TDR recovery but never leak the
         * internal status back across this no-fail scheduler boundary. */
        if (!NT_SUCCESS(status) && adapter != NULL) {
            AgxwSubmitNotePoison(adapter, 15);
            (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        }
        if (pSubmitCommand == NULL || !pSubmitCommand->Flags.Paging)
            AgxwSubmitDiagDdiFinish(
                adapter, pSubmitCommand, UINT32_MAX, 0u, 0u, 2, status);
        return STATUS_SUCCESS;
    }
    status = AgxwSubmitArgumentsValidate(adapter, pSubmitCommand);
    if (!NT_SUCCESS(status)) {
        AgxwSubmitDiagDdiFinish(
            adapter, pSubmitCommand, UINT32_MAX, 0u, 0u, 3, status);
        return STATUS_INVALID_PARAMETER;
    }
    perf_measure = AgxwDiagnosticsCountersEnabled(adapter);
    perf_start.QuadPart = perf_measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;
    perf_end.QuadPart = 0;
    perf_lock_hold_start.QuadPart = 0;
    perf_lock_hold_end.QuadPart = 0;
    backing_stage_start.QuadPart = -1;
    if (perf_measure && perf_start.QuadPart >= 0) {
        (void)agxw_perf_scope_begin(
            &perf_scope, (uint64_t)perf_start.QuadPart,
            AGXW_SUBMIT_PERF_PHASE_SETUP);
    }
    diag_stage = 4;
    cmdbuf_capacity = pSubmitCommand->DmaBufferSize -
                      sizeof(struct agxw_dma_header);
    /* Claim the preallocated scratch if it is free and large enough,
     * otherwise allocate exactly as before. The CAS is not a lock: a losing
     * caller takes the old path rather than waiting, so concurrent submissions
     * never serialize on it. */
    if (adapter->SubmitScratchCmdbuf != NULL &&
        cmdbuf_capacity <= adapter->SubmitScratchCmdbufBytes &&
        InterlockedCompareExchange(&adapter->SubmitScratchInUse, 1, 0) == 0) {
        scratch_owned = TRUE;
        cmdbuf = (uint8_t *)adapter->SubmitScratchCmdbuf;
        preflight = (struct agxw_submit_preflight *)
            adapter->SubmitScratchPreflight;
        memory = (struct ntasi_agx_submission_memory_plan *)
            adapter->SubmitScratchMemoryPlan;
        transaction = (struct agxw_submit_transaction *)
            adapter->SubmitScratchTransaction;
        publication =
            (PAGXW_SUBMIT_PUBLICATION)adapter->SubmitScratchPublication;
        resolution_storage = adapter->SubmitResolutionScratch != NULL
                                 ? &adapter->SubmitResolutionScratch->resolution
                                 : NULL;
        /* Reused, so this replaces the zeroing ExAllocatePool2 used to do. */
        RtlZeroMemory(cmdbuf, cmdbuf_capacity);
        RtlZeroMemory(preflight, sizeof(*preflight));
        RtlZeroMemory(memory, sizeof(*memory));
        RtlZeroMemory(transaction, sizeof(*transaction));
        RtlZeroMemory(publication, sizeof(*publication));
        (void)InterlockedIncrement64(&adapter->SubmitScratchHitCount);
    } else {
        (void)InterlockedIncrement64(&adapter->SubmitScratchMissCount);
        cmdbuf = (uint8_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, cmdbuf_capacity, AGXW_SUBMIT_CMDBUF_TAG);
        preflight = (struct agxw_submit_preflight *)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(*preflight), AGXW_SUBMIT_PREFLIGHT_TAG);
        memory = (struct ntasi_agx_submission_memory_plan *)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(*memory), AGXW_SUBMIT_MEMORY_TAG);
        transaction = (struct agxw_submit_transaction *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*transaction),
            AGXW_SUBMIT_TRANSACTION_TAG);
        publication = (PAGXW_SUBMIT_PUBLICATION)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*publication),
            AGXW_SUBMIT_PUBLICATION_TAG);
    }
    if (cmdbuf == NULL || preflight == NULL || memory == NULL ||
        transaction == NULL || publication == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    diag_stage = 5;

    RtlZeroMemory(&view, sizeof(view));
    RtlZeroMemory(&source, sizeof(source));
    RtlZeroMemory(&read_context, sizeof(read_context));
    RtlZeroMemory(&header, sizeof(header));
    RtlZeroMemory(&memory_options, sizeof(memory_options));
    RtlZeroMemory(reserve_command_count, sizeof(reserve_command_count));
    /* transaction and publication are NOT re-zeroed here: ExAllocatePool2
     * zeroes on allocation by contract, and they were allocated a few lines
     * above. That was about 48 KiB of redundant memset per submit. */
    {
        uint32_t index;

        for (index = 0u; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++)
            scene_slot[index] = UINT32_MAX;
    }

    KeEnterCriticalRegion();
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope,
        AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_WAIT);
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    perf_lock_hold_start = AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_PREFLIGHT_PLAN);
    perf_lock_held = perf_scope.active != 0u ? TRUE : FALSE;
    diag_stage = 6;
    if (InterlockedCompareExchange(&adapter->PagingPoisoned, 0, 0) != 0) {
        status = STATUS_DEVICE_HARDWARE_ERROR;
        goto unlock;
    }
    if (InterlockedCompareExchange(
            &adapter->CompletionPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) != 0) {
        status = STATUS_DEVICE_HARDWARE_ERROR;
        goto unlock;
    }
    if (adapter->Stopping || !adapter->Started ||
        !adapter->HardwarePrepared || !adapter->FirmwareBooted ||
        !adapter->ResourceContractValid || !adapter->ContextBackendInstalled) {
        status = STATUS_DEVICE_NOT_READY;
        goto unlock;
    }
    status = AgxwResolveSubmitContextLocked(
        pSubmitCommand->hContext, adapter, &view);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_vm_id = view.VmId;
    device = adapter->UserDevices[view.VmId];
    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC &&
        device->Adapter == adapter) {
        diag_owner_pid = (uint32_t)(ULONG_PTR)AgxwProcessOwnerPidLocked(
            adapter, device->KmdProcess);
    }
    diag_stage = 7;
    if (adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].start == 0u ||
        adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].length <
            NTASI_AGX_RESOURCE_PAGE_SIZE) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    /* Match Asahi's submission model: an in-flight fragment/compute event is
     * a firmware dependency, not a CPU admission fence. Snapshot it while
     * DeviceLock freezes the queue ledger, then keep that same lock through
     * plan construction and ntasi_agx_queue_prepare below. The prepared record
     * prevents release_idle_slots() from releasing the snapshotted source slot
     * while backing preparation temporarily drops DeviceLock. Thus an active
     * source becomes the byte-exact firmware barrier Honeykrisp requested,
     * while an already idle source contributes no barrier, without sleeping
     * the submit thread for the preceding GPU job to retire. */
    status = AgxwQueueQueryPriorEventsLocked(
        adapter, view.ContextId, view.QueueGeneration, prior_events);
    if (!NT_SUCCESS(status))
        goto unlock;
    source.read64 = AgxwSubmitRead64;
    source.read = AgxwSubmitReadPhysical;
    read_context.Adapter = adapter;
    read_context.VmId = view.VmId;
    source.context = &read_context;
    source.ttbat_physical = adapter->ResourceInventory.ranges[
        NTASI_AGX_RESOURCE_TTBS].start;
    source.vm_id = view.VmId;
    submit_private = (const struct agxw_submit_private *)
        pSubmitCommand->pDmaBufferPrivateData;
    /* Honeykrisp writes the DMA buffer before the same system barrier that
     * releases its complete v5 clean set. Attach that proof to this early
     * gather too: WC staging otherwise takes the legacy all-core publisher
     * before the later submit-wide run can see the contract. The predicate
     * fails closed for every legacy, foreign, or malformed declaration. */
    {
        AGXW_DIRECT_FLUSH_RUN dma_flush_run;
        NTSTATUS dma_flush_status;

        AgxwDirectFlushRunBeginAccounted(
            adapter, &dma_flush_run, FALSE,
            AgxwDirectFlushAccountingNone);
        dma_flush_run.HostWritesReleased =
            agxw_submit_private_host_writes_released(submit_private)
                ? TRUE
                : FALSE;
        status = AgxwSubmitApplyShadowRangePolicyLocked(
            adapter, &source,
            (uint64_t)pSubmitCommand->DmaBufferVirtualAddress,
            (uint64_t)pSubmitCommand->DmaBufferSize,
            AGXW_SUBMIT_SHADOW_SYNC_TO_GPU,
            AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
            FALSE, NULL, NULL, &dma_flush_run);
        dma_flush_status =
            AgxwDirectFlushRunFinish(adapter, &dma_flush_run);
        if (NT_SUCCESS(status))
            status = dma_flush_status;
    }
    KeMemoryBarrier();
    /* First synchronize only the DMA range selected by this context's live
     * UAT. The old adapter-global pass copied every allocation from every
     * process and was both the dominant DWM cost and a coherency violation. */
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_stage = 8;
    AgxwSubmitDiagCaptureDmaPathLocked(
        adapter, &source,
        (uint64_t)pSubmitCommand->DmaBufferVirtualAddress);
    result = agxw_dma_fetch_command_profile(
        AgxwHardwareProfile(adapter),
        &source, (uint64_t)pSubmitCommand->DmaBufferVirtualAddress,
        pSubmitCommand->DmaBufferSize, cmdbuf, cmdbuf_capacity,
        &header, &failure_va);
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        (void)InterlockedExchange(
            &adapter->SubmitDiagDmaFetchStatus, (LONG)result);
        AgxwSubmitDiagStore64(
            &adapter->SubmitDiagDmaFailureVaLow,
            &adapter->SubmitDiagDmaFailureVaHigh, failure_va);
    }
    status = AgxwSubmitDmaStatus(result);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_stage = 9;

    result = agxw_submit_preflight_build(
        cmdbuf, header.cmdbuf_size,
        (const struct agxw_submit_private *)
            pSubmitCommand->pDmaBufferPrivateData,
        pSubmitCommand->DmaBufferUmdPrivateDataSize,
        prior_events[0], prior_events[1], preflight);
    if (result != AGXW_SUBMIT_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto unlock;
    }
    diag_stage = 10;
    {

        /* Version 2 makes attachments an explicit complete GPU write set.
         * An older/incomplete UMD remains legal while every UAT leaf is
         * direct.  If any fallback-shadow page exists, however, an unknown
         * shader device-address store could make fence-visible source bytes
         * stale.
         *
         * That risk is real, but faulting is the wrong answer to it.
         * Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to reset the
         * whole adapter, and this is where the desktop actually dies:
         * measured 2026-08-19 (driver 0.1.582) write_set_fault_count 2 ==
         * completion_fault_reports 2, first fault fence 111 reason
         * FAULT_TRANSPORT, with every work queue drained, every submission
         * notified, tdr_fence_census_outstanding 0 and
         * query_engine_status_count 0.  Nothing was hung; dxgkrnl never even
         * asked whether the engine was responsive, because this driver had
         * declared a fault.  Adapter reset -> FirmwareBooted cleared -> DWM's
         * CreateDevice refused -> DWM exits.
         *
         * It also fires precisely when the CDD source shadow is incompletely
         * provisioned (that is what puts AllocationFallbackInUse != 0 -- see
         * the 766-of-5808-page prefix), so the provisioning gap and the dead
         * desktop are the same bug seen from two ends.
         *
         * Trade it honestly: completing the packet risks stale source bytes
         * in one submission, i.e. a visual artifact.  Faulting it guarantees
         * an adapter reset and no desktop at all.  Complete, and count, so a
         * real incidence stays visible rather than becoming invisible. */
        if (((submit_private->flags &
              AGXW_SUBMIT_WRITE_SET_COMPLETE) == 0u ||
             (submit_private->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
              submit_private->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
              submit_private->version != AGXW_SUBMIT_PRIVATE_VERSION_V5) ||
             (submit_private->flags &
              AGXW_SUBMIT_READ_SET_COMPLETE) == 0u ||
             (submit_private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
              (submit_private->flags &
               AGXW_SUBMIT_CLEAN_SET_COMPLETE) == 0u)) &&
            InterlockedCompareExchange(
                &adapter->AllocationFallbackInUse, 0, 0) != 0) {
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (void)InterlockedIncrement(&adapter->WriteSetFaultCount);
                (void)InterlockedExchange(
                    &adapter->WriteSetFaultLastFlags,
                    (LONG)submit_private->flags);
            }
            if (!AgxwCompletionEnqueueImmediateFence(
                    adapter, pSubmitCommand->SubmissionFenceId, FALSE)) {
                AgxwSubmitNotePoison(adapter, 23);
            }
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
            goto unlock;
        }
    }
    has_render = AgxwSubmitPlanContainsRender(&preflight->plan);
    memory_options.measured_clusters = AGXW_T6020_CLUSTER_COUNT;
    /* Both clustered and non-clustered diagnostic builds consumed the full
     * fragment ring without a terminal.  Restore the ordinary measured T6020
     * topology so the rolling TDR record diagnoses the WDDM scene/lifetime
     * boundary without carrying a disproven serializer override. */
    /* TPC is persistent render-only backing. A compute-only submission made
     * after a render still sees a nonzero queue TPC, but must not carry it in
     * its per-submission memory plan: there is no Scene and therefore no TPC
     * binding to prepare. Feeding that retained size into the compute plan
     * made BackingPrepare reject the valid render-to-compute copy before
     * materialization at its final_tpc_size/SceneMask invariant. */
    memory_options.existing_tpc_size = has_render ?
        AgxwQueueTpcCurrentSizeLocked(
            adapter, view.ContextId, view.QueueGeneration) : 0u;
    result = ntasi_agx_submission_memory_plan_build(
        &preflight->plan, &memory_options, memory);
    if (result != NTASI_AGX_SUBMISSION_MEMORY_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto unlock;
    }
    RtlCopyMemory(
        reserve_command_count, preflight->plan.command_count,
        sizeof(reserve_command_count));
    if (has_render) {
        uint32_t index;

        if (preflight->plan.optional_vertex_init_count == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        for (index = 0u; index < memory->command_count; index++) {
            if (preflight->plan.commands[index].cmd_type !=
                NTASI_KMD_UAPI_CMD_RENDER)
                continue;
            if (first_render == UINT32_MAX)
                first_render = index;
            if (memory->commands[index].tile_info.min_tvb_blocks >
                required_tvb_blocks)
                required_tvb_blocks =
                    memory->commands[index].tile_info.min_tvb_blocks;
        }
        if (first_render == UINT32_MAX || required_tvb_blocks == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        diag_stage = 11;
        status = AgxwQueuePredictInitBufferLocked(
            adapter, view.ContextId, view.QueueGeneration,
            required_tvb_blocks, &need_init_buffer);
        if (!NT_SUCCESS(status))
            goto unlock;
#if AGXW_DEBUG_SUPPRESS_INIT_BUFFER
        need_init_buffer = FALSE;
#endif
        memory_options.init_buffer_prediction_valid = 1u;
        memory_options.init_buffer_predicted = need_init_buffer ? 1u : 0u;
        if (need_init_buffer) {
            if (reserve_command_count[0] == UINT32_MAX) {
                status = STATUS_INTEGER_OVERFLOW;
                goto unlock;
            }
            reserve_command_count[0]++;
        }
    } else {
        if (preflight->plan.optional_vertex_init_count != 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        memory_options.init_buffer_prediction_valid = 1u;
    }

    device = adapter->UserDevices[view.VmId];
    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter != adapter || device->SystemDevice ||
        device->VmId != view.VmId) {
        status = STATUS_INVALID_HANDLE;
        goto unlock;
    }
    (void)InterlockedIncrement(&adapter->SubmissionPublicationInFlight);
    publication_in_flight = TRUE;
    diag_stage = 12;
    /* Shed prior-submission barriers whose source has provably already
     * terminated.
     *
     * This machinery -- the snapshot, the terminal receipts published by the
     * completion path, the proof core in core/agxw_barrier_elision.c and its
     * whole diagnostics surface -- was built end to end and then never called.
     * It had zero callers in the tree, so every submission carried a firmware
     * barrier on the previous one whether or not that one had already retired,
     * and the driver serialized itself behind work the GPU had finished.
     *
     * It is safe to call unconditionally because it fails closed: a barrier is
     * dropped only when the source pipe identity matches AND the terminal
     * receipt matches token, scheduler fence, queue id, queue generation, pipe
     * and target stamp exactly. Every other case returns a named reason and
     * leaves the barrier in place, so an unproven source keeps its ordering.
     *
     * It runs after the plan is built and before the reservation, which is the
     * only window where the plan is final and nothing has been published yet.
     * The retirement wait above still bounds the racing case the .243 run
     * found; this only removes the barriers that wait would have proven
     * redundant anyway. */
    AgxwQueueElideRedundantPriorBarriersLocked(
        adapter, view.ContextId, view.QueueGeneration, &preflight->plan);
    status = AgxwQueueSubmitTransactionReserveLocked(
        adapter, &view, &preflight->plan, reserve_command_count,
        transaction);
    if (!NT_SUCCESS(status))
        goto unlock;
    if (has_render) {
        uint32_t index;
        uint64_t predicted_mask = need_init_buffer ?
            (UINT64_C(1) << first_render) : 0u;

        diag_stage = 13;
        status = AgxwQueueEnsureTvbForRenderLocked(
            adapter, view.ContextId, view.QueueGeneration,
            required_tvb_blocks, &tvb_grew);
        if (!NT_SUCCESS(status))
            goto unlock;
        if (tvb_grew)
            actual_init_mask |= UINT64_C(1) << first_render;
        for (index = 0u;
             index < preflight->plan.hardware_command_count; index++) {
            BOOLEAN rebind = FALSE;
            uint64_t bit = UINT64_C(1) << index;

            if (preflight->plan.commands[index].cmd_type !=
                NTASI_KMD_UAPI_CMD_RENDER)
                continue;
            diag_stage = 14;
            status = AgxwQueueSceneBeginLocked(
                adapter, view.ContextId, view.QueueGeneration,
                &scene_slot[index], &rebind);
            if (!NT_SUCCESS(status))
                goto unlock;
            scene_mask |= bit;
            if (rebind) {
                rebind_mask |= bit;
                actual_init_mask |= bit;
            }
        }
#if AGXW_DEBUG_SUPPRESS_INIT_BUFFER
        actual_init_mask = 0u;
#endif
        if (actual_init_mask != predicted_mask) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto unlock;
        }
        memory_options.init_buffer_mask = actual_init_mask;
        result = ntasi_agx_submission_memory_plan_build(
            &preflight->plan, &memory_options, memory);
        if (result != NTASI_AGX_SUBMISSION_MEMORY_OK ||
            memory->final_tpc_size == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        /* TVB growth updates the queue-retained block count. Refresh the view
         * before materialization so its resource snapshot is the live one. */
        status = AgxwResolveSubmitContextLocked(
            pSubmitCommand->hContext, adapter, &view);
        if (!NT_SUCCESS(status))
            goto unlock;
    }
    diag_stage = 15;
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope,
        AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION);
    status = AgxwQueueSubmitBackingPrepareLocked(
        adapter, device, &view, memory, transaction, scene_slot,
        scene_mask, rebind_mask, &backing);
    if (!NT_SUCCESS(status))
        goto unlock;
    backing_prepared = TRUE;
    scenes_transferred = TRUE;
    scene_mask = 0u;
    rebind_mask = 0u;
    status = AgxwSubmitResolutionBeginLocked(
        adapter, device, &source, resolution_storage,
        &resolution_epoch);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_stage = 16;
    status = AgxwSubmitRetainDeclaredReadSetLocked(
        adapter, device, &source, submit_private, backing,
        &resolution_epoch.WalkCache, &resolution_epoch.Cache);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_stage = 17;
    status = AgxwSubmitRetainAttachmentsWritebackLocked(
        adapter, device, &source, &preflight->plan, backing,
        &resolution_epoch.WalkCache, &resolution_epoch.Cache);
    if (!NT_SUCCESS(status))
        goto unlock;
    AgxwSubmitCountAttachmentWriteSet(adapter, &preflight->plan);
    if (!AgxwQueueSubmitBackingHasWritebackLocked(backing)) {
        /* The expected 64-KiB/direct-coalesce path does not touch the
         * fallback serialization event and retains normal queue depth. */
        if (AgxwDiagnosticsCountersEnabled(adapter)) {
            (VOID)InterlockedIncrement(
                &adapter->AllocationShadowGateBypassCount);
        }
    } else {
        LARGE_INTEGER perf_lock_hold_end;

        /* Only fragmented native-shadow outputs serialize. Completion needs
         * DeviceLock to copy out and signal this event, so never wait while
         * holding it. The callback is already required to run at PASSIVE. */
        perf_lock_hold_end = AgxwSubmitPerfTransition(
            adapter, &perf_scope,
            AGXW_SUBMIT_PERF_PHASE_SHADOW_GATE_WAIT);
        AgxwSubmitResolutionEndLocked(adapter, &resolution_epoch);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (perf_lock_held) {
            AgxwPerfRecordQpcInterval(
                &adapter->SubmitPerfDeviceLockHoldSegments,
                &adapter->SubmitPerfDeviceLockHoldTicks,
                perf_lock_hold_start, perf_lock_hold_end);
            perf_lock_held = FALSE;
        }
        diag_stage = 18;
        status = AgxwAcquireAllocationShadowSubmission(adapter);
        KeEnterCriticalRegion();
        (void)AgxwSubmitPerfTransition(
            adapter, &perf_scope,
            AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_REACQUIRE_WAIT);
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        if (AgxwDiagnosticsCountersEnabled(adapter)) {
            (VOID)InterlockedIncrement64(
                &adapter->SubmitVaCacheLockRestarts);
        }
        perf_lock_hold_start = AgxwSubmitPerfTransition(
            adapter, &perf_scope,
            AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION);
        perf_lock_held = perf_scope.active != 0u ? TRUE : FALSE;
        if (!NT_SUCCESS(status)) {
            fallback_gate_fault = TRUE;
            goto unlock;
        }
        fallback_gate_acquired = TRUE;
        diag_stage = 19;
        backing_stage_start = AgxwPerfCounterStart(adapter);
        status = AgxwQueueSubmitBackingValidateWritebackLocked(
            adapter, backing);
        if (NT_SUCCESS(status))
            status = AgxwQueueSubmitBackingValidateReadsLocked(
                adapter, backing);
        AgxwSubmitBackingPerfStop(
            adapter, AGXW_SUBMIT_BACKING_PERF_VALIDATION,
            backing_stage_start);
        if (status == STATUS_RETRY) {
            /* Paging replaced a clean fallback leaf while the lock was
             * dropped. Rebuild the full exact vector from the live VM before
             * any heap/token/firmware publication. */
            backing_stage_start = AgxwPerfCounterStart(adapter);
            status = AgxwQueueSubmitBackingResetWritebackLocked(
                adapter, backing);
            if (NT_SUCCESS(status))
                status = AgxwQueueSubmitBackingResetReadsLocked(
                    adapter, backing);
            if (NT_SUCCESS(status))
                status = AgxwResolveSubmitContextLocked(
                    pSubmitCommand->hContext, adapter, &view);
            AgxwSubmitBackingPerfStop(
                adapter, AGXW_SUBMIT_BACKING_PERF_REBUILD,
                backing_stage_start);
            if (NT_SUCCESS(status)) {
                read_context.VmId = view.VmId;
                source.vm_id = view.VmId;
                device = adapter->UserDevices[view.VmId];
                if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
                    device->Adapter != adapter || device->SystemDevice ||
                    device->VmId != view.VmId) {
                    status = STATUS_INVALID_HANDLE;
                } else {
                    if (AgxwDiagnosticsCountersEnabled(adapter)) {
                        (VOID)InterlockedIncrement64(
                            &adapter->SubmitResolutionCacheEpochRestarts);
                    }
                    status = AgxwSubmitResolutionBeginLocked(
                        adapter, device, &source, resolution_storage,
                        &resolution_epoch);
                }
                diag_stage = 20;
                if (NT_SUCCESS(status)) {
                    status = AgxwSubmitRetainDeclaredReadSetLocked(
                        adapter, device, &source, submit_private, backing,
                        &resolution_epoch.WalkCache,
                        &resolution_epoch.Cache);
                }
                if (NT_SUCCESS(status))
                    status = AgxwSubmitRetainAttachmentsWritebackLocked(
                        adapter, device, &source, &preflight->plan, backing,
                        &resolution_epoch.WalkCache,
                        &resolution_epoch.Cache);
            }
        }
        if (!NT_SUCCESS(status)) {
            fallback_gate_fault = TRUE;
            goto unlock;
        }
        if (!AgxwQueueSubmitBackingHasWritebackLocked(backing)) {
            AgxwReleaseAllocationShadowSubmission(adapter);
            fallback_gate_acquired = FALSE;
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (VOID)InterlockedIncrement(
                    &adapter->AllocationShadowGateBypassCount);
            }
        }
        if (adapter->SubmitActiveResolutionCache == NULL) {
            status = AgxwSubmitResolutionBeginLocked(
                adapter, device, &source, resolution_storage,
                &resolution_epoch);
            if (!NT_SUCCESS(status)) {
                fallback_gate_fault = TRUE;
                goto unlock;
            }
        }
    }
    /* This is the sole broad synchronization boundary. It runs after every
     * possible DeviceLock drop and mapping-generation rebuild. The fragmented
     * write gate, when needed, remains owned across this block. */
    if (adapter->SubmitActiveResolutionCache != &resolution_epoch.Cache ||
        adapter->SubmitActiveUatWalkCache != &resolution_epoch.WalkCache) {
        status = STATUS_INVALID_DEVICE_STATE;
        if (fallback_gate_acquired)
            fallback_gate_fault = TRUE;
        goto unlock;
    }
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_FINAL_SYNC);
    status = AgxwSubmitSyncAllInputsForGpuLocked(
        adapter, &source, &view, submit_private, &preflight->plan, backing,
        &diag_stage, &diag_plan_failure_va);
    if (!NT_SUCCESS(status)) {
        if (fallback_gate_acquired)
            fallback_gate_fault = TRUE;
        goto unlock;
    }
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope,
        AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION);
    if (AgxwQueueSubmitBackingHasWritebackLocked(backing)) {
        diag_stage = 23;
        if (!fallback_gate_acquired) {
            status = STATUS_INVALID_DEVICE_STATE;
            fallback_gate_fault = TRUE;
            goto unlock;
        }
        status = AgxwQueueSubmitBackingClaimWritebackGateLocked(
            adapter, backing);
        if (!NT_SUCCESS(status)) {
            fallback_gate_fault = TRUE;
            goto unlock;
        }
        fallback_gate_acquired = FALSE;
    }
    diag_stage = 24;
    transaction->materialize_diag.read_clock = perf_measure ?
        AgxwSubmitMaterializeClock : NULL;
    transaction->materialize_diag.clock_context = NULL;
    {
        LARGE_INTEGER core_start;
        LARGE_INTEGER core_end;

        core_start.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        status = AgxwQueueSubmitTransactionMaterializeLocked(
            adapter, &view, &preflight->plan, memory, backing,
            transaction);
        core_end.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        if (perf_measure) {
            (VOID)InterlockedIncrement64(&adapter->MaterializeCoreCalls);
            if (core_end.QuadPart >= core_start.QuadPart) {
                AgxwSubmitPerfAdd64(
                    &adapter->MaterializeCoreTicks,
                    (uint64_t)(core_end.QuadPart - core_start.QuadPart));
            }
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeValidateTicks,
                transaction->materialize_diag.validate_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeDryRunTicks,
                transaction->materialize_diag.dry_run_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeGlobalClearTicks,
                transaction->materialize_diag.global_clear_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeVmClearTicks,
                transaction->materialize_diag.vm_clear_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeWriteRunTicks,
                transaction->materialize_diag.write_run_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeGlobalClearBytes,
                transaction->materialize_diag.global_clear_bytes);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeVmClearBytes,
                transaction->materialize_diag.vm_clear_bytes);
        }
    }
    if (!NT_SUCCESS(status))
        goto unlock;
    {
        LARGE_INTEGER capture_start;
        LARGE_INTEGER capture_end;

        capture_start.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        AgxwSubmitDiagCaptureComputeMaterializedLocked(
            adapter, &source, &view, &preflight->plan, backing,
            transaction);
        AgxwSubmitDiagCaptureRenderMaterializedLocked(
            adapter, &source, &view, &preflight->plan, memory, backing,
            transaction, pSubmitCommand->SubmissionFenceId,
            memory_options.init_buffer_prediction_valid,
            memory_options.init_buffer_predicted, actual_init_mask);
        capture_end.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        if (perf_measure) {
            (VOID)InterlockedIncrement64(
                &adapter->MaterializeCaptureCalls);
            if (capture_end.QuadPart >= capture_start.QuadPart) {
                AgxwSubmitPerfAdd64(
                    &adapter->MaterializeCaptureTicks,
                    (uint64_t)(capture_end.QuadPart -
                               capture_start.QuadPart));
            }
        }
    }
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        uint32_t index;

        for (index = 0u;
             index < preflight->plan.hardware_command_count; index++) {
            if (preflight->plan.commands[index].cmd_type !=
                NTASI_KMD_UAPI_CMD_COMPUTE)
                continue;
            AgxwSubmitDiagStore64(
                &adapter->SubmitDiagWorkDvaLow,
                &adapter->SubmitDiagWorkDvaHigh,
                transaction->materialized.commands[index].work_dva[0]);
            break;
        }
        (void)InterlockedExchange(
            &adapter->SubmitDiagComputeRingCount,
            (LONG)transaction->materialized.ring_count[2]);
        (void)InterlockedExchange(
            &adapter->SubmitDiagTargetStamp,
            (LONG)transaction->reservation.target_stamp[2]);
        (void)InterlockedExchange(&adapter->SubmitDiagPhase, 2);
    }
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_PUBLICATION);
    diag_stage = 25;
    status = AgxwQueueSubmitBackingPublishLocked(adapter, backing);
    if (!NT_SUCCESS(status))
        goto unlock;
    backing_published = TRUE;
    diag_stage = 26;
    status = AgxwQueueSubmitBackingAttachTokenLocked(
        adapter, backing, transaction);
    if (!NT_SUCCESS(status))
        goto unlock;
    backing_attached = TRUE;
    diag_stage = 27;
    status = AgxwCompletionOwnerRegisterLocked(
        adapter, &transaction->reservation,
        pSubmitCommand->SubmissionFenceId, &owner_slot);
    if (!NT_SUCCESS(status))
        goto unlock;
    owner_registered = TRUE;
    diag_stage = 28;
    status = AgxwQueueSubmitTransactionArmLocked(
        adapter, transaction, pSubmitCommand->SubmissionFenceId,
        TRUE, TRUE);
    if (!NT_SUCCESS(status))
        goto unlock;
    queue_armed = TRUE;
    diag_stage = 29;
    status = AgxwCompletionOwnerArmLocked(
        adapter, owner_slot, &transaction->reservation);
    if (!NT_SUCCESS(status))
        goto unlock;
    owner_armed = TRUE;

    /* One operation owns pending_submissions++ and KickFW. A full mailbox is
     * provably pre-write and can be retried without incrementing twice. */
    {
        ULONGLONG deadline = KeQueryInterruptTime() +
                             AGXW_SUBMIT_ASC_RETRY_BUDGET_100NS;
        LARGE_INTEGER retry_delay;

        retry_delay.QuadPart = -AGXW_SUBMIT_ASC_RETRY_DELAY_100NS;
        status = STATUS_IO_TIMEOUT;
        for (;;) {
            diag_stage = 30;
            status = AgxwQueueSubmitBackingOperationAcquireLocked(
                adapter, backing);
            if (status != STATUS_IO_TIMEOUT)
                break;
            if (adapter->Stopping ||
                InterlockedCompareExchange(
                    &adapter->MailboxPoisoned, 0, 0) != 0)
                break;
            if (KeQueryInterruptTime() >= deadline)
                break;
            AgxwSubmitDelayCounted(
                adapter, &retry_delay,
                &adapter->SubmitPerfTransportWaitTicks,
                &adapter->SubmitPerfTransportWaitSleeps, NULL);
        }
        if (!NT_SUCCESS(status))
            goto unlock;
    }

    diag_stage = 31;
    status = AgxwSubmitPublicationPrepareLocked(
        adapter, &view, transaction, owner_slot, publication);
    if (!NT_SUCCESS(status))
        goto unlock;
    {
        ULONGLONG deadline = KeQueryInterruptTime() +
                             AGXW_SUBMIT_ASC_RETRY_BUDGET_100NS;
        LARGE_INTEGER retry_delay;
        BOOLEAN committed = FALSE;
        BOOLEAN terminal_faulted = FALSE;

        retry_delay.QuadPart = -AGXW_SUBMIT_ASC_RETRY_DELAY_100NS;
        status = STATUS_IO_TIMEOUT;
        for (;;) {
            BOOLEAN irreversible = FALSE;

            if (AgxwDiagnosticsCountersEnabled(adapter))
                (void)InterlockedIncrement(&adapter->SubmitTransportAttempts);
            diag_stage = 32;
            status = AgxwSubmitPublicationTransportOnceLocked(
                publication, &irreversible, &committed);
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (void)InterlockedExchange(
                    &adapter->SubmitTransportStatus, (LONG)status);
                (void)InterlockedExchange(
                    &adapter->SubmitTransportCommitted, committed ? 1 : 0);
                (void)InterlockedExchange(
                    &adapter->SubmitTransportIrreversible,
                    irreversible ? 1 : 0);
            }
            if (irreversible && !visibility_irreversible) {
                NTSTATUS publish_status;

                visibility_irreversible = TRUE;
                /* These two allocation-free state transitions were fully
                 * prevalidated while DeviceLock excluded completion. Make
                 * the scheduler fence durable before ancillary metadata
                 * consumption, so any later invariant failure can be
                 * terminalized through the ordinary scheduler-fault route. */
                publish_status =
                    AgxwQueueSubmitBackingMarkWritebackDirtyLocked(
                        adapter, backing);
                if (NT_SUCCESS(publish_status))
                    publish_status =
                        AgxwQueueSubmitTransactionPublishLocked(
                            adapter, transaction, TRUE, TRUE, TRUE);
                if (NT_SUCCESS(publish_status)) {
                    queue_published = TRUE;
                    queue_armed = FALSE;
                    publish_status = AgxwCompletionOwnerPublishLocked(
                        adapter, owner_slot,
                        transaction->reservation.token);
                }
                if (NT_SUCCESS(publish_status)) {
                    owner_published = TRUE;
                    publish_status = AgxwQueueMarkFirmwareObserved(
                        adapter, view.ContextId,
                        view.QueueGeneration);
                }
                if (NT_SUCCESS(publish_status))
                    publish_status = AgxwSubmitPublicationConsumeLocked(
                        publication);
                if (AgxwDiagnosticsCountersEnabled(adapter)) {
                    (void)InterlockedExchange(
                        &adapter->SubmitPublishStatus, (LONG)publish_status);
                }
                if (!NT_SUCCESS(publish_status)) {
                    NTSTATUS terminal_status = STATUS_SUCCESS;

                    /* No INVALID_PARAMETER is legal after firmware could
                     * observe work. If normal queue publication failed, turn
                     * the still-armed exact record into a retained terminal
                     * outcome; if it succeeded, fail that published record.
                     * In both cases owner publication gives dxgkrnl exactly
                     * one fault notification and backing stays token-owned. */
                    if (!owner_published) {
                        terminal_status = AgxwCompletionOwnerPublishLocked(
                            adapter, owner_slot,
                            transaction->reservation.token);
                        if (NT_SUCCESS(terminal_status))
                            owner_published = TRUE;
                    }
                    if (!queue_published &&
                        NT_SUCCESS(terminal_status)) {
                        terminal_status =
                            AgxwQueueSubmitTransactionFailIrreversibleLocked(
                                adapter, transaction,
                                NTASI_AGX_QUEUE_FAULT_TRANSPORT);
                        if (NT_SUCCESS(terminal_status)) {
                            queue_published = TRUE;
                            queue_armed = FALSE;
                        }
                    }
                    if (queue_published && owner_published &&
                        AgxwQueueCompletionFailAllLocked(
                            adapter, NTASI_AGX_QUEUE_FAULT_TRANSPORT) ==
                            AGXW_COMPLETION_OK) {
                        terminal_faulted = TRUE;
                        if (AgxwDiagnosticsCountersEnabled(adapter)) {
                            (void)InterlockedExchange(
                                &adapter->SubmitTerminalFaulted, 1);
                        }
                        ddi_success = TRUE;
                        status = STATUS_SUCCESS;
                    } else {
                        /* This is memory/state corruption after an accepted
                         * send. Retain every owner and force adapter fail-stop;
                         * returning INVALID_PARAMETER would be even worse and
                         * would orphan a scheduler packet the KMD accepted. */
                        AgxwSubmitNotePoison(adapter, 16);
                        (void)InterlockedExchange(
                            &adapter->MailboxPoisoned, 1);
                        ddi_success = TRUE;
                        status = STATUS_SUCCESS;
                    }
                    break;
                }
            }
            if (committed || status != STATUS_IO_TIMEOUT)
                break;
            if (adapter->Stopping ||
                InterlockedCompareExchange(
                    &adapter->MailboxPoisoned, 0, 0) != 0)
                break;
            if (KeQueryInterruptTime() >= deadline)
                break;
            AgxwSubmitDelayCounted(
                adapter, &retry_delay,
                &adapter->SubmitPerfTransportWaitTicks,
                &adapter->SubmitPerfTransportWaitSleeps, NULL);
        }
        if (terminal_faulted) {
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        } else if (committed && queue_published && owner_published) {
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        } else if (visibility_irreversible && queue_published &&
                   owner_published &&
                   AgxwQueueCompletionFailAllLocked(
                       adapter, NTASI_AGX_QUEUE_FAULT_TRANSPORT) ==
                       AGXW_COMPLETION_OK) {
            /* Some pipe send was accepted or could have been accepted. The
             * KMD must own the scheduler packet and complete it faulted; a
             * public INVALID_PARAMETER would orphan firmware-visible work. */
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (void)InterlockedExchange(
                    &adapter->SubmitTerminalFaulted, 1);
            }
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        } else if (!visibility_irreversible) {
            goto unlock;
        }
    }
unlock:
    AgxwSubmitResolutionEndLocked(adapter, &resolution_epoch);
    perf_lock_hold_end.QuadPart = 0;
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_CLEANUP);
    if (ddi_success && queue_published && owner_published &&
        AgxwDiagnosticsCountersEnabled(adapter))
        (void)InterlockedExchange(&adapter->SubmitDiagPhase, 3);
    if (!ddi_success && !visibility_irreversible) {
        NTSTATUS cleanup;

        if (publication != NULL && publication->Adapter != NULL &&
            (publication->Prepared || publication->Staged ||
             publication->ThresholdRaised ||
             publication->TransportPrepared)) {
            cleanup = AgxwSubmitPublicationRollbackLocked(publication);
            if (!NT_SUCCESS(cleanup))
                AgxwSubmitNotePoison(adapter, 17);
        }
        if (owner_armed) {
            cleanup = AgxwCompletionOwnerUnarmLocked(
                adapter, owner_slot, transaction->reservation.token);
            if (NT_SUCCESS(cleanup))
                owner_armed = FALSE;
            else
                AgxwSubmitNotePoison(adapter, 18);
        }
        if (transaction != NULL &&
            (transaction->state == AGXW_SUBMIT_TRANSACTION_RESERVED ||
             transaction->state == AGXW_SUBMIT_TRANSACTION_PREPARED ||
             transaction->state == AGXW_SUBMIT_TRANSACTION_ARMED)) {
            cleanup = AgxwQueueSubmitTransactionAbortLocked(
                adapter, transaction, FALSE);
            if (NT_SUCCESS(cleanup))
                queue_armed = FALSE;
            else
                AgxwSubmitNotePoison(adapter, 19);
        }
        if (!scenes_transferred &&
            (scene_mask != 0u || rebind_mask != 0u)) {
            cleanup = AgxwSubmitScenesRollbackLocked(
                adapter, &view, scene_slot, &scene_mask, &rebind_mask);
            if (!NT_SUCCESS(cleanup))
                AgxwSubmitNotePoison(adapter, 20);
        }
        if (owner_registered && !owner_armed) {
            cleanup = AgxwCompletionOwnerAbortLocked(
                adapter, owner_slot, transaction->reservation.token);
            if (NT_SUCCESS(cleanup))
                owner_registered = FALSE;
            else
                AgxwSubmitNotePoison(adapter, 21);
        }
        if (backing_attached) {
            cleanup = AgxwQueueSubmitBackingRetireTokenLocked(
                adapter, transaction->reservation.token);
            if (NT_SUCCESS(cleanup)) {
                backing_attached = FALSE;
                backing = NULL;
            }
        } else if (backing_published) {
            cleanup = AgxwQueueSubmitBackingRetireLocked(
                adapter, backing);
            if (NT_SUCCESS(cleanup))
                backing = NULL;
        } else if (backing_prepared) {
            cleanup = AgxwQueueSubmitBackingAbortLocked(
                adapter, backing);
            if (NT_SUCCESS(cleanup))
                backing = NULL;
        }
        if (fallback_gate_acquired) {
            AgxwReleaseAllocationShadowSubmission(adapter);
            fallback_gate_acquired = FALSE;
        }
        if (fallback_gate_fault) {
            /* A valid scheduler packet may not expose a gate timeout/busy:
             * SubmitCommandVirtual permits only SUCCESS or malformed-input
             * INVALID_PARAMETER. Retain an asynchronous legal terminal and
             * let TDR/reset own the prior token if the gate timed out. */
            if (AgxwDiagnosticsCountersEnabled(adapter))
                (void)InterlockedIncrement(&adapter->GateFaultCount);
            if (!AgxwCompletionEnqueueImmediateFence(
                    adapter, pSubmitCommand->SubmissionFenceId, TRUE)) {
                AgxwSubmitNotePoison(adapter, 24);
            }
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        }
    }
    /* This counter owns only the executing DeviceLock-held publication
     * section, never a retained queue record. Persistent ledgers (and their
     * fail-stop policy) retain any state an incomplete rollback leaves behind;
     * keeping this transient owner raised after its stack and scratch are gone
     * deadlocks both the queued preempt wake and TDR abandonment. */
    if (publication_in_flight) {
        if (AgxwCompletionPublicationRelease(adapter) < 0) {
            (void)InterlockedExchange(
                &adapter->SubmissionPublicationInFlight, 0);
            AgxwSubmitNotePoison(adapter, 22);
        }
        publication_in_flight = FALSE;
    }
    if (perf_lock_held) {
        perf_lock_hold_end = KeQueryPerformanceCounter(NULL);
        perf_lock_held = FALSE;
    }
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (perf_lock_hold_end.QuadPart != 0) {
        AgxwPerfRecordQpcInterval(
            &adapter->SubmitPerfDeviceLockHoldSegments,
            &adapter->SubmitPerfDeviceLockHoldTicks,
            perf_lock_hold_start, perf_lock_hold_end);
    }
out:
    if (perf_scope.active != 0u &&
        perf_scope.active_phase != AGXW_SUBMIT_PERF_PHASE_CLEANUP) {
        (void)AgxwSubmitPerfTransition(
            adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_CLEANUP);
    }
    /* Scrub before free with RtlZeroMemory, not RtlSecureZeroMemory.
     *
     * These five buffers total roughly 210 KiB per submit (64 KiB cmdbuf plus
     * the preflight, memory-plan, transaction and publication structures), and
     * the secure variant lowers to a byte-at-a-time volatile loop on this
     * target -- measured and disassembled by this driver in
     * AgxwBackingPoolLeaseLocked. Paying that on every submission is the single
     * most expensive thing left on the teardown path.
     *
     * Nothing is weakened. Every consumer in this driver takes its pool memory
     * from ExAllocatePool2, which zeroes on allocation by contract, so the
     * scrub already protects nothing the allocator does not guarantee; it is
     * kept purely as hygiene against a legacy non-zeroing allocator elsewhere
     * in the system, and hygiene does not justify an order of magnitude. */
    if (scratch_owned) {
        /* Released, not freed, and deliberately NOT scrubbed here: the next
         * claimant zeroes what it takes, so scrubbing now would zero the same
         * 210 KiB twice per submission. Nothing outside this DDI can observe
         * the buffers between release and the next claim. */
        KeMemoryBarrier();
        (void)InterlockedExchange(&adapter->SubmitScratchInUse, 0);
    } else {
        if (publication != NULL) {
            RtlZeroMemory(publication, sizeof(*publication));
            ExFreePoolWithTag(publication, AGXW_SUBMIT_PUBLICATION_TAG);
        }
        if (transaction != NULL) {
            RtlZeroMemory(transaction, sizeof(*transaction));
            ExFreePoolWithTag(transaction, AGXW_SUBMIT_TRANSACTION_TAG);
        }
        if (memory != NULL) {
            RtlZeroMemory(memory, sizeof(*memory));
            ExFreePoolWithTag(memory, AGXW_SUBMIT_MEMORY_TAG);
        }
        if (preflight != NULL) {
            RtlZeroMemory(preflight, sizeof(*preflight));
            ExFreePoolWithTag(preflight, AGXW_SUBMIT_PREFLIGHT_TAG);
        }
        if (cmdbuf != NULL) {
            RtlZeroMemory(cmdbuf, cmdbuf_capacity);
            ExFreePoolWithTag(cmdbuf, AGXW_SUBMIT_CMDBUF_TAG);
        }
    }
    if (perf_measure) {
        perf_end = AgxwSubmitPerfFinish(adapter, &perf_scope);
        if (perf_end.QuadPart == 0)
            perf_end = KeQueryPerformanceCounter(NULL);
        (void)InterlockedIncrement64(&adapter->SubmitPerfCalls);
        if (perf_end.QuadPart >= perf_start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &adapter->SubmitPerfTicks,
                perf_end.QuadPart - perf_start.QuadPart);
        }
    }
    if (ddi_success)
    {
        /* Open the submit -> terminal-completion interval. Stamped here, on the
         * successful DDI return, because that is the moment the work becomes
         * the GPU's and a waiting producer starts blocking on it. Closed in
         * AgxwCompletionNoteTerminalLatency when the matching fence retires. */
        if (perf_measure && pSubmitCommand != NULL) {
            const ULONG latency_slot =
                (ULONG)pSubmitCommand->SubmissionFenceId &
                (AGXW_SUBMIT_LATENCY_SLOTS - 1u);

            (void)InterlockedExchange64(
                &adapter->SubmitLatencyStampQpc[latency_slot],
                perf_end.QuadPart != 0 ? perf_end.QuadPart
                                       : KeQueryPerformanceCounter(NULL)
                                             .QuadPart);
            /* Publish the fence last: the reader validates on it, so a torn
             * pair can only fail to match, never match the wrong stamp. */
            (void)InterlockedExchange(
                &adapter->SubmitLatencyStampFence[latency_slot],
                (LONG)pSubmitCommand->SubmissionFenceId);
        }
        AgxwSubmitDiagDdiFinish(
            adapter, pSubmitCommand, diag_vm_id, diag_owner_pid,
            0u, 100, STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    AgxwSubmitDiagDdiFinish(
        adapter, pSubmitCommand, diag_vm_id, diag_owner_pid,
        diag_plan_failure_va, diag_stage, status);
    return STATUS_INVALID_PARAMETER;
}

/*
 * Stopping the device must not tear state down underneath a submit that is
 * already running.
 *
 * A PnP stop of a live GPU -- which is what a hot driver redeploy performs --
 * arrives while DWM is still submitting.  Measured: the machine bugchecked
 * IRQL_UNEXPECTED_VALUE (0xC8) with an interrupt taken inside this very
 * function, AppleAgxWddm.sys+0x53df8, resolved to AgxwSubmitCommandVirtual.
 * A deliberate stop of an idle adapter survived the same sequence, so the
 * distinguishing factor is submits in flight across the teardown.
 *
 * This is the gate half: once stop has begun, new virtual submits are refused
 * with STATUS_INVALID_PARAMETER, the DDI's only contract-legal rejection.
 * A submit or dependency-pump pass that got in first keeps the counter raised
 * until it returns. AgxwStopDevice waits on that counter before releasing
 * anything.
 *
 * Every supported userspace packet enters the same per-context ordering gate.
 * A v3 packet has no placement dependencies and evaluates READY, but it must
 * still queue behind an older deferred v4 packet instead of bypassing it.  A
 * packet takes the direct path only when its context has no older deferred or
 * active packet and its own wait prefix is ready.  Otherwise this exact
 * callback deep-copies only the bounded private record, queues it in the WDDM
 * context ordering domain, and returns SUCCESS without blocking the runtime.
 * The DMA GPUVA remains scheduler-owned until its SubmissionFenceId completes.
 */
_Use_decl_annotations_
static NTSTATUS AgxwSubmitCommandVirtualAdmitted(
    PAGXW_ADAPTER adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand,
    ULONG AdmissionEpoch)
{
    PAGXW_CONTEXT context = NULL;
    NTSTATUS status;

    if (AgxwSubmitIsOrderedPacket(pSubmitCommand) &&
        NT_SUCCESS(AgxwSubmitFenceDependencyResolveContext(
            adapter, pSubmitCommand, &context))) {
        if (!AgxwSubmitFenceDependencyClaimFast(adapter, context)) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT record =
                AgxwSubmitFenceDependencyAllocate(
                    context, pSubmitCommand, AdmissionEpoch);

            if (record != NULL && AgxwSubmitFenceDependencyEnqueue(
                    adapter, record, FALSE, FALSE)) {
                status = STATUS_SUCCESS;
            } else {
                AgxwSubmitFenceDependencyFree(record);
                status = STATUS_INVALID_PARAMETER;
            }
            return status;
        }

        switch (AgxwSubmitFenceDependencyEvaluate(
                    adapter, pSubmitCommand)) {
        case AGXW_SUBMIT_FENCE_READY:
            status = AgxwSubmitCommandVirtualInner(
                adapter, pSubmitCommand);
            AgxwSubmitFenceDependencyReleaseActive(adapter, context);
            (void)AgxwCompletionKickFenceDependencies(adapter);
            break;
        case AGXW_SUBMIT_FENCE_PENDING:
        {
            PAGXW_FENCE_DEPENDENCY_SUBMIT record =
                AgxwSubmitFenceDependencyAllocate(
                    context, pSubmitCommand, AdmissionEpoch);

            if (record != NULL && AgxwSubmitFenceDependencyEnqueue(
                    adapter, record, TRUE, TRUE)) {
                status = STATUS_SUCCESS;
            } else {
                AgxwSubmitFenceDependencyFree(record);
                AgxwSubmitFenceDependencyReleaseActive(adapter, context);
                (void)AgxwCompletionKickFenceDependencies(adapter);
                status = STATUS_INVALID_PARAMETER;
            }
            break;
        }
        default:
            AgxwSubmitFenceDependencyReleaseActive(adapter, context);
            (void)AgxwCompletionKickFenceDependencies(adapter);
            status = STATUS_INVALID_PARAMETER;
            break;
        }
    } else {
        status = AgxwSubmitCommandVirtualInner(adapter, pSubmitCommand);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCommandVirtual(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    DXGKARG_SUBMITCOMMANDVIRTUAL normalized_submit;
    const DXGKARG_SUBMITCOMMANDVIRTUAL *submit = pSubmitCommand;
    ULONG admission_epoch;
    NTSTATUS status;

    if (adapter == NULL || pSubmitCommand == NULL)
        return STATUS_INVALID_PARAMETER;
    /* DxgkDdiSubmitCommandVirtual accepts only success or invalid parameter.
     * A TDR closes the drain gate before dxgkrnl stops every racing submit;
     * reject that unaccepted packet through the DDI's ordered error path. */
    if (!AgxwSubmitDrainGateAcquire(adapter))
        return STATUS_INVALID_PARAMETER;
    if (agxw_submit_resubmission_requires_execution(
            pSubmitCommand->Flags.Paging ? true : false,
            pSubmitCommand->Flags.ContextSwitch ? true : false,
            pSubmitCommand->Flags.Resubmission ? true : false)) {
        normalized_submit = *pSubmitCommand;
        normalized_submit.Flags.Resubmission = 0;
        submit = &normalized_submit;
        if (AgxwDiagnosticsCountersEnabled(adapter)) {
            (void)InterlockedIncrement(
                &adapter->ResubmissionCompletedCount);
            (void)InterlockedExchange(
                &adapter->ResubmissionLastFence,
                (LONG)pSubmitCommand->SubmissionFenceId);
        }
    }
    if (!AgxwSubmitPreemptAdmissionAcquire(
            adapter, &admission_epoch)) {
        PAGXW_PREEMPT_HELD_SUBMIT record =
            AgxwSubmitPreemptHeldAllocate(
                adapter, submit, admission_epoch);

        if (record != NULL && AgxwSubmitPreemptHeldEnqueue(
                adapter, record)) {
            status = STATUS_SUCCESS;
        } else {
            AgxwSubmitPreemptHeldFree(record);
            (void)InterlockedIncrement(
                &adapter->PreemptTransactionInvariantFailures);
            status = STATUS_INVALID_PARAMETER;
        }
        AgxwSubmitPreemptAdmissionReleaseNoWake(adapter);
        AgxwSubmitDrainGateRelease(adapter);
        return status;
    }

    status = AgxwSubmitCommandVirtualAdmitted(
        adapter, submit, admission_epoch);
    AgxwSubmitPreemptAdmissionRelease(adapter);
    AgxwSubmitDrainGateRelease(adapter);
    return status;
}
