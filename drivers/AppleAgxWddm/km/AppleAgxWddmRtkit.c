/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * RTKit transport platform for the WDDM context-0 UAT.
 *
 * HardwareOps initialization constructs the transport but deliberately does
 * not boot it. The later firmware stage will own the HELLO/EPMAP handshake;
 * keeping that boundary means this completed stage sends no mailbox message
 * and allocates no shared buffer by itself.
 */

#include "AppleAgxWddm.h"

#define AGXW_RTKIT_ALLOCATION_TAG 'ARKW'
#define AGXW_RTKIT_POLL_LIMIT 200000u

typedef AGXW_KERNEL_ALLOCATION AGXW_RTKIT_ALLOCATION;
typedef PAGXW_KERNEL_ALLOCATION PAGXW_RTKIT_ALLOCATION;

static VOID AgxwRtkitPagesRelease(
    PAGXW_ADAPTER Adapter, PAGXW_RTKIT_ALLOCATION Allocation)
{
    AgxwBackingPoolReleaseKernel(Adapter, Allocation);
}

static NTSTATUS AgxwRtkitPagesAllocate(
    PAGXW_ADAPTER Adapter, SIZE_T Size,
    PAGXW_RTKIT_ALLOCATION Allocation)
{
    return AgxwBackingPoolAllocateKernel(
        Adapter, Size, MmNonCached, Allocation);
}

static int AgxwRtkitAllocatePages(
    void *Context, uint8_t Endpoint, size_t Size, size_t Alignment,
    struct ntasi_agx_rtkit_page_allocation *Allocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_RTKIT_ALLOCATION record;
    NTSTATUS status;

    AGXW_UNUSED(Endpoint);
    if (adapter == NULL || Allocation == NULL ||
        Alignment != NTASI_AGX_UAT_PAGE_SIZE) {
        return -1;
    }
    RtlZeroMemory(Allocation, sizeof(*Allocation));
    record = (PAGXW_RTKIT_ALLOCATION)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*record),
        AGXW_RTKIT_ALLOCATION_TAG);
    if (record == NULL) {
        return -1;
    }
    RtlZeroMemory(record, sizeof(*record));
    status = AgxwRtkitPagesAllocate(adapter, (SIZE_T)Size, record);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(record, AGXW_RTKIT_ALLOCATION_TAG);
        return -1;
    }
    Allocation->cpu_address = (uint8_t *)record->CpuAddress;
    Allocation->size = record->Size;
    Allocation->physical_pages = record->PhysicalPages;
    Allocation->page_count = record->PageCount;
    Allocation->cookie = record;
    return 0;
}

static void AgxwRtkitReleasePages(
    void *Context, uint8_t Endpoint,
    struct ntasi_agx_rtkit_page_allocation *Allocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_RTKIT_ALLOCATION record;

    AGXW_UNUSED(Endpoint);
    if (adapter == NULL || Allocation == NULL ||
        Allocation->cookie == NULL) {
        return;
    }
    record = (PAGXW_RTKIT_ALLOCATION)Allocation->cookie;
    AgxwRtkitPagesRelease(adapter, record);
    ExFreePoolWithTag(record, AGXW_RTKIT_ALLOCATION_TAG);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static int AgxwRtkitMapPages(
    void *Context, uint8_t Endpoint, const uint64_t *PhysicalPages,
    size_t PageCount, size_t Size, uint64_t *DeviceAddress)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    uint64_t address;
    NTSTATUS status;
    int result;

    AGXW_UNUSED(Endpoint);
    if (adapter == NULL || PhysicalPages == NULL || DeviceAddress == NULL ||
        PageCount == 0u || PageCount > MAXSIZE_T / NTASI_AGX_UAT_PAGE_SIZE ||
        Size != PageCount * NTASI_AGX_UAT_PAGE_SIZE) {
        return -1;
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    result = ntasi_agx_rtkit_dva_reserve(
        &adapter->RtkitDvaAllocator, Size, &address);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (result != NTASI_AGX_RTKIT_TRANSPORT_OK) {
        return -1;
    }
    status = AgxwKernelUatMapPages(
        adapter, address, PhysicalPages, PageCount, AgxwKernelFwSharedRw);
    if (!NT_SUCCESS(status)) {
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)ntasi_agx_rtkit_dva_release(
            &adapter->RtkitDvaAllocator, address, Size);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return -1;
    }
    *DeviceAddress = address;
    return 0;
}

static int AgxwRtkitUnmapPages(
    void *Context, uint8_t Endpoint, uint64_t DeviceAddress, size_t Size)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    NTSTATUS status;
    SIZE_T page_count;
    int result;

    AGXW_UNUSED(Endpoint);
    if (adapter == NULL || Size == 0u ||
        (Size & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u) {
        return -1;
    }
    page_count = Size / NTASI_AGX_UAT_PAGE_SIZE;
    status = AgxwKernelUatUnmapPages(
        adapter, DeviceAddress, page_count);
    if (!NT_SUCCESS(status)) {
        return -1;
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    result = ntasi_agx_rtkit_dva_release(
        &adapter->RtkitDvaAllocator, DeviceAddress, Size);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (result != NTASI_AGX_RTKIT_TRANSPORT_OK) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxWddm: RTKit DVA release invariant failed: %d\n",
                   result);
    }
    /* The UAT mapping is already gone. Physical lifetime is safe even if the
     * small DVA ownership table exposed an internal leak. */
    return 0;
}

static void AgxwRtkitCrashed(
    void *Context, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter != NULL) {
        AgxwNoteFirmwareDown(adapter);
    }
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxWddm: GPU RTKit firmware crash "
               "(crashlog=%p size=%llu)\n",
               Crashlog != NULL ? Crashlog->cpu_address : NULL,
               Crashlog != NULL
                   ? (unsigned long long)Crashlog->size
                   : 0ull);
}

_Use_decl_annotations_
int32_t AgxwAcquireRtkitTransport(void *Context)
{
    static const struct ntasi_agx_rtkit_transport_ops ops = {
        AgxwRtkitAllocatePages,
        AgxwRtkitReleasePages,
        AgxwRtkitMapPages,
        AgxwRtkitUnmapPages,
        AgxwRtkitCrashed,
    };
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int result;

    if (adapter == NULL || !adapter->AscCpuStarted ||
        adapter->Context0State.started == 0u ||
        adapter->KernelUatMapper.configured == 0u ||
        adapter->RtkitInitialized || adapter->FirmwareBooted ||
        adapter->KernelUatMapper.mapping_count != 0u) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    ntasi_agx_rtkit_dva_allocator_init(&adapter->RtkitDvaAllocator);
    result = ntasi_agx_rtkit_transport_init(
        &adapter->RtkitTransportState, &adapter->AscTransport, &ops,
        adapter, AGXW_RTKIT_POLL_LIMIT);
    if (result != NTASI_AGX_RTKIT_TRANSPORT_OK) {
        RtlZeroMemory(&adapter->RtkitTransportState,
                      sizeof(adapter->RtkitTransportState));
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    adapter->RtkitTransportState.rtkit.boot_mode =
        NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED;
    adapter->RtkitTransport = &adapter->RtkitTransportState;
    adapter->RtkitInitialized = TRUE;
    return 0;
}

_Use_decl_annotations_
int32_t AgxwReleaseRtkitTransport(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int result;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (!adapter->RtkitInitialized) {
        return adapter->KernelUatMapper.mapping_count == 0u ? 0
                    : (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    if (adapter->FirmwareBooted) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    result = ntasi_agx_rtkit_transport_release(
        &adapter->RtkitTransportState);
    if (result != NTASI_AGX_RTKIT_TRANSPORT_OK ||
        adapter->KernelUatMapper.mapping_count != 0u) {
        return (int32_t)STATUS_DEVICE_PROTOCOL_ERROR;
    }
    RtlZeroMemory(&adapter->RtkitTransportState,
                  sizeof(adapter->RtkitTransportState));
    ntasi_agx_rtkit_dva_allocator_init(&adapter->RtkitDvaAllocator);
    adapter->RtkitTransport = NULL;
    adapter->RtkitInitialized = FALSE;
    return 0;
}

_Use_decl_annotations_
NTSTATUS AgxwPrepareRtkitRetainedRestart(PAGXW_ADAPTER Adapter)
{
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->RtkitInitialized || Adapter->AscCpuStarted ||
        Adapter->FirmwareBooted ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0)
        return STATUS_INVALID_DEVICE_STATE;
    result = ntasi_agx_rtkit_transport_mark_firmware_quiesced(
        &Adapter->RtkitTransportState);
    if (result == NTASI_AGX_RTKIT_TRANSPORT_OK) {
        result = ntasi_agx_rtkit_transport_retry_release(
            &Adapter->RtkitTransportState);
    }
    if (result == NTASI_AGX_RTKIT_TRANSPORT_OK) {
        result = ntasi_agx_rtkit_transport_release(
            &Adapter->RtkitTransportState);
    }
    if (result != NTASI_AGX_RTKIT_TRANSPORT_OK)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    Adapter->RtkitTransportState.rtkit.booted = false;
    Adapter->RtkitTransportState.rtkit.crashed = false;
    Adapter->RtkitTransportState.rtkit.boot_mode =
        NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED;
    return STATUS_SUCCESS;
}
