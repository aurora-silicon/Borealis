/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Windows adapter for the source-pinned queue publication/ASC transaction. */

#include "agxkmd.h"

#define AGXKMD_PUBLICATION_POOL_TAG 'PSGA'

_Static_assert(NTASI_AGX_EP_DOORBELL == 0x21u,
               "AGX work doorbells require RTKit endpoint 0x21");

struct _AGXKMD_SUBMISSION_PUBLICATION_RUNTIME {
    /* The notifier-threshold increment this submission staged, and whether it
     * has been applied. Exactly-once across the transport commit's retry
     * loop, and undone by rollback: a double raise, or one left unbalanced by
     * a rolled-back submission, pushes the threshold permanently past the
     * firmware-side count and silences completions exactly as the unfixed bug
     * did. See cores/agx-cmdstream-core/agx_notifier_threshold.h. */
    struct ntasi_agx_notifier_threshold_txn ThresholdTxn;
    uint8_t *ThresholdData;
    SIZE_T ThresholdSize;
    struct ntasi_agx_publication_coordinator_transaction Transaction;
    struct ntasi_agx_publication_coordinator_transaction TransactionScratch;
    struct ntasi_agx_transport_identity TransportIdentity;
    struct ntasi_agx_transport_transaction Transport;
    struct ntasi_agx_submission_owner_store OwnerSnapshot;
    struct ntasi_agx_publication_owner_live Owner;
    struct ntasi_agx_submission_ring_live Rings;
    struct ntasi_agx_pipe_channel_live
        Channels[NTASI_AGX_QUEUE_PIPE_COUNT];
    struct ntasi_agx_run_cmdqueue_publication
        Publications[NTASI_AGX_QUEUE_PIPE_COUNT];
    const struct ntasi_agx_submission_shadow_ring *Shadow;
    PAGXKMD_DEVICE_CONTEXT Dev;
    PAGXKMD_QUEUE_MEMORY_RUNTIME QueueMemory;
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion;
    PAGXKMD_INITDATA_ALLOCATION ChannelPrivate;
    PAGXKMD_INITDATA_ALLOCATION ChannelShared;
    uint32_t OwnerSlot;
    uint8_t PipeMask;
    uint8_t Priority;
    BOOLEAN Prepared;
    BOOLEAN Staged;
    BOOLEAN TransportPrepared;
    BOOLEAN BackingConsumed;
};

static NTSTATUS
AgxkmdPublicationStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_PUBLICATION_COORDINATOR_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_OWNER:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_PLATFORM:
        return STATUS_IO_DEVICE_ERROR;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK:
    default:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
}

static NTSTATUS
AgxkmdTransportStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_TRANSPORT_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_TRANSPORT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_TRANSPORT_ERR_STATE:
    case NTASI_AGX_TRANSPORT_ERR_STALE:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_AGX_TRANSPORT_ERR_PLATFORM:
        /* Direct AppleAscCore SEND_TIMEOUT proves that neither A2I register
         * was written. Preserve that exact retryable distinction. */
        return STATUS_IO_TIMEOUT;
    case NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE:
    default:
        return STATUS_IO_DEVICE_ERROR;
    }
}

static NTSTATUS
AgxkmdPublicationOwnerSnapshot(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    const struct ntasi_agx_submission_shadow_ring *Shadow,
    uint32_t OwnerSlot,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    const struct ntasi_agx_submission_owner_record *record;
    NTSTATUS status = STATUS_SUCCESS;

    if (OwnerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->SubmissionLock);
    record = &Dev->SubmissionOwners.records[OwnerSlot];
    if (Dev->SubmissionOwnerPointers[OwnerSlot] != Completion ||
        record->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        record->token != Shadow->token ||
        record->queue_id != Shadow->queue_id ||
        record->queue_generation != Shadow->queue_generation) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else {
        Runtime->OwnerSnapshot.records[OwnerSlot] = *record;
        Runtime->Owner.store = &Runtime->OwnerSnapshot;
        Runtime->Owner.slot = OwnerSlot;
        Runtime->Owner.completion_identity = (uintptr_t)Completion;
        Runtime->OwnerSlot = OwnerSlot;
    }
    WdfSpinLockRelease(Dev->SubmissionLock);
    return status;
}

static NTSTATUS
AgxkmdPublicationOwnerRevalidateLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    const struct ntasi_agx_submission_owner_record *record;

    record = &Dev->SubmissionOwners.records[Runtime->OwnerSlot];
    if (Dev->SubmissionOwnerPointers[Runtime->OwnerSlot] !=
            Runtime->Completion ||
        record->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        record->token != Runtime->Shadow->token ||
        record->queue_id != Runtime->Shadow->queue_id ||
        record->queue_generation != Runtime->Shadow->queue_generation)
        return STATUS_INVALID_DEVICE_STATE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdPublicationOwnerRevalidate(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    NTSTATUS status;

    WdfSpinLockAcquire(Dev->SubmissionLock);
    status = AgxkmdPublicationOwnerRevalidateLocked(Dev, Runtime);
    WdfSpinLockRelease(Dev->SubmissionLock);
    return status;
}

static NTSTATUS
AgxkmdPublicationChannelViews(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t Priority,
    uint8_t PipeMask,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXKMD_INITDATA_ALLOCATION privateRecord;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    uint32_t pipe;
    int rc;

    if (Priority >= NTASI_AGX_CHANNEL_PUBLISH_PRIORITY_COUNT ||
        PipeMask == 0 || (PipeMask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0 ||
        !Dev->InitdataGraphReady || !Dev->InitdataPublishedToFirmware ||
        !Dev->FirmwareBooted)
        return STATUS_INVALID_DEVICE_STATE;
    rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    privateRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    sharedRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!privateRecord->PrimaryMapped || !sharedRecord->PrimaryMapped ||
        privateRecord->Backing.CpuAddress == NULL ||
        privateRecord->Backing.Mdl == NULL ||
        sharedRecord->Backing.CpuAddress == NULL ||
        privateRecord->PrimaryDva == 0 || sharedRecord->PrimaryDva == 0)
        return STATUS_INVALID_DEVICE_STATE;

    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        const struct ntasi_agx_initdata_channel_layout_entry *channel;
        uint32_t channelIndex;

        if ((PipeMask & (1u << pipe)) == 0)
            continue;
        channelIndex = Priority * NTASI_AGX_QUEUE_PIPE_COUNT + pipe;
        if (channelIndex > NTASI_AGX_INITDATA_CHAN_CL3)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        channel = &layout.channels[channelIndex];
        if (channel->ring_access !=
                NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
            channel->ring_offset > privateRecord->Backing.Size ||
            channel->ring_size > privateRecord->Backing.Size -
                                     channel->ring_offset ||
            channel->state_offset > sharedRecord->Backing.Size ||
            channel->state_size > sharedRecord->Backing.Size -
                                      channel->state_offset ||
            privateRecord->PrimaryDva >
                UINT64_MAX - channel->ring_offset ||
            sharedRecord->PrimaryDva >
                UINT64_MAX - channel->state_offset)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Runtime->Channels[pipe].channel = channelIndex;
        Runtime->Channels[pipe].ring.data =
            (uint8_t *)privateRecord->Backing.CpuAddress +
            channel->ring_offset;
        Runtime->Channels[pipe].ring.size = channel->ring_size;
        Runtime->Channels[pipe].ring.dva =
            privateRecord->PrimaryDva + channel->ring_offset;
        Runtime->Channels[pipe].state.data =
            (uint8_t *)sharedRecord->Backing.CpuAddress +
            channel->state_offset;
        Runtime->Channels[pipe].state.size = channel->state_size;
        Runtime->Channels[pipe].state.dva =
            sharedRecord->PrimaryDva + channel->state_offset;
    }
    Runtime->ChannelPrivate = privateRecord;
    Runtime->ChannelShared = sharedRecord;
    return STATUS_SUCCESS;
}

static int
AgxkmdPublicationBoundary(
    void *Context,
    enum ntasi_agx_publication_boundary Boundary,
    uint8_t PipeMask)
{
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME runtime =
        (PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME)Context;
    NTSTATUS status;

    if (runtime == NULL || PipeMask != runtime->PipeMask)
        return -1;
    switch (Boundary) {
    case NTASI_AGX_PUBLICATION_FLUSH_QUEUE_RINGS:
        status = AgxkmdQueueMemoryPublicationFlush(
            runtime->Dev, runtime->QueueMemory, PipeMask, FALSE);
        break;
    case NTASI_AGX_PUBLICATION_FLUSH_QUEUE_STATES:
        status = AgxkmdQueueMemoryPublicationFlush(
            runtime->Dev, runtime->QueueMemory, PipeMask, TRUE);
        break;
    case NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_RINGS:
        if (runtime->ChannelPrivate == NULL ||
            runtime->ChannelPrivate->Backing.Mdl == NULL)
            status = STATUS_INVALID_DEVICE_STATE;
        else {
            KeFlushIoBuffers(
                runtime->ChannelPrivate->Backing.Mdl, FALSE, TRUE);
            status = STATUS_SUCCESS;
        }
        break;
    case NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_STATES:
        status = runtime->ChannelShared != NULL &&
                         runtime->ChannelShared->Backing.CpuAddress != NULL ?
                     STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
        break;
    case NTASI_AGX_PUBLICATION_RELEASE_BARRIER:
        KeMemoryBarrier();
        status = STATUS_SUCCESS;
        break;
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    return NT_SUCCESS(status) ? 0 : -1;
}

static enum ntasi_agx_transport_send_result
AgxkmdPublicationAscSend(void *Context, uint8_t Endpoint, uint64_t Message)
{
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME runtime =
        (PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME)Context;
    struct ntasi_asc_transport oneAttempt;
    struct ntasi_asc_message message;
    int rc;

    /* The caller preflights live ASC/RTKit ownership before entering the
     * irreversible transaction. An unexpected callback shape is uncertain,
     * never rollback permission. */
    if (runtime == NULL || runtime->Dev == NULL ||
        Endpoint != NTASI_AGX_EP_DOORBELL)
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    message.payload = Message;
    message.endpoint = Endpoint;
    /* AppleAscCore send only reads the ops/hw/opaque/poll_limit fields. Use a
     * local immutable snapshot with one mailbox-space probe so SubmissionLock
     * is never held across the live 200 ms RTKit poll budget. A FULL result is
     * the exact pre-write SEND_TIMEOUT: no A2I register has been touched. */
    oneAttempt = runtime->Dev->AscTransport;
    oneAttempt.poll_limit = 1u;
    rc = ntasi_asc_send(&oneAttempt, &message);
    return ntasi_agx_transport_classify_apple_asc_send_result(rc);
}

static VOID
AgxkmdPublicationFree(PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    RtlSecureZeroMemory(Runtime, sizeof(*Runtime));
    ExFreePoolWithTag(Runtime, AGXKMD_PUBLICATION_POOL_TAG);
}

NTSTATUS
/*
 * Record how far a RENDER got inside the pre-doorbell publication. Every gate
 * below returns the same STATUS_INVALID_DEVICE_STATE, so without a stage the
 * refusal is unnameable -- and the compute copy that follows every render
 * overwrites DiagLastSubmit before any probe can read it. Only submissions
 * that arm a render pipe (bit 0 vertex, bit 1 fragment) record here.
 */
#define AGXKMD_RPUB_MARK(stage)                                               \
    do {                                                                       \
        if ((Reservation->pipe_mask & 0x3u) != 0)                              \
            InterlockedExchange(&Dev->DiagRenderPubStage, (LONG)(stage));      \
    } while (0)

AgxkmdSubmissionPublicationStagePreDoorbellLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_reservation *Reservation,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint32_t OwnerSlot,
    uint32_t Priority,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME *OutRuntime)
{
    const struct ntasi_agx_submission_materialized *materialized;
    const struct ntasi_agx_submission_shadow_ring *shadow;
    struct ntasi_agx_submission_queue_resources resources;
    struct ntasi_agx_publication_platform platform;
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME runtime;
    PAGXKMD_QUEUE_MEMORY_RUNTIME queueMemory;
    NTSTATUS status;
    uint32_t slot;
    uint32_t pipe;
    int rc;

    if (Dev == NULL || Reservation == NULL || Completion == NULL ||
        OutRuntime == NULL || Reservation->queue_id == 0 ||
        Reservation->queue_id > AGXKMD_MAX_QUEUES ||
        Priority >= NTASI_AGX_CHANNEL_PUBLISH_PRIORITY_COUNT)
        return STATUS_INVALID_PARAMETER;
    *OutRuntime = NULL;
    slot = Reservation->queue_id - 1u;
    runtime = (PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*runtime), AGXKMD_PUBLICATION_POOL_TAG);
    if (runtime == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(runtime, sizeof(*runtime));
    runtime->Dev = Dev;
    runtime->Completion = Completion;
    runtime->PipeMask = Reservation->pipe_mask;
    runtime->Priority = (uint8_t)Priority;
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_ENTERED);

    if (!Dev->QueueLedgerCreated[slot] || Dev->QueueRetiring[slot] ||
        !Dev->QueueMemoryPublished[slot] ||
        Dev->QueueGeneration[slot] != Reservation->queue_generation ||
        Dev->QueueMemory[slot] == NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto fail;
    }
    queueMemory = Dev->QueueMemory[slot];
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_QUEUE_LEDGER);
    runtime->QueueMemory = queueMemory;
    status = AgxkmdSubmissionCompletionView(
        Completion, &materialized, &shadow);
    if (!NT_SUCCESS(status))
        goto fail;
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_COMPLETION);
    if (shadow->token != Reservation->token ||
        shadow->queue_id != Reservation->queue_id ||
        shadow->queue_generation != Reservation->queue_generation ||
        shadow->pipe_mask != Reservation->pipe_mask) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto fail;
    }
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_SHADOW_MATCH);
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if (shadow->end_wptr[pipe] != Reservation->end_wptr[pipe]) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto fail;
        }
    }
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_WPTR_MATCH);
    runtime->Shadow = shadow;
    status = AgxkmdPublicationOwnerSnapshot(
        Dev, Completion, shadow, OwnerSlot, runtime);
    if (!NT_SUCCESS(status))
        goto fail;
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_OWNER);
    status = AgxkmdQueueMemoryRingLive(queueMemory, &runtime->Rings);
    if (!NT_SUCCESS(status))
        goto fail;
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_RINGS);
    status = AgxkmdQueueMemorySubmissionResources(
        Dev, queueMemory, &resources);
    if (!NT_SUCCESS(status))
        goto fail;
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_RESOURCES);
    status = AgxkmdPublicationChannelViews(
        Dev, Priority, Reservation->pipe_mask, runtime);
    if (!NT_SUCCESS(status))
        goto fail;
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_CHANNELS);
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_run_cmdqueue_publication *publication =
            &runtime->Publications[pipe];

        if ((Reservation->pipe_mask & (1u << pipe)) == 0)
            continue;
        publication->token = Reservation->token;
        publication->queue_id = Reservation->queue_id;
        publication->queue_generation = Reservation->queue_generation;
        publication->pipe = (uint8_t)pipe;
        publication->priority = (uint8_t)Priority;
        publication->cmdqueue_dva = resources.queue_info_dva[pipe];
        publication->head = Reservation->end_wptr[pipe];
        publication->event_number = Reservation->event_slot[pipe];
        publication->new_queue =
            (Reservation->new_pipe_mask & (1u << pipe)) != 0;
    }
    rc = ntasi_agx_publication_coordinator_prepare(
        &ntasi_agx_ver_g14x, shadow, &runtime->Rings,
        runtime->Publications, runtime->Channels, &runtime->Owner,
        &runtime->Transaction, &runtime->TransactionScratch);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
        status = AgxkmdPublicationStatus(rc);
        goto fail;
    }
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_PREPARED);
    runtime->Prepared = TRUE;
    platform.context = runtime;
    platform.boundary = AgxkmdPublicationBoundary;
    runtime->Staged = TRUE;
    rc = ntasi_agx_publication_coordinator_stage(
        &ntasi_agx_ver_g14x, shadow, &runtime->Rings,
        runtime->Publications, runtime->Channels, &runtime->Owner, &platform,
        &runtime->Transaction);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
        status = AgxkmdPublicationStatus(rc);
        if (ntasi_agx_publication_coordinator_abort(
                &runtime->Owner, &runtime->Transaction) ==
            NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
            runtime->Prepared = FALSE;
            runtime->Staged = FALSE;
            AgxkmdPublicationFree(runtime);
            return status;
        }
        *OutRuntime = runtime;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    runtime->Staged = TRUE;
    /* coordinator_stage wrote the queue ring, the pipe-channel ring, and
     * advanced the channel wptr. Reached=4 lets the diag distinguish a
     * staging failure (Reached stays 3) from a threshold-raise failure
     * (Reached reaches 4 then stops). */
    Dev->DiagLastSubmit.Reached = AGXKMD_DIAG_FATE_STAGED;

    /*
     * RAISE THE NOTIFIER THRESHOLD -- the value that gates every firmware
     * completion event, and the one this driver never raised.
     *
     * Asahi does this per job and firmware withholds the completion until its
     * processed count reaches the threshold (queue/mod.rs:284-330). Left at
     * zero, firmware executes every submission, spends real time, and never
     * notifies -- which is the entire symptom this investigation chased
     * through four verified-correct layers.
     *
     * WHY HERE. This function is called exactly once per submission, from
     * submit.c:813, OUTSIDE the transport retry loop -- the loop re-enters
     * AgxkmdSubmissionPublicationCommitTransportLocked only. So the increment
     * lands once per job by construction, and it lands before any doorbell,
     * which is required because firmware may consume the work immediately.
     * The raise is idempotent as well, so the ordering argument does not have
     * to be the only thing keeping it exactly-once.
     *
     * Undone by AgxkmdSubmissionPublicationRollbackLocked, which runs only
     * when no doorbell was sent at all. Without that pairing the threshold
     * drifts permanently ahead of the firmware count and reproduces the exact
     * silence this fixes -- see agx_notifier_threshold.h.
     */
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_STAGED);
    status = AgxkmdQueueMemoryNotifierThreshold(
        queueMemory, &runtime->ThresholdData, &runtime->ThresholdSize);
    Dev->DiagLastSubmit.ThresholdStatus = status;
    if (!NT_SUCCESS(status))
        goto fail_staged;
    rc = ntasi_agx_notifier_threshold_raise(
        runtime->ThresholdData, runtime->ThresholdSize,
        materialized->notification_count, &runtime->ThresholdTxn);
    AGXKMD_RPUB_MARK(AGXKMD_DIAG_RPUB_THRESHOLD);
    Dev->DiagLastSubmit.ThresholdRaiseRc = (uint32_t)rc;
    if (rc != NTASI_AGX_NOTIFIER_THRESHOLD_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail_staged;
    }
    Dev->DiagLastSubmit.Reached = AGXKMD_DIAG_FATE_THRESHOLD_RAISED;
    /*
     * v16: if this submission armed a render pipe, record what it published.
     * Queue ids are reused -- Honeykrisp's render queue dies after the fault
     * and the trailing compute copy's new queue reclaims the id -- so a
     * fault-time sample of "the render's queue" actually reads the copy's
     * fresh rings. This is the render's OWN reservation, and nothing later can
     * alias it. Bit 0 = vertex pipe, bit 1 = fragment pipe.
     */
    if ((Reservation->pipe_mask & 0x3u) != 0) {
        uint32_t pipe;

        for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++)
            InterlockedExchange(&Dev->DiagRenderPubEndWptr[pipe],
                                 (LONG)Reservation->end_wptr[pipe]);
        InterlockedExchange(&Dev->DiagRenderPubQueueId,
                             (LONG)Reservation->queue_id);
        InterlockedExchange(&Dev->DiagRenderPubPipeMask,
                             (LONG)Reservation->pipe_mask);
        InterlockedExchange64(
            &Dev->DiagRenderPubThreshold,
            (LONG64)ntasi_agx_notifier_threshold_read(runtime->ThresholdData));
        /* Published last so a non-zero Sampled implies a complete record. */
        InterlockedExchange(&Dev->DiagRenderPubStage,
                             (LONG)AGXKMD_DIAG_RPUB_RAISED);
        InterlockedExchange(&Dev->DiagRenderPubSampled, 1);
    }
    /* Firmware reads this buffer; make the store visible before the doorbell
     * that may cause it to be read. The mapping is uncached, so ordering is
     * all that is required -- there is no flush here. */
    KeMemoryBarrier();

    *OutRuntime = runtime;
    return STATUS_SUCCESS;

fail_staged:
    /* The coordinator transaction is staged; hand the runtime back so the
     * caller's rollback owns it rather than leaking a staged publication. */
    *OutRuntime = runtime;
    return status;

fail:
    /* Name the refusal. Every gate above collapses to the same NTSTATUS, so
     * the stage recorded by AGXKMD_RPUB_MARK is what distinguishes them; this
     * carries the status alongside it and licenses the whole block. */
    if ((Reservation->pipe_mask & 0x3u) != 0) {
        InterlockedExchange(&Dev->DiagRenderPubStatus, (LONG)status);
        InterlockedExchange(&Dev->DiagRenderPubQueueId,
                             (LONG)Reservation->queue_id);
        InterlockedExchange(&Dev->DiagRenderPubPipeMask,
                             (LONG)Reservation->pipe_mask);
        InterlockedExchange(&Dev->DiagRenderPubSampled, 1);
    }
    AgxkmdPublicationFree(runtime);
    return status;
}

NTSTATUS
AgxkmdSubmissionPublicationStagePreDoorbell(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_reservation *Reservation,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint32_t OwnerSlot,
    uint32_t Priority,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME *OutRuntime)
{
    NTSTATUS status;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdSubmissionPublicationStagePreDoorbellLocked(
        Dev, Reservation, Completion, OwnerSlot, Priority, OutRuntime);
    WdfWaitLockRelease(Dev->QueueLock);
    return status;
}

NTSTATUS
AgxkmdSubmissionPublicationCommitTransportLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime,
    BOOLEAN *OutIrreversible)
{
    struct ntasi_agx_transport_platform platform;
    NTSTATUS status;
    int consumeRc;
    int rc;

    if (OutIrreversible == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutIrreversible = FALSE;
    if (Dev == NULL || Runtime == NULL || Runtime->Dev != Dev ||
        Runtime->Shadow == NULL ||
        ((!Runtime->Prepared || !Runtime->Staged) &&
         !Runtime->BackingConsumed))
        return STATUS_INVALID_PARAMETER;
    /* QueueLock and SubmissionLock are both held across this function and the
     * immediately following queue-ledger publish. That excludes a completion
     * DPC from observing firmware-visible work while its record is ARMED. */
    status = AgxkmdPublicationOwnerRevalidateLocked(Dev, Runtime);
    if (!NT_SUCCESS(status))
        return status;
    if (!Dev->FirmwareBooted || !Dev->InitdataPublishedToFirmware ||
        !Dev->RtkitInitialized || !Dev->AscCpuStarted ||
        !ntasi_asc_cpu_running(&Dev->AscTransport))
        return STATUS_DEVICE_NOT_READY;
    if (!Runtime->TransportPrepared) {
        RtlZeroMemory(&Runtime->TransportIdentity,
                      sizeof(Runtime->TransportIdentity));
        RtlZeroMemory(&Runtime->Transport, sizeof(Runtime->Transport));
        Runtime->TransportIdentity.token = Runtime->Shadow->token;
        Runtime->TransportIdentity.queue_id = Runtime->Shadow->queue_id;
        Runtime->TransportIdentity.queue_generation =
            Runtime->Shadow->queue_generation;
        Runtime->TransportIdentity.pipe_mask = Runtime->PipeMask;
        Runtime->TransportIdentity.priority = Runtime->Priority;
        rc = ntasi_agx_transport_prepare(
            &Runtime->TransportIdentity, &Runtime->Transport);
        if (rc != NTASI_AGX_TRANSPORT_OK)
            return AgxkmdTransportStatus(rc);
        Runtime->TransportPrepared = TRUE;
    }

    platform.context = Runtime;
    platform.send = AgxkmdPublicationAscSend;
    rc = ntasi_agx_transport_commit(
        &Runtime->TransportIdentity, &platform, &Runtime->Transport);
    status = AgxkmdTransportStatus(rc);
    Dev->DiagLastSubmit.DoorbellSentMask =
        Runtime->Transport.sent_pipe_mask;
    /* v16: the render's own doorbell mask. DiagLastSubmit is clobbered by the
     * compute copy that follows every render, so "was the render actually rung
     * on the vertex and fragment pipes?" is only answerable from here. */
    if ((Runtime->PipeMask & 0x3u) != 0)
        InterlockedExchange(&Dev->DiagRenderPubDoorbellMask,
                             (LONG)Runtime->Transport.sent_pipe_mask);

    /* A direct SEND_TIMEOUT is always before the current pipe's two A2I
     * writes. Retain the transport and resume at that pipe. With no accepted
     * prefix the full transaction remains rollbackable. */
    if (ntasi_agx_transport_can_rollback(
            &Runtime->TransportIdentity, &Runtime->Transport))
        return status;
    if (!ntasi_agx_transport_is_irreversible(
            &Runtime->TransportIdentity, &Runtime->Transport))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* The first accepted (or potentially accepted) endpoint-0x21 message is
     * the exact boundary after which private/GPU-RO queue backing must retain
     * firmware-cache quarantine on teardown. QueueLock excludes destroy while
     * this transition is recorded. */
    AgxkmdQueueMemoryMarkFirmwareObserved(Runtime->QueueMemory);

    /* At least one endpoint-0x21 send was accepted or may have been accepted.
     * Backing can never be restored now. Consume coordinator metadata exactly
     * once, even if a later pipe is currently FULL. The retained transport
     * transaction then contains only immutable identity/messages plus its
     * accepted prefix; a retry cannot rewrite any accepted doorbell. */
    *OutIrreversible = TRUE;
    if (!Runtime->BackingConsumed) {
        consumeRc = ntasi_agx_publication_coordinator_consume_irreversible(
            &Runtime->Owner, &Runtime->TransportIdentity,
            &Runtime->Transport, &Runtime->Transaction,
            &Runtime->TransactionScratch);
        if (consumeRc != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            return AgxkmdPublicationStatus(consumeRc);
        Runtime->Prepared = FALSE;
        Runtime->Staged = FALSE;
        Runtime->BackingConsumed = TRUE;
    }
    if (rc == NTASI_AGX_TRANSPORT_ERR_PLATFORM)
        return status;

    AgxkmdPublicationFree(Runtime);
    return status;
}

NTSTATUS
AgxkmdSubmissionPublicationRollbackLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    struct ntasi_agx_publication_platform platform;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Runtime == NULL || Runtime->Dev != Dev)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdPublicationOwnerRevalidate(Dev, Runtime);
    if (!NT_SUCCESS(status))
        return status;
    if (Runtime->BackingConsumed)
        return STATUS_INVALID_DEVICE_STATE;
    if (!Runtime->Prepared ||
        (Runtime->TransportPrepared &&
         !ntasi_agx_transport_can_rollback(
             &Runtime->TransportIdentity, &Runtime->Transport)))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    /*
     * UNDO THE THRESHOLD RAISE FIRST.
     *
     * Reached only when the transport can still roll back, i.e.
     * sent_pipe_mask == 0 and no doorbell ever went out, so firmware was
     * never told about work that would advance its processed count. Leaving
     * the increment applied would park the threshold permanently ahead of
     * that count and silence every LATER submission on this queue -- a bug
     * indistinguishable from the one this raise fixes. No-op when the raise
     * never happened; refuses rather than underflowing if the live value can
     * no longer justify the subtraction.
     */
    if (ntasi_agx_notifier_threshold_restore(
            Runtime->ThresholdData, Runtime->ThresholdSize,
            &Runtime->ThresholdTxn) != NTASI_AGX_NOTIFIER_THRESHOLD_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    KeMemoryBarrier();

    platform.context = Runtime;
    platform.boundary = AgxkmdPublicationBoundary;
    if (Runtime->Staged) {
        rc = ntasi_agx_publication_coordinator_rollback(
            &ntasi_agx_ver_g14x, Runtime->Shadow, &Runtime->Rings,
            Runtime->Publications, Runtime->Channels, &Runtime->Owner,
            &platform, &Runtime->Transaction);
        if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
            status = AgxkmdPublicationStatus(rc);
            return status;
        }
        Runtime->Staged = FALSE;
    }
    rc = ntasi_agx_publication_coordinator_abort(
        &Runtime->Owner, &Runtime->Transaction);
    if (rc != NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
        status = AgxkmdPublicationStatus(rc);
        return status;
    }
    Runtime->Prepared = FALSE;
    status = STATUS_SUCCESS;
    if (NT_SUCCESS(status))
        AgxkmdPublicationFree(Runtime);
    return status;
}

NTSTATUS
AgxkmdSubmissionPublicationAbandonIrreversibleLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Runtime->Dev != Dev ||
        !Runtime->BackingConsumed || Runtime->Prepared || Runtime->Staged ||
        !Runtime->TransportPrepared ||
        !ntasi_agx_transport_is_irreversible(
            &Runtime->TransportIdentity, &Runtime->Transport))
        return STATUS_INVALID_DEVICE_STATE;
    status = AgxkmdPublicationOwnerRevalidate(Dev, Runtime);
    if (!NT_SUCCESS(status))
        return status;
    /* Coordinator backing was consumed at first accepted visibility. Only
     * the immutable retry cursor remains, so this is metadata retirement --
     * never a ring/channel rollback. */
    AgxkmdPublicationFree(Runtime);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdSubmissionPublicationRollback(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime)
{
    NTSTATUS status;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdSubmissionPublicationRollbackLocked(Dev, Runtime);
    WdfWaitLockRelease(Dev->QueueLock);
    return status;
}
