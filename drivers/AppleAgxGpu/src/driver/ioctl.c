/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- IRP_MJ_DEVICE_CONTROL dispatch. Maps a Windows
 * IoControlCode back to one of the 23 kmd-uapi-core ioctl ids
 * (NTASI_KMD_UAPI_GET_PARAMS..NTASI_KMD_UAPI_EXT_GEM_MUNMAP) via
 * agxkmd_ioctl_id_from_ctl() (../portable/agxkmd_dispatch.c), checks the
 * buffer sizes kmd_uapi.h's own dir+size encoding requires (recovered via
 * ntasi_kmd_uapi_cmd_to_ctl(), so there is exactly one source of truth for
 * "what size buffer does ioctl X need" -- the kmd-uapi-core header, not a
 * second hand-copied table here), then hands the request to the matching
 * `AgxkmdIoctl*` handler in ioctl_params.c / ioctl_vm.c / ioctl_gem.c /
 * ioctl_queue.c / ioctl_sync.c. Each handler owns retrieving its specific
 * struct from the request buffer, calling its `agxkmd_validate_*`
 * (../portable/agxkmd_validate.c), doing the (mostly TODO_GPU) work, and
 * completing the request.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

typedef NTSTATUS (*AGXKMD_IOCTL_HANDLER)(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                          WDFREQUEST Request);

/*
 * Canonical pinned-Linux-shaped drm_cmd literal for each ntasi ioctl id,
 * in id order (0..22) -- exactly the macros kmd_uapi.h defines
 * (NTASI_KMD_UAPI_IOCTL_* for ids 0-10, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_*,
 * GEM_CLOSE/GEM_MMAP/GEM_MUNMAP for ids 11-22). Used ONLY to re-derive
 * {ctl, in_size, out_size} via ntasi_kmd_uapi_cmd_to_ctl() below -- this
 * table intentionally does not hand-encode dir/size bits a second time.
 */
static const uint32_t g_AgxkmdCanonicalDrmCmd[AGXKMD_IOCTL_ID_COUNT] = {
    NTASI_KMD_UAPI_IOCTL_GET_PARAMS,
    NTASI_KMD_UAPI_IOCTL_GET_TIME,
    NTASI_KMD_UAPI_IOCTL_VM_CREATE,
    NTASI_KMD_UAPI_IOCTL_VM_DESTROY,
    NTASI_KMD_UAPI_IOCTL_VM_BIND,
    NTASI_KMD_UAPI_IOCTL_GEM_CREATE,
    NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET,
    NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT,
    NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE,
    NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY,
    NTASI_KMD_UAPI_IOCTL_SUBMIT,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY,
    NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER,
    NTASI_KMD_UAPI_IOCTL_GEM_CLOSE,
    NTASI_KMD_UAPI_IOCTL_GEM_MMAP,
    NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP,
};

static const AGXKMD_IOCTL_HANDLER g_AgxkmdHandlers[AGXKMD_IOCTL_ID_COUNT] = {
    AgxkmdIoctlGetParams,
    AgxkmdIoctlGetTime,
    AgxkmdIoctlVmCreate,
    AgxkmdIoctlVmDestroy,
    AgxkmdIoctlVmBind,
    AgxkmdIoctlGemCreate,
    AgxkmdIoctlGemMmapOffset,
    AgxkmdIoctlGemBindObject,
    AgxkmdIoctlQueueCreate,
    AgxkmdIoctlQueueDestroy,
    AgxkmdIoctlSubmit,
    AgxkmdIoctlSyncobjCreate,
    AgxkmdIoctlSyncobjDestroy,
    AgxkmdIoctlSyncobjSignal,
    AgxkmdIoctlSyncobjReset,
    AgxkmdIoctlSyncobjTimelineSignal,
    AgxkmdIoctlSyncobjTimelineWait,
    AgxkmdIoctlSyncobjWait,
    AgxkmdIoctlSyncobjQuery,
    AgxkmdIoctlSyncobjTransfer,
    AgxkmdIoctlGemClose,
    AgxkmdIoctlGemMmap,
    AgxkmdIoctlGemMunmap,
};

VOID
AgxkmdEvtIoDeviceControl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
                          _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(device);
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    PAGXKMD_FILE_CONTEXT fileCtx;
    NTSTATUS status;
    uint32_t id, ctl, inSize, outSize;

    if (fileObject == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_HANDLE);
        return;
    }
    fileCtx = AgxkmdGetFileContext(fileObject);
    AgxkmdGetAsyncRequestContext(Request)->Dev = devCtx;

    /* Diagnostic surface, checked before the UAPI table. It deliberately does
     * NOT live in kmd-uapi-core: that header pins the 23 Linux-shaped DRM
     * ioctls and kmd-uapi-conformance-core asserts their count and numbers
     * against the real asahi_drm.h, so a debugging facility must not perturb
     * it. See agxkmd_diag.h. Read-only, and it takes no file-scoped state, so
     * it runs outside fileCtx->OperationLock. */
    if ((uint32_t)IoControlCode == AGXKMD_DIAG_UAT_QUERY_CTL) {
        struct agxkmd_diag_uat_query *query;
        size_t queryLen;

        if (InputBufferLength < sizeof(*query) ||
            OutputBufferLength < sizeof(*query)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*query),
                                               (PVOID *)&query, &queryLen);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        if (query->pad0 != 0) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        status = AgxkmdUatDiagQuery(devCtx, query);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                          sizeof(*query));
        return;
    }

    if ((uint32_t)IoControlCode == AGXKMD_DIAG_SUBMIT_QUERY_CTL) {
        struct agxkmd_diag_submit_query *query;
        size_t queryLen;

        /* Submit diagnostics traverse live completion/queue/firmware-owned
         * state.  Once the completion path is poisoned that state is exactly
         * what the device-loss latch declares unsafe.  This diagnostic is
         * dispatched before the normal UAPI gate below, so it needs the same
         * fail-closed check here; otherwise an after-fault query bypasses the
         * gate and can hang or fault in the syscall. */
        if (InterlockedCompareExchange(
                &devCtx->CompletionPathPoisoned, 0, 0) != 0) {
            WdfRequestComplete(Request, STATUS_DEVICE_REMOVED);
            return;
        }
        if (InputBufferLength < sizeof(*query) ||
            OutputBufferLength < sizeof(*query)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*query),
                                               (PVOID *)&query, &queryLen);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        if (query->pad0 != 0) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        status = AgxkmdSubmitDiagQuery(devCtx, query);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        /* Piggyback the AXGT v7 RX-watermark sample on the query the
         * post-run tooling already issues, and republish, so a `reg`
         * capture taken after a workload carries MEASURED channel
         * watermarks (chan_watermarks_sampled bits set) instead of the
         * boot-time NOT-SAMPLED zeros. PASSIVE_LEVEL, read-only over
         * driver-owned mappings; see AgxkmdTelemetrySampleRxWatermarks. */
        AgxkmdTelemetrySampleRxWatermarks(devCtx);
        AgxkmdPublishStartTelemetry(devCtx);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                          sizeof(*query));
        return;
    }

    if (agxkmd_ioctl_id_from_ctl((uint32_t)IoControlCode, &id) != 0) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    /*
     * DEVICE-DEAD GATE. Once a firmware fault/timeout poisons the completion
     * path, refuse every operation that creates new GPU-visible state or
     * publishes work.  Those paths can otherwise walk torn-down firmware or
     * queue state and bugcheck in the syscall (the original reason for this
     * gate).
     *
     * Do not, however, reject the host-only lifetime surface.  BO backing is
     * still an MDL owned by this driver, and syncobjs/object records are still
     * host bookkeeping.  Vulkan must be able to GEM_MMAP completed/readback
     * memory and to destroy existing objects after device loss.  Rejecting
     * GEM_MMAP here made hk_MapMemory fail after a terminal Event even though
     * the PnP device and BO were valid, and blocked the very readback needed
     * to diagnose the fault.  The portable exhaustive classifier keeps the
     * safety boundary explicit and host-tested.
     */
    if (InterlockedCompareExchange(&devCtx->CompletionPathPoisoned, 0, 0) !=
            0 &&
        !agxkmd_ioctl_allowed_after_device_loss(id)) {
        WdfRequestComplete(Request, STATUS_DEVICE_REMOVED);
        return;
    }

    /* Recover the exact in/out sizes this id requires from kmd_uapi.h's own
     * dir+size encoding (single source of truth -- see file comment). This
     * call cannot fail and `ctl` cannot mismatch IoControlCode:
     * agxkmd_ioctl_id_from_ctl() just proved id is the unique id with
     * NTASI_KMD_UAPI_CTL(id) == IoControlCode, and cmd_to_ctl() computes
     * ctl the same way from the same id's canonical drm_cmd. The check is
     * kept anyway as a live assertion, not a silent assumption. */
    if (ntasi_kmd_uapi_cmd_to_ctl(g_AgxkmdCanonicalDrmCmd[id], &ctl, &inSize, &outSize) != 0 ||
        ctl != (uint32_t)IoControlCode) {
        WdfRequestComplete(Request, STATUS_INTERNAL_ERROR);
        return;
    }

    if (InputBufferLength < inSize || OutputBufferLength < outSize) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    /* Keep one DRM-file-equivalent handle's ownership vectors and dependent
     * object lifetimes coherent while preserving parallel dispatch between
     * independent clients. Handlers are synchronous even when a wait request
     * is pended: they install its cancel/completion state before returning. */
    status = WdfWaitLockAcquire(fileCtx->OperationLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    /* The handler owns retrieving its specific struct, validating it,
     * doing the work, and completing or pending Request. */
    (VOID) g_AgxkmdHandlers[id](devCtx, fileCtx, Request);
    WdfWaitLockRelease(fileCtx->OperationLock);
}

VOID
AgxkmdEvtIoStop(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request,
                _In_ ULONG ActionFlags)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT requestContext =
        AgxkmdGetAsyncRequestContext(Request);
    PAGXKMD_DEVICE_CONTEXT dev = requestContext->Dev;
    NTSTATUS status;
    LONG claim;

    UNREFERENCED_PARAMETER(Queue);

    if (InterlockedCompareExchange(
            &requestContext->RequestKind, 0, 0) ==
            AGXKMD_REQUEST_KIND_SYNC_WAIT) {
        BOOLEAN requeue =
            (ActionFlags & WdfRequestStopActionPurge) == 0 ? TRUE : FALSE;

        if (!AgxkmdSyncWaitStop(Request, requeue))
            WdfRequestStopAcknowledge(Request, FALSE);
        return;
    }

    /* The pool-backed submission context may be freed by the PASSIVE worker.
     * EvtIoStop therefore communicates only through the preallocated WDF
     * request context, whose lifetime is the request's lifetime.  A small
     * claim closes the final stop-vs-complete window without ever taking a
     * raw submission pointer. */
    claim = InterlockedCompareExchange(
        &requestContext->StopCompletionClaim, 1, 0);
    if (claim != 0) {
        /* Claim 1 cannot recur for one framework stop callback. Claim 2
         * means the worker/cancel path has exclusive completion ownership;
         * touching or acknowledging Request here would race that completion. */
        NT_ASSERT(claim == 2);
        return;
    }
    if (dev == NULL) {
        WdfRequestStopAcknowledge(Request, FALSE);
        InterlockedExchange(&requestContext->StopCompletionClaim, 0);
        return;
    }
    /* Publish stop intent before waiting for QueueLock. The retained ASC
     * mailbox retry owns that passive lock while it probes, but observes this
     * preallocated atomic between 1 ms attempts and exits promptly. */
    InterlockedExchange(&requestContext->StopRequested, 1);
    status = WdfWaitLockAcquire(dev->QueueLock, NULL);
    WdfRequestStopAcknowledge(Request, FALSE);
    /* No request access follows this publication. Clearing while QueueLock
     * is held lets EvtRequestCancel use that lock as a rundown barrier. */
    InterlockedExchange(&requestContext->StopCompletionClaim, 0);
    if (NT_SUCCESS(status))
        WdfWaitLockRelease(dev->QueueLock);
    AgxkmdAsyncSubmissionKick(dev);
}

VOID
AgxkmdEvtIoResume(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request)
{
    PAGXKMD_ASYNC_REQUEST_CONTEXT requestContext =
        AgxkmdGetAsyncRequestContext(Request);

    UNREFERENCED_PARAMETER(Queue);
    if (InterlockedCompareExchange(
            &requestContext->RequestKind, 0, 0) ==
            AGXKMD_REQUEST_KIND_SYNC_WAIT) {
        if (requestContext->Dev != NULL)
            AgxkmdSyncWaitService(requestContext->Dev);
        return;
    }
    /* EvtIoStop retains this request only long enough for the existing
     * PASSIVE worker to finish its reversible cancellation transaction.
     * A power-policy resume never clears that terminal intent; it only
     * guarantees forward progress if the original kick was coalesced. */
    if (requestContext->Dev != NULL)
        AgxkmdAsyncSubmissionKick(requestContext->Dev);
}

/*
 * User-buffer marshalling for the out-of-line arrays/pointers embedded in
 * an already-shape-validated ioctl struct (drm_asahi_vm_bind::userptr,
 * drm_asahi_submit::cmdbuf/syncs, drm_asahi_get_params::pointer). Real
 * kernel-mode technique, not a TODO_GPU stub: this never touches GPU state,
 * only the calling process's user address space, in the calling thread's
 * context (guaranteed here because WdfDeviceIoBuffered dispatches
 * synchronously on the requesting thread at PASSIVE_LEVEL -- the same
 * assumption every ProbeForRead/Write caller in the WDK relies on).
 */
NTSTATUS
AgxkmdCopyInFromUser(_In_ PVOID UserVa, _Out_writes_bytes_(Size) PVOID KernelBuf, _In_ SIZE_T Size)
{
    if (Size == 0)
        return STATUS_SUCCESS;

    __try {
        ProbeForRead(UserVa, Size, sizeof(UCHAR));
        RtlCopyMemory(KernelBuf, UserVa, Size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_ACCESS_VIOLATION;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdCopyOutToUser(_In_ PVOID UserVa, _In_reads_bytes_(Size) PVOID KernelBuf, _In_ SIZE_T Size)
{
    if (Size == 0)
        return STATUS_SUCCESS;

    __try {
        ProbeForWrite(UserVa, Size, sizeof(UCHAR));
        RtlCopyMemory(UserVa, KernelBuf, Size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_ACCESS_VIOLATION;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdNtStatusFromObjStatus(int ObjStatus)
{
    switch (ObjStatus) {
    case AGXKMD_OK:
        return STATUS_SUCCESS;
    case AGXKMD_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXKMD_ERR_NOT_FOUND:
        return STATUS_INVALID_HANDLE;
    case AGXKMD_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXKMD_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case AGXKMD_ERR_CONFLICT:
        return STATUS_CONFLICTING_ADDRESSES;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}
