/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- GEM_CREATE, GEM_MMAP_OFFSET, GEM_BIND_OBJECT (PART 1) and
 * the Windows-only GEM_CLOSE / GEM_MMAP / GEM_MUNMAP widening (PART 2). See
 * ../../README.md SS4 "Object model" (VM -> BO) and SS4 "Memory (BO
 * backing via MDLs)".
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"
#include "../../cores/agx-bo-backing-core/agx_bo_backing.h"

#define AGXKMD_BO_PA_POOL_TAG 'PAGB' /* "BGAP": BO UAT-page address vector */
/* A Windows MDL records ByteCount as ULONG.  Keep the rounded allocation
 * representable instead of letting a nominally larger GEM size truncate in
 * the MDL or in the uint32_t UAT-page vector count. */
#define AGXKMD_MAX_BO_ALLOCATION_SIZE \
    ((uint64_t)MAXULONG & ~((uint64_t)NTASI_AGX_UAT_PAGE_SIZE - 1ull))

static NTSTATUS
AgxkmdBoUnmapLocked(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle)
{
    PAGXKMD_BO_BACKING backing;
    KAPC_STATE apcState;
    BOOLEAN attached = FALSE;

    if (Handle == 0 || Handle > AGXKMD_MAX_BOS)
        return STATUS_INVALID_PARAMETER;

    backing = &Dev->BoBackings[Handle - 1u];
    if (!backing->InUse || backing->Mdl == NULL)
        return STATUS_NOT_FOUND;
    if (backing->UserVa == NULL)
        return STATUS_SUCCESS;
    if (backing->OwnerProcess == NULL)
        return STATUS_INTERNAL_ERROR;

    if (backing->OwnerProcess != PsGetCurrentProcess()) {
        KeStackAttachProcess((PRKPROCESS)backing->OwnerProcess, &apcState);
        attached = TRUE;
    }

    MmUnmapLockedPages(backing->UserVa, backing->Mdl);

    if (attached)
        KeUnstackDetachProcess(&apcState);

    ObDereferenceObject(backing->OwnerProcess);
    backing->OwnerProcess = NULL;
    backing->OwnerProcessId = NULL;
    backing->UserVa = NULL;
    (VOID)AgxkmdObjBoSetMapped(Dev, Handle, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdBoReleaseBackingLocked(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle)
{
    PAGXKMD_BO_BACKING backing;
    NTSTATUS status;

    if (Handle == 0 || Handle > AGXKMD_MAX_BOS)
        return STATUS_INVALID_PARAMETER;

    backing = &Dev->BoBackings[Handle - 1u];
    if (!backing->InUse || backing->Mdl == NULL)
        return STATUS_NOT_FOUND;

    status = AgxkmdBoUnmapLocked(Dev, Handle);
    if (!NT_SUCCESS(status))
        return status;

    if (backing->UatPagePas != NULL)
        ExFreePoolWithTag(backing->UatPagePas, AGXKMD_BO_PA_POOL_TAG);
    MmFreePagesFromMdl(backing->Mdl);
    ExFreePool(backing->Mdl);
    RtlZeroMemory(backing, sizeof(*backing));
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdBoGetUatPagePa(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle, uint64_t Offset,
                      uint64_t *OutPa)
{
    PAGXKMD_BO_BACKING backing;
    NTSTATUS status;
    uint64_t pageIndex;

    if (OutPa == NULL || Handle == 0 || Handle > AGXKMD_MAX_BOS ||
        (Offset & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    backing = &Dev->BoBackings[Handle - 1u];
    pageIndex = Offset / NTASI_AGX_UAT_PAGE_SIZE;
    if (!backing->InUse || backing->UatPagePas == NULL ||
        pageIndex >= backing->UatPageCount) {
        WdfWaitLockRelease(Dev->BoLock);
        return STATUS_INVALID_PARAMETER;
    }
    *OutPa = backing->UatPagePas[pageIndex];
    WdfWaitLockRelease(Dev->BoLock);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdBoReleaseBacking(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle)
{
    NTSTATUS status;

    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdBoReleaseBackingLocked(Dev, Handle);
    WdfWaitLockRelease(Dev->BoLock);
    return status;
}

NTSTATUS
AgxkmdBoReleaseAndClose(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle)
{
    struct agxkmd_bo bo;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Handle == 0 || Handle > AGXKMD_MAX_BOS)
        return STATUS_INVALID_PARAMETER;
    rc = AgxkmdObjBoLookup(Dev, Handle, &bo);
    if (rc == AGXKMD_ERR_NOT_FOUND)
        return STATUS_SUCCESS;
    if (rc != AGXKMD_OK)
        return AgxkmdNtStatusFromObjStatus(rc);
    if (bo.binding_count != 0)
        return STATUS_DEVICE_BUSY;

    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdBoReleaseBackingLocked(Dev, Handle);
    /* A prior retry can have released the MDL before its object-table close
     * failed.  Missing backing is therefore the idempotent halfway state. */
    if (status == STATUS_NOT_FOUND)
        status = STATUS_SUCCESS;
    if (NT_SUCCESS(status)) {
        rc = AgxkmdObjBoClose(Dev, Handle);
        if (rc != AGXKMD_OK && rc != AGXKMD_ERR_NOT_FOUND)
            status = AgxkmdNtStatusFromObjStatus(rc);
    }
    WdfWaitLockRelease(Dev->BoLock);
    return status;
}

NTSTATUS
AgxkmdBoFinalizeDeferredClose(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle)
{
    PAGXKMD_BO_BACKING backing;
    struct agxkmd_bo bo;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Handle == 0 || Handle > AGXKMD_MAX_BOS)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    backing = &Dev->BoBackings[Handle - 1u];
    if (!backing->InUse || backing->Mdl == NULL) {
        /* File-close may have won the release-first ordering after the
         * timestamp table became empty. Treat an already-closed backing as
         * successful idempotent finalization, not a failed final release. */
        status = STATUS_SUCCESS;
        goto done;
    }
    if (!backing->DeferredClose) {
        status = STATUS_SUCCESS;
        goto done;
    }
    rc = AgxkmdObjBoLookup(Dev, Handle, &bo);
    if (rc != AGXKMD_OK) {
        status = AgxkmdNtStatusFromObjStatus(rc);
        goto done;
    }
    if (bo.binding_count != 0) {
        status = STATUS_DEVICE_BUSY;
        goto done;
    }
    status = AgxkmdBoReleaseBackingLocked(Dev, Handle);
    if (!NT_SUCCESS(status))
        goto done;
    rc = AgxkmdObjBoClose(Dev, Handle);
    if (rc != AGXKMD_OK)
        status = AgxkmdNtStatusFromObjStatus(rc);
done:
    WdfWaitLockRelease(Dev->BoLock);
    return status;
}

NTSTATUS
AgxkmdIoctlGemCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_gem_create *args;
    NTSTATUS status;
    size_t len;
    uint32_t handle;
    SIZE_T allocationSize;
    PHYSICAL_ADDRESS lowAddress;
    PHYSICAL_ADDRESS highAddress;
    PHYSICAL_ADDRESS skipBytes;
    MEMORY_CACHING_TYPE cacheType;
    PMDL mdl;
    uint64_t *uatPagePas;
    uint32_t uatPageCount;
    PPFN_NUMBER pfns;
    size_t convertedUatPageCount;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_gem_create(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    if ((args->flags & NTASI_KMD_UAPI_GEM_VM_PRIVATE) != 0) {
        struct agxkmd_vm vm;
        int rc;
        if (!AgxkmdFileOwnsVm(FileCtx, args->vm_id)) {
            WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
            return STATUS_ACCESS_DENIED;
        }
        rc = AgxkmdObjVmLookup(Dev, args->vm_id, &vm);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    if (args->size > AGXKMD_MAX_BO_ALLOCATION_SIZE) {
        WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
        return STATUS_INVALID_BUFFER_SIZE;
    }
    if (args->size > (uint64_t)(MAXSIZE_T - (NTASI_AGX_UAT_PAGE_SIZE - 1u))) {
        WdfRequestComplete(Request, STATUS_INTEGER_OVERFLOW);
        return STATUS_INTEGER_OVERFLOW;
    }
    allocationSize = ((SIZE_T)args->size + (NTASI_AGX_UAT_PAGE_SIZE - 1u)) &
                     ~((SIZE_T)NTASI_AGX_UAT_PAGE_SIZE - 1u);
    cacheType = (args->flags & NTASI_KMD_UAPI_GEM_WRITEBACK) != 0
                    ? MmCached
                    : MmWriteCombined;

    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    /* Allocate the portable handle first, then roll it back if the MDL
     * allocation cannot be satisfied in full. */
    if (AgxkmdObjBoCreate(Dev, args->size, args->flags, args->vm_id, &handle) != AGXKMD_OK) {
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    lowAddress.QuadPart = 0;
    /* The UAT leaf format has a fixed 48-bit physical-address field. Keep
     * the allocator inside that representable range instead of allocating
     * first and assuming the returned PFNs happen to fit. */
    highAddress.QuadPart = 0x0000ffffffffffffull;
    /* With REQUIRE_CONTIGUOUS_CHUNKS, a nonzero power-of-two SkipBytes is
     * the chunk size and alignment contract. Windows therefore returns an
     * MDL made of exact, aligned 16-KiB physical groups. FULLY_REQUIRED
     * makes the allocation atomic: a partial MDL is never publishable. */
    skipBytes.QuadPart = NTASI_AGX_UAT_PAGE_SIZE;
    mdl = MmAllocatePagesForMdlEx(lowAddress, highAddress, skipBytes,
                                  allocationSize, cacheType,
                                  MM_ALLOCATE_FULLY_REQUIRED |
                                      MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
    if (mdl == NULL) {
        (VOID)AgxkmdObjBoClose(Dev, handle);
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* The allocation flags are an OS guarantee, but prove the entire MDL
     * before publishing it. This catches an undersized/invalid MDL without
     * exposing partial UAT-page output or guessing from a first PFN. */
    if (PAGE_SIZE > NTASI_AGX_UAT_PAGE_SIZE ||
        (NTASI_AGX_UAT_PAGE_SIZE % PAGE_SIZE) != 0) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        (VOID)AgxkmdObjBoClose(Dev, handle);
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return STATUS_NOT_SUPPORTED;
    }
    if (MmGetMdlByteCount(mdl) != allocationSize) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        (VOID)AgxkmdObjBoClose(Dev, handle);
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    uatPageCount = (uint32_t)(allocationSize / NTASI_AGX_UAT_PAGE_SIZE);
    uatPagePas = (uint64_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             (SIZE_T)uatPageCount * sizeof(*uatPagePas),
                                             AGXKMD_BO_PA_POOL_TAG);
    if (uatPagePas == NULL) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        (VOID)AgxkmdObjBoClose(Dev, handle);
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    pfns = MmGetMdlPfnArray(mdl);
    if (ntasi_agx_bo_pfns_to_uat_pages(
            (const uint64_t *)pfns, allocationSize / PAGE_SIZE, PAGE_SHIFT,
            48u, uatPagePas, uatPageCount, &convertedUatPageCount) !=
            NTASI_AGX_BO_BACKING_OK ||
        convertedUatPageCount != uatPageCount) {
        ExFreePoolWithTag(uatPagePas, AGXKMD_BO_PA_POOL_TAG);
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        (VOID)AgxkmdObjBoClose(Dev, handle);
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Dev->BoBackings[handle - 1u].InUse = TRUE;
    Dev->BoBackings[handle - 1u].Mdl = mdl;
    Dev->BoBackings[handle - 1u].Size = allocationSize;
    Dev->BoBackings[handle - 1u].CacheType = cacheType;
    Dev->BoBackings[handle - 1u].UatPageCount = uatPageCount;
    Dev->BoBackings[handle - 1u].UatPagePas = uatPagePas;
    WdfWaitLockRelease(Dev->BoLock);

    FileCtx->OwnedBoHandles[FileCtx->OwnedBoCount++] = handle;
    args->handle = handle;
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*args));
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlGemMmapOffset(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_gem_mmap_offset *args;
    NTSTATUS status;
    size_t len;
    struct agxkmd_bo bo;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_gem_mmap_offset(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsBo(FileCtx, args->handle)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    {
        int rc = AgxkmdObjBoLookup(Dev, args->handle, &bo);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    if (!Dev->BoBackings[args->handle - 1u].InUse ||
        Dev->BoBackings[args->handle - 1u].Mdl == NULL) {
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_NOT_FOUND);
        return STATUS_NOT_FOUND;
    }
    if (Dev->NextMmapOffsetToken > UINT64_MAX - 0x1000u) {
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Windows consumers use GEM_MMAP (id 21) to map the verified backing MDL
     * directly. This is deliberately the same fresh, never-cached token as
     * the overlay shim: it preserves the upstream ioctl sequence without
     * pretending that a Windows numeric value is a POSIX mmap(2) offset. */
    Dev->NextMmapOffsetToken += 0x1000u;
    args->offset = Dev->NextMmapOffsetToken;
    WdfWaitLockRelease(Dev->BoLock);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*args));
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlGemBindObject(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_gem_bind_object *args;
    NTSTATUS status;
    size_t len;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_gem_bind_object(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (args->op == NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND &&
        !AgxkmdFileOwnsBo(FileCtx, args->handle)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    if (args->op == NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND) {
        struct agxkmd_bo bo;
        int rc = AgxkmdObjBoLookup(Dev, args->handle, &bo);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
        status = AgxkmdTimestampBind(
            Dev, FileCtx->TimestampOwnerId, args->handle, bo.size,
            args->offset, args->range, &args->object_handle);
    } else {
        status = AgxkmdTimestampUnbind(
            Dev, FileCtx->TimestampOwnerId, args->object_handle);
    }
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*args));
    return STATUS_SUCCESS;
}

/* ================= PART 2: Windows GEM lifecycle widening ================= */

NTSTATUS
AgxkmdIoctlGemClose(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_gem_close *args;
    NTSTATUS status;
    size_t len;
    uint32_t i;
    struct agxkmd_bo bo;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_gem_close(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    if (!AgxkmdFileOwnsBo(FileCtx, args->handle)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    {
        int rc = AgxkmdObjBoLookup(Dev, args->handle, &bo);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }
    if (bo.binding_count != 0) {
        /* Linux closes by dropping every mapping first. The explicit Windows
         * GEM_CLOSE contract requires the client to VM_UNBIND first; retaining
         * both BO and backing is the only safe outcome because freeing the MDL
         * would leave live GPU PTEs pointing at released physical pages. */
        WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }
    {
        BOOLEAN timestampReferenced = TRUE;

        status = AgxkmdTimestampBoReferenced(
            Dev, FileCtx->TimestampOwnerId, args->handle,
            &timestampReferenced);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return status;
        }
        if (timestampReferenced) {
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }
    }

    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    /* Binding count was proven zero before acquiring BoLock. */
    status = AgxkmdBoReleaseBackingLocked(Dev, args->handle);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Dev->BoLock);
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjBoClose(Dev, args->handle);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, status);
            return status;
        }
    }
    WdfWaitLockRelease(Dev->BoLock);

    for (i = 0; i < FileCtx->OwnedBoCount; i++) {
        if (FileCtx->OwnedBoHandles[i] == args->handle) {
            FileCtx->OwnedBoHandles[i] = FileCtx->OwnedBoHandles[FileCtx->OwnedBoCount - 1];
            FileCtx->OwnedBoCount--;
            break;
        }
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlGemMmap(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_gem_mmap *args;
    NTSTATUS status;
    size_t len;
    struct agxkmd_bo bo;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_gem_mmap(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsBo(FileCtx, args->handle)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjBoLookup(Dev, args->handle, &bo);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    {
        PAGXKMD_BO_BACKING backing = &Dev->BoBackings[args->handle - 1u];
        PVOID requested = (PVOID)(ULONG_PTR)args->fixed_va;
        PVOID userVa = NULL;

        if (!backing->InUse || backing->Mdl == NULL) {
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, STATUS_NOT_FOUND);
            return STATUS_NOT_FOUND;
        }
        if (backing->UserVa != NULL || bo.mapped) {
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }

        __try {
            userVa = MmMapLockedPagesSpecifyCache(backing->Mdl, UserMode,
                                                   backing->CacheType,
                                                   requested, FALSE,
                                                   NormalPagePriority |
                                                       MdlMappingNoExecute);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            status = GetExceptionCode();
        }
        if (userVa == NULL) {
            if (NT_SUCCESS(status))
                status = STATUS_INSUFFICIENT_RESOURCES;
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, status);
            return status;
        }
        if (requested != NULL && userVa != requested) {
            MmUnmapLockedPages(userVa, backing->Mdl);
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, STATUS_CONFLICTING_ADDRESSES);
            return STATUS_CONFLICTING_ADDRESSES;
        }

        backing->UserVa = userVa;
        backing->OwnerProcess = PsGetCurrentProcess();
        ObReferenceObject(backing->OwnerProcess);
        backing->OwnerProcessId = PsGetCurrentProcessId();
        (VOID)AgxkmdObjBoSetMapped(Dev, args->handle, TRUE);
        args->user_va = (uint64_t)(ULONG_PTR)userVa;
    }

    WdfWaitLockRelease(Dev->BoLock);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*args));
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlGemMunmap(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_gem_munmap *args;
    NTSTATUS status;
    size_t len;
    struct agxkmd_bo bo;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_gem_munmap(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsBo(FileCtx, args->handle)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjBoLookup(Dev, args->handle, &bo);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, status);
            return status;
        }
        if (!bo.mapped) {
            WdfWaitLockRelease(Dev->BoLock);
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }
    }

    status = AgxkmdBoUnmapLocked(Dev, args->handle);
    WdfWaitLockRelease(Dev->BoLock);
    WdfRequestComplete(Request, status);
    return status;
}
