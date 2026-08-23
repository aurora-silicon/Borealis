/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- CommandQueueInfo/ring lifecycle (QUEUE_CREATE/QUEUE_DESTROY
 * hardware half) and command submission: ring write + doorbell, wrapping
 * agx-cmdstream-core. See ../../README.md SS4 "Submission" and
 * drivers/AppleAgxGpu/README.md SS4 (the seam this file is a shell
 * around).
 *
 * agx-cmdstream-core's ring-index math and message/descriptor packers are
 * pure and are called for REAL below (not TODO_GPU): computing "is the ring
 * full", "what byte offset is entry N at", and "what bytes does a
 * RunCmdQueueMsg/Barrier work command contain" needs no hardware. What is
 * TODO_GPU is everything that makes those bytes firmware-visible and tells
 * firmware to consume them. QueueHwCreate owns exact UAT-mapped
 * QueueInfo/ring/RingState backing. SubmitEnqueue now drives the complete
 * transaction through WorkCommand materialization, completion-owner arm, and
 * persistent queue/ring/pipe publication. The final commit calls the direct
 * AppleAscCore endpoint-0x21 send path. Only a first pre-write SEND_TIMEOUT
 * restores staged backing; accepted or uncertain visibility is consumed and
 * recorded in the queue ledger before success or terminal queue failure.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

/* Linux Asahi waits for mailbox availability instead of treating transient
 * backpressure as a queue fault. Keep the Windows wait bounded and
 * cancellation-observable while issuing only one nonblocking MMIO probe per
 * iteration. KeQueryInterruptTime and LARGE_INTEGER delays use 100 ns units. */
#define AGXKMD_ASC_RETRY_BUDGET_100NS  (200ull * 10ull * 1000ull)
#define AGXKMD_ASC_RETRY_DELAY_100NS   (1ll * 10ll * 1000ll)

/*
 * Name the gate a RENDER submission reached after materialize. Everything past
 * materialize was unreachable for renders until the reservation stopped
 * miscounting the InitBuffer entry, so these stages had never executed for a
 * render and each collapses to a bare NTSTATUS. Only submissions that armed a
 * render pipe record here; the compute copy that trails every render arms only
 * the compute pipe and cannot clobber it.
 */
#define AGXKMD_RSUB_MARK(stage)                                               \
    do {                                                                       \
        if ((reservation.pipe_mask & 0x3u) != 0)                              \
            InterlockedExchange(&Dev->DiagRenderSubmitStage, (LONG)(stage));   \
    } while (0)

/* Preserve portable queue failures without flattening retryable pressure,
 * stale ownership, and hardware-fault states into one NTSTATUS. */
static NTSTATUS
AgxkmdQueueStatus(int Rc)
{
    switch (Rc) {
    case NTASI_AGX_QUEUE_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_QUEUE_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_QUEUE_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case NTASI_AGX_QUEUE_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_QUEUE_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case NTASI_AGX_QUEUE_ERR_FAULTED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    case NTASI_AGX_QUEUE_ERR_BAD_STATE:
    case NTASI_AGX_QUEUE_ERR_STALE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

/* QueueLock must be held. Once output points and the queue record are ARMED,
 * abort is no longer legal. Convert the whole queue to a terminal transport
 * failure and use the same owner/output dispatcher as reset recovery. The
 * completion object then belongs to the passive retirement FIFO. */
static NTSTATUS
AgxkmdSubmissionFailArmedLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Slot)
{
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion;
    BOOLEAN armed;
    BOOLEAN dispatched = FALSE;
    BOOLEAN succeeded;
    enum ntasi_agx_queue_fault fault;
    NTSTATUS status = STATUS_DEVICE_CONFIGURATION_ERROR;
    uint32_t attempt;
    int rc;

    if (Dev == NULL || Slot >= AGXKMD_MAX_QUEUES ||
        !Dev->PreparedSubmissionOwnerRegistered[Slot] ||
        !Dev->PreparedSubmissionOwnerArmed[Slot] ||
        Dev->PreparedSubmissionToken[Slot] == 0 ||
        Dev->PreparedSubmissionCompletion[Slot] == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    completion = Dev->PreparedSubmissionCompletion[Slot];

    WdfSpinLockAcquire(Dev->SubmissionLock);
    rc = ntasi_agx_queue_fail(
        &Dev->SubmissionStore, Slot + 1u,
        NTASI_AGX_QUEUE_FAULT_TRANSPORT);
    WdfSpinLockRelease(Dev->SubmissionLock);
    if (rc != NTASI_AGX_QUEUE_OK)
        return AgxkmdQueueStatus(rc);

    /* queue_fail can terminate older records on this queue too. Drain in
     * global outcome order until this exact owner has transferred. */
    for (attempt = 0; attempt < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; attempt++) {
        status = AgxkmdCompletionOwnerQueryArmed(
            Dev, Dev->PreparedSubmissionOwnerSlot[Slot],
            Dev->PreparedSubmissionToken[Slot], completion, &armed);
        if (!NT_SUCCESS(status))
            break;
        if (!armed)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        status = AgxkmdCompletionDispatchNextOutcome(
            Dev, &succeeded, &fault);
        if (!NT_SUCCESS(status))
            return status;
        dispatched = TRUE;
        UNREFERENCED_PARAMETER(succeeded);
        UNREFERENCED_PARAMETER(fault);
    }
    if (status != STATUS_NOT_FOUND || !dispatched)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Dev->PreparedSubmissionPublication[Slot] = NULL;
    Dev->PreparedSubmissionCompletion[Slot] = NULL;
    Dev->PreparedSubmissionCompletionRetired[Slot] = FALSE;
    Dev->PreparedSubmissionToken[Slot] = 0;
    Dev->PreparedSubmissionOwnerSlot[Slot] =
        NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    Dev->PreparedSubmissionOwnerRegistered[Slot] = FALSE;
    Dev->PreparedSubmissionOwnerArmed[Slot] = FALSE;
    return STATUS_SUCCESS;
}

/* QueueLock must be held. Reverse only the retained-output arm, before any
 * transport visibility. The async scheduler still owns the output reference
 * and will terminalize it after ordinary prepared cleanup. */
static NTSTATUS
AgxkmdSubmissionUnarmRetainedLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Slot)
{
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion;
    const struct ntasi_agx_submission_owner_record *owner;
    uint32_t ownerSlot;
    uint64_t token;
    int ownerRc;
    int queueRc;
    NTSTATUS status = STATUS_SUCCESS;

    if (Dev == NULL || Slot >= AGXKMD_MAX_QUEUES ||
        !Dev->PreparedSubmissionOwnerRegistered[Slot] ||
        !Dev->PreparedSubmissionOwnerArmed[Slot] ||
        Dev->PreparedSubmissionPublication[Slot] != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    completion = Dev->PreparedSubmissionCompletion[Slot];
    ownerSlot = Dev->PreparedSubmissionOwnerSlot[Slot];
    token = Dev->PreparedSubmissionToken[Slot];
    if (completion == NULL || token == 0 ||
        ownerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(Dev->SubmissionLock);
    owner = &Dev->SubmissionOwners.records[ownerSlot];
    if (Dev->SubmissionOwnerPointers[ownerSlot] != completion ||
        owner->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        owner->token != token) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    queueRc = ntasi_agx_queue_unarm_retained(
        &Dev->SubmissionStore, token);
    if (queueRc != NTASI_AGX_QUEUE_OK) {
        status = AgxkmdQueueStatus(queueRc);
        goto unlock;
    }
    ownerRc = ntasi_agx_submission_owner_unarm(
        &Dev->SubmissionOwners, ownerSlot, token);
    if (ownerRc != NTASI_AGX_SUBMISSION_OWNER_OK) {
        /* The owner was prevalidated under this lock. Restore the queue arm
         * if an impossible owner transition failure occurs. */
        if (ntasi_agx_queue_arm(&Dev->SubmissionStore, token) !=
            NTASI_AGX_QUEUE_OK)
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else
            status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    Dev->PreparedSubmissionOwnerArmed[Slot] = FALSE;

unlock:
    WdfSpinLockRelease(Dev->SubmissionLock);
    return status;
}

/* QueueLock must be held.  Cleanup deliberately runs owner -> detached
 * backing -> source backing -> queue reservation: every later object points
 * at an earlier one, and the PREPARED queue record prevents queue destroy
 * until all platform ownership is gone. */
NTSTATUS
AgxkmdSubmissionAbortPreparedLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t Slot)
{
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion;
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME memory;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Slot >= AGXKMD_MAX_QUEUES)
        return STATUS_INVALID_PARAMETER;
    completion = Dev->PreparedSubmissionCompletion[Slot];
    memory = Dev->PreparedSubmissionMemory[Slot];
    if ((Dev->PreparedSubmissionToken[Slot] == 0 &&
         (completion != NULL || memory != NULL ||
          Dev->PreparedSubmissionCompletionRetired[Slot] ||
          Dev->PreparedSubmissionOwnerRegistered[Slot] ||
          Dev->PreparedSubmissionOwnerArmed[Slot] ||
          Dev->PreparedSubmissionPublication[Slot] != NULL)) ||
        (Dev->PreparedSubmissionCompletionRetired[Slot] &&
         completion == NULL) ||
        (Dev->PreparedSubmissionOwnerArmed[Slot] &&
         !Dev->PreparedSubmissionOwnerRegistered[Slot]))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (Dev->PreparedSubmissionPublication[Slot] != NULL) {
        status = AgxkmdSubmissionPublicationRollbackLocked(
            Dev, Dev->PreparedSubmissionPublication[Slot]);
        if (!NT_SUCCESS(status))
            return status;
        Dev->PreparedSubmissionPublication[Slot] = NULL;
    }
    if (Dev->PreparedSubmissionOwnerArmed[Slot])
        return AgxkmdSubmissionFailArmedLocked(Dev, Slot);

    if (Dev->PreparedSubmissionOwnerRegistered[Slot]) {
        if (completion == NULL || Dev->PreparedSubmissionToken[Slot] == 0)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        status = AgxkmdCompletionOwnerAbort(
            Dev, Dev->PreparedSubmissionOwnerSlot[Slot],
            Dev->PreparedSubmissionToken[Slot], completion);
        if (!NT_SUCCESS(status))
            return status;
        Dev->PreparedSubmissionOwnerRegistered[Slot] = FALSE;
        Dev->PreparedSubmissionOwnerArmed[Slot] = FALSE;
        Dev->PreparedSubmissionOwnerSlot[Slot] =
            NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    }
    if (completion != NULL) {
        if (!Dev->PreparedSubmissionCompletionRetired[Slot]) {
            status = AgxkmdSubmissionCompletionAbort(Dev, completion);
            if (!NT_SUCCESS(status))
                return status;
            Dev->PreparedSubmissionCompletionRetired[Slot] = TRUE;
        }
        status = AgxkmdSubmissionCompletionRelease(completion);
        if (!NT_SUCCESS(status))
            return status;
        Dev->PreparedSubmissionCompletion[Slot] = NULL;
        Dev->PreparedSubmissionCompletionRetired[Slot] = FALSE;
    }
    if (memory != NULL) {
        status = AgxkmdSubmissionMemoryAbort(Dev, memory);
        if (!NT_SUCCESS(status))
            return status;
    status = AgxkmdSubmissionMemoryRelease(memory);
        if (!NT_SUCCESS(status))
            return status;
        Dev->PreparedSubmissionMemory[Slot] = NULL;
    }
    if (Dev->PreparedSubmissionToken[Slot] != 0) {
        WdfSpinLockAcquire(Dev->SubmissionLock);
        rc = ntasi_agx_queue_abort(
            &Dev->SubmissionStore, Dev->PreparedSubmissionToken[Slot]);
        WdfSpinLockRelease(Dev->SubmissionLock);
        if (rc != NTASI_AGX_QUEUE_OK)
            return AgxkmdQueueStatus(rc);
        Dev->PreparedSubmissionToken[Slot] = 0;
    }
    Dev->PreparedSubmissionOwnerSlot[Slot] =
        NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    Dev->PreparedSubmissionOwnerRegistered[Slot] = FALSE;
    Dev->PreparedSubmissionOwnerArmed[Slot] = FALSE;
    Dev->PreparedSubmissionPublication[Slot] = NULL;
    Dev->PreparedSubmissionCompletionRetired[Slot] = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdQueueMemoryDispose(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME *Runtime,
    BOOLEAN *Published)
{
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Published == NULL)
        return STATUS_INVALID_PARAMETER;
    if (*Runtime == NULL)
        return STATUS_SUCCESS;
    status = *Published ? AgxkmdQueueMemoryRetire(Dev, *Runtime) :
                          AgxkmdQueueMemoryAbort(Dev, *Runtime);
    if (!NT_SUCCESS(status))
        return status;
    *Published = FALSE;
    status = AgxkmdQueueMemoryRelease(*Runtime);
    if (NT_SUCCESS(status))
        *Runtime = NULL;
    return status;
}

static NTSTATUS
AgxkmdEventMemoryEnsure(PAGXKMD_DEVICE_CONTEXT Dev)
{
    PAGXKMD_EVENT_MEMORY_RUNTIME runtime = NULL;
    NTSTATUS cleanupStatus;
    NTSTATUS status;

    if (Dev->EventMemoryPoisoned)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Dev->EventMemory != NULL)
        return Dev->EventMemoryPublished ? STATUS_SUCCESS :
                                           STATUS_INVALID_DEVICE_STATE;
    status = AgxkmdEventMemoryPrepare(Dev, &runtime);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdEventMemoryPublish(Dev, runtime);
    if (!NT_SUCCESS(status))
        goto fail;
    Dev->EventMemory = runtime;
    Dev->EventMemoryPublished = TRUE;
    return STATUS_SUCCESS;

fail:
    if (runtime == NULL)
        return status;
    cleanupStatus = AgxkmdEventMemoryAbort(Dev, runtime);
    if (NT_SUCCESS(cleanupStatus))
        cleanupStatus = AgxkmdEventMemoryRelease(runtime);
    if (!NT_SUCCESS(cleanupStatus)) {
        Dev->EventMemory = runtime;
        Dev->EventMemoryPublished = FALSE;
        Dev->EventMemoryPoisoned = TRUE;
        return cleanupStatus;
    }
    return status;
}

NTSTATUS
AgxkmdQueueHwCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId, uint32_t VmId, uint32_t Priority,
                     uint64_t UscExecBase)
{
    PAGXKMD_QUEUE_MEMORY_RUNTIME runtime = NULL;
    BOOLEAN published = FALSE;
    NTSTATUS cleanupStatus;
    NTSTATUS status;
    uint32_t generation = 0;
    uint32_t asyncGeneration = 0;
    uint32_t slot;
    BOOLEAN asyncCreated = FALSE;
    struct ntasi_agx_submission_queue_resources queueResources;
    int rc;

    if (Dev == NULL || QueueId == 0 || QueueId > AGXKMD_MAX_QUEUES ||
        VmId == 0 || VmId > AGXKMD_MAX_VMS || Priority > 3)
        return STATUS_INVALID_PARAMETER;
    slot = QueueId - 1u;
    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;

    /* A prior failed create may have retained unpublished backing because
     * its platform rollback failed. Retry that exact cleanup before allowing
     * the logical id to be reused. A still-real queue must use destroy. */
    if (Dev->QueueLedgerCreated[slot]) {
        status = STATUS_DEVICE_BUSY;
        goto unlock;
    }
    if (Dev->QueueMemory[slot] != NULL) {
        status = AgxkmdQueueMemoryDispose(
            Dev, &Dev->QueueMemory[slot],
            &Dev->QueueMemoryPublished[slot]);
        if (!NT_SUCCESS(status))
            goto unlock;
        Dev->QueueRetiring[slot] = FALSE;
    }
    status = AgxkmdEventMemoryEnsure(Dev);
    if (!NT_SUCCESS(status))
        goto unlock;
    status = AgxkmdQueueMemoryPrepare(
        Dev, QueueId, VmId, Priority, UscExecBase, &runtime);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdQueueMemoryPublish(Dev, runtime);
    if (!NT_SUCCESS(status))
        goto fail;
    published = TRUE;
    RtlZeroMemory(&queueResources, sizeof(queueResources));
    status = AgxkmdQueueMemorySubmissionResources(
        Dev, runtime, &queueResources);
    if (!NT_SUCCESS(status))
        goto fail;

    WdfSpinLockAcquire(Dev->SubmissionLock);
    rc = ntasi_agx_queue_create(
        &Dev->SubmissionStore, QueueId, NTASI_AGX_G14X_WQ_ENTRY_COUNT,
        &generation);
    WdfSpinLockRelease(Dev->SubmissionLock);
    if (rc != NTASI_AGX_QUEUE_OK) {
        status = rc == NTASI_AGX_QUEUE_ERR_BUSY ? STATUS_DEVICE_BUSY :
                                                  STATUS_INVALID_DEVICE_STATE;
        goto fail;
    }
    status = AgxkmdQueueMemoryBindGeneration(runtime, generation);
    if (!NT_SUCCESS(status)) {
        WdfSpinLockAcquire(Dev->SubmissionLock);
        (void)ntasi_agx_queue_destroy(&Dev->SubmissionStore, QueueId);
        WdfSpinLockRelease(Dev->SubmissionLock);
        goto fail;
    }
    WdfSpinLockAcquire(Dev->AsyncLock);
    rc = ntasi_agx_async_queue_open(
        &Dev->AsyncScheduler, QueueId, &asyncGeneration);
    if (rc == NTASI_AGX_ASYNC_OK) {
        Dev->AsyncQueueGeneration[slot] = asyncGeneration;
        asyncCreated = TRUE;
    }
    WdfSpinLockRelease(Dev->AsyncLock);
    if (rc != NTASI_AGX_ASYNC_OK) {
        status = rc == NTASI_AGX_ASYNC_ERR_NO_SPACE ?
                     STATUS_INSUFFICIENT_RESOURCES :
                     STATUS_INVALID_DEVICE_STATE;
        WdfSpinLockAcquire(Dev->SubmissionLock);
        (void)ntasi_agx_queue_destroy(&Dev->SubmissionStore, QueueId);
        WdfSpinLockRelease(Dev->SubmissionLock);
        goto fail;
    }

    Dev->QueueMemory[slot] = runtime;
    Dev->QueueMemoryPublished[slot] = TRUE;
    Dev->QueueLedgerCreated[slot] = TRUE;
    Dev->QueueRetiring[slot] = FALSE;
    Dev->QueueGeneration[slot] = generation;
    for (uint32_t pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        Dev->QueueInfoDva[slot][pipe] = queueResources.queue_info_dva[pipe];
    status = STATUS_SUCCESS;
    goto unlock;

fail:
    if (asyncCreated) {
        WdfSpinLockAcquire(Dev->AsyncLock);
        (void)ntasi_agx_async_queue_close(
            &Dev->AsyncScheduler, QueueId, asyncGeneration);
        Dev->AsyncQueueGeneration[slot] = 0;
        WdfSpinLockRelease(Dev->AsyncLock);
    }
    if (runtime != NULL) {
        cleanupStatus = AgxkmdQueueMemoryDispose(
            Dev, &runtime, &published);
        if (!NT_SUCCESS(cleanupStatus)) {
            Dev->QueueMemory[slot] = runtime;
            Dev->QueueMemoryPublished[slot] = published;
            Dev->QueueRetiring[slot] = TRUE;
            status = cleanupStatus;
        }
    }

unlock:
    WdfWaitLockRelease(Dev->QueueLock);
    return status;
}

NTSTATUS
AgxkmdQueueHwDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId)
{
    NTSTATUS status;
    uint32_t slot;
    int rc;

    if (Dev == NULL || QueueId == 0 || QueueId > AGXKMD_MAX_QUEUES)
        return STATUS_INVALID_PARAMETER;
    slot = QueueId - 1u;
    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdSubmissionAbortPreparedLocked(Dev, slot);
    if (!NT_SUCCESS(status))
        goto unlock;
    if (!Dev->QueueLedgerCreated[slot] &&
        Dev->QueueMemory[slot] == NULL) {
        status = STATUS_NOT_FOUND;
        goto unlock;
    }
    if (!Dev->QueueRetiring[slot]) {
        WdfSpinLockAcquire(Dev->SubmissionLock);
        rc = ntasi_agx_queue_can_destroy(
            &Dev->SubmissionStore, QueueId);
        WdfSpinLockRelease(Dev->SubmissionLock);
        if (rc != NTASI_AGX_QUEUE_OK) {
            status = rc == NTASI_AGX_QUEUE_ERR_BUSY ? STATUS_DEVICE_BUSY :
                                                      STATUS_INVALID_DEVICE_STATE;
            goto unlock;
        }
        WdfSpinLockAcquire(Dev->AsyncLock);
        if (Dev->AsyncQueueGeneration[slot] != 0) {
            rc = ntasi_agx_async_queue_close(
                &Dev->AsyncScheduler, QueueId,
                Dev->AsyncQueueGeneration[slot]);
            if (rc == NTASI_AGX_ASYNC_OK)
                Dev->AsyncQueueGeneration[slot] = 0;
        } else {
            rc = NTASI_AGX_ASYNC_OK;
        }
        WdfSpinLockRelease(Dev->AsyncLock);
        if (rc != NTASI_AGX_ASYNC_OK) {
            status = rc == NTASI_AGX_ASYNC_ERR_BUSY ?
                         STATUS_DEVICE_BUSY :
                         STATUS_INVALID_DEVICE_STATE;
            goto unlock;
        }
        Dev->QueueRetiring[slot] = TRUE;
    }
    if (Dev->QueueMemory[slot] != NULL &&
        Dev->QueueMemoryPublished[slot]) {
        /* First accepted RunWorkQueue gives firmware a persistent reference
         * to GpuContextData and all three QueueInfo objects. Asahi invalidates
         * that context synchronously on queue drop. Retain QueueMemory across
         * BUSY/timeout and let deferred FileClose retry the exact transaction;
         * retirement below is forbidden until its DevCtrl rptr ack. */
        status = AgxkmdRecoveryDestroyContext(
            Dev, Dev->QueueMemory[slot]);
        if (!NT_SUCCESS(status))
            goto unlock;
    }
    status = AgxkmdQueueMemoryDispose(
        Dev, &Dev->QueueMemory[slot],
        &Dev->QueueMemoryPublished[slot]);
    if (!NT_SUCCESS(status))
        goto unlock;
    if (Dev->QueueLedgerCreated[slot]) {
        WdfSpinLockAcquire(Dev->SubmissionLock);
        rc = ntasi_agx_queue_destroy(&Dev->SubmissionStore, QueueId);
        WdfSpinLockRelease(Dev->SubmissionLock);
        if (rc != NTASI_AGX_QUEUE_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        Dev->QueueLedgerCreated[slot] = FALSE;
    }
    RtlZeroMemory(Dev->QueueInfoDva[slot], sizeof(Dev->QueueInfoDva[slot]));
    Dev->QueueGeneration[slot] = 0;
    Dev->QueueRetiring[slot] = FALSE;
    status = STATUS_SUCCESS;

unlock:
    WdfWaitLockRelease(Dev->QueueLock);
    return status;
}

NTSTATUS
AgxkmdQueuePersistentShutdown(PAGXKMD_DEVICE_CONTEXT Dev)
{
    NTSTATUS status;
    uint32_t i;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    for (i = 0; i < AGXKMD_MAX_QUEUES; i++) {
        if (Dev->QueueLedgerCreated[i] || Dev->QueueMemory[i] != NULL) {
            status = STATUS_DEVICE_BUSY;
            goto unlock;
        }
    }
    if (Dev->EventMemory != NULL) {
        if (Dev->EventMemoryPublished)
            status = AgxkmdEventMemoryRetire(Dev, Dev->EventMemory);
        else
            status = AgxkmdEventMemoryAbort(Dev, Dev->EventMemory);
        if (!NT_SUCCESS(status))
            goto unlock;
        Dev->EventMemoryPublished = FALSE;
        status = AgxkmdEventMemoryRelease(Dev->EventMemory);
        if (!NT_SUCCESS(status)) {
            Dev->EventMemoryPoisoned = TRUE;
            goto unlock;
        }
        Dev->EventMemory = NULL;
        Dev->EventMemoryPoisoned = FALSE;
    }
    status = STATUS_SUCCESS;

unlock:
    WdfWaitLockRelease(Dev->QueueLock);
    return status;
}

NTSTATUS
AgxkmdSubmitEnqueue(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId,
                     const struct ntasi_kmd_uapi_submit *Args, PVOID CmdbufKernel,
                     const struct ntasi_kmd_uapi_sync *Syncs,
                     struct ntasi_agx_submit_plan *Plan,
                     const struct ntasi_agx_submission_user_timestamps
                         UserTimestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
                     volatile LONG *StopRequested,
                     uint64_t *OutHardwareToken,
                     BOOLEAN *OutOutputsTransferred)
{
    struct ntasi_agx_submission_memory_options memoryOptions;
    struct ntasi_agx_queue_sync
        outputSyncs[NTASI_AGX_QUEUE_MAX_OUT_SYNCS];
    struct ntasi_agx_queue_reservation reservation;
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion = NULL;
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME memory = NULL;
    PAGXKMD_QUEUE_MEMORY_RUNTIME queueMemory;
    /* The reservation's per-pipe command counts. This is Plan->command_count
     * plus the vertex-pipe InitBuffer entry when this submission will emit
     * one -- see the reserve site for why the plan's own count is not enough. */
    uint32_t reserveCommandCount[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t requiredTvbBlocks = 0;
    struct agxkmd_queue queue;
    NTSTATUS cleanupStatus;
    NTSTATUS status;
    uint32_t ownerSlot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    uint32_t slot;
    uint32_t i;
    uint32_t replanAttempt;
    bool priorEvents[2] = {false, false};
    bool confirmedPriorEvents[2] = {false, false};
    ULONGLONG transportDeadline;
    LARGE_INTEGER retryDelay;
    BOOLEAN ownerArmed = FALSE;
    BOOLEAN ledgerPublished = FALSE;
    BOOLEAN visibilityAccepted = FALSE;
    BOOLEAN transportIrreversible = FALSE;
    int rc;

    if (Dev == NULL || Args == NULL || CmdbufKernel == NULL || Plan == NULL ||
        UserTimestamps == NULL || OutHardwareToken == NULL ||
        OutOutputsTransferred == NULL ||
        QueueId == 0 || QueueId > AGXKMD_MAX_QUEUES ||
        Args->queue_id != QueueId ||
        Plan->hardware_command_count == 0 ||
        Plan->hardware_command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS ||
        Args->out_sync_count > NTASI_AGX_QUEUE_MAX_OUT_SYNCS ||
        ((Args->in_sync_count != 0 || Args->out_sync_count != 0) &&
         Syncs == NULL))
        return STATUS_INVALID_PARAMETER;
    *OutHardwareToken = 0;
    *OutOutputsTransferred = FALSE;

    /* Dependency barriers and user timestamp BO-to-DVA resolution are
     * separate ownership seams. Refuse them before reserving a queue or
     * allocating backing; the zero-dependency/zero-timestamp path below is
     * otherwise byte-exact and fully reversible. */
    if (Args->in_sync_count != 0)
        return STATUS_NOT_SUPPORTED;
    if (!Dev->MeasuredParamsValid ||
        Dev->MeasuredParams.num_clusters_total == 0 ||
        Dev->MeasuredParams.num_clusters_total > 2)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(&reservation, sizeof(reservation));
    RtlZeroMemory(&memoryOptions, sizeof(memoryOptions));
    RtlZeroMemory(outputSyncs, sizeof(outputSyncs));
    for (i = 0; i < Args->out_sync_count; i++) {
        const struct ntasi_kmd_uapi_sync *source =
            &Syncs[Args->in_sync_count + i];

        if (source->sync_type != NTASI_KMD_UAPI_SYNC_SYNCOBJ &&
            source->sync_type != NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ)
            return STATUS_INVALID_PARAMETER;
        outputSyncs[i].kind =
            source->sync_type == NTASI_KMD_UAPI_SYNC_SYNCOBJ ?
                NTASI_AGX_QUEUE_SYNC_BINARY :
                NTASI_AGX_QUEUE_SYNC_TIMELINE;
        outputSyncs[i].handle = source->handle;
        outputSyncs[i].point = source->timeline_value;
    }
    memoryOptions.measured_clusters =
        Dev->MeasuredParams.num_clusters_total;

    slot = QueueId - 1u;
    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (StopRequested != NULL &&
        InterlockedCompareExchange(StopRequested, 0, 0) != 0) {
        status = STATUS_CANCELLED;
        goto unlock;
    }
    status = AgxkmdSubmissionAbortPreparedLocked(Dev, slot);
    if (!NT_SUCCESS(status))
        goto unlock;
    if (AgxkmdObjQueueLookup(Dev, QueueId, &queue) != AGXKMD_OK ||
        queue.queue_id != QueueId || queue.vm_id == 0 ||
        queue.vm_id > AGXKMD_MAX_VMS || queue.priority > 3) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    if (!Dev->QueueLedgerCreated[slot] || Dev->QueueRetiring[slot] ||
        !Dev->QueueMemoryPublished[slot] ||
        Dev->QueueMemory[slot] == NULL ||
        Dev->EventMemory == NULL || !Dev->EventMemoryPublished ||
        Dev->EventMemoryPoisoned) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    queueMemory = Dev->QueueMemory[slot];

    /* Barrier index zero refers to the queue's prior fragment/compute event.
     * Completion can retire an idle slot while QueueLock is held, so snapshot,
     * build without a spin lock, then revalidate and reserve atomically. With
     * no competing submit under QueueLock, a completion can invalidate each
     * prior bit at most once; three attempts are a conservative bound. */
    rc = NTASI_AGX_QUEUE_ERR_BUSY;
    for (replanAttempt = 0; replanAttempt < 3u; replanAttempt++) {
        WdfSpinLockAcquire(Dev->SubmissionLock);
        rc = ntasi_agx_queue_query_prior_events(
            &Dev->SubmissionStore, QueueId, priorEvents);
        WdfSpinLockRelease(Dev->SubmissionLock);
        if (rc != NTASI_AGX_QUEUE_OK)
            break;
        if (ntasi_agx_submit_plan_build(
                (const uint8_t *)CmdbufKernel, Args->cmdbuf_size,
                priorEvents[0], priorEvents[1], Plan) !=
            NTASI_AGX_SUBMIT_PLAN_OK) {
            status = STATUS_INVALID_PARAMETER;
            goto unlock;
        }
        /*
         * Size the reservation for the InitBuffer command the render may emit.
         *
         * process_render appends an InitBuffer entry to the VERTEX pipe when
         * the TVB grew or the scene slot rebound, and validate_topology
         * recomputes command_count WITH it -- but the reservation was taken
         * from Plan->command_count, which never counted it. The plan carries
         * optional_vertex_init_count for exactly this and nothing ever read it.
         * The first render on any queue always grows the TVB or rebinds its
         * slot, so it always needed the extra entry, the counts always
         * disagreed, and every render died in materialize with
         * ERR_RESERVATION before a single work item reached the firmware.
         *
         * The decision cannot simply be deferred to the memory prepare: that
         * runs after this reservation and needs its token. So predict it
         * read-only here (no TVB growth, no slot taken -- this reservation may
         * still fail) and hand the same answer to the prepare, which verifies
         * it rather than deciding again. */
        /* The TVB blocks this submission's renders will need. Pure: builds
         * tile_info from the render payload only, growing nothing. */
        requiredTvbBlocks = 0;
        for (uint32_t i = 0; i < Plan->hardware_command_count; i++) {
            struct ntasi_agx_g14x_render_tile_info tileInfo;

            if (Plan->commands[i].cmd_type != NTASI_KMD_UAPI_CMD_RENDER)
                continue;
            RtlZeroMemory(&tileInfo, sizeof(tileInfo));
            if (ntasi_agx_g14x_render_tile_info_build(
                    &Plan->commands[i].payload.render,
                    memoryOptions.measured_clusters,
                    memoryOptions.debug_disable_clustering,
                    &tileInfo) != NTASI_AGX_RENDER_WORK_OK) {
                status = STATUS_INVALID_PARAMETER;
                goto unlock;
            }
            if (tileInfo.min_tvb_blocks > requiredTvbBlocks)
                requiredTvbBlocks = tileInfo.min_tvb_blocks;
        }
        RtlZeroMemory(reserveCommandCount, sizeof(reserveCommandCount));
        for (uint32_t pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
            reserveCommandCount[pipe] = Plan->command_count[pipe];
        if (Plan->optional_vertex_init_count != 0) {
            BOOLEAN needInit = FALSE;

            status = AgxkmdQueueMemoryPredictInitBuffer(
                Dev, queueMemory, requiredTvbBlocks, &needInit);
            if (!NT_SUCCESS(status))
                goto unlock;
#if AGXKMD_DEBUG_SUPPRESS_INIT_BUFFER
            needInit = FALSE; /* A/B: see AGXKMD_DEBUG_SUPPRESS_INIT_BUFFER */
#endif
            memoryOptions.init_buffer_predicted = needInit ? 1u : 0u;
            memoryOptions.init_buffer_prediction_valid = 1u;
            if (needInit)
                reserveCommandCount[0] += 1u;
        }
        WdfSpinLockAcquire(Dev->SubmissionLock);
        rc = ntasi_agx_queue_query_prior_events(
            &Dev->SubmissionStore, QueueId, confirmedPriorEvents);
        if (rc == NTASI_AGX_QUEUE_OK &&
            priorEvents[0] == confirmedPriorEvents[0] &&
            priorEvents[1] == confirmedPriorEvents[1]) {
            rc = ntasi_agx_queue_prepare(
                &Dev->SubmissionStore, QueueId, reserveCommandCount,
                Plan->event_count, outputSyncs, Args->out_sync_count,
                &reservation);
            WdfSpinLockRelease(Dev->SubmissionLock);
            break;
        }
        if (rc == NTASI_AGX_QUEUE_OK)
            rc = NTASI_AGX_QUEUE_ERR_BUSY;
        WdfSpinLockRelease(Dev->SubmissionLock);
    }
    status = AgxkmdQueueStatus(rc);
    if (!NT_SUCCESS(status))
        goto unlock;
    /* The caller holds AsyncWorkerLock, which is also the completion-tail
     * lookup barrier. Publish this identity before transport can expose it. */
    *OutHardwareToken = reservation.token;
    Dev->PreparedSubmissionToken[slot] = reservation.token;

    /* Recorded here because the materializer never sees the raw ioctl args.
     * Ordered before AgxkmdSubmissionMemoryMaterialize, which publishes the
     * record's generation last. */
    Dev->DiagLastSubmit.CmdbufSize = Args->cmdbuf_size;

    status = AgxkmdSubmissionMemoryPrepare(
        Dev, queueMemory, queue.vm_id, reservation.token, Plan,
        &memoryOptions, &memory);
    if (!NT_SUCCESS(status))
        goto rollback;
    Dev->PreparedSubmissionMemory[slot] = memory;
    status = AgxkmdSubmissionMemoryMaterialize(
        Dev, Dev->EventMemory, memory, Plan, &reservation,
        UserTimestamps);
    if (!NT_SUCCESS(status))
        goto rollback;
    /* Materialize published DiagLastSubmit.Generation; fate is now attributable
     * to this submission. Reached advances at every gate that succeeds. */
    Dev->DiagLastSubmit.Reached = AGXKMD_DIAG_FATE_MATERIALIZED;
    AGXKMD_RSUB_MARK(AGXKMD_DIAG_RSUB_PUBLISH_BACKING);
    status = AgxkmdSubmissionMemoryPublishBacking(Dev, memory);
    if (!NT_SUCCESS(status))
        goto rollback;
    AGXKMD_RSUB_MARK(AGXKMD_DIAG_RSUB_DETACH_COMPLETION);
    status = AgxkmdSubmissionMemoryDetachCompletion(memory, &completion);
    if (!NT_SUCCESS(status))
        goto rollback;
    Dev->PreparedSubmissionCompletion[slot] = completion;
    Dev->PreparedSubmissionCompletionRetired[slot] = FALSE;
    status = AgxkmdSubmissionMemoryRelease(memory);
    if (!NT_SUCCESS(status))
        goto rollback;
    Dev->PreparedSubmissionMemory[slot] = NULL;
    memory = NULL;

    AGXKMD_RSUB_MARK(AGXKMD_DIAG_RSUB_OWNER_REGISTER);
    status = AgxkmdCompletionOwnerRegister(
        Dev, &reservation, completion, &ownerSlot);
    if (!NT_SUCCESS(status))
        goto rollback;
    Dev->PreparedSubmissionOwnerSlot[slot] = ownerSlot;
    Dev->PreparedSubmissionOwnerRegistered[slot] = TRUE;

    /* Async acceptance already atomically reset and retained these outputs.
     * Transfer that one reference into the queue/completion owner instead of
     * acquiring a duplicate submission reference here. */
    AGXKMD_RSUB_MARK(AGXKMD_DIAG_RSUB_OWNER_ARM);
    status = AgxkmdCompletionOwnerArmRetained(
        Dev, ownerSlot, reservation.token, reservation.queue_id,
        reservation.queue_generation, outputSyncs, Args->out_sync_count);
    if (NT_SUCCESS(status))
        Dev->PreparedSubmissionOwnerArmed[slot] = TRUE;
    cleanupStatus = AgxkmdCompletionOwnerQueryArmed(
        Dev, ownerSlot, reservation.token, completion, &ownerArmed);
    if (!NT_SUCCESS(cleanupStatus)) {
        status = cleanupStatus;
        goto rollback;
    }
    Dev->PreparedSubmissionOwnerArmed[slot] = ownerArmed;
    if (!NT_SUCCESS(status))
        goto rollback;
    if (!ownerArmed) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto rollback;
    }
    Dev->DiagLastSubmit.Reached = AGXKMD_DIAG_FATE_OWNER_ARMED;
    transportDeadline = KeQueryInterruptTime() +
                        AGXKMD_ASC_RETRY_BUDGET_100NS;
    retryDelay.QuadPart = -AGXKMD_ASC_RETRY_DELAY_100NS;
    for (;;) {
        status =
            AgxkmdSubmissionCompletionOperationAcquire(Dev, completion);
        if (status != STATUS_IO_TIMEOUT)
            break;
        if (StopRequested != NULL &&
            InterlockedCompareExchange(StopRequested, 0, 0) != 0) {
            status = STATUS_CANCELLED;
            Dev->DiagLastSubmit.OpAcquireStatus = status;
            goto rollback;
        }
        if (KeQueryInterruptTime() >= transportDeadline) {
            status = STATUS_IO_TIMEOUT;
            Dev->DiagLastSubmit.OpAcquireStatus = status;
            goto rollback;
        }
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &retryDelay);
    }
    Dev->DiagLastSubmit.OpAcquireStatus = status;
    if (!NT_SUCCESS(status))
        goto rollback;
    Dev->DiagLastSubmit.Reached = AGXKMD_DIAG_FATE_OP_ACQUIRED;
    if (StopRequested != NULL &&
        InterlockedCompareExchange(StopRequested, 0, 0) != 0) {
        status = STATUS_CANCELLED;
        goto rollback;
    }
    status = AgxkmdSubmissionPublicationStagePreDoorbellLocked(
        Dev, &reservation, completion, ownerSlot, queue.priority,
        &Dev->PreparedSubmissionPublication[slot]);
    Dev->DiagLastSubmit.StageStatus = status;
    if (!NT_SUCCESS(status))
        goto rollback;
    transportDeadline = KeQueryInterruptTime() +
                        AGXKMD_ASC_RETRY_BUDGET_100NS;
    retryDelay.QuadPart = -AGXKMD_ASC_RETRY_DELAY_100NS;
    for (;;) {
        /* Hold the ledger spin lock only across one immediate mailbox-space
         * probe and, on the first accepted/uncertain send, queue publication.
         * It is always released before the 1 ms passive retry delay. */
        transportIrreversible = FALSE;
        cleanupStatus = STATUS_SUCCESS;
        WdfSpinLockAcquire(Dev->SubmissionLock);
        status = AgxkmdSubmissionPublicationCommitTransportLocked(
            Dev, Dev->PreparedSubmissionPublication[slot],
            &transportIrreversible);
        if (transportIrreversible)
            visibilityAccepted = TRUE;
        if (transportIrreversible && !ledgerPublished) {
            /* Firmware can observe the accepted prefix. Publish the complete
             * multi-pipe ledger before dropping SubmissionLock; individual
             * pipe stamps cannot retire it until every active pipe finishes. */
            rc = ntasi_agx_queue_publish(
                &Dev->SubmissionStore, reservation.token);
            cleanupStatus = AgxkmdQueueStatus(rc);
            if (NT_SUCCESS(cleanupStatus))
                ledgerPublished = TRUE;
        }
        WdfSpinLockRelease(Dev->SubmissionLock);

        /* Success and uncertain/terminal failures consume the runtime.
         * SEND_TIMEOUT alone retains it, including an accepted prefix. */
        if (transportIrreversible && status != STATUS_IO_TIMEOUT)
            Dev->PreparedSubmissionPublication[slot] = NULL;
        if (!NT_SUCCESS(cleanupStatus)) {
            status = cleanupStatus;
            goto fail_irreversible;
        }
        if (status != STATUS_IO_TIMEOUT)
            break;
        if (StopRequested != NULL &&
            InterlockedCompareExchange(StopRequested, 0, 0) != 0) {
            status = STATUS_CANCELLED;
            if (visibilityAccepted)
                goto fail_irreversible;
            goto rollback;
        }
        if (KeQueryInterruptTime() >= transportDeadline) {
            status = STATUS_IO_TIMEOUT;
            if (visibilityAccepted)
                goto fail_irreversible;
            goto rollback;
        }
        (VOID)KeDelayExecutionThread(
            KernelMode, FALSE, &retryDelay);
    }
    Dev->DiagLastSubmit.TransportStatus = status;
    if (!NT_SUCCESS(status)) {
        if (visibilityAccepted)
            goto fail_irreversible;
        goto rollback;
    }
    Dev->DiagLastSubmit.Reached = AGXKMD_DIAG_FATE_TRANSPORT_COMMITTED;

    /* The portable queue record and completion owner now retain every live
     * reference. Clear only the abortable transaction aliases. */
    Dev->PreparedSubmissionCompletion[slot] = NULL;
    Dev->PreparedSubmissionCompletionRetired[slot] = FALSE;
    Dev->PreparedSubmissionToken[slot] = 0;
    Dev->PreparedSubmissionOwnerSlot[slot] =
        NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    Dev->PreparedSubmissionOwnerRegistered[slot] = FALSE;
    Dev->PreparedSubmissionOwnerArmed[slot] = FALSE;
    *OutOutputsTransferred = TRUE;
    status = STATUS_SUCCESS;
    Dev->DiagLastSubmit.Reached = AGXKMD_DIAG_FATE_RETURNED_SUCCESS;
    goto unlock;

fail_irreversible:
    /* An accepted prefix permanently consumed backing. Retire only its
     * immutable retry cursor, then terminally fault the armed queue. */
    if (Dev->PreparedSubmissionPublication[slot] != NULL) {
        cleanupStatus =
            AgxkmdSubmissionPublicationAbandonIrreversibleLocked(
                Dev, Dev->PreparedSubmissionPublication[slot]);
        if (!NT_SUCCESS(cleanupStatus)) {
            status = cleanupStatus;
            goto unlock;
        }
        Dev->PreparedSubmissionPublication[slot] = NULL;
    }
    cleanupStatus = AgxkmdSubmissionFailArmedLocked(Dev, slot);
    if (NT_SUCCESS(cleanupStatus))
        *OutOutputsTransferred = TRUE;
    else
        status = cleanupStatus;
    goto unlock;

rollback:
    if (Dev->PreparedSubmissionPublication[slot] != NULL) {
        cleanupStatus = AgxkmdSubmissionPublicationRollbackLocked(
            Dev, Dev->PreparedSubmissionPublication[slot]);
        if (!NT_SUCCESS(cleanupStatus)) {
            status = cleanupStatus;
            goto unlock;
        }
        Dev->PreparedSubmissionPublication[slot] = NULL;
    }
    if (Dev->PreparedSubmissionOwnerArmed[slot]) {
        cleanupStatus = AgxkmdSubmissionUnarmRetainedLocked(Dev, slot);
        if (!NT_SUCCESS(cleanupStatus)) {
            status = cleanupStatus;
            goto unlock;
        }
    }
    cleanupStatus = AgxkmdSubmissionAbortPreparedLocked(Dev, slot);
    if (!NT_SUCCESS(cleanupStatus))
        status = cleanupStatus;

unlock:
    /* Publish fate last: a reader seeing FateFence == Generation sees a
     * complete fate record for the same submission the Prepare block
     * describes. Submits are serialized by QueueLock, so no concurrent
     * writer overwrites this between the gates and the fence. */
    Dev->DiagLastSubmit.FinalStatus = status;
    Dev->DiagLastSubmit.FateFence = Dev->DiagLastSubmit.Generation;
    /*
     * The RENDER's own fate. Honeykrisp issues a compute copy immediately
     * after every render, and it overwrites every DiagLastSubmit field before
     * any probe can run -- so the render's Reached/FinalStatus, the two values
     * that say how far the render's submit actually got, are otherwise
     * unreadable. Recorded for any submission whose reservation armed a render
     * pipe (bit 0 vertex, bit 1 fragment); the compute arms only bit 2 and
     * cannot clobber it. Sampled last as the licence.
     */
    if ((reservation.pipe_mask & 0x3u) != 0) {
        InterlockedExchange(&Dev->DiagRenderSubmitReached,
                             (LONG)Dev->DiagLastSubmit.Reached);
        InterlockedExchange(&Dev->DiagRenderSubmitStatus, (LONG)status);
        InterlockedExchange(&Dev->DiagRenderSubmitStageStatus,
                             (LONG)Dev->DiagLastSubmit.StageStatus);
        InterlockedExchange(&Dev->DiagRenderSubmitOpAcquireStatus,
                             (LONG)Dev->DiagLastSubmit.OpAcquireStatus);
        InterlockedExchange(&Dev->DiagRenderSubmitSampled, 1);
    }
    WdfWaitLockRelease(Dev->QueueLock);
    return status;
}
