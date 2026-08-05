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
    uint32_t tpcCount;
    BOOLEAN tvbGrew = FALSE;
    BOOLEAN hasRender;
    NTSTATUS status;

    if (Dev == NULL || QueueMemory == NULL || SubmitPlan == NULL ||
        Options == NULL || OutRuntime == NULL || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS || SubmissionToken == 0 ||
        Options->existing_tpc_size != 0 ||
        SubmitPlan->hardware_command_count == 0 ||
        SubmitPlan->hardware_command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
        return STATUS_INVALID_PARAMETER;
    *OutRuntime = NULL;
    runtime = (PAGXKMD_SUBMISSION_MEMORY_RUNTIME)ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(*runtime),
        AGXKMD_SUBMISSION_MEMORY_POOL_TAG);
    if (runtime == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(runtime, sizeof(*runtime));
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
    if (ntasi_agx_submission_memory_plan_build(
            SubmitPlan, &options, &runtime->Plan) !=
        NTASI_AGX_SUBMISSION_MEMORY_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto fail;
    }
    hasRender = AgxkmdSubmissionHasRender(&runtime->Plan);
    tpcCount = AgxkmdSubmissionQueueTpcCount(&runtime->Plan);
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
    status = AgxkmdSubmissionGlobalPrepare(
        Dev, &runtime->Plan, &runtime->Global);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxkmdVmHeapTransactionPrepare(
        Dev, VmId, &runtime->Plan,
        NTASI_AGX_MEMORY_LIFETIME_SUBMISSION, &runtime->Vm);
    if (!NT_SUCCESS(status))
        goto fail;
    RtlZeroMemory(&tpcAllocation, sizeof(tpcAllocation));
    if (tpcCount == 1) {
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
        status = AgxkmdQueueMemoryTpcPrepare(
            QueueMemory, SubmissionToken, runtime->Plan.final_tpc_size,
            newTpc, &tpcAllocation);
        if (!NT_SUCCESS(status))
            goto fail;
        runtime->TpcPrepared = TRUE;
        if (newTpc != NULL) {
            tpcCpuAddress = runtime->TpcVm.CpuAddress[0];
        } else {
            status = AgxkmdVmHeapAllocationResolve(
                Dev, VmId, &tpcAllocation, &tpcCpuAddress);
            if (!NT_SUCCESS(status))
                goto fail;
        }
    }
    status = AgxkmdSubmissionBind(
        runtime, hasRender ? &tpcAllocation : NULL, tpcCpuAddress);
    if (!NT_SUCCESS(status))
        goto fail;
    *OutRuntime = runtime;
    return STATUS_SUCCESS;

fail:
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
    rc = ntasi_agx_submission_materialize(
        SubmitPlan, &Runtime->Plan, &Runtime->Bindings, Reservation,
        &resources, UserTimestamps, Runtime->SceneSlot, materialized);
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

    status = AgxkmdVmHeapTransactionPublish(Dev, &Runtime->Vm);
    if (!NT_SUCCESS(status))
        goto fail;
    if (Runtime->TpcVm.Valid) {
        status = AgxkmdVmHeapTransactionPublish(Dev, &Runtime->TpcVm);
        if (!NT_SUCCESS(status))
            goto fail;
        status = AgxkmdVmHeapTransactionDetachSingle(
            &Runtime->TpcVm, &Runtime->DetachedTpc);
        if (!NT_SUCCESS(status))
            goto fail;
        Runtime->DetachedTpcValid = TRUE;
    }
    status = AgxkmdHeapTransactionPublish(Dev, &Runtime->Global);
    if (!NT_SUCCESS(status))
        goto fail;
    if (Runtime->TpcPrepared) {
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
