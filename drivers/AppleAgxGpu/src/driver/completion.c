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
#define AGXKMD_MAILBOX_SERVICE_LIMIT 1024u

_Static_assert((int)NTASI_AGX_QUEUE_SYNC_BINARY ==
                   (int)NTASI_KMD_SYNCOBJ_BINARY,
               "binary completion kind drift");
_Static_assert((int)NTASI_AGX_QUEUE_SYNC_TIMELINE ==
                   (int)NTASI_KMD_SYNCOBJ_TIMELINE,
               "timeline completion kind drift");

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

static NTSTATUS
AgxkmdCompletionDispatchNextOutcomeInternal(
    PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN *OutSucceeded,
    enum ntasi_agx_queue_fault *OutFault, uint64_t *OutHardwareToken)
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
    if (outcome.out_sync_count != 0 &&
        ntasi_kmd_syncobj_output_signal_many(
            &Dev->SyncStore, outputs, outcome.out_sync_count) !=
            NTASI_KMD_SYNCOBJ_OK) {
        /* Owner is already TERMINAL, but the queue outcome is retained.
         * Retrying this dispatcher is therefore lossless. */
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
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
                NTASI_KMD_SYNCOBJ_OK)
            Dev->DeferredSyncDestroyMask &= ~bit;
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
        Dev, OutSucceeded, OutFault, NULL);
}

static NTSTATUS
AgxkmdCompletionDispatchAllHardwareOutcomesLocked(
    PAGXKMD_DEVICE_CONTEXT Dev)
{
    for (;;) {
        BOOLEAN succeeded;
        enum ntasi_agx_queue_fault fault;
        uint64_t hardwareToken;
        NTSTATUS status = AgxkmdCompletionDispatchNextOutcomeInternal(
            Dev, &succeeded, &fault, &hardwareToken);

        if (status == STATUS_NOT_FOUND)
            return STATUS_SUCCESS;
        if (!NT_SUCCESS(status))
            return status;
        status = AgxkmdAsyncSubmissionCompleteHardwareLocked(
            Dev, hardwareToken, succeeded, fault,
            succeeded ? STATUS_SUCCESS : AgxkmdHardwareOutcomeStatus(fault));
        if (!NT_SUCCESS(status)) {
            DbgPrintEx(
                DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxGpu: async hardware-tail completion failed for "
                "token 0x%llx: 0x%08lx\n", hardwareToken, (ULONG)status);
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

static BOOLEAN
AgxkmdCompletionTryRecoverFirmware(PAGXKMD_DEVICE_CONTEXT Dev)
{
    AGXKMD_RECOVERY_REPORT report;
    NTSTATUS status;

#if AGXKMD_DISABLE_GPU_RECOVERY
    UNREFERENCED_PARAMETER(Dev);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: GPU recovery disabled at build time; wedging\n");
    return FALSE;
#else
    if (Dev->RecoveryAttempts >= AGXKMD_RECOVERY_ATTEMPT_BUDGET) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware recovery budget exhausted after %lu "
                   "attempts (%lu succeeded); wedging fail-closed\n",
                   (ULONG)Dev->RecoveryAttempts,
                   (ULONG)Dev->RecoverySuccesses);
        return FALSE;
    }
    Dev->RecoveryAttempts++;
    status = AgxkmdRecoveryHaltResume(Dev, &report);
    if (!NT_SUCCESS(status))
        return FALSE;
    Dev->RecoverySuccesses++;
    return TRUE;
#endif
}

static BOOLEAN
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
        return FALSE;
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
        return FALSE;
    }
    Dev->ChannelRecoverySuccesses++;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
               "AppleAgxGpu: ChannelError recovery consumed for pipe %lu "
               "QueueInfo 0x%llx\n",
               (ULONG)PipeType, (unsigned long long)QueueInfoDva);
    return TRUE;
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
        queued = TRUE;
    }
    /* A non-empty level FIFO that could not be drained within a strict bound
     * is a wedged or hostile firmware peer. */
    if (ntasi_asc_can_receive(&devCtx->AscTransport))
        (VOID)InterlockedExchange(&devCtx->MailboxRingOverflow, 1);
    if (!queued && InterlockedCompareExchange(
                       &devCtx->MailboxRingOverflow, 0, 0) == 0)
        return FALSE;
    WdfInterruptQueueWorkItemForIsr(Interrupt);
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
    uint32_t serviceCount;
    BOOLEAN terminalEventObserved = FALSE;

    UNREFERENCED_PARAMETER(AssociatedObject);

    /* Runs at PASSIVE_LEVEL, one instance at a time per WDFINTERRUPT, which
     * is the same mutual exclusion the previous passive ISR had. */
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (devCtx == NULL || !devCtx->HardwarePresent)
        return;
    if (InterlockedCompareExchange(
            &devCtx->CompletionPathPoisoned, 0, 0) != 0) {
        AgxkmdMailboxRingReset(devCtx);
        return;
    }
    if (InterlockedCompareExchange(&devCtx->MailboxRingOverflow, 0, 0) != 0)
        goto poison;
    if (!devCtx->FirmwareBooted || !devCtx->RtkitInitialized ||
        !devCtx->AscCpuStarted) {
        AgxkmdMailboxRingReset(devCtx);
        return;
    }
    {
        NTSTATUS initStatus =
            AgxkmdFirmwareObserveDeviceControlInitialize(devCtx);

        if (initStatus != STATUS_SUCCESS && initStatus != STATUS_PENDING)
            goto poison;
    }

    event = (struct ntasi_agx_event_drain_transaction *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*event), AGXKMD_EVENT_DRAIN_POOL_TAG);
    completion =
        (struct ntasi_agx_event_completion_transaction *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*completion),
            AGXKMD_EVENT_DRAIN_POOL_TAG);
    if (event == NULL || completion == NULL)
        goto poison;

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
            goto poison;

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
            if (ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) !=
                NTASI_AGX_INITDATA_G14X_V13_5_OK)
                goto poison;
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
                goto poison;
            live.channel = NTASI_AGX_CHAN_EVENT;
            live.ring.data = (uint8_t *)sharedRecord->Backing.CpuAddress +
                             channel->ring_offset;
            live.ring.size = channel->ring_size;
            live.ring.dva = sharedRecord->PrimaryDva + channel->ring_offset;
            live.state.data = (uint8_t *)sharedRecord->Backing.CpuAddress +
                              channel->state_offset;
            live.state.size = channel->state_size;
            live.state.dva = sharedRecord->PrimaryDva + channel->state_offset;
            status = AgxkmdEventMemoryPrepareFirmwareRead(
                devCtx, devCtx->EventMemory, &live.firmware_stamps);
            if (!NT_SUCCESS(status))
                goto poison;

            KeMemoryBarrier();
            RtlZeroMemory(event, sizeof(*event));
            rc = ntasi_agx_event_drain_prepare(
                &ntasi_agx_ver_g14x, &live, event);
            if (rc == NTASI_AGX_EVENT_DRAIN_ERR_EMPTY)
                break;
            if (rc != NTASI_AGX_EVENT_DRAIN_OK ||
                ntasi_agx_event_drain_interpret(
                    &ntasi_agx_ver_g14x, &live, event) !=
                    NTASI_AGX_EVENT_DRAIN_OK)
                goto poison;

            RtlZeroMemory(completion, sizeof(*completion));
            terminalEvent =
                event->result.kind == NTASI_AGX_EVENT_FAULT ||
                event->result.kind == NTASI_AGX_EVENT_TIMEOUT ||
                event->result.kind == NTASI_AGX_EVENT_CHANNEL_ERROR;
            holdQueueBoundaryForChannel =
                event->result.kind == NTASI_AGX_EVENT_CHANNEL_ERROR;
            status = AgxkmdCompletionAcquireSubmissionBoundary(
                devCtx, terminalEvent);
            if (!NT_SUCCESS(status))
                goto poison;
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
            rc = ntasi_agx_event_completion_prepare(
                event, &devCtx->SubmissionStore,
                &devCtx->SubmissionOwners, completion);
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
            if (rc == NTASI_AGX_EVENT_COMPLETION_OK)
                rc = ntasi_agx_event_completion_apply(
                    event, &devCtx->SubmissionStore,
                    &devCtx->SubmissionOwners, completion);
            if (rc == NTASI_AGX_EVENT_COMPLETION_OK) {
                /* Ledger mutation is now irreversible. Publish rptr only
                 * after it succeeds; any failure beyond here poisons the
                 * adapter rather than replaying an already-applied event. */
                KeMemoryBarrier();
                rc = ntasi_agx_event_drain_advance(
                    &ntasi_agx_ver_g14x, &live, event);
                KeMemoryBarrier();
            }
            WdfSpinLockRelease(devCtx->SubmissionLock);
            if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
                AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                goto poison;
            }
            if (ntasi_agx_event_drain_commit(event) !=
                NTASI_AGX_EVENT_DRAIN_OK) {
                AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                goto poison;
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
            status =
                AgxkmdCompletionDispatchAllHardwareOutcomesLocked(devCtx);
            if (!NT_SUCCESS(status)) {
                if (holdQueueBoundaryForChannel)
                    AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                goto poison;
            }

            if (holdQueueBoundaryForChannel) {
                /* Asahi's ChannelError path recovers only the owning channel;
                 * other queues remain usable when firmware consumes the
                 * command. If the exact owner or command path is unavailable,
                 * fail the remaining live work before quiescing so no output
                 * fence can wait forever. */
                if (channelRecoveryCandidate &&
                    AgxkmdCompletionTryRecoverChannel(
                        devCtx, channelPipeType, channelQueueInfoDva,
                        channelEventValue)) {
                    AgxkmdCompletionReleaseQueueBoundary(devCtx);
                    AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                    AgxkmdAsyncSubmissionKick(devCtx);
                    continue;
                }

                WdfSpinLockAcquire(devCtx->SubmissionLock);
                ntasi_agx_queue_fail_all(
                    &devCtx->SubmissionStore,
                    NTASI_AGX_QUEUE_FAULT_RESET);
                WdfSpinLockRelease(devCtx->SubmissionLock);
                status = AgxkmdCompletionDispatchAllHardwareOutcomesLocked(
                    devCtx);
                terminalEventObserved = TRUE;
                (VOID)InterlockedExchange(
                    &devCtx->CompletionPathPoisoned, 1);
                devCtx->FirmwareBooted = FALSE;
                AgxkmdCompletionReleaseQueueBoundary(devCtx);
                AgxkmdCompletionReleaseAsyncBoundary(devCtx);
                AgxkmdAsyncSubmissionKick(devCtx);
                if (!NT_SUCCESS(status))
                    goto poison;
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
                if (!AgxkmdCompletionTryRecoverFirmware(devCtx)) {
                    terminalEventObserved = TRUE;
                    goto quiesce;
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
                continue;
            }
        }
    }
    /*
     * A non-empty level FIFO that cannot be drained within a strict bound is
     * treated as a wedged/hostile firmware peer. The ISR, not this work
     * item, is the thing that observes that condition (it owns the hardware
     * FIFO now), so the flag it raised is what is tested here. Re-reading
     * live I2A_CONTROL from here would instead poison the adapter for the
     * perfectly ordinary case of firmware posting a NEW message between the
     * ISR's drain and this loop finishing.
     */
    if (InterlockedCompareExchange(&devCtx->MailboxRingOverflow, 0, 0) != 0)
        goto poison;
    goto observe_init;

observe_init:
    /* The firmware may publish the DeviceControl rptr before or while its
     * notification is drained. Re-read after servicing this mailbox batch so
     * either ordering completes the asynchronous boot token. */
    {
        NTSTATUS initStatus =
            AgxkmdFirmwareObserveDeviceControlInitialize(devCtx);

        if (initStatus != STATUS_SUCCESS && initStatus != STATUS_PENDING)
            goto poison;
    }
    goto done;

quiesce:
    (VOID)InterlockedExchange(&devCtx->CompletionPathPoisoned, 1);
    devCtx->FirmwareBooted = FALSE;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: terminal Event outcome drained; firmware "
               "recovery failed, adapter quiesced\n");
    goto drain_mailbox_tail;

poison:
    (VOID)InterlockedExchange(&devCtx->CompletionPathPoisoned, 1);
    devCtx->FirmwareBooted = FALSE;
    /* Protocol/ledger tamper is not allowed to strand already accepted work.
     * Convert every hardware-live record to a retained TRANSPORT outcome and
     * drive the same exact-once output/async-tail dispatcher. Host-only
     * PREPARED work remains outside firmware ownership and is resolved by its
     * ordinary async cleanup after FirmwareBooted becomes false. */
    {
        NTSTATUS boundaryStatus =
            AgxkmdCompletionAcquireSubmissionBoundary(devCtx, TRUE);
        NTSTATUS drainStatus =
            STATUS_DEVICE_CONFIGURATION_ERROR;

        if (NT_SUCCESS(boundaryStatus)) {
            WdfSpinLockAcquire(devCtx->SubmissionLock);
            ntasi_agx_queue_fail_all(
                &devCtx->SubmissionStore,
                NTASI_AGX_QUEUE_FAULT_TRANSPORT);
            WdfSpinLockRelease(devCtx->SubmissionLock);
            AgxkmdCompletionReleaseQueueBoundary(devCtx);
            drainStatus =
                AgxkmdCompletionDispatchAllHardwareOutcomesLocked(devCtx);
            AgxkmdCompletionReleaseAsyncBoundary(devCtx);
            AgxkmdAsyncSubmissionKick(devCtx);
        } else {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: poison recovery boundary retained after "
                       "0x%08lx\n", (ULONG)boundaryStatus);
        }

        if (!NT_SUCCESS(drainStatus))
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: poison outcome drain retained after "
                       "0x%08lx\n", (ULONG)drainStatus);
    }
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
    if (completion != NULL) {
        RtlSecureZeroMemory(completion, sizeof(*completion));
        ExFreePoolWithTag(completion, AGXKMD_EVENT_DRAIN_POOL_TAG);
    }
    if (event != NULL) {
        RtlSecureZeroMemory(event, sizeof(*event));
        ExFreePoolWithTag(event, AGXKMD_EVENT_DRAIN_POOL_TAG);
    }
}
