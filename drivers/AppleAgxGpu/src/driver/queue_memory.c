/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Passive, unpublished composition of a queue's persistent global/VM heaps. */

#include "agxkmd.h"

#define AGXKMD_QUEUE_MEMORY_POOL_TAG 'QMGA'
#define AGXKMD_QUEUE_GROWTH_POOL_TAG 'GMGA'

struct _AGXKMD_QUEUE_MEMORY_RUNTIME {
    struct ntasi_agx_queue_memory_plan Plan;
    AGXKMD_HEAP_PREPARED_TRANSACTION Global;
    AGXKMD_VM_HEAP_PREPARED_TRANSACTION Vm;
    struct ntasi_agx_queue_tpc_tracker Tpc;
    struct ntasi_agx_buffer_growth_state BufferGrowth;
    struct ntasi_agx_buffer_slot_queue BufferSlot;
    struct ntasi_agx_vm_heap_transaction_allocation
        GrowthAllocations[NTASI_AGX_HEAP_MAX_NODES];
    uint32_t GrowthAllocationCount;
    uint32_t QueueId;
    uint32_t QueueGeneration;
    uint32_t VmId;
    uint32_t Priority;
    uint64_t UscExecBase;
    uint64_t Counter;
    /* Retained across deferred QueueHwDestroy retries. Once the DevCtrl wptr
     * is published, this exact transaction may only be observed to ack; a
     * second DestroyContext must never be enqueued for the same backing. */
    struct ntasi_agx_devctrl_destroy_transaction ContextDestroy;
    /* Linux Asahi samples allocator garbage before DestroyContext and only
     * releases that exact prefix after the firmware rptr acknowledgement.
     * Persist the sample across timeout/retry so later retirement cannot be
     * accidentally licensed by an older cache flush. */
    struct ntasi_agx_heap_garbage_snapshot ContextDestroyGarbage;
    BOOLEAN Published;
    BOOLEAN FirmwareObserved;
    BOOLEAN ContextDestroyed;
    BOOLEAN ContextDestroyGarbageSnapshotted;
    BOOLEAN ContextDestroyGarbageCollected;
    BOOLEAN Poisoned;
    volatile LONG CompletionReferences;
};

static NTSTATUS
AgxkmdBufferGrowthStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_BUFFER_GROWTH_OK:
    case NTASI_AGX_BUFFER_GROWTH_UNCHANGED:
        return STATUS_SUCCESS;
    case NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_BUFFER_GROWTH_ERR_RANGE:
        return STATUS_INTEGER_OVERFLOW;
    case NTASI_AGX_BUFFER_GROWTH_ERR_DIRTY:
        return STATUS_DATA_ERROR;
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

static NTSTATUS
AgxkmdBufferSlotStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_BUFFER_SLOT_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_BUFFER_SLOT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_BUFFER_SLOT_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case NTASI_AGX_BUFFER_SLOT_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

/*
 * Will this submission need an InitBuffer command on the vertex pipe?
 *
 * The reservation is taken BEFORE the memory prepare runs, but the InitBuffer
 * occupies a vertex-pipe ring entry that the reservation must account for --
 * validate_topology recomputes the count WITH it and refuses the whole
 * submission with ERR_RESERVATION otherwise. That refusal is why no render
 * ever reached the firmware: the first render on a queue always grows the TVB
 * or rebinds its scene slot, so it always needed the extra entry and the
 * reservation never reserved it.
 *
 * Read-only: it must not grow the TVB or take a slot, because the reservation
 * it is sizing may still fail. It mirrors exactly the two conditions the
 * prepare path uses (Asahi's `scene.rebind() || tvb_grown`,
 * drivers/gpu/drm/asahi/queue/render.rs), and prepare verifies the prediction.
 */
NTSTATUS
AgxkmdQueueMemoryPredictInitBuffer(PAGXKMD_DEVICE_CONTEXT Dev,
                                    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
                                    uint32_t RequiredBlocks,
                                    BOOLEAN *OutNeed)
{
    BOOLEAN grow;
    BOOLEAN rebind;

    if (Dev == NULL || Runtime == NULL || OutNeed == NULL ||
        Dev->BufferSlotLock == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Published || Runtime->Poisoned)
        return STATUS_INVALID_DEVICE_STATE;

    grow = RequiredBlocks > Runtime->BufferGrowth.current_blocks;

    WdfSpinLockAcquire(Dev->BufferSlotLock);
    rebind = ntasi_agx_buffer_slot_scene_would_rebind(
                 &Dev->BufferSlots, &Runtime->BufferSlot) ? TRUE : FALSE;
    WdfSpinLockRelease(Dev->BufferSlotLock);

    *OutNeed = (grow || rebind) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemorySceneBegin(PAGXKMD_DEVICE_CONTEXT Dev,
                             PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
                             uint32_t *Slot,
                             BOOLEAN *Rebind)
{
    bool rebind;
    int rc;

    if (Dev == NULL || Runtime == NULL || Slot == NULL || Rebind == NULL ||
        Dev->BufferSlotLock == NULL || !Runtime->Published)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->BufferSlotLock);
    rc = ntasi_agx_buffer_slot_scene_begin(
        &Dev->BufferSlots, &Runtime->BufferSlot, Slot, &rebind);
    WdfSpinLockRelease(Dev->BufferSlotLock);
    if (rc == NTASI_AGX_BUFFER_SLOT_OK)
        *Rebind = rebind ? TRUE : FALSE;
    return AgxkmdBufferSlotStatus(rc);
}

NTSTATUS
AgxkmdQueueMemorySceneComplete(PAGXKMD_DEVICE_CONTEXT Dev,
                                PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
                                uint32_t Slot)
{
    int rc;

    if (Dev == NULL || Runtime == NULL || Dev->BufferSlotLock == NULL)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->BufferSlotLock);
    rc = ntasi_agx_buffer_slot_scene_complete(
        &Dev->BufferSlots, &Runtime->BufferSlot, Slot);
    WdfSpinLockRelease(Dev->BufferSlotLock);
    return AgxkmdBufferSlotStatus(rc);
}

NTSTATUS
AgxkmdQueueMemorySceneInvalidate(PAGXKMD_DEVICE_CONTEXT Dev,
                                  PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    int rc;

    if (Dev == NULL || Runtime == NULL || Dev->BufferSlotLock == NULL)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->BufferSlotLock);
    rc = ntasi_agx_buffer_slot_queue_invalidate(&Runtime->BufferSlot);
    WdfSpinLockRelease(Dev->BufferSlotLock);
    return AgxkmdBufferSlotStatus(rc);
}

static NTSTATUS
AgxkmdQueueMemorySceneShutdown(PAGXKMD_DEVICE_CONTEXT Dev,
                                PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    int rc;

    if (Dev == NULL || Runtime == NULL || Dev->BufferSlotLock == NULL)
        return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(Dev->BufferSlotLock);
    rc = ntasi_agx_buffer_slot_queue_shutdown(&Runtime->BufferSlot);
    WdfSpinLockRelease(Dev->BufferSlotLock);
    return AgxkmdBufferSlotStatus(rc);
}

static NTSTATUS
AgxkmdQueueTpcStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_QUEUE_TPC_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case NTASI_AGX_QUEUE_TPC_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_QUEUE_TPC_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

uint64_t
AgxkmdQueueMemoryTpcCurrentSize(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    if (Runtime == NULL)
        return 0;
    return ntasi_agx_queue_tpc_current_size(&Runtime->Tpc);
}

NTSTATUS
AgxkmdQueueMemoryTpcPrepare(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint64_t SubmissionToken,
    uint64_t RequiredSize,
    const struct ntasi_agx_vm_heap_transaction_allocation *NewAllocation,
    struct ntasi_agx_vm_heap_transaction_allocation *SelectedAllocation)
{
    NTSTATUS status;

    if (Runtime == NULL || SelectedAllocation == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdQueueTpcStatus(ntasi_agx_queue_tpc_prepare(
        &Runtime->Tpc, SubmissionToken, RequiredSize, NewAllocation));
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdQueueTpcStatus(ntasi_agx_queue_tpc_prepared_allocation(
        &Runtime->Tpc, SubmissionToken, SelectedAllocation));
    if (!NT_SUCCESS(status))
        (void)ntasi_agx_queue_tpc_abort(&Runtime->Tpc, SubmissionToken);
    return status;
}

NTSTATUS
AgxkmdQueueMemoryTpcAbort(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
                           uint64_t SubmissionToken)
{
    if (Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxkmdQueueTpcStatus(ntasi_agx_queue_tpc_abort(
        &Runtime->Tpc, SubmissionToken));
}

NTSTATUS
AgxkmdQueueMemoryTpcPublish(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
                             uint64_t SubmissionToken)
{
    if (Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxkmdQueueTpcStatus(ntasi_agx_queue_tpc_publish(
        &Runtime->Tpc, SubmissionToken));
}

NTSTATUS
AgxkmdQueueMemoryTpcComplete(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
                              uint64_t SubmissionToken)
{
    if (Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxkmdQueueTpcStatus(ntasi_agx_queue_tpc_complete(
        &Runtime->Tpc, SubmissionToken));
}

NTSTATUS
AgxkmdQueueMemoryTpcCollect(PAGXKMD_DEVICE_CONTEXT Dev,
                             PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    struct ntasi_agx_vm_heap_transaction_allocation allocation;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    for (;;) {
        rc = ntasi_agx_queue_tpc_retirement_peek(
            &Runtime->Tpc, &allocation);
        if (rc == NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND)
            return STATUS_SUCCESS;
        if (rc != NTASI_AGX_QUEUE_TPC_OK)
            return AgxkmdQueueTpcStatus(rc);
        status = AgxkmdVmHeapAllocationRetire(
            Dev, Runtime->VmId, &allocation);
        if (!NT_SUCCESS(status))
            return status;
        rc = ntasi_agx_queue_tpc_retirement_confirm(
            &Runtime->Tpc, &allocation);
        if (rc != NTASI_AGX_QUEUE_TPC_OK)
            return AgxkmdQueueTpcStatus(rc);
    }
}

static NTSTATUS
AgxkmdQueueMemoryGlobal(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint16_t Role,
    uint8_t Pipe,
    struct ntasi_agx_heap_transaction_allocation **Allocation,
    PVOID *CpuAddress)
{
    uint32_t found = UINT32_MAX;

    if (Runtime == NULL || Allocation == NULL || CpuAddress == NULL ||
        Runtime->Plan.global_count != Runtime->Global.Transaction.allocation_count)
        return STATUS_INVALID_PARAMETER;
    for (uint32_t i = 0; i < Runtime->Plan.global_count; i++) {
        const struct ntasi_agx_queue_global_memory_spec *spec =
            &Runtime->Plan.global[i];

        if (spec->role != Role || spec->pipe != Pipe)
            continue;
        if (found != UINT32_MAX)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        found = i;
    }
    if (found == UINT32_MAX || Runtime->Global.CpuAddress[found] == NULL ||
        Runtime->Global.Transaction.allocations[found].role != Role ||
        Runtime->Global.Transaction.allocations[found].heap_class !=
            Runtime->Plan.global[found].heap_class)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    *Allocation = &Runtime->Global.Transaction.allocations[found];
    *CpuAddress = Runtime->Global.CpuAddress[found];
    return STATUS_SUCCESS;
}

/*
 * The notifier threshold's CPU mapping -- the value that gates every firmware
 * completion event.
 *
 * Exposed separately from AgxkmdQueueMemorySubmissionResources() because the
 * submission path needs to WRITE this one, not just read its DVA, and it does
 * so at a different point: once per submission, before the doorbell, from the
 * publication stage. See cores/agx-cmdstream-core/agx_notifier_threshold.h.
 *
 * The buffer is FW_SHARED_RW and therefore uncached, so a plain store is
 * visible to firmware once ordered; no flush is involved and no second
 * mapping is created.
 */
NTSTATUS
AgxkmdQueueMemoryNotifierThreshold(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime, uint8_t **OutData, SIZE_T *OutSize)
{
    struct ntasi_agx_heap_transaction_allocation *global;
    PVOID cpu;
    NTSTATUS status;

    if (Runtime == NULL || OutData == NULL || OutSize == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutData = NULL;
    *OutSize = 0;
    if (!Runtime->Published || Runtime->Poisoned)
        return STATUS_INVALID_DEVICE_STATE;
    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_THRESHOLD, UINT8_MAX, &global, &cpu);
    if (!NT_SUCCESS(status))
        return status;
    if (cpu == NULL ||
        global->allocation.real_size < NTASI_AGX_G14X_THRESHOLD_SIZE)
        return STATUS_INVALID_DEVICE_STATE;
    *OutData = (uint8_t *)cpu;
    *OutSize = (SIZE_T)global->allocation.real_size;
    return STATUS_SUCCESS;
}

/*
 * Read-only pipeline probe for the diag query -- see kmd_diag.h v5.
 *
 * Caller holds QueueLock, which is what keeps this runtime and its backing
 * alive; nothing here writes to any firmware-visible byte. Three sources:
 *
 *   - per-pipe RingState (HEAP_SHARED, uncached): gpu_doneptr / gpu_rptr are
 *     FIRMWARE-written progress cursors, cpu_wptr is the driver's own
 *     publish cursor. Offsets are the source-pinned agx_queue_backing.h set.
 *   - the Threshold object (HEAP_SHARED, uncached): the value the
 *     publication-stage raise writes and firmware compares against.
 *   - the Notifier object (HEAP_PRIVATE, cached CPU alias): generation and
 *     cur_count at +0x08/+0x0c per Asahi fw/event.rs raw::Notifier. The
 *     alias is invalidated before the read, same contract as
 *     AgxkmdEventMemoryPrepareFirmwareRead; a stale value remains possible
 *     here, which is why these land in a separately-licensed sample bit.
 *
 * Deliberately tolerant of Poisoned: a poisoned queue is precisely the one
 * whose progress state most needs reading. Only Published gates the sample,
 * because unpublished backing may not be firmware-owned yet.
 */
static NTSTATUS
AgxkmdQueueMemoryVm(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint16_t Role,
    uint16_t Instance,
    struct ntasi_agx_vm_heap_transaction_allocation **Allocation,
    PVOID *CpuAddress);

NTSTATUS
AgxkmdQueueMemoryDiagSample(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    PAGXKMD_QUEUE_MEMORY_DIAG_SAMPLE Out)
{
    struct ntasi_agx_heap_transaction_allocation *allocation;
    PVOID cpu;
    NTSTATUS status;
    uint32_t pipe;

    if (Dev == NULL || Runtime == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Out, sizeof(*Out));
    if (!Runtime->Published)
        return STATUS_INVALID_DEVICE_STATE;

    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        status = AgxkmdQueueMemoryGlobal(
            Runtime, NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE, (uint8_t)pipe,
            &allocation, &cpu);
        if (!NT_SUCCESS(status) || cpu == NULL ||
            allocation->allocation.real_size <
                NTASI_AGX_G14X_RING_CPU_WPTR + sizeof(uint32_t))
            continue;
        KeMemoryBarrier();
        Out->WqGpuDoneptr[pipe] = *(volatile uint32_t *)(
            (uint8_t *)cpu + NTASI_AGX_G14X_RING_GPU_DONEPTR);
        Out->WqGpuRptr[pipe] = *(volatile uint32_t *)(
            (uint8_t *)cpu + NTASI_AGX_G14X_RING_GPU_RPTR);
        Out->WqCpuWptr[pipe] = *(volatile uint32_t *)(
            (uint8_t *)cpu + NTASI_AGX_G14X_RING_CPU_WPTR);
        Out->WqSampled |= 1u << pipe;
    }

    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_THRESHOLD, UINT8_MAX, &allocation,
        &cpu);
    if (NT_SUCCESS(status) && cpu != NULL &&
        allocation->allocation.real_size >= NTASI_AGX_G14X_THRESHOLD_SIZE) {
        KeMemoryBarrier();
        Out->Threshold = *(volatile uint64_t *)cpu;
        Out->NotifierSampled |= 1u;
    }

    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_NOTIFIER, UINT8_MAX, &allocation,
        &cpu);
    if (NT_SUCCESS(status) && cpu != NULL &&
        allocation->allocation.real_size >= 0x10u &&
        NT_SUCCESS(AgxkmdHeapAllocationInvalidate(Dev, allocation))) {
        KeMemoryBarrier();
        Out->NotifierGeneration =
            *(volatile uint32_t *)((uint8_t *)cpu + 0x08u);
        Out->NotifierCurCount =
            *(volatile uint32_t *)((uint8_t *)cpu + 0x0cu);
        Out->NotifierSampled |= 2u;
    }

    /* v24: persistent TVB Buffer state. Everything read here is written by the
     * firmware, so a submit that leaves all of it at its driver-initialized
     * value proves the TA never reached the buffer manager. */
    for (pipe = 0; pipe < 2u; pipe++) {
        status = AgxkmdQueueMemoryGlobal(
            Runtime, NTASI_AGX_QUEUE_MEMORY_PIPE_INFO, (uint8_t)pipe,
            &allocation, &cpu);
        if (NT_SUCCESS(status) && cpu != NULL &&
            allocation->allocation.real_size >=
                NTASI_AGX_G14X_QUEUE_INFO_SIZE &&
            NT_SUCCESS(AgxkmdHeapAllocationInvalidate(Dev, allocation))) {
            KeMemoryBarrier();
            for (uint32_t w = 0; w < 44u; w++)
                Out->QueueInfoWords[pipe][w] =
                    *((volatile uint32_t *)cpu + w);
            Out->QueueInfoSampled |= 1u << pipe;
        }
        status = AgxkmdQueueMemoryGlobal(
            Runtime, NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE, (uint8_t)pipe,
            &allocation, &cpu);
        if (NT_SUCCESS(status) && cpu != NULL &&
            allocation->allocation.real_size >= 0x70u &&
            NT_SUCCESS(AgxkmdHeapAllocationInvalidate(Dev, allocation))) {
            KeMemoryBarrier();
            for (uint32_t w = 0; w < 7u; w++)
                Out->RingStateWords[pipe][w] = *(volatile uint32_t *)(
                    (uint8_t *)cpu + w * 0x10u);
        }
    }

    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO, UINT8_MAX, &allocation,
        &cpu);
    if (NT_SUCCESS(status) && cpu != NULL &&
        allocation->allocation.real_size >= NTASI_AGX_G14X_BUFFER_INFO_SIZE &&
        NT_SUCCESS(AgxkmdHeapAllocationInvalidate(Dev, allocation))) {
        const volatile uint8_t *info = (const volatile uint8_t *)cpu;

        KeMemoryBarrier();
        Out->BufGpuCounter = *(volatile uint32_t *)(info + 0x00u);
        Out->BufLastId = *(volatile int32_t *)(info + 0x08u);
        Out->BufCurId = *(volatile int32_t *)(info + 0x0cu);
        Out->BufGpuCounter2 = *(volatile uint32_t *)(info + 0x14u);
        Out->BufPageCount = *(volatile uint32_t *)(
            info + NTASI_AGX_G14X_BUFFER_INFO_PAGE_COUNT);
        Out->BufBlockCount = *(volatile uint32_t *)(
            info + NTASI_AGX_G14X_BUFFER_INFO_BLOCK_COUNT);
        Out->BufLastPage = *(volatile uint32_t *)(
            info + NTASI_AGX_G14X_BUFFER_INFO_LAST_PAGE);
        Out->BufGpuPagePtr1 = *(volatile uint32_t *)(info + 0x50u);
        Out->BufGpuPagePtr2 = *(volatile uint32_t *)(info + 0x54u);
        /* The DVAs the hardware buffer manager dereferences in the USER VM.
         * These have only ever been checked by value, never walked. */
        Out->BmPageListDva = *(volatile uint32_t *)(
                                 info + NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST) |
                             ((uint64_t)*(volatile uint32_t *)(
                                  info + NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST +
                                  4u) << 32);
        Out->BmBlockListDva = *(volatile uint32_t *)(
                                  info +
                                  NTASI_AGX_G14X_BUFFER_INFO_BLOCK_LIST) |
                              ((uint64_t)*(volatile uint32_t *)(
                                   info +
                                   NTASI_AGX_G14X_BUFFER_INFO_BLOCK_LIST +
                                   4u) << 32);
        Out->BufSampled |= 1u;
    }

    /* First TVB block page number, from the block list the hardware reads. */
    {
        struct ntasi_agx_vm_heap_transaction_allocation *blAlloc;
        PVOID blCpu;

        if (NT_SUCCESS(AgxkmdQueueMemoryVm(
                Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST, 0,
                &blAlloc, &blCpu)) &&
            blCpu != NULL && blAlloc->allocation.real_size >= 8u) {
            KeMemoryBarrier();
            Out->BmTvbBlock0Dva =
                ((uint64_t)*(volatile uint32_t *)blCpu) << 15;
        }
    }

    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL, UINT8_MAX,
        &allocation, &cpu);
    if (NT_SUCCESS(status) && cpu != NULL &&
        allocation->allocation.real_size >= 0x0cu &&
        NT_SUCCESS(AgxkmdHeapAllocationInvalidate(Dev, allocation))) {
        KeMemoryBarrier();
        Out->BufCtlTotal = *(volatile uint32_t *)((uint8_t *)cpu + 0x00u);
        Out->BufCtlWptr = *(volatile uint32_t *)((uint8_t *)cpu + 0x04u);
        Out->BufCtlUnk = *(volatile uint32_t *)((uint8_t *)cpu + 0x08u);
        Out->BufSampled |= 2u;
    }

    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS, UINT8_MAX, &allocation,
        &cpu);
    if (NT_SUCCESS(status) && cpu != NULL &&
        allocation->allocation.real_size >= 0x24u &&
        NT_SUCCESS(AgxkmdHeapAllocationInvalidate(Dev, allocation))) {
        KeMemoryBarrier();
        Out->BufStatsMaxPages = *(volatile uint32_t *)((uint8_t *)cpu + 0x00u);
        Out->BufStatsMaxB = *(volatile uint32_t *)((uint8_t *)cpu + 0x04u);
        Out->BufStatsOverflow = *(volatile uint32_t *)((uint8_t *)cpu + 0x08u);
        Out->BufStatsGpuC = *(volatile uint32_t *)((uint8_t *)cpu + 0x0cu);
        Out->BufStatsReset = *(volatile uint32_t *)((uint8_t *)cpu + 0x20u);
        Out->BufSampled |= 4u;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemorySubmissionResources(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_submission_queue_resources *Out)
{
    struct ntasi_agx_heap_transaction_allocation *allocation;
    uint64_t work_stats[NTASI_AGX_QUEUE_PIPE_COUNT];
    PVOID cpu;
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Published || Runtime->Poisoned ||
        Runtime->BufferGrowth.faulted ||
        !Dev->InitdataGraphReady)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(Out, sizeof(*Out));
    if (ntasi_agx_initdata_g14x_v13_5_work_stats_addresses(
            &Dev->InitdataAddresses, work_stats) !=
        NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Out->queue_id = Runtime->QueueId;
    /* AppleAgxGpu's legacy runtime already uses QueueId as its firmware
     * identity.  WDDM supplies a distinct monotonic ID through the same core
     * field because its logical ContextId is recyclable. */
    Out->firmware_queue_id = Runtime->QueueId;
    Out->vm_slot = Runtime->VmId;
    Out->counter_base = Runtime->Counter;
    Out->usc_exec_base = Runtime->UscExecBase;
    Out->tvb_block_count = Runtime->BufferGrowth.current_blocks;
    RtlCopyMemory(Out->stats_dva, work_stats, sizeof(work_stats));
#define GET_DVA(role, pipe, field)                                               \
    do {                                                                          \
        status = AgxkmdQueueMemoryGlobal(                                         \
            Runtime, (role), (pipe), &allocation, &cpu);                          \
        if (!NT_SUCCESS(status))                                                  \
            return status;                                                        \
        (field) = allocation->allocation.dva;                                     \
    } while (0)
    GET_DVA(NTASI_AGX_QUEUE_MEMORY_NOTIFIER, UINT8_MAX,
            Out->notifier_dva);
    GET_DVA(NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO, UINT8_MAX,
            Out->buffer_info_dva);
    GET_DVA(NTASI_AGX_QUEUE_MEMORY_BUFFER_KERNEL, UINT8_MAX,
            Out->buffer_kernel_dva);
    GET_DVA(NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS, UINT8_MAX,
            Out->buffer_stats_dva);
    for (uint32_t pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        GET_DVA(NTASI_AGX_QUEUE_MEMORY_PIPE_INFO, (uint8_t)pipe,
                Out->queue_info_dva[pipe]);
#undef GET_DVA
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryRingLive(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_submission_ring_live *Out)
{
    struct ntasi_agx_submission_ring_live next;
    struct ntasi_agx_heap_transaction_allocation *allocation;
    PVOID cpu;
    NTSTATUS status;
    uint32_t pipe;

    if (Runtime == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Published || Runtime->Poisoned ||
        Runtime->BufferGrowth.faulted || Runtime->QueueGeneration == 0)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(&next, sizeof(next));
    next.queue_id = Runtime->QueueId;
    next.queue_generation = Runtime->QueueGeneration;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        status = AgxkmdQueueMemoryGlobal(
            Runtime, NTASI_AGX_QUEUE_MEMORY_PIPE_RING, (uint8_t)pipe,
            &allocation, &cpu);
        if (!NT_SUCCESS(status))
            return status;
        if (allocation->allocation.real_size < NTASI_AGX_G14X_RING_BYTES ||
            allocation->allocation.real_size > SIZE_MAX ||
            allocation->allocation.dva == 0 ||
            (allocation->allocation.dva & UINT64_C(7)) != 0)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        next.ring[pipe].data = (uint8_t *)cpu;
        next.ring[pipe].size = (SIZE_T)allocation->allocation.real_size;
        next.ring[pipe].dva = allocation->allocation.dva;

        status = AgxkmdQueueMemoryGlobal(
            Runtime, NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE, (uint8_t)pipe,
            &allocation, &cpu);
        if (!NT_SUCCESS(status))
            return status;
        if (allocation->allocation.real_size <
                NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE ||
            allocation->allocation.real_size > SIZE_MAX ||
            allocation->allocation.dva == 0 ||
            (allocation->allocation.dva & UINT64_C(3)) != 0)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        next.ring_state[pipe].data = (uint8_t *)cpu;
        next.ring_state[pipe].size =
            (SIZE_T)allocation->allocation.real_size;
        next.ring_state[pipe].dva = allocation->allocation.dva;
    }
    *Out = next;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryPublicationFlush(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint8_t PipeMask,
    BOOLEAN RingStates)
{
    struct ntasi_agx_heap_transaction_allocation *allocation;
    uint16_t role;
    PVOID cpu;
    uint32_t pipe;
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || PipeMask == 0 ||
        (PipeMask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Published || Runtime->Poisoned ||
        Runtime->QueueGeneration == 0)
        return STATUS_INVALID_DEVICE_STATE;
    role = RingStates ? NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE :
                        NTASI_AGX_QUEUE_MEMORY_PIPE_RING;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((PipeMask & (1u << pipe)) == 0)
            continue;
        status = AgxkmdQueueMemoryGlobal(
            Runtime, role, (uint8_t)pipe, &allocation, &cpu);
        if (!NT_SUCCESS(status))
            return status;
        UNREFERENCED_PARAMETER(cpu);
        status = AgxkmdHeapAllocationFlush(Dev, allocation);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryBindGeneration(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t QueueGeneration)
{
    if (Runtime == NULL || QueueGeneration == 0)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Published || Runtime->Poisoned ||
        Runtime->QueueGeneration != 0)
        return STATUS_INVALID_DEVICE_STATE;
    Runtime->QueueGeneration = QueueGeneration;
    return STATUS_SUCCESS;
}

VOID
AgxkmdQueueMemoryMarkFirmwareObserved(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    NT_ASSERT(Runtime != NULL && Runtime->Published);
    if (Runtime != NULL && Runtime->Published)
        Runtime->FirmwareObserved = TRUE;
}

NTSTATUS
AgxkmdQueueMemoryContextDestroySnapshot(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_destroy_context *OutContext,
    struct ntasi_agx_devctrl_destroy_transaction **OutTransaction,
    BOOLEAN *OutRequired)
{
    struct ntasi_agx_heap_transaction_allocation *allocation;
    PVOID cpu;
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || OutContext == NULL ||
        OutTransaction == NULL || OutRequired == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(OutContext, sizeof(*OutContext));
    *OutTransaction = &Runtime->ContextDestroy;
    *OutRequired = FALSE;
    if (!Runtime->Published || Runtime->Poisoned)
        return STATUS_INVALID_DEVICE_STATE;
    if (!Runtime->FirmwareObserved || Runtime->ContextDestroyed)
        return STATUS_SUCCESS;

    *OutRequired = TRUE;
    if (Runtime->ContextDestroy.state != NTASI_AGX_DEVCTRL_DESTROY_IDLE) {
        /* Irreversible retry: retain the exact live-byte snapshot that was
         * packed before first publication. Firmware backing stays mapped, but
         * no retry is permitted to silently change the command identity. */
        if (!Runtime->ContextDestroyGarbageSnapshotted)
            return STATUS_INVALID_DEVICE_STATE;
        *OutContext = Runtime->ContextDestroy.context;
        return STATUS_SUCCESS;
    }

    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT, UINT8_MAX,
        &allocation, &cpu);
    if (!NT_SUCCESS(status))
        return status;
    if (cpu == NULL || allocation->allocation.dva == 0 ||
        allocation->allocation.real_size < NTASI_AGX_G14X_GPU_CONTEXT_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    /* GpuContextData is firmware-mutable. Capture these four scalars from the
     * still-published 0x40-byte object immediately before the first pack;
     * defaults are not a retirement identity. */
    status = AgxkmdHeapAllocationInvalidate(Dev, allocation);
    if (!NT_SUCCESS(status))
        return status;
    KeMemoryBarrier();
    OutContext->gpu_context_dva = allocation->allocation.dva;
    OutContext->ctx_0 = *(volatile uint8_t *)((uint8_t *)cpu + 0x00u);
    OutContext->ctx_1 = *(volatile uint8_t *)((uint8_t *)cpu + 0x01u);
    OutContext->ctx_4 = *(volatile uint8_t *)((uint8_t *)cpu + 0x04u);
    OutContext->ctx_23 = *(volatile uint8_t *)((uint8_t *)cpu + 0x23u);
    if (!Runtime->ContextDestroyGarbageSnapshotted) {
        status = AgxkmdHeapGarbageSnapshot(
            Dev, &Runtime->ContextDestroyGarbage);
        if (!NT_SUCCESS(status))
            return status;
        Runtime->ContextDestroyGarbageSnapshotted = TRUE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryCollectContextGarbage(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || !Runtime->Published ||
        !Runtime->FirmwareObserved ||
        Runtime->ContextDestroy.state !=
            NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED ||
        !Runtime->ContextDestroyGarbageSnapshotted)
        return STATUS_INVALID_DEVICE_STATE;
    if (Runtime->ContextDestroyGarbageCollected)
        return STATUS_SUCCESS;

    /* The current queue transaction is still PUBLISHED here. Therefore it is
     * not part of the quarantine prefix and remains alive until the caller
     * marks the context destroyed and retires QueueMemory. Garbage retired
     * after the snapshot has a later FIFO sequence and is not collected. */
    status = AgxkmdHeapGarbageCollect(
        Dev, &Runtime->ContextDestroyGarbage);
    if (!NT_SUCCESS(status))
        return status;
    Runtime->ContextDestroyGarbageCollected = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryMarkContextDestroyed(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    if (Runtime == NULL || !Runtime->Published ||
        !Runtime->FirmwareObserved || Runtime->ContextDestroyed ||
        !Runtime->ContextDestroyGarbageSnapshotted ||
        !Runtime->ContextDestroyGarbageCollected ||
        Runtime->ContextDestroy.state !=
            NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED)
        return STATUS_INVALID_DEVICE_STATE;
    Runtime->ContextDestroyed = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryCompletionRetain(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    LONG oldValue;

    if (Runtime == NULL || !Runtime->Published || Runtime->Poisoned ||
        Runtime->QueueGeneration == 0)
        return STATUS_INVALID_DEVICE_STATE;
    for (;;) {
        oldValue = InterlockedCompareExchange(
            &Runtime->CompletionReferences, 0, 0);
        if (oldValue < 0)
            return STATUS_INVALID_DEVICE_STATE;
        if (oldValue == MAXLONG)
            return STATUS_INTEGER_OVERFLOW;
        if (InterlockedCompareExchange(
                &Runtime->CompletionReferences, oldValue + 1,
                oldValue) == oldValue)
            return STATUS_SUCCESS;
    }
}

NTSTATUS
AgxkmdQueueMemoryCompletionRelease(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    LONG oldValue;

    if (Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    for (;;) {
        oldValue = InterlockedCompareExchange(
            &Runtime->CompletionReferences, 0, 0);
        if (oldValue <= 0)
            return STATUS_INVALID_DEVICE_STATE;
        if (InterlockedCompareExchange(
                &Runtime->CompletionReferences, oldValue - 1,
                oldValue) == oldValue)
            return STATUS_SUCCESS;
    }
}

NTSTATUS
AgxkmdQueueMemoryCounterReserve(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
                                 uint32_t Count,
                                 uint64_t *Base)
{
    if (Runtime == NULL || Base == NULL || Count == 0)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Published || Runtime->Poisoned ||
        Runtime->BufferGrowth.faulted)
        return STATUS_INVALID_DEVICE_STATE;
    if (Runtime->Counter > UINT64_MAX - Count)
        return STATUS_INTEGER_OVERFLOW;
    *Base = Runtime->Counter;
    Runtime->Counter += Count;
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdQueueMemoryVm(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint16_t Role,
    uint16_t Instance,
    struct ntasi_agx_vm_heap_transaction_allocation **Allocation,
    PVOID *CpuAddress)
{
    uint32_t found = UINT32_MAX;

    if (Runtime == NULL || Allocation == NULL || CpuAddress == NULL ||
        Runtime->Vm.Transaction.allocation_count != Runtime->Plan.vm_count)
        return STATUS_INVALID_PARAMETER;
    for (uint32_t i = 0; i < Runtime->Vm.Transaction.allocation_count; i++) {
        uint16_t planIndex = Runtime->Vm.PlanIndex[i];
        const struct ntasi_agx_queue_vm_memory_spec *spec;

        if (planIndex >= Runtime->Plan.vm_count)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        spec = &Runtime->Plan.vm[planIndex];
        if (spec->role != Role || spec->instance != Instance)
            continue;
        if (found != UINT32_MAX)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        found = i;
    }
    if (found == UINT32_MAX || Runtime->Vm.CpuAddress[found] == NULL ||
        Runtime->Vm.Transaction.allocations[found].role != Role ||
        Runtime->Vm.Transaction.allocations[found].heap_class !=
            Runtime->Plan.vm[Runtime->Vm.PlanIndex[found]].heap_class)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    *Allocation = &Runtime->Vm.Transaction.allocations[found];
    *CpuAddress = Runtime->Vm.CpuAddress[found];
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryEnsureTvb(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t RequiredBlocks,
    BOOLEAN *Grew)
{
    struct ntasi_agx_buffer_growth_plan plan;
    struct ntasi_agx_buffer_growth_buffers buffers;
    struct ntasi_agx_vm_heap_transaction_allocation *pageList;
    struct ntasi_agx_vm_heap_transaction_allocation *blockList;
    struct ntasi_agx_heap_transaction_allocation *info;
    struct ntasi_agx_heap_transaction_allocation *control;
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION prepared = NULL;
    PVOID pageListCpu;
    PVOID blockListCpu;
    PVOID infoCpu;
    PVOID controlCpu;
    uint32_t retainedIndex;
    BOOLEAN published = FALSE;
    BOOLEAN idle;
    int rc;
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Grew == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Published || Runtime->Poisoned ||
        Runtime->BufferGrowth.faulted)
        return STATUS_INVALID_DEVICE_STATE;
    *Grew = FALSE;
    if (Dev->BufferSlotLock == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    WdfSpinLockAcquire(Dev->BufferSlotLock);
    idle = Runtime->BufferSlot.active_scene_count == 0 ? TRUE : FALSE;
    WdfSpinLockRelease(Dev->BufferSlotLock);
    rc = ntasi_agx_buffer_growth_prepare(
        &Runtime->BufferGrowth, RequiredBlocks, &plan);
    if (rc == NTASI_AGX_BUFFER_GROWTH_UNCHANGED)
        return STATUS_SUCCESS;
    if (rc != NTASI_AGX_BUFFER_GROWTH_OK)
        return AgxkmdBufferGrowthStatus(rc);
    if (Runtime->GrowthAllocationCount >= NTASI_AGX_HEAP_MAX_NODES) {
        (void)ntasi_agx_buffer_growth_abort(&Runtime->BufferGrowth, &plan);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    prepared = (PAGXKMD_VM_HEAP_PREPARED_TRANSACTION)ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(*prepared), AGXKMD_QUEUE_GROWTH_POOL_TAG);
    if (prepared == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(prepared, sizeof(*prepared));
    status = AgxkmdQueueVmHeapGrowthPrepare(
        Dev, Runtime->VmId, (uint16_t)plan.current_blocks,
        plan.allocation_size, prepared);
    if (!NT_SUCCESS(status))
        goto fail;
    if (prepared->Transaction.allocation_count != 1 ||
        prepared->PlanIndex[0] != plan.current_blocks ||
        prepared->Transaction.allocations[0].role !=
            NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK ||
        prepared->Transaction.allocations[0].allocation.real_size !=
            plan.allocation_size) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    status = AgxkmdQueueMemoryVm(
        Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST, 0,
        &pageList, &pageListCpu);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdQueueMemoryVm(
        Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST, 0,
        &blockList, &blockListCpu);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO, UINT8_MAX,
        &info, &infoCpu);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdQueueMemoryGlobal(
        Runtime, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL, UINT8_MAX,
        &control, &controlCpu);
    if (!NT_SUCCESS(status))
        goto fail;
    RtlZeroMemory(&buffers, sizeof(buffers));
    buffers.page_list.data = (uint8_t *)pageListCpu;
    buffers.page_list.size = (SIZE_T)pageList->allocation.real_size;
    buffers.block_list.data = (uint8_t *)blockListCpu;
    buffers.block_list.size = (SIZE_T)blockList->allocation.real_size;
    buffers.info.data = (uint8_t *)infoCpu;
    buffers.info.size = (SIZE_T)info->allocation.real_size;
    buffers.block_control.data = (uint8_t *)controlCpu;
    buffers.block_control.size = (SIZE_T)control->allocation.real_size;

    status = AgxkmdVmHeapTransactionPublish(Dev, prepared);
    if (!NT_SUCCESS(status))
        goto fail;
    published = TRUE;
    retainedIndex = Runtime->GrowthAllocationCount;
    /* Growth allocations are prepared by AgxkmdQueueVmHeapGrowthPrepare in the
     * driver-local QUEUE_PERSISTENT domain, not the core plan domain. */
    status = AgxkmdVmHeapTransactionDetachSingle(
        prepared, AGXKMD_VM_HEAP_LIFETIME_QUEUE_PERSISTENT,
        &Runtime->GrowthAllocations[retainedIndex]);
    if (!NT_SUCCESS(status)) {
        Runtime->Poisoned = TRUE;
        goto fail;
    }
    Runtime->GrowthAllocationCount++;

    rc = ntasi_agx_buffer_growth_write_lists(
        &Runtime->BufferGrowth, &plan,
        Runtime->GrowthAllocations[retainedIndex].allocation.dva, &buffers);
    if (rc != NTASI_AGX_BUFFER_GROWTH_OK) {
        status = AgxkmdBufferGrowthStatus(rc);
        if (NT_SUCCESS(AgxkmdVmHeapAllocationRetire(
                Dev, Runtime->VmId,
                &Runtime->GrowthAllocations[retainedIndex]))) {
            RtlZeroMemory(&Runtime->GrowthAllocations[retainedIndex],
                          sizeof(Runtime->GrowthAllocations[retainedIndex]));
            Runtime->GrowthAllocationCount--;
            published = FALSE;
        } else {
            Runtime->Poisoned = TRUE;
        }
        goto fail;
    }
    status = AgxkmdVmHeapAllocationFlush(Dev, Runtime->VmId, pageList);
    if (NT_SUCCESS(status))
        status = AgxkmdVmHeapAllocationFlush(
            Dev, Runtime->VmId, blockList);
    if (!NT_SUCCESS(status)) {
        Runtime->Poisoned = TRUE;
        goto fail;
    }
    KeMemoryBarrier();
    rc = ntasi_agx_buffer_growth_write_counters(
        &Runtime->BufferGrowth, &plan, &buffers, idle ? true : false);
    if (rc != NTASI_AGX_BUFFER_GROWTH_OK) {
        Runtime->Poisoned = TRUE;
        status = AgxkmdBufferGrowthStatus(rc);
        goto fail;
    }
    if (idle) {
        status = AgxkmdHeapAllocationFlush(Dev, info);
        if (!NT_SUCCESS(status)) {
            Runtime->Poisoned = TRUE;
            goto fail;
        }
    }
    KeMemoryBarrier();
    rc = ntasi_agx_buffer_growth_publish(&Runtime->BufferGrowth, &plan);
    if (rc != NTASI_AGX_BUFFER_GROWTH_OK) {
        Runtime->Poisoned = TRUE;
        status = AgxkmdBufferGrowthStatus(rc);
        goto fail;
    }
    RtlSecureZeroMemory(prepared, sizeof(*prepared));
    ExFreePoolWithTag(prepared, AGXKMD_QUEUE_GROWTH_POOL_TAG);
    *Grew = TRUE;
    return STATUS_SUCCESS;

fail:
    if (Runtime->BufferGrowth.prepared) {
        if (Runtime->BufferGrowth.stage == 1) {
            (void)ntasi_agx_buffer_growth_abort(
                &Runtime->BufferGrowth, &plan);
        } else {
            (void)ntasi_agx_buffer_growth_fail(
                &Runtime->BufferGrowth, &plan);
            Runtime->Poisoned = TRUE;
        }
    }
    if (prepared != NULL && prepared->Valid) {
        NTSTATUS cleanupStatus = published ?
            AgxkmdVmHeapTransactionRetire(Dev, prepared) :
            AgxkmdVmHeapTransactionAbort(Dev, prepared);

        if (!NT_SUCCESS(cleanupStatus)) {
            Runtime->Poisoned = TRUE;
            status = cleanupStatus;
        }
    }
    if (prepared != NULL) {
        RtlSecureZeroMemory(prepared, sizeof(*prepared));
        ExFreePoolWithTag(prepared, AGXKMD_QUEUE_GROWTH_POOL_TAG);
    }
    return status;
}

static NTSTATUS
AgxkmdQueueMemoryMaterialize(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    struct ntasi_agx_g14x_queue_backing_config queueConfig;
    struct ntasi_agx_g14x_queue_backing_buffers queueBuffers;
    struct ntasi_agx_g14x_buffer_backing_config bufferConfig;
    struct ntasi_agx_g14x_buffer_backing_buffers bufferBuffers;
    struct ntasi_agx_heap_transaction_allocation *global;
    struct ntasi_agx_vm_heap_transaction_allocation *vm;
    PVOID cpu;
    uint64_t ignoredDva;
    NTSTATUS status;

    if (Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&queueConfig, sizeof(queueConfig));
    RtlZeroMemory(&queueBuffers, sizeof(queueBuffers));
    RtlZeroMemory(&bufferConfig, sizeof(bufferConfig));
    RtlZeroMemory(&bufferBuffers, sizeof(bufferBuffers));

#define GET_GLOBAL(role, pipe, configField, bufferField)                       \
    do {                                                                        \
        status = AgxkmdQueueMemoryGlobal(Runtime, (role), (pipe), &global,     \
                                          &cpu);                                \
        if (!NT_SUCCESS(status))                                                \
            return status;                                                      \
        (configField) = global->allocation.dva;                                 \
        (bufferField).data = (uint8_t *)cpu;                                    \
        (bufferField).size = (SIZE_T)global->allocation.real_size;              \
    } while (0)

    queueConfig.queue_id = Runtime->QueueId;
    queueConfig.priority = Runtime->Priority;
    queueConfig.ring_entry_count = NTASI_AGX_G14X_WQ_ENTRY_COUNT;
    queueConfig.disable_compute_preemption = TRUE;
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST, UINT8_MAX,
               queueConfig.notifier_list, queueBuffers.notifier_list);
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_NOTIFIER, UINT8_MAX,
               queueConfig.notifier, queueBuffers.notifier);
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_THRESHOLD, UINT8_MAX,
               queueConfig.threshold, queueBuffers.threshold);
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT, UINT8_MAX,
               queueConfig.gpu_context, queueBuffers.gpu_context);
    for (uint32_t pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_PIPE_INFO, (uint8_t)pipe,
                   queueConfig.pipes[pipe].queue_info,
                   queueBuffers.queue_info[pipe]);
        GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE, (uint8_t)pipe,
                   queueConfig.pipes[pipe].ring_state,
                   queueBuffers.ring_state[pipe]);
        GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_PIPE_RING, (uint8_t)pipe,
                   queueConfig.pipes[pipe].ring,
                   queueBuffers.ring[pipe]);
        GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER, (uint8_t)pipe,
                   queueConfig.pipes[pipe].gpu_buf,
                   queueBuffers.gpu_buf[pipe]);
    }

    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO, UINT8_MAX,
               ignoredDva, bufferBuffers.info);
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL, UINT8_MAX,
               bufferConfig.block_control, bufferBuffers.block_control);
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_BUFFER_COUNTER, UINT8_MAX,
               bufferConfig.counter, bufferBuffers.counter);
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_BUFFER_KERNEL, UINT8_MAX,
               ignoredDva, bufferBuffers.kernel_buffer);
    GET_GLOBAL(NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS, UINT8_MAX,
               ignoredDva, bufferBuffers.stats);
#undef GET_GLOBAL

#define GET_VM(role, instance, configField, bufferField)                        \
    do {                                                                         \
        status = AgxkmdQueueMemoryVm(Runtime, (role), (instance), &vm, &cpu);   \
        if (!NT_SUCCESS(status))                                                 \
            return status;                                                       \
        (configField) = vm->allocation.dva;                                      \
        (bufferField).data = (uint8_t *)cpu;                                     \
        (bufferField).size = (SIZE_T)vm->allocation.real_size;                   \
    } while (0)
    GET_VM(NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST, 0,
           bufferConfig.page_list, bufferBuffers.page_list);
    GET_VM(NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST, 0,
           bufferConfig.block_list, bufferBuffers.block_list);
    for (uint32_t block = 0;
         block < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS; block++) {
        status = AgxkmdQueueMemoryVm(
            Runtime, NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK, (uint16_t)block,
            &vm, &cpu);
        if (!NT_SUCCESS(status))
            return status;
        bufferConfig.tvb_blocks[block] = vm->allocation.dva;
    }
#undef GET_VM

    if (ntasi_agx_g14x_buffer_backing_init(
            &bufferConfig, &bufferBuffers) != NTASI_AGX_BUFFER_BACKING_OK ||
        ntasi_agx_g14x_queue_backing_init(
            &queueConfig, &queueBuffers) != NTASI_AGX_QUEUE_BACKING_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t QueueId,
    uint32_t VmId,
    uint32_t Priority,
    uint64_t UscExecBase,
    PAGXKMD_QUEUE_MEMORY_RUNTIME *OutRuntime)
{
    PAGXKMD_QUEUE_MEMORY_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || OutRuntime == NULL || QueueId == 0 ||
        QueueId > AGXKMD_MAX_QUEUES || VmId == 0 || VmId > AGXKMD_MAX_VMS ||
        Priority > 3)
        return STATUS_INVALID_PARAMETER;
    *OutRuntime = NULL;
    /* BufferSlot, Tpc, and other queue-owned portable state are inspected
     * while their WDF spin locks are held. WdfSpinLockAcquire raises to
     * DISPATCH_LEVEL, so the containing allocation must never be pageable.
     * A paged runtime can fault during file-close queue retirement after the
     * process has been idle, turning otherwise-valid teardown into a D1
     * bugcheck. */
    runtime = (PAGXKMD_QUEUE_MEMORY_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*runtime), AGXKMD_QUEUE_MEMORY_POOL_TAG);
    if (runtime == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(runtime, sizeof(*runtime));
    runtime->QueueId = QueueId;
    runtime->VmId = VmId;
    runtime->Priority = Priority;
    runtime->UscExecBase = UscExecBase;
    ntasi_agx_queue_tpc_init(&runtime->Tpc);
    ntasi_agx_buffer_slot_queue_init(&runtime->BufferSlot);
    if (ntasi_agx_buffer_growth_init(
            &runtime->BufferGrowth,
            NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS) !=
        NTASI_AGX_BUFFER_GROWTH_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    if (ntasi_agx_queue_memory_plan_build(&runtime->Plan) !=
        NTASI_AGX_QUEUE_MEMORY_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    status = AgxkmdQueueGlobalPrepare(Dev, &runtime->Plan, &runtime->Global);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdQueueVmHeapPrepare(
        Dev, VmId, &runtime->Plan, &runtime->Vm);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdQueueMemoryMaterialize(runtime);
    if (!NT_SUCCESS(status))
        goto fail;
    *OutRuntime = runtime;
    return STATUS_SUCCESS;

fail:
    {
        NTSTATUS cleanupStatus = AgxkmdQueueMemoryAbort(Dev, runtime);

        if (NT_SUCCESS(cleanupStatus))
            cleanupStatus = AgxkmdQueueMemoryRelease(runtime);
        if (!NT_SUCCESS(cleanupStatus)) {
            *OutRuntime = runtime;
            return cleanupStatus;
        }
    }
    return status;
}

NTSTATUS
AgxkmdQueueMemoryPublish(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Runtime->Published ||
        !Runtime->Global.Valid || !Runtime->Vm.Valid)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdVmHeapTransactionPublish(Dev, &Runtime->Vm);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxkmdHeapTransactionPublish(Dev, &Runtime->Global);
    if (!NT_SUCCESS(status)) {
        (void)AgxkmdVmHeapTransactionRetire(Dev, &Runtime->Vm);
        return status;
    }
    Runtime->Published = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdQueueMemoryAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;
    int tpcStatus;

    if (Dev == NULL || Runtime == NULL || Runtime->Published)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdQueueMemorySceneShutdown(Dev, Runtime);
    if (!NT_SUCCESS(status))
        return status;
    tpcStatus = ntasi_agx_queue_tpc_shutdown(&Runtime->Tpc);
    if (tpcStatus != NTASI_AGX_QUEUE_TPC_OK)
        return STATUS_DEVICE_BUSY;
    if (Runtime->Vm.Valid) {
        if (Runtime->Vm.Transaction.state == NTASI_AGX_VM_HEAP_TX_OPEN)
            status = AgxkmdVmHeapTransactionAbort(Dev, &Runtime->Vm);
        else if (Runtime->Vm.Transaction.state ==
                 NTASI_AGX_VM_HEAP_TX_PUBLISHED)
            status = AgxkmdVmHeapTransactionRetire(Dev, &Runtime->Vm);
        else
            status = STATUS_INVALID_DEVICE_STATE;
        if (!NT_SUCCESS(status))
            result = status;
    }
    if (Runtime->Global.Valid) {
        if (Runtime->Global.Transaction.state == NTASI_AGX_HEAP_TX_OPEN)
            status = AgxkmdHeapTransactionAbort(Dev, &Runtime->Global);
        else if (Runtime->Global.Transaction.state ==
                 NTASI_AGX_HEAP_TX_PUBLISHED)
            status = AgxkmdHeapTransactionDiscardUnobserved(
                Dev, &Runtime->Global);
        else
            status = STATUS_INVALID_DEVICE_STATE;
        if (!NT_SUCCESS(status) && NT_SUCCESS(result))
            result = status;
    }
    return result;
}

NTSTATUS
AgxkmdQueueMemoryRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;
    int tpcStatus;

    if (Dev == NULL || Runtime == NULL || !Runtime->Published)
        return STATUS_INVALID_PARAMETER;
    /* Once any work doorbell was accepted, firmware owns a reference to this
     * GpuContextData and its three QueueInfo objects. Only the synchronous
     * DeviceControl rptr acknowledgement licenses unmap/free. */
    if (Runtime->FirmwareObserved &&
        (!Runtime->ContextDestroyed ||
         Runtime->ContextDestroy.state !=
             NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED))
        return STATUS_DEVICE_BUSY;
    if (InterlockedCompareExchange(
            &Runtime->CompletionReferences, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;
    status = AgxkmdQueueMemorySceneShutdown(Dev, Runtime);
    if (!NT_SUCCESS(status))
        return status;
    tpcStatus = ntasi_agx_queue_tpc_shutdown(&Runtime->Tpc);
    if (tpcStatus != NTASI_AGX_QUEUE_TPC_OK)
        return STATUS_DEVICE_BUSY;
    status = AgxkmdQueueMemoryTpcCollect(Dev, Runtime);
    if (!NT_SUCCESS(status) || !ntasi_agx_queue_tpc_drained(&Runtime->Tpc))
        return NT_SUCCESS(status) ? STATUS_DEVICE_BUSY : status;
    while (Runtime->GrowthAllocationCount != 0) {
        uint32_t index = Runtime->GrowthAllocationCount - 1u;

        status = AgxkmdVmHeapAllocationRetire(
            Dev, Runtime->VmId, &Runtime->GrowthAllocations[index]);
        if (!NT_SUCCESS(status))
            return status;
        RtlZeroMemory(&Runtime->GrowthAllocations[index],
                      sizeof(Runtime->GrowthAllocations[index]));
        Runtime->GrowthAllocationCount--;
    }
    if (Runtime->Global.Valid) {
        status = Runtime->FirmwareObserved ?
            AgxkmdHeapTransactionRetire(Dev, &Runtime->Global) :
            AgxkmdHeapTransactionDiscardUnobserved(Dev, &Runtime->Global);
        if (!NT_SUCCESS(status))
            result = status;
    }
    if (Runtime->Vm.Valid) {
        status = AgxkmdVmHeapTransactionRetire(Dev, &Runtime->Vm);
        if (!NT_SUCCESS(status) && NT_SUCCESS(result))
            result = status;
    }
    if (NT_SUCCESS(result))
        Runtime->Published = FALSE;
    return result;
}

NTSTATUS
AgxkmdQueueMemoryRelease(PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    if (Runtime == NULL || Runtime->Published || Runtime->Global.Valid ||
        Runtime->Vm.Valid || Runtime->GrowthAllocationCount != 0 ||
        Runtime->BufferGrowth.prepared ||
        InterlockedCompareExchange(
            &Runtime->CompletionReferences, 0, 0) != 0 ||
        !ntasi_agx_queue_tpc_drained(&Runtime->Tpc))
        return STATUS_DEVICE_BUSY;
    RtlSecureZeroMemory(Runtime, sizeof(*Runtime));
    ExFreePoolWithTag(Runtime, AGXKMD_QUEUE_MEMORY_POOL_TAG);
    return STATUS_SUCCESS;
}
