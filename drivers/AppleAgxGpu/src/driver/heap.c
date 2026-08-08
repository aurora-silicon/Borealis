/* SPDX-License-Identifier: MIT */
/*
 * Passive-level Windows owner for the portable Asahi heap set. Heap growth
 * is not committed until every newly described block has real MDL backing,
 * an exact context-0 UAT mapping, and a resolvable CPU VA. Queue publication
 * remains elsewhere and fail-closed.
 */

#include "agxkmd.h"

#define AGXKMD_HEAP_RUNTIME_POOL_TAG 'RHGA'
#define AGXKMD_HEAP_SPEC_POOL_TAG 'SHGA'

typedef struct _AGXKMD_HEAP_BLOCK_BACKING {
    AGXKMD_KERNEL_ALLOCATION Allocation;
    uint64_t Dva;
    BOOLEAN Mapped;
} AGXKMD_HEAP_BLOCK_BACKING, *PAGXKMD_HEAP_BLOCK_BACKING;

struct _AGXKMD_HEAP_RUNTIME {
    struct ntasi_agx_heap_set Set;
    AGXKMD_HEAP_BLOCK_BACKING
        Backing[NTASI_AGX_HEAP_CLASS_COUNT][NTASI_AGX_HEAP_MAX_BLOCKS];
    BOOLEAN Poisoned;
};

static NTSTATUS
AgxkmdHeapStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_HEAP_SET_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_HEAP_SET_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_HEAP_SET_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_HEAP_SET_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    default:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
}

static BOOLEAN
AgxkmdHeapAdd(uint64_t A, uint64_t B, uint64_t *Out)
{
    if (Out == NULL || A > UINT64_MAX - B)
        return FALSE;
    *Out = A + B;
    return TRUE;
}

static NTSTATUS
AgxkmdHeapRuntimeStarts(PAGXKMD_DEVICE_CONTEXT Dev,
                        struct ntasi_agx_heap_runtime_starts *Starts)
{
    if (Dev == NULL || Starts == NULL || !Dev->InitdataGraphReady)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(Starts, sizeof(*Starts));
    for (uint32_t i = 0; i < Dev->InitdataAllocationCount; i++) {
        const struct ntasi_agx_initdata_allocation *allocation =
            &Dev->InitdataPlan.allocations[i];
        enum ntasi_agx_heap_class heapClass;
        uint64_t end;

        switch (allocation->access) {
        case NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW:
            heapClass = NTASI_AGX_HEAP_PRIVATE;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW:
            heapClass = NTASI_AGX_HEAP_SHARED;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO:
            heapClass = NTASI_AGX_HEAP_SHARED_RO;
            break;
        case NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL:
            /* Both aliases are exceptional fixed addresses outside the
             * ordinary high GPU-shared heap cursor. */
            continue;
        default:
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (!AgxkmdHeapAdd(allocation->dva, allocation->map_size, &end))
            return STATUS_INTEGER_OVERFLOW;
        if (end > Starts->dva[(uint32_t)heapClass])
            Starts->dva[(uint32_t)heapClass] = end;
    }
    return STATUS_SUCCESS;
}

static AGXKMD_UAT_KERNEL_PROTECTION
AgxkmdHeapProtection(uint8_t Access)
{
    switch ((enum ntasi_agx_heap_access)Access) {
    case NTASI_AGX_HEAP_ACCESS_FW_PRIVATE_RW:
        return AgxkmdUatKernelFwPrivateRw;
    case NTASI_AGX_HEAP_ACCESS_GPU_RO_FW_PRIVATE_RW:
        return AgxkmdUatKernelGpuRoFwPrivateRw;
    case NTASI_AGX_HEAP_ACCESS_FW_SHARED_RW:
        return AgxkmdUatKernelFwSharedRw;
    case NTASI_AGX_HEAP_ACCESS_FW_SHARED_RO:
        return AgxkmdUatKernelFwSharedRo;
    case NTASI_AGX_HEAP_ACCESS_GPU_FW_SHARED_RW:
        /* Was AgxkmdUatKernelGpuSharedRw (AP_GPU=2, GPU-only): the name said
         * FW+GPU but the PTE said GPU-only, so the FIRMWARE had no access to
         * anything in the GPU_SHARED kernel heap -- including the G14X Scene
         * control word, the one object Asahi's G14X comment singles out
         * (gpu.rs:664-667). Compute never touches it; the TA path dies on
         * it: work consumed, buffer armed, then silence. */
        return AgxkmdUatKernelGpuFwSharedRw;
    default:
        return AgxkmdUatKernelProtectionCount;
    }
}

NTSTATUS
AgxkmdHeapRuntimeInitialize(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_agx_heap_runtime_starts starts;
    PAGXKMD_HEAP_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || Dev->HeapLock == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (Dev->HeapRuntime != NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto done;
    }
    status = AgxkmdHeapRuntimeStarts(Dev, &starts);
    if (!NT_SUCCESS(status))
        goto done;
    runtime = (PAGXKMD_HEAP_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*runtime), AGXKMD_HEAP_RUNTIME_POOL_TAG);
    if (runtime == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto done;
    }
    RtlZeroMemory(runtime, sizeof(*runtime));
    status = AgxkmdHeapStatus(ntasi_agx_heap_set_init(&runtime->Set, &starts));
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(runtime, AGXKMD_HEAP_RUNTIME_POOL_TAG);
        goto done;
    }
    ntasi_agx_devctrl_destroy_transaction_init(
        &Dev->HeapFlushTransaction);
    RtlZeroMemory(&Dev->HeapFlushGarbage,
                  sizeof(Dev->HeapFlushGarbage));
    Dev->HeapFlushGarbageSnapshotted = FALSE;
    Dev->HeapRuntime = runtime;
done:
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

static NTSTATUS
AgxkmdHeapResolve(PAGXKMD_HEAP_RUNTIME Runtime,
                  const struct ntasi_agx_heap_transaction_allocation *Record,
                  PVOID *CpuAddress)
{
    PAGXKMD_HEAP_BLOCK_BACKING backing;
    uint64_t offset;

    if (Runtime == NULL || Record == NULL || CpuAddress == NULL ||
        Record->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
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
AgxkmdHeapProvisionNewBacking(PAGXKMD_DEVICE_CONTEXT Dev,
                              PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    PAGXKMD_HEAP_RUNTIME runtime = Dev->HeapRuntime;
    uint32_t count = ntasi_agx_heap_transaction_new_backing_count(
        &runtime->Set, &Prepared->Transaction);
    uint32_t provisioned = 0;
    NTSTATUS status = STATUS_SUCCESS;

    for (uint32_t i = 0; i < count; i++) {
        struct ntasi_agx_heap_backing_request request;
        PAGXKMD_HEAP_BLOCK_BACKING backing;
        AGXKMD_UAT_KERNEL_PROTECTION protection;

        if (ntasi_agx_heap_transaction_new_backing(
                &runtime->Set, &Prepared->Transaction, i, &request) !=
            NTASI_AGX_HEAP_SET_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        backing = &runtime->Backing[request.heap_class][request.block_index];
        protection = AgxkmdHeapProtection(request.access);
        if (backing->Mapped || backing->Allocation.Mdl != NULL ||
            protection == AgxkmdUatKernelProtectionCount ||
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
        status = AgxkmdUatKernelMapPages(
            Dev, request.dva, backing->Allocation.PhysicalPages,
            backing->Allocation.PageCount, protection);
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
        struct ntasi_agx_heap_backing_request request;
        PAGXKMD_HEAP_BLOCK_BACKING backing;
        NTSTATUS unmapStatus;

        provisioned--;
        if (ntasi_agx_heap_transaction_new_backing(
                &runtime->Set, &Prepared->Transaction, provisioned,
                &request) != NTASI_AGX_HEAP_SET_OK) {
            runtime->Poisoned = TRUE;
            continue;
        }
        backing = &runtime->Backing[request.heap_class][request.block_index];
        unmapStatus = AgxkmdUatKernelUnmapPages(
            Dev, backing->Dva, backing->Allocation.PageCount);
        if (!NT_SUCCESS(unmapStatus)) {
            runtime->Poisoned = TRUE;
            continue;
        }
        backing->Mapped = FALSE;
        AgxkmdKernelPagesRelease(&backing->Allocation);
        backing->Dva = 0;
    }
    if (runtime->Poisoned) {
        (void)ntasi_agx_heap_transaction_abort(
            &runtime->Set, &Prepared->Transaction);
        return status;
    }
    if (ntasi_agx_heap_transaction_rollback(
            &runtime->Set, &Prepared->Transaction) != NTASI_AGX_HEAP_SET_OK)
        runtime->Poisoned = TRUE;
    return status;
}

/*
 * The portable heaps use fixed node arrays. Private and GPU-RO retirement is
 * deliberately quarantined because firmware may retain cache references, so
 * a live queue can consume all 512 bookkeeping nodes even though its work has
 * completed. Linux Asahi's allocator flushes the firmware cache under this
 * pressure and then collects the pre-command garbage snapshot (gpu.rs:
 * 1283-1322,1375-1405).
 *
 * Every caller of the global transaction prepare path owns QueueLock. That is
 * the DeviceControl single-producer boundary. Never hold HeapLock while
 * waiting for firmware: completion may retire more allocations under that
 * lock, and the retained snapshot intentionally excludes those newer nodes.
 */
static NTSTATUS
AgxkmdHeapEnsureNodeCapacity(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const AGXKMD_HEAP_ALLOCATION_SPEC *Specs,
    uint32_t Count)
{
    uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT];
    PAGXKMD_HEAP_RUNTIME runtime;
    BOOLEAN flushRequired = FALSE;
    NTSTATUS status;

    RtlZeroMemory(required, sizeof(required));
    for (uint32_t i = 0; i < Count; i++) {
        if ((uint32_t)Specs[i].HeapClass >= NTASI_AGX_HEAP_CLASS_COUNT ||
            Specs[i].Reserved != 0)
            return STATUS_INVALID_PARAMETER;
        required[Specs[i].HeapClass]++;
    }

    /* Finish an accepted prior command before any other DeviceControl
     * producer can advance the retained transaction's exact rptr target. */
    if (Dev->HeapFlushTransaction.state !=
            NTASI_AGX_DEVCTRL_DESTROY_IDLE ||
        Dev->HeapFlushGarbageSnapshotted) {
        status = AgxkmdRecoveryFlushFirmwareCache(Dev);
        if (!NT_SUCCESS(status))
            return status;
    }

    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned || !Dev->KernelUatReady) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    for (uint32_t heapClass = NTASI_AGX_HEAP_PRIVATE;
         heapClass <= NTASI_AGX_HEAP_GPU_RO; heapClass++) {
        const struct ntasi_agx_heap *heap = &runtime->Set.heaps[heapClass];
        uint32_t used = heap->active_count + heap->quarantine_count;
        uint32_t freeNodes = used <= NTASI_AGX_HEAP_MAX_NODES ?
            NTASI_AGX_HEAP_MAX_NODES - used : 0;

        if (required[heapClass] > freeNodes &&
            heap->quarantine_count != 0)
            flushRequired = TRUE;
    }
    status = STATUS_SUCCESS;
done:
    WdfWaitLockRelease(Dev->HeapLock);
    if (!NT_SUCCESS(status) || !flushRequired)
        return status;
    return AgxkmdRecoveryFlushFirmwareCache(Dev);
}

NTSTATUS
AgxkmdHeapTransactionPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const AGXKMD_HEAP_ALLOCATION_SPEC *Specs,
    uint32_t Count,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    PAGXKMD_HEAP_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || Specs == NULL || Prepared == NULL || Count == 0 ||
        Count > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Prepared, sizeof(*Prepared));
    status = AgxkmdHeapEnsureNodeCapacity(Dev, Specs, Count);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned || !Dev->KernelUatReady) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    status = AgxkmdHeapStatus(ntasi_agx_heap_transaction_begin(
        &runtime->Set, &Prepared->Transaction));
    if (!NT_SUCCESS(status))
        goto done;
    for (uint32_t i = 0; i < Count; i++) {
        struct ntasi_agx_heap_transaction_allocation allocation;

        if (Specs[i].Reserved != 0) {
            status = STATUS_INVALID_PARAMETER;
            goto abort_reservations;
        }
        status = AgxkmdHeapStatus(ntasi_agx_heap_transaction_reserve(
            &runtime->Set, &Prepared->Transaction, Specs[i].HeapClass,
            Specs[i].Role, Specs[i].Size, Specs[i].Alignment, &allocation));
        if (!NT_SUCCESS(status))
            goto abort_reservations;
    }
    status = AgxkmdHeapProvisionNewBacking(Dev, Prepared);
    if (!NT_SUCCESS(status))
        goto done;
    for (uint32_t i = 0; i < Prepared->Transaction.allocation_count; i++) {
        status = AgxkmdHeapResolve(
            runtime, &Prepared->Transaction.allocations[i],
            &Prepared->CpuAddress[i]);
        if (!NT_SUCCESS(status)) {
            runtime->Poisoned = TRUE;
            (void)ntasi_agx_heap_transaction_abort(
                &runtime->Set, &Prepared->Transaction);
            goto done;
        }
    }
    Prepared->Valid = TRUE;
    status = STATUS_SUCCESS;
    goto done;

abort_reservations:
    if (ntasi_agx_heap_transaction_rollback(
            &runtime->Set, &Prepared->Transaction) != NTASI_AGX_HEAP_SET_OK)
        runtime->Poisoned = TRUE;
done:
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

static BOOLEAN
AgxkmdSubmissionGlobalRole(uint16_t Role)
{
    switch ((enum ntasi_agx_submission_memory_role)Role) {
    case NTASI_AGX_MEMORY_COMPUTE_WORK:
    case NTASI_AGX_MEMORY_COMPUTE_MICROSEQ:
    case NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS:
    case NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER:
    case NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER:
    case NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER:
    case NTASI_AGX_MEMORY_RENDER_TIMESTAMPS:
    case NTASI_AGX_MEMORY_FRAGMENT_WORK:
    case NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ:
    case NTASI_AGX_MEMORY_VERTEX_WORK:
    case NTASI_AGX_MEMORY_VERTEX_MICROSEQ:
    case NTASI_AGX_MEMORY_INIT_BUFFER:
    case NTASI_AGX_MEMORY_SCENE:
    case NTASI_AGX_MEMORY_CONTROL_WORD:
        return TRUE;
    default:
        return FALSE;
    }
}

NTSTATUS
AgxkmdSubmissionGlobalPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_submission_memory_plan *Plan,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    PAGXKMD_HEAP_ALLOCATION_SPEC specs;
    SIZE_T bytes;
    NTSTATUS status;

    if (Dev == NULL || Plan == NULL || Prepared == NULL ||
        Plan->command_count == 0 ||
        Plan->command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS ||
        Plan->global_count == 0 ||
        Plan->global_count > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS)
        return STATUS_INVALID_PARAMETER;
    bytes = (SIZE_T)Plan->global_count * sizeof(*specs);
    specs = (PAGXKMD_HEAP_ALLOCATION_SPEC)ExAllocatePool2(
        POOL_FLAG_PAGED, bytes, AGXKMD_HEAP_SPEC_POOL_TAG);
    if (specs == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(specs, bytes);
    for (uint32_t i = 0; i < Plan->global_count; i++) {
        const struct ntasi_agx_submission_global_spec *source =
            &Plan->global[i];

        if (source->command_index >= Plan->command_count ||
            source->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            source->size == 0 || source->alignment == 0 ||
            source->reserved[0] != 0 || source->reserved[1] != 0 ||
            source->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION ||
            !AgxkmdSubmissionGlobalRole(source->role)) {
            status = STATUS_INVALID_PARAMETER;
            goto done;
        }
        specs[i].HeapClass = (enum ntasi_agx_heap_class)source->heap_class;
        specs[i].Role = source->role;
        specs[i].Size = source->size;
        specs[i].Alignment = source->alignment;
    }
    status = AgxkmdHeapTransactionPrepare(
        Dev, specs, Plan->global_count, Prepared);
done:
    RtlSecureZeroMemory(specs, bytes);
    ExFreePoolWithTag(specs, AGXKMD_HEAP_SPEC_POOL_TAG);
    return status;
}

static BOOLEAN
AgxkmdQueueGlobalRole(uint16_t Role)
{
    switch ((enum ntasi_agx_queue_memory_role)Role) {
    case NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST:
    case NTASI_AGX_QUEUE_MEMORY_THRESHOLD:
    case NTASI_AGX_QUEUE_MEMORY_NOTIFIER:
    case NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL:
    case NTASI_AGX_QUEUE_MEMORY_BUFFER_COUNTER:
    case NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO:
    case NTASI_AGX_QUEUE_MEMORY_BUFFER_KERNEL:
    case NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS:
    case NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT:
    case NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER:
    case NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE:
    case NTASI_AGX_QUEUE_MEMORY_PIPE_RING:
    case NTASI_AGX_QUEUE_MEMORY_PIPE_INFO:
        return TRUE;
    default:
        return FALSE;
    }
}

NTSTATUS
AgxkmdQueueGlobalPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_memory_plan *Plan,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    AGXKMD_HEAP_ALLOCATION_SPEC
        specs[NTASI_AGX_QUEUE_MEMORY_GLOBAL_COUNT];
    struct ntasi_agx_queue_memory_plan expected;

    if (Dev == NULL || Plan == NULL || Prepared == NULL ||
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
    for (uint32_t i = 0; i < Plan->global_count; i++) {
        const struct ntasi_agx_queue_global_memory_spec *source =
            &Plan->global[i];

        if (source->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            source->size == 0 || source->alignment == 0 ||
            source->reserved != 0 ||
            (source->pipe != UINT8_MAX &&
             source->pipe >= NTASI_AGX_G14X_PIPE_COUNT) ||
            !AgxkmdQueueGlobalRole(source->role))
            return STATUS_INVALID_PARAMETER;
        specs[i].HeapClass =
            (enum ntasi_agx_heap_class)source->heap_class;
        specs[i].Role = source->role;
        specs[i].Size = source->size;
        specs[i].Alignment = source->alignment;
    }
    return AgxkmdHeapTransactionPrepare(
        Dev, specs, Plan->global_count, Prepared);
}

static NTSTATUS
AgxkmdHeapTransition(PAGXKMD_DEVICE_CONTEXT Dev,
                      PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared,
                      uint8_t Operation)
{
    PAGXKMD_HEAP_RUNTIME runtime;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Prepared == NULL || !Prepared->Valid)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    if (Operation == 0)
        rc = ntasi_agx_heap_transaction_abort(
            &runtime->Set, &Prepared->Transaction);
    else if (Operation == 1) {
        BOOLEAN flushed[NTASI_AGX_HEAP_CLASS_COUNT]
                           [NTASI_AGX_HEAP_MAX_BLOCKS];

        RtlZeroMemory(flushed, sizeof(flushed));
        for (uint32_t i = 0;
             i < Prepared->Transaction.allocation_count; i++) {
            const struct ntasi_agx_heap_transaction_allocation *record =
                &Prepared->Transaction.allocations[i];
            PAGXKMD_HEAP_BLOCK_BACKING backing;

            if (record->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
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
        rc = ntasi_agx_heap_transaction_publish(
            &runtime->Set, &Prepared->Transaction);
    } else if (Operation == 2)
        rc = ntasi_agx_heap_transaction_retire(
            &runtime->Set, &Prepared->Transaction);
    else if (Operation == 3)
        rc = ntasi_agx_heap_transaction_discard_unobserved(
            &runtime->Set, &Prepared->Transaction);
    else {
        status = STATUS_INVALID_PARAMETER;
        goto done;
    }
    status = AgxkmdHeapStatus(rc);
    if (NT_SUCCESS(status) && Operation != 1) {
        Prepared->Valid = FALSE;
        RtlZeroMemory(Prepared->CpuAddress, sizeof(Prepared->CpuAddress));
    }
done:
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

NTSTATUS
AgxkmdHeapTransactionAbort(PAGXKMD_DEVICE_CONTEXT Dev,
                            PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    return AgxkmdHeapTransition(Dev, Prepared, 0);
}

NTSTATUS
AgxkmdHeapTransactionPublish(PAGXKMD_DEVICE_CONTEXT Dev,
                              PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    return AgxkmdHeapTransition(Dev, Prepared, 1);
}

NTSTATUS
AgxkmdHeapTransactionRetire(PAGXKMD_DEVICE_CONTEXT Dev,
                             PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    return AgxkmdHeapTransition(Dev, Prepared, 2);
}

NTSTATUS
AgxkmdHeapTransactionDiscardUnobserved(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared)
{
    return AgxkmdHeapTransition(Dev, Prepared, 3);
}

NTSTATUS
AgxkmdHeapAllocationRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_transaction_allocation *Allocation)
{
    PAGXKMD_HEAP_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || Allocation == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        status = AgxkmdHeapStatus(ntasi_agx_heap_allocation_retire(
            &runtime->Set, Allocation));
    }
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

NTSTATUS
AgxkmdHeapAllocationFlush(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_transaction_allocation *Allocation)
{
    struct ntasi_agx_heap_allocation found;
    enum ntasi_agx_heap_node_state state;
    PAGXKMD_HEAP_RUNTIME runtime;
    PAGXKMD_HEAP_BLOCK_BACKING backing;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Allocation == NULL ||
        Allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
        Allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
        Allocation->reserved != 0)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned) {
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
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

NTSTATUS
AgxkmdHeapAllocationInvalidate(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_transaction_allocation *Allocation)
{
    struct ntasi_agx_heap_allocation found;
    enum ntasi_agx_heap_node_state state;
    PAGXKMD_HEAP_RUNTIME runtime;
    PAGXKMD_HEAP_BLOCK_BACKING backing;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Allocation == NULL ||
        Allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
        Allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
        Allocation->reserved != 0)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned) {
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
        /* Firmware-to-host DMA: invalidate cached CPU aliases before the
         * completion path samples the firmware stamp array. */
        KeFlushIoBuffers(backing->Allocation.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    status = STATUS_SUCCESS;
done:
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

NTSTATUS
AgxkmdHeapGarbageSnapshot(
    PAGXKMD_DEVICE_CONTEXT Dev,
    struct ntasi_agx_heap_garbage_snapshot *Snapshot)
{
    PAGXKMD_HEAP_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || Snapshot == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Snapshot, sizeof(*Snapshot));
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        status = AgxkmdHeapStatus(ntasi_agx_heap_garbage_snapshot(
            &runtime->Set, Snapshot));
    }
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

NTSTATUS
AgxkmdHeapGarbageCollect(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_garbage_snapshot *Snapshot)
{
    PAGXKMD_HEAP_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || Snapshot == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL || runtime->Poisoned) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        status = AgxkmdHeapStatus(ntasi_agx_heap_garbage_collect(
            &runtime->Set, Snapshot));
    }
    WdfWaitLockRelease(Dev->HeapLock);
    return status;
}

NTSTATUS
AgxkmdHeapRuntimeShutdown(PAGXKMD_DEVICE_CONTEXT Dev)
{
    PAGXKMD_HEAP_RUNTIME runtime;
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->HeapLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    runtime = Dev->HeapRuntime;
    if (runtime == NULL)
        goto done;
    for (uint32_t i = 0; i < NTASI_AGX_HEAP_CLASS_COUNT; i++) {
        if (runtime->Set.heaps[i].active_count != 0) {
            result = STATUS_DEVICE_BUSY;
            goto done;
        }
    }
    for (uint32_t i = NTASI_AGX_HEAP_CLASS_COUNT; i > 0; i--) {
        for (uint32_t j = NTASI_AGX_HEAP_MAX_BLOCKS; j > 0; j--) {
            PAGXKMD_HEAP_BLOCK_BACKING backing =
                &runtime->Backing[i - 1u][j - 1u];

            if (!backing->Mapped)
                continue;
            status = AgxkmdUatKernelUnmapPages(
                Dev, backing->Dva, backing->Allocation.PageCount);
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
    ExFreePoolWithTag(runtime, AGXKMD_HEAP_RUNTIME_POOL_TAG);
    Dev->HeapRuntime = NULL;
done:
    WdfWaitLockRelease(Dev->HeapLock);
    return result;
}
