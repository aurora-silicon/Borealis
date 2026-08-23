/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Context-0 timestamp BO lifetime. The portable core owns namespace/DVA
 * identity; this adapter performs the real BO-page snapshot and transactional
 * UAT map/unmap at PASSIVE_LEVEL.
 */

#include "agxkmd.h"

#define AGXKMD_TIMESTAMP_PA_POOL_TAG 'PTGA' /* "AGTP" */

static NTSTATUS
AgxkmdTimestampCoreStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_TIMESTAMP_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_TIMESTAMP_ERR_ARGUMENT:
    case NTASI_AGX_TIMESTAMP_ERR_ALIGNMENT:
    case NTASI_AGX_TIMESTAMP_ERR_RANGE:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_TIMESTAMP_ERR_OVERFLOW:
        return STATUS_INTEGER_OVERFLOW;
    case NTASI_AGX_TIMESTAMP_ERR_CAPACITY:
    case NTASI_AGX_TIMESTAMP_ERR_ADDRESS_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_TIMESTAMP_ERR_OWNERSHIP:
        return STATUS_ACCESS_DENIED;
    case NTASI_AGX_TIMESTAMP_ERR_STALE:
    case NTASI_AGX_TIMESTAMP_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case NTASI_AGX_TIMESTAMP_ERR_STATE:
    case NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE:
    case NTASI_AGX_TIMESTAMP_ERR_REFCOUNT:
    default:
        return STATUS_DEVICE_BUSY;
    }
}

static NTSTATUS
AgxkmdTimestampPlatformStatus(
    int Status,
    const struct ntasi_agx_timestamp_platform_result *Result)
{
    if (Status == NTASI_AGX_TIMESTAMP_PLATFORM_OK)
        return STATUS_SUCCESS;
    if (Result != NULL && Result->platform_status != 0)
        return (NTSTATUS)Result->platform_status;
    if (Result != NULL && Result->core_status != NTASI_AGX_TIMESTAMP_OK)
        return AgxkmdTimestampCoreStatus(Result->core_status);
    if (Status == NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ARGUMENT)
        return STATUS_INVALID_PARAMETER;
    return STATUS_INTERNAL_ERROR;
}

static int32_t
AgxkmdTimestampPlatformMap(void *Context, uint32_t BoHandle,
                            uint64_t BoOffset, uint64_t Dva,
                            uint64_t Range)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Context;
    PAGXKMD_BO_BACKING backing;
    uint64_t *physicalPages;
    uint64_t firstPage;
    SIZE_T pageCount;
    NTSTATUS status;

    if (dev == NULL || BoHandle == 0 || BoHandle > AGXKMD_MAX_BOS ||
        Range == 0 ||
        ((BoOffset | Dva | Range) &
         (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return (int32_t)STATUS_INVALID_PARAMETER;
    pageCount = (SIZE_T)(Range / NTASI_AGX_UAT_PAGE_SIZE);
    firstPage = BoOffset / NTASI_AGX_UAT_PAGE_SIZE;
    if (pageCount == 0 || pageCount > MAXSIZE_T / sizeof(*physicalPages) ||
        firstPage > UINT64_MAX - pageCount)
        return (int32_t)STATUS_INTEGER_OVERFLOW;

    physicalPages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, pageCount * sizeof(*physicalPages),
        AGXKMD_TIMESTAMP_PA_POOL_TAG);
    if (physicalPages == NULL)
        return (int32_t)STATUS_INSUFFICIENT_RESOURCES;

    status = WdfWaitLockAcquire(dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        goto done;
    backing = &dev->BoBackings[BoHandle - 1u];
    if (!backing->InUse || backing->Mdl == NULL ||
        backing->UatPagePas == NULL ||
        firstPage + pageCount > backing->UatPageCount) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        RtlCopyMemory(physicalPages, &backing->UatPagePas[firstPage],
                      pageCount * sizeof(*physicalPages));
        status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(dev->BoLock);
    if (!NT_SUCCESS(status))
        goto done;

    /* TimestampLock remains held by the caller. BoLock is deliberately not
     * held across UAT allocation/mutation (the established UAT lock order may
     * itself consult BO state). The PREPARED timestamp slot prevents GEM_CLOSE
     * from releasing the copied physical pages during this interval. */
    status = AgxkmdUatKernelMapPages(dev, Dva, physicalPages, pageCount,
                                     AgxkmdUatKernelFwSharedRw);
done:
    ExFreePoolWithTag(physicalPages, AGXKMD_TIMESTAMP_PA_POOL_TAG);
    return (int32_t)status;
}

static int32_t
AgxkmdTimestampPlatformUnmap(void *Context, uint64_t Dva, uint64_t Range)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Context;
    SIZE_T pageCount;

    if (dev == NULL || Range == 0 ||
        ((Dva | Range) & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return (int32_t)STATUS_INVALID_PARAMETER;
    pageCount = (SIZE_T)(Range / NTASI_AGX_UAT_PAGE_SIZE);
    if (pageCount == 0)
        return (int32_t)STATUS_INTEGER_OVERFLOW;
    return (int32_t)AgxkmdUatKernelUnmapPages(dev, Dva, pageCount);
}

static int32_t
AgxkmdTimestampPlatformDeferClose(void *Context, uint32_t BoHandle)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Context;
    PAGXKMD_BO_BACKING backing;
    NTSTATUS status;

    if (dev == NULL || BoHandle == 0 || BoHandle > AGXKMD_MAX_BOS)
        return (int32_t)STATUS_INVALID_PARAMETER;
    /* Caller holds TimestampLock, establishing the close-handoff order:
     * TimestampLock -> BoLock. Final release uses the same first lock and
     * therefore cannot pass between the reference query and this mark. */
    status = WdfWaitLockAcquire(dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return (int32_t)status;
    backing = &dev->BoBackings[BoHandle - 1u];
    if (!backing->InUse || backing->Mdl == NULL)
        status = STATUS_NOT_FOUND;
    else {
        backing->DeferredClose = TRUE;
        status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(dev->BoLock);
    return (int32_t)status;
}

static struct ntasi_agx_timestamp_platform_ops
AgxkmdTimestampPlatformOps(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_agx_timestamp_platform_ops ops = {
        Dev, AgxkmdTimestampPlatformMap, AgxkmdTimestampPlatformUnmap,
        AgxkmdTimestampPlatformDeferClose
    };

    return ops;
}

NTSTATUS
AgxkmdTimestampBind(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                     uint32_t BoHandle, uint64_t BoSize, uint64_t Offset,
                     uint64_t Range, uint32_t *ObjectHandle)
{
    struct ntasi_agx_timestamp_bind_request request = {
        OwnerId, BoHandle, 0, BoSize, Offset, Range
    };
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_platform_ops ops;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || ObjectHandle == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    ops = AgxkmdTimestampPlatformOps(Dev);
    rc = ntasi_agx_timestamp_platform_bind(&Dev->TimestampObjects, &ops,
                                            &request, ObjectHandle, &result);
    WdfWaitLockRelease(Dev->TimestampLock);
    return AgxkmdTimestampPlatformStatus(rc, &result);
}

NTSTATUS
AgxkmdTimestampUnbind(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                       uint32_t ObjectHandle)
{
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_platform_ops ops;
    NTSTATUS status;
    int rc;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    ops = AgxkmdTimestampPlatformOps(Dev);
    rc = ntasi_agx_timestamp_platform_unbind(
        &Dev->TimestampObjects, &ops, OwnerId, ObjectHandle, &result);
    WdfWaitLockRelease(Dev->TimestampLock);
    return AgxkmdTimestampPlatformStatus(rc, &result);
}

NTSTATUS
AgxkmdTimestampResolve(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                        uint32_t ObjectHandle, uint64_t Offset, uint64_t *Dva)
{
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Dva == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    rc = ntasi_agx_timestamp_resolve(&Dev->TimestampObjects, OwnerId,
                                      ObjectHandle, Offset, Dva);
    WdfWaitLockRelease(Dev->TimestampLock);
    return AgxkmdTimestampCoreStatus(rc);
}

NTSTATUS
AgxkmdTimestampRetain(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                       uint32_t ObjectHandle,
                       struct ntasi_agx_timestamp_reference *Reference)
{
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Reference == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    rc = ntasi_agx_timestamp_retain(&Dev->TimestampObjects, OwnerId,
                                     ObjectHandle, Reference);
    WdfWaitLockRelease(Dev->TimestampLock);
    return AgxkmdTimestampCoreStatus(rc);
}

NTSTATUS
AgxkmdTimestampRelease(PAGXKMD_DEVICE_CONTEXT Dev,
                        struct ntasi_agx_timestamp_reference *Reference)
{
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_bo_references boReferences = {0};
    struct ntasi_agx_timestamp_platform_ops ops;
    uint64_t ownerId;
    uint32_t boHandle;
    BOOLEAN finalizeDeferred = FALSE;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Reference == NULL)
        return STATUS_INVALID_PARAMETER;
    ownerId = Reference->owner_id;
    boHandle = Reference->bo_handle;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    ops = AgxkmdTimestampPlatformOps(Dev);
    rc = ntasi_agx_timestamp_platform_release(
        &Dev->TimestampObjects, &ops, Reference, &result);
    if (rc == NTASI_AGX_TIMESTAMP_PLATFORM_OK && ownerId != 0 &&
        boHandle != 0 &&
        ntasi_agx_timestamp_query_bo_references(
            &Dev->TimestampObjects, ownerId, boHandle, &boReferences) ==
            NTASI_AGX_TIMESTAMP_OK &&
        boReferences.object_count == 0)
        finalizeDeferred = TRUE;
    WdfWaitLockRelease(Dev->TimestampLock);
    status = AgxkmdTimestampPlatformStatus(rc, &result);
    if (NT_SUCCESS(status) && finalizeDeferred)
        return AgxkmdBoFinalizeDeferredClose(Dev, boHandle);
    return status;
}

NTSTATUS
AgxkmdTimestampOwnerCleanup(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId)
{
    struct ntasi_agx_timestamp_platform_ops ops;
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;

    if (Dev == NULL || OwnerId == 0)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    ops = AgxkmdTimestampPlatformOps(Dev);
    for (uint32_t index = 0;
         index < NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY; ++index) {
        struct ntasi_agx_timestamp_slot *slot =
            &Dev->TimestampObjects.slots[index];

        if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_FREE ||
            slot->owner_id != OwnerId)
            continue;
        if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_VISIBLE) {
            struct ntasi_agx_timestamp_platform_result platformResult = {0};
            int rc = ntasi_agx_timestamp_platform_unbind(
                &Dev->TimestampObjects, &ops, OwnerId,
                slot->object_handle, &platformResult);

            status = AgxkmdTimestampPlatformStatus(rc, &platformResult);
            if (!NT_SUCCESS(status) && NT_SUCCESS(result))
                result = status;
        }
        /* HIDDEN retains an in-flight submission reference. Transactional
         * states should not coexist with file close under the driver locks;
         * retaining them is safer than guessing whether an irreversible UAT
         * operation already ran. BO teardown below observes every such slot. */
        if (slot->state != NTASI_AGX_TIMESTAMP_SLOT_FREE &&
            NT_SUCCESS(result))
            result = STATUS_DEVICE_BUSY;
    }
    WdfWaitLockRelease(Dev->TimestampLock);
    return result;
}

NTSTATUS
AgxkmdTimestampBoReferenced(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                             uint32_t BoHandle, BOOLEAN *Referenced)
{
    struct ntasi_agx_timestamp_bo_references references = {0};
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Referenced == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    rc = ntasi_agx_timestamp_query_bo_references(
        &Dev->TimestampObjects, OwnerId, BoHandle, &references);
    if (rc == NTASI_AGX_TIMESTAMP_OK)
        *Referenced = references.object_count != 0;
    WdfWaitLockRelease(Dev->TimestampLock);
    return AgxkmdTimestampCoreStatus(rc);
}

NTSTATUS
AgxkmdTimestampPrepareBoClose(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                               uint32_t BoHandle, BOOLEAN *Deferred)
{
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_platform_ops ops;
    uint32_t deferred = 0;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Deferred == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->TimestampLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    ops = AgxkmdTimestampPlatformOps(Dev);
    rc = ntasi_agx_timestamp_platform_prepare_bo_close(
        &Dev->TimestampObjects, &ops, OwnerId, BoHandle, &deferred, &result);
    WdfWaitLockRelease(Dev->TimestampLock);
    if (rc == NTASI_AGX_TIMESTAMP_PLATFORM_OK)
        *Deferred = deferred != 0;
    return AgxkmdTimestampPlatformStatus(rc, &result);
}
