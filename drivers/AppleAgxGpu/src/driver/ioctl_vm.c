/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- VM_CREATE / VM_DESTROY / VM_BIND. See ../../README.md SS4
 * "Object model" (device -> VM) and SS4 "Memory (UAT)".
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

#define AGXKMD_BIND_BATCH_POOL_TAG 'BXGA' /* "AGXB": copied VM_BIND batch */

NTSTATUS
AgxkmdIoctlVmCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_vm_create *args;
    NTSTATUS status;
    size_t len;
    uint32_t vmId;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_vm_create(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    if (AgxkmdObjVmCreate(Dev, args->kernel_start, args->kernel_end, &vmId) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Allocate a real aligned TTBR0 page-table root. If firmware/TTBAT is
     * already live, uat.c also publishes the context under the handoff lock;
     * otherwise it remains staged and VM_BIND fails with DEVICE_NOT_READY. */
    status = AgxkmdUatContextCreate(Dev, vmId, args->kernel_start, args->kernel_end);
    if (!NT_SUCCESS(status)) {
        (VOID) AgxkmdObjVmDestroy(Dev, vmId);
        WdfRequestComplete(Request, status);
        return status;
    }

    if (FileCtx->OwnedVmCount < AGXKMD_MAX_VMS)
        FileCtx->OwnedVmIds[FileCtx->OwnedVmCount++] = vmId;

    args->vm_id = vmId;
    WdfRequestSetInformation(Request, sizeof(*args));
    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdIoctlVmDestroy(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_vm_destroy *args;
    NTSTATUS status;
    size_t len;
    uint32_t i;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_vm_destroy(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsVm(FileCtx, args->vm_id)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    /* Reject before freeing the staged UAT root. Otherwise the portable
     * destroy could report BUSY after hardware state had already vanished. */
    {
        struct agxkmd_vm vm;
        int rc = AgxkmdObjVmLookup(Dev, args->vm_id, &vm);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
        if (vm.bo_count != 0 || vm.queue_count != 0 || vm.binding_count != 0) {
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }
    }

    /* Hardware first, bookkeeping second: a published context is cleared
     * from TTBAT under the handoff lock and ASID-invalidated before its page
     * tables or portable identity can disappear. */
    status = AgxkmdUatContextDestroy(Dev, args->vm_id);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjVmDestroy(Dev, args->vm_id);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    for (i = 0; i < FileCtx->OwnedVmCount; i++) {
        if (FileCtx->OwnedVmIds[i] == args->vm_id) {
            FileCtx->OwnedVmIds[i] = FileCtx->OwnedVmIds[FileCtx->OwnedVmCount - 1];
            FileCtx->OwnedVmCount--;
            break;
        }
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

/* Record a sticky VM_BIND failure into the device's diag block, mirroring the
 * PREPARE failure pattern in submission_memory.c.  Always called immediately
 * before the request is completed with a failing status, so the sticky record
 * names the exact gate that refused the bind.  A later success never overwrites
 * it.  op may be NULL for header-level failures (no op copied yet); in that case
 * OpIndex is recorded as AGXKMD_DIAG_VMBIND_OP_INDEX_NONE. */
static void
AgxkmdRecordVmBindFailure(
    PAGXKMD_DEVICE_CONTEXT Dev,
    NTSTATUS Status,
    uint32_t Stage,
    uint32_t OpIndex,
    const struct ntasi_kmd_uapi_gem_bind_op *Op,
    uint32_t VmId,
    uint32_t NumBinds)
{
    Dev->DiagLastVmBindFailure.Stage = Stage;
    Dev->DiagLastVmBindFailure.Status = Status;
    Dev->DiagLastVmBindFailure.OpIndex = OpIndex;
    Dev->DiagLastVmBindFailure.VmId = VmId;
    Dev->DiagLastVmBindFailure.NumBinds = NumBinds;
    if (Op != NULL) {
        Dev->DiagLastVmBindFailure.Flags = Op->flags;
        Dev->DiagLastVmBindFailure.Handle = Op->handle;
        Dev->DiagLastVmBindFailure.Offset = Op->offset;
        Dev->DiagLastVmBindFailure.Range = Op->range;
        Dev->DiagLastVmBindFailure.Addr = Op->addr;
    } else {
        Dev->DiagLastVmBindFailure.Flags = 0;
        Dev->DiagLastVmBindFailure.Handle = 0;
        Dev->DiagLastVmBindFailure.Offset = 0;
        Dev->DiagLastVmBindFailure.Range = 0;
        Dev->DiagLastVmBindFailure.Addr = 0;
    }
    /* Non-conflict failures carry no colliding binding; clear so a later
     * conflict record is never misread as belonging to this failure. */
    Dev->DiagLastVmBindFailure.ConflictBoHandle = 0;
    Dev->DiagLastVmBindFailure.ConflictFlags = 0;
    Dev->DiagLastVmBindFailure.ConflictOffset = 0;
    Dev->DiagLastVmBindFailure.ConflictRange = 0;
    Dev->DiagLastVmBindFailure.ConflictAddr = 0;
    KeMemoryBarrier();
    InterlockedIncrement(&Dev->DiagVmBindFailures);
}

/* Variant for the VALIDATE_BATCH conflict gate (AGXKMD_ERR_CONFLICT). Records
 * the failing op exactly like AgxkmdRecordVmBindFailure, plus the pre-existing
 * binding it collided with (located by the caller via a VM snapshot), so the
 * render-path swapchain refusal can be attributed to a concrete address clash.
 * Conflict may be NULL if the colliding record was not located. */
static void
AgxkmdRecordVmBindConflictFailure(
    PAGXKMD_DEVICE_CONTEXT Dev,
    NTSTATUS Status,
    uint32_t Stage,
    uint32_t OpIndex,
    const struct ntasi_kmd_uapi_gem_bind_op *Op,
    const struct agxkmd_binding *Conflict,
    uint32_t VmId,
    uint32_t NumBinds)
{
    Dev->DiagLastVmBindFailure.Stage = Stage;
    Dev->DiagLastVmBindFailure.Status = Status;
    Dev->DiagLastVmBindFailure.OpIndex = OpIndex;
    Dev->DiagLastVmBindFailure.VmId = VmId;
    Dev->DiagLastVmBindFailure.NumBinds = NumBinds;
    if (Op != NULL) {
        Dev->DiagLastVmBindFailure.Flags = Op->flags;
        Dev->DiagLastVmBindFailure.Handle = Op->handle;
        Dev->DiagLastVmBindFailure.Offset = Op->offset;
        Dev->DiagLastVmBindFailure.Range = Op->range;
        Dev->DiagLastVmBindFailure.Addr = Op->addr;
    } else {
        Dev->DiagLastVmBindFailure.Flags = 0;
        Dev->DiagLastVmBindFailure.Handle = 0;
        Dev->DiagLastVmBindFailure.Offset = 0;
        Dev->DiagLastVmBindFailure.Range = 0;
        Dev->DiagLastVmBindFailure.Addr = 0;
    }
    if (Conflict != NULL) {
        Dev->DiagLastVmBindFailure.ConflictBoHandle = Conflict->bo_handle;
        Dev->DiagLastVmBindFailure.ConflictFlags = Conflict->flags;
        Dev->DiagLastVmBindFailure.ConflictOffset = Conflict->offset;
        Dev->DiagLastVmBindFailure.ConflictRange = Conflict->range;
        Dev->DiagLastVmBindFailure.ConflictAddr = Conflict->addr;
    } else {
        Dev->DiagLastVmBindFailure.ConflictBoHandle = 0;
        Dev->DiagLastVmBindFailure.ConflictFlags = 0;
        Dev->DiagLastVmBindFailure.ConflictOffset = 0;
        Dev->DiagLastVmBindFailure.ConflictRange = 0;
        Dev->DiagLastVmBindFailure.ConflictAddr = 0;
    }
    KeMemoryBarrier();
    InterlockedIncrement(&Dev->DiagVmBindFailures);
}

NTSTATUS
AgxkmdIoctlVmBind(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_vm_bind *args;
    NTSTATUS status;
    size_t len;
    uint32_t i;
    struct ntasi_kmd_uapi_gem_bind_op *ops = NULL;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_vm_bind_header(args) != AGXKMD_OK) {
        AgxkmdRecordVmBindFailure(Dev, STATUS_INVALID_PARAMETER,
            AGXKMD_DIAG_VMBIND_HEADER, AGXKMD_DIAG_VMBIND_OP_INDEX_NONE,
            NULL, args->vm_id, args->num_binds);
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxkmdFileOwnsVm(FileCtx, args->vm_id)) {
        AgxkmdRecordVmBindFailure(Dev, STATUS_ACCESS_DENIED,
            AGXKMD_DIAG_VMBIND_NOT_OWN_VM, AGXKMD_DIAG_VMBIND_OP_INDEX_NONE,
            NULL, args->vm_id, args->num_binds);
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    {
        struct agxkmd_vm vm;
        int rc = AgxkmdObjVmLookup(Dev, args->vm_id, &vm);
        if (rc != AGXKMD_OK) {
            status = AgxkmdNtStatusFromObjStatus(rc);
            AgxkmdRecordVmBindFailure(Dev, status,
                AGXKMD_DIAG_VMBIND_VM_LOOKUP, AGXKMD_DIAG_VMBIND_OP_INDEX_NONE,
                NULL, args->vm_id, args->num_binds);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    if (args->num_binds == 0) {
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }

    ops = (struct ntasi_kmd_uapi_gem_bind_op *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)args->num_binds * sizeof(*ops),
        AGXKMD_BIND_BATCH_POOL_TAG);
    if (ops == NULL) {
        AgxkmdRecordVmBindFailure(Dev, STATUS_INSUFFICIENT_RESOURCES,
            AGXKMD_DIAG_VMBIND_ALLOC_OPS, AGXKMD_DIAG_VMBIND_OP_INDEX_NONE,
            NULL, args->vm_id, args->num_binds);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Copy and validate the complete batch before touching a page table.
     * Only the first sizeof(op) bytes of each forward-compatible stride are
     * consumed. This prevents op N from failing after ops [0,N) changed. */
    for (i = 0; i < args->num_binds; i++) {
        PVOID userSlotVa = (PVOID)((uintptr_t)args->userptr + (uintptr_t)i * args->stride);

        status = AgxkmdCopyInFromUser(userSlotVa, &ops[i], sizeof(ops[i]));
        if (!NT_SUCCESS(status)) {
            AgxkmdRecordVmBindFailure(Dev, status,
                AGXKMD_DIAG_VMBIND_COPYIN, i, &ops[i],
                args->vm_id, args->num_binds);
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, status);
            return status;
        }

        if (agxkmd_validate_gem_bind_op(&ops[i]) != AGXKMD_OK) {
            AgxkmdRecordVmBindFailure(Dev, STATUS_INVALID_PARAMETER,
                AGXKMD_DIAG_VMBIND_VALIDATE_OP, i, &ops[i],
                args->vm_id, args->num_binds);
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }

        if ((ops[i].flags & NTASI_KMD_UAPI_BIND_UNBIND) == 0) {
            struct agxkmd_bo bo;
            int rc;
            if (!AgxkmdFileOwnsBo(FileCtx, ops[i].handle)) {
                AgxkmdRecordVmBindFailure(Dev, STATUS_ACCESS_DENIED,
                    AGXKMD_DIAG_VMBIND_NOT_OWN_BO, i, &ops[i],
                    args->vm_id, args->num_binds);
                ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
                WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
                return STATUS_ACCESS_DENIED;
            }
            rc = AgxkmdObjBoLookup(Dev, ops[i].handle, &bo);
            if (rc != AGXKMD_OK) {
                status = AgxkmdNtStatusFromObjStatus(rc);
                AgxkmdRecordVmBindFailure(Dev, status,
                    AGXKMD_DIAG_VMBIND_BO_LOOKUP, i, &ops[i],
                    args->vm_id, args->num_binds);
                ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
                WdfRequestComplete(Request, status);
                return status;
            }
        }
    }

    status = WdfWaitLockAcquire(Dev->BindLock, NULL);
    if (!NT_SUCCESS(status)) {
        AgxkmdRecordVmBindFailure(Dev, status,
            AGXKMD_DIAG_VMBIND_BINDLOCK, AGXKMD_DIAG_VMBIND_OP_INDEX_NONE,
            NULL, args->vm_id, args->num_binds);
        ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjBindingValidateBatch(Dev, args->vm_id, ops, args->num_binds);
        if (rc != AGXKMD_OK) {
            uint32_t failOp = AGXKMD_DIAG_VMBIND_OP_INDEX_NONE;
            const struct agxkmd_binding *conflict = NULL;
            struct agxkmd_binding *snap = NULL;
            uint32_t snapCount = 0;
            uint32_t total = 0;

            status = AgxkmdNtStatusFromObjStatus(rc);

            /* AgxkmdObjBindingApplyBatch short-circuits on the first failing
             * op.  Re-run validation one op at a time against the committed
             * table to identify that op, so the sticky record names the exact
             * bind the swapchain image (or whichever op) collided on.  Each
             * op-by-op call validates against the same committed state the
             * batch call saw, so the first op that fails alone is the one the
             * batch refused on. */
            for (i = 0; i < args->num_binds; i++) {
                int orc = AgxkmdObjBindingValidateBatch(Dev, args->vm_id, &ops[i], 1);
                if (orc != AGXKMD_OK) {
                    failOp = i;
                    break;
                }
            }

            /* For a bind op that conflicts (overlap with an existing record),
             * locate the pre-existing binding it overlaps by snapshotting the
             * VM's committed binding table.  Unbind ops remove mappings, so
             * they never introduce overlap -- skip the scan for them. */
            if (failOp != AGXKMD_DIAG_VMBIND_OP_INDEX_NONE &&
                (ops[failOp].flags & NTASI_KMD_UAPI_BIND_UNBIND) == 0) {
                (VOID)AgxkmdObjBindingSnapshotVm(Dev, args->vm_id, NULL, 0, &total);
                if (total != 0) {
                    snap = (struct agxkmd_binding *)ExAllocatePool2(
                        POOL_FLAG_NON_PAGED,
                        (SIZE_T)total * sizeof(*snap),
                        AGXKMD_BIND_BATCH_POOL_TAG);
                }
                if (snap != NULL) {
                    int src = AgxkmdObjBindingSnapshotVm(Dev, args->vm_id,
                                                         snap, total, &snapCount);
                    if (src == AGXKMD_OK) {
                        uint64_t opAddr = ops[failOp].addr;
                        uint64_t opEnd = opAddr + ops[failOp].range;
                        for (uint32_t b = 0; b < snapCount; b++) {
                            uint64_t bEnd = snap[b].addr + snap[b].range;
                            if (opAddr < bEnd && snap[b].addr < opEnd) {
                                conflict = &snap[b];
                                break;
                            }
                        }
                    }
                }
            }

            if (conflict != NULL) {
                AgxkmdRecordVmBindConflictFailure(Dev, status,
                    AGXKMD_DIAG_VMBIND_VALIDATE_BATCH, failOp, &ops[failOp],
                    conflict, args->vm_id, args->num_binds);
            } else {
                AgxkmdRecordVmBindFailure(Dev, status,
                    AGXKMD_DIAG_VMBIND_VALIDATE_BATCH, failOp,
                    (failOp != AGXKMD_DIAG_VMBIND_OP_INDEX_NONE) ? &ops[failOp] : NULL,
                    args->vm_id, args->num_binds);
            }

            if (snap != NULL)
                ExFreePoolWithTag(snap, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfWaitLockRelease(Dev->BindLock);
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, status);
            return status;
        }
    }

    status = AgxkmdUatBindBatch(Dev, args->vm_id, ops, args->num_binds);
    if (!NT_SUCCESS(status)) {
        AgxkmdRecordVmBindFailure(Dev, status,
            AGXKMD_DIAG_VMBIND_UAT_BIND, AGXKMD_DIAG_VMBIND_OP_INDEX_NONE,
            NULL, args->vm_id, args->num_binds);
        WdfWaitLockRelease(Dev->BindLock);
        ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
        WdfRequestComplete(Request, status);
        return status;
    }

    {
        int rc = AgxkmdObjBindingCommitBatch(Dev, args->vm_id, ops, args->num_binds);
        if (rc != AGXKMD_OK) {
            /* BindLock reserves the registry capacity between shadow
             * preflight and commit, so this indicates internal corruption,
             * not a recoverable capacity race. Hardware has committed and a
             * reset is required before this VM can be trusted. */
            AgxkmdRecordVmBindFailure(Dev, STATUS_INTERNAL_ERROR,
                AGXKMD_DIAG_VMBIND_COMMIT, AGXKMD_DIAG_VMBIND_OP_INDEX_NONE,
                NULL, args->vm_id, args->num_binds);
            WdfWaitLockRelease(Dev->BindLock);
            ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
            WdfRequestComplete(Request, STATUS_INTERNAL_ERROR);
            return STATUS_INTERNAL_ERROR;
        }
    }

    WdfWaitLockRelease(Dev->BindLock);
    ExFreePoolWithTag(ops, AGXKMD_BIND_BATCH_POOL_TAG);
    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}
