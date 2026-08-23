/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- completion path: RTKit RX doorbell interrupt -> Event
 * channel drain -> stamp/fault decode -> queue terminal outcome ->
 * kmd-syncobj-core signal -> waiters released. See ../../README.md SS4
 * "Completion" and
 * drivers/AppleAgxGpu/README.md SS3.4/SS4.4/SS9 ("Fence interrupt"
 * row).
 *
 * The interrupt itself is the ASC mailbox IRQ (routed through AIC, per the
 * contract doc's own note: "Interrupt is the ASC mailbox IRQ, not a GPU
 * IRQ"), not a GPU-specific interrupt line. The ISR drains the hardware FIFO
 * and the passive work item performs the RTKit/Event-channel transaction.
 * The latter also owns the Asahi-equivalent Fault/Timeout halt-resume and
 * ChannelError RecoverChannel paths, with fail-closed poisoning for every
 * malformed or incomplete transaction.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

#define AGXKMD_SUBMISSION_ARM_POOL_TAG 'ASGA'
#define AGXKMD_EVENT_DRAIN_POOL_TAG 'DSGA'
#define AGXKMD_COMPLETION_POOL_TAG 'CSGA'
#define AGXKMD_RECORD_POISON(_reason, _status, _rc)                    \
    do {                                                               \
        if (poisonReason == APPLE_AGX_GPU_COMPLETION_POISON_NONE) {    \
            poisonReason = (_reason);                                  \
            poisonStatus = (_status);                                  \
            poisonRc = (int32_t)(_rc);                                 \
        }                                                              \
    } while (0)

#define AGXKMD_GOTO_POISON(_reason, _status, _rc)                      \
    do {                                                               \
        AGXKMD_RECORD_POISON((_reason), (_status), (_rc));             \
        goto poison;                                                   \
    } while (0)

_Static_assert((int)NTASI_AGX_QUEUE_SYNC_BINARY ==
                   (int)NTASI_KMD_SYNCOBJ_BINARY,
               "binary completion kind drift");
_Static_assert((int)NTASI_AGX_QUEUE_SYNC_TIMELINE ==
                   (int)NTASI_KMD_SYNCOBJ_TIMELINE,
               "timeline completion kind drift");
_Static_assert((int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_DUP_TOKEN ==
                   (int)APPLE_AGX_GPU_OWNER_FAILURE_DUP_TOKEN &&
               (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_NOT_FOUND ==
                   (int)APPLE_AGX_GPU_OWNER_FAILURE_NOT_FOUND &&
               (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_IDENTITY_MISMATCH ==
                   (int)APPLE_AGX_GPU_OWNER_FAILURE_IDENTITY_MISMATCH &&
               (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_BAD_STATE ==
                   (int)APPLE_AGX_GPU_OWNER_FAILURE_BAD_STATE &&
               (int)NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_TERMINAL_OUTCOME_MISMATCH ==
                   (int)APPLE_AGX_GPU_OWNER_FAILURE_TERMINAL_OUTCOME_MISMATCH,
               "portable and registry owner failure reasons drift");

static NTSTATUS
AgxkmdOwnerStatus(int Rc)
{
    switch (Rc) {
    case NTASI_AGX_SUBMISSION_OWNER_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_SUBMISSION_OWNER_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_SUBMISSION_OWNER_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case NTASI_AGX_SUBMISSION_OWNER_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_SUBMISSION_OWNER_ERR_STATE:
    case NTASI_AGX_SUBMISSION_OWNER_ERR_STALE:
        return STATUS_INVALID_DEVICE_STATE;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}

static NTSTATUS
AgxkmdHardwareOutcomeStatus(enum ntasi_agx_queue_fault Fault)
{
    return Fault == NTASI_AGX_QUEUE_FAULT_TIMEOUT ? STATUS_IO_TIMEOUT :
                                                   STATUS_DEVICE_HARDWARE_ERROR;
}

NTSTATUS
AgxkmdCompletionOwnerRegister(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_reservation *Reservation,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint32_t *OutOwnerSlot)
{
    uint64_t completionToken;
    uint32_t slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Reservation == NULL || Completion == NULL ||
        OutOwnerSlot == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutOwnerSlot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    status = AgxkmdSubmissionCompletionToken(Completion, &completionToken);
    if (!NT_SUCCESS(status))
        return status;
    if (completionToken != Reservation->token)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(Dev->SubmissionLock);
    rc = ntasi_agx_submission_owner_register(
        &Dev->SubmissionOwners, Reservation->token, Reservation->queue_id,
        Reservation->queue_generation, &slot);
    if (rc == NTASI_AGX_SUBMISSION_OWNER_OK) {
        if (Dev->SubmissionOwnerPointers[slot] != NULL) {
            (VOID)ntasi_agx_submission_owner_abort(
                &Dev->SubmissionOwners, slot, Reservation->token);
            rc = NTASI_AGX_SUBMISSION_OWNER_ERR_STATE;
        } else {
            Dev->SubmissionOwnerPointers[slot] = Completion;
            *OutOwnerSlot = slot;
        }
    }
    WdfSpinLockRelease(Dev->SubmissionLock);
    return AgxkmdOwnerStatus(rc);
}

NTSTATUS
AgxkmdCompletionOwnerAbort(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion)
{
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Completion == NULL)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->SubmissionLock);
    if (OwnerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        Dev->SubmissionOwnerPointers[OwnerSlot] != Completion) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else {
        rc = ntasi_agx_submission_owner_abort(
            &Dev->SubmissionOwners, OwnerSlot, Token);
        status = AgxkmdOwnerStatus(rc);
        if (NT_SUCCESS(status))
            Dev->SubmissionOwnerPointers[OwnerSlot] = NULL;
    }
    WdfSpinLockRelease(Dev->SubmissionLock);
    return status;
}

NTSTATUS
AgxkmdCompletionOwnerArm(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    uint32_t QueueId, uint32_t QueueGeneration,
    const struct ntasi_kmd_syncobj_output *Outputs, uint32_t OutputCount)
{
    struct ntasi_agx_submission_arm_transaction *transaction;
    NTSTATUS status = STATUS_SUCCESS;
    int armRc;
    int ownerRc;

    if (Dev == NULL || Token == 0 ||
        OutputCount > NTASI_AGX_QUEUE_MAX_OUT_SYNCS ||
        (OutputCount != 0 && Outputs == NULL))
        return STATUS_INVALID_PARAMETER;
    transaction =
        (struct ntasi_agx_submission_arm_transaction *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*transaction),
            AGXKMD_SUBMISSION_ARM_POOL_TAG);
    if (transaction == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(transaction, sizeof(*transaction));

    WdfSpinLockAcquire(Dev->SubmissionLock);
    WdfSpinLockAcquire(Dev->SyncLock);
    if (OwnerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        Dev->SubmissionOwnerPointers[OwnerSlot] == NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    ownerRc = ntasi_agx_submission_owner_validate_prepared(
        &Dev->SubmissionOwners, OwnerSlot, Token, QueueId, QueueGeneration);
    if (ownerRc != NTASI_AGX_SUBMISSION_OWNER_OK) {
        status = AgxkmdOwnerStatus(ownerRc);
        goto unlock;
    }
    armRc = ntasi_agx_submission_arm_prepare(
        &Dev->SubmissionStore, &Dev->SyncStore, Token, Outputs, OutputCount,
        transaction);
    if (armRc != NTASI_AGX_SUBMISSION_ARM_OK) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    ownerRc = ntasi_agx_submission_owner_arm(
        &Dev->SubmissionOwners, OwnerSlot, Token);
    if (ownerRc != NTASI_AGX_SUBMISSION_OWNER_OK) {
        (VOID)ntasi_agx_submission_arm_abort(transaction);
        status = AgxkmdOwnerStatus(ownerRc);
        goto unlock;
    }
    armRc = ntasi_agx_submission_arm_apply(
        &Dev->SubmissionStore, &Dev->SyncStore, transaction);
    if (armRc != NTASI_AGX_SUBMISSION_ARM_OK) {
        /* With both stores locked, every ordinary apply failure leaves the
         * cross-store transaction PREPARED and fully rollbackable. A
         * rollback error is an invariant breach: retain the armed owner and
         * all backing rather than falsely making it abortable. */
        if (armRc != NTASI_AGX_SUBMISSION_ARM_ERR_ROLLBACK) {
            if (ntasi_agx_submission_owner_unarm(
                    &Dev->SubmissionOwners, OwnerSlot, Token) !=
                    NTASI_AGX_SUBMISSION_OWNER_OK ||
                ntasi_agx_submission_arm_abort(transaction) !=
                    NTASI_AGX_SUBMISSION_ARM_OK)
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
            else
                status = STATUS_INVALID_DEVICE_STATE;
        } else {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }

unlock:
    WdfSpinLockRelease(Dev->SyncLock);
    WdfSpinLockRelease(Dev->SubmissionLock);
    RtlSecureZeroMemory(transaction, sizeof(*transaction));
    ExFreePoolWithTag(transaction, AGXKMD_SUBMISSION_ARM_POOL_TAG);
    return status;
}

NTSTATUS
AgxkmdCompletionOwnerArmRetained(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    uint32_t QueueId, uint32_t QueueGeneration,
    const struct ntasi_agx_queue_sync *Outputs, uint32_t OutputCount)
{
    NTSTATUS status = STATUS_SUCCESS;
    int ownerRc;
    int queueRc;

    if (Dev == NULL || Token == 0 ||
        OutputCount > NTASI_AGX_QUEUE_MAX_OUT_SYNCS ||
        (OutputCount != 0 && Outputs == NULL))
        return STATUS_INVALID_PARAMETER;

    WdfSpinLockAcquire(Dev->SubmissionLock);
    if (OwnerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        Dev->SubmissionOwnerPointers[OwnerSlot] == NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    ownerRc = ntasi_agx_submission_owner_validate_prepared(
        &Dev->SubmissionOwners, OwnerSlot, Token, QueueId,
        QueueGeneration);
    if (ownerRc != NTASI_AGX_SUBMISSION_OWNER_OK) {
        status = AgxkmdOwnerStatus(ownerRc);
        goto unlock;
    }
    queueRc = ntasi_agx_queue_validate_prepared_outputs(
        &Dev->SubmissionStore, Token, Outputs, OutputCount);
    if (queueRc != NTASI_AGX_QUEUE_OK) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto unlock;
    }
    ownerRc = ntasi_agx_submission_owner_arm(
        &Dev->SubmissionOwners, OwnerSlot, Token);
    if (ownerRc != NTASI_AGX_SUBMISSION_OWNER_OK) {
        status = AgxkmdOwnerStatus(ownerRc);
        goto unlock;
    }
    queueRc = ntasi_agx_queue_arm(&Dev->SubmissionStore, Token);
    if (queueRc != NTASI_AGX_QUEUE_OK) {
        if (ntasi_agx_submission_owner_unarm(
                &Dev->SubmissionOwners, OwnerSlot, Token) !=
            NTASI_AGX_SUBMISSION_OWNER_OK)
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else
            status = STATUS_INVALID_DEVICE_STATE;
    }

unlock:
    WdfSpinLockRelease(Dev->SubmissionLock);
    return status;
}

NTSTATUS
AgxkmdCompletionOwnerQueryArmed(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion, BOOLEAN *OutArmed)
{
    const struct ntasi_agx_submission_owner_record *record;
    NTSTATUS status = STATUS_SUCCESS;

    if (Dev == NULL || Token == 0 || Completion == NULL ||
        OutArmed == NULL || OwnerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
        return STATUS_INVALID_PARAMETER;
    *OutArmed = FALSE;
    WdfSpinLockAcquire(Dev->SubmissionLock);
    record = &Dev->SubmissionOwners.records[OwnerSlot];
    if (Dev->SubmissionOwnerPointers[OwnerSlot] == NULL &&
        record->state == NTASI_AGX_SUBMISSION_OWNER_FREE) {
        status = STATUS_NOT_FOUND;
    } else if (Dev->SubmissionOwnerPointers[OwnerSlot] != Completion ||
        record->token != Token) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else if (record->state == NTASI_AGX_SUBMISSION_OWNER_ARMED) {
        *OutArmed = TRUE;
    } else if (record->state != NTASI_AGX_SUBMISSION_OWNER_PREPARED) {
        status = STATUS_INVALID_DEVICE_STATE;
    }
    WdfSpinLockRelease(Dev->SubmissionLock);
    return status;
}

/*
 * FromHardwareEvent is DIAGNOSTIC ONLY and changes no behaviour. It records
 * which mechanism signalled the output syncobjs, because the syncobj is
 * signalled identically whether a firmware completion event retired the work
 * or a host-side failure/recovery path manufactured a terminal outcome -- and
 * Mesa cannot tell those apart from the fence. It is passed explicitly rather
 * than inferred from OutHardwareToken != NULL so that a future caller cannot
 * silently mislabel itself.
 */
static NTSTATUS
AgxkmdCompletionDispatchNextOutcomeInternal(
    PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN *OutSucceeded,
    enum ntasi_agx_queue_fault *OutFault, uint64_t *OutHardwareToken,
    BOOLEAN FromHardwareEvent)
{
    struct ntasi_agx_queue_outcome outcome;
    struct ntasi_agx_queue_outcome taken;
    struct ntasi_kmd_syncobj_output
        outputs[NTASI_AGX_QUEUE_MAX_OUT_SYNCS];
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    uint32_t ownerSlot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    uint32_t i;
    BOOLEAN enqueueWorkItem = FALSE;
    int rc;

    /* Before validation, so an entry that is rejected still counts. */
    if (Dev != NULL)
        InterlockedIncrement(&Dev->DiagOutcomeDispatchEntries);

    if (Dev == NULL || OutSucceeded == NULL || OutFault == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutSucceeded = FALSE;
    *OutFault = NTASI_AGX_QUEUE_FAULT_NONE;
    if (OutHardwareToken != NULL)
        *OutHardwareToken = 0;
    RtlZeroMemory(&outcome, sizeof(outcome));
    RtlZeroMemory(&taken, sizeof(taken));

    WdfSpinLockAcquire(Dev->SubmissionLock);
    WdfSpinLockAcquire(Dev->SyncLock);
    rc = ntasi_agx_queue_peek_outcome(&Dev->SubmissionStore, &outcome);
    if (rc == NTASI_AGX_QUEUE_ERR_NOT_FOUND) {
        status = STATUS_NOT_FOUND;
        goto unlock;
    }
    if (rc != NTASI_AGX_QUEUE_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    if (ntasi_agx_completion_fifo_count(
            &Dev->CompletionRetirements) >=
        NTASI_AGX_COMPLETION_FIFO_MAX) {
        status = STATUS_DEVICE_BUSY;
        goto unlock;
    }
    rc = ntasi_agx_submission_owner_mark_outcome(
        &Dev->SubmissionOwners, outcome.token, outcome.queue_id,
        outcome.queue_generation, outcome.succeeded, outcome.fault,
        &ownerSlot);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK) {
        status = AgxkmdOwnerStatus(rc);
        goto unlock;
    }
    completion = Dev->SubmissionOwnerPointers[ownerSlot];
    if (completion == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    for (i = 0; i < outcome.out_sync_count; i++) {
        outputs[i].kind =
            (enum ntasi_kmd_syncobj_kind)outcome.out_syncs[i].kind;
        outputs[i].handle = outcome.out_syncs[i].handle;
        outputs[i].point = outcome.out_syncs[i].point;
    }
    if (outcome.out_sync_count != 0)
        InterlockedIncrement(&Dev->DiagOutputSignalCalls);
    if (outcome.out_sync_count != 0 &&
        ntasi_kmd_syncobj_output_complete_many(
            &Dev->SyncStore, outputs, outcome.out_sync_count,
            outcome.succeeded) !=
            NTASI_KMD_SYNCOBJ_OK) {
        /* Owner is already TERMINAL, but the queue outcome is retained.
         * Retrying this dispatcher is therefore lossless. */
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    /* Past this point the output syncobjs ARE signalled -- this is the exact
     * instant the user-visible fence becomes satisfiable. Attribute it. */
    if (outcome.out_sync_count != 0)
        InterlockedIncrement(FromHardwareEvent ?
                                 &Dev->DiagOutcomeSignalsHardware :
                                 &Dev->DiagOutcomeSignalsHost);
    rc = ntasi_agx_queue_take_outcome(&Dev->SubmissionStore, &taken);
    if (rc != NTASI_AGX_QUEUE_OK || taken.token != outcome.token) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    rc = ntasi_agx_submission_owner_release_terminal(
        &Dev->SubmissionOwners, ownerSlot, outcome.token);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    Dev->SubmissionOwnerPointers[ownerSlot] = NULL;
    if (ntasi_agx_completion_fifo_push(
            &Dev->CompletionRetirements, (uintptr_t)completion) !=
        NTASI_AGX_COMPLETION_FIFO_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    if (!Dev->CompletionWorkScheduled) {
        Dev->CompletionWorkScheduled = TRUE;
        enqueueWorkItem = TRUE;
    }
    /* A closing file cannot free an output object while this submission's
     * reference is live. Once terminal signaling has released this outcome,
     * reclaim each now-unreferenced deferred handle. Duplicate outputs are
     * checked once; a still-overlapped handle remains marked for the later
     * outcome that drops its final reference. */
    for (i = 0; i < outcome.out_sync_count; i++) {
        uint32_t handle = outcome.out_syncs[i].handle;
        uint32_t j;
        BOOLEAN duplicate = FALSE;
        uint64_t bit;

        for (j = 0; j < i; j++)
            if (outcome.out_syncs[j].handle == handle)
                duplicate = TRUE;
        if (duplicate || handle == 0 ||
            handle > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
            continue;
        bit = UINT64_C(1) << (handle - 1u);
        if ((Dev->DeferredSyncDestroyMask & bit) != 0 &&
            ntasi_kmd_syncobj_destroy(&Dev->SyncStore, handle) ==
                NTASI_KMD_SYNCOBJ_OK) {
            int forgetRc;

            /* Match the immediate FileClose destruction path: releasing the
             * numeric syncobj slot must also remove its AsyncBridge identity
             * before another process can reuse that handle.  SyncLock ->
             * AsyncLock is the canonical order used by every sync mutation.
             * A failure after destroy is fail-closed: retaining the mask and
             * rejecting this completion prevents stale payload association
             * from silently crossing into a reused handle. */
            WdfSpinLockAcquire(Dev->AsyncLock);
            forgetRc = agxkmd_async_forget_handle(
                &Dev->AsyncBridge, &Dev->AsyncFences, handle);
            WdfSpinLockRelease(Dev->AsyncLock);
            if (forgetRc != AGXKMD_ASYNC_OK) {
                /* Close the destroy->identity ABA before dropping SyncLock.
                 * SYNCOBJ_CREATE rechecks this latch under the same lock, so
                 * no other file can recycle the freed numeric slot while its
                 * stale AsyncBridge identity remains reachable. */
                (VOID)InterlockedExchange(
                    &Dev->CompletionPathPoisoned, 1);
                Dev->FirmwareBooted = FALSE;
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto unlock;
            }
            Dev->DeferredSyncDestroyMask &= ~bit;
        }
    }
    *OutSucceeded = outcome.succeeded ? TRUE : FALSE;
    *OutFault = outcome.fault;
    if (OutHardwareToken != NULL)
        *OutHardwareToken = outcome.token;

unlock:
    WdfSpinLockRelease(Dev->SyncLock);
    WdfSpinLockRelease(Dev->SubmissionLock);
    if (NT_SUCCESS(status)) {
        AgxkmdSyncWaitService(Dev);
        if (enqueueWorkItem)
            WdfWorkItemEnqueue(Dev->CompletionWorkItem);
    }
    return status;
}

NTSTATUS
AgxkmdCompletionDispatchNextOutcome(
    PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN *OutSucceeded,
    enum ntasi_agx_queue_fault *OutFault)
{
    /* Host-side queue-failure recovery can call this while its async worker
     * lock is already held. It owns scheduler cleanup itself and therefore
     * deliberately does not request the hardware-tail token. */
    return AgxkmdCompletionDispatchNextOutcomeInternal(
        Dev, OutSucceeded, OutFault, NULL, FALSE);
}

static NTSTATUS
AgxkmdCompletionDispatchAllHardwareOutcomesLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN FromHardwareEvent,
    BOOLEAN *OutObserved, BOOLEAN *OutSucceeded,
    enum ntasi_agx_queue_fault *OutFault)
{
    BOOLEAN observed = FALSE;
    BOOLEAN allSucceeded = TRUE;
    enum ntasi_agx_queue_fault firstFault = NTASI_AGX_QUEUE_FAULT_NONE;

    for (;;) {
        BOOLEAN succeeded;
        enum ntasi_agx_queue_fault fault;
        uint64_t hardwareToken;
        NTSTATUS status = AgxkmdCompletionDispatchNextOutcomeInternal(
            Dev, &succeeded, &fault, &hardwareToken, FromHardwareEvent);

        if (status == STATUS_NOT_FOUND) {
            if (OutObserved != NULL)
                *OutObserved = observed;
            if (OutSucceeded != NULL)
                *OutSucceeded = allSucceeded;
            if (OutFault != NULL)
                *OutFault = firstFault;
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(status)) {
            if (OutObserved != NULL)
                *OutObserved = observed;
            if (OutSucceeded != NULL)
                *OutSucceeded = allSucceeded;
            if (OutFault != NULL)
                *OutFault = firstFault;
            return status;
        }
        observed = TRUE;
        if (!succeeded) {
            allSucceeded = FALSE;
            if (firstFault == NTASI_AGX_QUEUE_FAULT_NONE)
                firstFault = fault;
        }
        status = AgxkmdAsyncSubmissionCompleteHardwareLocked(
            Dev, hardwareToken, succeeded, fault,
            succeeded ? STATUS_SUCCESS : AgxkmdHardwareOutcomeStatus(fault));
        if (!NT_SUCCESS(status)) {
            DbgPrintEx(
                DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxGpu: async hardware-tail completion failed for "
                "token 0x%llx: 0x%08lx\n", hardwareToken, (ULONG)status);
            if (OutObserved != NULL)
                *OutObserved = observed;
            if (OutSucceeded != NULL)
                *OutSucceeded = allSucceeded;
            if (OutFault != NULL)
                *OutFault = firstFault;
            return status;
        }
    }
}

/* AsyncWorkerLock and QueueLock are held.  A terminal firmware event owns the
 * next state transition, so an output-armed but not yet doorbelled request is
 * promoted to the same exact-token outcome path as already-published work.
 * This avoids the generic failed-submit helper, whose queue-wide drain has no
 * hardware-token tail and could otherwise consume an unrelated outcome. */
static NTSTATUS
AgxkmdCompletionPromotePreparedHardwareLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Slot, uint64_t Token)
{
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion;
    BOOLEAN armed = FALSE;
    NTSTATUS status;

    if (Dev == NULL || Slot >= AGXKMD_MAX_QUEUES || Token == 0 ||
        !Dev->PreparedSubmissionOwnerRegistered[Slot] ||
        !Dev->PreparedSubmissionOwnerArmed[Slot] ||
        Dev->PreparedSubmissionCompletionRetired[Slot] ||
        Dev->PreparedSubmissionMemory[Slot] != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    completion = Dev->PreparedSubmissionCompletion[Slot];
    if (completion == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    status = AgxkmdCompletionOwnerQueryArmed(
        Dev, Dev->PreparedSubmissionOwnerSlot[Slot], Token,
        completion, &armed);
    if (!NT_SUCCESS(status) || !armed)
        return NT_SUCCESS(status) ? STATUS_INVALID_DEVICE_STATE : status;
    if (Dev->PreparedSubmissionPublication[Slot] != NULL) {
        status = AgxkmdSubmissionPublicationRollbackLocked(
            Dev, Dev->PreparedSubmissionPublication[Slot]);
        if (!NT_SUCCESS(status))
            return status;
        Dev->PreparedSubmissionPublication[Slot] = NULL;
    }
    status = AgxkmdAsyncSubmissionRecoverPreparedLocked(
        Dev, Token, TRUE, STATUS_DEVICE_HARDWARE_ERROR);
    if (!NT_SUCCESS(status))
        return status;

    /* Completion owner + portable queue record remain armed.  The terminal
     * event or poison queue-failure below will create their single retained
     * outcome; only the abortable submit aliases are relinquished here. */
    Dev->PreparedSubmissionCompletion[Slot] = NULL;
    Dev->PreparedSubmissionCompletionRetired[Slot] = FALSE;
    Dev->PreparedSubmissionToken[Slot] = 0;
    Dev->PreparedSubmissionOwnerSlot[Slot] =
        NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    Dev->PreparedSubmissionOwnerRegistered[Slot] = FALSE;
    Dev->PreparedSubmissionOwnerArmed[Slot] = FALSE;
    return STATUS_SUCCESS;
}

/* AsyncWorkerLock is the hardware-token publication barrier and QueueLock is
 * the retained PREPARED-alias owner. This is the same order as the async
 * submit worker. On a terminal/recovery boundary, abort every unarmed
 * host-only transaction and promote every output-armed transaction before a
 * global queue failure can clear its portable record. Success returns with
 * both locks held. */
static NTSTATUS
AgxkmdCompletionAcquireSubmissionBoundary(
    PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN Terminal)
{
    NTSTATUS status;
    uint32_t slot;

    status = WdfWaitLockAcquire(Dev->AsyncWorkerLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Dev->AsyncWorkerLock);
        return status;
    }
    if (!Terminal)
        return STATUS_SUCCESS;
    for (slot = 0; slot < AGXKMD_MAX_QUEUES; slot++) {
        uint64_t token = Dev->PreparedSubmissionToken[slot];
        BOOLEAN ownerArmed = Dev->PreparedSubmissionOwnerArmed[slot];

        if (token != 0 && ownerArmed)
            status = AgxkmdCompletionPromotePreparedHardwareLocked(
                Dev, slot, token);
        else
            status = AgxkmdSubmissionAbortPreparedLocked(Dev, slot);
        if (!NT_SUCCESS(status)) {
            WdfWaitLockRelease(Dev->QueueLock);
            WdfWaitLockRelease(Dev->AsyncWorkerLock);
            return status;
        }
        if (token != 0 && !ownerArmed) {
            status = AgxkmdAsyncSubmissionRecoverPreparedLocked(
                Dev, token, FALSE,
                STATUS_DEVICE_HARDWARE_ERROR);
            if (!NT_SUCCESS(status)) {
                WdfWaitLockRelease(Dev->QueueLock);
                WdfWaitLockRelease(Dev->AsyncWorkerLock);
                return status;
            }
        }
    }
    return STATUS_SUCCESS;
}

static VOID
AgxkmdCompletionReleaseQueueBoundary(PAGXKMD_DEVICE_CONTEXT Dev)
{
    WdfWaitLockRelease(Dev->QueueLock);
}

static VOID
AgxkmdCompletionReleaseAsyncBoundary(PAGXKMD_DEVICE_CONTEXT Dev)
{
    WdfWaitLockRelease(Dev->AsyncWorkerLock);
}

VOID
AgxkmdCompletionRetirementKick(PAGXKMD_DEVICE_CONTEXT Dev)
{
    BOOLEAN enqueueWorkItem = FALSE;

    if (Dev == NULL || Dev->CompletionWorkItem == NULL)
        return;
    WdfSpinLockAcquire(Dev->SubmissionLock);
    if (ntasi_agx_completion_fifo_count(&Dev->CompletionRetirements) != 0 &&
        !Dev->CompletionWorkScheduled) {
        Dev->CompletionWorkScheduled = TRUE;
        enqueueWorkItem = TRUE;
    }
    WdfSpinLockRelease(Dev->SubmissionLock);
    if (enqueueWorkItem)
        WdfWorkItemEnqueue(Dev->CompletionWorkItem);
}

BOOLEAN
AgxkmdCompletionRetirementPending(PAGXKMD_DEVICE_CONTEXT Dev)
{
    BOOLEAN pending;

    if (Dev == NULL)
        return FALSE;
    WdfSpinLockAcquire(Dev->SubmissionLock);
    pending = ntasi_agx_completion_fifo_count(
                  &Dev->CompletionRetirements) != 0
                  ? TRUE
                  : FALSE;
    WdfSpinLockRelease(Dev->SubmissionLock);
    return pending;
}

VOID
AgxkmdEvtCompletionWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(device);

    for (;;) {
        PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion;
        uintptr_t cookie = (uintptr_t)0;
        NTSTATUS status;

        WdfSpinLockAcquire(devCtx->SubmissionLock);
        if (ntasi_agx_completion_fifo_peek(
                &devCtx->CompletionRetirements, &cookie) ==
            NTASI_AGX_COMPLETION_FIFO_ERR_EMPTY) {
            devCtx->CompletionWorkScheduled = FALSE;
            WdfSpinLockRelease(devCtx->SubmissionLock);
            return;
        }
        completion = (PAGXKMD_SUBMISSION_COMPLETION_RUNTIME)cookie;
        WdfSpinLockRelease(devCtx->SubmissionLock);
        if (completion == NULL) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            status = AgxkmdSubmissionCompletionAbort(devCtx, completion);
        }
        if (!NT_SUCCESS(status)) {
            /* The compact retirement ledger keeps its exact next cursor.
             * Leave this owner at the head and permit a later completion,
             * recovery, or power transition to kick an exact retry. */
            WdfSpinLockAcquire(devCtx->SubmissionLock);
            devCtx->CompletionWorkScheduled = FALSE;
            WdfSpinLockRelease(devCtx->SubmissionLock);
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: retained completion retirement after "
                       "0x%08lx\n", (ULONG)status);
            return;
        }

        WdfSpinLockAcquire(devCtx->SubmissionLock);
        if (ntasi_agx_completion_fifo_pop(
                &devCtx->CompletionRetirements, cookie) !=
            NTASI_AGX_COMPLETION_FIFO_OK) {
            devCtx->CompletionWorkScheduled = FALSE;
            WdfSpinLockRelease(devCtx->SubmissionLock);
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: completion retirement FIFO drift\n");
            return;
        }
        WdfSpinLockRelease(devCtx->SubmissionLock);

        status = AgxkmdSubmissionCompletionRelease(completion);
        if (!NT_SUCCESS(status)) {
            /* Abort succeeded, so release is expected to be infallible. If
             * that invariant is violated, requeue the still-live object
             * rather than losing it or leaving a freed pointer in the FIFO. */
            WdfSpinLockAcquire(devCtx->SubmissionLock);
            if (ntasi_agx_completion_fifo_push(
                    &devCtx->CompletionRetirements, cookie) !=
                NTASI_AGX_COMPLETION_FIFO_OK)
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                           "AppleAgxGpu: could not requeue releasable "
                           "completion\n");
            devCtx->CompletionWorkScheduled = FALSE;
            WdfSpinLockRelease(devCtx->SubmissionLock);
            return;
        }
        /* SubmissionCompletionRelease drops the queue-memory completion
         * reference.  A dead file's queue may have been waiting on exactly
         * this final reference before its mappings can be retired. */
        AgxkmdDeferredFileCleanupKick(devCtx);
    }
}

/*
 * Attempt the Fault/Timeout firmware recovery from the passive ISR.
 *
 * Returns TRUE only when firmware published a resume, in which case the caller
 * may re-open the completion path. Everything else returns FALSE and the caller
 * keeps the original fail-closed quiesce.
 *
 * Recovery is bounded per D0 cycle. A firmware that keeps faulting is not
 * resumed forever: past the budget the adapter is deliberately left wedged,
 * which is both the safe outcome and a much clearer signal than an ISR that
 * silently loops. This mirrors Asahi's own `DebugFlags::NoGpuRecovery` escape
 * hatch (gpu.rs:1078-1083), which exists precisely so recovery can be taken out
 * of the picture when it is the thing under suspicion. Build with
 * AGXKMD_DISABLE_GPU_RECOVERY=1 to get that behaviour unconditionally.
 */
#ifndef AGXKMD_DISABLE_GPU_RECOVERY
#define AGXKMD_DISABLE_GPU_RECOVERY 0
#endif

/* Enough to survive a bad shader or two per session without letting a fault
 * storm spin. Deliberately small: recovery is not a supported steady state. */
#define AGXKMD_RECOVERY_ATTEMPT_BUDGET 8u
#define AGXKMD_CHANNEL_RECOVERY_ATTEMPT_BUDGET 8u

static NTSTATUS
AgxkmdCompletionTryRecoverFirmware(PAGXKMD_DEVICE_CONTEXT Dev)
{
    AGXKMD_RECOVERY_REPORT report;
    NTSTATUS status;

#if AGXKMD_DISABLE_GPU_RECOVERY
    UNREFERENCED_PARAMETER(Dev);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: GPU recovery disabled at build time; wedging\n");
    return STATUS_NOT_SUPPORTED;
#else
    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Dev->RecoveryAttempts >= AGXKMD_RECOVERY_ATTEMPT_BUDGET) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware recovery budget exhausted after %lu "
                   "attempts (%lu succeeded); wedging fail-closed\n",
                   (ULONG)Dev->RecoveryAttempts,
                   (ULONG)Dev->RecoverySuccesses);
        return STATUS_DEVICE_BUSY;
    }
    Dev->RecoveryAttempts++;
    status = AgxkmdRecoveryHaltResume(Dev, &report);
    if (!NT_SUCCESS(status))
        return status;
    Dev->RecoverySuccesses++;
    return STATUS_SUCCESS;
#endif
}

static NTSTATUS
AgxkmdCompletionTryRecoverChannel(PAGXKMD_DEVICE_CONTEXT Dev,
                                  uint32_t PipeType,
                                  uint64_t QueueInfoDva,
                                  uint32_t EventValue)
{
    NTSTATUS status;

    if (Dev == NULL || QueueInfoDva == 0 ||
        Dev->ChannelRecoveryAttempts >=
            AGXKMD_CHANNEL_RECOVERY_ATTEMPT_BUDGET) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: ChannelError recovery budget unavailable; "
                   "wedging fail-closed\n");
        return Dev == NULL ? STATUS_INVALID_PARAMETER : STATUS_DEVICE_BUSY;
    }
    Dev->ChannelRecoveryAttempts++;
    status = AgxkmdRecoveryRecoverChannel(
        Dev, PipeType, QueueInfoDva, EventValue);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: ChannelError recovery failed for pipe %lu "
                   "QueueInfo 0x%llx: 0x%08lx\n",
                   (ULONG)PipeType, (unsigned long long)QueueInfoDva,
                   (ULONG)status);
        return status;
    }
    Dev->ChannelRecoverySuccesses++;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
               "AppleAgxGpu: ChannelError recovery consumed for pipe %lu "
               "QueueInfo 0x%llx\n",
               (ULONG)PipeType, (unsigned long long)QueueInfoDva);
    return STATUS_SUCCESS;
}

static VOID
AgxkmdCompletionCaptureApplyFailure(
    const struct ntasi_agx_event_channel_live *Live,
    const struct ntasi_agx_event_drain_transaction *Event,
    enum apple_agx_gpu_completion_apply_failure_stage Stage,
    int FailureRc,
    struct apple_agx_gpu_completion_apply_failure_v1 *Record)
{
    uint32_t liveRptr = 0;
    uint32_t liveWptr = 0;

    if (Live == NULL || Event == NULL || Record == NULL ||
        Stage == APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_NONE ||
        Record->failure_stage !=
            APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_NONE)
        return;
    RtlZeroMemory(Record, sizeof(*Record));
    Record->owner0_slot = APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_NO_SLOT;
    Record->owner1_slot = APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_NO_SLOT;
    Record->queue_record_slot =
        APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_NO_SLOT;
    Record->failure_stage = (uint32_t)Stage;
    Record->failure_rc = (int32_t)FailureRc;
    Record->drain_entry_offset = Event->entry_offset;
    Record->drain_transaction_state = Event->state;
    Record->drain_result_kind = (uint32_t)Event->result.kind;
    Record->drain_ring_count = Event->ring_count;
    Record->drain_message_size = Event->message_size;
    Record->drain_before_rptr = Event->before_rptr;
    Record->drain_before_wptr = Event->before_wptr;
    Record->drain_after_rptr = Event->after_rptr;
    Record->drain_pending_count = Event->pending_count;
    Record->drain_published_wptr = Event->published_wptr;
    if (Live->state.data != NULL &&
        Live->state.size >= NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t)) {
        RtlCopyMemory(&liveRptr,
                      Live->state.data + NTASI_AGX_CHANSTATE_RPTR,
                      sizeof(liveRptr));
        RtlCopyMemory(&liveWptr,
                      Live->state.data + NTASI_AGX_CHANSTATE_WPTR,
                      sizeof(liveWptr));
        Record->drain_live_rptr = liveRptr;
        Record->drain_live_wptr = liveWptr;
        Record->drain_live_state_valid = 1u;
    }
}

static VOID
AgxkmdCompletionCaptureOwnerFailure(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_event_completion_owner_failure *Failure,
    struct apple_agx_gpu_completion_apply_failure_v1 *Record)
{
    const struct ntasi_agx_event_completion_owner_match *owner0;
    const struct ntasi_agx_event_completion_owner_match *owner1;

    /* Caller holds SubmissionLock, which freezes both portable owner records
     * and their platform completion-pointer side table for this scalar copy. */
    if (Dev == NULL || Failure == NULL || Record == NULL ||
        Failure->reason ==
            NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_NONE)
        return;
    Record->action_token = Failure->action_token;
    Record->owner_failure_reason = Failure->reason;
    Record->action_queue_id = Failure->action_queue_id;
    Record->action_queue_generation = Failure->action_queue_generation;
    Record->action_kind = Failure->action_kind;
    Record->action_fault = Failure->action_fault;
    Record->token_match_count = Failure->token_match_count;

    owner0 = &Failure->matches[0];
    Record->owner0_token = owner0->token;
    Record->owner0_slot = owner0->slot;
    Record->owner0_state = owner0->state;
    Record->owner0_queue_id = owner0->queue_id;
    Record->owner0_queue_generation = owner0->queue_generation;
    Record->owner0_succeeded = owner0->succeeded;
    Record->owner0_fault = owner0->fault;
    Record->owner0_pointer_present =
        owner0->slot < NTASI_AGX_SUBMISSION_OWNER_MAX &&
        Dev->SubmissionOwnerPointers[owner0->slot] != NULL ? 1u : 0u;

    owner1 = &Failure->matches[1];
    Record->owner1_token = owner1->token;
    Record->owner1_slot = owner1->slot;
    Record->owner1_state = owner1->state;
    Record->owner1_queue_id = owner1->queue_id;
    Record->owner1_queue_generation = owner1->queue_generation;
    Record->owner1_succeeded = owner1->succeeded;
    Record->owner1_fault = owner1->fault;
    Record->owner1_pointer_present =
        owner1->slot < NTASI_AGX_SUBMISSION_OWNER_MAX &&
        Dev->SubmissionOwnerPointers[owner1->slot] != NULL ? 1u : 0u;

    Record->queue_record_slot = Failure->queue_record_slot;
    Record->queue_record_state = Failure->queue_record_state;
    Record->queue_record_queue_id = Failure->queue_record_queue_id;
    Record->queue_record_queue_generation =
        Failure->queue_record_queue_generation;
    Record->queue_record_pipe_mask = Failure->queue_record_pipe_mask;
    Record->queue_record_pipe_done_mask =
        Failure->queue_record_pipe_done_mask;
    Record->queue_record_fault = Failure->queue_record_fault;
    Record->queue_record_out_sync_count =
        Failure->queue_record_out_sync_count;
    for (uint32_t pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        Record->queue_record_target_stamp[pipe] =
            Failure->queue_record_target_stamp[pipe];
}

static VOID
AgxkmdCompletionPublishFailure(
    PAGXKMD_DEVICE_CONTEXT Dev,
    struct apple_agx_gpu_completion_failure_v1 *Failure,
    enum apple_agx_gpu_completion_poison_reason PoisonReason,
    NTSTATUS PoisonStatus, int32_t PoisonRc, NTSTATUS RecoveryStatus,
    BOOLEAN OutcomeObserved, BOOLEAN OutcomeSucceeded,
    enum ntasi_agx_queue_fault OutcomeFault, NTSTATUS DispatcherStatus,
    NTSTATUS BoundaryStatus)
{
    if (Dev == NULL || Failure == NULL)
        return;
    Failure->poison_reason = (uint32_t)PoisonReason;
    Failure->poison_status = (int32_t)PoisonStatus;
    Failure->poison_rc = PoisonRc;
    Failure->recovery_status = (int32_t)RecoveryStatus;
    Failure->outcome_succeeded = OutcomeObserved ?
        (OutcomeSucceeded ? 1u : 0u) :
        APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;
    Failure->outcome_fault = OutcomeObserved ?
        (uint32_t)OutcomeFault :
        APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;
    Failure->dispatcher_status = (int32_t)DispatcherStatus;
    Failure->boundary_status = (int32_t)BoundaryStatus;
    AgxkmdPublishCompletionFailureTelemetry(Dev, Failure);
}

/* ==========================================================================
 * DIRQL ISR -> PASSIVE work item split
 *
 * The ASC-v4 mailbox line is level-triggered with no mailbox-local ack
 * register: reading I2A RECV0/RECV1 is what drains one FIFO entry and is the
 * ONLY thing that deasserts the line -- exactly as Linux apple-mailbox and
 * m1n1 do. That drain is pure MMIO and is therefore legal (and mandatory) at
 * DIRQL: deferring it to a work item would leave the line asserted and the
 * ISR would re-enter at DIRQL forever, starving the very work item that was
 * supposed to service it.
 *
 * Everything downstream of the drain -- RTKit system messages, pool
 * allocation, UAT mapping -- needs PASSIVE_LEVEL. So the ISR captures raw
 * messages into Dev->MailboxRing and the work item replays them.
 *
 * (Handling this interrupt passively is not an option: see the long comment
 * on WdfInterruptCreate in device.c. KMDF connects a passive interrupt with
 * Irql = SynchronizeIrql = PASSIVE_LEVEL, which the kernel only accepts for
 * secondary/GPIO interrupts whose translated Level really is PASSIVE_LEVEL.)
 * ========================================================================== */

VOID
AgxkmdMailboxRingReset(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev == NULL)
        return;
    (VOID)InterlockedExchange(&Dev->MailboxRingHead, 0);
    (VOID)InterlockedExchange(&Dev->MailboxRingTail, 0);
    (VOID)InterlockedExchange(&Dev->MailboxRingOverflow, 0);
    Dev->MailboxReplayActive = FALSE;
    Dev->MailboxReplayConsumed = FALSE;
    RtlZeroMemory(&Dev->MailboxReplayMessage,
                  sizeof(Dev->MailboxReplayMessage));
}

/*
 * Is the ASC transport safe to READ AT ALL?
 *
 * ntasi_asc_can_receive() is not defensive and must not become so -- it is
 * on the hot receive path of every AppleRtkit consumer:
 *
 *   return (transport->ops.mailbox_read32(transport->opaque,
 *                                         transport->hw->i2a_control) & ...
 *
 * On a transport that was never initialised, or one that
 * AgxkmdRtkitPlatformShutdown() zeroed, `ops.mailbox_read32` is a NULL
 * function pointer and `hw` is a NULL struct pointer. Calling it at DIRQL is
 * an immediate, unrecoverable fault -- and 0.6.0.0 could reach exactly that
 * state, because the ISR's own guard called ntasi_asc_can_receive() BEFORE it
 * tested AscCpuStarted.
 *
 * Two independent facts must hold before any I2A MMIO is legal:
 *
 *   1. the transport is initialised (ntasi_asc_init_variant ran, which is
 *      the only thing that ever sets `hw`), and
 *   2. the ASC CPU was started by THIS driver, which is the only state in
 *      which the GFX power domain containing the ASC aperture is guaranteed
 *      up. NEEDS-HARDWARE.md SS9 and AppleAgxGpuTelemetry.h both record the
 *      consequence of getting that wrong: "the ASC aperture is inside the
 *      GFX domain ... reading it unpowered takes an SError rather than
 *      returning a value".
 */
static BOOLEAN
AgxkmdAscTransportReadable(PAGXKMD_DEVICE_CONTEXT Dev)
{
    return Dev != NULL && Dev->HardwarePresent &&
           Dev->AscCpuStarted && Dev->GpuPower.active &&
           Dev->AscMailboxBase != NULL &&
           Dev->AscHw == &ntasi_asc_hw_v4 &&
           Dev->AscTransport.hw != NULL &&
           Dev->AscTransport.ops.mailbox_read32 != NULL &&
           Dev->AscTransport.ops.mailbox_read64 != NULL;
}

/*
 * Diag-query probe: is at least one ASC message sitting in the I2A hardware
 * FIFO right now? On a machine whose mailbox interrupt never asserts
 * (isr_entries stays 0 while firmware demonstrably runs), a PENDING answer
 * after a submission is a firmware message -- most importantly an RX
 * doorbell -- that no code path will ever service.
 *
 * ONE status-register read behind exactly the guards the ISR itself uses:
 * transport initialised, ASC started, GFX power up, and no replay window
 * open (mid-window the accessors answer from memory, which would be a
 * different measurement). Consumes nothing; ntasi_asc_can_receive is a read
 * of i2a_control with no side effects. PASSIVE_LEVEL, diag ioctl only.
 */
uint32_t
AgxkmdDiagMailboxPendingSample(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev == NULL || Dev->MailboxReplayActive ||
        !AgxkmdAscTransportReadable(Dev))
        return AGXKMD_DIAG_MBX_NOT_SAMPLED;
    return ntasi_asc_can_receive(&Dev->AscTransport) ?
        AGXKMD_DIAG_MBX_PENDING : AGXKMD_DIAG_MBX_EMPTY;
}

/* DIRQL producer. Returns FALSE when the ring is full, which the ISR reports
 * as overflow rather than silently dropping a protocol message. */
static BOOLEAN
AgxkmdMailboxRingPush(PAGXKMD_DEVICE_CONTEXT Dev,
                      const struct ntasi_asc_message *Message)
{
    LONG tail = Dev->MailboxRingTail;
    LONG head = Dev->MailboxRingHead;
    LONG next = (tail + 1) % (LONG)AGXKMD_MAILBOX_RING_CAPACITY;

    if (next == head)
        return FALSE;
    Dev->MailboxRing[tail] = *Message;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Dev->MailboxRingTail, next);
    return TRUE;
}

/* PASSIVE consumer. */
BOOLEAN
AgxkmdMailboxRingPop(PAGXKMD_DEVICE_CONTEXT Dev,
                     struct ntasi_asc_message *Message)
{
    LONG head;
    LONG tail;

    if (Dev == NULL || Message == NULL)
        return FALSE;
    head = Dev->MailboxRingHead;
    tail = Dev->MailboxRingTail;
    if (head == tail)
        return FALSE;
    KeMemoryBarrier();
    *Message = Dev->MailboxRing[head];
    (VOID)InterlockedExchange(
        &Dev->MailboxRingHead,
        (head + 1) % (LONG)AGXKMD_MAILBOX_RING_CAPACITY);
    return TRUE;
}

static BOOLEAN
AgxkmdMailboxRingPending(PAGXKMD_DEVICE_CONTEXT Dev)
{
    LONG head;
    LONG tail;

    if (Dev == NULL)
        return FALSE;
    head = InterlockedCompareExchange(&Dev->MailboxRingHead, 0, 0);
    tail = InterlockedCompareExchange(&Dev->MailboxRingTail, 0, 0);
    return head != tail;
}

/*
 * Feed the RTKit runtime exactly one message that the ISR already lifted off
 * the hardware FIFO.
 *
 * The replay window makes rtkit.c's I2A accessors answer from
 * MailboxReplayMessage for the duration of one service call, so the shared
 * runtime is used completely unmodified and its A2I (send) path still goes
 * straight to MMIO.
 */
static int
AgxkmdMailboxServiceOne(PAGXKMD_DEVICE_CONTEXT Dev,
                        struct ntasi_asc_message *ApplicationMessage)
{
    int rc;

    if (!AgxkmdMailboxRingPop(Dev, &Dev->MailboxReplayMessage))
        return NTASI_RTKIT_RUNTIME_NO_MESSAGE;
    Dev->MailboxReplayConsumed = FALSE;
    Dev->MailboxReplayActive = TRUE;
    rc = ntasi_agx_rtkit_transport_service(&Dev->RtkitTransport,
                                            ApplicationMessage);
    Dev->MailboxReplayActive = FALSE;
    Dev->MailboxReplayConsumed = FALSE;
    return rc;
}

BOOLEAN
AgxkmdEvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(device);
    uint32_t serviceCount;
    BOOLEAN queued = FALSE;

    /*
     * COUNTED FIRST, BEFORE EVERY GUARD BELOW.
     *
     * This is the one fact nothing else in the driver can supply: whether AIC
     * line 1146 ever asserts. AgxkmdEvtDeviceD0EntryPostInterruptsEnabled
     * records that IoConnectInterruptEx ACCEPTED the interrupt, which is a
     * statement about the connect call and not about delivery -- and this
     * machine has a documented case of exactly that gap on another device.
     * An ISR that fires and is then rejected by any guard below must still
     * count as fired, so this runs before all of them. InterlockedIncrement
     * on non-paged device context memory is legal at DIRQL and cannot fail.
     *
     * A NULL device context cannot be counted anywhere, but it also cannot be
     * this bug: the context is created with the WDFDEVICE and outlives every
     * interrupt connection.
     */
    if (devCtx != NULL)
        InterlockedIncrement(&devCtx->DiagIsrEntries);

    /*
     * Runs at DIRQL. Nothing here may allocate, map, or touch RTKit state:
     * the only permitted work is the MMIO drain that deasserts the line.
     *
     * EVERY SOFTWARE-STATE TEST COMES BEFORE THE FIRST MMIO ACCESS, AND THAT
     * ORDER IS LOAD-BEARING. Until 0.7.0.0 this guard called
     * ntasi_asc_can_receive() -- which dereferences transport->hw and calls
     * transport->ops.mailbox_read32 -- as part of the SAME condition that
     * was supposed to protect it, and tested AscCpuStarted twenty lines
     * later. On the fail-open start path both of those pointers are NULL and
     * the ASC aperture's power domain has been gated back off, so the first
     * assertion of this line was a DIRQL fault. Do not reorder these.
     *
     * MailboxReplayActive is checked because the work item's replay window
     * makes rtkit.c's I2A accessors answer from memory rather than MMIO --
     * draining "the FIFO" through them mid-window would consume the replayed
     * message instead of a hardware one. The window is only open across a
     * single ntasi_agx_rtkit_transport_service() call, and the line is level
     * triggered, so declining here costs one immediate re-entry, not a lost
     * interrupt.
     */
    if (MessageID != 0 || devCtx == NULL || devCtx->MailboxReplayActive ||
        !AgxkmdAscTransportReadable(devCtx))
        return FALSE;
    if (!ntasi_asc_can_receive(&devCtx->AscTransport))
        return FALSE;

    /* Once poisoned, never re-enter RTKit or Event parsing. Firmware can
     * still assert the exclusive level line before D0 teardown stops ASC,
     * so consume only the bounded raw FIFO tail to keep the interrupt from
     * storming while the adapter remains fail-closed. */
    if (InterlockedCompareExchange(
            &devCtx->CompletionPathPoisoned, 0, 0) != 0) {
        for (serviceCount = 0;
             serviceCount < AGXKMD_MAILBOX_SERVICE_LIMIT &&
             ntasi_asc_can_receive(&devCtx->AscTransport);
             serviceCount++) {
            struct ntasi_asc_message discarded;

            if (ntasi_asc_receive(&devCtx->AscTransport, &discarded) !=
                NTASI_ASC_OK)
                break;
        }
        InterlockedIncrement(&devCtx->DiagIsrClaims);
        return TRUE;
    }
    if (!devCtx->FirmwareBooted || !devCtx->RtkitInitialized ||
        !devCtx->AscCpuStarted)
        return FALSE;

    for (serviceCount = 0;
         serviceCount < AGXKMD_MAILBOX_SERVICE_LIMIT &&
         ntasi_asc_can_receive(&devCtx->AscTransport);
         serviceCount++) {
        struct ntasi_asc_message message;

        if (ntasi_asc_receive(&devCtx->AscTransport, &message) !=
            NTASI_ASC_OK)
            break;
        if (!AgxkmdMailboxRingPush(devCtx, &message)) {
            /* Losing a message desynchronizes the RTKit protocol. Report it
             * instead of dropping it silently; the work item poisons. */
            (VOID)InterlockedExchange(&devCtx->MailboxRingOverflow, 1);
            break;
        }
        InterlockedIncrement(&devCtx->DiagIsrMessages);
        queued = TRUE;
    }
    /* Exhausting this DIRQL budget is backpressure, not corruption.  The ASC
     * line is level-triggered, so a FIFO that is still non-empty will invoke
     * this ISR again; the ring deliberately retains several complete bursts
     * while the PASSIVE owner consumes them.  MailboxRingOverflow is reserved
     * for AgxkmdMailboxRingPush() actually refusing a message.  Treating a
     * post-budget can_receive sample as overflow poisoned healthy adapters
     * under ordinary present traffic even though no message had been lost. */
    if (!queued && InterlockedCompareExchange(
                       &devCtx->MailboxRingOverflow, 0, 0) == 0)
        return FALSE;
    /* Publish work before asking KMDF for a callback.  Queue requests may be
     * coalesced while its internal DPC/callback is already outstanding; the
     * active sole consumer observes Pending and drains the combined batch. */
    (VOID)InterlockedExchange(&devCtx->MailboxWorkPending, 1);
    InterlockedIncrement(&devCtx->DiagIsrWorkItemQueues);
    WdfInterruptQueueWorkItemForIsr(Interrupt);
    InterlockedIncrement(&devCtx->DiagIsrClaims);
    return TRUE;
}

VOID
AgxkmdEvtInterruptWorkItem(_In_ WDFINTERRUPT Interrupt,
                            _In_ WDFOBJECT AssociatedObject)
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(device);
    struct ntasi_agx_event_drain_transaction *event = NULL;
    struct ntasi_agx_event_completion_transaction *completion = NULL;
    struct ntasi_agx_event_completion_transaction *completionScratch = NULL;
    struct ntasi_agx_event_completion_owner_failure ownerFailureDiagnostic;
    struct apple_agx_gpu_completion_failure_v1 completionFailure;
    struct apple_agx_gpu_completion_apply_failure_v1 applyFailureTelemetry;
    uint32_t serviceCount;
    BOOLEAN terminalEventObserved = FALSE;
    enum apple_agx_gpu_completion_poison_reason poisonReason =
        APPLE_AGX_GPU_COMPLETION_POISON_NONE;
    NTSTATUS poisonStatus = STATUS_SUCCESS;
    int32_t poisonRc = 0;
    NTSTATUS recoveryStatus = STATUS_NOT_SUPPORTED;
    NTSTATUS dispatcherStatus = STATUS_NOT_FOUND;
    NTSTATUS boundaryStatus = STATUS_NOT_FOUND;
    NTSTATUS mailboxWorkLockStatus;
    BOOLEAN outcomeObserved = FALSE;
    BOOLEAN outcomeSucceeded = TRUE;
    enum ntasi_agx_queue_fault outcomeFault = NTASI_AGX_QUEUE_FAULT_NONE;

    UNREFERENCED_PARAMETER(AssociatedObject);
    RtlZeroMemory(&ownerFailureDiagnostic, sizeof(ownerFailureDiagnostic));
    RtlZeroMemory(&completionFailure, sizeof(completionFailure));
    RtlZeroMemory(&applyFailureTelemetry, sizeof(applyFailureTelemetry));
    completionFailure.outcome_succeeded =
        APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;
    completionFailure.outcome_fault =
        APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;

    /* Counted before every guard below, same rule as the ISR: a drain that is
     * entered and then declines to interpret anything (poisoned, not booted,
     * overflowed) is a different fact from a drain that never ran. */
    if (devCtx != NULL)
        InterlockedIncrement(&devCtx->DiagInterruptWorkItemEntries);

    /* Runs at PASSIVE_LEVEL. AutomaticSerialization is deliberately disabled
     * for the interrupt, so KMDF may reuse this callback while an earlier one
     * is still draining. Serialize the complete transaction explicitly: a
     * second prepare of the same rptr would otherwise reach DRAIN_ADVANCE after
     * the first callback moved it and report the misleading numeric -5. */
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (devCtx == NULL || !devCtx->HardwarePresent)
        return;
    if (InterlockedCompareExchange(
            &devCtx->MailboxWorkOwner, 1, 0) != 0) {
        /* Never park another system worker behind the sole consumer.  The
         * owner performs a stable-empty handoff before returning. */
        (VOID)InterlockedExchange(&devCtx->MailboxWorkPending, 1);
        return;
    }
    mailboxWorkLockStatus = WdfWaitLockAcquire(devCtx->MailboxWorkLock, NULL);
    if (!NT_SUCCESS(mailboxWorkLockStatus)) {
        (VOID)InterlockedExchange(&devCtx->MailboxWorkOwner, 0);
        return;
    }

drain_owned:
    (VOID)InterlockedExchange(&devCtx->MailboxWorkPending, 0);
    if (InterlockedCompareExchange(
            &devCtx->CompletionPathPoisoned, 0, 0) != 0) {
        AgxkmdMailboxRingReset(devCtx);
        goto done;
    }
    if (InterlockedCompareExchange(&devCtx->MailboxRingOverflow, 0, 0) != 0)
        AGXKMD_GOTO_POISON(
            APPLE_AGX_GPU_COMPLETION_POISON_MAILBOX_OVERFLOW,
            STATUS_DEVICE_CONFIGURATION_ERROR, 1);
    if (!devCtx->FirmwareBooted || !devCtx->RtkitInitialized ||
        !devCtx->AscCpuStarted) {
        AgxkmdMailboxRingReset(devCtx);
        goto done;
    }
    {
        NTSTATUS initStatus =
            AgxkmdFirmwareObserveDeviceControlInitialize(devCtx);

        if (initStatus != STATUS_SUCCESS && initStatus != STATUS_PENDING)
            AGXKMD_GOTO_POISON(
                APPLE_AGX_GPU_COMPLETION_POISON_DEVICE_CONTROL,
                initStatus, initStatus);
    }

    event = (struct ntasi_agx_event_drain_transaction *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*event), AGXKMD_EVENT_DRAIN_POOL_TAG);
    completion =
        (struct ntasi_agx_event_completion_transaction *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*completion),
            AGXKMD_EVENT_DRAIN_POOL_TAG);
    completionScratch =
        (struct ntasi_agx_event_completion_transaction *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*completionScratch),
            AGXKMD_EVENT_DRAIN_POOL_TAG);
    if (event == NULL || completion == NULL || completionScratch == NULL)
        AGXKMD_GOTO_POISON(
            APPLE_AGX_GPU_COMPLETION_POISON_ALLOCATION,
            STATUS_INSUFFICIENT_RESOURCES,
            (event == NULL ? 1 : 0) | (completion == NULL ? 2 : 0) |
                (completionScratch == NULL ? 4 : 0));

    for (serviceCount = 0; serviceCount < AGXKMD_MAILBOX_SERVICE_LIMIT;
         serviceCount++) {
        struct ntasi_asc_message applicationMessage;
        int rc = AgxkmdMailboxServiceOne(devCtx, &applicationMessage);

        if (rc == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            goto observe_init;
        if (rc == NTASI_RTKIT_RUNTIME_OK)
            continue;
        if (rc != NTASI_RTKIT_RUNTIME_APP_MESSAGE ||
            applicationMessage.endpoint != NTASI_AGX_EP_FIRMWARE ||
            !ntasi_agx_msg_is_rx_doorbell(applicationMessage.payload))
            AGXKMD_GOTO_POISON(
                APPLE_AGX_GPU_COMPLETION_POISON_RTKIT_MESSAGE,
                STATUS_DEVICE_CONFIGURATION_ERROR, rc);

        for (;;) {
            struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
            struct ntasi_agx_event_channel_live live;
            PAGXKMD_INITDATA_ALLOCATION sharedRecord;
            const struct ntasi_agx_initdata_channel_layout_entry *channel;
            NTSTATUS status;
            BOOLEAN terminalEvent;
            BOOLEAN channelRecoveryCandidate = FALSE;
            uint32_t channelPipeType = 0;
            uint32_t channelEventValue = 0;
            uint64_t channelQueueInfoDva = 0;
            BOOLEAN holdQueueBoundaryForChannel = FALSE;

            RtlZeroMemory(&live, sizeof(live));
            rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
            if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_CHANNEL_LAYOUT,
                    STATUS_DEVICE_CONFIGURATION_ERROR, rc);
            sharedRecord = &devCtx->InitdataAllocations[
                NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
            channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_EVENT];
            if (!devCtx->InitdataGraphReady ||
                !devCtx->InitdataPublishedToFirmware ||
                devCtx->EventMemory == NULL ||
                !devCtx->EventMemoryPublished ||
                channel->ring_access !=
                    NTASI_AGX_INITDATA_CHANNEL_RING_SHARED ||
                !sharedRecord->PrimaryMapped ||
                sharedRecord->Backing.CpuAddress == NULL ||
                sharedRecord->Backing.CacheType == MmCached ||
                channel->ring_offset > sharedRecord->Backing.Size ||
                channel->ring_size > sharedRecord->Backing.Size -
                                         channel->ring_offset ||
                channel->state_offset > sharedRecord->Backing.Size ||
                channel->state_size > sharedRecord->Backing.Size -
                                          channel->state_offset ||
                sharedRecord->PrimaryDva >
                    UINT64_MAX - channel->ring_offset ||
                sharedRecord->PrimaryDva >
                    UINT64_MAX - channel->state_offset)
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_SHARED_BACKING,
                    STATUS_DEVICE_CONFIGURATION_ERROR, 0);
            live.channel = NTASI_AGX_CHAN_EVENT;
            live.ring.data = (uint8_t *)sharedRecord->Backing.CpuAddress +
                             channel->ring_offset;
            live.ring.size = channel->ring_size;
            live.ring.dva = sharedRecord->PrimaryDva + channel->ring_offset;
            live.state.data = (uint8_t *)sharedRecord->Backing.CpuAddress +
                              channel->state_offset;
            live.state.size = channel->state_size;
            live.state.dva = sharedRecord->PrimaryDva + channel->state_offset;
            /* The drain's `firmware_stamps` view is the array observed_stamp
             * is read from. Bind it to the SHARED stamps -- the array the
             * per-slot stamp_dva points firmware at and Asahi reads
             * completion state from (event.rs:161) -- NOT the fw-private
             * array, whose cached CPU alias returned firmware-internal or
             * stale values here until 0.11.0.0. */
            status = AgxkmdEventMemoryPrepareCompletionRead(
                devCtx, devCtx->EventMemory, &live.firmware_stamps);
            if (!NT_SUCCESS(status))
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_STAMP_PREPARE,
                    status, status);

            KeMemoryBarrier();
            RtlZeroMemory(event, sizeof(*event));
            /* Counted around the only place the Event channel is ever read.
             * `polls` says the ring was looked at; `events` says something was
             * in it. Zero events with non-zero polls is a firmware that never
             * posted a completion; zero polls is a drain that never ran. */
            InterlockedIncrement(&devCtx->DiagEventDrainPolls);
            rc = ntasi_agx_event_drain_prepare(
                &ntasi_agx_ver_g14x, &live, event);
            if (rc == NTASI_AGX_EVENT_DRAIN_ERR_EMPTY)
                break;
            /* Every decoded Event is its own failure transaction. A normal
             * completion earlier in this same mailbox batch must not leak its
             * outcome/status into a later malformed or terminal Event. */
            RtlZeroMemory(&completionFailure, sizeof(completionFailure));
            completionFailure.outcome_succeeded =
                APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;
            completionFailure.outcome_fault =
                APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;
            poisonReason = APPLE_AGX_GPU_COMPLETION_POISON_NONE;
            poisonStatus = STATUS_SUCCESS;
            poisonRc = 0;
            recoveryStatus = STATUS_NOT_SUPPORTED;
            dispatcherStatus = STATUS_NOT_FOUND;
            boundaryStatus = STATUS_NOT_FOUND;
            outcomeObserved = FALSE;
            outcomeSucceeded = TRUE;
            outcomeFault = NTASI_AGX_QUEUE_FAULT_NONE;
            InterlockedIncrement(&devCtx->DiagEventDrainEvents);
            if (rc != NTASI_AGX_EVENT_DRAIN_OK)
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_EVENT_DECODE,
                    STATUS_DEVICE_CONFIGURATION_ERROR, rc);
            rc = ntasi_agx_event_drain_interpret(
                &ntasi_agx_ver_g14x, &live, event);
            if (rc != NTASI_AGX_EVENT_DRAIN_OK)
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_EVENT_DECODE,
                    STATUS_DEVICE_CONFIGURATION_ERROR, rc);

            RtlZeroMemory(completion, sizeof(*completion));
            terminalEvent =
                event->result.kind == NTASI_AGX_EVENT_FAULT ||
                event->result.kind == NTASI_AGX_EVENT_TIMEOUT ||
                event->result.kind == NTASI_AGX_EVENT_CHANNEL_ERROR;
#if AGXKMD_DEBUG_IGNORE_TIMEOUT
            /* A/B: the firmware posts a TIMEOUT for the present copy's slot
             * within a second, yet the copy's stamp reaches its target. If
             * the completion is real and merely late, ignoring the timeout
             * should let the fence signal and vkcube present. Diagnostic
             * only: faults and channel errors stay terminal. */
            if (event->result.kind == NTASI_AGX_EVENT_TIMEOUT) {
                (VOID)InterlockedIncrement(&devCtx->DiagIgnoredTimeouts);
                terminalEvent = FALSE;
            }
#endif
            holdQueueBoundaryForChannel =
                event->result.kind == NTASI_AGX_EVENT_CHANNEL_ERROR;
            if (terminalEvent) {
                uint32_t termKind =
                    event->result.kind == NTASI_AGX_EVENT_FAULT ? 1u :
                    event->result.kind == NTASI_AGX_EVENT_TIMEOUT ? 2u : 3u;
                enum apple_agx_gpu_completion_poison_reason termReason =
                    termKind == 1u ?
                        APPLE_AGX_GPU_COMPLETION_POISON_TERMINAL_FAULT :
                    termKind == 2u ?
                        APPLE_AGX_GPU_COMPLETION_POISON_TERMINAL_TIMEOUT :
                        APPLE_AGX_GPU_COMPLETION_POISON_TERMINAL_CHANNEL_ERROR;

                AGXKMD_RECORD_POISON(
                    termReason,
                    termKind == 2u ? STATUS_IO_TIMEOUT :
                                     STATUS_DEVICE_HARDWARE_ERROR,
                    event->result.kind);
                completionFailure.terminal_kind = termKind;
                completionFailure.terminal_pipe_type =
                    event->result.channel_pipe_type;
                completionFailure.terminal_slot =
                    event->result.channel_event_slot;
                completionFailure.terminal_value =
                    event->result.channel_event_value;
                completionFailure.terminal_observed_stamp =
                    event->result.channel_observed_stamp;
                completionFailure.terminal_timeout_slot =
                    event->result.timeout_slot;
                /* G14X fault registers, sampled NOW -- recovery resumes the
                 * firmware moments later and the halt-time state is gone. */
                if (devCtx->SgxBase != NULL &&
                    devCtx->SgxLength >= 0xd8d0u) {
                    ULONG64 faultInfo = READ_REGISTER_ULONG64(
                        (volatile ULONG64 *)(devCtx->SgxBase + 0xd8c0u));
                    ULONG64 faultAddress = READ_REGISTER_ULONG64(
                        (volatile ULONG64 *)(devCtx->SgxBase + 0xd8c8u));

                    completionFailure.fault_info = (uint64_t)faultInfo;
                    completionFailure.fault_address = (uint64_t)faultAddress;
                    InterlockedExchange64(
                        &devCtx->DiagTermFaultInfo, (LONG64)faultInfo);
                    InterlockedExchange64(
                        &devCtx->DiagTermFaultAddr, (LONG64)faultAddress);
                }
                /* v12: sticky-record the terminal event so the fault that wedges
                 * the adapter (FirmwareBooted=FALSE) can be named without a
                 * kernel debugger. kind: 1=FAULT, 2=TIMEOUT, 3=CHANNEL_ERROR. */
                (VOID)InterlockedIncrement(&devCtx->DiagTermEventCount);
                InterlockedExchange(&devCtx->DiagTermEventKind, (LONG)termKind);
                InterlockedExchange(&devCtx->DiagTermEventPipeType,
                                     (LONG)event->result.channel_pipe_type);
                InterlockedExchange(&devCtx->DiagTermEventSlot,
                                     (LONG)event->result.channel_event_slot);
                InterlockedExchange(&devCtx->DiagTermEventValue,
                                     (LONG)event->result.channel_event_value);
                InterlockedExchange(&devCtx->DiagTermEventObservedStamp,
                                     (LONG)event->result.channel_observed_stamp);
                InterlockedExchange(&devCtx->DiagTermEventTimeoutSlot,
                                     (LONG)event->result.timeout_slot);
                /*
                 * v15: sample the queue's notifier threshold and workqueue
                 * rings HERE, while the queue is still published.
                 *
                 * AgxkmdQueueMemoryDiagSample refuses an unpublished runtime,
                 * and the driver resolves this very submission moments from
                 * now -- after which teardown unpublishes the queue and every
                 * later probe reads all-zero with Sampled == 0, i.e. NOT
                 * MEASURED. Without this capture the two readings that decide
                 * "did firmware withhold the fragment's completion?" (Asahi's
                 * notifier threshold gate, queue/mod.rs:284-330) and "did
                 * firmware ever consume the fragment work item?" (the per-pipe
                 * ring rptr/doneptr vs the CPU wptr) are unobservable after a
                 * fault, which is the only time they matter.
                 *
                 * PASSIVE_LEVEL here (asserted at the top of this work item)
                 * and no submission lock is held yet, so taking QueueLock is
                 * safe and cannot invert against the SubmissionLock acquired
                 * below. Sampled stays 0 unless the sample actually ran.
                 */
                {
                    /* Prefer the RENDER's queue. Honeykrisp follows every
                     * render with a compute copy on a DIFFERENT queue, and
                     * that copy overwrites DiagLastSubmit.QueueId -- so using
                     * DiagLastSubmit here sampled the compute queue and
                     * reported the render's TA/3D rings as empty even though
                     * the vertex had run. Fall back to the last submit only
                     * when no render has been seen at all. */
                    uint32_t termQueueId =
                        devCtx->DiagLastRender.QueueId != 0 ?
                            devCtx->DiagLastRender.QueueId :
                            devCtx->DiagLastSubmit.QueueId;

                    /* Pool-allocated, never stack: this runs on the completion
                     * work item's stack on EVERY fault/timeout, and the sample
                     * struct grew to ~0.6 KiB (QueueInfoWords/RingStateWords/
                     * buffer-manager fields). A large local this deep in the
                     * fault path is a kernel-stack-overflow (KiKernelStackException)
                     * candidate -- keep the fault path's stack footprint tiny. */
                    AGXKMD_QUEUE_MEMORY_DIAG_SAMPLE *termSample =
                        (AGXKMD_QUEUE_MEMORY_DIAG_SAMPLE *)ExAllocatePool2(
                            POOL_FLAG_NON_PAGED, sizeof(*termSample),
                            AGXKMD_COMPLETION_POOL_TAG);
                    if (termQueueId >= 1u &&
                        termQueueId <= AGXKMD_MAX_QUEUES &&
                        termSample != NULL) {
                        WdfWaitLockAcquire(devCtx->QueueLock, NULL);
                        if (devCtx->QueueMemory[termQueueId - 1u] != NULL) {
                            if (NT_SUCCESS(AgxkmdQueueMemoryDiagSample(
                                    devCtx,
                                    devCtx->QueueMemory[termQueueId - 1u],
                                    termSample))) {
                                uint32_t pipe;

                                for (pipe = 0;
                                     pipe < NTASI_AGX_G14X_PIPE_COUNT;
                                     pipe++) {
                                    InterlockedExchange(
                                        &devCtx->DiagTermEventWqGpuDoneptr[pipe],
                                        (LONG)termSample->WqGpuDoneptr[pipe]);
                                    InterlockedExchange(
                                        &devCtx->DiagTermEventWqGpuRptr[pipe],
                                        (LONG)termSample->WqGpuRptr[pipe]);
                                    InterlockedExchange(
                                        &devCtx->DiagTermEventWqCpuWptr[pipe],
                                        (LONG)termSample->WqCpuWptr[pipe]);
                                }
                                InterlockedExchange(
                                    &devCtx->DiagTermEventWqSampled,
                                    (LONG)termSample->WqSampled);
                                InterlockedExchange64(
                                    &devCtx->DiagTermEventThreshold,
                                    (LONG64)termSample->Threshold);
                                InterlockedExchange(
                                    &devCtx->DiagTermEventNotifierGeneration,
                                    (LONG)termSample->NotifierGeneration);
                                InterlockedExchange(
                                    &devCtx->DiagTermEventNotifierCurCount,
                                    (LONG)termSample->NotifierCurCount);
                                InterlockedExchange(
                                    &devCtx->DiagTermEventQueueId,
                                    (LONG)termQueueId);
                                /* Published last: a reader that sees a
                                 * non-zero Sampled sees a complete record. */
                                InterlockedExchange(
                                    &devCtx->DiagTermEventQueueSampled,
                                    (LONG)termSample->NotifierSampled);
                            }
                        }
                        WdfWaitLockRelease(devCtx->QueueLock);
                    }
                    if (termSample != NULL)
                        ExFreePool(termSample);
                }
            }
            status = AgxkmdCompletionAcquireSubmissionBoundary(
                devCtx, terminalEvent);
            boundaryStatus = status;
            if (!NT_SUCCESS(status))
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_SUBMISSION_BOUNDARY,
                    status, status);
            WdfSpinLockAcquire(devCtx->SubmissionLock);
            if (holdQueueBoundaryForChannel &&
                event->result.channel_event_slot <
                    NTASI_AGX_QUEUE_EVENT_SLOTS &&
                event->result.channel_pipe_type <
                    NTASI_AGX_QUEUE_PIPE_COUNT) {
                const struct ntasi_agx_queue_slot_state *slot =
                    &devCtx->SubmissionStore.slots[
                        event->result.channel_event_slot];

                /* Capture the QueueInfo DVA before event completion applies
                 * the owner fault and releases the event slot. Queue backing
                 * remains stable because QueueLock is held through the
                 * RecoverChannel transaction. */
                if (slot->in_use && slot->queue_id > 0 &&
                    slot->queue_id <= AGXKMD_MAX_QUEUES &&
                    slot->pipe == event->result.channel_pipe_type) {
                    channelPipeType = event->result.channel_pipe_type;
                    channelEventValue = event->result.channel_event_value;
                    channelQueueInfoDva = devCtx->QueueInfoDva[
                        slot->queue_id - 1u][channelPipeType];
                    channelRecoveryCandidate = channelQueueInfoDva != 0;
                }
            }
            rc = ntasi_agx_event_completion_prepare_diagnostic(
                event, &devCtx->SubmissionStore,
                &devCtx->SubmissionOwners, completion, completionScratch,
                &ownerFailureDiagnostic);
            if (rc != NTASI_AGX_EVENT_COMPLETION_OK)
                AgxkmdCompletionCaptureApplyFailure(
                    &live, event,
                    APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_PREPARE,
                    rc, &applyFailureTelemetry);
            if (rc == NTASI_AGX_EVENT_COMPLETION_ERR_OWNER)
                AgxkmdCompletionCaptureOwnerFailure(
                    devCtx, &ownerFailureDiagnostic,
                    &applyFailureTelemetry);
            if (terminalEvent) {
                completionFailure.terminal_fired_count =
                    completion->fired_count;
                completionFailure.terminal_fired_stamp0 =
                    completion->fired_count > 0 ?
                        completion->observed_stamp[0] : 0;
                InterlockedExchange(&devCtx->DiagTermEventFiredCount,
                                     (LONG)completion->fired_count);
                InterlockedExchange(&devCtx->DiagTermEventFiredStamp0,
                                     (LONG)(completion->fired_count > 0 ?
                                            completion->observed_stamp[0] : 0));
            }
            if (rc == NTASI_AGX_EVENT_COMPLETION_OK) {
                /* A hardware event must never revoke a host-only PREPARED
                 * transaction. That recovery needs QueueLock-owned backing;
                 * reject it instead of orphaning the Windows runtime. */
                for (uint32_t action = 0;
                     action < completion->action_count; action++) {
                    if (completion->actions[action].kind ==
                        NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT) {
                        rc = NTASI_AGX_EVENT_COMPLETION_ERR_STATE;
                        break;
                    }
                }
            }
            if (rc != NTASI_AGX_EVENT_COMPLETION_OK &&
                applyFailureTelemetry.failure_stage ==
                    APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_NONE)
                AgxkmdCompletionCaptureApplyFailure(
                    &live, event,
                    APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_PREPARE,
                    rc, &applyFailureTelemetry);
            if (rc == NTASI_AGX_EVENT_COMPLETION_OK) {
                rc = ntasi_agx_event_completion_apply(
                    event, &devCtx->SubmissionStore,
                    &devCtx->SubmissionOwners, completion);
                if (rc != NTASI_AGX_EVENT_COMPLETION_OK)
                    AgxkmdCompletionCaptureApplyFailure(
                        &live, event,
                        APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_APPLY,
                        rc, &applyFailureTelemetry);
            }
            if (rc == NTASI_AGX_EVENT_COMPLETION_OK) {
                /* Ledger mutation is now irreversible. Publish rptr only
                 * after it succeeds; any failure beyond here poisons the
                 * adapter rather than replaying an already-applied event. */
                KeMemoryBarrier();
                rc = ntasi_agx_event_drain_advance(
                    &ntasi_agx_ver_g14x, &live, event);
                KeMemoryBarrier();
                if (rc != NTASI_AGX_EVENT_DRAIN_OK)
                    AgxkmdCompletionCaptureApplyFailure(
                        &live, event,
                        APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_DRAIN_ADVANCE,
                        rc, &applyFailureTelemetry);
            }
            WdfSpinLockRelease(devCtx->SubmissionLock);
            if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
                AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_COMPLETION_APPLY,
                    STATUS_DEVICE_CONFIGURATION_ERROR, rc);
            }
            rc = ntasi_agx_event_drain_commit(event);
            if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
                AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_EVENT_COMMIT,
                    STATUS_DEVICE_CONFIGURATION_ERROR, rc);
            }
            if (terminalEvent && !holdQueueBoundaryForChannel) {
                /* Fault/Timeout recovery stops new async hardware publication
                 * before dropping the boundary that made every existing token
                 * discoverable. ChannelError stays live while its exact
                 * QueueInfo owner is recovered below. */
                (VOID)InterlockedExchange(
                    &devCtx->CompletionPathPoisoned, 1);
                devCtx->FirmwareBooted = FALSE;
            }
            /* Queue aliases are stable after ledger commit. Keep the async
             * publication barrier until every retained outcome has consumed
             * its exact hardware token, so no failed-submit helper can steal
             * an older global outcome without finishing that context tail.
             * ChannelError also keeps QueueLock held because RecoverChannel
             * names queue backing that must not be destroyed concurrently. */
            if (!holdQueueBoundaryForChannel)
                AgxkmdCompletionReleaseQueueBoundary(devCtx);
            /* TRUE: this is the only dispatch that follows a firmware Event
             * that was drained, interpreted and applied. The two below run
             * after a host-manufactured queue_fail_all and are labelled as
             * such. */
            dispatcherStatus =
                AgxkmdCompletionDispatchAllHardwareOutcomesLocked(devCtx,
                    TRUE, &outcomeObserved, &outcomeSucceeded, &outcomeFault);
            status = dispatcherStatus;
            if (!NT_SUCCESS(dispatcherStatus)) {
                if (holdQueueBoundaryForChannel)
                    AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                AGXKMD_GOTO_POISON(
                    APPLE_AGX_GPU_COMPLETION_POISON_OUTCOME_DISPATCH,
                    dispatcherStatus, dispatcherStatus);
            }

            if (holdQueueBoundaryForChannel) {
                /* Asahi's ChannelError path recovers only the owning channel;
                 * other queues remain usable when firmware consumes the
                 * command. If the exact owner or command path is unavailable,
                 * fail the remaining live work before quiescing so no output
                 * fence can wait forever. */
                recoveryStatus = channelRecoveryCandidate ?
                    AgxkmdCompletionTryRecoverChannel(
                        devCtx, channelPipeType, channelQueueInfoDva,
                        channelEventValue) : STATUS_NOT_FOUND;
                InterlockedExchange(&devCtx->DiagTermEventRecoverRc,
                                    (LONG)recoveryStatus);
                if (NT_SUCCESS(recoveryStatus)) {
                    AgxkmdCompletionReleaseQueueBoundary(devCtx);
                    AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                    AgxkmdCompletionPublishFailure(
                        devCtx, &completionFailure, poisonReason,
                        poisonStatus, poisonRc, recoveryStatus,
                        outcomeObserved, outcomeSucceeded, outcomeFault,
                        dispatcherStatus, boundaryStatus);
                    AgxkmdAsyncSubmissionKick(devCtx);
                    continue;
                }

                WdfSpinLockAcquire(devCtx->SubmissionLock);
                ntasi_agx_queue_fail_all(
                    &devCtx->SubmissionStore,
                    NTASI_AGX_QUEUE_FAULT_RESET);
                WdfSpinLockRelease(devCtx->SubmissionLock);
                dispatcherStatus =
                    AgxkmdCompletionDispatchAllHardwareOutcomesLocked(
                        devCtx, FALSE, NULL, NULL, NULL);
                status = dispatcherStatus;
                terminalEventObserved = TRUE;
                (VOID)InterlockedExchange(
                    &devCtx->CompletionPathPoisoned, 1);
                devCtx->FirmwareBooted = FALSE;
                AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                AgxkmdAsyncSubmissionKick(devCtx);
                if (!NT_SUCCESS(dispatcherStatus))
                    AGXKMD_GOTO_POISON(
                        APPLE_AGX_GPU_COMPLETION_POISON_CHANNEL_OUTCOME_DISPATCH,
                        dispatcherStatus, dispatcherStatus);
                goto quiesce;
            }

            AgxkmdCompletionReleaseAsyncBoundary(devCtx);
            if (terminalEvent)
                AgxkmdAsyncSubmissionKick(devCtx);
            if (terminalEvent) {
                /*
                 * Fault/Timeout output is terminal and every hardware-live
                 * queue has been failed, so user waits cannot hang from here
                 * on. Now try to bring the firmware back rather than wedging
                 * the adapter until reboot.
                 *
                 * Fault and Timeout are recoverable with Asahi's fw_status
                 * halt/resume handshake (gpu.rs:1058-1091, and both
                 * handle_fault/handle_timeout call it).
                 */
                {
                    recoveryStatus =
                        AgxkmdCompletionTryRecoverFirmware(devCtx);
                    InterlockedExchange(&devCtx->DiagTermEventRecoverRc,
                                        (LONG)recoveryStatus);
                    if (!NT_SUCCESS(recoveryStatus)) {
                        terminalEventObserved = TRUE;
                        goto quiesce;
                    }
                }
                /*
                 * Firmware accepted the resume. Re-open the completion path so
                 * the remaining mailbox tail is serviced normally instead of
                 * being discarded. Every pre-fault queue stays failed and must
                 * be recreated by user mode; only the adapter survives.
                 */
                devCtx->FirmwareBooted = TRUE;
                (VOID)InterlockedExchange(
                    &devCtx->CompletionPathPoisoned, 0);
                AgxkmdCompletionPublishFailure(
                    devCtx, &completionFailure, poisonReason,
                    poisonStatus, poisonRc, recoveryStatus,
                    outcomeObserved, outcomeSucceeded, outcomeFault,
                    dispatcherStatus, boundaryStatus);
                continue;
            }
        }
    }
    /* Only an actual producer-ring refusal poisons.  DIRQL budget exhaustion
     * leaves the level IRQ asserted and is serviced by another ISR pass; a
     * pending hardware FIFO by itself says nothing about message loss. */
    if (InterlockedCompareExchange(&devCtx->MailboxRingOverflow, 0, 0) != 0)
        AGXKMD_GOTO_POISON(
            APPLE_AGX_GPU_COMPLETION_POISON_MAILBOX_OVERFLOW,
            STATUS_DEVICE_CONFIGURATION_ERROR, 2);
    goto observe_init;

observe_init:
    /* The firmware may publish the DeviceControl rptr before or while its
     * notification is drained. Re-read after servicing this mailbox batch so
     * either ordering completes the asynchronous boot token. */
    {
        NTSTATUS initStatus =
            AgxkmdFirmwareObserveDeviceControlInitialize(devCtx);

        if (initStatus != STATUS_SUCCESS && initStatus != STATUS_PENDING)
            AGXKMD_GOTO_POISON(
                APPLE_AGX_GPU_COMPLETION_POISON_DEVICE_CONTROL,
                initStatus, initStatus);
    }
    goto done;

quiesce:
    (VOID)InterlockedExchange(&devCtx->CompletionPathPoisoned, 1);
    devCtx->FirmwareBooted = FALSE;
    AgxkmdCompletionPublishFailure(
        devCtx, &completionFailure, poisonReason, poisonStatus, poisonRc,
        recoveryStatus, outcomeObserved, outcomeSucceeded, outcomeFault,
        dispatcherStatus, boundaryStatus);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: terminal Event outcome drained; firmware "
               "recovery failed, adapter quiesced\n");
    goto drain_mailbox_tail;

poison:
    if (poisonReason == APPLE_AGX_GPU_COMPLETION_POISON_NONE)
        AGXKMD_RECORD_POISON(
            APPLE_AGX_GPU_COMPLETION_POISON_OUTCOME_DISPATCH,
            STATUS_DEVICE_CONFIGURATION_ERROR, 0);
    (VOID)InterlockedExchange(&devCtx->CompletionPathPoisoned, 1);
    devCtx->FirmwareBooted = FALSE;
    /* Protocol/ledger tamper is not allowed to strand already accepted work.
     * Convert every hardware-live record to a retained TRANSPORT outcome and
     * drive the same exact-once output/async-tail dispatcher. Host-only
     * PREPARED work remains outside firmware ownership and is resolved by its
     * ordinary async cleanup after FirmwareBooted becomes false. */
    {
        NTSTATUS poisonBoundaryStatus =
            AgxkmdCompletionAcquireSubmissionBoundary(devCtx, TRUE);
        NTSTATUS drainStatus =
            STATUS_DEVICE_CONFIGURATION_ERROR;

        if (boundaryStatus == STATUS_NOT_FOUND)
            boundaryStatus = poisonBoundaryStatus;
        if (NT_SUCCESS(poisonBoundaryStatus)) {
            WdfSpinLockAcquire(devCtx->SubmissionLock);
            ntasi_agx_queue_fail_all(
                &devCtx->SubmissionStore,
                NTASI_AGX_QUEUE_FAULT_TRANSPORT);
            WdfSpinLockRelease(devCtx->SubmissionLock);
            AgxkmdCompletionReleaseQueueBoundary(devCtx);
            drainStatus =
                AgxkmdCompletionDispatchAllHardwareOutcomesLocked(devCtx,
                    FALSE, &outcomeObserved, &outcomeSucceeded, &outcomeFault);
            AgxkmdCompletionReleaseAsyncBoundary(devCtx);
            AgxkmdAsyncSubmissionKick(devCtx);
        } else {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: poison recovery boundary retained after "
                       "0x%08lx\n", (ULONG)poisonBoundaryStatus);
        }

        if (dispatcherStatus == STATUS_NOT_FOUND)
            dispatcherStatus = drainStatus;

        if (!NT_SUCCESS(drainStatus))
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: poison outcome drain retained after "
                       "0x%08lx\n", (ULONG)drainStatus);
    }
    AgxkmdCompletionPublishFailure(
        devCtx, &completionFailure, poisonReason, poisonStatus, poisonRc,
        recoveryStatus, outcomeObserved, outcomeSucceeded, outcomeFault,
        dispatcherStatus, boundaryStatus);
    if (applyFailureTelemetry.failure_stage !=
        APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_NONE)
        AgxkmdPublishCompletionApplyFailureTelemetry(
            devCtx, &applyFailureTelemetry);
    /* The adapter is now unusable, but ASC may have queued more messages
     * behind the one that proved the protocol violation. Discard only the
     * already-asserted bounded FIFO tail so this exclusive level line cannot
     * become an interrupt storm while PnP performs orderly shutdown. */
drain_mailbox_tail:
    /* Discard whatever the ISR already captured, then the still-asserted
     * bounded hardware tail behind it.
     *
     * The MMIO half is conditional for the same reason the ISR's is: this
     * label is reachable from the MailboxRingOverflow test, which runs
     * BEFORE the AscCpuStarted test, so the transport here is not
     * necessarily initialised or its aperture powered. Dropping the captured
     * ring is always safe and is the part that matters. */
    AgxkmdMailboxRingReset(devCtx);
    for (serviceCount = 0;
         serviceCount < AGXKMD_MAILBOX_SERVICE_LIMIT &&
         AgxkmdAscTransportReadable(devCtx) &&
         ntasi_asc_can_receive(&devCtx->AscTransport);
         serviceCount++) {
        struct ntasi_asc_message discarded;

        if (ntasi_asc_receive(&devCtx->AscTransport, &discarded) !=
            NTASI_ASC_OK)
            break;
    }
    if (!terminalEventObserved)
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: poisoned fail-closed mailbox/Event "
                   "completion path\n");
done:
    if (completionScratch != NULL) {
        RtlSecureZeroMemory(completionScratch, sizeof(*completionScratch));
        ExFreePoolWithTag(completionScratch, AGXKMD_EVENT_DRAIN_POOL_TAG);
        completionScratch = NULL;
    }
    if (completion != NULL) {
        RtlSecureZeroMemory(completion, sizeof(*completion));
        ExFreePoolWithTag(completion, AGXKMD_EVENT_DRAIN_POOL_TAG);
        completion = NULL;
    }
    if (event != NULL) {
        RtlSecureZeroMemory(event, sizeof(*event));
        ExFreePoolWithTag(event, AGXKMD_EVENT_DRAIN_POOL_TAG);
        event = NULL;
    }

    /* Release sole-consumer ownership before the final pending check.  A
     * reused callback either observes Owner==1, sets Pending and returns, or
     * wins Owner==0 and waits on MailboxWorkLock.  If nobody won and work is
     * visible, this callback atomically reclaims ownership and drains another
     * full batch without a scheduling gap. */
    (VOID)InterlockedExchange(&devCtx->MailboxWorkOwner, 0);
    KeMemoryBarrier();
    if (InterlockedCompareExchange(
            &devCtx->CompletionPathPoisoned, 0, 0) == 0 &&
        devCtx->FirmwareBooted && devCtx->RtkitInitialized &&
        devCtx->AscCpuStarted &&
        (InterlockedCompareExchange(
             &devCtx->MailboxWorkPending, 0, 0) != 0 ||
         AgxkmdMailboxRingPending(devCtx)) &&
        InterlockedCompareExchange(
            &devCtx->MailboxWorkOwner, 1, 0) == 0) {
        RtlZeroMemory(&ownerFailureDiagnostic,
                      sizeof(ownerFailureDiagnostic));
        RtlZeroMemory(&completionFailure, sizeof(completionFailure));
        RtlZeroMemory(&applyFailureTelemetry,
                      sizeof(applyFailureTelemetry));
        completionFailure.outcome_succeeded =
            APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;
        completionFailure.outcome_fault =
            APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED;
        terminalEventObserved = FALSE;
        poisonReason = APPLE_AGX_GPU_COMPLETION_POISON_NONE;
        poisonStatus = STATUS_SUCCESS;
        poisonRc = 0;
        recoveryStatus = STATUS_NOT_SUPPORTED;
        dispatcherStatus = STATUS_NOT_FOUND;
        boundaryStatus = STATUS_NOT_FOUND;
        outcomeObserved = FALSE;
        outcomeSucceeded = TRUE;
        outcomeFault = NTASI_AGX_QUEUE_FAULT_NONE;
        goto drain_owned;
    }
    WdfWaitLockRelease(devCtx->MailboxWorkLock);
}
