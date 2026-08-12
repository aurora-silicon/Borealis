/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DxgkDdiCreateAllocation / DestroyAllocation.
 *
 * VidMm owns the Windows-visible physical backing. Apple UAT has a fixed
 * 16-KiB leaf while Windows can describe that leaf with four unrelated 4-KiB
 * PFNs. Direct allocations therefore own no per-page shadow objects. Only a
 * semantically valid but physically fragmented leaf borrows one native page
 * from the adapter's bounded reserve, using the shared agx-bo-backing-core
 * state machine; submit/completion are the coherency boundaries.
 */

#include "AppleAgxWddm.h"

/* DXGK_ALLOCATIONINFO overlays the legacy byte Alignment member with two
 * compressed DXGK_PAGESIZE values for WDDM 2.x.  The enum value is stable
 * (4=64 KiB), but using a local UINT16 constant also pins the wire width used
 * by the union regardless of newer-header declaration guards. */
#define AGXW_DXGK_PAGESIZE_64KB ((UINT16)4u)

/* DXGK_ALLOCATIONINFO has carried the compressed UINT16 page-size fields
 * since WDDM 2.0, but the pinned WDK exposes the DXGK_PAGESIZE names only
 * inside its WDDM 3.2 declarations.  The ABI is log2(size / 4 KiB): 0=4 KiB,
 * 1=8 KiB, 2=16 KiB.  Keep the WDDM 2.0 build on that exact wire value rather
 * than compiling a 3.2 callback-table layout merely to obtain the enum name. */

#define AGXW_ALLOCATION_POOL_TAG 'AWGA'
#define AGXW_RESOURCE_POOL_TAG   'RWGA'
#define AGXW_OPEN_ALLOCATION_POOL_TAG 'OWGA'
#define AGXW_ALLOCATION_SHADOW_POOL_TAG 'BWGA'
#define AGXW_ALLOCATION_SHADOW_META_TAG 'MWGA'
#define AGXW_ALLOCATION_SOURCE_ALIAS_TAG 'SWGA'
#define AGXW_ALLOCATION_SHADOW_RETRIES 4u
#define AGXW_ALLOCATION_FALLBACK_CAPACITY 256u
#define AGXW_ALLOCATION_FALLBACK_TAG 'FWGA'
#define AGXW_ALLOCATION_ALIAS_MAPPING_TAG 'fWGA'
#define AGXW_ALLOCATION_SHADOW_WAIT_100NS \
    (-(LONGLONG)5 * 1000 * 1000 * 10)
/* Cap the shadow-submission acquire so a never-completing GPU dispatch fails
 * the DDI (STATUS_IO_TIMEOUT) instead of wedging the node forever.  3 x 5s. */
#define AGXW_ALLOCATION_SHADOW_WAIT_MAX_ATTEMPTS 3u
/* A validated mapping attempted to retire or redirect a shadow still retained
 * as a writer by an in-flight submission. */
#define AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE 185u
#define AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE 187u
/* AGX physical apertures never exceed 48 bits; matches AppleAgxWddmPaging.c
 * and the AGXW_SUBMIT_ variant in AppleAgxWddmSubmit.c. */
#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
#define AGXW_ALLOCATION_MAGIC    0x414c5847u /* 'GXLA' */
#define AGXW_RESOURCE_MAGIC      0x53525847u /* 'GXRS' */
#define AGXW_OPEN_ALLOCATION_MAGIC 0x4f415847u /* 'GXAO' */

typedef struct _AGXW_RESOURCE AGXW_RESOURCE;

typedef struct _AGXW_ALLOCATION_SOURCE_ALIAS {
    PMDL Mdl;
    PVOID ReservedAddress;
    PVOID CpuAddress;
    volatile LONG SubmissionWriterCount;
} AGXW_ALLOCATION_SOURCE_ALIAS, *PAGXW_ALLOCATION_SOURCE_ALIAS;

struct _AGXW_ALLOCATION {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    AGXW_RESOURCE *Resource;
    PAGXW_ALLOCATION Next;
    struct agxw_allocation_plan Plan;
    /* Direct leaves own no per-page shadow metadata. Fragmented 4-KiB leaves
     * attach one record from the adapter-lifetime bounded fallback reserve. */
    SIZE_T ShadowPageCount;
    ULONG OpenCount;
    volatile LONG DisplayReferenceCount;
    volatile LONG SubmissionReferenceCount;
    UINT Width;
    UINT Height;
    D3DDDIFORMAT Format;
    BOOLEAN Describable;
};

typedef struct _AGXW_ALLOCATION_FALLBACK_RECORD {
    ULONG State; /* 0 free, 1 transaction-private, 2 live */
    PAGXW_ALLOCATION Allocation;
    SIZE_T PageIndex;
    AGXW_KERNEL_ALLOCATION Backing;
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    struct ntasi_agx_bo_shadow_page Page;
    AGXW_SHADOW_LOOKUP_ENTRY Lookup;
    volatile LONG DisplayReferenceCount;
} AGXW_ALLOCATION_FALLBACK_RECORD,
    *PAGXW_ALLOCATION_FALLBACK_RECORD;

typedef struct _AGXW_OPEN_ALLOCATION {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    PAGXW_DEVICE Device;
    AGXW_ALLOCATION *Allocation;
    D3DKMT_HANDLE RuntimeAllocation;
    BOOLEAN ReadOnly;
} AGXW_OPEN_ALLOCATION;

struct _AGXW_RESOURCE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    AGXW_ALLOCATION *Allocation; /* contract v2: exactly one */
};

static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut);

static BOOLEAN AgxwMemoryAdapterReady(const PAGXW_ADAPTER Adapter)
{
    /* A successful CreateAllocation invites VidMm to call BuildPagingBuffer.
     * Caps-probe mode intentionally has no UAT or firmware, so succeeding in
     * that mode would turn a diagnostic adapter into a DMA-capable lie. */
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared &&
           Adapter->FirmwareBooted && Adapter->Uat != NULL;
}

static BOOLEAN AgxwAllocationValid(const AGXW_ALLOCATION *Allocation,
                                    const PAGXW_ADAPTER Adapter)
{
    return Allocation != NULL && Allocation->Magic == AGXW_ALLOCATION_MAGIC &&
           Allocation->Adapter == Adapter;
}

static BOOLEAN AgxwResourceValid(const AGXW_RESOURCE *Resource,
                                  const PAGXW_ADAPTER Adapter)
{
    return Resource != NULL && Resource->Magic == AGXW_RESOURCE_MAGIC &&
           Resource->Adapter == Adapter;
}

static VOID AgxwMemoryLock(PAGXW_ADAPTER Adapter)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

static VOID AgxwMemoryUnlock(PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

static AGXW_ALLOCATION *AgxwAllocationFromDriverHandle(
    HANDLE AllocationHandle, PAGXW_ADAPTER Adapter)
{
    AGXW_ALLOCATION *allocation = (AGXW_ALLOCATION *)AllocationHandle;
    AGXW_OPEN_ALLOCATION *open =
        (AGXW_OPEN_ALLOCATION *)AllocationHandle;

    if (AgxwAllocationValid(allocation, Adapter)) {
        return allocation;
    }
    if (open != NULL && open->Magic == AGXW_OPEN_ALLOCATION_MAGIC &&
        open->Adapter == Adapter &&
        AgxwAllocationValid(open->Allocation, Adapter)) {
        return open->Allocation;
    }
    return NULL;
}

static VOID AgxwMemoryShadowBackingRelease(
    PAGXW_KERNEL_ALLOCATION Backing)
{
    if (Backing == NULL) {
        return;
    }
    if (Backing->CpuAddress != NULL && Backing->Mdl != NULL) {
        MmUnmapLockedPages(Backing->CpuAddress, Backing->Mdl);
    }
    if (Backing->Mdl != NULL) {
        MmFreePagesFromMdl(Backing->Mdl);
        ExFreePool(Backing->Mdl);
    }
    if (Backing->PhysicalPages != NULL) {
        ExFreePoolWithTag(
            Backing->PhysicalPages, AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    RtlZeroMemory(Backing, sizeof(*Backing));
}

static PAGXW_KERNEL_ALLOCATION AgxwMemoryShadowBackingAt(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    ULONG index;

    if (Allocation == NULL || Allocation->Adapter == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Allocation->Adapter->AllocationFallbackRecords;
    for (index = 0u;
         records != NULL &&
         index < Allocation->Adapter->AllocationFallbackRecordCapacity;
         index++) {
        if (records[index].State == 2u &&
            records[index].Allocation == Allocation &&
            records[index].PageIndex == PageIndex)
            return &records[index].Backing;
    }
    return NULL;
}

static PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackAtLocked(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    ULONG index;

    if (Allocation == NULL || Allocation->Adapter == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Allocation->Adapter->AllocationFallbackRecords;
    for (index = 0u;
         records != NULL &&
         index < Allocation->Adapter->AllocationFallbackRecordCapacity;
         index++) {
        if (records[index].State == 2u &&
            records[index].Allocation == Allocation &&
            records[index].PageIndex == PageIndex)
            return &records[index];
    }
    return NULL;
}

static ULONG AgxwMemoryShadowLookupBucket(
    const AGXW_ADAPTER *Adapter, uint64_t PhysicalAddress)
{
    uint64_t page = PhysicalAddress >> NTASI_AGX_BO_UAT_PAGE_SHIFT;

    return (ULONG)((page ^ (page >> 17) ^ (page >> 37)) &
                   (Adapter->AllocationShadowLookupCapacity - 1u));
}

static NTSTATUS AgxwMemoryShadowBackingAllocate(
    SIZE_T Size, BOOLEAN Cached, PAGXW_KERNEL_ALLOCATION Backing)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS skip;
    MEMORY_CACHING_TYPE cache_type = Cached ? MmCached : MmWriteCombined;
    SIZE_T pfn_count;
    SIZE_T uat_page_count;
    SIZE_T converted = 0u;
    uint32_t attempt;

    if (Backing == NULL || Size == 0u || Size > MAXULONG ||
        (Size & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        PAGE_SHIFT > NTASI_AGX_BO_UAT_PAGE_SHIFT) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Backing, sizeof(*Backing));
    pfn_count = Size / PAGE_SIZE;
    uat_page_count = Size / NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (pfn_count == 0u || uat_page_count == 0u ||
        uat_page_count > MAXSIZE_T / sizeof(*Backing->PhysicalPages)) {
        return STATUS_INTEGER_OVERFLOW;
    }
    Backing->PhysicalPages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        uat_page_count * sizeof(*Backing->PhysicalPages),
        AGXW_ALLOCATION_SHADOW_POOL_TAG);
    if (Backing->PhysicalPages == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    low.QuadPart = 0;
    high.QuadPart = 0x0000ffffffffffffull;
    skip.QuadPart = NTASI_AGX_BO_UAT_PAGE_SIZE;
    for (attempt = 0u; attempt < AGXW_ALLOCATION_SHADOW_RETRIES;
         attempt++) {
        Backing->Mdl = MmAllocatePagesForMdlEx(
            low, high, skip, Size, cache_type,
            MM_ALLOCATE_FULLY_REQUIRED |
                MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
        if (Backing->Mdl == NULL) {
            continue;
        }
        if (MmGetMdlByteCount(Backing->Mdl) == Size &&
            ntasi_agx_bo_pfns_to_uat_pages(
                (const uint64_t *)MmGetMdlPfnArray(Backing->Mdl),
                pfn_count, PAGE_SHIFT, 48u, Backing->PhysicalPages,
                uat_page_count, &converted) ==
                NTASI_AGX_BO_BACKING_OK &&
            converted == uat_page_count) {
            break;
        }
        MmFreePagesFromMdl(Backing->Mdl);
        ExFreePool(Backing->Mdl);
        Backing->Mdl = NULL;
    }
    if (Backing->Mdl == NULL) {
        AgxwMemoryShadowBackingRelease(Backing);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Backing->CpuAddress = MmMapLockedPagesSpecifyCache(
        Backing->Mdl, KernelMode, cache_type, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (Backing->CpuAddress == NULL) {
        AgxwMemoryShadowBackingRelease(Backing);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Backing->CpuAddress, Size);
    Backing->PageCount = uat_page_count;
    Backing->Size = Size;
    Backing->CacheType = cache_type;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwGetAllocationPagingPlan(
    PAGXW_ADAPTER Adapter,
    HANDLE AllocationHandle,
    struct agxw_allocation_plan *Plan)
{
    const AGXW_ALLOCATION *allocation;

    if (Plan == NULL) {
        return FALSE;
    }
    RtlZeroMemory(Plan, sizeof(*Plan));
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL) {
        return FALSE;
    }
    *Plan = allocation->Plan;
    return TRUE;
}

/* VidMm's MAP_APERTURE_SEGMENT MDL is callback-scoped: it commonly disappears
 * before the GPU completes. Keep an independent MDL *description* of the
 * still-resident allocation PFNs for each bound native page. We do not lock,
 * unlock, allocate, or free the underlying pages; VidMm residency owns them.
 * The alias is released before the corresponding UAT binding is discarded. */
static VOID AgxwMemorySourceAliasRelease(
    PAGXW_ALLOCATION_SOURCE_ALIAS Alias)
{
    PMDL mdl;
    PVOID reserved;

    if (Alias == NULL) {
        return;
    }
    mdl = Alias->Mdl;
    reserved = Alias->ReservedAddress;
    if (Alias->CpuAddress != NULL && mdl != NULL && reserved != NULL)
        MmUnmapReservedMapping(
            Alias->CpuAddress, AGXW_ALLOCATION_ALIAS_MAPPING_TAG, mdl);
    if (mdl != NULL)
        mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Alias, sizeof(*Alias));
    Alias->Mdl = mdl;
    Alias->ReservedAddress = reserved;
}

static BOOLEAN AgxwMemorySourceAliasMatches(
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    PPFN_NUMBER pfns;
    SIZE_T subpage;

    if (Alias == NULL || Alias->Mdl == NULL ||
        Alias->CpuAddress == NULL || SourcePa == NULL) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Alias->Mdl);
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        if ((uint64_t)pfns[subpage] !=
            (SourcePa[subpage] >> PAGE_SHIFT)) {
            return FALSE;
        }
    }
    return TRUE;
}

static NTSTATUS AgxwMemorySourceAliasBind(
    const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_ALLOCATION_SOURCE_ALIAS Alias)
{
    MEMORY_CACHING_TYPE cache_type;
    PPFN_NUMBER pfns;
    SIZE_T subpage;

    if (Allocation == NULL || SourcePa == NULL || Alias == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Alias->Mdl == NULL || Alias->ReservedAddress == NULL ||
        Alias->CpuAddress != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        if ((SourcePa[subpage] & (PAGE_SIZE - 1u)) != 0u ||
            (SourcePa[subpage] >> 48) != 0u) {
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }
    pfns = MmGetMdlPfnArray(Alias->Mdl);
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        pfns[subpage] = (PFN_NUMBER)(SourcePa[subpage] >> PAGE_SHIFT);
    }
    Alias->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    cache_type = Allocation->Plan.cached != 0u
                     ? MmCached : MmWriteCombined;
    Alias->CpuAddress = MmMapLockedPagesWithReservedMapping(
        Alias->ReservedAddress, AGXW_ALLOCATION_ALIAS_MAPPING_TAG,
        Alias->Mdl, cache_type);
    if (Alias->CpuAddress == NULL) {
        AgxwMemorySourceAliasRelease(Alias);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

/* Gather is deliberately separate from publication.  The paging path uses
 * the adapter-owned staging page to prove every source read before it changes
 * the live alias, shadow identity, shadow bytes, or accounting. */
static NTSTATUS AgxwMemoryGatherSourcePageLocked(
    PAGXW_ADAPTER Adapter,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    SIZE_T subpage;

    if (Adapter == NULL || SourcePa == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        MM_COPY_ADDRESS source;
        SIZE_T copied = 0u;
        NTSTATUS status;

        RtlZeroMemory(&source, sizeof(source));
        source.PhysicalAddress.QuadPart =
            (LONGLONG)SourcePa[subpage];
        status = MmCopyMemory(
            Adapter->AllocationShadowStaging + subpage * PAGE_SIZE,
            source, PAGE_SIZE, MM_COPY_MEMORY_PHYSICAL, &copied);
        if (!NT_SUCCESS(status) || copied != PAGE_SIZE) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowSyncFailures);
            return NT_SUCCESS(status) ? STATUS_PARTIAL_COPY : status;
        }
    }
    return STATUS_SUCCESS;
}

static VOID AgxwMemoryPublishStagedShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    PAGXW_KERNEL_ALLOCATION backing =
        AgxwMemoryShadowBackingAt(Allocation, PageIndex);
    NT_ASSERT(backing != NULL && backing->CpuAddress != NULL &&
              backing->Mdl != NULL);
    RtlCopyMemory(
        backing->CpuAddress,
        Adapter->AllocationShadowStaging,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeFlushIoBuffers(backing->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyInBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
}

static NTSTATUS AgxwMemoryCopySourceToShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_KERNEL_ALLOCATION backing;
    NTSTATUS status;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount) {
        return STATUS_INVALID_PARAMETER;
    }
    record = AgxwMemoryFallbackAtLocked(Allocation, PageIndex);
    if (record == NULL)
        return STATUS_NOT_FOUND;
    backing = &record->Backing;
    if (backing->CpuAddress == NULL ||
        backing->Mdl == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    page = &record->Page;
    if (page->bound == 0u || page->source_count !=
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (page->gpu_dirty != 0u) {
        return STATUS_SUCCESS;
    }
    status = AgxwMemoryGatherSourcePageLocked(Adapter, page->source_pa);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    AgxwMemoryPublishStagedShadowPageLocked(
        Adapter, Allocation, PageIndex);
    return STATUS_SUCCESS;
}

/* DeviceLock must be held (every caller holds it; it also guards
 * ApertureMappings).  Authoritative "VidMm still owns these source pages for
 * us" test that the self-referential AgxwMemorySourceAliasMatches cannot give:
 * every source subpage PA must still be reachable through a LIVE, non-Dummy
 * aperture mapping for THIS allocation.  When VidMm reclaims an allocation it
 * detaches the aperture first (AgxwUnmapApertureSegment replaces the range with
 * a Dummy mapping) before the backing pages are freed and recycled, so a source
 * PA that no longer appears in any live mapping is a page the driver must never
 * write -- doing so is the completion-time 16 KiB write-after-free that
 * bugchecks 0x133 once the pages have been recycled into user page tables. */
static BOOLEAN AgxwAllocationSourcePagesMapped(
    const AGXW_ADAPTER *Adapter, const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL || SourcePa == NULL ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL) {
        return FALSE;
    }
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        PFN_NUMBER want = (PFN_NUMBER)(SourcePa[subpage] >> PAGE_SHIFT);
        BOOLEAN found = FALSE;
        ULONG index;

        for (index = 0u;
             index < Adapter->ApertureMappingCapacity && !found; index++) {
            const AGXW_APERTURE_MAPPING *mapping =
                &Adapter->ApertureMappings[index];
            AGXW_ALLOCATION *mapped_allocation;
            SIZE_T aperture_page;

            if (!mapping->InUse || mapping->Dummy ||
                mapping->NumberOfPages == 0u ||
                mapping->OffsetInPages > Adapter->AperturePageCount ||
                mapping->NumberOfPages >
                    Adapter->AperturePageCount - mapping->OffsetInPages) {
                continue;
            }
            /* The callback MDL is borrowed from VidMm and is not a durable
             * completion-time object. Compare canonical allocation identity
             * and the PFN snapshot captured by MAP_APERTURE_SEGMENT instead. */
            mapped_allocation = AgxwAllocationFromDriverHandle(
                mapping->Allocation, (PAGXW_ADAPTER)Adapter);
            if (mapped_allocation != Allocation)
                continue;
            for (aperture_page = mapping->OffsetInPages;
                 aperture_page < mapping->OffsetInPages +
                                     mapping->NumberOfPages;
                 aperture_page++) {
                if (Adapter->AperturePagePfns[aperture_page] == want) {
                    found = TRUE;
                    break;
                }
            }
        }
        if (!found) {
            return FALSE;
        }
    }
    return TRUE;
}

static NTSTATUS AgxwMemoryCopyShadowBytesToSourcePageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    PAGXW_KERNEL_ALLOCATION backing;
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount) {
        return STATUS_INVALID_PARAMETER;
    }
    record = AgxwMemoryFallbackAtLocked(Allocation, PageIndex);
    if (record == NULL)
        return STATUS_NOT_FOUND;
    backing = &record->Backing;
    if (backing->CpuAddress == NULL ||
        backing->Mdl == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    page = &record->Page;
    if (page->bound == 0u ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    alias = &record->Alias;
    if (alias->Mdl == NULL ||
        alias->CpuAddress == NULL ||
        !AgxwMemorySourceAliasMatches(alias, page->source_pa)) {
        return STATUS_NOT_FOUND;
    }
    KeFlushIoBuffers(backing->Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    for (subpage = 0u; subpage < page->source_count; subpage++) {
        RtlCopyMemory(
            (PUCHAR)alias->CpuAddress + subpage * PAGE_SIZE,
            (PUCHAR)backing->CpuAddress + subpage * PAGE_SIZE,
            PAGE_SIZE);
    }
    KeFlushIoBuffers(alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyOutBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMemoryCopyShadowToSourcePageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    struct ntasi_agx_bo_shadow_page *page;
    NTSTATUS status;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return STATUS_INVALID_PARAMETER;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(Allocation, PageIndex);

        if (record == NULL)
            return STATUS_SUCCESS;
        page = &record->Page;
    }
    if (page->bound == 0u || page->gpu_dirty == 0u ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return STATUS_SUCCESS;
    }
    status = AgxwMemoryCopyShadowBytesToSourcePageLocked(
        Adapter, Allocation, PageIndex);
    if (!NT_SUCCESS(status))
        return status;
    if (ntasi_agx_bo_shadow_complete_copy_out(page) !=
        NTASI_AGX_BO_BACKING_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
    return STATUS_SUCCESS;
}

/* Pure leaf preflight.  In particular, this function must never allocate an
 * alias, bind/unbind a shadow, copy memory, or update shadow counters.  VidMm
 * retries a refused paging buffer, so even one such side effect turns a stable
 * semantic refusal into unbounded memory traffic.
 *
 * A naturally contiguous, aligned 4x4-KiB source group is already one legal
 * AGX 16-KiB leaf.  Return that encoding directly and reserve the native
 * shadow bridge for the only case that needs it: otherwise valid but
 * physically discontiguous Windows pages. */
static NTSTATUS AgxwValidateOneAllocationShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex,
    const struct agxw_dxgk_pte Source[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    uint64_t DriverProtection, BOOLEAN *Valid,
    BOOLEAN *Direct, uint64_t *EncodedPte)
{
    struct ntasi_agx_uat_prot first_protection;
    BOOLEAN valid;
    uint64_t ignored;
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL || Source == NULL ||
        Valid == NULL || Direct == NULL || EncodedPte == NULL ||
        PageIndex >= Allocation->ShadowPageCount) {
        if (Adapter != NULL) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 172);
        }
        return STATUS_INVALID_PARAMETER;
    }
    *Valid = FALSE;
    *Direct = FALSE;
    *EncodedPte = 0u;
    valid = Source[0].valid != 0u;
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        if ((Source[subpage].valid != 0u) != valid) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 173);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }
    if ((DriverProtection & ~(uint64_t)AGXW_VAPROT_ALL) != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 165);
        return STATUS_INVALID_PARAMETER;
    }
    if (!valid) {
        if (agxw_pte_group_coalesce(
                Source, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                DriverProtection, &ignored) != 0 || ignored != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 177);
            return STATUS_INVALID_PARAMETER;
        }
        *Valid = FALSE;
        *Direct = TRUE;
        return STATUS_SUCCESS;
    }

    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        if (Source[subpage].zero != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 161);
            return STATUS_INVALID_PARAMETER;
        }
        if (Source[subpage].physical_adapter_index != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 162);
            return STATUS_INVALID_PARAMETER;
        }
        if (Source[subpage].segment != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 163);
            return STATUS_INVALID_PARAMETER;
        }
        if (Source[subpage].large_page != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 164);
            return STATUS_INVALID_PARAMETER;
        }
        if ((DriverProtection & AGXW_VAPROT_WRITE_ONLY) != 0u &&
            Source[subpage].read_only != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 166);
            return STATUS_INVALID_PARAMETER;
        }
        if ((DriverProtection & AGXW_VAPROT_USC) != 0u &&
            Source[subpage].no_execute != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 167);
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (agxw_pte_prot_from_dxgk(
            &Source[0], DriverProtection, &first_protection) != 0) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 168);
        return STATUS_INVALID_PARAMETER;
    }
    for (subpage = 1u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        struct ntasi_agx_uat_prot protection;

        if (agxw_pte_prot_from_dxgk(
                &Source[subpage], DriverProtection, &protection) != 0) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 178);
            return STATUS_INVALID_PARAMETER;
        }
        if (protection.os != first_protection.os ||
            protection.ap != first_protection.ap ||
            protection.uxn != first_protection.uxn ||
            protection.pxn != first_protection.pxn ||
            protection.attridx != first_protection.attridx ||
            protection.sh != first_protection.sh ||
            protection.ng != first_protection.ng) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 179);
            return STATUS_INVALID_PARAMETER;
        }
    }
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        if (Source[subpage].page_address == 0u ||
            (Source[subpage].page_address & (PAGE_SIZE - 1u)) != 0u ||
            (Source[subpage].page_address >> 48) != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 183);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }

    *Valid = TRUE;
    if (agxw_pte_group_coalesce(
            Source, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            DriverProtection, EncodedPte) == 0) {
        *Direct = TRUE;
        return STATUS_SUCCESS;
    }

    /* All semantic and attribute checks succeeded; only physical contiguity
     * failed. Commit may now allocate one native page and encode its PA. */
    *EncodedPte = 0u;
    *Direct = FALSE;
    return STATUS_SUCCESS;
}

#if 0 /* Superseded by sparse-record identity classification. */
static BOOLEAN AgxwMemoryShadowPageMatches(
    const struct ntasi_agx_bo_shadow_page *Page,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    SIZE_T subpage;

    if (Page == NULL || SourcePa == NULL || Page->bound == 0u ||
        Page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return FALSE;
    }
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        if (Page->source_pa[subpage] != SourcePa[subpage]) {
            return FALSE;
        }
    }
    return TRUE;
}

static NTSTATUS AgxwMemoryRetireShadowBindingLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    struct ntasi_agx_bo_shadow_page *page =
        &Allocation->ShadowPages[PageIndex];
    PAGXW_ALLOCATION_SOURCE_ALIAS alias =
        &Allocation->SourceAliases[PageIndex];
    PAGXW_KERNEL_ALLOCATION backing =
        AgxwMemoryShadowBackingAt(Allocation, PageIndex);
    uint64_t physical =
        backing != NULL && backing->PhysicalPages != NULL
            ? backing->PhysicalPages[0]
            : 0u;
    NTSTATUS status;

    if (InterlockedCompareExchange(
            &alias->SubmissionWriterCount, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }
    if (InterlockedCompareExchange(
            &record->DisplayReferenceCount, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }
    if (page->bound == 0u) {
        AgxwMemorySourceAliasRelease(alias);
        AgxwMemoryShadowBackingRelease(backing);
        return STATUS_SUCCESS;
    }
    if (page->gpu_dirty != 0u) {
        status = AgxwMemoryCopyShadowToSourcePageLocked(
            Adapter, Allocation, PageIndex);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 174);
            return status;
        }
    }
    if (ntasi_agx_bo_shadow_unbind(page) != NTASI_AGX_BO_BACKING_OK) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 175);
        return STATUS_INVALID_DEVICE_STATE;
    }
    AgxwMemorySourceAliasRelease(alias);
    if (!NT_SUCCESS(AgxwMemoryShadowLookupRemoveLocked(
            Adapter, Allocation, PageIndex, physical))) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    AgxwMemoryShadowBackingRelease(backing);
    (VOID)InterlockedDecrement(&Adapter->AllocationShadowBoundPages);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareOneAllocationShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex,
    const struct agxw_dxgk_pte Source[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    uint64_t DriverProtection, uint64_t *EncodedPte)
{
    struct ntasi_agx_bo_shadow_page *page;
    struct ntasi_agx_bo_shadow_page next_page;
    struct agxw_dxgk_pte synthetic[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    AGXW_KERNEL_ALLOCATION prepared_backing;
    AGXW_ALLOCATION_SOURCE_ALIAS prepared_alias;
    PAGXW_ALLOCATION_SOURCE_ALIAS active_alias;
    PAGXW_KERNEL_ALLOCATION active_backing;
    BOOLEAN valid;
    BOOLEAN direct;
    BOOLEAN alias_matches;
    BOOLEAN was_bound;
    BOOLEAN backing_prepared = FALSE;
    PAGXW_SHADOW_LOOKUP_ENTRY prepared_lookup = NULL;
    uint64_t encoded;
    SIZE_T subpage;
    NTSTATUS status;

    if (EncodedPte == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *EncodedPte = 0u;
    status = AgxwValidateOneAllocationShadowPageLocked(
        Adapter, Allocation, PageIndex, Source, DriverProtection,
        &valid, &direct, &encoded);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    /* Invalid leaves and directly representable valid leaves need no shadow.
     * Retire a prior fallback binding only after the new leaf was completely
     * validated.  Dirty output is copied to its old canonical source first. */
    if (!valid || direct) {
        if (Allocation->ShadowPages != NULL ||
            Allocation->SourceAliases != NULL) {
            if (Allocation->ShadowPages == NULL ||
                Allocation->SourceAliases == NULL) {
                return STATUS_INVALID_DEVICE_STATE;
            }
            status = AgxwMemoryRetireShadowBindingLocked(
                Adapter, Allocation, PageIndex);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
        if (valid) {
            (VOID)InterlockedIncrement(&Adapter->ZcLeaf4KValidCount);
        }
        *EncodedPte = encoded;
        return STATUS_SUCCESS;
    }

    if (Allocation->ShadowPages == NULL ||
        Allocation->SourceAliases == NULL ||
        Allocation->ShadowBackings == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    page = &Allocation->ShadowPages[PageIndex];
    active_alias = &Allocation->SourceAliases[PageIndex];
    active_backing = &Allocation->ShadowBackings[PageIndex];

    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        source_pa[subpage] = Source[subpage].page_address;
    }
    was_bound = page->bound != 0u;
    alias_matches = was_bound &&
        AgxwMemoryShadowPageMatches(page, source_pa) &&
        AgxwMemorySourceAliasMatches(active_alias, source_pa);
    if (alias_matches) {
        if (active_backing->PhysicalPages == NULL) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            synthetic[subpage] = Source[subpage];
            synthetic[subpage].page_address =
                active_backing->PhysicalPages[0] +
                (uint64_t)subpage * PAGE_SIZE;
            synthetic[subpage].segment = 0u;
        }
        if (agxw_pte_group_coalesce(
                synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                DriverProtection, &encoded) != 0) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 177);
            return STATUS_INVALID_PARAMETER;
        }
        /* A replay of the same valid UPDATE is an idempotent metadata hit.
         * Submit-time range synchronization refreshes CPU-owned contents. */
        if ((DriverProtection & AGXW_VAPROT_USC) != 0u &&
            page->cpu_authoritative == 0u &&
            ntasi_agx_bo_shadow_mark_cpu_authoritative(page) !=
                NTASI_AGX_BO_BACKING_OK) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 181);
            return STATUS_INVALID_DEVICE_STATE;
        }
        if ((DriverProtection & AGXW_VAPROT_USC) == 0u) {
            page->cpu_authoritative = 0u;
        }
        *EncodedPte = encoded;
        return STATUS_SUCCESS;
    }
    if (InterlockedCompareExchange(
            &active_alias->SubmissionWriterCount, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }

    RtlZeroMemory(&prepared_backing, sizeof(prepared_backing));
    if (active_backing->CpuAddress == NULL) {
        status = AgxwMemoryShadowBackingAllocate(
            (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE,
            Allocation->Plan.cached != 0u, &prepared_backing);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 184);
            return status;
        }
        backing_prepared = TRUE;
    }
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        PAGXW_KERNEL_ALLOCATION encode_backing =
            backing_prepared ? &prepared_backing : active_backing;

        synthetic[subpage] = Source[subpage];
        synthetic[subpage].page_address =
            encode_backing->PhysicalPages[0] +
            (uint64_t)subpage * PAGE_SIZE;
        synthetic[subpage].segment = 0u;
    }
    if (agxw_pte_group_coalesce(
            synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            DriverProtection, &encoded) != 0) {
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 177);
        return STATUS_INVALID_PARAMETER;
    }
    if (backing_prepared) {
        status = AgxwMemoryShadowLookupPublishLocked(
            Adapter, Allocation, PageIndex,
            prepared_backing.PhysicalPages[0], &prepared_lookup);
        if (!NT_SUCCESS(status)) {
            AgxwMemoryShadowBackingRelease(&prepared_backing);
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 186);
            return status;
        }
    }

    RtlZeroMemory(&prepared_alias, sizeof(prepared_alias));
    status = AgxwMemorySourceAliasCreate(
        Allocation, source_pa, &prepared_alias);
    if (!NT_SUCCESS(status)) {
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 182);
        return status;
    }
    status = AgxwMemoryGatherSourcePageLocked(Adapter, source_pa);
    if (!NT_SUCCESS(status)) {
        AgxwMemorySourceAliasRelease(&prepared_alias);
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 176);
        return status;
    }

    /* A dirty old identity stays authoritative until the replacement alias
     * and all replacement bytes are ready.  A failed copy-out leaves the old
     * binding intact; a later failure can at worst leave it clean, never lose
     * GPU output or publish a half-prepared replacement. */
    if (page->gpu_dirty != 0u) {
        status = AgxwMemoryCopyShadowToSourcePageLocked(
            Adapter, Allocation, PageIndex);
        if (!NT_SUCCESS(status)) {
            AgxwMemorySourceAliasRelease(&prepared_alias);
            if (prepared_lookup != NULL) {
                (VOID)AgxwMemoryShadowLookupRemoveLocked(
                    Adapter, Allocation, PageIndex,
                    prepared_backing.PhysicalPages[0]);
            }
            AgxwMemoryShadowBackingRelease(&prepared_backing);
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 174);
            return status;
        }
    }
    next_page = *page;
    next_page.cpu_authoritative = 0u;
    if (ntasi_agx_bo_shadow_bind(
            &next_page, source_pa, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            PAGE_SHIFT, 48u) != NTASI_AGX_BO_BACKING_OK) {
        AgxwMemorySourceAliasRelease(&prepared_alias);
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 175);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    if ((DriverProtection & AGXW_VAPROT_USC) != 0u &&
        next_page.cpu_authoritative == 0u &&
        ntasi_agx_bo_shadow_mark_cpu_authoritative(&next_page) !=
            NTASI_AGX_BO_BACKING_OK) {
        AgxwMemorySourceAliasRelease(&prepared_alias);
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 181);
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* No fallible work remains.  Publish bytes, alias, and identity while the
     * DeviceLock excludes submit/completion walkers. */
    if (backing_prepared) {
        *active_backing = prepared_backing;
        RtlZeroMemory(&prepared_backing, sizeof(prepared_backing));
    }
    AgxwMemoryPublishStagedShadowPageLocked(
        Adapter, Allocation, PageIndex);
    AgxwMemorySourceAliasRelease(active_alias);
    *active_alias = prepared_alias;
    RtlZeroMemory(&prepared_alias, sizeof(prepared_alias));
    *page = next_page;
    if (!was_bound) {
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowBoundPages);
    }
    *EncodedPte = encoded;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwValidateAllocationLeafShadowLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *Source,
    uint64_t DriverProtection, uint64_t *EncodedPte)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    BOOLEAN valid;
    BOOLEAN direct;
    SIZE_T page_index;

    if (allocation == NULL || Source == NULL || EncodedPte == NULL ||
        (AllocationOffset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        AllocationOffset > allocation->Plan.allocation_size ||
        NTASI_AGX_BO_UAT_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        if (Adapter != NULL) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 171);
        }
        return STATUS_INVALID_PARAMETER;
    }
    page_index = (SIZE_T)(AllocationOffset /
                              NTASI_AGX_BO_UAT_PAGE_SIZE);
    return AgxwValidateOneAllocationShadowPageLocked(
        Adapter, allocation, page_index, Source, DriverProtection,
        &valid, &direct, EncodedPte);
}

_Use_decl_annotations_
NTSTATUS AgxwPrepareAllocationLeafShadowLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *Source,
    uint64_t DriverProtection, uint64_t *EncodedPte)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    SIZE_T page_index;

    if (allocation == NULL || Source == NULL || EncodedPte == NULL ||
        (AllocationOffset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        AllocationOffset > allocation->Plan.allocation_size ||
        NTASI_AGX_BO_UAT_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        if (Adapter != NULL) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 171);
        }
        return STATUS_INVALID_PARAMETER;
    }
    page_index = (SIZE_T)(AllocationOffset /
                              NTASI_AGX_BO_UAT_PAGE_SIZE);
    return AgxwPrepareOneAllocationShadowPageLocked(
        Adapter, allocation, page_index, Source, DriverProtection,
        EncodedPte);
}

_Use_decl_annotations_
NTSTATUS AgxwPrepareAllocationLeafShadow64KLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *Source,
    uint64_t DriverProtection, uint64_t *EncodedPtes)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    SIZE_T first_page;
    SIZE_T native_page;

    if (allocation == NULL || Source == NULL || EncodedPtes == NULL ||
        (AllocationOffset & (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        AllocationOffset > allocation->Plan.allocation_size ||
        AGXW_WDDM_LARGE_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    first_page = (SIZE_T)(AllocationOffset /
                              NTASI_AGX_BO_UAT_PAGE_SIZE);
    for (native_page = 0u;
         native_page < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
         native_page++) {
        struct agxw_dxgk_pte group[
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        SIZE_T subpage;
        NTSTATUS status;

        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
             subpage++) {
            group[subpage] = *Source;
            if (Source->valid != 0u) {
                group[subpage].page_address =
                    Source->page_address +
                    native_page * NTASI_AGX_BO_UAT_PAGE_SIZE +
                    subpage * PAGE_SIZE;
            }
        }
        status = AgxwPrepareOneAllocationShadowPageLocked(
            Adapter, allocation, first_page + native_page, group,
            DriverProtection, &EncodedPtes[native_page]);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    return STATUS_SUCCESS;
}
#endif

enum agxw_leaf_transaction_action {
    AGXW_LEAF_TRANSACTION_DIRECT = 1,
    AGXW_LEAF_TRANSACTION_REPLAY = 2,
    AGXW_LEAF_TRANSACTION_REPLACE = 3
};

typedef struct _AGXW_LEAF_TRANSACTION_PAGE {
    AGXW_ALLOCATION *Allocation;
    SIZE_T PageIndex;
    enum agxw_leaf_transaction_action Action;
    uint64_t DriverProtection;
    uint64_t EncodedPte;
    BOOLEAN Valid;
    BOOLEAN WasBound;
    BOOLEAN OldDirty;
    PAGXW_ALLOCATION_FALLBACK_RECORD OldRecord;
    PAGXW_ALLOCATION_FALLBACK_RECORD PreparedRecord;
} AGXW_LEAF_TRANSACTION_PAGE, *PAGXW_LEAF_TRANSACTION_PAGE;

struct _AGXW_ALLOCATION_LEAF_TRANSACTION {
    PAGXW_ADAPTER Adapter;
    uint32_t PageCount;
    AGXW_LEAF_TRANSACTION_PAGE Page[1];
};

_Use_decl_annotations_
VOID AgxwAbortAllocationLeafTransactionLocked(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction)
{
    PAGXW_ADAPTER adapter;
    uint32_t index;

    if (Transaction == NULL)
        return;
    adapter = Transaction->Adapter;
    for (index = 0u; index < Transaction->PageCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            Transaction->Page[index].PreparedRecord;

        if (record != NULL) {
            AgxwMemorySourceAliasRelease(&record->Alias);
            RtlZeroMemory(&record->Page, sizeof(record->Page));
            RtlZeroMemory(&record->Lookup, sizeof(record->Lookup));
            (VOID)InterlockedExchange(
                &record->DisplayReferenceCount, 0);
            record->Allocation = NULL;
            record->PageIndex = 0u;
            record->State = 0u;
            (VOID)InterlockedDecrement(
                &adapter->AllocationFallbackInUse);
            Transaction->Page[index].PreparedRecord = NULL;
        }
    }
    RtlSecureZeroMemory(
        Transaction,
        FIELD_OFFSET(AGXW_ALLOCATION_LEAF_TRANSACTION, Page) +
            (SIZE_T)Transaction->PageCount *
                sizeof(AGXW_LEAF_TRANSACTION_PAGE));
    (VOID)InterlockedExchange(
        &adapter->AllocationLeafTransactionInUse, 0);
}

static NTSTATUS AgxwLeafTransactionValidateOldBindingLocked(
    PAGXW_ADAPTER Adapter, const AGXW_LEAF_TRANSACTION_PAGE *Plan)
{
    AGXW_ALLOCATION *allocation = Plan->Allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record = Plan->OldRecord;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    PAGXW_KERNEL_ALLOCATION backing;
    AGXW_ALLOCATION *owner;
    SIZE_T owner_page;

    if (!Plan->WasBound)
        return STATUS_SUCCESS;
    if (record == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    page = &record->Page;
    alias = &record->Alias;
    backing = &record->Backing;
    if (InterlockedCompareExchange(
            &alias->SubmissionWriterCount, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }
    if (backing->PhysicalPages == NULL || backing->CpuAddress == NULL ||
        backing->Mdl == NULL ||
        !NT_SUCCESS(AgxwFindAllocationShadowPhysicalLocked(
            Adapter, backing->PhysicalPages[0], &owner, &owner_page)) ||
        owner != allocation || owner_page != Plan->PageIndex) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!Plan->OldDirty)
        return STATUS_SUCCESS;
    if (!AgxwAllocationSourcePagesMapped(
            Adapter, allocation, page->source_pa) ||
        alias->Mdl == NULL || alias->CpuAddress == NULL ||
        !AgxwMemorySourceAliasMatches(alias, page->source_pa)) {
        return STATUS_NOT_FOUND;
    }
    return STATUS_SUCCESS;
}

static PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackReserveLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records =
        (PAGXW_ALLOCATION_FALLBACK_RECORD)
            Adapter->AllocationFallbackRecords;
    ULONG index;
    LONG in_use;
    LONG high_water;

    for (index = 0u;
         records != NULL && index < Adapter->AllocationFallbackRecordCapacity;
         index++) {
        if (records[index].State != 0u)
            continue;
        records[index].State = 1u;
        records[index].Allocation = Allocation;
        records[index].PageIndex = PageIndex;
        in_use = InterlockedIncrement(&Adapter->AllocationFallbackInUse);
        do {
            high_water = InterlockedCompareExchange(
                &Adapter->AllocationFallbackHighWater, 0, 0);
            if (in_use <= high_water)
                break;
        } while (InterlockedCompareExchange(
                     &Adapter->AllocationFallbackHighWater,
                     in_use, high_water) != high_water);
        return &records[index];
    }
    (VOID)InterlockedIncrement(&Adapter->AllocationFallbackExhaustions);
    return NULL;
}

_Use_decl_annotations_
NTSTATUS AgxwInitializeAllocationFallbackPool(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    SIZE_T records_size;
    SIZE_T transaction_size;
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Adapter->AllocationFallbackRecords != NULL ||
        Adapter->AllocationLeafTransactionStorage != NULL)
        return STATUS_INVALID_PARAMETER;
    records_size = (SIZE_T)AGXW_ALLOCATION_FALLBACK_CAPACITY *
                   sizeof(*records);
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, records_size,
        AGXW_ALLOCATION_FALLBACK_TAG);
    if (records == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(records, records_size);
    Adapter->AllocationFallbackRecords = records;
    Adapter->AllocationFallbackRecordCapacity =
        AGXW_ALLOCATION_FALLBACK_CAPACITY;
    for (index = 0u; index < AGXW_ALLOCATION_FALLBACK_CAPACITY; index++) {
        ULONG prior;

        status = AgxwMemoryShadowBackingAllocate(
            (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE, TRUE,
            &records[index].Backing);
        if (!NT_SUCCESS(status))
            break;
        /* Every reserve object is an embedded hash node.  Prove at adapter
         * start that its native backing PA is unique; BuildPagingBuffer can
         * then publish any reserved record without allocating a lookup node
         * or discovering a same-PA collision during its no-fail commit. */
        for (prior = 0u; prior < index; prior++) {
            if (records[prior].Backing.PhysicalPages[0] ==
                records[index].Backing.PhysicalPages[0]) {
                status = STATUS_OBJECT_NAME_COLLISION;
                break;
            }
        }
        if (!NT_SUCCESS(status))
            break;
        records[index].Alias.Mdl = IoAllocateMdl(
            NULL, NTASI_AGX_BO_UAT_PAGE_SIZE, FALSE, FALSE, NULL);
        if (records[index].Alias.Mdl == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        records[index].Alias.ReservedAddress = MmAllocateMappingAddress(
            NTASI_AGX_BO_UAT_PAGE_SIZE,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        if (records[index].Alias.ReservedAddress == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
    }
    transaction_size =
        FIELD_OFFSET(AGXW_ALLOCATION_LEAF_TRANSACTION, Page) +
        (SIZE_T)AGXW_PAGING_MAX_STAGED_ENTRIES *
            sizeof(AGXW_LEAF_TRANSACTION_PAGE);
    if (NT_SUCCESS(status)) {
        Adapter->AllocationLeafTransactionStorage = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, transaction_size,
            AGXW_ALLOCATION_FALLBACK_TAG);
        if (Adapter->AllocationLeafTransactionStorage == NULL)
            status = STATUS_INSUFFICIENT_RESOURCES;
        else
            Adapter->AllocationLeafTransactionStorageSize = transaction_size;
    }
    if (!NT_SUCCESS(status)) {
        AgxwDestroyAllocationFallbackPool(Adapter);
        return status;
    }
    (VOID)InterlockedExchange(
        &Adapter->AllocationFallbackCapacity,
        (LONG)AGXW_ALLOCATION_FALLBACK_CAPACITY);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackInUse, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackHighWater, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackExhaustions, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionInUse, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDestroyAllocationFallbackPool(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    ULONG index;

    if (Adapter == NULL)
        return;
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Adapter->AllocationFallbackRecords;
    for (index = 0u;
         records != NULL && index < Adapter->AllocationFallbackRecordCapacity;
         index++) {
        if (records[index].Alias.CpuAddress != NULL)
            AgxwMemorySourceAliasRelease(&records[index].Alias);
        if (records[index].Alias.ReservedAddress != NULL) {
            MmFreeMappingAddress(
                records[index].Alias.ReservedAddress,
                AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
            records[index].Alias.ReservedAddress = NULL;
        }
        if (records[index].Alias.Mdl != NULL) {
            records[index].Alias.Mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            IoFreeMdl(records[index].Alias.Mdl);
            records[index].Alias.Mdl = NULL;
        }
        AgxwMemoryShadowBackingRelease(&records[index].Backing);
    }
    if (records != NULL) {
        RtlSecureZeroMemory(
            records,
            (SIZE_T)Adapter->AllocationFallbackRecordCapacity *
                sizeof(*records));
        ExFreePoolWithTag(records, AGXW_ALLOCATION_FALLBACK_TAG);
    }
    if (Adapter->AllocationLeafTransactionStorage != NULL) {
        RtlSecureZeroMemory(
            Adapter->AllocationLeafTransactionStorage,
            Adapter->AllocationLeafTransactionStorageSize);
        ExFreePoolWithTag(
            Adapter->AllocationLeafTransactionStorage,
            AGXW_ALLOCATION_FALLBACK_TAG);
    }
    Adapter->AllocationFallbackRecords = NULL;
    Adapter->AllocationFallbackRecordCapacity = 0u;
    Adapter->AllocationLeafTransactionStorage = NULL;
    Adapter->AllocationLeafTransactionStorageSize = 0u;
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackCapacity, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackInUse, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionInUse, 0);
}

static VOID AgxwLeafTransactionCopyStagingToPrepared(
    PAGXW_ADAPTER Adapter, PAGXW_KERNEL_ALLOCATION Backing)
{
    RtlCopyMemory(
        Backing->CpuAddress, Adapter->AllocationShadowStaging,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeFlushIoBuffers(Backing->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
}

static BOOLEAN AgxwMemoryShadowLookupCanPublishLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    ULONG bucket;

    if (Adapter == NULL || PhysicalAddress == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u ||
        (PhysicalAddress & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    bucket = AgxwMemoryShadowLookupBucket(Adapter, PhysicalAddress);
    for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
         entry != NULL; entry = entry->Next) {
        if (entry->PhysicalAddress == PhysicalAddress)
            return FALSE;
    }
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwPrepareAllocationLeafTransactionLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *SourceGroups,
    uint32_t GroupCount, uint64_t DriverProtection,
    uint64_t *EncodedPtes,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    PAGXW_ALLOCATION_LEAF_TRANSACTION transaction;
    SIZE_T transaction_size;
    uint32_t index;
    NTSTATUS status = STATUS_SUCCESS;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (Adapter == NULL || allocation == NULL || SourceGroups == NULL ||
        EncodedPtes == NULL || TransactionOut == NULL || GroupCount == 0u ||
        (AllocationOffset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)GroupCount >
            UINT64_MAX / NTASI_AGX_BO_UAT_PAGE_SIZE ||
        AllocationOffset > allocation->Plan.allocation_size ||
        (uint64_t)GroupCount * NTASI_AGX_BO_UAT_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    transaction_size =
        FIELD_OFFSET(AGXW_ALLOCATION_LEAF_TRANSACTION, Page) +
        (SIZE_T)GroupCount * sizeof(AGXW_LEAF_TRANSACTION_PAGE);
    if (transaction_size > Adapter->AllocationLeafTransactionStorageSize ||
        Adapter->AllocationLeafTransactionStorage == NULL ||
        InterlockedCompareExchange(
            &Adapter->AllocationLeafTransactionInUse, 1, 0) != 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    transaction = (PAGXW_ALLOCATION_LEAF_TRANSACTION)
        Adapter->AllocationLeafTransactionStorage;
    RtlZeroMemory(transaction, transaction_size);
    transaction->Adapter = Adapter;
    transaction->PageCount = GroupCount;

    /* Phase 1: validate and classify the complete request without allocating,
     * mapping, gathering source bytes, or touching live allocation state.  A
     * semantic failure in group N therefore makes retrying the request a true
     * zero-churn operation even if groups 0..N-1 need fallback storage. */
    for (index = 0u; index < GroupCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &transaction->Page[index];
        const struct agxw_dxgk_pte *source =
            &SourceGroups[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        PAGXW_ALLOCATION_FALLBACK_RECORD old_record;
        struct ntasi_agx_bo_shadow_page *page = NULL;
        PAGXW_ALLOCATION_SOURCE_ALIAS alias;
        PAGXW_KERNEL_ALLOCATION backing;
        struct agxw_dxgk_pte synthetic[
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        BOOLEAN direct;
        SIZE_T subpage;

        plan->Allocation = allocation;
        plan->PageIndex =
            (SIZE_T)(AllocationOffset / NTASI_AGX_BO_UAT_PAGE_SIZE) + index;
        plan->DriverProtection = DriverProtection;
        status = AgxwValidateOneAllocationShadowPageLocked(
            Adapter, allocation, plan->PageIndex, source,
            DriverProtection, &plan->Valid, &direct,
            &plan->EncodedPte);
        if (!NT_SUCCESS(status))
            goto fail;
        old_record = AgxwMemoryFallbackAtLocked(
            allocation, plan->PageIndex);
        plan->OldRecord = old_record;
        if (old_record != NULL) {
            page = &old_record->Page;
            alias = &old_record->Alias;
            backing = &old_record->Backing;
            if (page->bound == 0u ||
                page->source_count !=
                    NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
                alias->Mdl == NULL || alias->CpuAddress == NULL ||
                backing->PhysicalPages == NULL ||
                backing->CpuAddress == NULL || backing->Mdl == NULL) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto fail;
            }
            plan->WasBound = page->bound != 0u;
            plan->OldDirty = page->gpu_dirty != 0u;
        }
        if (!plan->Valid || direct) {
            plan->Action = AGXW_LEAF_TRANSACTION_DIRECT;
            continue;
        }
        if (plan->WasBound) {
            BOOLEAN same = TRUE;

            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                source_pa[subpage] = source[subpage].page_address;
            }
            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                if (page->source_pa[subpage] !=
                    source[subpage].page_address) {
                    same = FALSE;
                }
            }
            if (same && AgxwMemorySourceAliasMatches(alias, source_pa)) {
                if (backing->PhysicalPages == NULL)
                    { status = STATUS_INVALID_DEVICE_STATE; goto fail; }
                for (subpage = 0u;
                     subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
                     subpage++) {
                    synthetic[subpage] = source[subpage];
                    synthetic[subpage].page_address =
                        backing->PhysicalPages[0] +
                        (uint64_t)subpage * PAGE_SIZE;
                    synthetic[subpage].segment = 0u;
                }
                if (agxw_pte_group_coalesce(
                        synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                        DriverProtection, &plan->EncodedPte) != 0) {
                    status = STATUS_INVALID_PARAMETER;
                    goto fail;
                }
                plan->Action = AGXW_LEAF_TRANSACTION_REPLAY;
                continue;
            }
        } else {
            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                source_pa[subpage] = source[subpage].page_address;
            }
        }
        plan->Action = AGXW_LEAF_TRANSACTION_REPLACE;
    }

    /* Phase 2: prove every live binding that commit will retire.  Writer
     * conflicts are reported before any fallback resource is consumed. */
    for (index = 0u; index < GroupCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &transaction->Page[index];

        if (plan->Action == AGXW_LEAF_TRANSACTION_REPLAY)
            continue;
        status = AgxwLeafTransactionValidateOldBindingLocked(Adapter, plan);
        if (!NT_SUCCESS(status))
            goto fail;
    }

    /* Phase 3: prepare every representational fallback.  These objects remain
     * transaction-private until commit; a failure releases all of them and
     * cannot publish a prefix of the update. */
    for (index = 0u; index < GroupCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &transaction->Page[index];
        const struct agxw_dxgk_pte *source =
            &SourceGroups[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        struct agxw_dxgk_pte synthetic[
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        SIZE_T subpage;

        if (plan->Action != AGXW_LEAF_TRANSACTION_REPLACE)
            continue;
        plan->PreparedRecord = AgxwMemoryFallbackReserveLocked(
            Adapter, allocation, plan->PageIndex);
        if (plan->PreparedRecord == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        RtlZeroMemory(
            &plan->PreparedRecord->Page,
            sizeof(plan->PreparedRecord->Page));
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            source_pa[subpage] = source[subpage].page_address;
        }
        if (ntasi_agx_bo_shadow_bind(
                &plan->PreparedRecord->Page, source_pa,
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                PAGE_SHIFT, 48u) != NTASI_AGX_BO_BACKING_OK) {
            status = STATUS_DATATYPE_MISALIGNMENT;
            goto fail;
        }
        if ((DriverProtection & AGXW_VAPROT_USC) != 0u &&
            ntasi_agx_bo_shadow_mark_cpu_authoritative(
                &plan->PreparedRecord->Page) !=
                NTASI_AGX_BO_BACKING_OK) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto fail;
        }
        if (!AgxwMemoryShadowLookupCanPublishLocked(
                Adapter,
                plan->PreparedRecord->Backing.PhysicalPages[0])) {
            status = STATUS_OBJECT_NAME_COLLISION;
            goto fail;
        }
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            synthetic[subpage] = source[subpage];
            synthetic[subpage].page_address =
                plan->PreparedRecord->Backing.PhysicalPages[0] +
                (uint64_t)subpage * PAGE_SIZE;
            synthetic[subpage].segment = 0u;
        }
        status = AgxwMemorySourceAliasBind(
            allocation, source_pa, &plan->PreparedRecord->Alias);
        if (!NT_SUCCESS(status))
            goto fail;
        status = AgxwMemoryGatherSourcePageLocked(Adapter, source_pa);
        if (!NT_SUCCESS(status))
            goto fail;
        AgxwLeafTransactionCopyStagingToPrepared(
            Adapter, &plan->PreparedRecord->Backing);
        if (agxw_pte_group_coalesce(
                synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                DriverProtection, &plan->EncodedPte) != 0) {
            status = STATUS_INVALID_PARAMETER;
            goto fail;
        }
    }
    for (index = 0u; index < GroupCount; index++)
        EncodedPtes[index] = transaction->Page[index].EncodedPte;
    *TransactionOut = transaction;
    return STATUS_SUCCESS;

fail:
    AgxwAbortAllocationLeafTransactionLocked(transaction);
    return status;
}

_Use_decl_annotations_
uint32_t AgxwAllocationLeafTransactionDirectValidCount(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction)
{
    uint32_t count = 0u;
    uint32_t index;

    if (Transaction == NULL)
        return 0u;
    for (index = 0u; index < Transaction->PageCount; index++) {
        if (Transaction->Page[index].Action ==
                AGXW_LEAF_TRANSACTION_DIRECT &&
            Transaction->Page[index].Valid)
            count++;
    }
    return count;
}

static VOID AgxwMemoryShadowLookupRemoveCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    PAGXW_SHADOW_LOOKUP_ENTRY *link;
    ULONG bucket = AgxwMemoryShadowLookupBucket(
        Adapter, Record->Lookup.PhysicalAddress);

    link = &Adapter->AllocationShadowLookupBuckets[bucket];
    while (*link != NULL && *link != &Record->Lookup)
        link = &(*link)->Next;
    if (*link == NULL || Adapter->AllocationShadowLookupCount == 0u) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575831u, (ULONG_PTR)Record,
            (ULONG_PTR)Record->Lookup.PhysicalAddress, 0u);
    }
    *link = Record->Lookup.Next;
    Adapter->AllocationShadowLookupCount--;
    RtlZeroMemory(&Record->Lookup, sizeof(Record->Lookup));
}

static VOID AgxwMemoryShadowLookupPublishCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry = &Record->Lookup;
    ULONG bucket = AgxwMemoryShadowLookupBucket(
        Adapter, Record->Backing.PhysicalPages[0]);

    RtlZeroMemory(entry, sizeof(*entry));
    entry->Allocation = Record->Allocation;
    entry->PageIndex = Record->PageIndex;
    entry->PhysicalAddress = Record->Backing.PhysicalPages[0];
    entry->Record = Record;
    Adapter->AllocationShadowLookupGeneration++;
    if (Adapter->AllocationShadowLookupGeneration == 0u)
        Adapter->AllocationShadowLookupGeneration++;
    entry->Generation = Adapter->AllocationShadowLookupGeneration;
    entry->Next = Adapter->AllocationShadowLookupBuckets[bucket];
    Adapter->AllocationShadowLookupBuckets[bucket] = entry;
    Adapter->AllocationShadowLookupCount++;
}

static VOID AgxwMemoryCopyShadowBytesCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    SIZE_T subpage;

    KeFlushIoBuffers(Record->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        RtlCopyMemory(
            (PUCHAR)Record->Alias.CpuAddress + subpage * PAGE_SIZE,
            (PUCHAR)Record->Backing.CpuAddress + subpage * PAGE_SIZE,
            PAGE_SIZE);
    }
    KeFlushIoBuffers(Record->Alias.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyOutBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
}

static VOID AgxwMemoryFallbackReleaseCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    AgxwMemorySourceAliasRelease(&Record->Alias);
    RtlZeroMemory(&Record->Page, sizeof(Record->Page));
    (VOID)InterlockedExchange(&Record->DisplayReferenceCount, 0);
    Record->Allocation = NULL;
    Record->PageIndex = 0u;
    Record->State = 0u;
    (VOID)InterlockedDecrement(&Adapter->AllocationFallbackInUse);
}

_Use_decl_annotations_
VOID AgxwCommitAllocationLeafTransactionLocked(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction)
{
    PAGXW_ADAPTER adapter;
    uint32_t index;

    if (Transaction == NULL || Transaction->Adapter == NULL)
        return;
    adapter = Transaction->Adapter;
    for (index = 0u; index < Transaction->PageCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &Transaction->Page[index];
        PAGXW_ALLOCATION_FALLBACK_RECORD old_record = plan->OldRecord;
        struct ntasi_agx_bo_shadow_page *page =
            old_record != NULL ? &old_record->Page : NULL;

        if (plan->Action == AGXW_LEAF_TRANSACTION_REPLAY) {
            page->cpu_authoritative =
                (plan->DriverProtection & AGXW_VAPROT_USC) != 0u ? 1u : 0u;
            continue;
        }
        if (plan->WasBound) {
            if (plan->OldDirty) {
                AgxwMemoryCopyShadowBytesCommittedLocked(
                    adapter, old_record);
                /* Phase 2 proved this exact live record is bound, dirty, and
                 * still has its canonical source alias.  Clearing the one
                 * ownership bit directly makes commit mechanically no-fail;
                 * calling the validating portable transition here would
                 * reintroduce a fallible operation after publication starts. */
                page->gpu_dirty = 0u;
                (VOID)InterlockedDecrement(
                    &adapter->AllocationShadowDirtyPages);
            }
            AgxwMemoryShadowLookupRemoveCommittedLocked(
                adapter, old_record);
            AgxwMemoryFallbackReleaseCommittedLocked(
                adapter, old_record);
        }
        if (plan->Action == AGXW_LEAF_TRANSACTION_DIRECT) {
            if (plan->WasBound) {
                (VOID)InterlockedDecrement(
                    &adapter->AllocationShadowBoundPages);
            }
            continue;
        }

        plan->PreparedRecord->State = 2u;
        AgxwMemoryShadowLookupPublishCommittedLocked(
            adapter, plan->PreparedRecord);
        plan->PreparedRecord = NULL;
        if (!plan->WasBound) {
            (VOID)InterlockedIncrement(
                &adapter->AllocationShadowBoundPages);
        }
        (VOID)InterlockedExchangeAdd64(
            &adapter->AllocationShadowCopyInBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    }
    AgxwAbortAllocationLeafTransactionLocked(Transaction);
}

/* DeviceLock is held. The physical address came from the exact VM's live UAT
 * leaf, whose PTE names one driver-owned native shadow. Matching that leaf is
 * the coherency ownership proof: it avoids the old adapter-global sweep that
 * copied every process (several GiB over a short DWM run) and could later
 * copy unrelated GPU output back over CPU-owned pages. */
static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    ULONG bucket;
    uint64_t page_base;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || AllocationOut == NULL || PageIndexOut == NULL ||
        PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    page_base = PhysicalAddress &
                ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    bucket = AgxwMemoryShadowLookupBucket(Adapter, page_base);
    for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
         entry != NULL && entry->PhysicalAddress != page_base;
         entry = entry->Next) {
    }
    if (entry == NULL)
        return STATUS_NOT_FOUND;
    if (!AgxwAllocationValid(entry->Allocation, Adapter) ||
        entry->PageIndex >= entry->Allocation->ShadowPageCount ||
        entry->Record == NULL ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)->State != 2u ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)->Allocation !=
            entry->Allocation ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)->PageIndex !=
            entry->PageIndex ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)
                ->Backing.PhysicalPages == NULL ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)
                ->Backing.PhysicalPages[0] != page_base) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    *AllocationOut = entry->Allocation;
    *PageIndexOut = entry->PageIndex;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSyncAllocationShadowPhysicalForGpuLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress)
{
    AGXW_ALLOCATION *allocation;
    SIZE_T page_index;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalAddress, &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        if (record == NULL || record->Page.bound == 0u)
            return STATUS_INVALID_DEVICE_STATE;
        if (record->Page.gpu_dirty != 0u)
            return STATUS_SUCCESS;
    }
    return AgxwMemoryCopySourceToShadowPageLocked(
        Adapter, allocation, page_index);
}

_Use_decl_annotations_
NTSTATUS AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress)
{
    AGXW_ALLOCATION *allocation;
    struct ntasi_agx_bo_shadow_page *page;
    SIZE_T page_index;
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalAddress, &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        if (record == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        page = &record->Page;
    }
    if (page->bound == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (page->gpu_dirty != 0u || page->cpu_authoritative != 0u)
        return STATUS_SUCCESS;
    if (ntasi_agx_bo_shadow_mark_gpu_dirty(page) !=
        NTASI_AGX_BO_BACKING_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (VOID)InterlockedIncrement(&Adapter->AllocationShadowDirtyPages);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwValidateSubmissionShadowReferenceLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference,
    struct ntasi_agx_bo_shadow_page **PageOut)
{
    AGXW_ALLOCATION *allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_KERNEL_ALLOCATION backing;
    uint64_t physical;

    if (PageOut != NULL)
        *PageOut = NULL;
    if (Adapter == NULL || Reference == NULL || PageOut == NULL ||
        Reference->Allocation == NULL || Reference->PhysicalAddress == 0u)
        return STATUS_INVALID_PARAMETER;
    allocation = Reference->Allocation;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        Reference->PageIndex >= allocation->ShadowPageCount ||
        InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) <= 0)
        return STATUS_INVALID_DEVICE_STATE;
    record = AgxwMemoryFallbackAtLocked(
        allocation, Reference->PageIndex);
    if (record == NULL || record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != Reference->PageIndex ||
        record->Lookup.PhysicalAddress != Reference->PhysicalAddress ||
        record->Lookup.Generation != Reference->Generation)
        return STATUS_RETRY;
    backing = &record->Backing;
    if (backing->PhysicalPages == NULL || backing->CpuAddress == NULL ||
        backing->Mdl == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    physical = backing->PhysicalPages[0];
    if (physical != Reference->PhysicalAddress)
        return STATUS_INVALID_DEVICE_STATE;
    page = &record->Page;
    if (page->bound == 0u ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
        RtlCompareMemory(
            page->source_pa, Reference->SourcePa,
            sizeof(Reference->SourcePa)) != sizeof(Reference->SourcePa))
        return STATUS_INVALID_DEVICE_STATE;
    *PageOut = page;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwReferenceAllocationShadowPhysicalForSubmissionLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    AGXW_ALLOCATION *allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    SIZE_T page_index;
    LONG references;
    NTSTATUS status;

    if (Reference != NULL)
        RtlZeroMemory(Reference, sizeof(*Reference));
    if (Adapter == NULL || Reference == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalAddress, &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    record = AgxwMemoryFallbackAtLocked(allocation, page_index);
    if (record == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    page = &record->Page;
    if (page->bound == 0u ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    references = InterlockedIncrement(&allocation->SubmissionReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(&allocation->SubmissionReferenceCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    Reference->Allocation = allocation;
    Reference->PageIndex = page_index;
    Reference->PhysicalAddress = record->Backing.PhysicalPages[0];
    if (record->Lookup.Allocation != allocation ||
        record->Lookup.PhysicalAddress != Reference->PhysicalAddress ||
        record->Lookup.Generation == 0u) {
        (VOID)InterlockedDecrement(&allocation->SubmissionReferenceCount);
        RtlZeroMemory(Reference, sizeof(*Reference));
        return STATUS_INVALID_DEVICE_STATE;
    }
    Reference->Generation = record->Lookup.Generation;
    RtlCopyMemory(
        Reference->SourcePa, page->source_pa,
        sizeof(Reference->SourcePa));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDereferenceAllocationShadowForSubmissionLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || Reference == NULL ||
        Reference->Allocation == NULL)
        return;
    allocation = Reference->Allocation;
    if (AgxwAllocationValid(allocation, Adapter) &&
        Reference->GpuWriteOwned == 0u &&
        InterlockedDecrement(&allocation->SubmissionReferenceCount) < 0) {
        (VOID)InterlockedExchange(
            &allocation->SubmissionReferenceCount, 0);
    }
    RtlSecureZeroMemory(Reference, sizeof(*Reference));
}

_Use_decl_annotations_
NTSTATUS AgxwValidateAllocationShadowReferenceForSubmissionLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference)
{
    struct ntasi_agx_bo_shadow_page *page;

    return AgxwValidateSubmissionShadowReferenceLocked(
        Adapter, Reference, &page);
}

_Use_decl_annotations_
NTSTATUS AgxwMarkAllocationShadowReferenceGpuDirtyLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    LONG writers;
    NTSTATUS status = AgxwValidateSubmissionShadowReferenceLocked(
        Adapter, Reference, &page);

    if (!NT_SUCCESS(status))
        return status;
    if (Reference->Finalized != 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (Reference->GpuWriteOwned != 0u)
        return STATUS_SUCCESS;
    if (page->cpu_authoritative != 0u)
        return STATUS_SUCCESS;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(
                Reference->Allocation, Reference->PageIndex);

        if (record == NULL)
            return STATUS_RETRY;
        alias = &record->Alias;
    }
    writers = InterlockedIncrement(&alias->SubmissionWriterCount);
    if (writers <= 0) {
        (VOID)InterlockedDecrement(&alias->SubmissionWriterCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    if (page->gpu_dirty == 0u &&
        ntasi_agx_bo_shadow_mark_gpu_dirty(page) !=
            NTASI_AGX_BO_BACKING_OK) {
        (VOID)InterlockedDecrement(&alias->SubmissionWriterCount);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (writers == 1)
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowDirtyPages);
    Reference->GpuWriteOwned = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwFinalizeAllocationShadowReferenceLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference,
    BOOLEAN CopyOut)
{
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    PAGXW_KERNEL_ALLOCATION backing;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    SIZE_T subpage;
    LONG writers;
    NTSTATUS status;

    if (Reference->Finalized != 0u)
        return STATUS_SUCCESS;
    status = AgxwValidateSubmissionShadowReferenceLocked(
        Adapter, Reference, &page);
    if (!NT_SUCCESS(status))
        return status;
    if (Reference->GpuWriteOwned == 0u)
        return page->cpu_authoritative != 0u ? STATUS_SUCCESS :
                                               STATUS_INVALID_DEVICE_STATE;
    record = AgxwMemoryFallbackAtLocked(
        Reference->Allocation, Reference->PageIndex);
    if (record == NULL)
        return STATUS_RETRY;
    alias = &record->Alias;
    backing = &record->Backing;
    if (CopyOut) {
        if (!AgxwAllocationSourcePagesMapped(
                Adapter, Reference->Allocation, Reference->SourcePa)) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowStaleCopyOuts);
            (VOID)InterlockedExchange(
                &Adapter->AllocationShadowStaleLastPaLow,
                (LONG)(uint32_t)Reference->SourcePa[0]);
            (VOID)InterlockedExchange(
                &Adapter->AllocationShadowStaleLastPaHigh,
                (LONG)(uint32_t)(Reference->SourcePa[0] >> 32));
            return STATUS_RETRY;
        }
        if (alias->Mdl == NULL || alias->CpuAddress == NULL ||
            !AgxwMemorySourceAliasMatches(alias, Reference->SourcePa))
            return STATUS_NOT_FOUND;
        KeFlushIoBuffers(
            backing->Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            RtlCopyMemory(
                (PUCHAR)alias->CpuAddress + subpage * PAGE_SIZE,
                (PUCHAR)backing->CpuAddress + subpage * PAGE_SIZE,
                PAGE_SIZE);
        }
        KeFlushIoBuffers(alias->Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyOutBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    }
    writers = InterlockedDecrement(&alias->SubmissionWriterCount);
    if (writers < 0) {
        (VOID)InterlockedExchange(&alias->SubmissionWriterCount, 0);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (writers == 0 && page->gpu_dirty != 0u) {
        if (ntasi_agx_bo_shadow_complete_copy_out(page) !=
            NTASI_AGX_BO_BACKING_OK) {
            (VOID)InterlockedIncrement(&alias->SubmissionWriterCount);
            return STATUS_INVALID_DEVICE_STATE;
        }
        (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
    }
    Reference->GpuWriteOwned = 0u;
    Reference->Finalized = 1u;
    if (InterlockedDecrement(
            &Reference->Allocation->SubmissionReferenceCount) < 0) {
        (VOID)InterlockedExchange(
            &Reference->Allocation->SubmissionReferenceCount, 0);
        return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwCopyAllocationShadowReferenceForCpuLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    NTSTATUS status = AgxwFinalizeAllocationShadowReferenceLocked(
        Adapter, Reference, TRUE);

    if (!NT_SUCCESS(status))
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowSyncFailures);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    return AgxwFinalizeAllocationShadowReferenceLocked(
        Adapter, Reference, FALSE);
}

_Use_decl_annotations_
NTSTATUS AgxwSyncAllocationsForCpuLocked(
    PAGXW_ADAPTER Adapter, BOOLEAN LastOutstandingSubmission)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    ULONG record_index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!LastOutstandingSubmission) {
        /* Not the final outstanding submission: later submissions may still
         * write these pages through the GPU, so the shadow stays authoritative
         * and the CPU copy-out defers to the final completion.  This MUST be a
         * successful no-op -- returning a failure here makes the dispatch caller
         * cancel the scheduler completion notification and retry forever, so
         * AcceptedSubmissionCount never falls and the (serialized) node wedges.
         * (0.1.157 regression; the UTM/asahi contract delivers each completion
         * unconditionally and treats a deferred copy-out as a skip, not error.) */
        return STATUS_SUCCESS;
    }
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Adapter->AllocationFallbackRecords;
    for (record_index = 0u;
         records != NULL &&
         record_index < Adapter->AllocationFallbackRecordCapacity;
         record_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = &records[record_index];
        NTSTATUS status;

        if (record->State != 2u)
            continue;
        if (!AgxwAllocationValid(record->Allocation, Adapter))
            return STATUS_INVALID_DEVICE_STATE;
        if (record->Page.gpu_dirty == 0u)
            continue;
        /* Ownership proof before the shadow->source write-back. */
        if (!AgxwAllocationSourcePagesMapped(
                Adapter, record->Allocation,
                record->Page.source_pa)) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowStaleCopyOuts);
            (VOID)InterlockedExchange(
                &Adapter->AllocationShadowStaleLastPaLow,
                (LONG)(uint32_t)record->Page.source_pa[0]);
            (VOID)InterlockedExchange(
                &Adapter->AllocationShadowStaleLastPaHigh,
                (LONG)(uint32_t)(record->Page.source_pa[0] >> 32));
            continue;
        }
        status = AgxwMemoryCopyShadowToSourcePageLocked(
            Adapter, record->Allocation, record->PageIndex);
        if (status == STATUS_NOT_FOUND) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowSyncFailures);
            continue;
        }
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowSyncFailures);
            return status;
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSyncAllocationsToShadowLocked(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    ULONG record_index;

    /* Full-coverage source->shadow gather before a submit.  0.1.157 narrowed
     * submit-time syncing to only the plan-named ranges (CDM stream, USC/shader
     * first range, sampler/helper pages).  Everything a dispatch reaches
     * INDIRECTLY -- Mesa's root/descriptor/uniform BOs that hold the input and
     * output buffer GPU addresses, the input data, shader code past the first
     * synced range -- was left as stale zero-filled shadow, so the CDM walked a
     * valid stream into zeroed indirection and the GPU hung mid-dispatch with no
     * completion (vkcompute output stayed poison).  Restore full coverage: copy
     * every bound, non-gpu-dirty page of every live allocation into its 16 KiB
     * shadow so the GPU sees the CPU's current bytes.  gpu_dirty pages are the
     * GPU's own authoritative writes and are skipped (the copy helper also
     * guards this).  Runs under DeviceLock, which protects AllocationList. */
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Adapter->AllocationFallbackRecords;
    for (record_index = 0u;
         records != NULL &&
         record_index < Adapter->AllocationFallbackRecordCapacity;
         record_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = &records[record_index];
        NTSTATUS status;

        if (record->State != 2u)
            continue;
        if (!AgxwAllocationValid(record->Allocation, Adapter))
            return STATUS_INVALID_DEVICE_STATE;
            /* Only fully-bound pages have a gathered 4x4 KiB source set; an
             * unbound or partially-bound page has nothing to gather yet. */
        if (record->Page.bound == 0u ||
            record->Page.source_count !=
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
            record->Page.gpu_dirty != 0u)
            continue;
        status = AgxwMemoryCopySourceToShadowPageLocked(
            Adapter, record->Allocation, record->PageIndex);
        if (!NT_SUCCESS(status)) {
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationShadowSyncFailures);
            return status;
        }
        (VOID)InterlockedIncrement(
            &Adapter->AllocationShadowFullSyncPages);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwAcquireAllocationShadowSubmission(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER timeout;
    NTSTATUS status;
    ULONG attempts = 0u;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    timeout.QuadPart = AGXW_ALLOCATION_SHADOW_WAIT_100NS;
    for (;;) {
        if (Adapter->Stopping) {
            return STATUS_DEVICE_REMOVED;
        }
        if (KeReadStateEvent(
                &Adapter->AllocationShadowSubmissionEvent) == 0) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowGateWaitCount);
        }
        status = KeWaitForSingleObject(
            &Adapter->AllocationShadowSubmissionEvent, Executive,
            KernelMode, FALSE, &timeout);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (InterlockedCompareExchange(
                &Adapter->AllocationShadowSubmissionOwned, 1, 0) == 0) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowGateAcquireCount);
            if (InterlockedCompareExchange(
                    &Adapter->AllocationShadowGateHighWater, 0, 0) < 1) {
                (VOID)InterlockedExchange(
                    &Adapter->AllocationShadowGateHighWater, 1);
            }
            return STATUS_SUCCESS;
        }
        /* Bound the acquire.  If a prior submission's GPU work never completes
         * it pins ownership forever; without a cap this loop blocks every later
         * submit at PASSIVE on dxgkrnl's scheduler thread and wedges the
         * serialized node (and the whole guest -- observed while iterating the
         * compute-execution stall).  Fail the DDI after a bounded interval so
         * the system stays live and re-triggering no longer needs a hardware
         * reboot.  Only a genuine wait timeout counts toward the cap; a signaled
         * event lost to a CAS race just retries. */
        if (status == STATUS_TIMEOUT &&
            ++attempts >= AGXW_ALLOCATION_SHADOW_WAIT_MAX_ATTEMPTS) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowSubmissionTimeouts);
            return STATUS_IO_TIMEOUT;
        }
    }
}

_Use_decl_annotations_
VOID AgxwReleaseAllocationShadowSubmission(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    if (InterlockedExchange(
            &Adapter->AllocationShadowSubmissionOwned, 0) != 0) {
        (VOID)KeSetEvent(
            &Adapter->AllocationShadowSubmissionEvent, IO_NO_INCREMENT,
            FALSE);
    }
}

_Use_decl_annotations_
BOOLEAN AgxwCopyAllocationShadowToBufferLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    PVOID Destination, SIZE_T Length)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    SIZE_T required_pages;
    SIZE_T page_index;
    BOOLEAN has_cpu_pages = FALSE;
    BOOLEAN has_gpu_pages = FALSE;

    if (allocation == NULL || Destination == NULL || Length == 0u ||
        Length > allocation->Plan.allocation_size) {
        return FALSE;
    }
    required_pages =
        (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    for (page_index = 0u; page_index < required_pages; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);
        struct ntasi_agx_bo_shadow_page *page;
        PAGXW_KERNEL_ALLOCATION backing;

        if (record == NULL)
            return FALSE;
        page = &record->Page;
        backing = &record->Backing;
        if (page->bound == 0u ||
            page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
            backing->CpuAddress == NULL || backing->Mdl == NULL) {
            return FALSE;
        }
        if (page->gpu_dirty != 0u)
            has_gpu_pages = TRUE;
        else
            has_cpu_pages = TRUE;
    }
    /* Lock2 and the aperture mapping write VidMm's source pages, while GPU
     * submissions write the native 16-KiB shadow.  A merely-bound page is not
     * evidence that the shadow is current.  For an entirely CPU-owned image,
     * let the display bridge take its existing direct aperture path: that is
     * one copy instead of gathering source->shadow and then shadow->DCP. */
    if (!has_gpu_pages) {
        return FALSE;
    }
    /* A mixed image must be assembled in the shadow: preserve GPU-dirty pages
     * there and gather every clean source-owned page before copying the single
     * coherent image to DCP. */
    if (has_cpu_pages) {
        for (page_index = 0u; page_index < required_pages; page_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                AgxwMemoryFallbackAtLocked(allocation, page_index);
            struct ntasi_agx_bo_shadow_page *page;
            NTSTATUS status;

            if (record == NULL)
                return FALSE;
            page = &record->Page;
            if (page->gpu_dirty != 0u)
                continue;
            status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, allocation, page_index);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationShadowSyncFailures);
                return FALSE;
            }
        }
    }
    for (page_index = 0u; page_index < required_pages; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);
        PAGXW_KERNEL_ALLOCATION backing;
        SIZE_T offset = page_index * NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T copy_size = Length - offset;

        if (record == NULL)
            return FALSE;
        backing = &record->Backing;
        if (copy_size > NTASI_AGX_BO_UAT_PAGE_SIZE)
            copy_size = NTASI_AGX_BO_UAT_PAGE_SIZE;
        KeFlushIoBuffers(backing->Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            (PUCHAR)Destination + offset, backing->CpuAddress, copy_size);
    }
    return TRUE;
}

/* DeviceLock is held at PASSIVE_LEVEL. PrimaryAddress is an aperture segment
 * offset, not an allocation-relative byte offset. Prove that every covered
 * page is still mapped to this canonical allocation, then copy from the PFNs
 * snapshotted while VidMm's MAP_APERTURE_SEGMENT MDL was valid. */
_Use_decl_annotations_
BOOLEAN AgxwCopyApertureAllocationToBufferLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t ApertureOffset, PVOID Destination, SIZE_T Length)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    SIZE_T first_page;
    SIZE_T first_byte;
    SIZE_T required_pages;
    SIZE_T covered_pages = 0u;
    SIZE_T copied_bytes = 0u;

    if (allocation == NULL || Destination == NULL || Length == 0u ||
        Length > allocation->Plan.allocation_size ||
        Adapter->AperturePagePfns == NULL ||
        Adapter->ApertureMappings == NULL ||
        ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        (uint64_t)Length >
            (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    first_page = (SIZE_T)(ApertureOffset / PAGE_SIZE);
    first_byte = (SIZE_T)(ApertureOffset & (PAGE_SIZE - 1u));
    if (Length > MAXSIZE_T - first_byte) {
        return FALSE;
    }
    required_pages =
        (first_byte + Length + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (required_pages == 0u || first_page > Adapter->AperturePageCount ||
        required_pages > Adapter->AperturePageCount - first_page) {
        return FALSE;
    }

    /* Preflight complete mapping ownership before touching the framebuffer.
     * Handles can be allocation- or open-allocation-specific, so compare the
     * canonical private allocation rather than raw handle values. */
    while (covered_pages < required_pages) {
        SIZE_T aperture_page = first_page + covered_pages;
        SIZE_T span = 0u;
        ULONG index;

        for (index = 0u; index < Adapter->ApertureMappingCapacity; index++) {
            PAGXW_APERTURE_MAPPING mapping =
                &Adapter->ApertureMappings[index];
            AGXW_ALLOCATION *mapped_allocation;
            SIZE_T relative;

            if (!mapping->InUse || mapping->Dummy ||
                aperture_page < mapping->OffsetInPages) {
                continue;
            }
            relative = aperture_page - mapping->OffsetInPages;
            if (relative >= mapping->NumberOfPages) {
                continue;
            }
            mapped_allocation = AgxwAllocationFromDriverHandle(
                mapping->Allocation, Adapter);
            if (mapped_allocation != allocation) {
                return FALSE;
            }
            span = mapping->NumberOfPages - relative;
            if (span > required_pages - covered_pages) {
                span = required_pages - covered_pages;
            }
            break;
        }
        if (span == 0u) {
            return FALSE;
        }
        while (span != 0u) {
            if (Adapter->AperturePagePfns[aperture_page] ==
                    AGXW_APERTURE_INVALID_PFN ||
                (uint64_t)Adapter->AperturePagePfns[aperture_page] >=
                    (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
                return FALSE;
            }
            aperture_page++;
            span--;
        }
        covered_pages = aperture_page - first_page;
    }

    KeMemoryBarrier();
    while (copied_bytes < Length) {
        uint64_t source_offset = ApertureOffset + copied_bytes;
        SIZE_T page_index = (SIZE_T)(source_offset / PAGE_SIZE);
        SIZE_T page_offset = (SIZE_T)(source_offset & (PAGE_SIZE - 1u));
        SIZE_T bytes = Length - copied_bytes;
        SIZE_T pages_in_chunk;
        SIZE_T page;
        MM_COPY_ADDRESS source;
        SIZE_T copied = 0u;
        NTSTATUS status;

        if (bytes > sizeof(Adapter->AllocationShadowStaging)) {
            bytes = sizeof(Adapter->AllocationShadowStaging);
        }
        pages_in_chunk =
            (page_offset + bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
        for (page = 1u; page < pages_in_chunk; page++) {
            if (Adapter->AperturePagePfns[page_index + page] !=
                Adapter->AperturePagePfns[page_index] + page) {
                bytes = page * PAGE_SIZE - page_offset;
                break;
            }
        }
        RtlZeroMemory(&source, sizeof(source));
        source.PhysicalAddress.QuadPart =
            (LONGLONG)(((uint64_t)Adapter->AperturePagePfns[page_index]
                        << PAGE_SHIFT) + page_offset);
        status = MmCopyMemory(
            Adapter->AllocationShadowStaging, source, bytes,
            MM_COPY_MEMORY_PHYSICAL, &copied);
        if (!NT_SUCCESS(status) || copied != bytes) {
            return FALSE;
        }
        RtlCopyMemory(
            (PUCHAR)Destination + copied_bytes,
            Adapter->AllocationShadowStaging, bytes);
        copied_bytes += bytes;
    }
    KeMemoryBarrier();
    return TRUE;
}

/* DeviceLock is held at PASSIVE_LEVEL. Build one exact AGX-visible native-page
 * vector for scanout. Direct 4-KiB groups retain their durable aperture-map
 * generation; fragmented groups retain the sparse fallback record/generation.
 * Phase 1 validates the complete range. Phase 2 performs only bounded counter
 * increments, so a refused request cannot leave a partial pin. */
_Use_decl_annotations_
NTSTATUS AgxwReferenceDisplayPhysicalPagesLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t ApertureOffset, SIZE_T Length,
    PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
    SIZE_T ReferenceCapacity, SIZE_T *ReferenceCount)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    SIZE_T native_count;
    SIZE_T native_index;

    if (ReferenceCount != NULL)
        *ReferenceCount = 0u;
    if (Adapter == NULL || allocation == NULL || References == NULL ||
        ReferenceCount == NULL || Length == 0u ||
        (ApertureOffset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        Length > allocation->Plan.allocation_size ||
        ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        (uint64_t)Length >
            (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    native_count =
        (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
            NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (native_count == 0u || native_count > ReferenceCapacity)
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(
        References,
        native_count * sizeof(*References));
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Adapter->AllocationFallbackRecords;

    for (native_index = 0u; native_index < native_count; native_index++) {
        PAGXW_DISPLAY_PHYSICAL_REFERENCE reference =
            &References[native_index];
        SIZE_T aperture_page =
            (SIZE_T)(ApertureOffset / PAGE_SIZE) +
            native_index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
        PAGXW_APERTURE_MAPPING found_mapping = NULL;
        PAGXW_ALLOCATION_FALLBACK_RECORD found_record = NULL;
        uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        ULONG mapping_index;
        ULONG record_index;
        SIZE_T subpage;

        if (aperture_page > Adapter->AperturePageCount ||
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES >
                Adapter->AperturePageCount - aperture_page)
            return STATUS_INVALID_PARAMETER;
        for (mapping_index = 0u;
             mapping_index < Adapter->ApertureMappingCapacity;
             mapping_index++) {
            PAGXW_APERTURE_MAPPING mapping =
                &Adapter->ApertureMappings[mapping_index];
            AGXW_ALLOCATION *mapped_allocation;
            SIZE_T relative;

            if (!mapping->InUse || mapping->Dummy ||
                mapping->Generation == 0u ||
                aperture_page < mapping->OffsetInPages)
                continue;
            relative = aperture_page - mapping->OffsetInPages;
            if (relative > mapping->NumberOfPages ||
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES >
                    mapping->NumberOfPages - relative)
                continue;
            mapped_allocation = AgxwAllocationFromDriverHandle(
                mapping->Allocation, Adapter);
            if (mapped_allocation != allocation)
                continue;
            if (found_mapping != NULL)
                return STATUS_INVALID_DEVICE_STATE;
            found_mapping = mapping;
        }
        if (found_mapping == NULL ||
            InterlockedCompareExchange(
                &found_mapping->DisplayReferenceCount, 0, 0) >= 0x7fffffffL)
            return STATUS_INVALID_DEVICE_STATE;
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            PFN_NUMBER pfn =
                Adapter->AperturePagePfns[aperture_page + subpage];

            if (pfn == AGXW_APERTURE_INVALID_PFN ||
                (uint64_t)pfn >=
                    (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
                return STATUS_INVALID_DEVICE_STATE;
            source_pa[subpage] = (uint64_t)pfn << PAGE_SHIFT;
        }
        for (record_index = 0u;
             records != NULL &&
             record_index < Adapter->AllocationFallbackRecordCapacity;
             record_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &records[record_index];

            if (record->State != 2u ||
                record->Allocation != allocation ||
                record->Page.bound == 0u ||
                record->Page.source_count !=
                    NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
                RtlCompareMemory(
                    record->Page.source_pa, source_pa,
                    sizeof(source_pa)) != sizeof(source_pa))
                continue;
            if (found_record != NULL)
                return STATUS_INVALID_DEVICE_STATE;
            found_record = record;
        }
        reference->Allocation = allocation;
        if (found_record != NULL) {
            if (found_record->Lookup.Allocation != allocation ||
                found_record->Lookup.Generation == 0u ||
                found_record->Backing.PhysicalPages == NULL ||
                InterlockedCompareExchange(
                    &found_record->DisplayReferenceCount, 0, 0) >=
                    0x7fffffffL)
                return STATUS_INVALID_DEVICE_STATE;
            reference->PhysicalAddress =
                found_record->Backing.PhysicalPages[0];
            reference->Generation = found_record->Lookup.Generation;
            reference->Record = found_record;
            reference->Fallback = 1u;
        } else {
            for (subpage = 1u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                if (source_pa[subpage] !=
                    source_pa[0] + subpage * PAGE_SIZE)
                    return STATUS_DATATYPE_MISALIGNMENT;
            }
            if ((source_pa[0] &
                 (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u)
                return STATUS_DATATYPE_MISALIGNMENT;
            reference->PhysicalAddress = source_pa[0];
            reference->Generation = found_mapping->Generation;
            reference->AperturePage = aperture_page;
        }
    }

    for (native_index = 0u; native_index < native_count; native_index++) {
        PAGXW_DISPLAY_PHYSICAL_REFERENCE reference =
            &References[native_index];

        if (reference->Fallback != 0u) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)reference->Record;

            (VOID)InterlockedIncrement(&record->DisplayReferenceCount);
        } else {
            ULONG mapping_index;

            for (mapping_index = 0u;
                 mapping_index < Adapter->ApertureMappingCapacity;
                 mapping_index++) {
                PAGXW_APERTURE_MAPPING mapping =
                    &Adapter->ApertureMappings[mapping_index];

                if (mapping->InUse &&
                    mapping->Generation == reference->Generation &&
                    reference->AperturePage >= mapping->OffsetInPages &&
                    reference->AperturePage - mapping->OffsetInPages <
                        mapping->NumberOfPages) {
                    (VOID)InterlockedIncrement(
                        &mapping->DisplayReferenceCount);
                    break;
                }
            }
        }
        reference->Retained = 1u;
    }
    *ReferenceCount = native_count;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDereferenceDisplayPhysicalPagesLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
    SIZE_T ReferenceCount)
{
    SIZE_T index;

    if (Adapter == NULL || References == NULL)
        return;
    for (index = 0u; index < ReferenceCount; index++) {
        PAGXW_DISPLAY_PHYSICAL_REFERENCE reference = &References[index];

        if (reference->Retained == 0u)
            continue;
        if (reference->Fallback != 0u) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)reference->Record;

            if (record != NULL && record->State == 2u &&
                record->Allocation == reference->Allocation &&
                record->Lookup.Generation == reference->Generation &&
                InterlockedDecrement(
                    &record->DisplayReferenceCount) < 0)
                (VOID)InterlockedExchange(
                    &record->DisplayReferenceCount, 0);
        } else {
            ULONG mapping_index;

            for (mapping_index = 0u;
                 mapping_index < Adapter->ApertureMappingCapacity;
                 mapping_index++) {
                PAGXW_APERTURE_MAPPING mapping =
                    &Adapter->ApertureMappings[mapping_index];

                if (mapping->InUse &&
                    mapping->Generation == reference->Generation &&
                    reference->AperturePage >= mapping->OffsetInPages &&
                    reference->AperturePage - mapping->OffsetInPages <
                        mapping->NumberOfPages) {
                    if (InterlockedDecrement(
                            &mapping->DisplayReferenceCount) < 0)
                        (VOID)InterlockedExchange(
                            &mapping->DisplayReferenceCount, 0);
                    break;
                }
            }
        }
        RtlSecureZeroMemory(reference, sizeof(*reference));
    }
}

_Use_decl_annotations_
BOOLEAN AgxwReferenceDisplayAllocation(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    PAGXW_DISPLAY_ALLOCATION_VIEW View)
{
    AGXW_ALLOCATION *allocation;
    LONG references;

    if (Adapter == NULL || AllocationHandle == NULL || View == NULL) {
        return FALSE;
    }
    RtlZeroMemory(View, sizeof(*View));
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL || !allocation->Describable ||
        !allocation->Plan.cpu_visible || allocation->Plan.vm_private ||
        allocation->Plan.allocation_size == 0u) {
        return FALSE;
    }
    /* dxgkrnl owns allocation/DDI serialization and guarantees hAllocation
     * remains live for the duration of SetVidPnSourceAddress. Publish our
     * additional retirement reference before queuing deferred scanout work;
     * DestroyAllocation checks the same interlocked count under DeviceLock. */
    references = InterlockedIncrement(&allocation->DisplayReferenceCount);
    if (references <= 0 || !AgxwAllocationValid(allocation, Adapter)) {
        (VOID)InterlockedDecrement(&allocation->DisplayReferenceCount);
        return FALSE;
    }
    View->Allocation = allocation;
    View->Size = allocation->Plan.allocation_size;
    View->Width = allocation->Width;
    View->Height = allocation->Height;
    View->Format = allocation->Format;
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwDereferenceDisplayAllocation(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation =
        (AGXW_ALLOCATION *)AllocationHandle;

    if (!AgxwAllocationValid(allocation, Adapter)) {
        return;
    }
    if (InterlockedDecrement(&allocation->DisplayReferenceCount) < 0) {
        (VOID)InterlockedExchange(
            &allocation->DisplayReferenceCount, 0);
    }
}

_Use_decl_annotations_
static NTSTATUS AgxwOpenAllocationImpl(
    HANDLE hDevice, const DXGKARG_OPENALLOCATION *pOpenAllocation)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter;
    AGXW_OPEN_ALLOCATION *open;
    AGXW_ALLOCATION *allocation;
    DXGKARGCB_GETHANDLEDATA get;
    DXGKARG_RELEASE_HANDLE release_handle = NULL;
    DXGKARGCB_RELEASEHANDLEDATA release;
    DXGK_OPENALLOCATIONINFO *info;

    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter == NULL || pOpenAllocation == NULL ||
        pOpenAllocation->NumAllocations !=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE ||
        pOpenAllocation->pOpenAllocation == NULL ||
        (pOpenAllocation->Flags.Value & ~0x3u) != 0u ||
        pOpenAllocation->SubresourceIndex != 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = device->Adapter;
    if (!AgxwMemoryAdapterReady(adapter) ||
        adapter->DxgkInterfaceSize <
            RTL_SIZEOF_THROUGH_FIELD(
                DXGKRNL_INTERFACE, DxgkCbReleaseHandleData) ||
        adapter->DxgkInterface.DxgkCbAcquireHandleData == NULL ||
        adapter->DxgkInterface.DxgkCbReleaseHandleData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    info = &pOpenAllocation->pOpenAllocation[0];
    if (info->hAllocation == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    info->hDeviceSpecificAllocation = NULL;

    open = (AGXW_OPEN_ALLOCATION *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*open), AGXW_OPEN_ALLOCATION_POOL_TAG);
    if (open == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(open, sizeof(*open));
    RtlZeroMemory(&get, sizeof(get));
    get.hObject = info->hAllocation;
    get.Type = DXGK_HANDLE_ALLOCATION;
    allocation = (AGXW_ALLOCATION *)
        adapter->DxgkInterface.DxgkCbAcquireHandleData(
            &get, &release_handle);
    if (release_handle == NULL ||
        !AgxwAllocationValid(allocation, adapter)) {
        if (release_handle != NULL) {
            RtlZeroMemory(&release, sizeof(release));
            release.ReleaseHandle = release_handle;
            release.Type = DXGK_HANDLE_ALLOCATION;
            adapter->DxgkInterface.DxgkCbReleaseHandleData(release);
        }
        ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
        return STATUS_INVALID_PARAMETER;
    }

    /* VM-private allocations may only receive the creator-device Open call.
     * A later Open is cross-device by definition and would make the ownership
     * guarantee unenforceable. */
    if (!pOpenAllocation->Flags.Create && allocation->Plan.vm_private) {
        RtlZeroMemory(&release, sizeof(release));
        release.ReleaseHandle = release_handle;
        release.Type = DXGK_HANDLE_ALLOCATION;
        adapter->DxgkInterface.DxgkCbReleaseHandleData(release);
        ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }

    AgxwMemoryLock(adapter);
    if (device->Magic != AGXW_DEVICE_MAGIC || device->Adapter != adapter ||
        !AgxwAllocationValid(allocation, adapter) ||
        allocation->OpenCount == MAXULONG ||
        device->OpenAllocationCount == MAXULONG) {
        AgxwMemoryUnlock(adapter);
        RtlZeroMemory(&release, sizeof(release));
        release.ReleaseHandle = release_handle;
        release.Type = DXGK_HANDLE_ALLOCATION;
        adapter->DxgkInterface.DxgkCbReleaseHandleData(release);
        ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    allocation->OpenCount++;
    device->OpenAllocationCount++;
    open->Magic = AGXW_OPEN_ALLOCATION_MAGIC;
    open->Adapter = adapter;
    open->Device = device;
    open->Allocation = allocation;
    open->RuntimeAllocation = info->hAllocation;
    open->ReadOnly = pOpenAllocation->Flags.ReadOnly ? TRUE : FALSE;
    AgxwMemoryUnlock(adapter);

    RtlZeroMemory(&release, sizeof(release));
    release.ReleaseHandle = release_handle;
    release.Type = DXGK_HANDLE_ALLOCATION;
    adapter->DxgkInterface.DxgkCbReleaseHandleData(release);

    info->hDeviceSpecificAllocation = open;
    /* These outputs only apply to a shared GDI-compatible linear allocation;
     * Aurora allocations are render-only and have no GDI subresource. */
    ((DXGKARG_OPENALLOCATION *)pOpenAllocation)->SubresourceOffset = 0u;
    ((DXGKARG_OPENALLOCATION *)pOpenAllocation)->Pitch = 0u;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwOpenAllocation(
    HANDLE hDevice, const DXGKARG_OPENALLOCATION *pOpenAllocation)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter = NULL;
    UINT32 flags = 0u;
    UINT32 count = 0u;
    UINT32 subresource = 0u;
    NTSTATUS status;

    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC) {
        adapter = device->Adapter;
    }
    if (pOpenAllocation != NULL) {
        flags = pOpenAllocation->Flags.Value;
        count = pOpenAllocation->NumAllocations;
        subresource = pOpenAllocation->SubresourceIndex;
    }
    status = AgxwOpenAllocationImpl(hDevice, pOpenAllocation);
    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.OpenCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenFlags, (LONG)flags);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenCount, (LONG)count);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenSubresource,
            (LONG)subresource);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenRuntimeHandle,
            pOpenAllocation != NULL &&
                    pOpenAllocation->pOpenAllocation != NULL && count != 0u
                ? (LONG)pOpenAllocation->pOpenAllocation[0].hAllocation
                : 0);
        AgxwWriteDisplayAllocationTrace(adapter);
        AgxwWriteAdmissionTrace(
            adapter->PhysicalDeviceObject, AGXW_ADMISSION_OPEN_ALLOCATION,
            flags, status, count, subresource,
            pOpenAllocation != NULL &&
                    pOpenAllocation->pOpenAllocation != NULL && count != 0u
                ? (UINT32)pOpenAllocation->pOpenAllocation[0].hAllocation
                : 0u);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwCloseAllocation(
    HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *pCloseAllocation)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter;
    AGXW_OPEN_ALLOCATION *open;

    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter == NULL || pCloseAllocation == NULL ||
        pCloseAllocation->NumAllocations !=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE ||
        pCloseAllocation->pOpenHandleList == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = device->Adapter;
    open = (AGXW_OPEN_ALLOCATION *)pCloseAllocation->pOpenHandleList[0];

    AgxwMemoryLock(adapter);
    if (open == NULL || open->Magic != AGXW_OPEN_ALLOCATION_MAGIC ||
        open->Adapter != adapter || open->Device != device ||
        !AgxwAllocationValid(open->Allocation, adapter) ||
        open->Allocation->OpenCount == 0u ||
        device->OpenAllocationCount == 0u) {
        AgxwMemoryUnlock(adapter);
        return STATUS_INVALID_PARAMETER;
    }
    open->Allocation->OpenCount--;
    device->OpenAllocationCount--;
    open->Magic = 0u;
    open->Adapter = NULL;
    open->Device = NULL;
    open->Allocation = NULL;
    AgxwMemoryUnlock(adapter);

    ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwCreateAllocationImpl(
    HANDLE hAdapter, DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    DXGK_ALLOCATIONINFO *info;
    const struct agxw_alloc_private *private_data;
    struct agxw_allocation_plan plan;
    AGXW_ALLOCATION *allocation;
    AGXW_RESOURCE *resource = NULL;
    SIZE_T shadow_pages;
    uint32_t standard_format;
    int result;

    if (adapter == NULL || pCreateAllocation == NULL ||
        pCreateAllocation->pAllocationInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwMemoryAdapterReady(adapter)) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((pCreateAllocation->Flags.Value & ~1u) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Contract v2 is deliberately one allocation per resource. Inspecting
     * pAllocationInfo[0] before checking the count would make a zero-count
     * request an out-of-bounds kernel read. */
    if (pCreateAllocation->NumAllocations !=
        AGXW_MAX_ALLOCATIONS_PER_RESOURCE) {
        return STATUS_INVALID_PARAMETER;
    }

    info = &pCreateAllocation->pAllocationInfo[0];
    private_data =
        (const struct agxw_alloc_private *)info->pPrivateDriverData;
    result = agxw_create_allocation_plan(
        (const struct agxw_resource_private *)
            pCreateAllocation->pPrivateDriverData,
        pCreateAllocation->PrivateDriverDataSize,
        pCreateAllocation->Flags.Resource ? 1u : 0u,
        pCreateAllocation->NumAllocations,
        private_data,
        info->PrivateDriverDataSize,
        &plan);
    if (result == AGXW_MEMORY_UNSUPPORTED) {
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    if (result != AGXW_MEMORY_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    allocation = (AGXW_ALLOCATION *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*allocation), AGXW_ALLOCATION_POOL_TAG);
    if (allocation == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(allocation, sizeof(*allocation));

    if (plan.allocation_size > (uint64_t)MAXULONG ||
        plan.allocation_size > (uint64_t)MAXSIZE_T) {
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    shadow_pages = (SIZE_T)(plan.allocation_size /
                                 NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (shadow_pages == 0u) {
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    allocation->ShadowPageCount = shadow_pages;

    if (pCreateAllocation->Flags.Resource) {
        resource = (AGXW_RESOURCE *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*resource), AGXW_RESOURCE_POOL_TAG);
        if (resource == NULL) {
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(resource, sizeof(*resource));
    }

    allocation->Magic = AGXW_ALLOCATION_MAGIC;
    allocation->Adapter = adapter;
    allocation->Resource = resource;
    allocation->Plan = plan;
    if (private_data->reserved != 0u &&
        agxw_standard_desc_unpack(private_data->reserved,
                                  &allocation->Width,
                                  &allocation->Height,
                                  &standard_format) == 0) {
        allocation->Format = (D3DDDIFORMAT)standard_format;
        allocation->Describable = TRUE;
    }

    if (resource != NULL) {
        resource->Magic = AGXW_RESOURCE_MAGIC;
        resource->Adapter = adapter;
        resource->Allocation = allocation;
    }

    AgxwMemoryLock(adapter);
    if (adapter->AllocationCount >= AGXW_MAX_ALLOCATIONS) {
        AgxwMemoryUnlock(adapter);
        if (resource != NULL) {
            ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
        }
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    allocation->Next = adapter->AllocationList;
    adapter->AllocationList = allocation;
    adapter->AllocationCount++;
    AgxwMemoryUnlock(adapter);

    /* WDDM 2.0 interprets this union as the compressed minimum/recommended
     * page sizes.  Writing Alignment=0x10000 encoded {4K,8K}; the live
     * callback therefore delivered non-contiguous 4K system PTEs which a
     * native 16K AGX leaf cannot represent.  Require and recommend a 64K
     * VidMm page, which the segment advertises and the paging path expands to
     * four physically contiguous native 16K UAT entries. */
    info->MinimumPageSize = AGXW_DXGK_PAGESIZE_64KB;
    info->RecommendedPageSize = AGXW_DXGK_PAGESIZE_64KB;
    info->Size = (SIZE_T)plan.allocation_size;
    info->PitchAlignedSize = 0;
    info->HintedBank.Value = 0;
    info->PreferredSegment.Value = 0;
    info->PreferredSegment.SegmentId0 = (UINT)plan.preferred_segment;
    info->PreferredSegment.Direction0 = 0;
    info->MmuSet = plan.supported_segment_set;
    info->SupportedWriteSegmentSet = plan.supported_segment_set;

    /* Stage 2 has no transfer/eviction implementation. Zero is intentional:
     * VidMm keeps the allocation resident rather than issuing a TRANSFER that
     * the current BuildPagingBuffer cannot perform. Stage 5 changes both in
     * the same patch; changing this field alone deadlocks paging. */
    info->EvictionSegmentSet = 0;
    info->PhysicalAdapterIndex = 0;
    info->FlagsWddm2.Value = 0;
    info->FlagsWddm2.CpuVisible = plan.cpu_visible;
    info->FlagsWddm2.Cached = plan.cached;
    /* This must be zero for the 64 KiB allocation-page contract above to take
     * effect. A set bit forces VidMm back to 4 KiB PFNs, which cannot be
     * folded safely into an AGX 16 KiB UAT leaf. */
    info->FlagsWddm2.DisableLargePageMapping =
        plan.disable_large_page_mapping;
    info->pAllocationUsageHint = NULL;
    info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    info->hAllocation = allocation;

    pCreateAllocation->hResource = resource;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwCreateAllocation(HANDLE hAdapter,
                              DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT32 flags = 0u;
    UINT32 count = 0u;
    UINT32 privateSizes = 0u;
    NTSTATUS status;

    if (pCreateAllocation != NULL) {
        flags = pCreateAllocation->Flags.Value;
        count = pCreateAllocation->NumAllocations;
        privateSizes = pCreateAllocation->PrivateDriverDataSize &
                       UINT32_C(0xffff);
        if (pCreateAllocation->pAllocationInfo != NULL && count != 0u) {
            privateSizes |=
                (pCreateAllocation->pAllocationInfo[0]
                     .PrivateDriverDataSize & UINT32_C(0xffff)) << 16;
        }
    }
    status = AgxwCreateAllocationImpl(hAdapter, pCreateAllocation);
    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.CreateCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateFlags, (LONG)flags);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateCount, (LONG)count);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreatePrivateSizes,
            (LONG)privateSizes);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateOutputSize,
            pCreateAllocation != NULL &&
                    pCreateAllocation->pAllocationInfo != NULL && count != 0u
                ? (LONG)pCreateAllocation->pAllocationInfo[0].Size
                : 0);
        AgxwWriteDisplayAllocationTrace(adapter);
        AgxwWriteAdmissionTrace(
            adapter->PhysicalDeviceObject,
            AGXW_ADMISSION_CREATE_ALLOCATION, flags, status, count,
            privateSizes,
            pCreateAllocation != NULL &&
                    pCreateAllocation->pAllocationInfo != NULL && count != 0u
                ? (UINT32)pCreateAllocation->pAllocationInfo[0].Size
                : 0u);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS AgxwDescribeAllocationImpl(
    CONST HANDLE hAdapter,
    DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_ALLOCATION *allocation;
    UINT width;
    UINT height;
    D3DDDIFORMAT format;

    if (adapter == NULL || pDescribeAllocation == NULL ||
        pDescribeAllocation->hAllocation == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }

    AgxwMemoryLock(adapter);
    allocation = AgxwAllocationFromDriverHandle(
        pDescribeAllocation->hAllocation, adapter);
    if (allocation == NULL || !allocation->Describable) {
        AgxwMemoryUnlock(adapter);
        return STATUS_INVALID_PARAMETER;
    }
    width = allocation->Width;
    height = allocation->Height;
    format = allocation->Format;
    AgxwMemoryUnlock(adapter);

    pDescribeAllocation->Width = width;
    pDescribeAllocation->Height = height;
    pDescribeAllocation->Format = format;
    pDescribeAllocation->MultisampleMethod.NumSamples = 1u;
    pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0u;
    pDescribeAllocation->RefreshRate.Numerator = 60u;
    pDescribeAllocation->RefreshRate.Denominator = 1u;
    pDescribeAllocation->PrivateDriverFormatAttribute = 0u;
    pDescribeAllocation->Rotation = D3DDDI_ROTATION_IDENTITY;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDescribeAllocation(
    CONST HANDLE hAdapter,
    DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    NTSTATUS status =
        AgxwDescribeAllocationImpl(hAdapter, pDescribeAllocation);

    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.DescribeCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeWidth,
            pDescribeAllocation != NULL
                ? (LONG)pDescribeAllocation->Width
                : 0);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeHeight,
            pDescribeAllocation != NULL
                ? (LONG)pDescribeAllocation->Height
                : 0);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeFormat,
            pDescribeAllocation != NULL
                ? (LONG)pDescribeAllocation->Format
                : 0);
        AgxwWriteDisplayAllocationTrace(adapter);
        AgxwWriteAdmissionTrace(
            adapter->PhysicalDeviceObject,
            AGXW_ADMISSION_DESCRIBE_ALLOCATION, 0u, status,
            pDescribeAllocation != NULL ? pDescribeAllocation->Width : 0u,
            pDescribeAllocation != NULL ? pDescribeAllocation->Height : 0u,
            pDescribeAllocation != NULL
                ? (UINT32)pDescribeAllocation->Format
                : 0u);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyAllocation(
    HANDLE hAdapter,
    const DXGKARG_DESTROYALLOCATION *pDestroyAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_ALLOCATION *allocation = NULL;
    AGXW_ALLOCATION **link;
    AGXW_RESOURCE *resource;

    if (adapter == NULL || pDestroyAllocation == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((pDestroyAllocation->Flags.Value & ~1u) != 0u ||
        pDestroyAllocation->NumAllocations >
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pDestroyAllocation->NumAllocations != 0u) {
        if (pDestroyAllocation->pAllocationList == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        allocation =
            (AGXW_ALLOCATION *)pDestroyAllocation->pAllocationList[0];
        if (!AgxwAllocationValid(allocation, adapter)) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    resource = (AGXW_RESOURCE *)pDestroyAllocation->hResource;
    if (resource != NULL && !AgxwResourceValid(resource, adapter)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pDestroyAllocation->Flags.DestroyResource && resource == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (resource != NULL && resource->Allocation != NULL &&
        resource->Allocation != allocation &&
        pDestroyAllocation->Flags.DestroyResource) {
        /* Never destroy a resource while its allocation still exists. */
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (allocation != NULL) {
        AgxwMemoryLock(adapter);
        if (allocation->OpenCount != 0u ||
            InterlockedCompareExchange(
                &allocation->DisplayReferenceCount, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &allocation->SubmissionReferenceCount, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &adapter->SubmissionPublicationInFlight, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &adapter->AllocationShadowSubmissionOwned, 0, 0) != 0) {
            AgxwMemoryUnlock(adapter);
            return STATUS_DEVICE_BUSY;
        }
        link = &adapter->AllocationList;
        while (*link != NULL && *link != allocation) {
            link = &(*link)->Next;
        }
        if (*link != allocation || adapter->AllocationCount == 0u) {
            AgxwMemoryUnlock(adapter);
            return STATUS_INVALID_DEVICE_STATE;
        }
        {
            PAGXW_ALLOCATION_FALLBACK_RECORD records =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)
                    adapter->AllocationFallbackRecords;
            ULONG record_index;

            /* Prove the complete registry set before removing its first
             * member, so allocation retirement is transactional. */
            for (record_index = 0u;
                 records != NULL &&
                 record_index < adapter->AllocationFallbackRecordCapacity;
                 record_index++) {
                PAGXW_ALLOCATION_FALLBACK_RECORD record =
                    &records[record_index];
                AGXW_ALLOCATION *owner;
                SIZE_T owner_page;

                if (record->State != 2u ||
                    record->Allocation != allocation)
                    continue;
                if (!NT_SUCCESS(AgxwFindAllocationShadowPhysicalLocked(
                        adapter, record->Backing.PhysicalPages[0], &owner,
                        &owner_page)) ||
                    owner != allocation || owner_page != record->PageIndex ||
                    InterlockedCompareExchange(
                        &record->Alias.SubmissionWriterCount, 0, 0) != 0 ||
                    InterlockedCompareExchange(
                        &record->DisplayReferenceCount, 0, 0) != 0) {
                    AgxwMemoryUnlock(adapter);
                    return STATUS_INVALID_DEVICE_STATE;
                }
            }
            for (record_index = 0u;
                 records != NULL &&
                 record_index < adapter->AllocationFallbackRecordCapacity;
                 record_index++) {
                PAGXW_ALLOCATION_FALLBACK_RECORD record =
                    &records[record_index];

                if (record->State != 2u ||
                    record->Allocation != allocation)
                    continue;
                AgxwMemoryShadowLookupRemoveCommittedLocked(
                    adapter, record);
                if (record->Page.bound != 0u) {
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationShadowBoundPages);
                }
                if (record->Page.gpu_dirty != 0u) {
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationShadowDirtyPages);
                }
                AgxwMemoryFallbackReleaseCommittedLocked(adapter, record);
            }
        }
        *link = allocation->Next;
        adapter->AllocationCount--;
        if (allocation->Resource != NULL &&
            AgxwResourceValid(allocation->Resource, adapter) &&
            allocation->Resource->Allocation == allocation) {
            allocation->Resource->Allocation = NULL;
        }
        allocation->Magic = 0;
        allocation->Adapter = NULL;
        allocation->Resource = NULL;
        allocation->Next = NULL;
        AgxwMemoryUnlock(adapter);
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
    }

    if (pDestroyAllocation->Flags.DestroyResource) {
        resource->Magic = 0;
        ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
    }
    return STATUS_SUCCESS;
}
