/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- WDFSPINLOCK-guarded wrapper around
 * ../portable/agxkmd_objtable.c. This file is the ONLY place that acquires
 * AGXKMD_DEVICE_CONTEXT::ObjTableLock; every ioctl_*.c handler calls these
 * functions, never the bare `agxkmd_*` portable functions directly, so the
 * locking discipline lives in exactly one file (README.md SS5 "Object
 * model" / SS3 "Dispatch").
 *
 * None of this requires hardware -- it is real, complete logic, unlike the
 * TODO_GPU()-marked bodies elsewhere in src/driver/.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

#define AGXKMD_OBJ_SHADOW_POOL_TAG 'SXGA' /* "AGXS": transactional shadow */

int
AgxkmdObjVmCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t KernelStart, uint64_t KernelEnd,
                   uint32_t *OutVmId)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_vm_create(&Dev->ObjTable, KernelStart, KernelEnd, OutVmId);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjVmDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_vm_destroy(&Dev->ObjTable, VmId);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjBoCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t Size, uint32_t Flags, uint32_t VmId,
                   uint32_t *OutHandle)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_bo_create(&Dev->ObjTable, Size, Flags, VmId, OutHandle);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjBoClose(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_bo_close(&Dev->ObjTable, Handle);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjBoLookup(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle, struct agxkmd_bo *Out)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_bo_lookup(&Dev->ObjTable, Handle, Out);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjBoSetMapped(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle, BOOLEAN Mapped)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_bo_set_mapped(&Dev->ObjTable, Handle, Mapped ? true : false);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjBindingMap(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint32_t BoHandle,
                     uint64_t Offset, uint64_t Range, uint64_t Addr, uint32_t Flags)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_binding_map(&Dev->ObjTable, VmId, BoHandle, Offset, Range, Addr, Flags);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjBindingUnmap(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint64_t Addr,
                       uint64_t Range)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_binding_unmap(&Dev->ObjTable, VmId, Addr, Range);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjBindingDropBo(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t BoHandle)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_binding_drop_bo(&Dev->ObjTable, BoHandle);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

static int
AgxkmdObjBindingApplyBatch(struct agxkmd_objtable *Table, uint32_t VmId,
                            const struct ntasi_kmd_uapi_gem_bind_op *Ops,
                            uint32_t Count)
{
    for (uint32_t i = 0; i < Count; i++) {
        const struct ntasi_kmd_uapi_gem_bind_op *op = &Ops[i];
        int rc;
        if ((op->flags & NTASI_KMD_UAPI_BIND_UNBIND) != 0)
            rc = agxkmd_binding_unmap(Table, VmId, op->addr, op->range);
        else
            rc = agxkmd_binding_map(Table, VmId, op->handle, op->offset,
                                    op->range, op->addr, op->flags);
        if (rc != AGXKMD_OK)
            return rc;
    }
    return AGXKMD_OK;
}

int
AgxkmdObjBindingValidateBatch(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                               const struct ntasi_kmd_uapi_gem_bind_op *Ops,
                               uint32_t Count)
{
    struct agxkmd_objtable *shadow;
    int rc;

    if (Dev == NULL || (Count != 0 && Ops == NULL))
        return AGXKMD_ERR_ARGUMENT;
    shadow = (struct agxkmd_objtable *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                       sizeof(*shadow),
                                                       AGXKMD_OBJ_SHADOW_POOL_TAG);
    if (shadow == NULL)
        return AGXKMD_ERR_NO_SPACE;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    RtlCopyMemory(shadow, &Dev->ObjTable, sizeof(*shadow));
    WdfSpinLockRelease(Dev->ObjTableLock);
    rc = AgxkmdObjBindingApplyBatch(shadow, VmId, Ops, Count);
    ExFreePoolWithTag(shadow, AGXKMD_OBJ_SHADOW_POOL_TAG);
    return rc;
}

int
AgxkmdObjBindingCommitBatch(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                             const struct ntasi_kmd_uapi_gem_bind_op *Ops,
                             uint32_t Count)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = AgxkmdObjBindingApplyBatch(&Dev->ObjTable, VmId, Ops, Count);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

/*
 * THE 0.11.0.0 0xD1 LIVED HERE. ObjTableLock is a WDFSPINLOCK, so
 * everything between acquire and release runs at DISPATCH_LEVEL -- and this
 * function used to run agxkmd_binding_snapshot_vm() under it, writing the
 * CALLER'S buffer while the lock was held. Both real callers pass
 * POOL_FLAG_PAGED buffers (the diag query's 8192-entry snapshot at
 * uat.c ~2137, and AgxkmdReleaseFileBindings' close-time buffer at
 * device.c ~442): one non-resident page during that write is bugcheck
 * 0xD1, taken WHILE HOLDING ObjTableLock -- which then strands every
 * submit/lookup path behind the dead owner. That is exactly the measured
 * failure: DRIVER_IRQL_NOT_LESS_OR_EQUAL in AppleAgxGpu.sys with CPU 0
 * spinning in KxWaitForLockOwnerShip and no crash dump ever flushed.
 *
 * The fix is the same snapshot-under-lock / work-after-release pattern
 * AgxkmdObjBindingValidateBatch (above) has always used: copy the table
 * into a NONPAGED shadow under the spinlock -- a bounded, nonpageable,
 * fault-free write -- release, then filter into the caller's buffer at
 * PASSIVE where a paged target is legal. Fixing it here, at the choke
 * point, keeps every present and future caller safe regardless of what
 * pool their buffer lives in.
 */
int
AgxkmdObjBindingSnapshotVm(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                            struct agxkmd_binding *Out, uint32_t Capacity,
                            uint32_t *OutCount)
{
    struct agxkmd_objtable *shadow;
    int rc;

    if (Dev == NULL)
        return AGXKMD_ERR_ARGUMENT;
    shadow = (struct agxkmd_objtable *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*shadow), AGXKMD_OBJ_SHADOW_POOL_TAG);
    if (shadow == NULL)
        return AGXKMD_ERR_NO_SPACE;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    RtlCopyMemory(shadow, &Dev->ObjTable, sizeof(*shadow));
    WdfSpinLockRelease(Dev->ObjTableLock);
    rc = agxkmd_binding_snapshot_vm(shadow, VmId, Out, Capacity, OutCount);
    ExFreePoolWithTag(shadow, AGXKMD_OBJ_SHADOW_POOL_TAG);
    return rc;
}

int
AgxkmdObjQueueCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint32_t Priority,
                      uint64_t UscExecBase, uint32_t *OutQueueId)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_queue_create(&Dev->ObjTable, VmId, Priority, UscExecBase, OutQueueId);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjQueueDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_queue_destroy(&Dev->ObjTable, QueueId);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjQueueLookup(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId, struct agxkmd_queue *Out)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_queue_lookup(&Dev->ObjTable, QueueId, Out);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}

int
AgxkmdObjVmLookup(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, struct agxkmd_vm *Out)
{
    int rc;
    WdfSpinLockAcquire(Dev->ObjTableLock);
    rc = agxkmd_vm_lookup(&Dev->ObjTable, VmId, Out);
    WdfSpinLockRelease(Dev->ObjTableLock);
    return rc;
}
