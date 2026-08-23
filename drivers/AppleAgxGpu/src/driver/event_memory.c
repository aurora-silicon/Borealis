/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Passive device-global ownership for Linux Asahi's EventManager arrays. */

#include "agxkmd.h"

#define AGXKMD_EVENT_MEMORY_POOL_TAG 'MEGA'

struct _AGXKMD_EVENT_MEMORY_RUNTIME {
    AGXKMD_HEAP_PREPARED_TRANSACTION Global;
    struct ntasi_agx_event_backing_config Config;
    BOOLEAN Published;
};

NTSTATUS
AgxkmdEventMemoryPrepare(PAGXKMD_DEVICE_CONTEXT Dev,
                          PAGXKMD_EVENT_MEMORY_RUNTIME *OutRuntime)
{
    AGXKMD_HEAP_ALLOCATION_SPEC specs[2];
    struct ntasi_agx_event_backing_buffers buffers;
    PAGXKMD_EVENT_MEMORY_RUNTIME runtime;
    NTSTATUS status;

    if (Dev == NULL || OutRuntime == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutRuntime = NULL;
    runtime = (PAGXKMD_EVENT_MEMORY_RUNTIME)ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(*runtime), AGXKMD_EVENT_MEMORY_POOL_TAG);
    if (runtime == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(runtime, sizeof(*runtime));
    RtlZeroMemory(specs, sizeof(specs));
    specs[0].HeapClass = NTASI_AGX_HEAP_SHARED;
    specs[0].Role = NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS;
    specs[0].Size = NTASI_AGX_EVENT_ARRAY_SIZE;
    specs[0].Alignment = 0x80;
    specs[1].HeapClass = NTASI_AGX_HEAP_PRIVATE;
    specs[1].Role = NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS;
    specs[1].Size = NTASI_AGX_EVENT_ARRAY_SIZE;
    specs[1].Alignment = 0x80;
    status = AgxkmdHeapTransactionPrepare(
        Dev, specs, ARRAYSIZE(specs), &runtime->Global);
    if (!NT_SUCCESS(status))
        goto fail;
    if (runtime->Global.Transaction.allocation_count != ARRAYSIZE(specs) ||
        runtime->Global.Transaction.allocations[0].role != specs[0].Role ||
        runtime->Global.Transaction.allocations[0].heap_class !=
            (uint8_t)specs[0].HeapClass ||
        runtime->Global.Transaction.allocations[1].role != specs[1].Role ||
        runtime->Global.Transaction.allocations[1].heap_class !=
            (uint8_t)specs[1].HeapClass ||
        runtime->Global.CpuAddress[0] == NULL ||
        runtime->Global.CpuAddress[1] == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    runtime->Config.driver_stamps_dva =
        runtime->Global.Transaction.allocations[0].allocation.dva;
    runtime->Config.firmware_stamps_dva =
        runtime->Global.Transaction.allocations[1].allocation.dva;
    RtlZeroMemory(&buffers, sizeof(buffers));
    buffers.driver_stamps.data =
        (uint8_t *)runtime->Global.CpuAddress[0];
    buffers.driver_stamps.size =
        (SIZE_T)runtime->Global.Transaction.allocations[0]
            .allocation.real_size;
    buffers.firmware_stamps.data =
        (uint8_t *)runtime->Global.CpuAddress[1];
    buffers.firmware_stamps.size =
        (SIZE_T)runtime->Global.Transaction.allocations[1]
            .allocation.real_size;
    if (ntasi_agx_event_backing_init(&runtime->Config, &buffers) !=
        NTASI_AGX_EVENT_BACKING_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    *OutRuntime = runtime;
    return STATUS_SUCCESS;

fail:
    {
        NTSTATUS cleanupStatus = AgxkmdEventMemoryAbort(Dev, runtime);

        if (NT_SUCCESS(cleanupStatus))
            cleanupStatus = AgxkmdEventMemoryRelease(runtime);
        if (!NT_SUCCESS(cleanupStatus)) {
            *OutRuntime = runtime;
            return cleanupStatus;
        }
    }
    return status;
}

NTSTATUS
AgxkmdEventMemoryPublish(PAGXKMD_DEVICE_CONTEXT Dev,
                          PAGXKMD_EVENT_MEMORY_RUNTIME Runtime)
{
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Runtime->Published ||
        !Runtime->Global.Valid)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdHeapTransactionPublish(Dev, &Runtime->Global);
    if (NT_SUCCESS(status))
        Runtime->Published = TRUE;
    return status;
}

NTSTATUS
AgxkmdEventMemoryAbort(PAGXKMD_DEVICE_CONTEXT Dev,
                        PAGXKMD_EVENT_MEMORY_RUNTIME Runtime)
{
    if (Dev == NULL || Runtime == NULL || Runtime->Published)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->Global.Valid)
        return STATUS_SUCCESS;
    return AgxkmdHeapTransactionAbort(Dev, &Runtime->Global);
}

NTSTATUS
AgxkmdEventMemoryRetire(PAGXKMD_DEVICE_CONTEXT Dev,
                         PAGXKMD_EVENT_MEMORY_RUNTIME Runtime)
{
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || !Runtime->Published ||
        !Runtime->Global.Valid)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdHeapTransactionRetire(Dev, &Runtime->Global);
    if (NT_SUCCESS(status))
        Runtime->Published = FALSE;
    return status;
}

NTSTATUS
AgxkmdEventMemoryRelease(PAGXKMD_EVENT_MEMORY_RUNTIME Runtime)
{
    if (Runtime == NULL || Runtime->Published || Runtime->Global.Valid)
        return STATUS_DEVICE_BUSY;
    RtlSecureZeroMemory(Runtime, sizeof(*Runtime));
    ExFreePoolWithTag(Runtime, AGXKMD_EVENT_MEMORY_POOL_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdEventMemorySlotQuery(PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
                            uint32_t Slot,
                            struct ntasi_agx_event_slot_addresses *Out)
{
    if (Runtime == NULL || Out == NULL || !Runtime->Published)
        return STATUS_INVALID_PARAMETER;
    return ntasi_agx_event_slot_query(&Runtime->Config, Slot, Out) ==
            NTASI_AGX_EVENT_BACKING_OK ?
        STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

NTSTATUS
AgxkmdEventMemoryConfig(PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
                         struct ntasi_agx_event_backing_config *Out)
{
    if (Runtime == NULL || Out == NULL || !Runtime->Published)
        return STATUS_INVALID_PARAMETER;
    *Out = Runtime->Config;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdEventMemoryPrepareFirmwareRead(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_event_drain_buffer *Out)
{
    const struct ntasi_agx_heap_transaction_allocation *allocation;
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Out == NULL ||
        !Runtime->Published || !Runtime->Global.Valid ||
        Runtime->Global.Transaction.allocation_count != 2u ||
        Runtime->Global.CpuAddress[1] == NULL)
        return STATUS_INVALID_PARAMETER;
    allocation = &Runtime->Global.Transaction.allocations[1];
    if (allocation->role != NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS ||
        allocation->allocation.dva != Runtime->Config.firmware_stamps_dva ||
        allocation->allocation.real_size < NTASI_AGX_EVENT_ARRAY_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    status = AgxkmdHeapAllocationInvalidate(Dev, allocation);
    if (!NT_SUCCESS(status))
        return status;
    Out->data = (uint8_t *)Runtime->Global.CpuAddress[1];
    Out->size = (SIZE_T)allocation->allocation.real_size;
    Out->dva = allocation->allocation.dva;
    return STATUS_SUCCESS;
}

/*
 * The array COMPLETION reads must come from: the SHARED stamps.
 *
 * The two per-slot pointers a submission hands firmware are wired
 * Asahi-parity in agx_submission_materialize.c:310-311 -- stamp_dva is the
 * SHARED slot (Asahi `stamps`, alloc.shared, event.rs:155), fw_stamp_dva is
 * the PRIVATE slot (Asahi `fw_stamps`, alloc.private, event.rs:156).
 * Firmware writes the driver-visible completion value through stamp_dva,
 * i.e. into the SHARED array, and Asahi's event path reads completion state
 * from `inner.stamps[slot]` (event.rs:161) -- never from fw_stamps, which
 * is firmware-internal bookkeeping.
 *
 * Until 0.11.0.0 the event drain read observed_stamp from the PRIVATE array
 * through its MmCached CPU alias (PrepareFirmwareRead above): the wrong
 * array by Asahi's contract, and a cached CPU read of firmware-written
 * bytes on top -- either alone can produce a stale or firmware-internal
 * value that falsely equals (or never equals) a completion threshold.
 */
NTSTATUS
AgxkmdEventMemoryPrepareCompletionRead(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_event_drain_buffer *Out)
{
    const struct ntasi_agx_heap_transaction_allocation *allocation;
    NTSTATUS status;

    if (Dev == NULL || Runtime == NULL || Out == NULL ||
        !Runtime->Published || !Runtime->Global.Valid ||
        Runtime->Global.Transaction.allocation_count != 2u ||
        Runtime->Global.CpuAddress[0] == NULL)
        return STATUS_INVALID_PARAMETER;
    allocation = &Runtime->Global.Transaction.allocations[0];
    if (allocation->role != NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS ||
        allocation->allocation.dva != Runtime->Config.driver_stamps_dva ||
        allocation->allocation.real_size < NTASI_AGX_EVENT_ARRAY_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    /* Shared-heap backing is uncached; the invalidate is then a cheap
     * no-op, and if the backing policy ever changes this read stays
     * correct instead of silently going stale. */
    status = AgxkmdHeapAllocationInvalidate(Dev, allocation);
    if (!NT_SUCCESS(status))
        return status;
    Out->data = (uint8_t *)Runtime->Global.CpuAddress[0];
    Out->size = (SIZE_T)allocation->allocation.real_size;
    Out->dva = allocation->allocation.dva;
    return STATUS_SUCCESS;
}
