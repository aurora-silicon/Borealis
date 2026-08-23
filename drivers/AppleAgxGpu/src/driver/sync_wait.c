/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxkmd.h"

#define AGXKMD_SYNC_WAIT_TIMER_MS 1L

typedef struct _AGXKMD_SYNC_WAIT_COMPLETION {
    WDFREQUEST Request;
    NTSTATUS Status;
    uint32_t FirstIndex;
    enum ntasi_agx_sync_wait_kind Kind;
    BOOLEAN WaitAll;
    /* Diagnostic attribution only; neither field changes what is completed.
     * FromTimer records whether the 1 ms poll timer is what noticed this
     * wait, as opposed to a completion-path or ioctl-driven service call --
     * i.e. whether the measured fence latency is that timer's phase. */
    PAGXKMD_DEVICE_CONTEXT Dev;
    BOOLEAN FromTimer;
} AGXKMD_SYNC_WAIT_COMPLETION;

static VOID
AgxkmdSyncWaitServiceInternal(PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN FromTimer);

static uint64_t
AgxkmdSyncWaitNowNanoseconds(VOID)
{
    LARGE_INTEGER frequency;
    LARGE_INTEGER counter = KeQueryPerformanceCounter(&frequency);
    uint64_t nanoseconds;

    /* Mesa's Windows CLOCK_MONOTONIC implementation is QPC-based. Preserve
     * that exact origin/scale; a different boot clock would make every
     * finite absolute timeout expire at the wrong instant. */
    if (counter.QuadPart < 0 || frequency.QuadPart <= 0 ||
        ntasi_agx_sync_wait_qpc_to_ns(
            (uint64_t)counter.QuadPart, (uint64_t)frequency.QuadPart,
            &nanoseconds) != NTASI_AGX_SYNC_WAIT_OK)
        return UINT64_MAX;
    return nanoseconds;
}

static VOID
AgxkmdSyncWaitClearRequest(WDFREQUEST Request)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT context =
        AgxkmdGetAsyncRequestContext(Request);

    context->SyncWaitToken = 0;
    context->Dev = NULL;
    InterlockedExchange(&context->RequestKind, AGXKMD_REQUEST_KIND_NONE);
    InterlockedExchange(&context->SyncWaitClaim, 0);
}

static VOID
AgxkmdSyncWaitComplete(
    const AGXKMD_SYNC_WAIT_COMPLETION *completion)
{
    NTSTATUS status = completion->Status;
    size_t information = 0;

    if (NT_SUCCESS(status) && !completion->WaitAll) {
        if (completion->Kind == NTASI_AGX_SYNC_WAIT_TIMELINE) {
            struct ntasi_kmd_uapi_syncobj_timeline_wait *args;
            size_t length;

            status = WdfRequestRetrieveOutputBuffer(
                completion->Request, sizeof(*args), (PVOID *)&args,
                &length);
            if (NT_SUCCESS(status)) {
                args->first_signaled = completion->FirstIndex;
                information = sizeof(*args);
            }
        } else {
            struct ntasi_kmd_uapi_syncobj_wait *args;
            size_t length;

            status = WdfRequestRetrieveOutputBuffer(
                completion->Request, sizeof(*args), (PVOID *)&args,
                &length);
            if (NT_SUCCESS(status)) {
                args->first_signaled = completion->FirstIndex;
                information = sizeof(*args);
            }
        }
    } else if (NT_SUCCESS(status)) {
        information = completion->Kind == NTASI_AGX_SYNC_WAIT_TIMELINE ?
            sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait) :
            sizeof(struct ntasi_kmd_uapi_syncobj_wait);
    }
    if (NT_SUCCESS(status))
        WdfRequestSetInformation(completion->Request, information);
    /*
     * COUNTED BEFORE WdfRequestComplete, DELIBERATELY.
     *
     * The user-mode reader samples these counters the instant its wait ioctl
     * returns. Incrementing after the completion would let that reader run
     * first and observe its own wait as uncounted -- a measurement published
     * after the thing it measures, which is precisely the failure mode that
     * has already produced false readings on this project. Counting first
     * costs nothing and cannot race.
     */
    if (completion->Dev != NULL) {
        InterlockedIncrement(&completion->Dev->DiagSyncWaitCompletions);
        if (completion->FromTimer)
            InterlockedIncrement(
                &completion->Dev->DiagSyncWaitCompletionsFromTimer);
    }
    WdfRequestComplete(completion->Request, status);
}

NTSTATUS
AgxkmdSyncWaitPendLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, WDFREQUEST Request, uint32_t WaiterId,
    enum ntasi_agx_sync_wait_kind Kind, BOOLEAN WaitAll,
    uint64_t DeadlineNanoseconds, BOOLEAN *OutStartTimer)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT context;
    struct ntasi_agx_sync_wait_record removed;
    uint64_t token;
    NTSTATUS status;
    int rc;

    /* Before validation: a wait that reaches this path and is then rejected
     * still counts as a wait that had to be parked. */
    if (Dev != NULL)
        InterlockedIncrement(&Dev->DiagSyncWaitPends);

    if (Dev == NULL || Request == NULL || WaiterId == 0 ||
        OutStartTimer == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutStartTimer = FALSE;
    rc = ntasi_agx_sync_wait_register(
        &Dev->SyncWaits, WaiterId, (uintptr_t)Request, Kind,
        WaitAll ? true : false, DeadlineNanoseconds, &token);
    if (rc == NTASI_AGX_SYNC_WAIT_ERR_NO_SPACE)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (rc != NTASI_AGX_SYNC_WAIT_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    context = AgxkmdGetAsyncRequestContext(Request);
    context->Dev = Dev;
    context->SyncWaitToken = token;
    InterlockedExchange(&context->SyncWaitClaim, 0);
    InterlockedExchange(
        &context->RequestKind, AGXKMD_REQUEST_KIND_SYNC_WAIT);
    status = WdfRequestMarkCancelableEx(Request, AgxkmdEvtSyncWaitCancel);
    if (!NT_SUCCESS(status)) {
        (VOID)ntasi_agx_sync_wait_take_waiter(
            &Dev->SyncWaits, WaiterId, token, (uintptr_t)Request,
            &removed);
        ntasi_kmd_syncobj_wait_cancel(&Dev->SyncStore, WaiterId);
        AgxkmdSyncWaitClearRequest(Request);
        return status;
    }
    if (DeadlineNanoseconds != UINT64_MAX &&
        !Dev->SyncWaitTimerScheduled) {
        Dev->SyncWaitTimerScheduled = TRUE;
        *OutStartTimer = TRUE;
    }
    return STATUS_PENDING;
}

VOID
AgxkmdSyncWaitStartTimer(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev != NULL && Dev->SyncWaitTimer != NULL) {
        /* Counted here rather than at the caller's decision, so that "the
         * timer was armed" is the arming itself and not the intent to arm.
         * NOTE the timer is only ever armed for a FINITE deadline; a wait
         * with no timeout is never polled and can only be noticed by a
         * service call from the completion path or another ioctl. */
        InterlockedIncrement(&Dev->DiagSyncWaitTimerStarts);
        (VOID)WdfTimerStart(
            Dev->SyncWaitTimer,
            WDF_REL_TIMEOUT_IN_MS(AGXKMD_SYNC_WAIT_TIMER_MS));
    }
}

VOID
AgxkmdSyncWaitService(PAGXKMD_DEVICE_CONTEXT Dev)
{
    AgxkmdSyncWaitServiceInternal(Dev, FALSE);
}

static VOID
AgxkmdSyncWaitServiceInternal(PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN FromTimer)
{
    BOOLEAN start_timer = FALSE;
    BOOLEAN finite_pending = FALSE;
    uint64_t now;

    if (Dev == NULL)
        return;
    now = AgxkmdSyncWaitNowNanoseconds();
    for (uint32_t i = 0; i < NTASI_AGX_SYNC_WAIT_MAX; i++) {
        struct ntasi_agx_sync_wait_record record;
        struct ntasi_agx_sync_wait_record removed;
        AGXKMD_SYNC_WAIT_COMPLETION completion;
        PAGXKMD_ASYNC_REQUEST_CONTEXT context;
        enum ntasi_kmd_syncobj_wait_result result;
        uint32_t first_index = 0;
        NTSTATUS unmark_status;
        BOOLEAN complete = FALSE;
        int rc;

        /* Set once for every exit path below, so no completion can be
         * counted against the wrong mechanism -- or left uncounted -- by a
         * future edit that adds another AgxkmdSyncWaitComplete call. */
        RtlZeroMemory(&completion, sizeof(completion));
        completion.Dev = Dev;
        completion.FromTimer = FromTimer;

        WdfSpinLockAcquire(Dev->SyncLock);
        if (ntasi_agx_sync_wait_peek(
                &Dev->SyncWaits, i, &record) != NTASI_AGX_SYNC_WAIT_OK) {
            WdfSpinLockRelease(Dev->SyncLock);
            continue;
        }
        if (record.deadline_nsec != UINT64_MAX &&
            now >= record.deadline_nsec) {
            result = NTASI_KMD_SYNCOBJ_WAIT_TIMEOUT;
        } else {
            rc = ntasi_kmd_syncobj_wait_poll(
                &Dev->SyncStore, record.waiter_id, &result,
                &first_index);
            if (rc != NTASI_KMD_SYNCOBJ_OK)
                result = NTASI_KMD_SYNCOBJ_WAIT_ENOENT;
        }
        if (result == NTASI_KMD_SYNCOBJ_WAIT_PENDING) {
            WdfSpinLockRelease(Dev->SyncLock);
            continue;
        }
        context = AgxkmdGetAsyncRequestContext(
            (WDFREQUEST)record.request_cookie);
        if (InterlockedCompareExchange(
                &context->SyncWaitClaim, 1, 0) != 0) {
            WdfSpinLockRelease(Dev->SyncLock);
            continue;
        }
        WdfSpinLockRelease(Dev->SyncLock);

        /* Never hold SyncLock across UnmarkCancelable: the cancel callback
         * takes that same lock. The atomic claim plus immutable registry
         * token decides exactly one owner before either path detaches. */
        unmark_status = WdfRequestUnmarkCancelable(
            (WDFREQUEST)record.request_cookie);
        if (unmark_status == STATUS_CANCELLED)
            continue;

        WdfSpinLockAcquire(Dev->SyncLock);
        rc = ntasi_agx_sync_wait_take_waiter(
            &Dev->SyncWaits, record.waiter_id, record.token,
            record.request_cookie, &removed);
        if (rc != NTASI_AGX_SYNC_WAIT_OK) {
            DbgPrintEx(
                DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxGpu: sync wait ownership drift\n");
            AgxkmdSyncWaitClearRequest(
                (WDFREQUEST)record.request_cookie);
            WdfSpinLockRelease(Dev->SyncLock);
            completion.Request = (WDFREQUEST)record.request_cookie;
            completion.Status = STATUS_DEVICE_CONFIGURATION_ERROR;
            completion.FirstIndex = 0;
            completion.Kind = record.kind;
            completion.WaitAll = record.wait_all ? TRUE : FALSE;
            AgxkmdSyncWaitComplete(&completion);
            continue;
        }
        ntasi_kmd_syncobj_wait_cancel(
            &Dev->SyncStore, removed.waiter_id);
        AgxkmdSyncWaitClearRequest(
            (WDFREQUEST)removed.request_cookie);
        completion.Request =
            (WDFREQUEST)removed.request_cookie;
        completion.FirstIndex = first_index;
        completion.Kind = removed.kind;
        completion.WaitAll =
            removed.wait_all ? TRUE : FALSE;
        if (!NT_SUCCESS(unmark_status))
            completion.Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else if (result == NTASI_KMD_SYNCOBJ_WAIT_FAILED)
            completion.Status = STATUS_DEVICE_HARDWARE_ERROR;
        else if (result == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED)
            completion.Status = STATUS_SUCCESS;
        else if (result == NTASI_KMD_SYNCOBJ_WAIT_TIMEOUT)
            /* STATUS_TIMEOUT (0x102) has success severity. Completing an
             * IOCTL with it makes DeviceIoControl return TRUE, so Mesa
             * mistakes an expired fence for completed GPU work. Use the
             * failing I/O timeout status so the provider observes ETIME. */
            completion.Status = STATUS_IO_TIMEOUT;
        else
            completion.Status =
                STATUS_INVALID_PARAMETER;
        complete = TRUE;
        WdfSpinLockRelease(Dev->SyncLock);
        if (complete)
            AgxkmdSyncWaitComplete(&completion);
    }

    WdfSpinLockAcquire(Dev->SyncLock);
    finite_pending = FALSE;
    for (uint32_t i = 0; i < NTASI_AGX_SYNC_WAIT_MAX; i++) {
        struct ntasi_agx_sync_wait_record record;

        if (ntasi_agx_sync_wait_peek(
                &Dev->SyncWaits, i, &record) == NTASI_AGX_SYNC_WAIT_OK &&
            record.deadline_nsec != UINT64_MAX)
            finite_pending = TRUE;
    }
    if (finite_pending && !Dev->SyncWaitTimerScheduled) {
        Dev->SyncWaitTimerScheduled = TRUE;
        start_timer = TRUE;
    }
    WdfSpinLockRelease(Dev->SyncLock);
    if (start_timer)
        AgxkmdSyncWaitStartTimer(Dev);

    /* A completed/cancelled waiter may have been the final private reference
     * keeping a logically destroyed DRM handle's bounded store slot alive. */
    AgxkmdReapDeferredSyncDestroys(Dev);
}

VOID
AgxkmdEvtSyncWaitTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAGXKMD_DEVICE_CONTEXT dev = AgxkmdGetDeviceContext(device);

    /* Before anything else: the poll timer firing at all is the fact under
     * test. If fence latency is this timer's phase, this count tracks the
     * fences and sync_wait_completions_from_timer accounts for them. */
    if (dev != NULL)
        InterlockedIncrement(&dev->DiagSyncWaitTimerEntries);

    WdfSpinLockAcquire(dev->SyncLock);
    dev->SyncWaitTimerScheduled = FALSE;
    WdfSpinLockRelease(dev->SyncLock);
    AgxkmdSyncWaitServiceInternal(dev, TRUE);
}

VOID
AgxkmdEvtSyncWaitCancel(_In_ WDFREQUEST Request)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT context =
        AgxkmdGetAsyncRequestContext(Request);
    PAGXKMD_DEVICE_CONTEXT dev = context->Dev;
    struct ntasi_agx_sync_wait_record removed;
    int rc = NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND;

    (VOID)InterlockedExchange(&context->SyncWaitClaim, 2);
    if (dev != NULL) {
        WdfSpinLockAcquire(dev->SyncLock);
        rc = ntasi_agx_sync_wait_take_request(
            &dev->SyncWaits, (uintptr_t)Request,
            context->SyncWaitToken, &removed);
        if (rc == NTASI_AGX_SYNC_WAIT_OK)
            ntasi_kmd_syncobj_wait_cancel(
                &dev->SyncStore, removed.waiter_id);
        AgxkmdSyncWaitClearRequest(Request);
        WdfSpinLockRelease(dev->SyncLock);
        AgxkmdReapDeferredSyncDestroys(dev);
    }
    NT_ASSERT(rc == NTASI_AGX_SYNC_WAIT_OK || dev == NULL);
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

BOOLEAN
AgxkmdSyncWaitStop(WDFREQUEST Request, BOOLEAN Requeue)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT context =
        AgxkmdGetAsyncRequestContext(Request);
    PAGXKMD_DEVICE_CONTEXT dev = context->Dev;
    struct ntasi_agx_sync_wait_record removed;
    NTSTATUS status;
    int rc;

    if (dev == NULL || InterlockedCompareExchange(
            &context->RequestKind, 0, 0) !=
            AGXKMD_REQUEST_KIND_SYNC_WAIT)
        return FALSE;
    WdfSpinLockAcquire(dev->SyncLock);
    if (InterlockedCompareExchange(
            &context->SyncWaitClaim, 1, 0) != 0) {
        WdfSpinLockRelease(dev->SyncLock);
        return TRUE;
    }
    WdfSpinLockRelease(dev->SyncLock);

    status = WdfRequestUnmarkCancelable(Request);
    if (status == STATUS_CANCELLED)
        return TRUE;
    WdfSpinLockAcquire(dev->SyncLock);
    rc = ntasi_agx_sync_wait_take_request(
        &dev->SyncWaits, (uintptr_t)Request,
        context->SyncWaitToken, &removed);
    if (rc == NTASI_AGX_SYNC_WAIT_OK)
        ntasi_kmd_syncobj_wait_cancel(
            &dev->SyncStore, removed.waiter_id);
    AgxkmdSyncWaitClearRequest(Request);
    WdfSpinLockRelease(dev->SyncLock);
    AgxkmdReapDeferredSyncDestroys(dev);
    if (!NT_SUCCESS(status))
        WdfRequestComplete(Request, STATUS_DEVICE_CONFIGURATION_ERROR);
    if (!NT_SUCCESS(status))
        return TRUE;
    /* ClearRequest ran before this point. A requeued request is therefore
     * redispatched with kind NONE/token zero, and EvtIoResume cannot mistake
     * the old wait for an async SUBMIT. */
    if (Requeue)
        WdfRequestStopAcknowledge(Request, TRUE);
    else
        WdfRequestComplete(Request, STATUS_CANCELLED);
    return TRUE;
}
