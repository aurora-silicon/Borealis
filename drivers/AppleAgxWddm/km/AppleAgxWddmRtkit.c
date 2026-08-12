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
#define AGXW_RTKIT_PHYSICAL_TAG 'PRKW'
#define AGXW_RTKIT_ALLOCATION_RETRIES 16u
#define AGXW_RTKIT_POLL_LIMIT 200000u

typedef struct _AGXW_RTKIT_ALLOCATION {
    PMDL Mdl;
    PVOID CpuAddress;
    uint64_t *PhysicalPages;
    SIZE_T PageCount;
    SIZE_T Size;
    MEMORY_CACHING_TYPE CacheType;
} AGXW_RTKIT_ALLOCATION, *PAGXW_RTKIT_ALLOCATION;

static VOID AgxwRtkitPagesRelease(PAGXW_RTKIT_ALLOCATION Allocation)
{
    if (Allocation == NULL) {
        return;
    }
    if (Allocation->CpuAddress != NULL && Allocation->Mdl != NULL) {
        MmUnmapLockedPages(Allocation->CpuAddress, Allocation->Mdl);
    }
    if (Allocation->Mdl != NULL) {
        MmFreePagesFromMdl(Allocation->Mdl);
        ExFreePool(Allocation->Mdl);
    }
    if (Allocation->PhysicalPages != NULL) {
        ExFreePoolWithTag(Allocation->PhysicalPages,
                          AGXW_RTKIT_PHYSICAL_TAG);
    }
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static NTSTATUS AgxwRtkitPagesAllocate(
    SIZE_T Size, PAGXW_RTKIT_ALLOCATION Allocation)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS skip;
    SIZE_T windows_pages_per_uat_page;
    SIZE_T page_count;
    uint32_t attempt;

    if (Allocation == NULL || Size == 0u || Size > MAXULONG ||
        (Size & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
        PAGE_SIZE > NTASI_AGX_UAT_PAGE_SIZE ||
        (NTASI_AGX_UAT_PAGE_SIZE % PAGE_SIZE) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Allocation, sizeof(*Allocation));
    page_count = Size / NTASI_AGX_UAT_PAGE_SIZE;
    if (page_count > MAXSIZE_T / sizeof(*Allocation->PhysicalPages)) {
        return STATUS_INTEGER_OVERFLOW;
    }
    Allocation->PhysicalPages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        page_count * sizeof(*Allocation->PhysicalPages),
        AGXW_RTKIT_PHYSICAL_TAG);
    if (Allocation->PhysicalPages == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    low.QuadPart = 0;
    high.QuadPart = 0x0000ffffffffffffull;
    skip.QuadPart = NTASI_AGX_UAT_PAGE_SIZE;
    windows_pages_per_uat_page = NTASI_AGX_UAT_PAGE_SIZE / PAGE_SIZE;
    for (attempt = 0; attempt < AGXW_RTKIT_ALLOCATION_RETRIES; attempt++) {
        PPFN_NUMBER pfns;
        SIZE_T page;
        BOOLEAN all_valid = TRUE;

        Allocation->Mdl = MmAllocatePagesForMdlEx(
            low, high, skip, Size, MmNonCached,
            MM_ALLOCATE_FULLY_REQUIRED |
                MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
        if (Allocation->Mdl == NULL) {
            continue;
        }
        if (MmGetMdlByteCount(Allocation->Mdl) < Size) {
            all_valid = FALSE;
        } else {
            pfns = MmGetMdlPfnArray(Allocation->Mdl);
            for (page = 0; page < page_count; page++) {
                SIZE_T first_index = page * windows_pages_per_uat_page;
                uint64_t first_physical =
                    ((uint64_t)pfns[first_index]) << PAGE_SHIFT;
                SIZE_T subpage;
                BOOLEAN valid =
                    (first_physical &
                     (NTASI_AGX_UAT_PAGE_SIZE - 1u)) == 0u &&
                    (first_physical >> 48) == 0u;

                for (subpage = 1u;
                     valid && subpage < windows_pages_per_uat_page;
                     subpage++) {
                    uint64_t physical =
                        ((uint64_t)pfns[first_index + subpage]) << PAGE_SHIFT;

                    if (physical != first_physical +
                            (uint64_t)subpage * PAGE_SIZE) {
                        valid = FALSE;
                    }
                }
                if (!valid) {
                    all_valid = FALSE;
                    break;
                }
                Allocation->PhysicalPages[page] = first_physical;
            }
        }
        if (all_valid) {
            break;
        }
        MmFreePagesFromMdl(Allocation->Mdl);
        ExFreePool(Allocation->Mdl);
        Allocation->Mdl = NULL;
    }
    if (Allocation->Mdl == NULL) {
        AgxwRtkitPagesRelease(Allocation);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Allocation->CpuAddress = MmMapLockedPagesSpecifyCache(
        Allocation->Mdl, KernelMode, MmNonCached, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (Allocation->CpuAddress == NULL) {
        AgxwRtkitPagesRelease(Allocation);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Allocation->CpuAddress, Size);
    Allocation->PageCount = page_count;
    Allocation->Size = Size;
    Allocation->CacheType = MmNonCached;
    return STATUS_SUCCESS;
}

static int AgxwRtkitAllocatePages(
    void *Context, uint8_t Endpoint, size_t Size, size_t Alignment,
    struct ntasi_agx_rtkit_page_allocation *Allocation)
{
    PAGXW_RTKIT_ALLOCATION record;
    NTSTATUS status;

    AGXW_UNUSED(Context);
    AGXW_UNUSED(Endpoint);
    if (Allocation == NULL || Alignment != NTASI_AGX_UAT_PAGE_SIZE) {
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
    status = AgxwRtkitPagesAllocate((SIZE_T)Size, record);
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
    PAGXW_RTKIT_ALLOCATION record;

    AGXW_UNUSED(Context);
    AGXW_UNUSED(Endpoint);
    if (Allocation == NULL || Allocation->cookie == NULL) {
        return;
    }
    record = (PAGXW_RTKIT_ALLOCATION)Allocation->cookie;
    AgxwRtkitPagesRelease(record);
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
        adapter->FirmwareBooted = FALSE;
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
