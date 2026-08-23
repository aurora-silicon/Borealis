/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- QUEUE_CREATE / QUEUE_DESTROY / SUBMIT. See ../../README.md
 * SS4 "Object model" (VM -> queue) and SS4 "Submission" / "Completion".
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

static NTSTATUS
AgxkmdAsyncStatus(int Rc)
{
    switch (Rc) {
    case AGXKMD_ASYNC_OK:
        return STATUS_SUCCESS;
    case AGXKMD_ASYNC_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXKMD_ASYNC_ERR_NOT_FOUND:
        return STATUS_INVALID_HANDLE;
    case AGXKMD_ASYNC_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXKMD_ASYNC_ERR_STALE:
    case AGXKMD_ASYNC_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXKMD_ASYNC_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}

static NTSTATUS
AgxkmdAsyncUnmarkRequest(PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context)
{
    LONG state;
    NTSTATUS status;

    if (Context == NULL || Context->Request == NULL)
        return STATUS_SUCCESS;
    state = InterlockedCompareExchange(&Context->CancelState, 0, 0);
    if (state == AGXKMD_ASYNC_CANCEL_CALLBACK)
        return STATUS_CANCELLED;
    if (state == AGXKMD_ASYNC_CANCEL_OWNED)
        return STATUS_SUCCESS;
    if (state != AGXKMD_ASYNC_CANCEL_MARKED)
        return STATUS_INVALID_DEVICE_STATE;
    status = WdfRequestUnmarkCancelable(Context->Request);
    if (NT_SUCCESS(status)) {
        InterlockedExchange(
            &Context->CancelState, AGXKMD_ASYNC_CANCEL_OWNED);
    } else if (status == STATUS_CANCELLED) {
        InterlockedExchange(
            &Context->CancelState, AGXKMD_ASYNC_CANCEL_CALLBACK);
    }
    return status;
}

static NTSTATUS
AgxkmdAsyncTimestampOne(
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context,
    const struct ntasi_kmd_uapi_timestamp *Timestamp,
    uint64_t *Dva)
{
    struct ntasi_agx_timestamp_reference *reference;
    NTSTATUS status;

    if (Context == NULL || Timestamp == NULL || Dva == NULL)
        return STATUS_INVALID_PARAMETER;
    *Dva = 0;
    if (Timestamp->handle == 0)
        return Timestamp->offset == 0 ? STATUS_SUCCESS :
                                        STATUS_INVALID_PARAMETER;
    if (Context->TimestampRefCount >= AGXKMD_ASYNC_MAX_TIMESTAMP_REFS)
        return STATUS_INSUFFICIENT_RESOURCES;
    reference = &Context->TimestampRefs[Context->TimestampRefCount];
    status = AgxkmdTimestampRetain(
        Context->Dev, Context->TimestampOwnerId,
        Timestamp->handle, reference);
    if (!NT_SUCCESS(status))
        return status;
    Context->TimestampRefCount++;
    status = AgxkmdTimestampResolve(
        Context->Dev, Context->TimestampOwnerId,
        Timestamp->handle, Timestamp->offset, Dva);
    if (!NT_SUCCESS(status)) {
        NTSTATUS releaseStatus = AgxkmdTimestampRelease(
            Context->Dev, reference);
        if (NT_SUCCESS(releaseStatus))
            Context->TimestampRefCount--;
        else
            return releaseStatus;
    }
    return status;
}

static NTSTATUS
AgxkmdAsyncTimestampPrepare(
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context, uint64_t OwnerId)
{
    uint32_t i;

    if (Context == NULL || Context->Plan == NULL || OwnerId == 0)
        return STATUS_INVALID_PARAMETER;
    Context->TimestampOwnerId = OwnerId;
    for (i = 0; i < Context->Plan->hardware_command_count; i++) {
        const struct ntasi_agx_submit_hw_command *command =
            &Context->Plan->commands[i];
        struct ntasi_agx_submission_user_timestamps *resolved =
            &Context->UserTimestamps[i];
        NTSTATUS status;

        if (command->cmd_type == NTASI_KMD_UAPI_CMD_RENDER) {
            const struct ntasi_kmd_uapi_cmd_render *render =
                &command->payload.render;

            status = AgxkmdAsyncTimestampOne(
                Context, &render->ts_vtx.start,
                &resolved->vertex_start_dva);
            if (NT_SUCCESS(status))
                status = AgxkmdAsyncTimestampOne(
                    Context, &render->ts_vtx.end,
                    &resolved->vertex_end_dva);
            if (NT_SUCCESS(status))
                status = AgxkmdAsyncTimestampOne(
                    Context, &render->ts_frag.start,
                    &resolved->fragment_start_dva);
            if (NT_SUCCESS(status))
                status = AgxkmdAsyncTimestampOne(
                    Context, &render->ts_frag.end,
                    &resolved->fragment_end_dva);
        } else if (command->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            const struct ntasi_kmd_uapi_cmd_compute *compute =
                &command->payload.compute;

            status = AgxkmdAsyncTimestampOne(
                Context, &compute->ts.start,
                &resolved->compute_start_dva);
            if (NT_SUCCESS(status))
                status = AgxkmdAsyncTimestampOne(
                    Context, &compute->ts.end,
                    &resolved->compute_end_dva);
        } else {
            status = STATUS_INVALID_PARAMETER;
        }
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdAsyncTimestampReleaseAll(PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context)
{
    uint32_t i;

    if (Context == NULL)
        return STATUS_INVALID_PARAMETER;
    for (i = 0; i < Context->TimestampRefCount; i++) {
        NTSTATUS status;

        if (Context->TimestampRefs[i].active == 0)
            continue;
        status = AgxkmdTimestampRelease(
            Context->Dev, &Context->TimestampRefs[i]);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

static uint32_t
AgxkmdAsyncOutputs(
    const PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context,
    struct ntasi_kmd_syncobj_output Outputs[AGXKMD_MAX_SYNCS_PER_SUBMIT])
{
    uint32_t i;

    for (i = 0; i < Context->Args.out_sync_count; i++) {
        const struct ntasi_kmd_uapi_sync *source =
            &Context->Syncs[Context->Args.in_sync_count + i];

        Outputs[i].kind =
            source->sync_type == NTASI_KMD_UAPI_SYNC_SYNCOBJ ?
                NTASI_KMD_SYNCOBJ_BINARY :
                NTASI_KMD_SYNCOBJ_TIMELINE;
        Outputs[i].handle = source->handle;
        Outputs[i].point = source->timeline_value;
        InterlockedIncrement(
            Outputs[i].kind == NTASI_KMD_SYNCOBJ_BINARY ?
                &Context->Dev->DiagOutputArmBinary :
                &Context->Dev->DiagOutputArmTimeline);
    }
    /*
     * The output arm is gated on output_count != 0 in the async submit
     * worker, so a submission that reaches it with zero outputs arms nothing:
     * the fence is never un-signalled and its submission_refs never rises.
     * Counted here, where the count is actually derived from the ioctl, so
     * "the fence never reached the driver as an output" is measurable rather
     * than inferred from its absence downstream.
     */
    InterlockedIncrement(&Context->Dev->DiagOutputArmCalls);
    return Context->Args.out_sync_count;
}

static BOOLEAN
AgxkmdAsyncRegisterLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
        if (Dev->AsyncContexts[i] != NULL)
            continue;
        Dev->AsyncContexts[i] = Context;
        Context->RegistrySlot = i;
        return TRUE;
    }
    return FALSE;
}

static VOID
AgxkmdAsyncComplete(PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context)
{
    PAGXKMD_DEVICE_CONTEXT dev = Context->Dev;
    WDFREQUEST request = Context->Request;

    WdfSpinLockAcquire(dev->AsyncLock);
    if (Context->RegistrySlot < NTASI_AGX_ASYNC_MAX_SUBMISSIONS &&
        dev->AsyncContexts[Context->RegistrySlot] == Context)
        dev->AsyncContexts[Context->RegistrySlot] = NULL;
    WdfSpinLockRelease(dev->AsyncLock);
    if (request != NULL)
        AgxkmdGetAsyncRequestContext(request)->Submission = NULL;
    if (Context->Plan != NULL)
        ExFreePoolWithTag(Context->Plan, AGXKMD_SUBMIT_PLAN_POOL_TAG);
    if (Context->CmdbufKernel != NULL)
        ExFreePoolWithTag(Context->CmdbufKernel, AGXKMD_SUBMIT_POOL_TAG);
    if (request != NULL) {
        WdfRequestComplete(request, Context->TerminalStatus);
        WdfObjectDereference(request);
    }
    RtlSecureZeroMemory(Context, sizeof(*Context));
    ExFreePoolWithTag(Context, AGXKMD_ASYNC_CONTEXT_POOL_TAG);
    /* A dead file's device-owned teardown record may now be able to retire
     * its queue and mappings.  Queue the passive retry after the registry
     * pointer is gone; the cleanup worker never observes a freed context. */
    AgxkmdDeferredFileCleanupKick(dev);
}

static VOID
AgxkmdAsyncDetachRequest(
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context,
    NTSTATUS CompletionStatus)
{
    WDFREQUEST request;

    if (Context == NULL || Context->Request == NULL ||
        Context->RequestCompleted)
        return;
    request = Context->Request;
    AgxkmdGetAsyncRequestContext(request)->Submission = NULL;
    Context->Request = NULL;
    Context->RequestCompleted = TRUE;
    Context->TerminalStatus = CompletionStatus;
    Context->CleanupPending = TRUE;
    WdfRequestComplete(request, CompletionStatus);
    WdfObjectDereference(request);
}

static VOID
AgxkmdAsyncReapDeferredSyncDestroys(PAGXKMD_DEVICE_CONTEXT Dev)
{
    AgxkmdReapDeferredSyncDestroys(Dev);
}

static BOOLEAN
AgxkmdAsyncTerminal(
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT Context,
    BOOLEAN RequestAlreadyClaimed)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT requestContext;
    struct ntasi_kmd_syncobj_output outputs[AGXKMD_MAX_SYNCS_PER_SUBMIT];
    struct ntasi_agx_async_terminal terminal;
    uint32_t outputCount;
    bool enqueue = false;
    bool wake;
    int rc;
    NTSTATUS status = STATUS_SUCCESS;

    if (!RequestAlreadyClaimed && Context->Request != NULL) {
        status = AgxkmdAsyncUnmarkRequest(Context);
        if (status == STATUS_CANCELLED) {
            Context->CleanupPending = TRUE;
            return FALSE;
        }
        if (!NT_SUCCESS(status)) {
            Context->TerminalStatus = status;
            Context->CleanupPending = TRUE;
            return FALSE;
        }
    }

    outputCount = AgxkmdAsyncOutputs(Context, outputs);
    WdfSpinLockAcquire(Context->Dev->SyncLock);
    WdfSpinLockAcquire(Context->Dev->AsyncLock);
    if (!Context->OutputsTerminated && outputCount != 0) {
        /* Every route by which a fence payload is ever signalled is counted,
         * so "nothing signalled it" is a measured fact and not an absence of
         * instrumentation. */
        InterlockedIncrement(&Context->Dev->DiagOutputSignalCalls);
        rc = ntasi_kmd_syncobj_output_signal_many(
            &Context->Dev->SyncStore, outputs, outputCount);
        if (rc != NTASI_KMD_SYNCOBJ_OK)
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else
            Context->OutputsTerminated = TRUE;
    } else if (outputCount == 0) {
        Context->OutputsTerminated = TRUE;
    }
    if (NT_SUCCESS(status) && !Context->SchedulerTerminated) {
        rc = ntasi_agx_async_finish(
            &Context->Dev->AsyncScheduler, &Context->Dev->AsyncFences,
            Context->Async.submission_token, &terminal);
        if (rc != NTASI_AGX_ASYNC_OK)
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else {
            Context->SchedulerTerminated = TRUE;
            if (terminal.enqueue_passive_worker)
                enqueue = true;
        }
    }
    if (NT_SUCCESS(status) && !Context->AliasesTerminated) {
        rc = agxkmd_async_signal_superseded(
            &Context->Dev->AsyncScheduler, &Context->Dev->AsyncFences,
            &Context->Async, &wake);
        if (rc != AGXKMD_ASYNC_OK)
            status = AgxkmdAsyncStatus(rc);
        else {
            Context->AliasesTerminated = TRUE;
            if (wake)
                enqueue = true;
        }
    }
    if (NT_SUCCESS(status)) {
        rc = agxkmd_async_refresh(
            &Context->Dev->AsyncBridge,
            &Context->Dev->AsyncScheduler, &Context->Dev->AsyncFences,
            &Context->Dev->SyncStore, &wake);
        if (rc != AGXKMD_ASYNC_OK)
            status = AgxkmdAsyncStatus(rc);
        else if (wake)
            enqueue = true;
    }
    WdfSpinLockRelease(Context->Dev->AsyncLock);
    WdfSpinLockRelease(Context->Dev->SyncLock);
    if (!NT_SUCCESS(status)) {
        Context->CleanupPending = TRUE;
        return FALSE;
    }
    AgxkmdAsyncReapDeferredSyncDestroys(Context->Dev);
    status = AgxkmdAsyncTimestampReleaseAll(Context);
    if (!NT_SUCCESS(status)) {
        Context->CleanupPending = TRUE;
        return FALSE;
    }
    if (Context->Request != NULL) {
        requestContext = AgxkmdGetAsyncRequestContext(Context->Request);
        if (InterlockedCompareExchange(
                &requestContext->StopRequested, 0, 0) != 0)
            Context->TerminalStatus = STATUS_CANCELLED;
        if (!RequestAlreadyClaimed && InterlockedCompareExchange(
                &requestContext->StopCompletionClaim, 2, 0) != 0) {
            Context->CleanupPending = TRUE;
            return FALSE;
        }
    }
    Context->CleanupPending = FALSE;
    if (enqueue)
        AgxkmdAsyncSubmissionKick(Context->Dev);
    AgxkmdAsyncComplete(Context);
    return TRUE;
}

VOID
AgxkmdAsyncSubmissionKick(PAGXKMD_DEVICE_CONTEXT Dev)
{
    BOOLEAN enqueue = FALSE;

    if (Dev == NULL || Dev->SubmissionWorkItem == NULL)
        return;
    WdfSpinLockAcquire(Dev->AsyncLock);
    if (!Dev->SubmissionWorkScheduled) {
        Dev->SubmissionWorkScheduled = TRUE;
        enqueue = TRUE;
    } else
        Dev->SubmissionWorkReschedule = TRUE;
    WdfSpinLockRelease(Dev->AsyncLock);
    if (enqueue)
        WdfWorkItemEnqueue(Dev->SubmissionWorkItem);
}

BOOLEAN
AgxkmdAsyncSubmissionPending(PAGXKMD_DEVICE_CONTEXT Dev)
{
    BOOLEAN pending = FALSE;
    uint32_t i;

    if (Dev == NULL)
        return FALSE;
    WdfSpinLockAcquire(Dev->AsyncLock);
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++)
        if (Dev->AsyncContexts[i] != NULL) {
            pending = TRUE;
            break;
        }
    WdfSpinLockRelease(Dev->AsyncLock);
    return pending;
}

BOOLEAN
AgxkmdAsyncSubmissionOwnerPending(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId)
{
    BOOLEAN pending = FALSE;
    uint32_t i;

    if (Dev == NULL || OwnerId == 0)
        return FALSE;
    WdfSpinLockAcquire(Dev->AsyncLock);
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
        PAGXKMD_ASYNC_SUBMISSION_CONTEXT context = Dev->AsyncContexts[i];

        if (context != NULL && context->TimestampOwnerId == OwnerId) {
            pending = TRUE;
            break;
        }
    }
    WdfSpinLockRelease(Dev->AsyncLock);
    return pending;
}

NTSTATUS
AgxkmdAsyncSubmissionCloseOwner(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId)
{
    NTSTATUS status;

    if (Dev == NULL || OwnerId == 0)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->AsyncWorkerLock, NULL);
    if (!NT_SUCCESS(status))
        return status;

    for (;;) {
        PAGXKMD_ASYNC_SUBMISSION_CONTEXT context = NULL;
        struct ntasi_agx_async_terminal terminal;
        BOOLEAN schedulerWake = FALSE;
        BOOLEAN terminalOnly = FALSE;
        uint32_t i;
        int rc = NTASI_AGX_ASYNC_OK;

        RtlZeroMemory(&terminal, sizeof(terminal));
        WdfSpinLockAcquire(Dev->AsyncLock);
        for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
            PAGXKMD_ASYNC_SUBMISSION_CONTEXT candidate =
                Dev->AsyncContexts[i];

            if (candidate == NULL ||
                candidate->TimestampOwnerId != OwnerId ||
                candidate->HardwarePublished)
                continue;
            context = candidate;
            terminalOnly = candidate->CleanupPending ||
                           candidate->SchedulerTerminated;
            if (!terminalOnly) {
                rc = ntasi_agx_async_cancel(
                    &Dev->AsyncScheduler, &Dev->AsyncFences,
                    candidate->Async.submission_token, &terminal);
                if (rc == NTASI_AGX_ASYNC_OK) {
                    candidate->SchedulerTerminated = TRUE;
                    schedulerWake =
                        terminal.enqueue_passive_worker ? TRUE : FALSE;
                    candidate->TerminalStatus = STATUS_CANCELLED;
                    candidate->CleanupPending = TRUE;
                }
            }
            break;
        }
        WdfSpinLockRelease(Dev->AsyncLock);

        if (context == NULL)
            break;
        if (!terminalOnly && rc != NTASI_AGX_ASYNC_OK) {
            status = rc == NTASI_AGX_ASYNC_ERR_BUSY ?
                         STATUS_DEVICE_BUSY : AgxkmdAsyncStatus(rc);
            goto unlock;
        }
        if (!AgxkmdAsyncTerminal(context, FALSE)) {
            status = STATUS_DEVICE_BUSY;
            goto unlock;
        }
        if (schedulerWake)
            AgxkmdAsyncSubmissionKick(Dev);
    }

    status = AgxkmdAsyncSubmissionOwnerPending(Dev, OwnerId) ?
                 STATUS_DEVICE_BUSY : STATUS_SUCCESS;

unlock:
    WdfWaitLockRelease(Dev->AsyncWorkerLock);
    return status;
}

NTSTATUS
AgxkmdAsyncSubmissionCompleteHardwareLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t HardwareToken,
    BOOLEAN Succeeded, enum ntasi_agx_queue_fault Fault,
    NTSTATUS OutcomeStatus)
{
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT context = NULL;
    uint32_t i;

    if (Dev == NULL || HardwareToken == 0 ||
        (Succeeded && Fault != NTASI_AGX_QUEUE_FAULT_NONE) ||
        (!Succeeded && Fault == NTASI_AGX_QUEUE_FAULT_NONE) ||
        (Succeeded && !NT_SUCCESS(OutcomeStatus)) ||
        (!Succeeded && NT_SUCCESS(OutcomeStatus)))
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->AsyncLock);
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
        PAGXKMD_ASYNC_SUBMISSION_CONTEXT candidate =
            Dev->AsyncContexts[i];

        if (candidate != NULL && candidate->HardwarePublished &&
            candidate->HardwareToken == HardwareToken) {
            context = candidate;
            break;
        }
    }
    WdfSpinLockRelease(Dev->AsyncLock);
    if (context == NULL)
        return STATUS_NOT_FOUND;

    /* Completion has already terminalized the queue's one retained output
     * reference. Finish only scheduler aliases/dependencies and passive
     * timestamp/context ownership here. */
    context->OutputsTerminated = TRUE;
    context->TerminalStatus = OutcomeStatus;
    context->CleanupPending = TRUE;
    if (!AgxkmdAsyncTerminal(context, FALSE)) {
        AgxkmdAsyncSubmissionKick(Dev);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdAsyncSubmissionCompleteHardware(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t HardwareToken,
    BOOLEAN Succeeded, enum ntasi_agx_queue_fault Fault,
    NTSTATUS OutcomeStatus)
{
    NTSTATUS status;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->AsyncWorkerLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdAsyncSubmissionCompleteHardwareLocked(
        Dev, HardwareToken, Succeeded, Fault, OutcomeStatus);
    WdfWaitLockRelease(Dev->AsyncWorkerLock);
    return status;
}

/* AsyncWorkerLock is held by terminal-event recovery. A failed submit can
 * retain its QueueLock-owned PREPARED aliases after AgxkmdSubmitEnqueue has
 * returned; bind their exact queue token back to the async context so external
 * cleanup can transfer output ownership without a second signal. */
NTSTATUS
AgxkmdAsyncSubmissionRecoverPreparedLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t HardwareToken,
    BOOLEAN PromoteHardwareOutcome, NTSTATUS OutcomeStatus)
{
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT context = NULL;
    uint32_t i;

    if (Dev == NULL || HardwareToken == 0 || NT_SUCCESS(OutcomeStatus))
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->AsyncLock);
    for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
        PAGXKMD_ASYNC_SUBMISSION_CONTEXT candidate = Dev->AsyncContexts[i];

        if (candidate != NULL && !candidate->HardwarePublished &&
            candidate->HardwareToken == HardwareToken) {
            context = candidate;
            break;
        }
    }
    if (context != NULL) {
        if (PromoteHardwareOutcome) {
            /* The completion owner already retains the output reference.
             * Make the exact token discoverable before terminal queue
             * mutation publishes its hardware outcome. */
            context->HardwarePublished = TRUE;
        } else {
            context->TerminalStatus = OutcomeStatus;
            context->CleanupPending = TRUE;
        }
    }
    WdfSpinLockRelease(Dev->AsyncLock);
    return context != NULL ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

VOID
AgxkmdEvtSubmissionWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAGXKMD_DEVICE_CONTEXT dev = AgxkmdGetDeviceContext(device);

    for (;;) {
        PAGXKMD_ASYNC_SUBMISSION_CONTEXT context = NULL;
        struct ntasi_agx_async_ready ready;
        struct ntasi_agx_async_terminal terminal;
        struct ntasi_kmd_uapi_submit workerArgs;
        const struct ntasi_kmd_uapi_sync *workerSyncs;
        uint64_t hardwareToken = 0;
        uint32_t i;
        BOOLEAN outputsTransferred = FALSE;
        int rc;
        NTSTATUS status;

        status = WdfWaitLockAcquire(dev->AsyncWorkerLock, NULL);
        if (!NT_SUCCESS(status)) {
            WdfSpinLockAcquire(dev->AsyncLock);
            dev->SubmissionWorkScheduled = FALSE;
            WdfSpinLockRelease(dev->AsyncLock);
            return;
        }
        WdfSpinLockAcquire(dev->AsyncLock);
        for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
            PAGXKMD_ASYNC_SUBMISSION_CONTEXT candidate =
                dev->AsyncContexts[i];

            if (candidate != NULL && candidate->RequestArmed &&
                candidate->CleanupPending) {
                context = candidate;
                break;
            }
        }
        if (context == NULL) {
            for (i = 0; i < NTASI_AGX_ASYNC_MAX_SUBMISSIONS; i++) {
                PAGXKMD_ASYNC_SUBMISSION_CONTEXT candidate =
                    dev->AsyncContexts[i];

                if (candidate == NULL || !candidate->RequestArmed ||
                    candidate->Request == NULL ||
                    InterlockedCompareExchange(
                         &AgxkmdGetAsyncRequestContext(candidate->Request)
                              ->StopRequested,
                         0, 0) == 0)
                    continue;
                rc = ntasi_agx_async_cancel(
                    &dev->AsyncScheduler, &dev->AsyncFences,
                    candidate->Async.submission_token, &terminal);
                if (rc == NTASI_AGX_ASYNC_OK) {
                    candidate->SchedulerTerminated = TRUE;
                    candidate->CleanupPending = TRUE;
                    candidate->TerminalStatus = STATUS_CANCELLED;
                    context = candidate;
                    break;
                }
            }
        }
        if (context == NULL) {
            rc = ntasi_agx_async_worker_take_next(
                &dev->AsyncScheduler, &ready);
            if (rc == NTASI_AGX_ASYNC_OK) {
                context = (PAGXKMD_ASYNC_SUBMISSION_CONTEXT)
                    ready.context_cookie;
                if (context == NULL || context->Dev != dev ||
                    context->Async.submission_token !=
                        ready.submission_token)
                    context = NULL;
                else if (!context->RequestArmed) {
                    bool enqueue;

                    (void)ntasi_agx_async_worker_defer(
                        &dev->AsyncScheduler, ready.submission_token,
                        &enqueue);
                    context = NULL;
                }
            }
        } else {
            rc = NTASI_AGX_ASYNC_OK;
        }
        if (context == NULL) {
            if (dev->SubmissionWorkReschedule) {
                dev->SubmissionWorkReschedule = FALSE;
                WdfSpinLockRelease(dev->AsyncLock);
                WdfWaitLockRelease(dev->AsyncWorkerLock);
                continue;
            }
            dev->SubmissionWorkScheduled = FALSE;
            WdfSpinLockRelease(dev->AsyncLock);
            WdfWaitLockRelease(dev->AsyncWorkerLock);
            return;
        }
        WdfSpinLockRelease(dev->AsyncLock);

        if (context->CleanupPending) {
            if (!AgxkmdAsyncTerminal(context, FALSE)) {
                WdfSpinLockAcquire(dev->AsyncLock);
                if (InterlockedCompareExchange(
                        &context->CancelState, 0, 0) !=
                        AGXKMD_ASYNC_CANCEL_CALLBACK &&
                    dev->SubmissionWorkReschedule) {
                    dev->SubmissionWorkReschedule = FALSE;
                    WdfSpinLockRelease(dev->AsyncLock);
                    WdfWaitLockRelease(dev->AsyncWorkerLock);
                    continue;
                }
                dev->SubmissionWorkScheduled = FALSE;
                WdfSpinLockRelease(dev->AsyncLock);
                WdfWaitLockRelease(dev->AsyncWorkerLock);
                return;
            }
            WdfWaitLockRelease(dev->AsyncWorkerLock);
            continue;
        }

        /* The ready token is still reversible until this succeeds.  If
         * cancellation won the framework race, put the token back before
         * releasing AsyncWorkerLock so EvtRequestCancel can remove it from
         * the scheduler rather than observing an in-flight worker token. */
        status = AgxkmdAsyncUnmarkRequest(context);
        if (status == STATUS_CANCELLED) {
            bool enqueue;

            WdfSpinLockAcquire(dev->AsyncLock);
            rc = ntasi_agx_async_worker_defer(
                &dev->AsyncScheduler, context->Async.submission_token,
                &enqueue);
            WdfSpinLockRelease(dev->AsyncLock);
            if (rc != NTASI_AGX_ASYNC_OK) {
                context->TerminalStatus =
                    STATUS_DEVICE_CONFIGURATION_ERROR;
                context->CleanupPending = TRUE;
            }
            WdfSpinLockAcquire(dev->AsyncLock);
            dev->SubmissionWorkScheduled = FALSE;
            WdfSpinLockRelease(dev->AsyncLock);
            WdfWaitLockRelease(dev->AsyncWorkerLock);
            return;
        }
        if (!NT_SUCCESS(status)) {
            context->TerminalStatus = status;
            context->CleanupPending = TRUE;
            WdfWaitLockRelease(dev->AsyncWorkerLock);
            continue;
        }

        workerArgs = context->Args;
        workerArgs.in_sync_count = 0;
        workerArgs.syncs = 0;
        workerSyncs = workerArgs.out_sync_count != 0 ?
            &context->Syncs[context->Args.in_sync_count] : NULL;
        status = AgxkmdSubmitEnqueue(
            dev, workerArgs.queue_id, &workerArgs,
            context->CmdbufKernel, workerSyncs, context->Plan,
            context->UserTimestamps, NULL, &hardwareToken,
            &outputsTransferred);
        if (hardwareToken != 0) {
            /* Preserve the exact PREPARED token even on failure so passive
             * recovery can reconcile retained QueueLock aliases with this
             * context before signaling any output a second time. */
            WdfSpinLockAcquire(dev->AsyncLock);
            context->HardwareToken = hardwareToken;
            WdfSpinLockRelease(dev->AsyncLock);
        }
        if (outputsTransferred)
            context->OutputsTerminated = TRUE;
        if (NT_SUCCESS(status)) {
            /* Queue publication is now irreversible. Preserve the scheduler
             * tail until the exact hardware token reaches completion; this
             * is what prevents a same-queue follower from running early. */
            WdfSpinLockAcquire(dev->AsyncLock);
            rc = ntasi_agx_async_worker_publish(
                &dev->AsyncScheduler,
                context->Async.submission_token);
            context->HardwarePublished = TRUE;
            WdfSpinLockRelease(dev->AsyncLock);
            if (context->Plan != NULL) {
                ExFreePoolWithTag(
                    context->Plan, AGXKMD_SUBMIT_PLAN_POOL_TAG);
                context->Plan = NULL;
            }
            if (context->CmdbufKernel != NULL) {
                ExFreePoolWithTag(
                    context->CmdbufKernel, AGXKMD_SUBMIT_POOL_TAG);
                context->CmdbufKernel = NULL;
            }
            if (rc != NTASI_AGX_ASYNC_OK) {
                /* Hardware is already live and must still own the context
                 * until its terminal outcome. async_finish accepts both the
                 * WORKER and IN_FLIGHT state, so completion remains safe. */
                DbgPrintEx(
                    DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                    "AppleAgxGpu: async worker_publish invariant: %d\n",
                    rc);
            }
            WdfWaitLockRelease(dev->AsyncWorkerLock);
            continue;
        }
        context->TerminalStatus = status;
        context->CleanupPending = TRUE;
        WdfWaitLockRelease(dev->AsyncWorkerLock);
    }
}

/* AsyncWorkerLock must be held.  The request carries an extra object
 * reference from the point where persistent scheduler/context ownership was
 * published.  This routine either completes and drops that reference or
 * detaches the request while leaving retryable resource cleanup registered. */
static VOID
AgxkmdAsyncCancelLocked(
    WDFREQUEST Request,
    NTSTATUS CompletionStatus)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT requestContext =
        AgxkmdGetAsyncRequestContext(Request);
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT context;
    PAGXKMD_DEVICE_CONTEXT dev = requestContext->Dev;
    struct ntasi_agx_async_terminal terminal;
    NTSTATUS status;
    LONG claim;
    BOOLEAN schedulerWake = FALSE;
    int rc = NTASI_AGX_ASYNC_OK;

    NT_ASSERT(dev != NULL);
    if (dev == NULL)
        return;

    /* EvtIoStop clears claim 1 before releasing QueueLock.  Once claim 2 is
     * installed, no framework-stop path can touch Request while this cancel
     * callback completes it.  A prior claim 2 would contradict the WDF
     * unmark contract: a worker that owns completion suppresses this callback. */
    status = WdfWaitLockAcquire(dev->QueueLock, NULL);
    NT_ASSERT(NT_SUCCESS(status));
    claim = InterlockedExchange(
        &requestContext->StopCompletionClaim, 2);
    WdfWaitLockRelease(dev->QueueLock);
    NT_ASSERT(claim == 0);

    context = requestContext->Submission;
    if (context == NULL || context->Request != Request) {
        /* WDF cannot invoke cancellation after a successful unmark, so a
         * callback-owned request cannot have been completed by the worker.
         * Complete the framework request even if the private linkage was
         * corrupted; never fabricate a pool pointer to clean up. */
        NT_ASSERT(FALSE);
        requestContext->Submission = NULL;
        WdfRequestComplete(Request, CompletionStatus);
        WdfObjectDereference(Request);
        return;
    }

    context->TerminalStatus = CompletionStatus;
    context->CleanupPending = TRUE;

    WdfSpinLockAcquire(dev->AsyncLock);
    if (!context->SchedulerTerminated) {
        rc = ntasi_agx_async_cancel(
            &dev->AsyncScheduler, &dev->AsyncFences,
            context->Async.submission_token, &terminal);
        if (rc == NTASI_AGX_ASYNC_OK) {
            context->SchedulerTerminated = TRUE;
            schedulerWake = terminal.enqueue_passive_worker;
        }
    }
    WdfSpinLockRelease(dev->AsyncLock);

    if (rc == NTASI_AGX_ASYNC_OK &&
        AgxkmdAsyncTerminal(context, TRUE)) {
        if (schedulerWake)
            AgxkmdAsyncSubmissionKick(dev);
        return;
    }

    /* A framework cancel callback must complete before it returns.  The same
     * detach also lets MarkCancelableEx's synchronous failure path report its
     * exact error while resource rollback remains retryable. */
    AgxkmdAsyncDetachRequest(context, CompletionStatus);
    AgxkmdAsyncSubmissionKick(dev);
}

VOID
AgxkmdEvtAsyncSubmitCancel(_In_ WDFREQUEST Request)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT requestContext =
        AgxkmdGetAsyncRequestContext(Request);
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT context;
    PAGXKMD_DEVICE_CONTEXT dev = requestContext->Dev;
    NTSTATUS status;

    NT_ASSERT(dev != NULL);
    if (dev == NULL) {
        WdfRequestComplete(Request, STATUS_CANCELLED);
        WdfObjectDereference(Request);
        return;
    }
    status = WdfWaitLockAcquire(dev->AsyncWorkerLock, NULL);
    NT_ASSERT(NT_SUCCESS(status));
    context = requestContext->Submission;
    if (context != NULL) {
        InterlockedExchange(
            &context->CancelState, AGXKMD_ASYNC_CANCEL_CALLBACK);
    }
    InterlockedExchange(&requestContext->StopRequested, 1);
    AgxkmdAsyncCancelLocked(Request, STATUS_CANCELLED);
    WdfWaitLockRelease(dev->AsyncWorkerLock);
}

NTSTATUS
AgxkmdIoctlQueueCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_queue_create *args;
    NTSTATUS status;
    size_t len;
    uint32_t queueId;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_queue_create(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsVm(FileCtx, args->vm_id)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    {
        struct agxkmd_vm vm;
        int rc = AgxkmdObjVmLookup(Dev, args->vm_id, &vm);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    /* Real object-table bookkeeping. */
    if (AgxkmdObjQueueCreate(Dev, args->vm_id, args->priority, args->usc_exec_base, &queueId) !=
        AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Real persistent UAT-backed Queue/Buffer object plus the device-global
     * Event arrays. Firmware does not observe it yet: first pipe message and
     * live-ring publication remain the later SUBMIT transaction. Roll back
     * the object-table allocation on failure, same discipline as VM_CREATE. */
    status = AgxkmdQueueHwCreate(Dev, queueId, args->vm_id, args->priority, args->usc_exec_base);
    if (!NT_SUCCESS(status)) {
        (VOID) AgxkmdObjQueueDestroy(Dev, queueId);
        WdfRequestComplete(Request, status);
        return status;
    }

    if (FileCtx->OwnedQueueCount < AGXKMD_MAX_QUEUES)
        FileCtx->OwnedQueueIds[FileCtx->OwnedQueueCount++] = queueId;

    args->queue_id = queueId;
    WdfRequestSetInformation(Request, sizeof(*args));
    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlQueueDestroy(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_queue_destroy *args;
    NTSTATUS status;
    size_t len;
    uint32_t i;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_queue_destroy(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsQueue(FileCtx, args->queue_id)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    /* Persistent backing/queue ledger first, portable object bookkeeping
     * second. AgxkmdQueueHwDestroy refuses PREPARED/ARMED/published work and
     * retains partial platform retirement for exact retry. Once a first work
     * message was firmware-observed, it also requires a synchronously
     * acknowledged DestroyContext before releasing any queue backing. */
    status = AgxkmdQueueHwDestroy(Dev, args->queue_id);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjQueueDestroy(Dev, args->queue_id);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    for (i = 0; i < FileCtx->OwnedQueueCount; i++) {
        if (FileCtx->OwnedQueueIds[i] == args->queue_id) {
            FileCtx->OwnedQueueIds[i] = FileCtx->OwnedQueueIds[FileCtx->OwnedQueueCount - 1];
            FileCtx->OwnedQueueCount--;
            break;
        }
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlSubmit(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    /* Counted before any validation: this must record that the ioctl was
     * entered at all, including on paths that reject it. */
    if (Dev != NULL)
        InterlockedIncrement(&Dev->DiagSubmitIoctlEntries);

    struct ntasi_kmd_uapi_submit *args;
    struct ntasi_kmd_uapi_sync syncsLocal[2 * AGXKMD_MAX_SYNCS_PER_SUBMIT];
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT context = NULL;
    PAGXKMD_ASYNC_REQUEST_CONTEXT requestContext = NULL;
    NTSTATUS status;
    size_t len;
    PVOID cmdbufKernel = NULL;
    struct ntasi_agx_submit_plan *submitPlan = NULL;
    uint32_t totalSyncs;
    uint32_t i;
    BOOLEAN kickWorker;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_submit_header(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsQueue(FileCtx, args->queue_id)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    {
        struct agxkmd_queue q;
        int rc = AgxkmdObjQueueLookup(Dev, args->queue_id, &q);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    /* --- Sync arrays: real, hardware-free marshalling. Bounded by
     * AGXKMD_MAX_SYNCS_PER_SUBMIT (validated above), so a fixed stack array
     * is safe -- no ExAllocatePool2 needed for this part. */
    totalSyncs = args->in_sync_count + args->out_sync_count;
    if (totalSyncs > 0) {
        status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->syncs, syncsLocal,
                                       (SIZE_T)totalSyncs * sizeof(struct ntasi_kmd_uapi_sync));
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return status;
        }
        for (i = 0; i < totalSyncs; i++) {
            if (agxkmd_validate_sync_entry(&syncsLocal[i]) != AGXKMD_OK) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
                return STATUS_INVALID_PARAMETER;
            }
            if (!AgxkmdFileOwnsSync(FileCtx, syncsLocal[i].handle)) {
                WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
                return STATUS_ACCESS_DENIED;
            }
        }
    }

    /* In-syncs are host scheduler dependencies. They are deliberately not
     * AGX command-stream Barrier work: explicit VDM/CDM barrier indices live
     * in each command header and are materialized separately below. */

    /* --- cmdbuf: pool-allocated (can be up to AGXKMD_MAX_CMDBUF_BYTES),
     * copied in, then parsed twice by the allocation-free Asahi translation
     * seam. The first pass validates the entire extensible RENDER/COMPUTE,
     * attachment, and barrier stream without touching the output; the
     * second snapshots payloads and derives distinct ring-entry/event-stamp
     * counts. The plan itself is pool-backed because its 64 immutable
     * payload/attachment snapshots are intentionally too large for a kernel
     * stack frame. */
    cmdbufKernel = ExAllocatePool2(POOL_FLAG_NON_PAGED, args->cmdbuf_size, AGXKMD_SUBMIT_POOL_TAG);
    if (cmdbufKernel == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = AgxkmdCopyInFromUser((PVOID)(uintptr_t)args->cmdbuf, cmdbufKernel, args->cmdbuf_size);
    if (!NT_SUCCESS(status))
        goto cleanup;

    submitPlan = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*submitPlan),
                                 AGXKMD_SUBMIT_PLAN_POOL_TAG);
    if (submitPlan == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto cleanup;
    }
    /* This first build validates and snapshots immutable user bytes. The
     * worker rebuilds the same plan under QueueLock from a revalidated
     * SubmissionStore prior-fragment/prior-compute event snapshot, so barrier
     * index zero can never be silently omitted. */
    if (ntasi_agx_submit_plan_build((const uint8_t *)cmdbufKernel,
                                    args->cmdbuf_size, false, false,
                                    submitPlan) != NTASI_AGX_SUBMIT_PLAN_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto cleanup;
    }

    context = (PAGXKMD_ASYNC_SUBMISSION_CONTEXT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*context),
        AGXKMD_ASYNC_CONTEXT_POOL_TAG);
    if (context == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto cleanup;
    }
    RtlZeroMemory(context, sizeof(*context));
    context->Dev = Dev;
    context->Request = Request;
    context->Args = *args;
    if (totalSyncs != 0)
        RtlCopyMemory(context->Syncs, syncsLocal,
                      (SIZE_T)totalSyncs * sizeof(syncsLocal[0]));
    context->CmdbufKernel = cmdbufKernel;
    context->Plan = submitPlan;
    context->TerminalStatus = STATUS_NOT_IMPLEMENTED;

    status = AgxkmdAsyncTimestampPrepare(
        context, FileCtx->TimestampOwnerId);
    if (!NT_SUCCESS(status))
        goto cleanup;

    requestContext = AgxkmdGetAsyncRequestContext(Request);
    requestContext->Dev = Dev;
    requestContext->Submission = context;

    WdfSpinLockAcquire(Dev->SyncLock);
    WdfSpinLockAcquire(Dev->AsyncLock);
    if (Dev->AsyncQueueGeneration[args->queue_id - 1u] == 0) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else if (!AgxkmdAsyncRegisterLocked(Dev, context)) {
        status = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        int rc = agxkmd_async_accept_uapi(
            &Dev->AsyncBridge, &Dev->AsyncScheduler, &Dev->AsyncFences,
            &Dev->SyncStore, args->queue_id,
            Dev->AsyncQueueGeneration[args->queue_id - 1u],
            FileCtx->TimestampOwnerId, (uintptr_t)context,
            totalSyncs != 0 ? context->Syncs : NULL,
            args->in_sync_count, args->out_sync_count,
            &context->OutputTransactionScratch, &context->Async);

        status = AgxkmdAsyncStatus(rc);
        if (!NT_SUCCESS(status)) {
            Dev->AsyncContexts[context->RegistrySlot] = NULL;
            context->RegistrySlot = 0;
        }
    }
    WdfSpinLockRelease(Dev->AsyncLock);
    WdfSpinLockRelease(Dev->SyncLock);
    if (!NT_SUCCESS(status))
        goto cleanup;
    /* Output timeline points became submitted atomically at acceptance.
     * Release WAIT_FOR_SUBMIT waiters before this submit is returned. */
    AgxkmdSyncWaitService(Dev);

    /* Durable scheduler/context acceptance is the SUBMIT ioctl boundary.
     * Match DRM submit semantics: return success now, independently of input
     * dependency wait, mailbox backpressure, and later hardware completion.
     * The pool context -- not WDFREQUEST -- remains scheduler-owned. */
    status = WdfWaitLockAcquire(Dev->AsyncWorkerLock, NULL);
    NT_ASSERT(NT_SUCCESS(status));
    WdfSpinLockAcquire(Dev->AsyncLock);
    context->RequestArmed = TRUE;
    WdfSpinLockRelease(Dev->AsyncLock);
    context->Request = NULL;
    context->RequestCompleted = TRUE;
    requestContext->Submission = NULL;
    kickWorker = context->Async.enqueue_passive_worker;
    cmdbufKernel = NULL;
    submitPlan = NULL;
    context = NULL;
    WdfWaitLockRelease(Dev->AsyncWorkerLock);
    WdfRequestComplete(Request, STATUS_SUCCESS);
    if (kickWorker)
        AgxkmdAsyncSubmissionKick(Dev);
    return STATUS_SUCCESS;

cleanup:
    if (context != NULL) {
        (VOID)AgxkmdAsyncTimestampReleaseAll(context);
        if (requestContext != NULL)
            requestContext->Submission = NULL;
        RtlSecureZeroMemory(context, sizeof(*context));
        ExFreePoolWithTag(context, AGXKMD_ASYNC_CONTEXT_POOL_TAG);
    }
    if (submitPlan != NULL)
        ExFreePoolWithTag(submitPlan, AGXKMD_SUBMIT_PLAN_POOL_TAG);
    if (cmdbufKernel != NULL)
        ExFreePoolWithTag(cmdbufKernel, AGXKMD_SUBMIT_POOL_TAG);
    WdfRequestComplete(Request, status);
    return status;
}
