/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DxgkDdiCreateAllocation / DestroyAllocation.
 *
 * VidMm owns the Windows-visible physical backing. Apple UAT has a fixed
 * 16-KiB leaf while Windows can describe that leaf with four unrelated 4-KiB
 * PFNs, so each allocation also owns a native shadow made by the same
 * agx-bo-backing-core contract as AppleAgxGpu. BuildPagingBuffer binds source
 * PFNs to the shadow; submit/completion are the coherency boundaries.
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
#define AGXW_ALLOCATION_SHADOW_WAIT_100NS \
    (-(LONGLONG)5 * 1000 * 1000 * 10)
/* Cap the shadow-submission acquire so a never-completing GPU dispatch fails
 * the DDI (STATUS_IO_TIMEOUT) instead of wedging the node forever.  3 x 5s. */
#define AGXW_ALLOCATION_SHADOW_WAIT_MAX_ATTEMPTS 3u
/* AGX physical apertures never exceed 48 bits; matches AppleAgxWddmPaging.c
 * and the AGXW_SUBMIT_ variant in AppleAgxWddmSubmit.c. */
#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
#define AGXW_ALLOCATION_MAGIC    0x414c5847u /* 'GXLA' */
#define AGXW_RESOURCE_MAGIC      0x53525847u /* 'GXRS' */
#define AGXW_OPEN_ALLOCATION_MAGIC 0x4f415847u /* 'GXAO' */

typedef struct _AGXW_RESOURCE AGXW_RESOURCE;

typedef struct _AGXW_ALLOCATION_SOURCE_ALIAS {
    PMDL Mdl;
    PVOID CpuAddress;
} AGXW_ALLOCATION_SOURCE_ALIAS, *PAGXW_ALLOCATION_SOURCE_ALIAS;

struct _AGXW_ALLOCATION {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    AGXW_RESOURCE *Resource;
    PAGXW_ALLOCATION Next;
    struct agxw_allocation_plan Plan;
    AGXW_KERNEL_ALLOCATION ShadowBacking;
    struct ntasi_agx_bo_shadow_page *ShadowPages;
    PAGXW_ALLOCATION_SOURCE_ALIAS SourceAliases;
    SIZE_T ShadowPageCount;
    ULONG OpenCount;
    volatile LONG DisplayReferenceCount;
    UINT Width;
    UINT Height;
    D3DDDIFORMAT Format;
    BOOLEAN Describable;
};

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
    if (Alias == NULL) {
        return;
    }
    if (Alias->CpuAddress != NULL && Alias->Mdl != NULL) {
        MmUnmapLockedPages(Alias->CpuAddress, Alias->Mdl);
    }
    if (Alias->Mdl != NULL) {
        /* The PFN lock belongs to VidMm. Clearing our descriptive flag keeps
         * IoFreeMdl from looking like ownership of that lock to verifiers. */
        Alias->Mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        IoFreeMdl(Alias->Mdl);
    }
    RtlZeroMemory(Alias, sizeof(*Alias));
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

static NTSTATUS AgxwMemorySourceAliasCreate(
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
    RtlZeroMemory(Alias, sizeof(*Alias));
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        if ((SourcePa[subpage] & (PAGE_SIZE - 1u)) != 0u ||
            (SourcePa[subpage] >> 48) != 0u) {
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }
    Alias->Mdl = IoAllocateMdl(
        NULL, NTASI_AGX_BO_UAT_PAGE_SIZE, FALSE, FALSE, NULL);
    if (Alias->Mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    pfns = MmGetMdlPfnArray(Alias->Mdl);
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        pfns[subpage] = (PFN_NUMBER)(SourcePa[subpage] >> PAGE_SHIFT);
    }
    Alias->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    cache_type = Allocation->Plan.cached != 0u
                     ? MmCached : MmWriteCombined;
    Alias->CpuAddress = MmMapLockedPagesSpecifyCache(
        Alias->Mdl, KernelMode, cache_type, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (Alias->CpuAddress == NULL) {
        AgxwMemorySourceAliasRelease(Alias);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMemoryCopySourceToShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    struct ntasi_agx_bo_shadow_page *page;
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount ||
        Allocation->ShadowBacking.CpuAddress == NULL ||
        Allocation->ShadowBacking.Mdl == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    page = &Allocation->ShadowPages[PageIndex];
    if (page->bound == 0u || page->source_count !=
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (page->gpu_dirty != 0u) {
        return STATUS_SUCCESS;
    }
    for (subpage = 0u; subpage < page->source_count; subpage++) {
        MM_COPY_ADDRESS source;
        SIZE_T copied = 0u;
        NTSTATUS status;

        RtlZeroMemory(&source, sizeof(source));
        source.PhysicalAddress.QuadPart =
            (LONGLONG)page->source_pa[subpage];
        status = MmCopyMemory(
            Adapter->AllocationShadowStaging + subpage * PAGE_SIZE,
            source, PAGE_SIZE, MM_COPY_MEMORY_PHYSICAL, &copied);
        if (!NT_SUCCESS(status) || copied != PAGE_SIZE) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowSyncFailures);
            return NT_SUCCESS(status) ? STATUS_PARTIAL_COPY : status;
        }
    }
    RtlCopyMemory(
        (PUCHAR)Allocation->ShadowBacking.CpuAddress +
            PageIndex * NTASI_AGX_BO_UAT_PAGE_SIZE,
        Adapter->AllocationShadowStaging,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeFlushIoBuffers(Allocation->ShadowBacking.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyInBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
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
    HANDLE allocationHandle = (HANDLE)(ULONG_PTR)Allocation;
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL || SourcePa == NULL ||
        Adapter->ApertureMappings == NULL) {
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
            PPFN_NUMBER pfns;
            SIZE_T first;
            SIZE_T limit;
            SIZE_T mdl_page;

            if (!mapping->InUse || mapping->Dummy ||
                mapping->Mdl == NULL || mapping->NumberOfPages == 0u ||
                mapping->Allocation != allocationHandle) {
                continue;
            }
            pfns = MmGetMdlPfnArray(mapping->Mdl);
            first = (SIZE_T)mapping->MdlOffset;
            limit = first + mapping->NumberOfPages;
            for (mdl_page = first; mdl_page < limit; mdl_page++) {
                if (pfns[mdl_page] == want) {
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

static NTSTATUS AgxwMemoryCopyShadowToSourcePageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount ||
        Allocation->ShadowBacking.CpuAddress == NULL ||
        Allocation->ShadowBacking.Mdl == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    page = &Allocation->ShadowPages[PageIndex];
    if (page->bound == 0u || page->gpu_dirty == 0u ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return STATUS_SUCCESS;
    }
    if (Allocation->SourceAliases == NULL) {
        return STATUS_NOT_FOUND;
    }
    alias = &Allocation->SourceAliases[PageIndex];
    if (alias->Mdl == NULL ||
        alias->CpuAddress == NULL ||
        !AgxwMemorySourceAliasMatches(alias, page->source_pa)) {
        return STATUS_NOT_FOUND;
    }
    KeFlushIoBuffers(Allocation->ShadowBacking.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    for (subpage = 0u; subpage < page->source_count; subpage++) {
        RtlCopyMemory(
            (PUCHAR)alias->CpuAddress + subpage * PAGE_SIZE,
            (PUCHAR)Allocation->ShadowBacking.CpuAddress +
                PageIndex * NTASI_AGX_BO_UAT_PAGE_SIZE +
                subpage * PAGE_SIZE,
            PAGE_SIZE);
    }
    KeFlushIoBuffers(alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    if (ntasi_agx_bo_shadow_complete_copy_out(page) !=
        NTASI_AGX_BO_BACKING_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyOutBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareOneAllocationShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex,
    const struct agxw_dxgk_pte Source[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    uint64_t DriverProtection, uint64_t *EncodedPte)
{
    struct ntasi_agx_bo_shadow_page *page;
    struct agxw_dxgk_pte synthetic[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    struct ntasi_agx_uat_prot first_protection;
    uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    AGXW_ALLOCATION_SOURCE_ALIAS prepared_alias;
    PAGXW_ALLOCATION_SOURCE_ALIAS active_alias;
    BOOLEAN valid;
    BOOLEAN alias_matches;
    BOOLEAN was_bound;
    SIZE_T subpage;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || Allocation == NULL || Source == NULL ||
        EncodedPte == NULL || PageIndex >= Allocation->ShadowPageCount ||
        Allocation->ShadowBacking.PhysicalPages == NULL) {
        if (Adapter != NULL) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 172);
        }
        return STATUS_INVALID_PARAMETER;
    }
    *EncodedPte = 0u;
    page = &Allocation->ShadowPages[PageIndex];
    if (Allocation->SourceAliases == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    active_alias = &Allocation->SourceAliases[PageIndex];
    RtlZeroMemory(&prepared_alias, sizeof(prepared_alias));
    was_bound = page->bound != 0u;
    valid = Source[0].valid != 0u;
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        if ((Source[subpage].valid != 0u) != valid) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 173);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }
    if (!valid) {
        if (page->gpu_dirty != 0u) {
            status = AgxwMemoryCopyShadowToSourcePageLocked(
                Adapter, Allocation, PageIndex);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 174);
                return status;
            }
        }
        result = ntasi_agx_bo_shadow_unbind(page);
        if (result != NTASI_AGX_BO_BACKING_OK) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        AgxwMemorySourceAliasRelease(active_alias);
        if (was_bound) {
            (VOID)InterlockedDecrement(
                &Adapter->AllocationShadowBoundPages);
        }
        return STATUS_SUCCESS;
    }

    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        source_pa[subpage] = Source[subpage].page_address;
    }
    alias_matches = was_bound &&
        AgxwMemorySourceAliasMatches(active_alias, source_pa);
    if (!alias_matches) {
        if (page->gpu_dirty != 0u) {
            status = AgxwMemoryCopyShadowToSourcePageLocked(
                Adapter, Allocation, PageIndex);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 174);
                return status;
            }
        }
        status = AgxwMemorySourceAliasCreate(
            Allocation, source_pa, &prepared_alias);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 182);
            return status;
        }
    }
    result = ntasi_agx_bo_shadow_bind(
        page, source_pa, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
        PAGE_SHIFT, 48u);
    if (result == NTASI_AGX_BO_BACKING_ERR_DIRTY) {
        status = AgxwMemoryCopyShadowToSourcePageLocked(
            Adapter, Allocation, PageIndex);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 174);
            return status;
        }
        result = ntasi_agx_bo_shadow_bind(
            page, source_pa, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            PAGE_SHIFT, 48u);
    }
    if (result != NTASI_AGX_BO_BACKING_OK) {
        AgxwMemorySourceAliasRelease(&prepared_alias);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 175);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    if (!alias_matches) {
        AgxwMemorySourceAliasRelease(active_alias);
        *active_alias = prepared_alias;
        RtlZeroMemory(&prepared_alias, sizeof(prepared_alias));
    }
    if (!was_bound) {
        (VOID)InterlockedIncrement(
            &Adapter->AllocationShadowBoundPages);
    }
    status = AgxwMemoryCopySourceToShadowPageLocked(
        Adapter, Allocation, PageIndex);
    if (!NT_SUCCESS(status)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 176);
        return status;
    }
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        synthetic[subpage] = Source[subpage];
        synthetic[subpage].page_address =
            Allocation->ShadowBacking.PhysicalPages[PageIndex] +
            (uint64_t)subpage * PAGE_SIZE;
        synthetic[subpage].segment = 0u;
    }
    if (synthetic[0].zero != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 161);
        return STATUS_INVALID_PARAMETER;
    }
    if (synthetic[0].physical_adapter_index != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 162);
        return STATUS_INVALID_PARAMETER;
    }
    if (synthetic[0].segment != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 163);
        return STATUS_INVALID_PARAMETER;
    }
    if (synthetic[0].large_page != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 164);
        return STATUS_INVALID_PARAMETER;
    }
    if ((DriverProtection & ~(uint64_t)AGXW_VAPROT_ALL) != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 165);
        return STATUS_INVALID_PARAMETER;
    }
    if ((DriverProtection & AGXW_VAPROT_WRITE_ONLY) != 0u &&
        synthetic[0].read_only != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 166);
        return STATUS_INVALID_PARAMETER;
    }
    if ((DriverProtection & AGXW_VAPROT_USC) != 0u &&
        synthetic[0].no_execute != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 167);
        return STATUS_INVALID_PARAMETER;
    }
    if (agxw_pte_prot_from_dxgk(
            &synthetic[0], DriverProtection, &first_protection) != 0) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 168);
        return STATUS_INVALID_PARAMETER;
    }
    for (subpage = 1u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        struct ntasi_agx_uat_prot protection;

        if (agxw_pte_prot_from_dxgk(
                &synthetic[subpage], DriverProtection, &protection) != 0) {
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
    if ((synthetic[0].page_address &
         (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        (synthetic[0].page_address >> 48) != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 180);
        return STATUS_INVALID_PARAMETER;
    }
    if (agxw_pte_group_coalesce(
            synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            DriverProtection, EncodedPte) != 0) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 177);
        return STATUS_INVALID_PARAMETER;
    }
    /* AGXW_VAPROT_USC is derived from the dedicated executable VA window.
     * These pages contain USC pipelines and shader code written by the UMD;
     * the GPU only fetches them.  Keep VidMm's 4-KiB pages authoritative so
     * a later shader upload is copied into the native 16-KiB shadow instead
     * of being suppressed by an unrelated earlier submission. Promote only
     * after every mapping check and the PTE encode have succeeded. */
    if ((DriverProtection & AGXW_VAPROT_USC) != 0u &&
        page->cpu_authoritative == 0u) {
        if (ntasi_agx_bo_shadow_mark_cpu_authoritative(page) !=
            NTASI_AGX_BO_BACKING_OK) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 181);
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return STATUS_SUCCESS;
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
        AllocationOffset >= allocation->Plan.allocation_size) {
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

/* DeviceLock is held. The physical address came from the exact VM's live UAT
 * leaf, whose PTE names one driver-owned native shadow. Matching that leaf is
 * the coherency ownership proof: it avoids the old adapter-global sweep that
 * copied every process (several GiB over a short DWM run) and could later
 * copy unrelated GPU output back over CPU-owned pages. */
static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    AGXW_ALLOCATION *allocation;
    AGXW_ALLOCATION *found_allocation = NULL;
    SIZE_T found_page = 0u;
    uint64_t page_base;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || AllocationOut == NULL || PageIndexOut == NULL ||
        PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        return STATUS_INVALID_PARAMETER;
    }
    page_base = PhysicalAddress &
                ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    for (allocation = Adapter->AllocationList; allocation != NULL;
         allocation = allocation->Next) {
        SIZE_T page_index;

        if (!AgxwAllocationValid(allocation, Adapter) ||
            allocation->ShadowBacking.PhysicalPages == NULL ||
            allocation->ShadowPages == NULL ||
            allocation->ShadowPageCount == 0u) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        for (page_index = 0u;
             page_index < allocation->ShadowPageCount; page_index++) {
            if (allocation->ShadowBacking.PhysicalPages[page_index] !=
                page_base) {
                continue;
            }
            if (found_allocation != NULL) {
                /* Two live allocations must never own one native page. */
                return STATUS_INVALID_DEVICE_STATE;
            }
            found_allocation = allocation;
            found_page = page_index;
        }
    }
    if (found_allocation == NULL)
        return STATUS_NOT_FOUND;
    *AllocationOut = found_allocation;
    *PageIndexOut = found_page;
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
    if (allocation->ShadowPages[page_index].bound == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (allocation->ShadowPages[page_index].gpu_dirty != 0u)
        return STATUS_SUCCESS;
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
    page = &allocation->ShadowPages[page_index];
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

_Use_decl_annotations_
NTSTATUS AgxwSyncAllocationsForCpuLocked(
    PAGXW_ADAPTER Adapter, BOOLEAN LastOutstandingSubmission)
{
    AGXW_ALLOCATION *allocation;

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
    for (allocation = Adapter->AllocationList; allocation != NULL;
         allocation = allocation->Next) {
        SIZE_T page_index;

        if (!AgxwAllocationValid(allocation, Adapter)) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        for (page_index = 0u;
             page_index < allocation->ShadowPageCount; page_index++) {
            NTSTATUS status;

            if (allocation->ShadowPages[page_index].gpu_dirty == 0u) {
                continue;
            }
            /* Ownership proof before the shadow->source write-back.  If VidMm
             * has reclaimed this allocation's pages (aperture detached to a
             * Dummy mapping), the source PAs no longer belong to us; writing the
             * 16 KiB shadow through the stale alias would clobber whatever now
             * owns those recycled pages -- the 0x133 write-after-free.  Skip it
             * exactly like the benign no-alias case below. */
            if (!AgxwAllocationSourcePagesMapped(
                    Adapter, allocation,
                    allocation->ShadowPages[page_index].source_pa)) {
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationShadowStaleCopyOuts);
                (VOID)InterlockedExchange(
                    &Adapter->AllocationShadowStaleLastPaLow,
                    (LONG)(uint32_t)
                        allocation->ShadowPages[page_index].source_pa[0]);
                (VOID)InterlockedExchange(
                    &Adapter->AllocationShadowStaleLastPaHigh,
                    (LONG)(uint32_t)
                        (allocation->ShadowPages[page_index].source_pa[0] >>
                         32));
                continue;
            }
            status = AgxwMemoryCopyShadowToSourcePageLocked(
                Adapter, allocation, page_index);
            if (status == STATUS_NOT_FOUND) {
                /* A GPU-only allocation may have no persistent CPU aperture
                 * alias. Keep its shadow authoritative and bind/copy it if a
                 * later MapApertureSegment supplies one. */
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
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSyncAllocationsToShadowLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_ALLOCATION *allocation;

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
    for (allocation = Adapter->AllocationList; allocation != NULL;
         allocation = allocation->Next) {
        SIZE_T page_index;

        if (!AgxwAllocationValid(allocation, Adapter)) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        for (page_index = 0u;
             page_index < allocation->ShadowPageCount; page_index++) {
            struct ntasi_agx_bo_shadow_page *page =
                &allocation->ShadowPages[page_index];
            NTSTATUS status;

            /* Only fully-bound pages have a gathered 4x4 KiB source set; an
             * unbound or partially-bound page has nothing to gather yet. */
            if (page->bound == 0u ||
                page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
                continue;
            }
            if (page->gpu_dirty != 0u) {
                continue;
            }
            status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, allocation, page_index);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationShadowSyncFailures);
                return status;
            }
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowFullSyncPages);
        }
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
        status = KeWaitForSingleObject(
            &Adapter->AllocationShadowSubmissionEvent, Executive,
            KernelMode, FALSE, &timeout);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (InterlockedCompareExchange(
                &Adapter->AllocationShadowSubmissionOwned, 1, 0) == 0) {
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

    if (allocation == NULL || Destination == NULL || Length == 0u ||
        Length > allocation->ShadowBacking.Size ||
        allocation->ShadowBacking.CpuAddress == NULL ||
        allocation->ShadowBacking.Mdl == NULL) {
        return FALSE;
    }
    required_pages =
        (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    for (page_index = 0u; page_index < required_pages; page_index++) {
        if (allocation->ShadowPages[page_index].bound == 0u) {
            return FALSE;
        }
    }
    KeFlushIoBuffers(allocation->ShadowBacking.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(
        Destination, allocation->ShadowBacking.CpuAddress, Length);
    return TRUE;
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
    SIZE_T shadow_bytes;
    uint32_t standard_format;
    NTSTATUS status;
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
    if (shadow_pages == 0u ||
        shadow_pages > MAXSIZE_T /
                           sizeof(*allocation->ShadowPages)) {
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    shadow_bytes = shadow_pages * sizeof(*allocation->ShadowPages);
    allocation->ShadowPages =
        (struct ntasi_agx_bo_shadow_page *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, shadow_bytes,
            AGXW_ALLOCATION_SHADOW_META_TAG);
    if (allocation->ShadowPages == NULL) {
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(allocation->ShadowPages, shadow_bytes);
    if (shadow_pages > MAXSIZE_T / sizeof(*allocation->SourceAliases)) {
        ExFreePoolWithTag(
            allocation->ShadowPages,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    allocation->SourceAliases =
        (PAGXW_ALLOCATION_SOURCE_ALIAS)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            shadow_pages * sizeof(*allocation->SourceAliases),
            AGXW_ALLOCATION_SOURCE_ALIAS_TAG);
    if (allocation->SourceAliases == NULL) {
        ExFreePoolWithTag(
            allocation->ShadowPages,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(
        allocation->SourceAliases,
        shadow_pages * sizeof(*allocation->SourceAliases));
    status = AgxwMemoryShadowBackingAllocate(
        (SIZE_T)plan.allocation_size, plan.cached != 0u,
        &allocation->ShadowBacking);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(
            allocation->SourceAliases,
            AGXW_ALLOCATION_SOURCE_ALIAS_TAG);
        ExFreePoolWithTag(
            allocation->ShadowPages,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    allocation->ShadowPageCount = shadow_pages;

    if (pCreateAllocation->Flags.Resource) {
        resource = (AGXW_RESOURCE *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*resource), AGXW_RESOURCE_POOL_TAG);
        if (resource == NULL) {
            AgxwMemoryShadowBackingRelease(
                &allocation->ShadowBacking);
            ExFreePoolWithTag(
                allocation->SourceAliases,
                AGXW_ALLOCATION_SOURCE_ALIAS_TAG);
            ExFreePoolWithTag(
                allocation->ShadowPages,
                AGXW_ALLOCATION_SHADOW_META_TAG);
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
        AgxwMemoryShadowBackingRelease(
            &allocation->ShadowBacking);
        ExFreePoolWithTag(
            allocation->SourceAliases,
            AGXW_ALLOCATION_SOURCE_ALIAS_TAG);
        ExFreePoolWithTag(
            allocation->ShadowPages,
            AGXW_ALLOCATION_SHADOW_META_TAG);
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
        {
            SIZE_T shadow_index;

            for (shadow_index = 0u;
                 shadow_index < allocation->ShadowPageCount;
                 shadow_index++) {
                if (allocation->ShadowPages[shadow_index].bound != 0u) {
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationShadowBoundPages);
                }
                if (allocation->ShadowPages[shadow_index].gpu_dirty != 0u) {
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationShadowDirtyPages);
                }
            }
        }
        AgxwMemoryUnlock(adapter);
        {
            SIZE_T alias_index;

            for (alias_index = 0u;
                 alias_index < allocation->ShadowPageCount;
                 alias_index++) {
                AgxwMemorySourceAliasRelease(
                    &allocation->SourceAliases[alias_index]);
            }
        }
        AgxwMemoryShadowBackingRelease(
            &allocation->ShadowBacking);
        ExFreePoolWithTag(
            allocation->SourceAliases,
            AGXW_ALLOCATION_SOURCE_ALIAS_TAG);
        ExFreePoolWithTag(
            allocation->ShadowPages,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
    }

    if (pDestroyAllocation->Flags.DestroyResource) {
        resource->Magic = 0;
        ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
    }
    return STATUS_SUCCESS;
}
