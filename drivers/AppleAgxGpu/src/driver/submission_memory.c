/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Passive, unpublished owner for one submission's global and selected-VM
 * allocations. It binds exact DVA/CPU pairs to the host-validated memory
 * plan and attaches the queue's current/new BufferInner TPC generation.
 * Serialization and recoverable heap publication are separate transitions;
 * completion-ledger transfer and ring visibility remain later boundaries.
 */

#include "agxkmd.h"

#define AGXKMD_SUBMISSION_MEMORY_POOL_TAG 'MSGA'
#define AGXKMD_SUBMISSION_BINDING_POOL_TAG 'BSGA'
#define AGXKMD_SUBMISSION_MATERIALIZED_POOL_TAG 'ZSGA'
#define AGXKMD_SUBMISSION_SHADOW_RING_POOL_TAG 'RSGA'
#define AGXKMD_SUBMISSION_COMPLETION_POOL_TAG 'CSGA'
#define AGXKMD_SUBMISSION_GLOBAL_RECORD_POOL_TAG 'GSGA'
#define AGXKMD_SUBMISSION_VM_RECORD_POOL_TAG 'VSGA'

struct _AGXKMD_SUBMISSION_MEMORY_RUNTIME {
    struct ntasi_agx_submission_memory_plan Plan;
    AGXKMD_HEAP_PREPARED_TRANSACTION Global;
    AGXKMD_VM_HEAP_PREPARED_TRANSACTION Vm;
    AGXKMD_VM_HEAP_PREPARED_TRANSACTION TpcVm;
    struct ntasi_agx_submission_binding_set Bindings;
    PAGXKMD_QUEUE_MEMORY_RUNTIME QueueMemory;
    uint64_t SubmissionToken;
    uint64_t SceneMask;
    uint64_t RebindMask;
    uint32_t VmId;
    uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    struct ntasi_agx_submission_materialized *Materialized;
    struct ntasi_agx_submission_shadow_ring *ShadowRing;
    struct ntasi_agx_vm_heap_transaction_allocation DetachedTpc;
    BOOLEAN TpcPrepared;
    BOOLEAN TpcPublished;
    BOOLEAN DetachedTpcValid;
    BOOLEAN BackingPublished;
};

/* Compact pre-arm owner. The large memory plan, binding set, checkpoints,
 * token matrices, and CPU maps are no longer needed after serialization and
 * backing publication. Counts double as reverse-retirement cursors so a
 * passive cleanup error can be retried without losing a successful prefix. */
struct _AGXKMD_SUBMISSION_COMPLETION_RUNTIME {
    struct ntasi_agx_heap_transaction_allocation *Global;
    struct ntasi_agx_vm_heap_transaction_allocation *Vm;
    struct ntasi_agx_submission_materialized *Materialized;
    struct ntasi_agx_submission_shadow_ring *ShadowRing;
    struct ntasi_agx_submission_retirement Retirement;
    PAGXKMD_QUEUE_MEMORY_RUNTIME QueueMemory;
    uint32_t VmId;
    uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    struct ntasi_agx_operation_transaction FirmwareOperation;
    BOOLEAN RetirementFinished;
};

struct agxkmd_operation_platform_context {
    PAGXKMD_DEVICE_CONTEXT Dev;
    NTSTATUS LastStatus;
};

static NTSTATUS
AgxkmdSubmissionPendingCounter(
    PAGXKMD_DEVICE_CONTEXT Dev, volatile LONG **OutCounter)
{
    PAGXKMD_INITDATA_ALLOCATION globals;
    uint32_t *field = NULL;
    int rc;

    if (Dev == NULL || OutCounter == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutCounter = NULL;
    if (!Dev->InitdataGraphReady || !Dev->InitdataPublishedToFirmware ||
        Dev->InitdataAllocationCount <= NTASI_AGX_INITDATA_ALLOC_GLOBALS)
        return STATUS_INVALID_DEVICE_STATE;
    globals =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS];
    if (!globals->PrimaryMapped || globals->Backing.CpuAddress == NULL ||
        globals->Backing.Mdl == NULL ||
        globals->Backing.CacheType != MmCached ||
        globals->Backing.Size !=
            NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE)
        return STATUS_INVALID_DEVICE_STATE;
    rc = ntasi_agx_initdata_g14x_v13_5_pending_submissions(
        globals->Backing.CpuAddress,
        NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE, &field);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK || field == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    *OutCounter = (volatile LONG *)field;
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdSubmissionPendingUpdate(PAGXKMD_DEVICE_CONTEXT Dev, int32_t Delta)
{
    volatile LONG *counter;
    LONG current;
    LONG observed;
    NTSTATUS status;

    if (Delta != 1 && Delta != -1)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdSubmissionPendingCounter(Dev, &counter);
    if (!NT_SUCCESS(status))
        return status;
    if (Delta < 0)
        KeMemoryBarrier();
    current = *counter;
    for (;;) {
        if (current < 0 ||
            (Delta > 0 ? current == INT32_MAX : current == 0))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        observed = InterlockedCompareExchange(
            counter, current + Delta, current);
        if (observed == current)
            break;
        current = observed;
    }
    if (Delta > 0)
        KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static int
AgxkmdSubmissionOperationUpdatePending(void *Context, int32_t Delta)
{
    struct agxkmd_operation_platform_context *context = Context;

    if (context == NULL || context->Dev == NULL)
        return -1;
    context->LastStatus =
        AgxkmdSubmissionPendingUpdate(context->Dev, Delta);
    return NT_SUCCESS(context->LastStatus) ? 0 : -1;
}

static enum ntasi_agx_transport_send_result
AgxkmdSubmissionOperationSend(
    void *Context, uint8_t Endpoint, uint64_t Message)
{
    struct agxkmd_operation_platform_context *context = Context;

    if (context == NULL || context->Dev == NULL ||
        Endpoint != NTASI_AGX_EP_DOORBELL ||
        Message != ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW))
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    context->LastStatus =
        AgxkmdFirmwareKickSubmissionOperation(context->Dev);
    if (NT_SUCCESS(context->LastStatus))
        return NTASI_AGX_TRANSPORT_SEND_ACCEPTED;
    if (context->LastStatus == STATUS_IO_TIMEOUT)
        return NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT;
    return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
}

static NTSTATUS
AgxkmdSubmissionOperationStatus(int Rc, NTSTATUS PlatformStatus)
{
    switch (Rc) {
    case NTASI_AGX_TRANSPORT_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_TRANSPORT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_TRANSPORT_ERR_STATE:
    case NTASI_AGX_TRANSPORT_ERR_STALE:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_AGX_TRANSPORT_ERR_PLATFORM:
        return NT_SUCCESS(PlatformStatus) ? STATUS_IO_DEVICE_ERROR :
                                           PlatformStatus;
    case NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE:
    default:
        return NT_SUCCESS(PlatformStatus) ? STATUS_IO_DEVICE_ERROR :
                                           PlatformStatus;
    }
}

static NTSTATUS
AgxkmdSubmissionVmDispose(PAGXKMD_DEVICE_CONTEXT Dev,
                           PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Transaction)
{
    if (!Transaction->Valid)
        return STATUS_SUCCESS;
    if (Transaction->Transaction.state == NTASI_AGX_VM_HEAP_TX_OPEN)
        return AgxkmdVmHeapTransactionAbort(Dev, Transaction);
    if (Transaction->Transaction.state == NTASI_AGX_VM_HEAP_TX_PUBLISHED)
        return AgxkmdVmHeapTransactionRetire(Dev, Transaction);
    return STATUS_INVALID_DEVICE_STATE;
}

static NTSTATUS
AgxkmdSubmissionGlobalDispose(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Transaction)
{
    if (!Transaction->Valid)
        return STATUS_SUCCESS;
    if (Transaction->Transaction.state == NTASI_AGX_HEAP_TX_OPEN)
        return AgxkmdHeapTransactionAbort(Dev, Transaction);
    if (Transaction->Transaction.state == NTASI_AGX_HEAP_TX_PUBLISHED)
        return AgxkmdHeapTransactionRetire(Dev, Transaction);
    return STATUS_INVALID_DEVICE_STATE;
}

static BOOLEAN
AgxkmdSubmissionHasRender(
    const struct ntasi_agx_submission_memory_plan *Plan)
{
    for (uint32_t i = 0; i < Plan->command_count; i++)
        if (Plan->commands[i].tile_info.tpc_allocation_size != 0)
            return TRUE;
    return FALSE;
}

static uint32_t
AgxkmdSubmissionQueueTpcCount(
    const struct ntasi_agx_submission_memory_plan *Plan)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < Plan->vm_count; i++)
        if (Plan->vm[i].role == NTASI_AGX_MEMORY_TPC &&
            Plan->vm[i].lifetime == NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER)
            count++;
    return count;
}

static uint32_t
AgxkmdSubmissionVmLifetimeCount(
    const struct ntasi_agx_submission_memory_plan *Plan,
    enum ntasi_agx_submission_memory_lifetime Lifetime)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < Plan->vm_count; i++)
        if (Plan->vm[i].lifetime == Lifetime)
            count++;
    return count;
}

static VOID
AgxkmdSubmissionGlobalBindings(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_submission_binding *Bindings)
{
    for (uint32_t i = 0; i < Runtime->Plan.global_count; i++) {
        const struct ntasi_agx_submission_global_spec *spec =
            &Runtime->Plan.global[i];
        const struct ntasi_agx_heap_transaction_allocation *allocation =
            &Runtime->Global.Transaction.allocations[i];

        Bindings[i].dva = allocation->allocation.dva;
        Bindings[i].reserved_size = allocation->allocation.size;
        Bindings[i].size = allocation->allocation.real_size;
        Bindings[i].cpu_address =
            (uintptr_t)Runtime->Global.CpuAddress[i];
        Bindings[i].role = allocation->role;
        Bindings[i].command_index = spec->command_index;
        Bindings[i].memory_class = allocation->heap_class;
        Bindings[i].lifetime = NTASI_AGX_MEMORY_LIFETIME_SUBMISSION;
    }
}

static VOID
AgxkmdSubmissionVmBindings(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_submission_indexed_binding *Bindings)
{
    for (uint32_t i = 0;
         i < Runtime->Vm.Transaction.allocation_count; i++) {
        const struct ntasi_agx_vm_heap_transaction_allocation *allocation =
            &Runtime->Vm.Transaction.allocations[i];
        uint16_t planIndex = Runtime->Vm.PlanIndex[i];
        const struct ntasi_agx_submission_vm_spec *spec =
            &Runtime->Plan.vm[planIndex];

        Bindings[i].binding.dva = allocation->allocation.dva;
        Bindings[i].binding.reserved_size = allocation->allocation.size;
        Bindings[i].binding.size = allocation->allocation.real_size;
        Bindings[i].binding.cpu_address =
            (uintptr_t)Runtime->Vm.CpuAddress[i];
        Bindings[i].binding.role = allocation->role;
        Bindings[i].binding.command_index = spec->command_index;
        Bindings[i].binding.memory_class = spec->memory_class;
        Bindings[i].binding.lifetime = spec->lifetime;
        Bindings[i].plan_index = planIndex;
    }
}

static NTSTATUS
AgxkmdSubmissionBind(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    const struct ntasi_agx_vm_heap_transaction_allocation *TpcAllocation,
    PVOID TpcCpuAddress)
{
    struct ntasi_agx_submission_indexed_binding *vmBindings;
    struct ntasi_agx_submission_binding *globalBindings;
    struct ntasi_agx_submission_binding tpcBinding;
    const struct ntasi_agx_submission_binding *tpc = NULL;
    SIZE_T globalBytes;
    SIZE_T vmBytes;
    int rc;

    globalBytes = (SIZE_T)Runtime->Plan.global_count *
                  sizeof(*globalBindings);
    vmBytes = (SIZE_T)Runtime->Vm.Transaction.allocation_count *
              sizeof(*vmBindings);
    globalBindings = (struct ntasi_agx_submission_binding *)ExAllocatePool2(
        POOL_FLAG_PAGED, globalBytes, AGXKMD_SUBMISSION_BINDING_POOL_TAG);
    if (globalBindings == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    vmBindings = (struct ntasi_agx_submission_indexed_binding *)ExAllocatePool2(
        POOL_FLAG_PAGED, vmBytes, AGXKMD_SUBMISSION_BINDING_POOL_TAG);
    if (vmBindings == NULL) {
        ExFreePoolWithTag(
            globalBindings, AGXKMD_SUBMISSION_BINDING_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(globalBindings, globalBytes);
    RtlZeroMemory(vmBindings, vmBytes);
    RtlZeroMemory(&tpcBinding, sizeof(tpcBinding));
    AgxkmdSubmissionGlobalBindings(Runtime, globalBindings);
    AgxkmdSubmissionVmBindings(Runtime, vmBindings);
    if (TpcAllocation != NULL) {
        tpcBinding.dva = TpcAllocation->allocation.dva;
        tpcBinding.reserved_size = TpcAllocation->allocation.size;
        tpcBinding.size = TpcAllocation->allocation.real_size;
        tpcBinding.cpu_address = (uintptr_t)TpcCpuAddress;
        tpcBinding.role = TpcAllocation->role;
        tpcBinding.command_index = UINT16_MAX;
        tpcBinding.memory_class =
            NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW;
        tpcBinding.lifetime = NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER;
        tpc = &tpcBinding;
    }
    rc = ntasi_agx_submission_binding_set_build(
        &Runtime->Plan, globalBindings, Runtime->Plan.global_count,
        vmBindings, Runtime->Vm.Transaction.allocation_count, tpc,
        &Runtime->Bindings);
    RtlSecureZeroMemory(vmBindings, vmBytes);
    ExFreePoolWithTag(vmBindings, AGXKMD_SUBMISSION_BINDING_POOL_TAG);
    RtlSecureZeroMemory(globalBindings, globalBytes);
    ExFreePoolWithTag(globalBindings, AGXKMD_SUBMISSION_BINDING_POOL_TAG);
    if (rc != NTASI_AGX_SUBMISSION_BINDINGS_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdSubmissionMemoryPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME QueueMemory,
    uint32_t VmId,
    uint64_t SubmissionToken,
    const struct ntasi_agx_submit_plan *SubmitPlan,
    const struct ntasi_agx_submission_memory_options *Options,
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME *OutRuntime)
{
    struct ntasi_agx_vm_heap_transaction_allocation tpcAllocation;
    const struct ntasi_agx_vm_heap_transaction_allocation *newTpc = NULL;
    struct ntasi_agx_submission_memory_options options;
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME runtime;
    PVOID tpcCpuAddress = NULL;
    uint32_t requiredBlocks = 0;
    uint32_t firstRender = UINT32_MAX;
    uint32_t tpcCount = 0;
    BOOLEAN tvbGrew = FALSE;
    BOOLEAN hasRender = FALSE;
    uint32_t failureStage = AGXKMD_DIAG_PREPARE_PLAN_INITIAL;
    uint32_t initialGlobalCount = 0;
    uint32_t initialVmCount = 0;
    NTSTATUS status;

    if (Dev == NULL || QueueMemory == NULL || SubmitPlan == NULL ||
        Options == NULL || OutRuntime == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS || SubmissionToken == 0 ||
        Options->existing_tpc_size != 0 ||
        SubmitPlan->hardware_command_count == 0 ||
        SubmitPlan->hardware_command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
        return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&Dev->DiagPrepareEntries);
    *OutRuntime = NULL;
    runtime = (PAGXKMD_SUBMISSION_MEMORY_RUNTIME)ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(*runtime),
        AGXKMD_SUBMISSION_MEMORY_POOL_TAG);
    if (runtime == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(runtime, sizeof(*runtime));
    /* A compute command has no render Scene.  Zero is a valid Scene slot, so
     * initialize every command to the materializer's explicit no-Scene
     * sentinel before assigning real slots to render commands below. */
    for (uint32_t i = 0; i < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; i++)
        runtime->SceneSlot[i] = UINT32_MAX;
    runtime->QueueMemory = QueueMemory;
    runtime->SubmissionToken = SubmissionToken;
    runtime->VmId = VmId;
    options = *Options;
    options.existing_tpc_size =
        AgxkmdQueueMemoryTpcCurrentSize(QueueMemory);
    if (ntasi_agx_submission_memory_plan_build(
            SubmitPlan, &options, &runtime->Plan) !=
        NTASI_AGX_SUBMISSION_MEMORY_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto fail;
    }
    initialGlobalCount = runtime->Plan.global_count;
    initialVmCount = runtime->Plan.vm_count;
    for (uint32_t i = 0; i < runtime->Plan.command_count; i++) {
        if (SubmitPlan->commands[i].cmd_type != NTASI_KMD_UAPI_CMD_RENDER)
            continue;
        if (firstRender == UINT32_MAX)
            firstRender = i;
        if (runtime->Plan.commands[i].tile_info.min_tvb_blocks >
            requiredBlocks)
            requiredBlocks =
                runtime->Plan.commands[i].tile_info.min_tvb_blocks;
    }
    if (requiredBlocks != 0) {
        failureStage = AGXKMD_DIAG_PREPARE_TVB_GROW;
        status = AgxkmdQueueMemoryEnsureTvb(
            Dev, QueueMemory, requiredBlocks, &tvbGrew);
        if (!NT_SUCCESS(status))
            goto fail;
        if (tvbGrew)
            options.init_buffer_mask |= UINT64_C(1) << firstRender;
    }
    for (uint32_t i = 0; i < SubmitPlan->hardware_command_count; i++) {
        uint64_t bit = UINT64_C(1) << i;
        BOOLEAN rebind;

        if (SubmitPlan->commands[i].cmd_type != NTASI_KMD_UAPI_CMD_RENDER)
            continue;
        failureStage = AGXKMD_DIAG_PREPARE_SCENE_BEGIN;
        status = AgxkmdQueueMemorySceneBegin(
            Dev, QueueMemory, &runtime->SceneSlot[i], &rebind);
        if (!NT_SUCCESS(status))
            goto fail;
        runtime->SceneMask |= bit;
        if (rebind) {
            runtime->RebindMask |= bit;
            options.init_buffer_mask |= bit;
        }
    }
#if AGXKMD_DEBUG_SUPPRESS_INIT_BUFFER
    /* A/B: suppress the InitBuffer so the reservation (also suppressed) and
     * the emit agree. See AGXKMD_DEBUG_SUPPRESS_INIT_BUFFER. */
    options.init_buffer_mask = 0;
#endif
    /*
     * Reconcile against the caller's prediction. The reservation was already
     * sized from it, so a disagreement here means the ring window is the wrong
     * size and the submission MUST NOT proceed -- materialize would refuse it
     * with a bare ERR_RESERVATION anyway, and silently overriding the mask
     * would corrupt end_wptr. Refuse loudly and namefully instead.
     */
    if (Options != NULL && Options->init_buffer_prediction_valid != 0 &&
        firstRender != UINT32_MAX) {
        uint64_t predictedMask =
            Options->init_buffer_predicted != 0 ?
                (UINT64_C(1) << firstRender) : 0;

        if (options.init_buffer_mask != predictedMask) {
            failureStage = AGXKMD_DIAG_PREPARE_INIT_PREDICTION;
            status = STATUS_INVALID_DEVICE_STATE;
            goto fail;
        }
    }
    failureStage = AGXKMD_DIAG_PREPARE_PLAN_FINAL;
    if (ntasi_agx_submission_memory_plan_build(
            SubmitPlan, &options, &runtime->Plan) !=
        NTASI_AGX_SUBMISSION_MEMORY_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto fail;
    }
    hasRender = AgxkmdSubmissionHasRender(&runtime->Plan);
    tpcCount = AgxkmdSubmissionQueueTpcCount(&runtime->Plan);
    failureStage = AGXKMD_DIAG_PREPARE_TOPOLOGY;
    if (tpcCount > 1 || (!hasRender && tpcCount != 0)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    for (uint32_t i = 0; i < runtime->Plan.command_count; i++) {
        BOOLEAN plannedRender =
            runtime->Plan.commands[i].tile_info.tpc_allocation_size != 0;
        BOOLEAN ownsScene =
            (runtime->SceneMask & (UINT64_C(1) << i)) != 0;

        if (plannedRender != ownsScene) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
    }
    failureStage = AGXKMD_DIAG_PREPARE_GLOBAL_HEAP;
    status = AgxkmdSubmissionGlobalPrepare(
        Dev, &runtime->Plan, &runtime->Global);
    if (!NT_SUCCESS(status))
        goto fail;
    failureStage = AGXKMD_DIAG_PREPARE_VM_HEAP;
    status = AgxkmdVmHeapTransactionPrepare(
        Dev, VmId, &runtime->Plan,
        NTASI_AGX_MEMORY_LIFETIME_SUBMISSION, &runtime->Vm);
    if (!NT_SUCCESS(status))
        goto fail;
    RtlZeroMemory(&tpcAllocation, sizeof(tpcAllocation));
    if (tpcCount == 1) {
        failureStage = AGXKMD_DIAG_PREPARE_TPC_VM_HEAP;
        status = AgxkmdVmHeapTransactionPrepare(
            Dev, VmId, &runtime->Plan,
            NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER, &runtime->TpcVm);
        if (!NT_SUCCESS(status))
            goto fail;
        if (runtime->TpcVm.Transaction.allocation_count != 1 ||
            runtime->TpcVm.PlanIndex[0] >= runtime->Plan.vm_count ||
            runtime->Plan.vm[runtime->TpcVm.PlanIndex[0]].role !=
                NTASI_AGX_MEMORY_TPC) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        newTpc = &runtime->TpcVm.Transaction.allocations[0];
    }
    if (hasRender) {
        failureStage = AGXKMD_DIAG_PREPARE_TPC_QUEUE;
        status = AgxkmdQueueMemoryTpcPrepare(
            QueueMemory, SubmissionToken, runtime->Plan.final_tpc_size,
            newTpc, &tpcAllocation);
        if (!NT_SUCCESS(status))
            goto fail;
        runtime->TpcPrepared = TRUE;
        if (newTpc != NULL) {
            tpcCpuAddress = runtime->TpcVm.CpuAddress[0];
            /* A FRESH TPC generation. Asahi zero-fills it at allocation
             * (buffer.rs:593, array_empty_tagged) and only then retains it
             * across scenes; the KMD's heap recycles blocks, so without this
             * the first pass reads garbage tail pointers. Retained
             * generations (newTpc == NULL) keep their contents. */
            if (tpcCpuAddress != NULL)
                RtlZeroMemory(tpcCpuAddress,
                              (SIZE_T)newTpc->allocation.real_size);
        } else {
            failureStage = AGXKMD_DIAG_PREPARE_TPC_RESOLVE;
            status = AgxkmdVmHeapAllocationResolve(
                Dev, VmId, &tpcAllocation, &tpcCpuAddress);
            if (!NT_SUCCESS(status))
                goto fail;
        }
    }
    failureStage = AGXKMD_DIAG_PREPARE_BINDINGS;
    status = AgxkmdSubmissionBind(
        runtime, hasRender ? &tpcAllocation : NULL, tpcCpuAddress);
    if (!NT_SUCCESS(status))
        goto fail;
    *OutRuntime = runtime;
    return STATUS_SUCCESS;

fail:
    /* Publish the record before its cumulative witness.  It is deliberately
     * sticky: the successful copy command that follows a failed render must
     * not erase the render failure. */
    Dev->DiagLastPrepareFailure.Stage = failureStage;
    Dev->DiagLastPrepareFailure.Status = status;
    Dev->DiagLastPrepareFailure.HwCommandCount =
        SubmitPlan->hardware_command_count;
    Dev->DiagLastPrepareFailure.FirstCmdType =
        SubmitPlan->hardware_command_count != 0 ?
            SubmitPlan->commands[0].cmd_type : UINT32_MAX;
    Dev->DiagLastPrepareFailure.InitialGlobalCount = initialGlobalCount;
    Dev->DiagLastPrepareFailure.InitialVmCount = initialVmCount;
    Dev->DiagLastPrepareFailure.FinalGlobalCount = runtime->Plan.global_count;
    Dev->DiagLastPrepareFailure.FinalVmCount = runtime->Plan.vm_count;
    Dev->DiagLastPrepareFailure.RequiredTvbBlocks = requiredBlocks;
    Dev->DiagLastPrepareFailure.TpcCount = tpcCount;
    Dev->DiagLastPrepareFailure.HasRender = hasRender ? 1u : 0u;
    Dev->DiagLastPrepareFailure.SceneMask = runtime->SceneMask;
    Dev->DiagLastPrepareFailure.FinalTpcSize = runtime->Plan.final_tpc_size;
    KeMemoryBarrier();
    InterlockedIncrement(&Dev->DiagPrepareFailures);
    {
        NTSTATUS cleanupStatus = AgxkmdSubmissionMemoryAbort(Dev, runtime);

        if (NT_SUCCESS(cleanupStatus))
            cleanupStatus = AgxkmdSubmissionMemoryRelease(runtime);
        if (!NT_SUCCESS(cleanupStatus)) {
            *OutRuntime = runtime;
            return cleanupStatus;
        }
    }
    return status;
}

NTSTATUS
AgxkmdSubmissionMemoryMaterialize(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME EventMemory,
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    const struct ntasi_agx_submit_plan *SubmitPlan,
    const struct ntasi_agx_queue_reservation *Reservation,
    const struct ntasi_agx_submission_user_timestamps *UserTimestamps)
{
    struct ntasi_agx_submission_queue_resources resources;
    struct ntasi_agx_submission_materialized *materialized;
    struct ntasi_agx_submission_shadow_ring *shadowRing = NULL;
    uint64_t counterBase;
    uint32_t counterCount = 0;
    NTSTATUS status;
    int rc;
    /* Set once this submission is known to carry a render command, so the
     * render's own materialize/ring-compose returns can be recorded. The
     * compute copy that trails every render overwrites the DiagLastSubmit
     * equivalents before any probe can read them. */
    BOOLEAN renderCommandSeen = FALSE;

    /* Counted on entry, before argument validation, so a materialize that is
     * reached and then rejected is distinguishable from one never reached. */
    if (Dev != NULL)
        InterlockedIncrement(&Dev->DiagMaterializeEntries);

    if (Dev == NULL || EventMemory == NULL || Runtime == NULL ||
        SubmitPlan == NULL || Reservation == NULL || UserTimestamps == NULL ||
        Runtime->Materialized != NULL || Runtime->ShadowRing != NULL ||
        Runtime->BackingPublished ||
        Reservation->token == 0 ||
        Reservation->token != Runtime->SubmissionToken ||
        SubmitPlan->hardware_command_count != Runtime->Plan.command_count)
        return STATUS_INVALID_PARAMETER;
    for (uint32_t i = 0; i < SubmitPlan->hardware_command_count; i++) {
        if (SubmitPlan->commands[i].cmd_type == NTASI_KMD_UAPI_CMD_RENDER)
            counterCount += 2;
        else if (SubmitPlan->commands[i].cmd_type ==
                 NTASI_KMD_UAPI_CMD_COMPUTE)
            counterCount++;
        else
            return STATUS_INVALID_PARAMETER;
    }
    materialized =
        (struct ntasi_agx_submission_materialized *)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(*materialized),
            AGXKMD_SUBMISSION_MATERIALIZED_POOL_TAG);
    if (materialized == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(materialized, sizeof(*materialized));
    status = AgxkmdQueueMemorySubmissionResources(
        Dev, Runtime->QueueMemory, &resources);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdEventMemoryConfig(EventMemory, &resources.events);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdQueueMemoryCounterReserve(
        Runtime->QueueMemory, counterCount, &counterBase);
    if (!NT_SUCCESS(status))
        goto fail;
    resources.counter_base = counterBase;

    /*
     * Snapshot what is about to be handed to the firmware. This is the exact
     * `resources` the materializer consumes and the exact plan it consumes
     * them with, captured at the one point where both are final -- not
     * reconstructed afterwards from inputs, which is how the submit path came
     * to be believed correct on the strength of cmdbuf_size alone.
     *
     * Read-only bookkeeping: nothing below consults it.
     */
    {
        Dev->DiagLastSubmit.QueueId = resources.queue_id;
        /* QueueVmId is deliberately NOT captured here. resources.vm_slot is
         * derived from the same queue-memory runtime, so comparing the two
         * would be tautological. The reader resolves the queue's VM from the
         * portable object table instead -- an independent record written at
         * QUEUE_CREATE from the uapi -- so the comparison can actually fail. */
        Dev->DiagLastSubmit.VmSlot = resources.vm_slot;
        Dev->DiagLastSubmit.UscExecBase = resources.usc_exec_base;
        Dev->DiagLastSubmit.HardwareCommandCount =
            SubmitPlan->hardware_command_count;
        for (uint32_t i = 0; i < 3u; i++) {
            Dev->DiagLastSubmit.CommandCount[i] = SubmitPlan->command_count[i];
            Dev->DiagLastSubmit.EventCount[i] = SubmitPlan->event_count[i];
        }
        Dev->DiagLastSubmit.HasCompute = FALSE;
        Dev->DiagLastSubmit.ComputeFlags = 0;
        Dev->DiagLastSubmit.CdmCtrlStreamBase = 0;
        Dev->DiagLastSubmit.CdmCtrlStreamEnd = 0;
        Dev->DiagLastSubmit.SamplerHeap = 0;
        Dev->DiagLastSubmit.HelperData = 0;
        Dev->DiagLastSubmit.HelperBinary = 0;
        Dev->DiagLastSubmit.HelperCfg = 0;
        for (uint32_t i = 0; i < SubmitPlan->hardware_command_count; i++) {
            const struct ntasi_agx_submit_hw_command *cmd =
                &SubmitPlan->commands[i];
            if (cmd->cmd_type != NTASI_KMD_UAPI_CMD_COMPUTE)
                continue;
            Dev->DiagLastSubmit.HasCompute = TRUE;
            Dev->DiagLastSubmit.ComputeFlags = cmd->payload.compute.flags;
            Dev->DiagLastSubmit.CdmCtrlStreamBase =
                cmd->payload.compute.cdm_ctrl_stream_base;
            Dev->DiagLastSubmit.CdmCtrlStreamEnd =
                cmd->payload.compute.cdm_ctrl_stream_end;
            Dev->DiagLastSubmit.SamplerHeap = cmd->payload.compute.sampler_heap;
            Dev->DiagLastSubmit.HelperData = cmd->payload.compute.helper.data;
            Dev->DiagLastSubmit.HelperBinary =
                cmd->payload.compute.helper.binary;
            Dev->DiagLastSubmit.HelperCfg = cmd->payload.compute.helper.cfg;
            break; /* first compute command is the one under investigation */
        }
        /* v5: the reservation facts the post-run pipeline probes read
         * against. EventSlot is the GLOBAL event slot the armed pipe
         * signals; NotificationCount is what the publication stage will
         * add to the notifier threshold for this submission. */
        Dev->DiagLastSubmit.PipeMask = Reservation->pipe_mask;
        Dev->DiagLastSubmit.NotificationCount = SubmitPlan->notification_count;
        for (uint32_t i = 0; i < 3u; i++) {
            BOOLEAN armed = (Reservation->pipe_mask & (1u << i)) != 0;

            Dev->DiagLastSubmit.EventSlot[i] =
                armed ? (uint32_t)Reservation->event_slot[i] : UINT32_MAX;
            Dev->DiagLastSubmit.StartStamp[i] =
                armed ? Reservation->start_stamp[i] : 0;
            Dev->DiagLastSubmit.TargetStamp[i] =
                armed ? Reservation->target_stamp[i] : 0;
        }
        /* v7: the validate_topology() operands, captured here because this is
         * the one point where `resources`, the reservation and the plan are
         * all final. Recorded BEFORE the call so a refusal is explained even
         * though the call itself returns only a single collapsed code. */
        Dev->DiagLastSubmit.MaterializeVmSlot = resources.vm_slot;
        Dev->DiagLastSubmit.MaterializeTvbBlockCount = resources.tvb_block_count;
        Dev->DiagLastSubmit.MaterializeNotifierDva = resources.notifier_dva;
        Dev->DiagLastSubmit.MaterializeUscExecBase = resources.usc_exec_base;
        Dev->DiagLastSubmit.MaterializeCounterBase = resources.counter_base;
        Dev->DiagLastSubmit.MaterializePlanPipeMask = 0;
        for (uint32_t i = 0; i < 3u; i++) {
            Dev->DiagLastSubmit.MaterializeQueueInfoDva[i] =
                resources.queue_info_dva[i];
            Dev->DiagLastSubmit.MaterializeStatsDva[i] = resources.stats_dva[i];
            Dev->DiagLastSubmit.MaterializePlanCommandCount[i] =
                SubmitPlan->command_count[i];
            Dev->DiagLastSubmit.MaterializeResCommandCount[i] =
                Reservation->command_count[i];
            Dev->DiagLastSubmit.MaterializePlanEventCount[i] =
                SubmitPlan->event_count[i];
            Dev->DiagLastSubmit.MaterializeResEventCount[i] =
                Reservation->event_count[i];
            Dev->DiagLastSubmit.MaterializeResEventSlot[i] =
                (uint32_t)Reservation->event_slot[i];
            if (SubmitPlan->command_count[i] != 0)
                Dev->DiagLastSubmit.MaterializePlanPipeMask |= (1u << i);
        }
        Dev->DiagLastSubmit.MaterializeResPipeMask = Reservation->pipe_mask;
        Dev->DiagLastSubmit.MaterializeMemoryCommandCount =
            Runtime->Plan.command_count;
        Dev->DiagLastSubmit.MaterializeBindingsCommandCount =
            Runtime->Bindings.command_count;
        Dev->DiagLastSubmit.MaterializeHwCommandCount =
            SubmitPlan->hardware_command_count;
        /* Published last: a reader that sees a new generation sees a complete
         * record, never a half-written one. */
        Dev->DiagLastSubmit.Generation++;
    }

    /* v13 (0.13.0.15): sticky most-recent RENDER submit. Honeykrisp follows a
     * render ioctl with a compute-copy ioctl that overwrites DiagLastSubmit,
     * so capture the render payload + reservation separately. Only the first
     * RENDER command in the plan is recorded (the one under investigation). */
    {
        const struct ntasi_agx_submit_hw_command *renderCmd = NULL;
        for (uint32_t i = 0; i < SubmitPlan->hardware_command_count; i++) {
            if (SubmitPlan->commands[i].cmd_type ==
                NTASI_KMD_UAPI_CMD_RENDER) {
                renderCmd = &SubmitPlan->commands[i];
                break;
            }
        }
        if (renderCmd != NULL) {
            const struct ntasi_kmd_uapi_cmd_render *r =
                &renderCmd->payload.render;

            renderCommandSeen = TRUE;
            (VOID)InterlockedIncrement(&Dev->DiagRenderSubmitCount);
            Dev->DiagLastRender.PipeMask = Reservation->pipe_mask;
            for (uint32_t i = 0; i < 3u; i++) {
                BOOLEAN armed = (Reservation->pipe_mask & (1u << i)) != 0;
                Dev->DiagLastRender.EventSlot[i] =
                    armed ? (uint32_t)Reservation->event_slot[i] : UINT32_MAX;
                Dev->DiagLastRender.StartStamp[i] =
                    armed ? Reservation->start_stamp[i] : 0;
                Dev->DiagLastRender.TargetStamp[i] =
                    armed ? Reservation->target_stamp[i] : 0;
            }
            Dev->DiagLastRender.VdmCtrlStreamBase = r->vdm_ctrl_stream_base;
            Dev->DiagLastRender.VertexHelperBinary = r->vertex_helper.binary;
            Dev->DiagLastRender.VertexHelperCfg = r->vertex_helper.cfg;
            Dev->DiagLastRender.VertexHelperData = r->vertex_helper.data;
            Dev->DiagLastRender.FragmentHelperBinary = r->fragment_helper.binary;
            Dev->DiagLastRender.FragmentHelperCfg = r->fragment_helper.cfg;
            Dev->DiagLastRender.FragmentHelperData = r->fragment_helper.data;
            Dev->DiagLastRender.BgUsc = r->bg.usc;
            Dev->DiagLastRender.BgRsrcSpec = r->bg.rsrc_spec;
            Dev->DiagLastRender.EotUsc = r->eot.usc;
            Dev->DiagLastRender.EotRsrcSpec = r->eot.rsrc_spec;
            Dev->DiagLastRender.PartialBgUsc = r->partial_bg.usc;
            Dev->DiagLastRender.PartialBgRsrcSpec = r->partial_bg.rsrc_spec;
            Dev->DiagLastRender.PartialEotUsc = r->partial_eot.usc;
            Dev->DiagLastRender.PartialEotRsrcSpec = r->partial_eot.rsrc_spec;
            Dev->DiagLastRender.DepthBase = r->depth.base;
            Dev->DiagLastRender.DepthStride = r->depth.stride;
            Dev->DiagLastRender.StencilBase = r->stencil.base;
            Dev->DiagLastRender.StencilStride = r->stencil.stride;
            Dev->DiagLastRender.ZlsCtrl = r->zls_ctrl;
            Dev->DiagLastRender.IspZlsPixels = r->isp_zls_pixels;
            Dev->DiagLastRender.WidthPx = r->width_px;
            Dev->DiagLastRender.HeightPx = r->height_px;
            Dev->DiagLastRender.Layers = r->layers;
            Dev->DiagLastRender.Samples = r->samples;
            Dev->DiagLastRender.SampleSizeB = r->sample_size_B;
            Dev->DiagLastRender.UscExecBase = resources.usc_exec_base;
            Dev->DiagLastRender.TvbBlockCount = resources.tvb_block_count;
            /* The RENDER's own queue. DiagLastSubmit.QueueId is clobbered by
             * the compute copy Honeykrisp issues right after every render, and
             * that copy runs on a DIFFERENT queue -- so keying the fault-time
             * queue sample off DiagLastSubmit sampled the compute queue and
             * reported the render's TA/3D rings as empty while the vertex had
             * demonstrably executed. Record it here so the fault sample can ask
             * about the queue that actually faulted. */
            Dev->DiagLastRender.QueueId = resources.queue_id;
            Dev->DiagLastRender.Pad = 0;
            /* v25: the vertex-only buffers the TA writes into. The VDM stream
             * is proven mapped and well-formed, so the next candidate for a
             * TA that starts and immediately hangs is one of these resolving
             * to nothing. Recorded by role from the binding set the submit is
             * about to materialize from; the query translates them in the
             * render VM. Zero means the role was not bound at all, which is
             * itself the answer. */
            for (uint32_t b = 0; b < 8u; b++)
                Dev->DiagLastRender.TvbDva[b] = 0;
            for (uint32_t b = 0; b < Runtime->Bindings.vm_count; b++) {
                const struct ntasi_agx_submission_binding *bind =
                    &Runtime->Bindings.vm[b].binding;
                uint32_t idx;

                switch (bind->role) {
                case NTASI_AGX_MEMORY_SCENE:          idx = 0; break;
                case NTASI_AGX_MEMORY_TVB_TILEMAP:    idx = 1; break;
                case NTASI_AGX_MEMORY_TVB_HEAPMETA:   idx = 2; break;
                case NTASI_AGX_MEMORY_RENDER_PREEMPT: idx = 3; break;
                case NTASI_AGX_MEMORY_AUX_FB:         idx = 4; break;
                /* Live whenever clustering is effective, which on this
                 * 2-cluster T6020 it is. The TA writes per-cluster tilemaps
                 * into these; unmapped would hang it exactly as observed. */
                case NTASI_AGX_MEMORY_CLUSTER_TILEMAPS: idx = 6; break;
                case NTASI_AGX_MEMORY_CLUSTER_META:     idx = 7; break;
                default: continue;
                }
                if (Dev->DiagLastRender.TvbDva[idx] == 0)
                    Dev->DiagLastRender.TvbDva[idx] = bind->dva;
            }
            if (Runtime->Bindings.has_tpc)
                Dev->DiagLastRender.TvbDva[5] = Runtime->Bindings.tpc.dva;
            /* Effective vertex clustering: with a 2-cluster part and
             * NO_VERTEX_CLUSTERING from Mesa this reads 0 while
             * live_num_clusters_total reads 2, which is the combination the
             * TA stall has never been tested against. */
            Dev->DiagLastRender.Clustering =
                Runtime->Plan.commands[0].tile_info.clustering ? 1u : 0u;
            Dev->DiagLastRender.ClusterPad = 0;
            Dev->DiagLastRender.TileInfo =
                Runtime->Plan.commands[0].tile_info;
            Dev->DiagLastRender.UtileW = r->utile_width_px;
            Dev->DiagLastRender.UtileH = r->utile_height_px;
            Dev->DiagLastRender.TileInfoValid = 1u;
#if AGXKMD_DEBUG_NULL_VDM
            /* Resolve the stream VA to its BO in the queue VM and stamp a
             * STREAM_TERMINATE over its first word. Same-process context
             * (this IS the submit ioctl), so the user VA is directly
             * writable under the BO lock. */
            if (r->vdm_ctrl_stream_base != 0) {
                struct agxkmd_binding *nvSnap;
                uint32_t nvCount = 0;

                nvSnap = (struct agxkmd_binding *)ExAllocatePool2(
                    POOL_FLAG_PAGED,
                    (SIZE_T)AGXKMD_MAX_BINDINGS * sizeof(*nvSnap),
                    AGXKMD_SUBMISSION_MEMORY_POOL_TAG);
                if (nvSnap != NULL) {
                    if (AgxkmdObjBindingSnapshotVm(
                            Dev, Runtime->VmId, nvSnap,
                            AGXKMD_MAX_BINDINGS, &nvCount) == AGXKMD_OK) {
                        for (uint32_t b = 0; b < nvCount; b++) {
                            uint64_t within;
                            uint32_t terminate = 0xc0000000u;

                            if (r->vdm_ctrl_stream_base < nvSnap[b].addr ||
                                r->vdm_ctrl_stream_base >=
                                    nvSnap[b].addr + nvSnap[b].range)
                                continue;
                            within = r->vdm_ctrl_stream_base -
                                     nvSnap[b].addr;
                            if ((nvSnap[b].flags &
                                 NTASI_KMD_UAPI_BIND_SINGLE_PAGE) != 0)
                                within &= NTASI_AGX_UAT_PAGE_SIZE - 1u;
                            (VOID)AgxkmdDiagWriteBoUserMapping(
                                Dev, nvSnap[b].bo_handle,
                                nvSnap[b].offset + within, &terminate,
                                sizeof(terminate));
                            break;
                        }
                    }
                    ExFreePool(nvSnap);
                }
            }
#endif
            /* Published last as a fence. */
            Dev->DiagLastRender.Generation =
                (uint32_t)InterlockedCompareExchange(
                    &Dev->DiagRenderSubmitCount, 0, 0);
        } else {
            (VOID)InterlockedIncrement(&Dev->DiagComputeSubmitCount);
        }
    }

    {
        struct ntasi_agx_submission_materialize_diag mdiag;

        RtlZeroMemory(&mdiag, sizeof(mdiag));
        rc = ntasi_agx_submission_materialize_ex(
            SubmitPlan, &Runtime->Plan, &Runtime->Bindings, Reservation,
            &resources, UserTimestamps, Runtime->SceneSlot, materialized,
            &mdiag);
        /* ERR_RESERVATION is returned from four different comparisons; only
         * the site names which one, and only these operands say by how much. */
        if (renderCommandSeen) {
            InterlockedExchange(&Dev->DiagRenderMaterializeSite,
                                 (LONG)mdiag.site);
            InterlockedExchange(&Dev->DiagRenderMaterializePipe,
                                 (LONG)mdiag.pipe);
            InterlockedExchange(&Dev->DiagRenderMaterializeExpected,
                                 (LONG)mdiag.expected);
            InterlockedExchange(&Dev->DiagRenderMaterializeActual,
                                 (LONG)mdiag.actual);
        }
    }
    /* The RENDER's own materialize rc. DiagLastSubmit.MaterializeRc is
     * overwritten by the compute copy Honeykrisp issues right after every
     * render, so the render's own return -- the value that names why its
     * submit dies with STATUS_DEVICE_CONFIGURATION_ERROR before it ever
     * reaches publication -- is otherwise unreadable. Recorded whenever this
     * submission carried a render command. */
    if (renderCommandSeen) {
        InterlockedExchange(&Dev->DiagRenderMaterializeRc, (LONG)rc);
        InterlockedExchange(&Dev->DiagRenderMaterializeSampled, 1);
    }
    /* The core's own return, before it is collapsed into one NTSTATUS. Sampled
     * flag is set here so 0 can only mean "materialize returned OK", never
     * "never called". */
    Dev->DiagLastSubmit.MaterializeRc = rc;
    Dev->DiagLastSubmit.MaterializeRcSampled = 1u;
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    shadowRing =
        (struct ntasi_agx_submission_shadow_ring *)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(*shadowRing),
            AGXKMD_SUBMISSION_SHADOW_RING_POOL_TAG);
    if (shadowRing == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(shadowRing, sizeof(*shadowRing));
    rc = ntasi_agx_submission_shadow_ring_compose(
        Reservation, materialized, NTASI_AGX_G14X_WQ_ENTRY_COUNT,
        shadowRing);
    if (renderCommandSeen)
        InterlockedExchange(&Dev->DiagRenderRingComposeRc, (LONG)rc);
    if (rc != NTASI_AGX_SUBMISSION_RING_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    Runtime->Materialized = materialized;
    Runtime->ShadowRing = shadowRing;
    return STATUS_SUCCESS;

fail:
    if (shadowRing != NULL) {
        RtlSecureZeroMemory(shadowRing, sizeof(*shadowRing));
        ExFreePoolWithTag(shadowRing,
                          AGXKMD_SUBMISSION_SHADOW_RING_POOL_TAG);
    }
    RtlSecureZeroMemory(materialized, sizeof(*materialized));
    ExFreePoolWithTag(materialized,
                      AGXKMD_SUBMISSION_MATERIALIZED_POOL_TAG);
    return status;
}

NTSTATUS
AgxkmdSubmissionMemoryPublishBacking(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime)
{
    NTSTATUS status;

    /*
     * This guard is a twelve-term conjunction that collapses to one
     * STATUS_INVALID_PARAMETER, and renders only began reaching it once the
     * reservation stopped miscounting the InitBuffer entry -- so none of these
     * terms had ever been exercised by a render. Record which ones are unhappy
     * before returning, or the refusal is unnameable. One bit per term, in
     * source order; a render records it even on success (mask 0) so "guard
     * passed" is distinguishable from "never evaluated".
     */
    if (Dev != NULL && Runtime != NULL) {
        uint32_t guard = 0;

        if (Runtime->Materialized == NULL)          guard |= 1u << 0;
        if (Runtime->ShadowRing == NULL)            guard |= 1u << 1;
        if (Runtime->BackingPublished)              guard |= 1u << 2;
        if (Runtime->TpcPublished)                  guard |= 1u << 3;
        if (Runtime->DetachedTpcValid)              guard |= 1u << 4;
        if (!Runtime->Global.Valid)                 guard |= 1u << 5;
        if (!Runtime->Vm.Valid)                     guard |= 1u << 6;
        if (Runtime->Global.Valid &&
            Runtime->Global.Transaction.state != NTASI_AGX_HEAP_TX_OPEN)
                                                    guard |= 1u << 7;
        if (Runtime->Vm.Valid &&
            Runtime->Vm.Transaction.state != NTASI_AGX_VM_HEAP_TX_OPEN)
                                                    guard |= 1u << 8;
        if (AgxkmdSubmissionHasRender(&Runtime->Plan) ?
                !Runtime->TpcPrepared : Runtime->TpcPrepared)
                                                    guard |= 1u << 9;
        if (Runtime->TpcVm.Valid &&
            Runtime->TpcVm.Transaction.state != NTASI_AGX_VM_HEAP_TX_OPEN)
                                                    guard |= 1u << 10;
        if (Runtime->TpcVm.Valid && !Runtime->TpcPrepared)
                                                    guard |= 1u << 11;
        if (AgxkmdSubmissionHasRender(&Runtime->Plan)) {
            InterlockedExchange(&Dev->DiagRenderPublishGuard, (LONG)guard);
            InterlockedExchange(&Dev->DiagRenderPublishGuardSampled, 1);
        }
    }
    if (Dev == NULL || Runtime == NULL || Runtime->Materialized == NULL ||
        Runtime->ShadowRing == NULL ||
        Runtime->BackingPublished || Runtime->TpcPublished ||
        Runtime->DetachedTpcValid || !Runtime->Global.Valid ||
        !Runtime->Vm.Valid ||
        Runtime->Global.Transaction.state != NTASI_AGX_HEAP_TX_OPEN ||
        Runtime->Vm.Transaction.state != NTASI_AGX_VM_HEAP_TX_OPEN ||
        (AgxkmdSubmissionHasRender(&Runtime->Plan) ?
             !Runtime->TpcPrepared : Runtime->TpcPrepared) ||
        (Runtime->TpcVm.Valid &&
         Runtime->TpcVm.Transaction.state != NTASI_AGX_VM_HEAP_TX_OPEN) ||
        (Runtime->TpcVm.Valid && !Runtime->TpcPrepared))
        return STATUS_INVALID_PARAMETER;

    if (AgxkmdSubmissionHasRender(&Runtime->Plan))
        InterlockedExchange(&Dev->DiagRenderPublishStep, 1);
    status = AgxkmdVmHeapTransactionPublish(Dev, &Runtime->Vm);
    if (!NT_SUCCESS(status))
        goto fail;
    if (AgxkmdSubmissionHasRender(&Runtime->Plan))
        InterlockedExchange(&Dev->DiagRenderPublishStep, 2);
    if (Runtime->TpcVm.Valid) {
        status = AgxkmdVmHeapTransactionPublish(Dev, &Runtime->TpcVm);
        if (!NT_SUCCESS(status))
            goto fail;
        if (AgxkmdSubmissionHasRender(&Runtime->Plan))
        InterlockedExchange(&Dev->DiagRenderPublishStep, 3);
        /* The TPC transaction is plan-prepared, so it carries the CORE
         * lifetime domain (QUEUE_BUFFER), not the driver-local one. */
        status = AgxkmdVmHeapTransactionDetachSingle(
            &Runtime->TpcVm,
            (uint8_t)NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER,
            &Runtime->DetachedTpc);
        if (!NT_SUCCESS(status))
            goto fail;
        Runtime->DetachedTpcValid = TRUE;
    }
    if (AgxkmdSubmissionHasRender(&Runtime->Plan))
        InterlockedExchange(&Dev->DiagRenderPublishStep, 4);
    status = AgxkmdHeapTransactionPublish(Dev, &Runtime->Global);
    if (!NT_SUCCESS(status))
        goto fail;
    if (Runtime->TpcPrepared) {
        if (AgxkmdSubmissionHasRender(&Runtime->Plan))
        InterlockedExchange(&Dev->DiagRenderPublishStep, 5);
        status = AgxkmdQueueMemoryTpcPublish(
            Runtime->QueueMemory, Runtime->SubmissionToken);
        if (!NT_SUCCESS(status))
            goto fail;
        Runtime->TpcPrepared = FALSE;
        Runtime->TpcPublished = TRUE;
        if (Runtime->DetachedTpcValid) {
            RtlZeroMemory(&Runtime->DetachedTpc,
                          sizeof(Runtime->DetachedTpc));
            Runtime->DetachedTpcValid = FALSE;
        }
    }
    if (AgxkmdSubmissionHasRender(&Runtime->Plan))
        InterlockedExchange(&Dev->DiagRenderPublishStep, 99);
    Runtime->BackingPublished = TRUE;
    return STATUS_SUCCESS;

fail:
    {
        NTSTATUS cleanupStatus = AgxkmdSubmissionMemoryAbort(Dev, Runtime);

        return NT_SUCCESS(cleanupStatus) ? status : cleanupStatus;
    }
}

NTSTATUS
AgxkmdSubmissionMemoryResult(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    const struct ntasi_agx_submission_materialized **Out)
{
    if (Runtime == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->BackingPublished || Runtime->Materialized == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    *Out = Runtime->Materialized;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdSubmissionMemoryShadowRing(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    const struct ntasi_agx_submission_shadow_ring **Out)
{
    if (Runtime == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->BackingPublished || Runtime->ShadowRing == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    *Out = Runtime->ShadowRing;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdSubmissionMemoryDetachCompletion(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME *OutCompletion)
{
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME completion;
    SIZE_T globalBytes;
    SIZE_T vmBytes;
    uint32_t globalCount;
    uint32_t vmCount;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;

    if (Runtime == NULL || OutCompletion == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutCompletion = NULL;
    if (!Runtime->BackingPublished || Runtime->Materialized == NULL ||
        Runtime->ShadowRing == NULL || !Runtime->Global.Valid ||
        !Runtime->Vm.Valid || Runtime->TpcVm.Valid || Runtime->TpcPrepared ||
        Runtime->DetachedTpcValid ||
        Runtime->Global.Transaction.state != NTASI_AGX_HEAP_TX_PUBLISHED ||
        Runtime->Vm.Transaction.state != NTASI_AGX_VM_HEAP_TX_PUBLISHED ||
        Runtime->Global.Transaction.allocation_count !=
            Runtime->Plan.global_count ||
        Runtime->Vm.Transaction.allocation_count !=
            AgxkmdSubmissionVmLifetimeCount(
                &Runtime->Plan, NTASI_AGX_MEMORY_LIFETIME_SUBMISSION) ||
        (Runtime->TpcPublished ? !AgxkmdSubmissionHasRender(&Runtime->Plan) :
                                 AgxkmdSubmissionHasRender(&Runtime->Plan)))
        return STATUS_INVALID_DEVICE_STATE;

    completion =
        (PAGXKMD_SUBMISSION_COMPLETION_RUNTIME)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(*completion),
            AGXKMD_SUBMISSION_COMPLETION_POOL_TAG);
    if (completion == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(completion, sizeof(*completion));
    globalCount = Runtime->Global.Transaction.allocation_count;
    vmCount = Runtime->Vm.Transaction.allocation_count;
    if (ntasi_agx_submission_retirement_init(
            Runtime->SubmissionToken, globalCount, vmCount,
            Runtime->SceneMask, Runtime->RebindMask,
            Runtime->TpcPublished ? true : false,
            &completion->Retirement) !=
            NTASI_AGX_SUBMISSION_RETIREMENT_OK ||
        ntasi_agx_operation_prepare(
            Runtime->SubmissionToken, &completion->FirmwareOperation) !=
            NTASI_AGX_TRANSPORT_OK) {
        RtlSecureZeroMemory(completion, sizeof(*completion));
        ExFreePoolWithTag(completion,
                          AGXKMD_SUBMISSION_COMPLETION_POOL_TAG);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    globalBytes = (SIZE_T)globalCount *
                  sizeof(*completion->Global);
    vmBytes = (SIZE_T)vmCount * sizeof(*completion->Vm);
    if (globalBytes != 0) {
        completion->Global =
            (struct ntasi_agx_heap_transaction_allocation *)ExAllocatePool2(
                POOL_FLAG_PAGED, globalBytes,
                AGXKMD_SUBMISSION_GLOBAL_RECORD_POOL_TAG);
        if (completion->Global == NULL)
            goto no_memory;
        RtlCopyMemory(completion->Global,
                      Runtime->Global.Transaction.allocations, globalBytes);
    }
    if (vmBytes != 0) {
        completion->Vm =
            (struct ntasi_agx_vm_heap_transaction_allocation *)ExAllocatePool2(
                POOL_FLAG_PAGED, vmBytes,
                AGXKMD_SUBMISSION_VM_RECORD_POOL_TAG);
        if (completion->Vm == NULL)
            goto no_memory;
        RtlCopyMemory(completion->Vm, Runtime->Vm.Transaction.allocations,
                      vmBytes);
    }
    /* The live submit coordinator holds QueueLock across detach and owner
     * registration, so destroy cannot pass this retain boundary. */
    status = AgxkmdQueueMemoryCompletionRetain(Runtime->QueueMemory);
    if (!NT_SUCCESS(status))
        goto no_memory;

    completion->Materialized = Runtime->Materialized;
    completion->ShadowRing = Runtime->ShadowRing;
    completion->QueueMemory = Runtime->QueueMemory;
    completion->VmId = Runtime->VmId;
    RtlCopyMemory(completion->SceneSlot, Runtime->SceneSlot,
                  sizeof(completion->SceneSlot));

    /* All allocations and copies succeeded. Transfer every owner in one
     * non-failing state change; the heap nodes remain published. */
    RtlSecureZeroMemory(&Runtime->Global, sizeof(Runtime->Global));
    RtlSecureZeroMemory(&Runtime->Vm, sizeof(Runtime->Vm));
    Runtime->Materialized = NULL;
    Runtime->ShadowRing = NULL;
    Runtime->SceneMask = 0;
    Runtime->RebindMask = 0;
    Runtime->TpcPublished = FALSE;
    Runtime->BackingPublished = FALSE;
    RtlZeroMemory(Runtime->SceneSlot, sizeof(Runtime->SceneSlot));
    *OutCompletion = completion;
    return STATUS_SUCCESS;

no_memory:
    if (completion->Vm != NULL) {
        RtlSecureZeroMemory(completion->Vm, vmBytes);
        ExFreePoolWithTag(completion->Vm,
                          AGXKMD_SUBMISSION_VM_RECORD_POOL_TAG);
    }
    if (completion->Global != NULL) {
        RtlSecureZeroMemory(completion->Global, globalBytes);
        ExFreePoolWithTag(completion->Global,
                          AGXKMD_SUBMISSION_GLOBAL_RECORD_POOL_TAG);
    }
    RtlSecureZeroMemory(completion, sizeof(*completion));
    ExFreePoolWithTag(completion, AGXKMD_SUBMISSION_COMPLETION_POOL_TAG);
    return status;
}

NTSTATUS
AgxkmdSubmissionCompletionView(
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    const struct ntasi_agx_submission_materialized **OutMaterialized,
    const struct ntasi_agx_submission_shadow_ring **OutShadowRing)
{
    if (Completion == NULL || OutMaterialized == NULL ||
        OutShadowRing == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Completion->QueueMemory == NULL || Completion->Materialized == NULL ||
        Completion->ShadowRing == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    *OutMaterialized = Completion->Materialized;
    *OutShadowRing = Completion->ShadowRing;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdSubmissionCompletionToken(
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint64_t *OutToken)
{
    if (Completion == NULL || OutToken == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Completion->Retirement.initialized ||
        Completion->Retirement.token == 0)
        return STATUS_INVALID_DEVICE_STATE;
    *OutToken = Completion->Retirement.token;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdSubmissionCompletionOperationAcquire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion)
{
    struct agxkmd_operation_platform_context context;
    struct ntasi_agx_operation_platform platform;
    uint64_t token;
    int rc;

    if (Dev == NULL || Completion == NULL)
        return STATUS_INVALID_PARAMETER;
    token = Completion->FirmwareOperation.token;
    RtlZeroMemory(&context, sizeof(context));
    RtlZeroMemory(&platform, sizeof(platform));
    context.Dev = Dev;
    context.LastStatus = STATUS_SUCCESS;
    platform.context = &context;
    platform.update_pending = AgxkmdSubmissionOperationUpdatePending;
    platform.send = AgxkmdSubmissionOperationSend;
    rc = ntasi_agx_operation_commit(
        token, &platform, &Completion->FirmwareOperation);
    return AgxkmdSubmissionOperationStatus(rc, context.LastStatus);
}

NTSTATUS
AgxkmdSubmissionCompletionOperationRelease(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion)
{
    struct agxkmd_operation_platform_context context;
    struct ntasi_agx_operation_platform platform;
    uint64_t token;
    int rc;

    if (Dev == NULL || Completion == NULL)
        return STATUS_INVALID_PARAMETER;
    token = Completion->FirmwareOperation.token;
    if (ntasi_agx_operation_is_released(
            token, &Completion->FirmwareOperation))
        return STATUS_SUCCESS;
    RtlZeroMemory(&context, sizeof(context));
    RtlZeroMemory(&platform, sizeof(platform));
    context.Dev = Dev;
    context.LastStatus = STATUS_SUCCESS;
    platform.context = &context;
    platform.update_pending = AgxkmdSubmissionOperationUpdatePending;
    platform.send = AgxkmdSubmissionOperationSend;
    rc = ntasi_agx_operation_release(
        token, &platform, &Completion->FirmwareOperation);
    return AgxkmdSubmissionOperationStatus(rc, context.LastStatus);
}

NTSTATUS
AgxkmdSubmissionCompletionAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion)
{
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;
    uint32_t index;
    int rc;

    if (Dev == NULL || Completion == NULL ||
        Completion->QueueMemory == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdSubmissionCompletionOperationRelease(Dev, Completion);
    if (!NT_SUCCESS(status))
        return status;
    if (Completion->ShadowRing != NULL) {
        RtlSecureZeroMemory(Completion->ShadowRing,
                            sizeof(*Completion->ShadowRing));
        ExFreePoolWithTag(Completion->ShadowRing,
                          AGXKMD_SUBMISSION_SHADOW_RING_POOL_TAG);
        Completion->ShadowRing = NULL;
    }
    if (Completion->Materialized != NULL) {
        RtlSecureZeroMemory(Completion->Materialized,
                            sizeof(*Completion->Materialized));
        ExFreePoolWithTag(Completion->Materialized,
                          AGXKMD_SUBMISSION_MATERIALIZED_POOL_TAG);
        Completion->Materialized = NULL;
    }
    if (Completion->Retirement.tpc_pending) {
        status = AgxkmdQueueMemoryTpcComplete(
            Completion->QueueMemory, Completion->Retirement.token);
        if (NT_SUCCESS(status)) {
            rc = ntasi_agx_submission_retirement_confirm_tpc(
                &Completion->Retirement);
            if (rc != NTASI_AGX_SUBMISSION_RETIREMENT_OK)
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            result = status;
        }
    }
    for (;;) {
        rc = ntasi_agx_submission_retirement_next_vm(
            &Completion->Retirement, &index);
        if (rc == NTASI_AGX_SUBMISSION_RETIREMENT_ERR_NOT_FOUND)
            break;
        if (rc != NTASI_AGX_SUBMISSION_RETIREMENT_OK) {
            if (NT_SUCCESS(result))
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        status = AgxkmdVmHeapAllocationRetire(
            Dev, Completion->VmId, &Completion->Vm[index]);
        if (!NT_SUCCESS(status)) {
            if (NT_SUCCESS(result))
                result = status;
            break;
        }
        RtlZeroMemory(&Completion->Vm[index], sizeof(Completion->Vm[index]));
        if (ntasi_agx_submission_retirement_confirm_vm(
                &Completion->Retirement, index) !=
            NTASI_AGX_SUBMISSION_RETIREMENT_OK) {
            if (NT_SUCCESS(result))
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
    }
    if (Completion->Retirement.vm_remaining == 0 &&
        Completion->Vm != NULL) {
        ExFreePoolWithTag(Completion->Vm,
                          AGXKMD_SUBMISSION_VM_RECORD_POOL_TAG);
        Completion->Vm = NULL;
    }
    for (;;) {
        rc = ntasi_agx_submission_retirement_next_global(
            &Completion->Retirement, &index);
        if (rc == NTASI_AGX_SUBMISSION_RETIREMENT_ERR_NOT_FOUND)
            break;
        if (rc != NTASI_AGX_SUBMISSION_RETIREMENT_OK) {
            if (NT_SUCCESS(result))
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        status = AgxkmdHeapAllocationRetire(
            Dev, &Completion->Global[index]);
        if (!NT_SUCCESS(status)) {
            if (NT_SUCCESS(result))
                result = status;
            break;
        }
        RtlZeroMemory(&Completion->Global[index],
                      sizeof(Completion->Global[index]));
        if (ntasi_agx_submission_retirement_confirm_global(
                &Completion->Retirement, index) !=
            NTASI_AGX_SUBMISSION_RETIREMENT_OK) {
            if (NT_SUCCESS(result))
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
    }
    if (Completion->Retirement.global_remaining == 0 &&
        Completion->Global != NULL) {
        ExFreePoolWithTag(Completion->Global,
                          AGXKMD_SUBMISSION_GLOBAL_RECORD_POOL_TAG);
        Completion->Global = NULL;
    }
    for (;;) {
        rc = ntasi_agx_submission_retirement_next_scene(
            &Completion->Retirement, &index);
        if (rc == NTASI_AGX_SUBMISSION_RETIREMENT_ERR_NOT_FOUND)
            break;
        if (rc != NTASI_AGX_SUBMISSION_RETIREMENT_OK) {
            if (NT_SUCCESS(result))
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        status = AgxkmdQueueMemorySceneComplete(
            Dev, Completion->QueueMemory, Completion->SceneSlot[index]);
        if (!NT_SUCCESS(status)) {
            if (NT_SUCCESS(result))
                result = status;
            break;
        }
        if (ntasi_agx_submission_retirement_confirm_scene(
                &Completion->Retirement, index) !=
            NTASI_AGX_SUBMISSION_RETIREMENT_OK) {
            if (NT_SUCCESS(result))
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
    }
    if (Completion->Retirement.scene_mask == 0 &&
        Completion->Retirement.rebind_mask != 0) {
        status = AgxkmdQueueMemorySceneInvalidate(
            Dev, Completion->QueueMemory);
        if (NT_SUCCESS(status)) {
            if (ntasi_agx_submission_retirement_confirm_rebind(
                    &Completion->Retirement) !=
                    NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
                NT_SUCCESS(result))
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else if (NT_SUCCESS(result)) {
            result = status;
        }
    }
    if (!Completion->RetirementFinished &&
        ntasi_agx_submission_retirement_ready(&Completion->Retirement)) {
        status = AgxkmdQueueMemoryTpcCollect(
            Dev, Completion->QueueMemory);
        if (NT_SUCCESS(status)) {
            if (ntasi_agx_submission_retirement_finish(
                    &Completion->Retirement) ==
                NTASI_AGX_SUBMISSION_RETIREMENT_OK) {
                Completion->RetirementFinished = TRUE;
            } else if (NT_SUCCESS(result)) {
                result = STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        } else if (NT_SUCCESS(result)) {
            result = status;
        }
    }
    if (Completion->RetirementFinished) {
        status = AgxkmdQueueMemoryCompletionRelease(
            Completion->QueueMemory);
        if (NT_SUCCESS(status)) {
            Completion->QueueMemory = NULL;
            Completion->VmId = 0;
            Completion->RetirementFinished = FALSE;
        } else if (NT_SUCCESS(result)) {
            result = status;
        }
    }
    return result;
}

NTSTATUS
AgxkmdSubmissionCompletionRelease(
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion)
{
    if (Completion == NULL || Completion->Global != NULL ||
        Completion->Vm != NULL || Completion->Materialized != NULL ||
        Completion->ShadowRing != NULL || Completion->QueueMemory != NULL ||
        Completion->VmId != 0 || Completion->Retirement.initialized ||
        !ntasi_agx_operation_is_released(
            Completion->FirmwareOperation.token,
            &Completion->FirmwareOperation) ||
        Completion->RetirementFinished)
        return STATUS_DEVICE_BUSY;
    RtlSecureZeroMemory(Completion, sizeof(*Completion));
    ExFreePoolWithTag(Completion, AGXKMD_SUBMISSION_COMPLETION_POOL_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdSubmissionMemoryAbort(PAGXKMD_DEVICE_CONTEXT Dev,
                             PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime)
{
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Runtime->ShadowRing != NULL) {
        RtlSecureZeroMemory(Runtime->ShadowRing,
                            sizeof(*Runtime->ShadowRing));
        ExFreePoolWithTag(Runtime->ShadowRing,
                          AGXKMD_SUBMISSION_SHADOW_RING_POOL_TAG);
        Runtime->ShadowRing = NULL;
    }
    if (Runtime->Materialized != NULL) {
        RtlSecureZeroMemory(Runtime->Materialized,
                            sizeof(*Runtime->Materialized));
        ExFreePoolWithTag(Runtime->Materialized,
                          AGXKMD_SUBMISSION_MATERIALIZED_POOL_TAG);
        Runtime->Materialized = NULL;
    }
    if (Runtime->TpcPublished) {
        status = AgxkmdQueueMemoryTpcComplete(
            Runtime->QueueMemory, Runtime->SubmissionToken);
        if (NT_SUCCESS(status))
            Runtime->TpcPublished = FALSE;
        else if (NT_SUCCESS(result))
            result = status;
    }
    if (Runtime->TpcPrepared) {
        status = AgxkmdQueueMemoryTpcAbort(
            Runtime->QueueMemory, Runtime->SubmissionToken);
        if (NT_SUCCESS(status))
            Runtime->TpcPrepared = FALSE;
        else if (NT_SUCCESS(result))
            result = status;
    }
    if (Runtime->DetachedTpcValid && !Runtime->TpcPrepared) {
        status = AgxkmdVmHeapAllocationRetire(
            Dev, Runtime->VmId, &Runtime->DetachedTpc);
        if (NT_SUCCESS(status)) {
            RtlZeroMemory(&Runtime->DetachedTpc,
                          sizeof(Runtime->DetachedTpc));
            Runtime->DetachedTpcValid = FALSE;
        } else if (NT_SUCCESS(result)) {
            result = status;
        }
    }
    if (Runtime->TpcVm.Valid && !Runtime->TpcPrepared) {
        status = AgxkmdSubmissionVmDispose(Dev, &Runtime->TpcVm);
        if (!NT_SUCCESS(status) && NT_SUCCESS(result))
            result = status;
    }
    if (Runtime->Vm.Valid) {
        status = AgxkmdSubmissionVmDispose(Dev, &Runtime->Vm);
        if (!NT_SUCCESS(status) && NT_SUCCESS(result))
            result = status;
    }
    if (Runtime->Global.Valid) {
        status = AgxkmdSubmissionGlobalDispose(Dev, &Runtime->Global);
        if (!NT_SUCCESS(status) && NT_SUCCESS(result))
            result = status;
    }
    for (uint32_t i = 0; i < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; i++) {
        uint64_t bit = UINT64_C(1) << i;

        if ((Runtime->SceneMask & bit) == 0)
            continue;
        status = AgxkmdQueueMemorySceneComplete(
            Dev, Runtime->QueueMemory, Runtime->SceneSlot[i]);
        if (!NT_SUCCESS(status)) {
            if (NT_SUCCESS(result))
                result = status;
            break;
        }
        Runtime->SceneMask &= ~bit;
    }
    if (Runtime->SceneMask == 0 && Runtime->RebindMask != 0) {
        status = AgxkmdQueueMemorySceneInvalidate(
            Dev, Runtime->QueueMemory);
        if (NT_SUCCESS(status))
            Runtime->RebindMask = 0;
        else if (NT_SUCCESS(result))
            result = status;
    }
    if (!Runtime->TpcPrepared && !Runtime->TpcPublished &&
        !Runtime->DetachedTpcValid && !Runtime->TpcVm.Valid &&
        !Runtime->Vm.Valid && !Runtime->Global.Valid &&
        Runtime->SceneMask == 0 && Runtime->RebindMask == 0) {
        status = AgxkmdQueueMemoryTpcCollect(
            Dev, Runtime->QueueMemory);
        if (!NT_SUCCESS(status) && NT_SUCCESS(result))
            result = status;
        if (NT_SUCCESS(result))
            Runtime->BackingPublished = FALSE;
    }
    return result;
}

NTSTATUS
AgxkmdSubmissionMemoryRelease(PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime)
{
    if (Runtime == NULL || Runtime->Materialized != NULL ||
        Runtime->ShadowRing != NULL ||
        Runtime->TpcPrepared || Runtime->TpcPublished ||
        Runtime->DetachedTpcValid || Runtime->BackingPublished ||
        Runtime->SceneMask != 0 ||
        Runtime->RebindMask != 0 || Runtime->TpcVm.Valid ||
        Runtime->Vm.Valid || Runtime->Global.Valid)
        return STATUS_DEVICE_BUSY;
    RtlSecureZeroMemory(Runtime, sizeof(*Runtime));
    ExFreePoolWithTag(Runtime, AGXKMD_SUBMISSION_MEMORY_POOL_TAG);
    return STATUS_SUCCESS;
}
