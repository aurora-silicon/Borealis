/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Passive-level Windows owner for Linux Asahi's two per-VM allocators. */

#include "agxkmd.h"

#define AGXKMD_VM_HEAP_RUNTIME_POOL_TAG 'RVGA'

typedef struct _AGXKMD_VM_HEAP_BLOCK_BACKING {
    AGXKMD_KERNEL_ALLOCATION Allocation;
    uint64_t Dva;
    BOOLEAN Mapped;
} AGXKMD_VM_HEAP_BLOCK_BACKING, *PAGXKMD_VM_HEAP_BLOCK_BACKING;

struct _AGXKMD_VM_HEAP_RUNTIME {
    struct ntasi_agx_vm_heap_set Set;
    AGXKMD_VM_HEAP_BLOCK_BACKING
        Backing[NTASI_AGX_VM_HEAP_CLASS_COUNT][NTASI_AGX_HEAP_MAX_BLOCKS];
    uint32_t VmId;
    BOOLEAN Poisoned;
};

typedef struct _AGXKMD_VM_HEAP_SPEC {
    enum ntasi_agx_vm_heap_class HeapClass;
    uint16_t Role;
    uint16_t PlanIndex;
    uint64_t Size;
    uint64_t Alignment;
} AGXKMD_VM_HEAP_SPEC, *PAGXKMD_VM_HEAP_SPEC;

static NTSTATUS
AgxkmdVmHeapStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_VM_HEAP_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_VM_HEAP_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_VM_HEAP_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_VM_HEAP_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    default:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
}

static BOOLEAN
AgxkmdVmHeapRole(uint16_t Role)
{
    switch ((enum ntasi_agx_submission_memory_role)Role) {
    case NTASI_AGX_MEMORY_COMPUTE_PREEMPT:
    case NTASI_AGX_MEMORY_USER_BUFFER:
    case NTASI_AGX_MEMORY_TVB_HEAPMETA:
    case NTASI_AGX_MEMORY_TVB_TILEMAP:
    case NTASI_AGX_MEMORY_RENDER_PREEMPT:
    case NTASI_AGX_MEMORY_TPC:
    case NTASI_AGX_MEMORY_CLUSTER_TILEMAPS:
    case NTASI_AGX_MEMORY_CLUSTER_META:
    case NTASI_AGX_MEMORY_AUX_FB:
        return TRUE;
    default:
        return FALSE;
    }
}

NTSTATUS
AgxkmdVmHeapRuntimeInitialize(PAGXKMD_DEVICE_CONTEXT Dev,
                               uint32_t VmId,
                               uint64_t KernelStart,
                               uint64_t KernelEnd)
{
    PAGXKMD_VM_HEAP_RUNTIME runtime;
    PAGXKMD_UAT_CONTEXT context;
    NTSTATUS status;

    if (Dev == NULL || VmId == 0 || VmId > AGXKMD_MAX_VMS ||
        Dev->VmHeapLock == NULL)
        return STATUS_INVALID_PARAMETER;
    runtime = (PAGXKMD_VM_HEAP_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*runtime),
        AGXKMD_VM_HEAP_RUNTIME_POOL_TAG);
    if (runtime == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(runtime, sizeof(*runtime));
    status = AgxkmdVmHeapStatus(ntasi_agx_vm_heap_set_init(
        &runtime->Set, KernelStart, KernelEnd));
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(runtime, AGXKMD_VM_HEAP_RUNTIME_POOL_TAG);
        return status;
    }
    runtime->VmId = VmId;

    status = WdfWaitLockAcquire(Dev->VmHeapLock, NULL);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(runtime, AGXKMD_VM_HEAP_RUNTIME_POOL_TAG);
        return status;
    }
    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        goto done_vm;
    context = &Dev->UatContexts[VmId - 1u];
    if (!context->InUse || context->VmId != VmId ||
        context->KernelStart != KernelStart ||
        context->KernelEnd != KernelEnd) {
        status = STATUS_NOT_FOUND;
    } else if (context->VmHeapRuntime != NULL) {
        status = STATUS_OBJECT_NAME_COLLISION;
    } else {
        context->VmHeapRuntime = runtime;
        runtime = NULL;
        status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(Dev->UatLock);
done_vm:
    WdfWaitLockRelease(Dev->VmHeapLock);
    if (runtime != NULL)
        ExFreePoolWithTag(runtime, AGXKMD_VM_HEAP_RUNTIME_POOL_TAG);
    return status;
}

static NTSTATUS
AgxkmdVmHeapResolve(
    PAGXKMD_VM_HEAP_RUNTIME Runtime,
    const struct ntasi_agx_vm_heap_transaction_allocation *Record,
    PVOID *CpuAddress)
{
    PAGXKMD_VM_HEAP_BLOCK_BACKING backing;
    uint64_t offset;

    if (Runtime == NULL || Record == NULL || CpuAddress == NULL ||
        Record->heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
        Record->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS)
        return STATUS_INVALID_PARAMETER;
    backing = &Runtime->Backing[Record->heap_class][Record->allocation.block];
    if (!backing->Mapped || backing->Allocation.CpuAddress == NULL ||
        Record->allocation.dva < backing->Dva)
        return STATUS_INVALID_ADDRESS;
    offset = Record->allocation.dva - backing->Dva;
    if (offset > backing->Allocation.Size ||
        Record->allocation.size > backing->Allocation.Size - offset)
        return STATUS_INVALID_ADDRESS;
    *CpuAddress = (uint8_t *)backing->Allocation.CpuAddress + (SIZE_T)offset;
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdVmHeapProvisionNewBacking(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_RUNTIME Runtime,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    uint32_t count = ntasi_agx_vm_heap_transaction_new_backing_count(
        &Runtime->Set, &Prepared->Transaction);
    uint32_t provisioned = 0;
    NTSTATUS status = STATUS_SUCCESS;

    for (uint32_t i = 0; i < count; i++) {
        struct ntasi_agx_vm_heap_backing_request request;
        PAGXKMD_VM_HEAP_BLOCK_BACKING backing;

        if (ntasi_agx_vm_heap_transaction_new_backing(
                &Runtime->Set, &Prepared->Transaction, i, &request) !=
            NTASI_AGX_VM_HEAP_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        backing = &Runtime->Backing[request.heap_class][request.block_index];
        if (backing->Mapped || backing->Allocation.Mdl != NULL ||
            request.size > MAXSIZE_T) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        status = AgxkmdKernelPagesAllocate(
            (SIZE_T)request.size, request.cached ? TRUE : FALSE,
            &backing->Allocation);
        if (!NT_SUCCESS(status))
            break;
        backing->Dva = request.dva;
        status = AgxkmdUatVmMapPages(
            Dev, Runtime->VmId, request.dva,
            backing->Allocation.PhysicalPages,
            backing->Allocation.PageCount,
            (enum ntasi_agx_vm_heap_access)request.access);
        if (!NT_SUCCESS(status)) {
            AgxkmdKernelPagesRelease(&backing->Allocation);
            backing->Dva = 0;
            break;
        }
        backing->Mapped = TRUE;
        provisioned++;
    }
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    while (provisioned != 0) {
        struct ntasi_agx_vm_heap_backing_request request;
        PAGXKMD_VM_HEAP_BLOCK_BACKING backing;
        NTSTATUS unmapStatus;

        provisioned--;
        if (ntasi_agx_vm_heap_transaction_new_backing(
                &Runtime->Set, &Prepared->Transaction, provisioned,
                &request) != NTASI_AGX_VM_HEAP_OK) {
            Runtime->Poisoned = TRUE;
            continue;
        }
        backing = &Runtime->Backing[request.heap_class][request.block_index];
        unmapStatus = AgxkmdUatVmUnmapPages(
            Dev, Runtime->VmId, backing->Dva,
            backing->Allocation.PageCount);
        if (!NT_SUCCESS(unmapStatus)) {
            Runtime->Poisoned = TRUE;
            continue;
        }
        backing->Mapped = FALSE;
        AgxkmdKernelPagesRelease(&backing->Allocation);
        backing->Dva = 0;
    }
    if (Runtime->Poisoned) {
        (void)ntasi_agx_vm_heap_transaction_abort(
            &Runtime->Set, &Prepared->Transaction);
        return status;
    }
    if (ntasi_agx_vm_heap_transaction_rollback(
            &Runtime->Set, &Prepared->Transaction) !=
        NTASI_AGX_VM_HEAP_OK)
        Runtime->Poisoned = TRUE;
    return status;
}

static NTSTATUS
AgxkmdVmHeapPrepareSpecs(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const AGXKMD_VM_HEAP_SPEC *Specs,
    uint32_t Count,
    uint8_t Lifetime,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    PAGXKMD_VM_HEAP_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || Specs == NULL || Prepared == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS || Count == 0 ||
        Count > NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS)
        return STATUS_INVALID_PARAMETER;
    for (uint32_t i = 0; i < Count; i++) {
        if ((uint32_t)Specs[i].HeapClass >=
                NTASI_AGX_VM_HEAP_CLASS_COUNT ||
            Specs[i].Size == 0 || Specs[i].Alignment == 0)
            return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(Prepared, sizeof(*Prepared));
    status = WdfWaitLockAcquire(Dev->VmHeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->UatContexts[VmId - 1u].VmHeapRuntime;
    if (runtime == NULL || runtime->VmId != VmId || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    status = AgxkmdVmHeapStatus(ntasi_agx_vm_heap_transaction_begin(
        &runtime->Set, &Prepared->Transaction));
    if (!NT_SUCCESS(status))
        goto done;
    for (uint32_t i = 0; i < Count; i++) {
        struct ntasi_agx_vm_heap_transaction_allocation allocation;
        uint32_t transactionIndex;

        transactionIndex = Prepared->Transaction.allocation_count;
        status = AgxkmdVmHeapStatus(ntasi_agx_vm_heap_transaction_reserve(
            &runtime->Set, &Prepared->Transaction, Specs[i].HeapClass,
            Specs[i].Role, Specs[i].Size, Specs[i].Alignment, &allocation));
        if (!NT_SUCCESS(status))
            goto abort_reservations;
        Prepared->PlanIndex[transactionIndex] = Specs[i].PlanIndex;
    }
    status = AgxkmdVmHeapProvisionNewBacking(Dev, runtime, Prepared);
    if (!NT_SUCCESS(status))
        goto done;
    for (uint32_t i = 0;
         i < Prepared->Transaction.allocation_count; i++) {
        status = AgxkmdVmHeapResolve(
            runtime, &Prepared->Transaction.allocations[i],
            &Prepared->CpuAddress[i]);
        if (!NT_SUCCESS(status)) {
            runtime->Poisoned = TRUE;
            (void)ntasi_agx_vm_heap_transaction_abort(
                &runtime->Set, &Prepared->Transaction);
            goto done;
        }
    }
    Prepared->VmId = VmId;
    Prepared->Lifetime = (uint8_t)Lifetime;
    Prepared->Valid = TRUE;
    status = STATUS_SUCCESS;
    goto done;

abort_reservations:
    if (ntasi_agx_vm_heap_transaction_rollback(
            &runtime->Set, &Prepared->Transaction) !=
        NTASI_AGX_VM_HEAP_OK)
        runtime->Poisoned = TRUE;
done:
    WdfWaitLockRelease(Dev->VmHeapLock);
    return status;
}

NTSTATUS
AgxkmdVmHeapTransactionPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_submission_memory_plan *Plan,
    enum ntasi_agx_submission_memory_lifetime Lifetime,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    AGXKMD_VM_HEAP_SPEC *specs;
    uint32_t selected = 0;
    uint32_t next = 0;
    SIZE_T bytes;
    NTSTATUS status;

    if (Dev == NULL || Plan == NULL || Prepared == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS || Plan->command_count == 0 ||
        Plan->command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS ||
        Plan->vm_count == 0 ||
        Plan->vm_count > NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS ||
        (Lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION &&
         Lifetime != NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER))
        return STATUS_INVALID_PARAMETER;
    for (uint32_t i = 0; i < Plan->vm_count; i++) {
        const struct ntasi_agx_submission_vm_spec *spec = &Plan->vm[i];

        if (spec->command_index >= Plan->command_count ||
            spec->memory_class > NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW ||
            spec->lifetime > NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER ||
            spec->reserved[0] != 0 || spec->reserved[1] != 0 ||
            spec->size == 0 || spec->alignment == 0 ||
            !AgxkmdVmHeapRole(spec->role))
            return STATUS_INVALID_PARAMETER;
        if (spec->lifetime == (uint8_t)Lifetime)
            selected++;
    }
    if (selected == 0 || selected > NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS)
        return selected == 0 ? STATUS_NOT_FOUND : STATUS_INSUFFICIENT_RESOURCES;
    bytes = (SIZE_T)selected * sizeof(*specs);
    specs = (AGXKMD_VM_HEAP_SPEC *)ExAllocatePool2(
        POOL_FLAG_PAGED, bytes, AGXKMD_VM_HEAP_RUNTIME_POOL_TAG);
    if (specs == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(specs, bytes);
    for (uint32_t i = 0; i < Plan->vm_count; i++) {
        const struct ntasi_agx_submission_vm_spec *source = &Plan->vm[i];

        if (source->lifetime != (uint8_t)Lifetime)
            continue;
        specs[next].HeapClass =
            source->memory_class == NTASI_AGX_VM_MEMORY_GPU_SHARED_RW ?
                NTASI_AGX_VM_HEAP_GPU_SHARED :
                NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE;
        specs[next].Role = source->role;
        specs[next].PlanIndex = (uint16_t)i;
        specs[next].Size = source->size;
        specs[next].Alignment = source->alignment;
        next++;
    }
    status = AgxkmdVmHeapPrepareSpecs(
        Dev, VmId, specs, selected, (uint8_t)Lifetime, Prepared);
    RtlSecureZeroMemory(specs, bytes);
    ExFreePoolWithTag(specs, AGXKMD_VM_HEAP_RUNTIME_POOL_TAG);
    return status;
}

static BOOLEAN
AgxkmdQueueVmHeapRole(uint16_t Role)
{
    switch ((enum ntasi_agx_queue_memory_role)Role) {
    case NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST:
    case NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST:
    case NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK:
        return TRUE;
    default:
        return FALSE;
    }
}

NTSTATUS
AgxkmdQueueVmHeapPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_queue_memory_plan *Plan,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    AGXKMD_VM_HEAP_SPEC specs[NTASI_AGX_QUEUE_MEMORY_VM_COUNT];
    struct ntasi_agx_queue_memory_plan expected;

    if (Dev == NULL || Plan == NULL || Prepared == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS ||
        Plan->global_count != NTASI_AGX_QUEUE_MEMORY_GLOBAL_COUNT ||
        Plan->vm_count != NTASI_AGX_QUEUE_MEMORY_VM_COUNT ||
        Plan->initial_tvb_blocks !=
            NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS ||
        Plan->max_tvb_blocks != NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS)
        return STATUS_INVALID_PARAMETER;
    if (ntasi_agx_queue_memory_plan_build(&expected) !=
            NTASI_AGX_QUEUE_MEMORY_OK ||
        RtlCompareMemory(&expected, Plan, sizeof(expected)) !=
            sizeof(expected))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(specs, sizeof(specs));
    for (uint32_t i = 0; i < Plan->vm_count; i++) {
        const struct ntasi_agx_queue_vm_memory_spec *source = &Plan->vm[i];

        if (source->heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
            source->size == 0 || source->alignment == 0 ||
            source->pipe != UINT8_MAX || source->reserved != 0 ||
            !AgxkmdQueueVmHeapRole(source->role))
            return STATUS_INVALID_PARAMETER;
        specs[i].HeapClass =
            (enum ntasi_agx_vm_heap_class)source->heap_class;
        specs[i].Role = source->role;
        specs[i].PlanIndex = (uint16_t)i;
        specs[i].Size = source->size;
        specs[i].Alignment = source->alignment;
    }
    return AgxkmdVmHeapPrepareSpecs(
        Dev, VmId, specs, Plan->vm_count,
        AGXKMD_VM_HEAP_LIFETIME_QUEUE_PERSISTENT, Prepared);
}

NTSTATUS
AgxkmdQueueVmHeapGrowthPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    uint16_t FirstBlock,
    uint64_t Size,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    AGXKMD_VM_HEAP_SPEC spec;
    uint64_t addBlocks;

    if (Dev == NULL || Prepared == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS ||
        FirstBlock < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS ||
        FirstBlock >= NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS || Size == 0 ||
        (Size % NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE) != 0)
        return STATUS_INVALID_PARAMETER;
    addBlocks = Size / NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE;
    if (addBlocks > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS - FirstBlock)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&spec, sizeof(spec));
    spec.HeapClass = NTASI_AGX_VM_HEAP_GPU_SHARED;
    spec.Role = NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK;
    spec.PlanIndex = FirstBlock;
    spec.Size = Size;
    spec.Alignment = NTASI_AGX_VM_HEAP_MIN_ALIGNMENT;
    return AgxkmdVmHeapPrepareSpecs(
        Dev, VmId, &spec, 1,
        AGXKMD_VM_HEAP_LIFETIME_QUEUE_PERSISTENT, Prepared);
}

static NTSTATUS
AgxkmdVmHeapTransition(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared,
    uint8_t Operation)
{
    PAGXKMD_VM_HEAP_RUNTIME runtime;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Prepared == NULL || !Prepared->Valid ||
        Prepared->VmId == 0 || Prepared->VmId > AGXKMD_MAX_VMS)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->VmHeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->UatContexts[Prepared->VmId - 1u].VmHeapRuntime;
    if (runtime == NULL || runtime->VmId != Prepared->VmId ||
        runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    if (Operation == 0) {
        rc = ntasi_agx_vm_heap_transaction_abort(
            &runtime->Set, &Prepared->Transaction);
    } else if (Operation == 1) {
        BOOLEAN flushed[NTASI_AGX_VM_HEAP_CLASS_COUNT]
                           [NTASI_AGX_HEAP_MAX_BLOCKS];

        RtlZeroMemory(flushed, sizeof(flushed));
        for (uint32_t i = 0;
             i < Prepared->Transaction.allocation_count; i++) {
            const struct ntasi_agx_vm_heap_transaction_allocation *record =
                &Prepared->Transaction.allocations[i];
            PAGXKMD_VM_HEAP_BLOCK_BACKING backing;

            if (record->heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
                record->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto done;
            }
            if (flushed[record->heap_class][record->allocation.block])
                continue;
            backing = &runtime->Backing[record->heap_class]
                                       [record->allocation.block];
            if (!backing->Mapped || backing->Allocation.Mdl == NULL) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto done;
            }
            if (backing->Allocation.CacheType == MmCached)
                KeFlushIoBuffers(backing->Allocation.Mdl, FALSE, TRUE);
            flushed[record->heap_class][record->allocation.block] = TRUE;
        }
        KeMemoryBarrier();
        rc = ntasi_agx_vm_heap_transaction_publish(
            &runtime->Set, &Prepared->Transaction);
    } else {
        rc = ntasi_agx_vm_heap_transaction_retire(
            &runtime->Set, &Prepared->Transaction);
    }
    status = AgxkmdVmHeapStatus(rc);
    if (NT_SUCCESS(status) && Operation != 1) {
        Prepared->Valid = FALSE;
        RtlZeroMemory(Prepared->CpuAddress, sizeof(Prepared->CpuAddress));
        RtlZeroMemory(Prepared->PlanIndex, sizeof(Prepared->PlanIndex));
    }
done:
    WdfWaitLockRelease(Dev->VmHeapLock);
    return status;
}

NTSTATUS
AgxkmdVmHeapTransactionAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    return AgxkmdVmHeapTransition(Dev, Prepared, 0);
}

NTSTATUS
AgxkmdVmHeapTransactionPublish(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    return AgxkmdVmHeapTransition(Dev, Prepared, 1);
}

NTSTATUS
AgxkmdVmHeapTransactionRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared)
{
    return AgxkmdVmHeapTransition(Dev, Prepared, 2);
}

NTSTATUS
AgxkmdVmHeapAllocationRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_vm_heap_transaction_allocation *Allocation)
{
    PAGXKMD_VM_HEAP_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || Allocation == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->VmHeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->UatContexts[VmId - 1u].VmHeapRuntime;
    if (runtime == NULL || runtime->VmId != VmId || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        status = AgxkmdVmHeapStatus(ntasi_agx_vm_heap_allocation_retire(
            &runtime->Set, Allocation));
    }
    WdfWaitLockRelease(Dev->VmHeapLock);
    return status;
}

NTSTATUS
AgxkmdVmHeapAllocationResolve(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_vm_heap_transaction_allocation *Allocation,
    PVOID *CpuAddress)
{
    struct ntasi_agx_heap_allocation found;
    enum ntasi_agx_heap_node_state state;
    PAGXKMD_VM_HEAP_RUNTIME runtime;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Allocation == NULL || CpuAddress == NULL ||
        VmId == 0 || VmId > AGXKMD_MAX_VMS ||
        Allocation->heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
        Allocation->reserved != 0)
        return STATUS_INVALID_PARAMETER;
    *CpuAddress = NULL;
    status = WdfWaitLockAcquire(Dev->VmHeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->UatContexts[VmId - 1u].VmHeapRuntime;
    if (runtime == NULL || runtime->VmId != VmId || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    rc = ntasi_agx_heap_lookup(
        &runtime->Set.heaps[Allocation->heap_class],
        Allocation->allocation.token, &found, &state);
    if (rc != NTASI_AGX_HEAP_OK || state != NTASI_AGX_HEAP_NODE_PUBLISHED ||
        found.dva != Allocation->allocation.dva ||
        found.size != Allocation->allocation.size ||
        found.real_size != Allocation->allocation.real_size ||
        found.block != Allocation->allocation.block) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto done;
    }
    status = AgxkmdVmHeapResolve(runtime, Allocation, CpuAddress);
done:
    WdfWaitLockRelease(Dev->VmHeapLock);
    return status;
}

NTSTATUS
AgxkmdVmHeapAllocationFlush(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_vm_heap_transaction_allocation *Allocation)
{
    struct ntasi_agx_heap_allocation found;
    enum ntasi_agx_heap_node_state state;
    PAGXKMD_VM_HEAP_RUNTIME runtime;
    PAGXKMD_VM_HEAP_BLOCK_BACKING backing;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Allocation == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS ||
        Allocation->heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
        Allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
        Allocation->reserved != 0)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->VmHeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->UatContexts[VmId - 1u].VmHeapRuntime;
    if (runtime == NULL || runtime->VmId != VmId || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    rc = ntasi_agx_heap_lookup(
        &runtime->Set.heaps[Allocation->heap_class],
        Allocation->allocation.token, &found, &state);
    if (rc != NTASI_AGX_HEAP_OK || state != NTASI_AGX_HEAP_NODE_PUBLISHED ||
        found.dva != Allocation->allocation.dva ||
        found.size != Allocation->allocation.size ||
        found.real_size != Allocation->allocation.real_size ||
        found.block != Allocation->allocation.block) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto done;
    }
    backing = &runtime->Backing[Allocation->heap_class]
                               [Allocation->allocation.block];
    if (!backing->Mapped || backing->Allocation.Mdl == NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto done;
    }
    if (backing->Allocation.CacheType == MmCached)
        KeFlushIoBuffers(backing->Allocation.Mdl, FALSE, TRUE);
    status = STATUS_SUCCESS;
done:
    WdfWaitLockRelease(Dev->VmHeapLock);
    return status;
}

NTSTATUS
AgxkmdVmHeapTransactionDetachSingle(
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared,
    uint8_t ExpectedLifetime,
    struct ntasi_agx_vm_heap_transaction_allocation *Allocation)
{
    /*
     * ::Lifetime carries values from TWO numbering domains (see
     * AGXKMD_VM_HEAP_PREPARED_TRANSACTION), and this function serves one
     * caller from each: the TVB growth path detaches a driver-local
     * QUEUE_PERSISTENT transaction, while the render TPC path detaches a
     * plan-prepared QUEUE_BUFFER one. Hard-coding either domain silently makes
     * the other caller's detach unreachable -- it hard-coded QUEUE_PERSISTENT,
     * so the render TPC detach always returned STATUS_INVALID_PARAMETER and no
     * render could ever publish its backing. The caller now states which
     * domain it prepared in, so the check still means something.
     */
    if (Prepared == NULL || Allocation == NULL || !Prepared->Valid ||
        Prepared->Transaction.state != NTASI_AGX_VM_HEAP_TX_PUBLISHED ||
        Prepared->Transaction.allocation_count != 1 ||
        Prepared->Lifetime != ExpectedLifetime)
        return STATUS_INVALID_PARAMETER;
    *Allocation = Prepared->Transaction.allocations[0];
    RtlSecureZeroMemory(Prepared, sizeof(*Prepared));
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdVmHeapRuntimeShutdown(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId)
{
    PAGXKMD_VM_HEAP_RUNTIME runtime;
    PAGXKMD_UAT_CONTEXT context;
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;

    if (Dev == NULL || VmId == 0 || VmId > AGXKMD_MAX_VMS)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->VmHeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    context = &Dev->UatContexts[VmId - 1u];
    runtime = context->VmHeapRuntime;
    if (runtime == NULL)
        goto done;
    if (runtime->VmId != VmId) {
        result = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto done;
    }
    for (uint32_t i = 0; i < NTASI_AGX_VM_HEAP_CLASS_COUNT; i++) {
        if (runtime->Set.heaps[i].active_count != 0) {
            result = STATUS_DEVICE_BUSY;
            goto done;
        }
    }
    for (uint32_t i = NTASI_AGX_VM_HEAP_CLASS_COUNT; i > 0; i--) {
        for (uint32_t j = NTASI_AGX_HEAP_MAX_BLOCKS; j > 0; j--) {
            PAGXKMD_VM_HEAP_BLOCK_BACKING backing =
                &runtime->Backing[i - 1u][j - 1u];

            if (!backing->Mapped)
                continue;
            status = AgxkmdUatVmUnmapPages(
                Dev, VmId, backing->Dva, backing->Allocation.PageCount);
            if (!NT_SUCCESS(status)) {
                if (NT_SUCCESS(result))
                    result = status;
                continue;
            }
            backing->Mapped = FALSE;
            AgxkmdKernelPagesRelease(&backing->Allocation);
            backing->Dva = 0;
        }
    }
    if (!NT_SUCCESS(result))
        goto done;
    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status)) {
        result = status;
        goto done;
    }
    if (context->VmHeapRuntime != runtime) {
        result = STATUS_DEVICE_CONFIGURATION_ERROR;
    } else {
        context->VmHeapRuntime = NULL;
    }
    WdfWaitLockRelease(Dev->UatLock);
    if (!NT_SUCCESS(result))
        goto done;
    ExFreePoolWithTag(runtime, AGXKMD_VM_HEAP_RUNTIME_POOL_TAG);
done:
    WdfWaitLockRelease(Dev->VmHeapLock);
    return result;
}
