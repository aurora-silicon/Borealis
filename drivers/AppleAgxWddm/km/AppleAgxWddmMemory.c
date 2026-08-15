/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DxgkDdiCreateAllocation / DestroyAllocation.
 *
 * VidMm owns the Windows-visible physical backing. Apple UAT has a fixed
 * 16-KiB leaf while Windows can describe that leaf with four unrelated 4-KiB
 * PFNs. Direct leaves still encode the VidMm PA without a copy, but every
 * accepted allocation admits inactive native fallback records up front so a
 * later legal 64K-to-4K VidMm conversion cannot fail BuildPagingBuffer. A
 * separate nonpaged CPU slab is transaction-only replacement scratch. The
 * shared agx-bo-backing-core state machine and submit/completion own coherency.
 */

#include "AppleAgxWddm.h"

#include "agxw_dma_copy.h"

#define AGXW_ALLOCATION_POOL_TAG 'AWGA'
#define AGXW_RESOURCE_POOL_TAG   'RWGA'
#define AGXW_OPEN_ALLOCATION_POOL_TAG 'OWGA'
#define AGXW_ALLOCATION_SHADOW_POOL_TAG 'BWGA'
#define AGXW_ALLOCATION_SHADOW_META_TAG 'MWGA'
#define AGXW_ALLOCATION_SOURCE_ALIAS_TAG 'SWGA'
/* BuildPagingBuffer cannot legally report ordinary memory exhaustion for a
 * CPU UPDATE_PAGE_TABLE.  Each accepted allocation therefore provisions one
 * fallback backing for every possible native leaf during CreateAllocation,
 * where resource admission is allowed to fail.  This adapter reserve is only
 * transaction scratch: it is exactly large enough to replace every leaf in
 * the largest request without publishing or retiring an old binding first. */
#define AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY \
    AGXW_PAGING_MAX_STAGED_ENTRIES
_Static_assert(
    AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY ==
        AGXW_PAGING_MAX_STAGED_ENTRIES,
    "fallback scratch must cover the largest paging transaction");
_Static_assert(
    (SIZE_T)AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY <=
        MAXSIZE_T / NTASI_AGX_BO_UAT_PAGE_SIZE,
    "fallback transaction byte capacity overflow");
#define AGXW_ALLOCATION_FALLBACK_TAG 'FWGA'
#define AGXW_ALLOCATION_ALIAS_MAPPING_TAG 'fWGA'
#define AGXW_BACKING_POOL_BITMAP_TAG 'pWGA'
#define AGXW_BACKING_POOL_MAP_TAG 'mWGA'
#define AGXW_BACKING_POOL_KERNEL_MDL_TAG 'dWGA'
#define AGXW_BACKING_POOL_KERNEL_PA_TAG 'aWGA'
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
    MEMORY_CACHING_TYPE CacheType;
} AGXW_ALLOCATION_SOURCE_ALIAS, *PAGXW_ALLOCATION_SOURCE_ALIAS;

struct _AGXW_ALLOCATION {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    AGXW_RESOURCE *Resource;
    PAGXW_ALLOCATION Next;
    struct agxw_allocation_plan Plan;
    /* Direct leaves never publish or copy through these records. They are
     * nevertheless admitted at CreateAllocation because VidMm may legally
     * convert an initially 64-KiB range to fragmented 4-KiB system PTEs. */
    SIZE_T ShadowPageCount;
    struct _AGXW_ALLOCATION_FALLBACK_RECORD *FallbackRecords;
    ULONG OpenCount;
    volatile LONG DisplayReferenceCount;
    volatile LONG SubmissionReferenceCount;
    UINT Width;
    UINT Height;
    D3DDDIFORMAT Format;
    BOOLEAN Describable;
    BOOLEAN PrimaryArenaReserved;
    /* Scanout-donor adoption (agxw_contract.h bits 7/8).  ContentDonor is set
     * on an ADOPT_EXISTING primary and makes every display/content read of
     * this allocation resolve the donor's physical pages instead of its own;
     * ContentAdopter is the reverse link on the donor (at most one adopter).
     * Both links, CreateGeneration and AdoptSevered are mutated only under
     * DeviceLock.  AdoptSevered records that the donor was destroyed first
     * (out-of-order teardown): the adopter then refuses display references
     * rather than ever scanning out its own never-rendered pages as if they
     * were content. */
    struct _AGXW_ALLOCATION *ContentDonor;
    struct _AGXW_ALLOCATION *ContentAdopter;
    ULONG64 CreateGeneration;
    BOOLEAN ScanoutDonor;
    BOOLEAN AdoptSevered;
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
    BOOLEAN TransactionReserve;
} AGXW_ALLOCATION_FALLBACK_RECORD,
    *PAGXW_ALLOCATION_FALLBACK_RECORD;

/* One metadata allocation owns the record array and all reusable alias MDLs.
 * Physical slabs remain separate so a failure can roll back each bounded Mm
 * request without needing an allocation-sized physical or virtual extent. */
#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC 0x42465741u /* 'AWFB' */
typedef struct _AGXW_ALLOCATION_FALLBACK_BLOCK {
    ULONG Magic;
    SIZE_T RecordCount;
    SIZE_T AllocationSize;
    SIZE_T AliasMdlStride;
    PVOID AliasMdlStorage;
    PVOID BackingMdlStorage;
    uint64_t *PhysicalPages;
    PAGXW_ADAPTER Adapter;
    ULONG PoolFirstPage;
    ULONG PoolPageCount;
    MEMORY_CACHING_TYPE PoolCacheType;
    BOOLEAN PoolLeaseActive;
    AGXW_ALLOCATION_FALLBACK_RECORD Records[ANYSIZE_ARRAY];
} AGXW_ALLOCATION_FALLBACK_BLOCK,
    *PAGXW_ALLOCATION_FALLBACK_BLOCK;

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
/* Why the display aperture resolver answered as it did.  STATUS_NOT_FOUND on
 * its own cannot separate "VidMm never mapped this allocation into the
 * aperture" from "it is mapped, in chunks this resolver refused", and those
 * two have entirely different fixes.  Optional: callers that do not care pass
 * NULL. */
struct agxw_aperture_resolve_diag {
    SIZE_T AllocationPages;
    SIZE_T MappedPages;
    SIZE_T BaseOffsetPages;
    SIZE_T BasePageCount;
    SIZE_T ContiguousPages;
    ULONG MappingMatches;
    ULONG RejectAlign;
    ULONG RejectDiscontiguous;
    BOOLEAN BaseFound;
};

static NTSTATUS AgxwResolveDisplayApertureOffsetLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T Length, uint64_t *ResolvedOffset,
    struct agxw_aperture_resolve_diag *Diag);
/* v45 predicate identifiers for AgxwMemoryCompleteFallbackReadyLocked.  The
 * function folds ~20 distinct per-page invariants into one
 * STATUS_INVALID_DEVICE_STATE; without naming the one that tripped, the status
 * says only "something about the shadow backing is wrong". */
#define AGXW_CDD_FB_PRED_NONE            0u
#define AGXW_CDD_FB_PRED_GATE            1u
#define AGXW_CDD_FB_PRED_PAGE_COUNT      2u
#define AGXW_CDD_FB_PRED_STATE           3u
#define AGXW_CDD_FB_PRED_OWNER           4u
#define AGXW_CDD_FB_PRED_PAGE_INDEX      5u
#define AGXW_CDD_FB_PRED_UNBOUND         6u
#define AGXW_CDD_FB_PRED_SUBPAGES        7u
#define AGXW_CDD_FB_PRED_GPU_DIRTY       8u
#define AGXW_CDD_FB_PRED_ALIAS           9u
#define AGXW_CDD_FB_PRED_BACKING        10u
#define AGXW_CDD_FB_PRED_LOOKUP         11u
#define AGXW_CDD_FB_PRED_PHYSICAL       12u

static NTSTATUS AgxwMemoryCompleteFallbackReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, BOOLEAN RequireLiveDisplay,
    SIZE_T *FailedPage, ULONG *FailedPredicate);
static NTSTATUS AgxwMemoryCopyCompleteFallbackToBufferLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    PVOID Destination, SIZE_T Length, SIZE_T *FailedPage,
    ULONG *FailedState);
static VOID AgxwDisplayCompatibilityCopyTrace(
    PAGXW_ADAPTER Adapter,
    enum agxw_display_compatibility_copy_stage Stage,
    NTSTATUS Status, SIZE_T PageIndex, ULONG PageState,
    enum agxw_display_compatibility_copy_source Source,
    SIZE_T Length);

static BOOLEAN AgxwMemoryAdapterReady(const PAGXW_ADAPTER Adapter)
{
    /* A successful CreateAllocation invites VidMm to call BuildPagingBuffer.
     * Caps-probe mode intentionally has no UAT or firmware, so succeeding in
     * that mode would turn a diagnostic adapter into a DMA-capable lie. */
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared &&
           Adapter->FirmwareBooted && Adapter->Uat != NULL &&
           InterlockedCompareExchange(
               &Adapter->BackingPoolReady, 0, 0) != 0;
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

static PAGXW_KERNEL_ALLOCATION AgxwMemoryShadowBackingAt(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;

    if (Allocation == NULL || Allocation->Adapter == NULL ||
        Allocation->FallbackRecords == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    record = &Allocation->FallbackRecords[PageIndex];
    return record->State == 2u && record->Allocation == Allocation &&
                   record->PageIndex == PageIndex
               ? &record->Backing
               : NULL;
}

static PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackAtLocked(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;

    if (Allocation == NULL || Allocation->Adapter == NULL ||
        Allocation->FallbackRecords == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    record = &Allocation->FallbackRecords[PageIndex];
    return record->State == 2u && record->Allocation == Allocation &&
                   record->PageIndex == PageIndex
               ? record
               : NULL;
}

/* -------------------------------------------------------------------------
 * Scanout-donor adoption (AGXW_ALLOC_SCANOUT_DONOR / AGXW_ALLOC_ADOPT_EXISTING,
 * agxw_contract.h).  Every helper below requires DeviceLock; the latch pairs a
 * Honeykrisp donor BO with the runtime primary the same process creates
 * immediately afterwards, because dxgkrnl refuses every cross-device import of
 * one into the other (measured: tagged local import 242/242 E_INVALIDARG,
 * ShareObjects on a bare allocation 0xc000000d).
 * ------------------------------------------------------------------------- */

#if AGXW_ENABLE_SCANOUT_ADOPTION
static PAGXW_ADOPT_DONOR_LATCH AgxwAdoptLatchFindLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessId)
{
    ULONG index;

    for (index = 0u; index < AGXW_ADOPT_LATCH_SLOTS; index++) {
        if (Adapter->AdoptDonorLatch[index].ProcessId == ProcessId)
            return &Adapter->AdoptDonorLatch[index];
    }
    return NULL;
}

static VOID AgxwAdoptLatchDonorLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Donor)
{
    /* PsGetCurrentProcessId, NOT PsGetCurrentProcess: the latter is a
     * wdm.h macro for IoGetCurrentProcess, an import this kernel does not
     * export, and one unresolvable import fails the whole driver load
     * (measured 0xC000026C; same class as KeQuerySystemTimePrecise). */
    HANDLE process_id = PsGetCurrentProcessId();
    PAGXW_ADOPT_DONOR_LATCH slot =
        AgxwAdoptLatchFindLocked(Adapter, process_id);
    ULONG index;

    if (slot == NULL)
        slot = AgxwAdoptLatchFindLocked(Adapter, NULL);
    if (slot == NULL) {
        /* Every slot belongs to another process: evict the stalest pending
         * donor.  Counted; the evicted process's adoption then fails closed
         * with AGXW_ADOPT_FAIL_NO_LATCH rather than pairing wrongly. */
        slot = &Adapter->AdoptDonorLatch[0];
        for (index = 1u; index < AGXW_ADOPT_LATCH_SLOTS; index++) {
            if (Adapter->AdoptDonorLatch[index].DonorGeneration <
                slot->DonorGeneration)
                slot = &Adapter->AdoptDonorLatch[index];
        }
        (VOID)InterlockedIncrement(&Adapter->AdoptDonorLatchOverwrites);
    } else if (slot->Allocation != NULL) {
        /* A pending donor this process never adopted: DWM abandoning a
         * swapchain buffer mid-create.  Replace it and say so. */
        (VOID)InterlockedIncrement(&Adapter->AdoptDonorLatchOverwrites);
    }
    slot->ProcessId = process_id;
    slot->Allocation = Donor;
    slot->DonorGeneration = Donor->CreateGeneration;
    slot->Size = Donor->Plan.allocation_size;
    (VOID)InterlockedIncrement(&Adapter->AdoptDonorLatchCount);
}

static AGXW_ALLOCATION *AgxwAdoptConsumeLatchLocked(
    PAGXW_ADAPTER Adapter, uint64_t AdopterSize, ULONG *FailureReason)
{
    PAGXW_ADOPT_DONOR_LATCH slot = AgxwAdoptLatchFindLocked(
        Adapter, PsGetCurrentProcessId());
    AGXW_ALLOCATION *donor;
    ULONG64 latched_generation;
    uint64_t latched_size;

    *FailureReason = AGXW_ADOPT_FAIL_NONE;
    if (slot == NULL || slot->Allocation == NULL) {
        *FailureReason = AGXW_ADOPT_FAIL_NO_LATCH;
        return NULL;
    }
    donor = (AGXW_ALLOCATION *)slot->Allocation;
    latched_generation = slot->DonorGeneration;
    latched_size = slot->Size;
    /* One-shot: every outcome retires the latch, so a failed adoption can
     * never silently pair a LATER primary with a stale donor. */
    slot->ProcessId = NULL;
    slot->Allocation = NULL;
    slot->DonorGeneration = 0u;
    slot->Size = 0u;
    if (!AgxwAllocationValid(donor, Adapter) ||
        donor->CreateGeneration != latched_generation ||
        !donor->ScanoutDonor) {
        *FailureReason = AGXW_ADOPT_FAIL_DONOR_GONE;
        return NULL;
    }
    if (donor->Plan.allocation_size != AdopterSize ||
        latched_size != AdopterSize) {
        *FailureReason = AGXW_ADOPT_FAIL_SIZE_MISMATCH;
        return NULL;
    }
    if (donor->ContentAdopter != NULL || donor->AdoptSevered) {
        *FailureReason = AGXW_ADOPT_FAIL_DONOR_BUSY;
        return NULL;
    }
    /* Re-prove the donor policy the contract validator admitted at its own
     * create; a plan that drifted is a bug, not a fallback. */
    if (donor->Plan.primary != 0u || donor->Plan.vm_private != 0u ||
        donor->Plan.shareable == 0u || donor->Plan.cached != 0u ||
        donor->Plan.cpu_visible == 0u || donor->ContentDonor != NULL) {
        *FailureReason = AGXW_ADOPT_FAIL_DONOR_POLICY;
        return NULL;
    }
    return donor;
}

static VOID AgxwAdoptLatchDropAllocationLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation)
{
    ULONG index;

    for (index = 0u; index < AGXW_ADOPT_LATCH_SLOTS; index++) {
        PAGXW_ADOPT_DONOR_LATCH slot = &Adapter->AdoptDonorLatch[index];

        if (slot->Allocation == (PVOID)Allocation) {
            slot->ProcessId = NULL;
            slot->Allocation = NULL;
            slot->DonorGeneration = 0u;
            slot->Size = 0u;
        }
    }
}

/* Called at the point of no return in DestroyAllocation, after every busy
 * check has passed.  A donor dying before its adopter (out-of-order process
 * teardown) severs the link so the adopter's later display references fail
 * closed; the common order (adopter first, enforced by the UMD's destroy
 * sequence) simply unlinks. */
static VOID AgxwAdoptUnlinkForDestroyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    if (Allocation->ContentAdopter != NULL) {
        AGXW_ALLOCATION *adopter = Allocation->ContentAdopter;

        if (AgxwAllocationValid(adopter, Adapter) &&
            adopter->ContentDonor == Allocation) {
            adopter->ContentDonor = NULL;
            adopter->AdoptSevered = TRUE;
        }
        Allocation->ContentAdopter = NULL;
        (VOID)InterlockedIncrement(&Adapter->AdoptSeveredCount);
        (VOID)InterlockedDecrement(&Adapter->AdoptActiveCount);
    }
    if (Allocation->ContentDonor != NULL) {
        AGXW_ALLOCATION *donor = Allocation->ContentDonor;

        if (AgxwAllocationValid(donor, Adapter) &&
            donor->ContentAdopter == Allocation) {
            donor->ContentAdopter = NULL;
        }
        Allocation->ContentDonor = NULL;
        (VOID)InterlockedDecrement(&Adapter->AdoptActiveCount);
    }
    AgxwAdoptLatchDropAllocationLocked(Adapter, Allocation);
}

/* A CDD present naming an adopted primary reads or writes that primary's OWN
 * pages, which adoption made invisible to the panel.  Nothing in the DWM
 * composition path does this (DWM flips adopted primaries and renders through
 * Honeykrisp), so the count exists to make any future misrender diagnosable
 * in one boot rather than to change behaviour. */
static VOID AgxwAdoptNoteCddTouchLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation)
{
    if (Allocation != NULL &&
        (Allocation->ContentDonor != NULL || Allocation->AdoptSevered))
        (VOID)InterlockedIncrement(&Adapter->AdoptCddTouchCount);
}

/* Latch the physical pages just handed to the display transport so the
 * diagnostics query can read the panel-source bytes on demand.  Up to
 * AGXW_DIAG_SCANOUT_SAMPLE_MAX native pages, spread evenly. */
static VOID AgxwDiagLatchScanoutSampleLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_DISPLAY_PHYSICAL_REFERENCE *References,
    SIZE_T ReferenceCount, uint8_t Cached, BOOLEAN Adopted)
{
    SIZE_T step;
    SIZE_T taken = 0u;
    SIZE_T index;

    if (References == NULL || ReferenceCount == 0u)
        return;
    step = (ReferenceCount + AGXW_DIAG_SCANOUT_SAMPLE_MAX - 1u) /
           AGXW_DIAG_SCANOUT_SAMPLE_MAX;
    if (step == 0u)
        step = 1u;
    for (index = 0u;
         index < ReferenceCount && taken < AGXW_DIAG_SCANOUT_SAMPLE_MAX;
         index += step) {
        Adapter->DiagScanoutSamplePhysical[taken++] =
            References[index].PhysicalAddress;
    }
    (VOID)InterlockedExchange(
        &Adapter->DiagScanoutSampleCount, (LONG)taken);
    (VOID)InterlockedExchange(
        &Adapter->DiagScanoutSampleCached, Cached != 0u ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->DiagScanoutSampleAdopted, Adopted ? 1 : 0);
    (VOID)InterlockedIncrement(&Adapter->DiagScanoutSampleGeneration);
}
#else /* !AGXW_ENABLE_SCANOUT_ADOPTION */
/* Bisect configuration: the adoption helpers emit no code.  The argument
 * casts keep every call site's locals "used" under /W4 /WX. */
#define AgxwAdoptUnlinkForDestroyLocked(Adapter, Allocation) \
    ((void)(Adapter), (void)(Allocation))
#define AgxwAdoptNoteCddTouchLocked(Adapter, Allocation) \
    ((void)(Adapter), (void)(Allocation))
#define AgxwDiagLatchScanoutSampleLocked(Adapter, Refs, Count, Cached, \
                                         Adopted)                      \
    ((void)(Adapter), (void)(Refs), (void)(Count), (void)(Cached),     \
     (void)(Adopted))
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */

static ULONG AgxwMemoryShadowLookupBucket(
    const AGXW_ADAPTER *Adapter, uint64_t PhysicalAddress)
{
    uint64_t page = PhysicalAddress >> NTASI_AGX_BO_UAT_PAGE_SHIFT;

    return (ULONG)((page ^ (page >> 17) ^ (page >> 37)) &
                   (Adapter->AllocationShadowLookupCapacity - 1u));
}

static SIZE_T AgxwMemoryLeafMdlStride(VOID)
{
    SIZE_T bytes = sizeof(MDL) +
        (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES * sizeof(PFN_NUMBER);

    return ALIGN_UP_BY(bytes, MEMORY_ALLOCATION_ALIGNMENT);
}

static BOOLEAN AgxwBackingPoolCacheClass(
    PAGXW_ADAPTER Adapter, MEMORY_CACHING_TYPE CacheType,
    ULONG *ZoneFirstPage, ULONG *ZonePageCount, PUCHAR *ZoneData)
{
    if (Adapter == NULL || ZoneFirstPage == NULL || ZonePageCount == NULL ||
        ZoneData == NULL)
        return FALSE;
    if (CacheType == MmCached) {
        *ZoneFirstPage = 0u;
        *ZonePageCount = AGXW_BACKING_POOL_CACHED_PAGE_COUNT;
        *ZoneData = Adapter->BackingPoolData;
        return Adapter->BackingPoolData != NULL &&
               Adapter->BackingPoolCachedDataLength ==
                   (SIZE_T)AGXW_BACKING_POOL_CACHED_PAGE_COUNT *
                       NTASI_AGX_BO_UAT_PAGE_SIZE;
    }
    if (CacheType == MmNonCached) {
        *ZoneFirstPage = AGXW_BACKING_POOL_NONCACHED_FIRST_PAGE;
        *ZonePageCount = AGXW_BACKING_POOL_NONCACHED_PAGE_COUNT;
        *ZoneData = Adapter->BackingPoolNonCachedData;
        return Adapter->BackingPoolNonCachedData != NULL &&
               Adapter->BackingPoolNonCachedDataLength ==
                   (SIZE_T)AGXW_BACKING_POOL_NONCACHED_PAGE_COUNT *
                       NTASI_AGX_BO_UAT_PAGE_SIZE;
    }
    return FALSE;
}

static NTSTATUS AgxwBackingPoolLeaseLocked(
    PAGXW_ADAPTER Adapter, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType, ULONG *FirstPage, PVOID *CpuAddress)
{
    ULONG first;
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;
    LONG leased;
    LONG high_water;

    if (Adapter == NULL || FirstPage == NULL || CpuAddress == NULL ||
        PageCount == 0u ||
        PageCount > Adapter->BackingPoolPageCount ||
        InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0 ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        !AgxwBackingPoolCacheClass(
            Adapter, CacheType, &zone_first, &zone_pages, &zone_data))
        return STATUS_INVALID_DEVICE_STATE;
    if (PageCount > zone_pages)
        return STATUS_INSUFFICIENT_RESOURCES;
    first = RtlFindClearBits(
        &Adapter->BackingPoolBitmap, PageCount, zone_first);
    if (first == 0xffffffffu || first < zone_first ||
        first > zone_first + zone_pages - PageCount) {
        (VOID)InterlockedIncrement(&Adapter->BackingPoolLeaseFailures);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (first > Adapter->BackingPoolPageCount - PageCount) {
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    RtlSetBits(&Adapter->BackingPoolBitmap, first, PageCount);
    /* ZERO_ON_LEASE is authenticated in the v1 header.  Zero the exact range
     * before any MDL/PFN identity is published to an allocation. */
    RtlSecureZeroMemory(
        zone_data + (SIZE_T)(first - zone_first) *
                        NTASI_AGX_BO_UAT_PAGE_SIZE,
        (SIZE_T)PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    leased = InterlockedExchangeAdd(
                 &Adapter->BackingPoolLeasedPages, (LONG)PageCount) +
             (LONG)PageCount;
    (VOID)InterlockedIncrement(&Adapter->BackingPoolLeaseCount);
    do {
        high_water = InterlockedCompareExchange(
            &Adapter->BackingPoolHighWaterPages, 0, 0);
        if (leased <= high_water)
            break;
    } while (InterlockedCompareExchange(
                 &Adapter->BackingPoolHighWaterPages,
                 leased, high_water) != high_water);
    *FirstPage = first;
    *CpuAddress = zone_data +
        (SIZE_T)(first - zone_first) * NTASI_AGX_BO_UAT_PAGE_SIZE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwBackingPoolLease(
    PAGXW_ADAPTER Adapter, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType, ULONG *FirstPage, PVOID *CpuAddress)
{
    NTSTATUS status;

    AgxwMemoryLock(Adapter);
    status = AgxwBackingPoolLeaseLocked(
        Adapter, PageCount, CacheType, FirstPage, CpuAddress);
    AgxwMemoryUnlock(Adapter);
    return status;
}

static VOID AgxwBackingPoolReleaseLocked(
    PAGXW_ADAPTER Adapter, ULONG FirstPage, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType)
{
    ULONG clear;
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;

    if (Adapter == NULL || PageCount == 0u ||
        PageCount > Adapter->BackingPoolPageCount ||
        FirstPage > Adapter->BackingPoolPageCount - PageCount ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        !AgxwBackingPoolCacheClass(
            Adapter, CacheType, &zone_first, &zone_pages, &zone_data) ||
        FirstPage < zone_first ||
        FirstPage > zone_first + zone_pages - PageCount)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, PageCount);
    clear = RtlNumberOfSetBitsInRange(
        &Adapter->BackingPoolBitmap, FirstPage, PageCount);
    if (clear != PageCount)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, clear);
    /* Zero the exact lease while its bits remain owned.  Only after the
     * barrier may another allocation observe the range as free. */
    RtlSecureZeroMemory(
        zone_data + (SIZE_T)(FirstPage - zone_first) *
                        NTASI_AGX_BO_UAT_PAGE_SIZE,
        (SIZE_T)PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    RtlClearBits(&Adapter->BackingPoolBitmap, FirstPage, PageCount);
    if (InterlockedExchangeAdd(
            &Adapter->BackingPoolLeasedPages, -(LONG)PageCount) <
            (LONG)PageCount ||
        InterlockedDecrement(&Adapter->BackingPoolLeaseCount) < 0)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, 4u);
}

static VOID AgxwBackingPoolRelease(
    PAGXW_ADAPTER Adapter, ULONG FirstPage, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType)
{
    AgxwMemoryLock(Adapter);
    AgxwBackingPoolReleaseLocked(
        Adapter, FirstPage, PageCount, CacheType);
    AgxwMemoryUnlock(Adapter);
}

static SIZE_T AgxwBackingPoolKernelMdlSize(SIZE_T Size)
{
    SIZE_T windows_pages;

    if (Size == 0u || Size > MAXULONG ||
        (Size & (PAGE_SIZE - 1u)) != 0u)
        return 0u;
    windows_pages = Size / PAGE_SIZE;
    if (windows_pages > (MAXUSHORT - sizeof(MDL)) / sizeof(PFN_NUMBER))
        return 0u;
    return sizeof(MDL) + windows_pages * sizeof(PFN_NUMBER);
}

_Use_decl_annotations_
NTSTATUS AgxwBackingPoolAllocateKernelLocked(
    PAGXW_ADAPTER Adapter, SIZE_T Size,
    MEMORY_CACHING_TYPE CacheType, PAGXW_KERNEL_ALLOCATION Allocation)
{
    SIZE_T native_pages;
    SIZE_T windows_pages;
    SIZE_T mdl_size;
    PMDL mdl = NULL;
    uint64_t *physical_pages = NULL;
    PPFN_NUMBER pfns;
    PVOID cpu_address = NULL;
    ULONG first_page = 0u;
    SIZE_T native_page;
    SIZE_T windows_page;
    NTSTATUS status;

    if (Adapter == NULL || Allocation == NULL || Size == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (CacheType != MmCached && CacheType != MmNonCached) ||
        (Size & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        PAGE_SIZE > NTASI_AGX_BO_UAT_PAGE_SIZE ||
        (NTASI_AGX_BO_UAT_PAGE_SIZE % PAGE_SIZE) != 0u ||
        Size > MAXULONG)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Allocation, sizeof(*Allocation));
    native_pages = Size / NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (native_pages == 0u || native_pages > MAXULONG ||
        native_pages > MAXSIZE_T / sizeof(*physical_pages))
        return STATUS_INTEGER_OVERFLOW;
    mdl_size = AgxwBackingPoolKernelMdlSize(Size);
    if (mdl_size == 0u)
        return STATUS_INTEGER_OVERFLOW;
    mdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_size,
        AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    physical_pages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        native_pages * sizeof(*physical_pages),
        AGXW_BACKING_POOL_KERNEL_PA_TAG);
    if (mdl == NULL || physical_pages == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(mdl, mdl_size);
    RtlZeroMemory(
        physical_pages, native_pages * sizeof(*physical_pages));
    status = AgxwBackingPoolLeaseLocked(
        Adapter, (ULONG)native_pages, CacheType,
        &first_page, &cpu_address);
    if (!NT_SUCCESS(status))
        goto fail;

    MmInitializeMdl(mdl, cpu_address, (ULONG)Size);
    pfns = MmGetMdlPfnArray(mdl);
    windows_pages = Size / PAGE_SIZE;
    for (windows_page = 0u; windows_page < windows_pages; windows_page++) {
        uint64_t physical = Adapter->BackingPoolHeader.data_base +
            (uint64_t)first_page * NTASI_AGX_BO_UAT_PAGE_SIZE +
            windows_page * PAGE_SIZE;

        pfns[windows_page] = (PFN_NUMBER)(physical >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED | MDL_MAPPED_TO_SYSTEM_VA;
    mdl->MappedSystemVa = cpu_address;
    for (native_page = 0u; native_page < native_pages; native_page++) {
        physical_pages[native_page] =
            Adapter->BackingPoolHeader.data_base +
            ((uint64_t)first_page + native_page) *
                NTASI_AGX_BO_UAT_PAGE_SIZE;
    }
    Allocation->Mdl = mdl;
    Allocation->CpuAddress = cpu_address;
    Allocation->PhysicalPages = physical_pages;
    Allocation->PageCount = native_pages;
    Allocation->Size = Size;
    Allocation->CacheType = CacheType;
    return STATUS_SUCCESS;

fail:
    if (physical_pages != NULL) {
        RtlSecureZeroMemory(
            physical_pages, native_pages * sizeof(*physical_pages));
        ExFreePoolWithTag(
            physical_pages, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    }
    if (mdl != NULL) {
        RtlSecureZeroMemory(mdl, mdl_size);
        ExFreePoolWithTag(mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    }
    return status;
}

_Use_decl_annotations_
VOID AgxwBackingPoolReleaseKernelLocked(
    PAGXW_ADAPTER Adapter, PAGXW_KERNEL_ALLOCATION Allocation)
{
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;
    ULONG first_page;
    SIZE_T mdl_size;
    SIZE_T native_page;
    ULONG_PTR offset;

    if (Adapter == NULL || Allocation == NULL)
        return;
    if (Allocation->Mdl == NULL && Allocation->CpuAddress == NULL &&
        Allocation->PhysicalPages == NULL && Allocation->PageCount == 0u &&
        Allocation->Size == 0u) {
        RtlZeroMemory(Allocation, sizeof(*Allocation));
        return;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Allocation->Mdl == NULL || Allocation->CpuAddress == NULL ||
        Allocation->PhysicalPages == NULL || Allocation->PageCount == 0u ||
        Allocation->PageCount > MAXULONG ||
        Allocation->Size !=
            Allocation->PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE ||
        !AgxwBackingPoolCacheClass(
            Adapter, Allocation->CacheType,
            &zone_first, &zone_pages, &zone_data) ||
        Allocation->PageCount > zone_pages ||
        (PUCHAR)Allocation->CpuAddress < zone_data) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 1u);
    }
    offset = (ULONG_PTR)((PUCHAR)Allocation->CpuAddress - zone_data);
    if ((offset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        offset / NTASI_AGX_BO_UAT_PAGE_SIZE > MAXULONG) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 2u);
    }
    first_page = zone_first +
        (ULONG)(offset / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (first_page < zone_first ||
        first_page > zone_first + zone_pages - (ULONG)Allocation->PageCount) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 3u);
    }
    for (native_page = 0u;
         native_page < Allocation->PageCount; native_page++) {
        uint64_t expected = Adapter->BackingPoolHeader.data_base +
            ((uint64_t)first_page + native_page) *
                NTASI_AGX_BO_UAT_PAGE_SIZE;

        if (Allocation->PhysicalPages[native_page] != expected) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575836u, (ULONG_PTR)Adapter,
                (ULONG_PTR)Allocation, 4u);
        }
    }
    mdl_size = AgxwBackingPoolKernelMdlSize(Allocation->Size);
    if (mdl_size == 0u) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 5u);
    }
    AgxwBackingPoolReleaseLocked(
        Adapter, first_page, (ULONG)Allocation->PageCount,
        Allocation->CacheType);
    RtlSecureZeroMemory(
        Allocation->PhysicalPages,
        Allocation->PageCount * sizeof(*Allocation->PhysicalPages));
    ExFreePoolWithTag(
        Allocation->PhysicalPages, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    RtlSecureZeroMemory(Allocation->Mdl, mdl_size);
    ExFreePoolWithTag(
        Allocation->Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

_Use_decl_annotations_
NTSTATUS AgxwBackingPoolAllocateKernel(
    PAGXW_ADAPTER Adapter, SIZE_T Size,
    MEMORY_CACHING_TYPE CacheType, PAGXW_KERNEL_ALLOCATION Allocation)
{
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    AgxwMemoryLock(Adapter);
    status = AgxwBackingPoolAllocateKernelLocked(
        Adapter, Size, CacheType, Allocation);
    AgxwMemoryUnlock(Adapter);
    return status;
}

_Use_decl_annotations_
VOID AgxwBackingPoolReleaseKernel(
    PAGXW_ADAPTER Adapter, PAGXW_KERNEL_ALLOCATION Allocation)
{
    if (Adapter == NULL || Allocation == NULL)
        return;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 6u);
    }
    AgxwMemoryLock(Adapter);
    AgxwBackingPoolReleaseKernelLocked(Adapter, Allocation);
    AgxwMemoryUnlock(Adapter);
}

static NTSTATUS AgxwMemoryPrimaryArenaReserve(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    SIZE_T LeafCount)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Allocation == NULL ||
        !Allocation->Plan.primary || LeafCount == 0u ||
        LeafCount > MAXULONG)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->AllocationPrimaryArenaFaultMode, 0, 0) != 0)
        status = STATUS_INSUFFICIENT_RESOURCES;
    else
        Allocation->PrimaryArenaReserved = TRUE;
    if (NT_SUCCESS(status))
        (VOID)InterlockedIncrement(
            &Adapter->AllocationPrimaryArenaReserveCount);
    else
        (VOID)InterlockedIncrement(
            &Adapter->AllocationPrimaryArenaFailureCount);
    (VOID)InterlockedExchange(
        &Adapter->AllocationPrimaryArenaLastStatus, (LONG)status);
    return status;
}

static NTSTATUS AgxwMemoryPrimaryArenaAttach(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    SIZE_T index;

    if (Adapter == NULL || Allocation == NULL ||
        !Allocation->PrimaryArenaReserved ||
        Allocation->FallbackRecords == NULL ||
        Allocation->ShadowPageCount == 0u)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Allocation->ShadowPageCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[index];

        if (record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.PhysicalPages == NULL ||
            record->Alias.Mdl == NULL)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

static VOID AgxwMemoryPrimaryArenaReleaseReservation(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    if (Adapter == NULL || Allocation == NULL ||
        !Allocation->PrimaryArenaReserved)
        return;
    Allocation->PrimaryArenaReserved = FALSE;
    (VOID)InterlockedIncrement(
        &Adapter->AllocationPrimaryArenaReleaseCount);
    (VOID)InterlockedExchange(
        &Adapter->AllocationPrimaryArenaLastStatus, STATUS_SUCCESS);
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

    if (Alias == NULL) {
        return;
    }
    mdl = Alias->Mdl;
    if (mdl != NULL)
        mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Alias, sizeof(*Alias));
    Alias->Mdl = mdl;
}

static PVOID AgxwMemorySourceAliasMapLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    ULONG Slot)
{
    PVOID mapping;
    ULONG bit;

    if (Adapter == NULL || Alias == NULL || Alias->Mdl == NULL ||
        (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
        Slot >= AGXW_SOURCE_ALIAS_SCRATCH_COUNT ||
        KeGetCurrentIrql() > APC_LEVEL ||
        Adapter->AllocationSourceAliasScratch[Slot] == NULL)
        return NULL;
    bit = 1u << Slot;
    if ((Adapter->AllocationSourceAliasScratchMask & bit) != 0u)
        return NULL;
    Adapter->AllocationSourceAliasScratchMask |= bit;
    mapping = MmMapLockedPagesWithReservedMapping(
        Adapter->AllocationSourceAliasScratch[Slot],
        AGXW_ALLOCATION_ALIAS_MAPPING_TAG,
        Alias->Mdl, Alias->CacheType);
    if (mapping == NULL)
        Adapter->AllocationSourceAliasScratchMask &= ~bit;
    return mapping;
}

static VOID AgxwMemorySourceAliasUnmapLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    PVOID Mapping,
    ULONG Slot)
{
    ULONG bit;

    if (Adapter == NULL || Alias == NULL || Alias->Mdl == NULL ||
        Mapping == NULL || Slot >= AGXW_SOURCE_ALIAS_SCRATCH_COUNT ||
        KeGetCurrentIrql() > APC_LEVEL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575836u, (ULONG_PTR)Adapter,
                     (ULONG_PTR)Mapping, Slot);
    bit = 1u << Slot;
    if ((Adapter->AllocationSourceAliasScratchMask & bit) == 0u)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575836u, (ULONG_PTR)Adapter,
                     (ULONG_PTR)Mapping, Slot + 0x100u);
    MmUnmapReservedMapping(
        Mapping, AGXW_ALLOCATION_ALIAS_MAPPING_TAG, Alias->Mdl);
    Adapter->AllocationSourceAliasScratchMask &= ~bit;
}

/* One bitmap range lease admits the complete allocation, independent of its
 * leaf count.  Transaction records are source-PFN metadata only and retain
 * the live allocation's already-owned GPU physical identity. */
static NTSTATUS AgxwMemoryFallbackRecordsProvision(
    PAGXW_ADAPTER Adapter, SIZE_T RecordCount,
    PAGXW_ALLOCATION Owner, BOOLEAN TransactionReserve,
    ULONG RecordsTag,
    PAGXW_ALLOCATION_FALLBACK_RECORD *RecordsOut)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    SIZE_T block_size;
    SIZE_T records_size;
    SIZE_T alias_mdl_size;
    SIZE_T backing_mdl_size;
    SIZE_T mdl_stride;
    SIZE_T index;
    PVOID lease_cpu = NULL;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || RecordCount == 0u || RecordsOut == NULL ||
        *RecordsOut != NULL ||
        RecordCount > MAXSIZE_T / sizeof(*records) ||
        RecordCount > MAXULONG ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolReady, 0, 0) == 0 ||
        TransactionReserve == (Owner != NULL)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!TransactionReserve &&
        RecordCount > Adapter->BackingPoolPageCount)
        return STATUS_INSUFFICIENT_RESOURCES;
    records_size = RecordCount * sizeof(*records);
    if (records_size > MAXSIZE_T -
                           FIELD_OFFSET(
                               AGXW_ALLOCATION_FALLBACK_BLOCK, Records)) {
        return STATUS_INTEGER_OVERFLOW;
    }
    block_size = FIELD_OFFSET(
                     AGXW_ALLOCATION_FALLBACK_BLOCK, Records) +
                 records_size;
    mdl_stride = AgxwMemoryLeafMdlStride();
    if (mdl_stride == 0u || RecordCount > MAXSIZE_T / mdl_stride)
        return STATUS_INTEGER_OVERFLOW;
    alias_mdl_size = RecordCount * mdl_stride;
    backing_mdl_size = TransactionReserve ? 0u : alias_mdl_size;
    if (RecordCount > MAXSIZE_T / NTASI_AGX_BO_UAT_PAGE_SIZE)
        return STATUS_INTEGER_OVERFLOW;
    block = (PAGXW_ALLOCATION_FALLBACK_BLOCK)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, block_size, RecordsTag);
    if (block == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(block, block_size);
    block->Magic = AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC;
    block->RecordCount = RecordCount;
    block->AllocationSize = block_size;
    block->AliasMdlStride = mdl_stride;
    block->Adapter = Adapter;
    block->AliasMdlStorage = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, alias_mdl_size,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    if (!TransactionReserve) {
        block->BackingMdlStorage = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, backing_mdl_size,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        block->PhysicalPages = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            RecordCount * sizeof(*block->PhysicalPages),
            AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    if (block->AliasMdlStorage == NULL ||
        (!TransactionReserve &&
         (block->BackingMdlStorage == NULL ||
          block->PhysicalPages == NULL))) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(block->AliasMdlStorage, alias_mdl_size);
    if (!TransactionReserve) {
        block->PoolCacheType = Owner->Plan.cached
                                   ? MmCached : MmNonCached;
        RtlZeroMemory(block->BackingMdlStorage, backing_mdl_size);
        RtlZeroMemory(
            block->PhysicalPages,
            RecordCount * sizeof(*block->PhysicalPages));
        status = AgxwBackingPoolLease(
            Adapter, (ULONG)RecordCount, block->PoolCacheType,
            &block->PoolFirstPage, &lease_cpu);
        if (!NT_SUCCESS(status))
            goto fail;
        block->PoolPageCount = (ULONG)RecordCount;
        block->PoolLeaseActive = TRUE;
    }
    records = block->Records;
    for (index = 0u; index < RecordCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = &records[index];
        PMDL alias_mdl =
            (PMDL)((PUCHAR)block->AliasMdlStorage +
                   index * mdl_stride);

        record->Allocation = Owner;
        record->PageIndex = index;
        record->TransactionReserve = TransactionReserve;
        MmInitializeMdl(
            alias_mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
        record->Alias.Mdl = alias_mdl;
        if (!TransactionReserve) {
            PMDL backing_mdl =
                (PMDL)((PUCHAR)block->BackingMdlStorage +
                       index * mdl_stride);
            PPFN_NUMBER pfns;
            SIZE_T subpage;
            uint64_t physical =
                Adapter->BackingPoolHeader.data_base +
                ((uint64_t)block->PoolFirstPage + index) *
                    NTASI_AGX_BO_UAT_PAGE_SIZE;

            block->PhysicalPages[index] = physical;
            MmInitializeMdl(
                backing_mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
            pfns = MmGetMdlPfnArray(backing_mdl);
            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
                 subpage++) {
                pfns[subpage] = (PFN_NUMBER)(
                    (physical + subpage * PAGE_SIZE) >> PAGE_SHIFT);
            }
            backing_mdl->MdlFlags |= MDL_PAGES_LOCKED;
            record->Backing.Mdl = backing_mdl;
            record->Backing.CpuAddress =
                (PUCHAR)lease_cpu +
                index * NTASI_AGX_BO_UAT_PAGE_SIZE;
            record->Backing.PhysicalPages =
                &block->PhysicalPages[index];
            record->Backing.PageCount = 1u;
            record->Backing.Size = NTASI_AGX_BO_UAT_PAGE_SIZE;
            record->Backing.CacheType = block->PoolCacheType;
        }
    }
    *RecordsOut = records;
    return STATUS_SUCCESS;

fail:
    if (block != NULL) {
        records = block->Records;
        for (index = 0u; index < RecordCount; index++)
            AgxwMemorySourceAliasRelease(&records[index].Alias);
        if (block->PoolLeaseActive)
            AgxwBackingPoolRelease(
                Adapter, block->PoolFirstPage, block->PoolPageCount,
                block->PoolCacheType);
        if (block->PhysicalPages != NULL) {
            RtlSecureZeroMemory(
                block->PhysicalPages,
                RecordCount * sizeof(*block->PhysicalPages));
            ExFreePoolWithTag(
                block->PhysicalPages,
                AGXW_ALLOCATION_SHADOW_POOL_TAG);
        }
        if (block->BackingMdlStorage != NULL) {
            RtlSecureZeroMemory(
                block->BackingMdlStorage, backing_mdl_size);
            ExFreePoolWithTag(
                block->BackingMdlStorage,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        }
        if (block->AliasMdlStorage != NULL) {
            RtlSecureZeroMemory(
                block->AliasMdlStorage, alias_mdl_size);
            ExFreePoolWithTag(
                block->AliasMdlStorage,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        }
        RtlSecureZeroMemory(block, block_size);
        ExFreePoolWithTag(block, RecordsTag);
    }
    return status;
}

static VOID AgxwMemoryFallbackRecordsDestroy(
    PAGXW_ALLOCATION_FALLBACK_RECORD Records, SIZE_T RecordCount,
    ULONG RecordsTag)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    SIZE_T index;

    if (Records == NULL)
        return;
    block = CONTAINING_RECORD(
        Records, AGXW_ALLOCATION_FALLBACK_BLOCK, Records);
    if (block->Magic != AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC ||
        block->RecordCount != RecordCount ||
        block->AliasMdlStride != AgxwMemoryLeafMdlStride()) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575833u, (ULONG_PTR)Records,
            (ULONG_PTR)RecordCount, (ULONG_PTR)block->Magic);
    }
    for (index = 0u; Records != NULL && index < RecordCount; index++) {
        AgxwMemorySourceAliasRelease(&Records[index].Alias);
        RtlZeroMemory(&Records[index].Backing,
                      sizeof(Records[index].Backing));
    }
    if (block->PoolLeaseActive) {
        AgxwBackingPoolRelease(
            block->Adapter, block->PoolFirstPage, block->PoolPageCount,
            block->PoolCacheType);
        block->PoolLeaseActive = FALSE;
    }
    if (block->PhysicalPages != NULL) {
        RtlSecureZeroMemory(
            block->PhysicalPages,
            RecordCount * sizeof(*block->PhysicalPages));
        ExFreePoolWithTag(
            block->PhysicalPages,
            AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    if (block->BackingMdlStorage != NULL) {
        RtlSecureZeroMemory(
            block->BackingMdlStorage,
            RecordCount * block->AliasMdlStride);
        ExFreePoolWithTag(
            block->BackingMdlStorage,
            AGXW_ALLOCATION_SHADOW_META_TAG);
    }
    if (block->AliasMdlStorage != NULL) {
        RtlSecureZeroMemory(
            block->AliasMdlStorage,
            RecordCount * block->AliasMdlStride);
        ExFreePoolWithTag(
            block->AliasMdlStorage,
            AGXW_ALLOCATION_SHADOW_META_TAG);
    }
    RtlSecureZeroMemory(block, block->AllocationSize);
    ExFreePoolWithTag(block, RecordsTag);
}

static VOID AgxwMemoryDestroyAllocationFallbackAdmission(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    if (Allocation == NULL)
        return;
    AgxwMemoryFallbackRecordsDestroy(
        Allocation->FallbackRecords, Allocation->ShadowPageCount,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    Allocation->FallbackRecords = NULL;
    AgxwMemoryPrimaryArenaReleaseReservation(Adapter, Allocation);
}

static BOOLEAN AgxwMemorySourceAliasMatches(
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    PPFN_NUMBER pfns;
    SIZE_T subpage;

    if (Alias == NULL || Alias->Mdl == NULL ||
        (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
        SourcePa == NULL) {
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
    PPFN_NUMBER pfns;
    SIZE_T subpage;

    if (Allocation == NULL || SourcePa == NULL || Alias == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Alias->Mdl == NULL ||
        (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0)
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
    Alias->CacheType = Allocation->Plan.cached != 0u
                           ? MmCached : MmWriteCombined;
    return STATUS_SUCCESS;
}

/* Commit may transfer a prepared source identity into an already-live
 * allocation record, but the alias resources themselves are record-owned:
 * the MDL lives inside that record block's AliasMdlStorage. Moving the whole
 * Alias struct makes that pointer cross ownership domains and eventually dangle when the
 * transaction block is reused or destroyed. Rebind only the four PFNs into
 * Destination's anchored MDL after all fallible transaction work has
 * completed. This operation allocates and maps nothing, so commit remains
 * mechanically no-fail. */
static VOID AgxwMemorySourceAliasAdoptCommitted(
    const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_ALLOCATION_SOURCE_ALIAS Destination,
    PAGXW_ALLOCATION_SOURCE_ALIAS Prepared)
{
    PMDL destination_mdl;
    PMDL prepared_mdl;
    NTSTATUS status;

    if (Allocation == NULL || SourcePa == NULL || Destination == NULL ||
        Prepared == NULL || Destination == Prepared ||
        Destination->Mdl == NULL || Prepared->Mdl == NULL ||
        Destination->Mdl == Prepared->Mdl ||
        !AgxwMemorySourceAliasMatches(Prepared, SourcePa)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575834u, (ULONG_PTR)Destination,
            (ULONG_PTR)Prepared, 1u);
    }
    destination_mdl = Destination->Mdl;
    prepared_mdl = Prepared->Mdl;

    AgxwMemorySourceAliasRelease(Destination);
    status = AgxwMemorySourceAliasBind(
        Allocation, SourcePa, Destination);
    if (!NT_SUCCESS(status) || Destination->Mdl != destination_mdl ||
        !AgxwMemorySourceAliasMatches(Destination, SourcePa)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575834u, (ULONG_PTR)Destination,
            (ULONG_PTR)status, 2u);
    }
    AgxwMemorySourceAliasRelease(Prepared);
    if (Prepared->Mdl != prepared_mdl ||
        (Prepared->Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575834u, (ULONG_PTR)Prepared,
            (ULONG_PTR)prepared_mdl, 3u);
    }
}

/* Gather is deliberately separate from publication.  The paging path uses
 * the adapter-owned staging page to prove every source read before it changes
 * the live alias, shadow identity, shadow bytes, or accounting. */
static NTSTATUS AgxwMemoryGatherSourcePageLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    PVOID source_mapping;

    if (Adapter == NULL || Alias == NULL || SourcePa == NULL ||
        Alias->Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(Alias, SourcePa)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* The source pages are CPU-authored through VidMm mappings.  On Apple
     * Silicon, reading those PFNs again through a raw physical-memory path can
     * bypass dirty CPU cache lines and gather stale DRAM (the measured first
     * BG/EOT meta-shader page was all zero).  The durable alias is the exact
     * cache-compatible mapping of the four source PFNs.  Clean it first, then
     * copy through that mapping; publication separately cleans the native
     * 16-KiB shadow MDL for AGX. */
    KeFlushIoBuffers(Alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(
        Adapter->AllocationShadowStaging, source_mapping,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, Alias, source_mapping, 0u);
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
    status = AgxwMemoryGatherSourcePageLocked(
        Adapter, &record->Alias, page->source_pa);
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
    PVOID source_mapping;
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
        !AgxwMemorySourceAliasMatches(alias, page->source_pa)) {
        return STATUS_NOT_FOUND;
    }
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeFlushIoBuffers(backing->Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    for (subpage = 0u; subpage < page->source_count; subpage++) {
        RtlCopyMemory(
            (PUCHAR)source_mapping + subpage * PAGE_SIZE,
            (PUCHAR)backing->CpuAddress + subpage * PAGE_SIZE,
            PAGE_SIZE);
    }
    KeFlushIoBuffers(alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, alias, source_mapping, 0u);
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
 * AGX 16-KiB leaf for an ordinary allocation.  A shared primary is different:
 * SetVidPnSourceAddress can arrive with PrimaryAddress == 0 and without a
 * MAP_APERTURE_SEGMENT ledger, so direct scanout needs one stable,
 * allocation-owned physical identity for every native page.  Force even a
 * directly representable primary group through its already-admitted fallback
 * record; ordinary allocations retain the zero-copy direct encoding. */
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
            DriverProtection, EncodedPte) == 0 &&
        !Allocation->Plan.primary) {
        *Direct = TRUE;
        return STATUS_SUCCESS;
    }

    /* All semantic and attribute checks succeeded.  Either physical
     * contiguity failed, or this is a primary whose full driver-owned page
     * ledger is required by the direct-scanout lifetime contract.  Commit may
     * now publish the already-admitted native record and encode its PA. */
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

    if (page->gpu_dirty != 0u) {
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
    if (page->gpu_dirty != 0u) {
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
    status = AgxwMemoryGatherSourcePageLocked(
        Adapter, &prepared_alias, source_pa);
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
            if (record->TransactionReserve) {
                record->Allocation = NULL;
                record->PageIndex = 0u;
            }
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
            &allocation->SubmissionReferenceCount, 0, 0) != 0) {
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
        alias->Mdl == NULL ||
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
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    ULONG index;
    LONG in_use;
    LONG high_water;

    if (Allocation == NULL || Allocation->FallbackRecords == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    record = &Allocation->FallbackRecords[PageIndex];
    if (record->State != 0u) {
        record = NULL;
        for (index = 0u;
             records != NULL &&
             index < Adapter->AllocationFallbackRecordCapacity;
             index++) {
            if (records[index].State == 0u) {
                record = &records[index];
                break;
            }
        }
    }
    if (record != NULL) {
        if (record->TransactionReserve) {
            record->Allocation = Allocation;
            record->PageIndex = PageIndex;
        } else if (record->Allocation != Allocation ||
                   record->PageIndex != PageIndex) {
            return NULL;
        }
        record->State = 1u;
        in_use = InterlockedIncrement(&Adapter->AllocationFallbackInUse);
        do {
            high_water = InterlockedCompareExchange(
                &Adapter->AllocationFallbackHighWater, 0, 0);
            if (in_use <= high_water)
                break;
        } while (InterlockedCompareExchange(
                     &Adapter->AllocationFallbackHighWater,
                     in_use, high_water) != high_water);
        return record;
    }
    (VOID)InterlockedIncrement(&Adapter->AllocationFallbackExhaustions);
    return NULL;
}

_Use_decl_annotations_
NTSTATUS AgxwAcquireBackingPool(
    PAGXW_ADAPTER Adapter,
    const struct ntasi_agx_resource_range *Range)
{
    struct agxw_backing_pool_v1 header;
    PHYSICAL_ADDRESS physical;
    PHYSICAL_ADDRESS observed;
    PVOID header_mapping = NULL;
    PUCHAR cached_mapping = NULL;
    PUCHAR noncached_mapping = NULL;
    PULONG bitmap = NULL;
    SIZE_T bitmap_bytes;
    SIZE_T cached_bytes =
        (SIZE_T)AGXW_BACKING_POOL_CACHED_PAGE_COUNT *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    SIZE_T noncached_bytes =
        (SIZE_T)AGXW_BACKING_POOL_NONCACHED_PAGE_COUNT *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    ULONG scratch_index;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || Range == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Range->start > (uint64_t)MAXLONGLONG ||
        Range->length > (uint64_t)MAXSIZE_T)
        return STATUS_INVALID_PARAMETER;
    if (Range->length != AGXW_BACKING_POOL_V1_RESERVATION_SIZE ||
        (Range->start & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        Range->start >
            (uint64_t)MAXLONGLONG - (Range->length - 1u))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) != 0) {
        if (Adapter->BackingPoolMapping == NULL ||
            Adapter->BackingPoolData == NULL ||
            Adapter->BackingPoolNonCachedData == NULL ||
            Adapter->BackingPoolMappingLength !=
                (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE ||
            Adapter->BackingPoolCachedDataLength != cached_bytes ||
            Adapter->BackingPoolNonCachedDataLength != noncached_bytes ||
            Adapter->BackingPoolHeader.reservation_base != Range->start ||
            Adapter->BackingPoolHeader.reservation_size != Range->length ||
            Adapter->AllocationFallbackRecords == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        result = agxw_backing_pool_v1_validate(
            Adapter->BackingPoolMapping,
            (size_t)AGXW_BACKING_POOL_V1_HEADER_SIZE,
            Range->start, Range->length, &header);
        return result == AGXW_BACKING_POOL_OK
                   ? STATUS_SUCCESS
                   : STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    physical.QuadPart = (LONGLONG)Range->start;
    header_mapping = MmMapIoSpaceEx(
        physical, (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE,
        PAGE_READWRITE);
    if (header_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    result = agxw_backing_pool_v1_validate(
        header_mapping, (size_t)AGXW_BACKING_POOL_V1_HEADER_SIZE,
        Range->start, Range->length, &header);
    if (result != AGXW_BACKING_POOL_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(header_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart != Range->start) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    /* The cache classes are disjoint physical ranges, so no PFN has the
     * architecturally forbidden cached/noncached CPU alias pair. */
    physical.QuadPart = (LONGLONG)header.data_base;
    cached_mapping = (PUCHAR)MmMapIoSpaceEx(
        physical, cached_bytes, PAGE_READWRITE);
    physical.QuadPart = (LONGLONG)(
        header.data_base + cached_bytes);
    noncached_mapping = (PUCHAR)MmMapIoSpaceEx(
        physical, noncached_bytes, PAGE_READWRITE | PAGE_NOCACHE);
    if (cached_mapping == NULL || noncached_mapping == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    /* O(1) provenance samples prove both cache-class mappings cover exactly
     * their fixed physical partitions. */
    observed = MmGetPhysicalAddress(cached_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart != header.data_base) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(
        cached_mapping + cached_bytes - PAGE_SIZE);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            header.data_base + cached_bytes - PAGE_SIZE) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(noncached_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            header.data_base + cached_bytes) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(
        noncached_mapping + noncached_bytes - PAGE_SIZE);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            header.data_base + header.data_size - PAGE_SIZE) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    bitmap_bytes =
        ((SIZE_T)AGXW_BACKING_POOL_V1_PAGE_COUNT + 31u) / 32u *
        sizeof(ULONG);
    bitmap = (PULONG)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, bitmap_bytes,
        AGXW_BACKING_POOL_BITMAP_TAG);
    if (bitmap == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(bitmap, bitmap_bytes);

    Adapter->BackingPoolHeader = header;
    Adapter->BackingPoolMapping = header_mapping;
    Adapter->BackingPoolData = cached_mapping;
    Adapter->BackingPoolNonCachedData = noncached_mapping;
    Adapter->BackingPoolMappingLength =
        (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE;
    Adapter->BackingPoolCachedDataLength = cached_bytes;
    Adapter->BackingPoolNonCachedDataLength = noncached_bytes;
    Adapter->BackingPoolBitmapBuffer = bitmap;
    Adapter->BackingPoolPageCount = header.page_count;
    RtlInitializeBitMap(
        &Adapter->BackingPoolBitmap, bitmap, header.page_count);
    RtlClearAllBits(&Adapter->BackingPoolBitmap);
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
         scratch_index++) {
        Adapter->AllocationSourceAliasScratch[scratch_index] =
            MmAllocateMappingAddress(
                NTASI_AGX_BO_UAT_PAGE_SIZE,
                AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        if (Adapter->AllocationSourceAliasScratch[scratch_index] == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail_published;
        }
    }
    Adapter->AllocationSourceAliasScratchMask = 0u;
    Adapter->AllocationPrimaryArena = cached_mapping;
    (VOID)InterlockedExchange(&Adapter->BackingPoolLeaseCount, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolLeasedPages, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolHighWaterPages, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolLeaseFailures, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolReady, 1);
    status = AgxwInitializeAllocationFallbackPool(Adapter);
    if (!NT_SUCCESS(status))
        goto fail_published;
    return STATUS_SUCCESS;

fail_published:
    AgxwDestroyAllocationFallbackPool(Adapter);
    (VOID)InterlockedExchange(&Adapter->BackingPoolReady, 0);
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
         scratch_index++) {
        if (Adapter->AllocationSourceAliasScratch[scratch_index] != NULL) {
            MmFreeMappingAddress(
                Adapter->AllocationSourceAliasScratch[scratch_index],
                AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
            Adapter->AllocationSourceAliasScratch[scratch_index] = NULL;
        }
    }
    Adapter->AllocationPrimaryArena = NULL;
    Adapter->BackingPoolBitmapBuffer = NULL;
    Adapter->BackingPoolPageCount = 0u;
    RtlZeroMemory(&Adapter->BackingPoolBitmap,
                  sizeof(Adapter->BackingPoolBitmap));
    RtlZeroMemory(&Adapter->BackingPoolHeader,
                  sizeof(Adapter->BackingPoolHeader));
    Adapter->BackingPoolMapping = NULL;
    Adapter->BackingPoolData = NULL;
    Adapter->BackingPoolNonCachedData = NULL;
    Adapter->BackingPoolMappingLength = 0u;
    Adapter->BackingPoolCachedDataLength = 0u;
    Adapter->BackingPoolNonCachedDataLength = 0u;
fail:
    if (bitmap != NULL) {
        RtlSecureZeroMemory(bitmap, bitmap_bytes);
        ExFreePoolWithTag(bitmap, AGXW_BACKING_POOL_BITMAP_TAG);
    }
    if (noncached_mapping != NULL)
        MmUnmapIoSpace(noncached_mapping, noncached_bytes);
    if (cached_mapping != NULL)
        MmUnmapIoSpace(cached_mapping, cached_bytes);
    if (header_mapping != NULL)
        MmUnmapIoSpace(
            header_mapping,
            (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyBackingPool(PAGXW_ADAPTER Adapter)
{
    ULONG scratch_index;
    SIZE_T bitmap_bytes;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0)
        return STATUS_SUCCESS;
    if (Adapter->AllocationList != NULL || Adapter->AllocationCount != 0u ||
        Adapter->AllocationShadowLookupCount != 0u ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0) != 0 ||
        Adapter->AllocationSourceAliasScratchMask != 0u ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        RtlNumberOfSetBits(&Adapter->BackingPoolBitmap) != 0u)
        return STATUS_DEVICE_BUSY;
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
         scratch_index++) {
        if (Adapter->AllocationSourceAliasScratch[scratch_index] != NULL) {
            MmFreeMappingAddress(
                Adapter->AllocationSourceAliasScratch[scratch_index],
                AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
            Adapter->AllocationSourceAliasScratch[scratch_index] = NULL;
        }
    }
    bitmap_bytes =
        ((SIZE_T)Adapter->BackingPoolPageCount + 31u) / 32u *
        sizeof(ULONG);
    RtlSecureZeroMemory(
        Adapter->BackingPoolBitmapBuffer, bitmap_bytes);
    ExFreePoolWithTag(
        Adapter->BackingPoolBitmapBuffer,
        AGXW_BACKING_POOL_BITMAP_TAG);
    Adapter->BackingPoolBitmapBuffer = NULL;
    RtlZeroMemory(&Adapter->BackingPoolBitmap,
                  sizeof(Adapter->BackingPoolBitmap));
    if (Adapter->BackingPoolNonCachedData != NULL)
        MmUnmapIoSpace(
            Adapter->BackingPoolNonCachedData,
            Adapter->BackingPoolNonCachedDataLength);
    if (Adapter->BackingPoolData != NULL)
        MmUnmapIoSpace(
            Adapter->BackingPoolData,
            Adapter->BackingPoolCachedDataLength);
    if (Adapter->BackingPoolMapping != NULL)
        MmUnmapIoSpace(
            Adapter->BackingPoolMapping,
            Adapter->BackingPoolMappingLength);
    Adapter->BackingPoolMapping = NULL;
    Adapter->BackingPoolData = NULL;
    Adapter->BackingPoolNonCachedData = NULL;
    Adapter->BackingPoolMappingLength = 0u;
    Adapter->BackingPoolCachedDataLength = 0u;
    Adapter->BackingPoolNonCachedDataLength = 0u;
    Adapter->BackingPoolPageCount = 0u;
    Adapter->AllocationPrimaryArena = NULL;
    RtlSecureZeroMemory(
        &Adapter->BackingPoolHeader,
        sizeof(Adapter->BackingPoolHeader));
    RtlZeroMemory(
        &Adapter->BackingPoolResource,
        sizeof(Adapter->BackingPoolResource));
    (VOID)InterlockedExchange(&Adapter->BackingPoolReady, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwInitializeAllocationFallbackPool(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    SIZE_T transaction_size;
    SIZE_T staging_size;
    NTSTATUS status;

    if (Adapter == NULL || Adapter->AllocationFallbackRecords != NULL ||
        Adapter->AllocationLeafTransactionStorage != NULL ||
        Adapter->AllocationLeafTransactionStaging != NULL)
        return STATUS_INVALID_PARAMETER;
    records = NULL;
    status = AgxwMemoryFallbackRecordsProvision(
        Adapter, AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY,
        NULL, TRUE,
        AGXW_ALLOCATION_FALLBACK_TAG,
        &records);
    if (NT_SUCCESS(status)) {
        Adapter->AllocationFallbackRecords = records;
        Adapter->AllocationFallbackRecordCapacity =
            AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY;
    }
    transaction_size =
        FIELD_OFFSET(AGXW_ALLOCATION_LEAF_TRANSACTION, Page) +
        (SIZE_T)AGXW_PAGING_MAX_STAGED_ENTRIES *
            sizeof(AGXW_LEAF_TRANSACTION_PAGE);
    staging_size =
        (SIZE_T)AGXW_PAGING_MAX_STAGED_ENTRIES *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (NT_SUCCESS(status)) {
        Adapter->AllocationLeafTransactionStorage = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, transaction_size,
            AGXW_ALLOCATION_FALLBACK_TAG);
        if (Adapter->AllocationLeafTransactionStorage == NULL)
            status = STATUS_INSUFFICIENT_RESOURCES;
        else
            Adapter->AllocationLeafTransactionStorageSize = transaction_size;
    }
    if (NT_SUCCESS(status)) {
        /* These bytes are transaction-private CPU scratch, never a GPU
         * address. Nonpaged pool therefore supplies the required stability
         * without asking Mm for 2048 physically contiguous 16-KiB chunks. */
        Adapter->AllocationLeafTransactionStaging = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, staging_size,
            AGXW_ALLOCATION_FALLBACK_TAG);
        if (Adapter->AllocationLeafTransactionStaging == NULL)
            status = STATUS_INSUFFICIENT_RESOURCES;
        else
            Adapter->AllocationLeafTransactionStagingSize = staging_size;
    }
    if (!NT_SUCCESS(status)) {
        AgxwDestroyAllocationFallbackPool(Adapter);
        return status;
    }
    (VOID)InterlockedExchange(
        &Adapter->AllocationFallbackCapacity,
        (LONG)AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackInUse, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackHighWater, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackExhaustions, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionInUse, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionFaultAfter, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionPrepareOrdinal, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDestroyAllocationFallbackPool(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;

    if (Adapter == NULL)
        return;
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Adapter->AllocationFallbackRecords;
    AgxwMemoryFallbackRecordsDestroy(
        records, Adapter->AllocationFallbackRecordCapacity,
        AGXW_ALLOCATION_FALLBACK_TAG);
    if (Adapter->AllocationLeafTransactionStorage != NULL) {
        RtlSecureZeroMemory(
            Adapter->AllocationLeafTransactionStorage,
            Adapter->AllocationLeafTransactionStorageSize);
        ExFreePoolWithTag(
            Adapter->AllocationLeafTransactionStorage,
            AGXW_ALLOCATION_FALLBACK_TAG);
    }
    if (Adapter->AllocationLeafTransactionStaging != NULL) {
        RtlSecureZeroMemory(
            Adapter->AllocationLeafTransactionStaging,
            Adapter->AllocationLeafTransactionStagingSize);
        ExFreePoolWithTag(
            Adapter->AllocationLeafTransactionStaging,
            AGXW_ALLOCATION_FALLBACK_TAG);
    }
    Adapter->AllocationFallbackRecords = NULL;
    Adapter->AllocationFallbackRecordCapacity = 0u;
    Adapter->AllocationLeafTransactionStorage = NULL;
    Adapter->AllocationLeafTransactionStorageSize = 0u;
    Adapter->AllocationLeafTransactionStaging = NULL;
    Adapter->AllocationLeafTransactionStagingSize = 0u;
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackCapacity, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackInUse, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionInUse, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionFaultAfter, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionPrepareOrdinal, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwValidateAllocationRemoveReadyLocked(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    /* Allocation retirement already proves every per-allocation display,
     * source-alias writer, and GPU submission reference is zero.  Requiring
     * the list and lookup registry to be empty composes that proof with the
     * adapter-wide scheduler gates before Remove can release the arena MDL. */
    if (Adapter->AllocationList != NULL || Adapter->AllocationCount != 0u ||
        Adapter->AllocationShadowLookupCount != 0u ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->AllocationShadowSubmissionOwned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0) != 0 ||
        Adapter->AllocationSourceAliasScratchMask != 0u ||
        (Adapter->BackingPoolBitmapBuffer != NULL &&
         RtlNumberOfSetBits(&Adapter->BackingPoolBitmap) != 0u)) {
        (VOID)InterlockedIncrement(
            &Adapter->AllocationPrimaryArenaFailureCount);
        (VOID)InterlockedExchange(
            &Adapter->AllocationPrimaryArenaLastStatus,
            (LONG)STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }
    (VOID)InterlockedExchange(
        &Adapter->AllocationPrimaryArenaLastStatus, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static VOID AgxwLeafTransactionSavePreparedBytes(
    PAGXW_ADAPTER Adapter, uint32_t Index)
{
    PVOID destination =
        (PUCHAR)Adapter->AllocationLeafTransactionStaging +
        (SIZE_T)Index * NTASI_AGX_BO_UAT_PAGE_SIZE;

    RtlCopyMemory(
        destination, Adapter->AllocationShadowStaging,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
}

static BOOLEAN AgxwAllocationLeafTransactionFaultInjected(
    PAGXW_ADAPTER Adapter)
{
    LONG ordinal = InterlockedIncrement(
        &Adapter->AllocationLeafTransactionPrepareOrdinal);
    LONG fail_after = InterlockedCompareExchange(
        &Adapter->AllocationLeafTransactionFaultAfter, 0, 0);

    return agxw_page_table_transaction_fault_hit(
               (uint32_t)fail_after, (uint32_t)ordinal) != 0
               ? TRUE
               : FALSE;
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
        Adapter->AllocationLeafTransactionStaging == NULL ||
        (SIZE_T)GroupCount >
            Adapter->AllocationLeafTransactionStagingSize /
                NTASI_AGX_BO_UAT_PAGE_SIZE ||
        InterlockedCompareExchange(
            &Adapter->AllocationLeafTransactionInUse, 1, 0) != 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    transaction = (PAGXW_ALLOCATION_LEAF_TRANSACTION)
        Adapter->AllocationLeafTransactionStorage;
    RtlZeroMemory(transaction, transaction_size);
    transaction->Adapter = Adapter;
    transaction->PageCount = GroupCount;
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionPrepareOrdinal, 0);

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
                alias->Mdl == NULL ||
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
        if (AgxwAllocationLeafTransactionFaultInjected(Adapter)) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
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
        if (!plan->WasBound &&
            !AgxwMemoryShadowLookupCanPublishLocked(
                Adapter,
                plan->PreparedRecord->Backing.PhysicalPages[0])) {
            status = STATUS_OBJECT_NAME_COLLISION;
            goto fail;
        }
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            synthetic[subpage] = source[subpage];
            synthetic[subpage].page_address =
                (plan->WasBound
                     ? plan->OldRecord->Backing.PhysicalPages[0]
                     : plan->PreparedRecord->Backing.PhysicalPages[0]) +
                (uint64_t)subpage * PAGE_SIZE;
            synthetic[subpage].segment = 0u;
        }
        status = AgxwMemorySourceAliasBind(
            allocation, source_pa, &plan->PreparedRecord->Alias);
        if (!NT_SUCCESS(status))
            goto fail;
        status = AgxwMemoryGatherSourcePageLocked(
            Adapter, &plan->PreparedRecord->Alias, source_pa);
        if (!NT_SUCCESS(status))
            goto fail;
        AgxwLeafTransactionSavePreparedBytes(Adapter, index);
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
    PVOID source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Record->Alias, 0u);

    if (source_mapping == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575836u, (ULONG_PTR)Adapter,
                     (ULONG_PTR)Record, 0x200u);

    KeFlushIoBuffers(Record->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        RtlCopyMemory(
            (PUCHAR)source_mapping + subpage * PAGE_SIZE,
            (PUCHAR)Record->Backing.CpuAddress + subpage * PAGE_SIZE,
            PAGE_SIZE);
    }
    KeFlushIoBuffers(Record->Alias.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Record->Alias, source_mapping, 0u);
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
    if (Record->TransactionReserve) {
        Record->Allocation = NULL;
        Record->PageIndex = 0u;
    }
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
        PAGXW_ALLOCATION_FALLBACK_RECORD publish_record;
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
        }
        if (plan->Action == AGXW_LEAF_TRANSACTION_DIRECT) {
            if (plan->WasBound) {
                AgxwMemoryFallbackReleaseCommittedLocked(
                    adapter, old_record);
                (VOID)InterlockedDecrement(
                    &adapter->AllocationShadowBoundPages);
            }
            continue;
        }

        publish_record = plan->PreparedRecord;
        if (plan->WasBound) {
            /* The allocation-owned backing is the stable live identity.  The
             * CPU staging slab protects the old bytes/source binding
             * until every fallible operation has completed.  Commit copies
             * the prepared bytes into that stable backing, then rebinds the
             * allocation record's own MDL/reservation to the prepared source
             * PFNs. The alias-only reserve never owns or publishes a GPU PA,
             * and its record-anchored resources never move. */
            if (old_record == NULL || old_record->TransactionReserve ||
                publish_record == NULL ||
                !publish_record->TransactionReserve ||
                old_record->Allocation != publish_record->Allocation ||
                old_record->PageIndex != publish_record->PageIndex) {
                KeBugCheckEx(
                    DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x41575832u, (ULONG_PTR)old_record,
                    (ULONG_PTR)publish_record, index);
            }
            RtlCopyMemory(
                old_record->Backing.CpuAddress,
                (PUCHAR)adapter->AllocationLeafTransactionStaging +
                    (SIZE_T)index * NTASI_AGX_BO_UAT_PAGE_SIZE,
                NTASI_AGX_BO_UAT_PAGE_SIZE);
            KeFlushIoBuffers(old_record->Backing.Mdl, FALSE, TRUE);
            KeMemoryBarrier();
            AgxwMemorySourceAliasAdoptCommitted(
                old_record->Allocation,
                publish_record->Page.source_pa,
                &old_record->Alias,
                &publish_record->Alias);
            old_record->Page = publish_record->Page;
            RtlZeroMemory(
                &publish_record->Page, sizeof(publish_record->Page));
            publish_record = old_record;
        } else {
            /* The allocation-owned record was admitted before publication,
             * but its bytes remain untouched until every group has prepared.
             * This final copy is no-fail and therefore preserves exact
             * rollback if a later alias bind/gather fails in phase 3. */
            RtlCopyMemory(
                publish_record->Backing.CpuAddress,
                (PUCHAR)adapter->AllocationLeafTransactionStaging +
                    (SIZE_T)index * NTASI_AGX_BO_UAT_PAGE_SIZE,
                NTASI_AGX_BO_UAT_PAGE_SIZE);
            KeFlushIoBuffers(publish_record->Backing.Mdl, FALSE, TRUE);
            KeMemoryBarrier();
        }
        publish_record->State = 2u;
        AgxwMemoryShadowLookupPublishCommittedLocked(
            adapter, publish_record);
        if (plan->WasBound) {
            AgxwMemoryFallbackReleaseCommittedLocked(
                adapter, plan->PreparedRecord);
        }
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
NTSTATUS AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    PVOID SourceBytes, PVOID ShadowBytes, SIZE_T ByteCount,
    uint64_t *SourcePhysicalAddress)
{
    AGXW_ALLOCATION *allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    SIZE_T page_index;
    SIZE_T page_offset;
    SIZE_T subpage;
    SIZE_T subpage_offset;
    PVOID source_mapping;
    NTSTATUS status;

    if (SourcePhysicalAddress != NULL)
        *SourcePhysicalAddress = 0u;
    if (Adapter == NULL || SourceBytes == NULL || ShadowBytes == NULL ||
        SourcePhysicalAddress == NULL || ByteCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    page_offset = (SIZE_T)(PhysicalAddress &
                           (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
    if (ByteCount > NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset)
        return STATUS_BUFFER_TOO_SMALL;
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalAddress, &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    record = AgxwMemoryFallbackAtLocked(allocation, page_index);
    if (record == NULL || record->State != 2u ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
        record->Backing.CpuAddress == NULL || record->Backing.Mdl == NULL ||
        record->Alias.Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(
            &record->Alias, record->Page.source_pa)) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    subpage = page_offset >> PAGE_SHIFT;
    subpage_offset = page_offset & (PAGE_SIZE - 1u);
    if (subpage >= NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
        record->Page.source_pa[subpage] >
            UINT64_MAX - subpage_offset) {
        return STATUS_INTEGER_OVERFLOW;
    }
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &record->Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* This is observation only: use the same all-CPU clean and the same
     * cache-compatible source alias as the production gather, then snapshot
     * both sides without changing either ownership or dirty state. */
    KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(
        SourceBytes,
        (const uint8_t *)source_mapping + page_offset,
        ByteCount);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &record->Alias, source_mapping, 0u);
    RtlCopyMemory(
        ShadowBytes,
        (const uint8_t *)record->Backing.CpuAddress + page_offset,
        ByteCount);
    KeMemoryBarrier();

    *SourcePhysicalAddress =
        record->Page.source_pa[subpage] + subpage_offset;
    return STATUS_SUCCESS;
}

/* A direct 64-KiB VidMm allocation leaf and AGX share physical storage, but
 * that fact alone does not make late CPU writes visible to a non-coherent
 * device. Honeykrisp persistently maps executable pools and writes generated
 * BG/EOT shaders immediately before submit; without this clean, AGX observed
 * zero bytes even though older bytes in the same physical page were present.
 *
 * The bounded stack MDL describes exactly one native AGX 16-KiB leaf and owns
 * no pages or virtual mapping. DeviceLock already serializes publication.
 * KeFlushIoBuffers is the WDM cache-maintenance boundary for DMA: FALSE cleans
 * CPU writes before a device read; TRUE invalidates CPU state before a device
 * write so dirty cache lines cannot later overwrite the GPU result. */
_Use_decl_annotations_
NTSTATUS AgxwFlushDirectPhysicalForDeviceLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    BOOLEAN DeviceWritesMemory)
{
    typedef struct _AGXW_DIRECT_FLUSH_MDL {
        MDL Mdl;
        PFN_NUMBER Pfn[NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE];
    } AGXW_DIRECT_FLUSH_MDL;
    const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
    AGXW_DIRECT_FLUSH_MDL flush_mdl;
    PMDL mdl = &flush_mdl.Mdl;
    PPFN_NUMBER pfns;
    PVOID mapped_address;
    ULONG subpage;

    _Static_assert(
        FIELD_OFFSET(AGXW_DIRECT_FLUSH_MDL, Pfn) == sizeof(MDL),
        "direct flush PFNs immediately follow MDL");
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        PhysicalAddress == 0u ||
        (PhysicalAddress & page_mask) != 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        PhysicalAddress > AGXW_PHYSICAL_ADDRESS_LIMIT -
                              NTASI_AGX_BO_UAT_PAGE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&flush_mdl, sizeof(flush_mdl));
    MmInitializeMdl(mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    if (pfns == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE;
         subpage++) {
        pfns[subpage] = (PFN_NUMBER)(
            (PhysicalAddress + (uint64_t)subpage * PAGE_SIZE) >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;

    /* A PFN array names DMA pages, but it is not itself a CPU cache range.
     * Give the MDL a transient system alias so the ARM64 implementation of
     * KeFlushIoBuffers can clean/invalidate an address for these exact pages.
     * VidMm retains page ownership; the alias is removed before DeviceLock is
     * released and does not extend allocation lifetime. */
    mapped_address = MmMapLockedPagesSpecifyCache(
        mdl, KernelMode, MmCached, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (mapped_address == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeFlushIoBuffers(mdl, DeviceWritesMemory, TRUE);
    KeMemoryBarrier();
    MmUnmapLockedPages(mapped_address, mdl);
    return STATUS_SUCCESS;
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
    if (AgxwMemoryFallbackAtLocked(
            Reference->Allocation, Reference->PageIndex) == NULL)
        return STATUS_RETRY;
    if (page->gpu_dirty != 0u)
        return STATUS_DEVICE_BUSY;
    if (ntasi_agx_bo_shadow_mark_gpu_dirty(page) !=
        NTASI_AGX_BO_BACKING_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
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
    PVOID source_mapping = NULL;
    SIZE_T subpage;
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
            /* VidMm detached this aperture before the Event completion
             * worker could copy the private shadow back.  The captured PFNs
             * may already have been recycled, so neither the retained alias
             * nor any source byte is safe to touch.  This condition cannot
             * become copyable by retrying: the mapping ledger is the sole
             * source-lifetime authority.  Finalize the token-owned shadow as
             * a discarded stale write and let the already-observed firmware
             * terminal reach dxgkrnl.  Keeping it dirty returned STATUS_RETRY
             * forever, stranded the ordered fence head, and caused 0x116.
             *
             * The allocation/ref and dirty-page ledgers are released by the
             * common tail below, exactly as for an explicit failed terminal;
             * only the Windows-visible successful scheduler outcome remains
             * unchanged. */
            CopyOut = FALSE;
        }
    }
    if (CopyOut) {
        if (alias->Mdl == NULL ||
            !AgxwMemorySourceAliasMatches(alias, Reference->SourcePa))
            return STATUS_NOT_FOUND;
        source_mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, alias, 0u);
        if (source_mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        KeFlushIoBuffers(
            backing->Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            RtlCopyMemory(
                (PUCHAR)source_mapping + subpage * PAGE_SIZE,
                (PUCHAR)backing->CpuAddress + subpage * PAGE_SIZE,
                PAGE_SIZE);
        }
        KeFlushIoBuffers(alias->Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, alias, source_mapping, 0u);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyOutBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    }
    if (page->gpu_dirty != 0u) {
        if (ntasi_agx_bo_shadow_complete_copy_out(page) !=
            NTASI_AGX_BO_BACKING_OK) {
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
    PAGXW_ALLOCATION allocation;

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
        SIZE_T record_index;

        if (!AgxwAllocationValid(allocation, Adapter) ||
            allocation->FallbackRecords == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        for (record_index = 0u;
             record_index < allocation->ShadowPageCount; record_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &allocation->FallbackRecords[record_index];
            NTSTATUS status;

            if (record->State != 2u)
                continue;
            if (record->Allocation != allocation ||
                record->PageIndex != record_index)
                return STATUS_INVALID_DEVICE_STATE;
            if (record->Page.gpu_dirty == 0u)
                continue;
            /* Ownership proof before the shadow->source write-back. */
            if (!AgxwAllocationSourcePagesMapped(
                    Adapter, allocation, record->Page.source_pa)) {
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
                Adapter, allocation, record_index);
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
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSyncAllocationsToShadowLocked(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION allocation;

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
        SIZE_T record_index;

        if (!AgxwAllocationValid(allocation, Adapter) ||
            allocation->FallbackRecords == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        for (record_index = 0u;
             record_index < allocation->ShadowPageCount; record_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &allocation->FallbackRecords[record_index];
            NTSTATUS status;

            if (record->State != 2u)
                continue;
            if (record->Allocation != allocation ||
                record->PageIndex != record_index)
                return STATUS_INVALID_DEVICE_STATE;
            /* Only fully-bound pages have a gathered 4x4 KiB source set; an
             * unbound or partially-bound page has nothing to gather yet. */
            if (record->Page.bound == 0u ||
                record->Page.source_count !=
                    NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
                record->Page.gpu_dirty != 0u)
                continue;
            status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, allocation, record_index);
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

/* DeviceLock is held at IRQL <= APC_LEVEL.  The diagnostic display worker
 * enters at PASSIVE_LEVEL, then ExAcquireFastMutex(DcpRuntimeLock) raises it
 * to APC_LEVEL before this helper is called.  The copy path is nonpageable;
 * its reserved-alias mapping helpers have the same APC ceiling.  Requiring
 * exact PASSIVE here made every diagnostic/inherited-framebuffer copy reject
 * at ENTRY even though the allocation and aperture ledger were valid.
 *
 * PrimaryAddress is an aperture segment offset, not an
 * allocation-relative byte offset. Prove that every covered page is still
 * mapped to this canonical allocation, then copy from the PFNs snapshotted
 * while VidMm's MAP_APERTURE_SEGMENT MDL was valid. */
_Use_decl_annotations_
BOOLEAN AgxwCopyApertureAllocationToBufferLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t ApertureOffset, PVOID Destination, SIZE_T Length)
{
    AGXW_ALLOCATION *allocation;
    uint64_t supplied_offset = ApertureOffset;
    NTSTATUS resolve_status;
    SIZE_T first_page;
    SIZE_T first_byte;
    SIZE_T required_pages;
    SIZE_T covered_pages = 0u;
    SIZE_T copied_bytes = 0u;

    if (Adapter == NULL)
        return FALSE;
    (VOID)InterlockedIncrement(
        &Adapter->DisplayCompatibilityCopyAttemptCount);
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_ENTRY, STATUS_PENDING,
        MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);

    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL || Destination == NULL || Length == 0u ||
        Length > allocation->Plan.allocation_size ||
        Adapter->AperturePagePfns == NULL ||
        Adapter->ApertureMappings == NULL ||
        KeGetCurrentIrql() > APC_LEVEL) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_ENTRY,
            STATUS_INVALID_PARAMETER, MAXSIZE_T, 0u,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);
        return FALSE;
    }
    resolve_status = AgxwResolveDisplayApertureOffsetLocked(
        Adapter, allocation, Length, &ApertureOffset, NULL);
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_RESOLVE, resolve_status,
        MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);
    if (resolve_status == STATUS_NOT_FOUND && supplied_offset == 0u) {
        SIZE_T failed_page = MAXSIZE_T;
        ULONG failed_state = 0u;
        ULONG failed_predicate = AGXW_CDD_FB_PRED_NONE;
        NTSTATUS fallback_status = AgxwMemoryCompleteFallbackReadyLocked(
            Adapter, allocation, TRUE, TRUE,
            &failed_page, &failed_predicate);
        (VOID)failed_predicate;

        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_VALIDATE,
            fallback_status, failed_page, failed_state,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_FALLBACK_BACKING, Length);
        if (!NT_SUCCESS(fallback_status))
            return FALSE;
        fallback_status = AgxwMemoryCopyCompleteFallbackToBufferLocked(
            Adapter, allocation, Destination, Length,
            &failed_page, &failed_state);
        AgxwDisplayCompatibilityCopyTrace(
            Adapter,
            NT_SUCCESS(fallback_status)
                ? AGXW_DISPLAY_COMPAT_COPY_STAGE_COMPLETE
                : AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_COPY,
            fallback_status, failed_page, failed_state,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_FALLBACK_BACKING, Length);
        if (NT_SUCCESS(fallback_status)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompatibilityCopySuccessCount);
            return TRUE;
        }
        return FALSE;
    }
    if (!NT_SUCCESS(resolve_status) ||
        ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        (uint64_t)Length >
            (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_RESOLVE,
            NT_SUCCESS(resolve_status) ? STATUS_INVALID_PARAMETER
                                       : resolve_status,
            MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);
        return FALSE;
    }
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
        STATUS_PENDING, MAXSIZE_T, 0u,
        AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
    first_page = (SIZE_T)(ApertureOffset / PAGE_SIZE);
    first_byte = (SIZE_T)(ApertureOffset & (PAGE_SIZE - 1u));
    if (Length > MAXSIZE_T - first_byte) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
            STATUS_INTEGER_OVERFLOW, first_page, 0u,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
        return FALSE;
    }
    required_pages =
        (first_byte + Length + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (required_pages == 0u || first_page > Adapter->AperturePageCount ||
        required_pages > Adapter->AperturePageCount - first_page) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
            STATUS_INVALID_PARAMETER, first_page, 0u,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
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
                AgxwDisplayCompatibilityCopyTrace(
                    Adapter,
                    AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
                    STATUS_INVALID_DEVICE_STATE, aperture_page, 0u,
                    AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
                return FALSE;
            }
            span = mapping->NumberOfPages - relative;
            if (span > required_pages - covered_pages) {
                span = required_pages - covered_pages;
            }
            break;
        }
        if (span == 0u) {
            AgxwDisplayCompatibilityCopyTrace(
                Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
                STATUS_NOT_FOUND, aperture_page, 0u,
                AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
            return FALSE;
        }
        while (span != 0u) {
            if (Adapter->AperturePagePfns[aperture_page] ==
                    AGXW_APERTURE_INVALID_PFN ||
                (uint64_t)Adapter->AperturePagePfns[aperture_page] >=
                    (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
                AgxwDisplayCompatibilityCopyTrace(
                    Adapter,
                    AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
                    STATUS_INVALID_ADDRESS, aperture_page, 0u,
                    AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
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
            AgxwDisplayCompatibilityCopyTrace(
                Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_COPY,
                NT_SUCCESS(status) ? STATUS_PARTIAL_COPY : status,
                page_index, 0u,
                AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
            return FALSE;
        }
        RtlCopyMemory(
            (PUCHAR)Destination + copied_bytes,
            Adapter->AllocationShadowStaging, bytes);
        copied_bytes += bytes;
    }
    KeMemoryBarrier();
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_COMPLETE, STATUS_SUCCESS,
        MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
    (VOID)InterlockedIncrement(
        &Adapter->DisplayCompatibilityCopySuccessCount);
    return TRUE;
}

/* A section-backed shared primary still owns an aperture mapping, but VidMm's
 * SetVidPnSourceAddress address may describe the section-residency view rather
 * than our hardware aperture offset. Resolve the scanout address from the
 * canonical allocation-owned ledger. Because the current ledger has no
 * allocation-relative offset, accept only one unambiguous mapping of the
 * complete allocation; partial or duplicate mappings fail closed. DeviceLock
 * is held at PASSIVE_LEVEL. */
static NTSTATUS AgxwResolveDisplayApertureOffsetLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T Length, uint64_t *ResolvedOffset,
    struct agxw_aperture_resolve_diag *Diag)
{
    SIZE_T required_pages;
    SIZE_T allocation_pages;
    SIZE_T base_offset = 0u;
    SIZE_T covered_pages = 0u;
    BOOLEAN found = FALSE;
    ULONG mapping_index;

    if (Diag != NULL)
        RtlZeroMemory(Diag, sizeof(*Diag));
    if (Adapter == NULL || Allocation == NULL || ResolvedOffset == NULL ||
        Length == 0u || Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL)
        return STATUS_INVALID_PARAMETER;
    required_pages =
        (Length + PAGE_SIZE - 1u) / PAGE_SIZE;
    if ((Allocation->Plan.allocation_size & (PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_DEVICE_STATE;
    allocation_pages =
        (SIZE_T)(Allocation->Plan.allocation_size / PAGE_SIZE);
    if (required_pages == 0u ||
        required_pages > Adapter->AperturePageCount ||
        allocation_pages == 0u ||
        allocation_pages > Adapter->AperturePageCount ||
        required_pages > allocation_pages)
        return STATUS_INVALID_PARAMETER;
    if (Diag != NULL)
        Diag->AllocationPages = allocation_pages;

    /* Pass 1 -- locate allocation byte zero.  VidMm is free to build one
     * allocation out of several MapApertureSegment calls (64-KiB chunks are
     * routine once Use64KBPages is in play), so the base is the mapping whose
     * allocation-relative offset is zero, not "the one mapping that happens to
     * span everything".  A duplicate base would make the primary's byte zero
     * ambiguous, so it fails closed exactly as before. */
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        AGXW_ALLOCATION *mapped_allocation;

        if (!mapping->InUse || mapping->Dummy || mapping->Generation == 0u ||
            mapping->NumberOfPages == 0u ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        mapped_allocation = AgxwAllocationFromDriverHandle(
            mapping->Allocation, Adapter);
        if (mapped_allocation != Allocation)
            continue;
        if (Diag != NULL) {
            Diag->MappingMatches++;
            Diag->MappedPages += mapping->NumberOfPages;
        }
        if (mapping->AllocationPageOffset != 0u)
            continue;
        /* Byte zero must stay UAT-subpage aligned: the row copies alias
         * aperture PFNs through 16-KiB shadow groups. */
        if ((mapping->OffsetInPages &
             (NTASI_AGX_BO_SHADOW_MAX_SUBPAGES - 1u)) != 0u) {
            if (Diag != NULL)
                Diag->RejectAlign++;
            continue;
        }
        if (found)
            return STATUS_INVALID_DEVICE_STATE;
        found = TRUE;
        base_offset = mapping->OffsetInPages;
        if (Diag != NULL) {
            Diag->BaseFound = TRUE;
            Diag->BaseOffsetPages = mapping->OffsetInPages;
            Diag->BasePageCount = mapping->NumberOfPages;
        }
    }
    if (!found)
        return STATUS_NOT_FOUND;

    /* Pass 2 -- prove the first Length bytes are one contiguous segment run
     * starting at the base.  The row copies index Adapter->AperturePagePfns
     * by absolute segment page, so contiguity in the segment is the whole
     * requirement; how many Map calls built it is irrelevant.  Every chunk
     * must therefore sit at base + its own allocation-relative offset.
     * Mappings cannot overlap (AgxwMapApertureSegment refuses that), so the
     * clipped page counts sum without double counting and reaching
     * required_pages proves complete tiling. */
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        AGXW_ALLOCATION *mapped_allocation;
        SIZE_T available;
        SIZE_T contribution;

        if (!mapping->InUse || mapping->Dummy || mapping->Generation == 0u ||
            mapping->NumberOfPages == 0u)
            continue;
        mapped_allocation = AgxwAllocationFromDriverHandle(
            mapping->Allocation, Adapter);
        if (mapped_allocation != Allocation)
            continue;
        if (mapping->AllocationPageOffset > allocation_pages ||
            mapping->NumberOfPages >
                allocation_pages - mapping->AllocationPageOffset)
            return STATUS_INVALID_DEVICE_STATE;
        if (mapping->OffsetInPages !=
            base_offset + mapping->AllocationPageOffset) {
            /* A chunk that is not where the base says it should be means the
             * allocation is not one contiguous segment run, so the aperture
             * row copies cannot address it.  Report NOT_FOUND, not a device
             * fault: the ledger is intact, this allocation simply is not
             * resolvable this way, and NOT_FOUND is the one status the callers
             * treat as "try the shadow fallback instead". */
            if (Diag != NULL)
                Diag->RejectDiscontiguous++;
            return STATUS_NOT_FOUND;
        }
        if (mapping->AllocationPageOffset >= required_pages)
            continue;
        available = required_pages - mapping->AllocationPageOffset;
        contribution = mapping->NumberOfPages < available
                           ? mapping->NumberOfPages
                           : available;
        covered_pages += contribution;
    }
    if (Diag != NULL)
        Diag->ContiguousPages = covered_pages;
    if (covered_pages != required_pages)
        return STATUS_NOT_FOUND;
    if (base_offset > Adapter->AperturePageCount ||
        required_pages > Adapter->AperturePageCount - base_offset)
        return STATUS_INVALID_ADDRESS;

    *ResolvedOffset = (uint64_t)base_offset * PAGE_SIZE;
    return STATUS_SUCCESS;
}

/* CDD's basic-display Present stream copies a CPU-authored shadow surface into
 * the section-backed primary selected earlier by SetVidPnSourceAddress.  AGX
 * cannot execute that privileged internal context, so use bounded aliases of
 * the exact VidMm PFNs retained by the aperture ledger.  Sixteen pages keeps
 * each mapping at one WDDM large page while allowing discontiguous PFNs. */
#define AGXW_CDD_ALIAS_PAGE_CAPACITY \
    (AGXW_WDDM_LARGE_PAGE_SIZE / PAGE_SIZE)

typedef struct _AGXW_CDD_ALIAS_MDL {
    MDL Mdl;
    PFN_NUMBER Pfns[AGXW_CDD_ALIAS_PAGE_CAPACITY];
} AGXW_CDD_ALIAS_MDL, *PAGXW_CDD_ALIAS_MDL;

typedef struct _AGXW_CDD_MAPPED_SPAN {
    PVOID Mapping;
    PUCHAR Bytes;
    SIZE_T ByteCount;
    PMDL Mdl;
} AGXW_CDD_MAPPED_SPAN, *PAGXW_CDD_MAPPED_SPAN;

_Static_assert(
    FIELD_OFFSET(AGXW_CDD_ALIAS_MDL, Pfns) == sizeof(MDL),
    "CDD alias MDL PFN vector must immediately follow MDL");
_Static_assert(AGXW_CDD_ALIAS_PAGE_CAPACITY != 0u,
               "CDD alias must map at least one page");

static ULONG AgxwCddAllocationStateLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    ULONG state = 0u;
    uint64_t pitch;
    uint64_t bytes;

    if (!AgxwAllocationValid(Allocation, Adapter))
        return state;
    state |= AGXW_CDD_ALLOCATION_STATE_VALID;
    if (Allocation->Describable)
        state |= AGXW_CDD_ALLOCATION_STATE_DESCRIBABLE;
    if (Allocation->Plan.cpu_visible)
        state |= AGXW_CDD_ALLOCATION_STATE_CPU_VISIBLE;
    if (Allocation->Plan.vm_private)
        state |= AGXW_CDD_ALLOCATION_STATE_VM_PRIVATE;
    if (Allocation->Plan.shareable)
        state |= AGXW_CDD_ALLOCATION_STATE_SHAREABLE;
    if (Allocation->Plan.primary)
        state |= AGXW_CDD_ALLOCATION_STATE_PRIMARY;
    if (Allocation->Format == D3DDDIFMT_A8R8G8B8)
        state |= AGXW_CDD_ALLOCATION_STATE_FORMAT_A8;
    if (Allocation->Format == D3DDDIFMT_X8R8G8B8)
        state |= AGXW_CDD_ALLOCATION_STATE_FORMAT_X8;
    if (Allocation->Width == 0u || Allocation->Height == 0u)
        return state;
    state |= AGXW_CDD_ALLOCATION_STATE_GEOMETRY;
    pitch = (uint64_t)Allocation->Width * UINT64_C(4);
    if (pitch == 0u || pitch > MAXULONG ||
        pitch > UINT64_MAX / (uint64_t)Allocation->Height) {
        return state;
    }
    bytes = pitch * (uint64_t)Allocation->Height;
    if (bytes != 0u && bytes <= Allocation->Plan.allocation_size &&
        Allocation->Plan.allocation_size <= (uint64_t)MAXSIZE_T) {
        state |= AGXW_CDD_ALLOCATION_STATE_LAYOUT_FITS;
    }
    return state;
}

/* A WDDM 2 no-patching Present is scheduled only after VidMm has made its
 * allocation references resident, but section-backed GDI allocations do not
 * acquire a MAP_APERTURE_SEGMENT entry.  The retained 4K->16K fallback ledger
 * is the only driver-owned CPU/scanout identity in that case.  Validate the
 * complete allocation before a caller reads, writes, or pins even one page;
 * this helper is deliberately pure and never changes a counter or page. */
static NTSTATUS AgxwMemoryCompleteFallbackReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, BOOLEAN RequireLiveDisplay,
    SIZE_T *FailedPage, ULONG *FailedPredicate)
{
    SIZE_T expected_pages;
    SIZE_T page_index;

    if (FailedPage != NULL)
        *FailedPage = MAXSIZE_T;
    if (FailedPredicate != NULL)
        *FailedPredicate = AGXW_CDD_FB_PRED_NONE;

    if (Adapter == NULL ||
        !AgxwAllocationValid(Allocation, Adapter) ||
        !Allocation->Describable || !Allocation->Plan.cpu_visible ||
        Allocation->Plan.vm_private || !Allocation->Plan.shareable ||
        (RequirePrimary && !Allocation->Plan.primary) ||
        (RequireLiveDisplay &&
         InterlockedCompareExchange(
             &Allocation->DisplayReferenceCount, 0, 0) <= 0) ||
        Allocation->Width == 0u || Allocation->Height == 0u ||
        (Allocation->Format != D3DDDIFMT_A8R8G8B8 &&
         Allocation->Format != D3DDDIFMT_X8R8G8B8) ||
        Allocation->Plan.allocation_size == 0u ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T ||
        (Allocation->Plan.allocation_size &
         (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        Allocation->FallbackRecords == NULL) {
        if (FailedPredicate != NULL)
            *FailedPredicate = AGXW_CDD_FB_PRED_GATE;
        return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
    }
    expected_pages = (SIZE_T)(
        Allocation->Plan.allocation_size / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (expected_pages == 0u ||
        expected_pages != Allocation->ShadowPageCount) {
        if (FailedPredicate != NULL)
            *FailedPredicate = AGXW_CDD_FB_PRED_PAGE_COUNT;
        return STATUS_INVALID_BUFFER_SIZE;
    }
    for (page_index = 0u; page_index < expected_pages; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[page_index];
        AGXW_ALLOCATION *lookup_allocation = NULL;
        SIZE_T lookup_page = 0u;
        uint64_t physical;

        ULONG predicate = AGXW_CDD_FB_PRED_NONE;

        if (record->State != 2u)
            predicate = AGXW_CDD_FB_PRED_STATE;
        else if (record->Allocation != Allocation)
            predicate = AGXW_CDD_FB_PRED_OWNER;
        else if (record->PageIndex != page_index)
            predicate = AGXW_CDD_FB_PRED_PAGE_INDEX;
        else if (record->Page.bound == 0u)
            predicate = AGXW_CDD_FB_PRED_UNBOUND;
        else if (record->Page.source_count !=
                 NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
            predicate = AGXW_CDD_FB_PRED_SUBPAGES;
        else if (record->Page.gpu_dirty != 0u)
            predicate = AGXW_CDD_FB_PRED_GPU_DIRTY;
        else if (record->Alias.Mdl == NULL ||
                 !AgxwMemorySourceAliasMatches(
                     &record->Alias, record->Page.source_pa))
            predicate = AGXW_CDD_FB_PRED_ALIAS;
        else if (record->Backing.Mdl == NULL ||
                 record->Backing.CpuAddress == NULL ||
                 record->Backing.PhysicalPages == NULL ||
                 record->Backing.PageCount != 1u ||
                 record->Backing.Size != NTASI_AGX_BO_UAT_PAGE_SIZE)
            predicate = AGXW_CDD_FB_PRED_BACKING;
        else if (record->Lookup.Allocation != Allocation ||
                 record->Lookup.PageIndex != page_index ||
                 record->Lookup.Record != record ||
                 record->Lookup.Generation == 0u)
            predicate = AGXW_CDD_FB_PRED_LOOKUP;
        if (predicate != AGXW_CDD_FB_PRED_NONE) {
            if (FailedPage != NULL)
                *FailedPage = page_index;
            if (FailedPredicate != NULL)
                *FailedPredicate = predicate;
            return STATUS_INVALID_DEVICE_STATE;
        }
        physical = record->Backing.PhysicalPages[0];
        if (physical == 0u ||
            physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
            record->Lookup.PhysicalAddress != physical ||
            !NT_SUCCESS(AgxwFindAllocationShadowPhysicalLocked(
                Adapter, physical, &lookup_allocation, &lookup_page)) ||
            lookup_allocation != Allocation || lookup_page != page_index) {
            if (FailedPage != NULL)
                *FailedPage = page_index;
            if (FailedPredicate != NULL)
                *FailedPredicate = AGXW_CDD_FB_PRED_PHYSICAL;
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return STATUS_SUCCESS;
}

static ULONG AgxwDisplayCompatibilityRecordState(
    const AGXW_ALLOCATION_FALLBACK_RECORD *Record)
{
    ULONG state = 0u;

    if (Record == NULL)
        return state;
    if (Record->State == 2u)
        state |= 0x01u;
    if (Record->Page.bound != 0u)
        state |= 0x02u;
    if (Record->Page.gpu_dirty != 0u)
        state |= 0x04u;
    if (Record->Alias.Mdl != NULL)
        state |= 0x08u;
    if (Record->Backing.Mdl != NULL &&
        Record->Backing.CpuAddress != NULL)
        state |= 0x10u;
    if (Record->Lookup.Generation != 0u)
        state |= 0x20u;
    return state;
}

static VOID AgxwDisplayCompatibilityCopyTrace(
    PAGXW_ADAPTER Adapter,
    enum agxw_display_compatibility_copy_stage Stage,
    NTSTATUS Status, SIZE_T PageIndex, ULONG PageState,
    enum agxw_display_compatibility_copy_source Source,
    SIZE_T Length)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastPageIndex,
        PageIndex > (SIZE_T)MAXLONG ? -1 : (LONG)PageIndex);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastPageState, (LONG)PageState);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastSource, (LONG)Source);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastLength,
        Length > (SIZE_T)MAXLONG ? MAXLONG : (LONG)Length);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastStage, (LONG)Stage);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastStatus, (LONG)Status);
}

static NTSTATUS AgxwMemoryCopyCompleteFallbackToBufferLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    PVOID Destination, SIZE_T Length, SIZE_T *FailedPage,
    ULONG *FailedState)
{
    SIZE_T copied = 0u;

    if (FailedPage != NULL)
        *FailedPage = MAXSIZE_T;
    if (FailedState != NULL)
        *FailedState = 0u;
    if (Adapter == NULL || Allocation == NULL || Destination == NULL ||
        Length == 0u || Length > Allocation->Plan.allocation_size)
        return STATUS_INVALID_PARAMETER;
    while (copied < Length) {
        SIZE_T page_index = copied / NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T page_offset = copied &
            (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
        SIZE_T chunk = Length - copied;
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[page_index];
        PAGXW_KERNEL_ALLOCATION backing = &record->Backing;
        ULONG record_state =
            AgxwDisplayCompatibilityRecordState(record);

        if (chunk > NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset)
            chunk = NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset;
        if ((record_state & (0x01u | 0x02u | 0x08u | 0x10u | 0x20u)) !=
                (0x01u | 0x02u | 0x08u | 0x10u | 0x20u) ||
            (record_state & 0x04u) != 0u ||
            record->Allocation != Allocation ||
            record->PageIndex != page_index ||
            backing->Size != NTASI_AGX_BO_UAT_PAGE_SIZE) {
            if (FailedPage != NULL)
                *FailedPage = page_index;
            if (FailedState != NULL)
                *FailedState = record_state;
            return STATUS_INVALID_DEVICE_STATE;
        }
        /* ReferenceDisplayPhysicalPages copied every clean VidMm alias into
         * this stable AGBP backing before MapScanout published it to DCP.
         * Every later fallback CDD write mirrors destination bytes into the
         * same backing.  Reading it directly is therefore both coherent and
         * bounded; remapping 1,452 aliases again was redundant and could fail
         * halfway through the emergency completion path. */
        KeFlushIoBuffers(backing->Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            (PUCHAR)Destination + copied,
            (const PUCHAR)backing->CpuAddress + page_offset,
            chunk);
        copied += chunk;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddAllocationReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, uint64_t *ApertureOffset,
    NTSTATUS *ResolverStatus,
    struct agxw_aperture_resolve_diag *Diag)
{
    uint64_t pitch;
    uint64_t bytes;
    NTSTATUS status;

    if (ResolverStatus == NULL)
        return STATUS_INVALID_PARAMETER;
    *ResolverStatus = STATUS_PENDING;
    if (Adapter == NULL || Allocation == NULL || ApertureOffset == NULL ||
        !AgxwAllocationValid(Allocation, Adapter) ||
        !Allocation->Describable || !Allocation->Plan.cpu_visible ||
        Allocation->Plan.vm_private || !Allocation->Plan.shareable ||
        (RequirePrimary && !Allocation->Plan.primary) ||
        Allocation->Width == 0u || Allocation->Height == 0u ||
        (Allocation->Format != D3DDDIFMT_A8R8G8B8 &&
         Allocation->Format != D3DDDIFMT_X8R8G8B8)) {
        return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
    }
    pitch = (uint64_t)agxw_alloc_pitch(
        (uint32_t)Allocation->Width, Allocation->Plan.flags);
    if (pitch == 0u ||
        pitch > UINT64_MAX / (uint64_t)Allocation->Height) {
        return STATUS_INTEGER_OVERFLOW;
    }
    bytes = pitch * (uint64_t)Allocation->Height;
    if (pitch > MAXULONG || bytes == 0u ||
        bytes > Allocation->Plan.allocation_size ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T) {
        return STATUS_INVALID_BUFFER_SIZE;
    }
    status = AgxwResolveDisplayApertureOffsetLocked(
        Adapter, Allocation, (SIZE_T)Allocation->Plan.allocation_size,
        ApertureOffset, Diag);
    *ResolverStatus = status;
    if (!NT_SUCCESS(status))
        return status;
    if (*ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        Allocation->Plan.allocation_size >
            (uint64_t)Adapter->ApertureSegmentSize - *ApertureOffset) {
        return STATUS_INVALID_ADDRESS;
    }
    return STATUS_SUCCESS;
}

/* Patch supplies the resident segment-one offset selected by VidMm. Validate
 * that it still denotes one complete, unique allocation mapping and preflight
 * every PFN before the first destination byte is changed. DeviceLock excludes
 * Map/UnmapAperture mutations for the duration of the later row copies. */
static NTSTATUS AgxwCddAllocationReadyAtOffsetLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, uint64_t ApertureOffset,
    NTSTATUS *ResolverStatus)
{
    SIZE_T allocation_pages;
    SIZE_T first_page;
    SIZE_T page;
    ULONG mapping_index;
    BOOLEAN found = FALSE;
    NTSTATUS status;
    uint64_t ignored = 0u;

    if (ResolverStatus == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwCddAllocationReadyLocked(
        Adapter, Allocation, RequirePrimary, &ignored, ResolverStatus, NULL);
    if (NT_SUCCESS(status)) {
        /* The generic validator resolved whichever mapping was live. The
         * patched address is authoritative, so require exact agreement. */
        if (ignored != ApertureOffset) {
            *ResolverStatus = STATUS_INVALID_ADDRESS;
            return STATUS_INVALID_ADDRESS;
        }
    } else if (*ResolverStatus != STATUS_NOT_FOUND) {
        return status;
    }

    /* A NOT_FOUND result above can only occur before the Patch residency
     * transition becomes visible. Re-run the metadata-independent exact
     * mapping proof using the patched offset. */
    if (Adapter == NULL || Allocation == NULL ||
        (ApertureOffset & (PAGE_SIZE - 1u)) != 0u ||
        (Allocation->Plan.allocation_size & (PAGE_SIZE - 1u)) != 0u ||
        Allocation->Plan.allocation_size == 0u ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T ||
        ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        Allocation->Plan.allocation_size >
            (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL) {
        *ResolverStatus = STATUS_INVALID_ADDRESS;
        return STATUS_INVALID_ADDRESS;
    }
    allocation_pages =
        (SIZE_T)(Allocation->Plan.allocation_size / PAGE_SIZE);
    first_page = (SIZE_T)(ApertureOffset / PAGE_SIZE);
    if (allocation_pages == 0u ||
        first_page > Adapter->AperturePageCount ||
        allocation_pages > Adapter->AperturePageCount - first_page) {
        *ResolverStatus = STATUS_INVALID_ADDRESS;
        return STATUS_INVALID_ADDRESS;
    }
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        AGXW_ALLOCATION *mapped_allocation;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Generation == 0u ||
            mapping->OffsetInPages != first_page ||
            mapping->NumberOfPages != allocation_pages)
            continue;
        mapped_allocation = AgxwAllocationFromDriverHandle(
            mapping->Allocation, Adapter);
        if (mapped_allocation != Allocation)
            continue;
        if (found) {
            *ResolverStatus = STATUS_INVALID_DEVICE_STATE;
            return STATUS_INVALID_DEVICE_STATE;
        }
        found = TRUE;
    }
    if (!found) {
        *ResolverStatus = STATUS_NOT_FOUND;
        return STATUS_NOT_FOUND;
    }
    for (page = 0u; page < allocation_pages; page++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[first_page + page];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            *ResolverStatus = STATUS_INVALID_ADDRESS;
            return STATUS_INVALID_ADDRESS;
        }
    }
    *ResolverStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

static LONG AgxwCddTraceRectExtent(LONG End, LONG Start)
{
    int64_t extent = (int64_t)End - (int64_t)Start;

    if (extent > MAXLONG)
        return MAXLONG;
    if (extent < (-MAXLONG - 1))
        return (-MAXLONG - 1);
    return (LONG)extent;
}

static VOID AgxwCddTraceReset(
    PAGXW_ADAPTER Adapter, const RECT *SourceRect,
    const RECT *DestinationRect)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteStage,
        (LONG)AGXW_CDD_EXECUTE_STAGE_NONE);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteRawStatus, (LONG)STATUS_PENDING);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceState, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationState, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceFormat, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationFormat, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceWidth, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceHeight, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationWidth, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationHeight, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceRectWidth,
        SourceRect != NULL
            ? AgxwCddTraceRectExtent(SourceRect->right, SourceRect->left)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceRectHeight,
        SourceRect != NULL
            ? AgxwCddTraceRectExtent(SourceRect->bottom, SourceRect->top)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationRectWidth,
        DestinationRect != NULL
            ? AgxwCddTraceRectExtent(
                  DestinationRect->right, DestinationRect->left)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationRectHeight,
        DestinationRect != NULL
            ? AgxwCddTraceRectExtent(
                  DestinationRect->bottom, DestinationRect->top)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceResolveStatus,
        (LONG)STATUS_PENDING);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationResolveStatus,
        (LONG)STATUS_PENDING);
    /* Publish ENTRY last so a reader cannot mistake a partially reset record
     * for the terminal decision from the preceding Present. */
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteStage,
        (LONG)AGXW_CDD_EXECUTE_STAGE_ENTRY);
}

static VOID AgxwCddTraceAllocation(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    ULONG State, BOOLEAN Source)
{
    volatile LONG *state_field;
    volatile LONG *format_field;
    volatile LONG *width_field;
    volatile LONG *height_field;

    if (Adapter == NULL)
        return;
    state_field = Source ? &Adapter->CddPresentExecuteSourceState
                         : &Adapter->CddPresentExecuteDestinationState;
    format_field = Source ? &Adapter->CddPresentExecuteSourceFormat
                          : &Adapter->CddPresentExecuteDestinationFormat;
    width_field = Source ? &Adapter->CddPresentExecuteSourceWidth
                         : &Adapter->CddPresentExecuteDestinationWidth;
    height_field = Source ? &Adapter->CddPresentExecuteSourceHeight
                          : &Adapter->CddPresentExecuteDestinationHeight;
    (VOID)InterlockedExchange(
        format_field, Allocation != NULL ? (LONG)Allocation->Format : 0);
    (VOID)InterlockedExchange(
        width_field, Allocation != NULL ? (LONG)Allocation->Width : 0);
    (VOID)InterlockedExchange(
        height_field, Allocation != NULL ? (LONG)Allocation->Height : 0);
    (VOID)InterlockedExchange(state_field, (LONG)State);
}

/* v45.  A bare STATUS_NOT_FOUND from the aperture resolver is not actionable:
 * "never mapped" and "mapped in chunks we refused" need different fixes, and
 * only the ledger shape tells them apart. */
static VOID AgxwCddPublishSourceResolveDiag(
    PAGXW_ADAPTER Adapter, const struct agxw_aperture_resolve_diag *Diag)
{
    if (Adapter == NULL || Diag == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveAllocationPages,
        (LONG)Diag->AllocationPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveMappingMatches,
        (LONG)Diag->MappingMatches);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveMappedPages, (LONG)Diag->MappedPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveBaseFound, Diag->BaseFound ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveBaseOffsetPages,
        (LONG)Diag->BaseOffsetPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveBasePageCount,
        (LONG)Diag->BasePageCount);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveContiguousPages,
        (LONG)Diag->ContiguousPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveRejectPartial, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveRejectAlign, (LONG)Diag->RejectAlign);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveRejectDiscontiguous,
        (LONG)Diag->RejectDiscontiguous);
}

static VOID AgxwCddTraceStage(PAGXW_ADAPTER Adapter, ULONG Stage)
{
    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->CddPresentExecuteStage, (LONG)Stage);
    }
}

static VOID AgxwCddTraceFinish(
    PAGXW_ADAPTER Adapter, ULONG Stage, NTSTATUS Status)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteRawStatus, (LONG)Status);
    /* Stage is the terminal commit marker for the complete raw record. */
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteStage, (LONG)Stage);
}

static NTSTATUS AgxwCddMapSpanLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t ApertureOffset, uint64_t AllocationOffset,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    uint64_t absolute;
    SIZE_T first_page;
    SIZE_T page_offset;
    SIZE_T maximum_bytes;
    SIZE_T page_count;
    PPFN_NUMBER pfns;
    SIZE_T index;
    MEMORY_CACHING_TYPE cache_type;

    if (Adapter == NULL || Allocation == NULL || Storage == NULL ||
        Span == NULL || RequestedBytes == 0u ||
        AllocationOffset >= Allocation->Plan.allocation_size ||
        (uint64_t)RequestedBytes >
            Allocation->Plan.allocation_size - AllocationOffset ||
        ApertureOffset > UINT64_MAX - AllocationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    absolute = ApertureOffset + AllocationOffset;
    first_page = (SIZE_T)(absolute / PAGE_SIZE);
    page_offset = (SIZE_T)(absolute & (PAGE_SIZE - 1u));
    maximum_bytes =
        (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY * PAGE_SIZE - page_offset;
    if (RequestedBytes > maximum_bytes)
        RequestedBytes = maximum_bytes;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (page_count == 0u ||
        page_count > (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY ||
        first_page > Adapter->AperturePageCount ||
        page_count > Adapter->AperturePageCount - first_page) {
        return STATUS_INVALID_ADDRESS;
    }

    RtlZeroMemory(Storage, sizeof(*Storage));
    RtlZeroMemory(Span, sizeof(*Span));
    MmInitializeMdl(
        &Storage->Mdl, NULL, (ULONG)(page_count * PAGE_SIZE));
    Storage->Mdl.MdlFlags |= MDL_PAGES_LOCKED;
    pfns = MmGetMdlPfnArray(&Storage->Mdl);
    for (index = 0u; index < page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            RtlZeroMemory(Storage, sizeof(*Storage));
            return STATUS_INVALID_ADDRESS;
        }
        pfns[index] = pfn;
    }
    cache_type = Allocation->Plan.cached != 0u
                     ? MmCached : MmWriteCombined;
    Span->Mapping = MmMapLockedPagesSpecifyCache(
        &Storage->Mdl, KernelMode, cache_type, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (Span->Mapping == NULL) {
        RtlZeroMemory(Storage, sizeof(*Storage));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Span->Bytes = (PUCHAR)Span->Mapping + page_offset;
    Span->ByteCount = RequestedBytes;
    Span->Mdl = &Storage->Mdl;
    return STATUS_SUCCESS;
}

static VOID AgxwCddUnmapSpan(
    PAGXW_CDD_ALIAS_MDL Storage, PAGXW_CDD_MAPPED_SPAN Span)
{
    if (Span != NULL && Span->Mapping != NULL && Span->Mdl != NULL)
        MmUnmapLockedPages(Span->Mapping, Span->Mdl);
    if (Span != NULL)
        RtlZeroMemory(Span, sizeof(*Span));
    if (Storage != NULL)
        RtlZeroMemory(Storage, sizeof(*Storage));
}

static BOOLEAN AgxwCddRectInside(
    const RECT *Rect, UINT Width, UINT Height)
{
    return Rect != NULL && Rect->left >= 0 && Rect->top >= 0 &&
           Rect->right > Rect->left && Rect->bottom > Rect->top &&
           (uint64_t)Rect->right <= (uint64_t)Width &&
           (uint64_t)Rect->bottom <= (uint64_t)Height;
}

static BOOLEAN AgxwCddFormatsByteCompatible(
    D3DDDIFORMAT SourceFormat, D3DDDIFORMAT DestinationFormat)
{
    /* CDD may pair an X8 shadow with the A8 shared primary it updates.  Both
     * standard allocations are created by this miniport as packed BGRA32;
     * scanout ignores the alpha byte, so this is a byte copy rather than a
     * format conversion.  Keep every other format pair fail-closed. */
    return (SourceFormat == D3DDDIFMT_A8R8G8B8 ||
            SourceFormat == D3DDDIFMT_X8R8G8B8) &&
           (DestinationFormat == D3DDDIFMT_A8R8G8B8 ||
            DestinationFormat == D3DDDIFMT_X8R8G8B8);
}

static NTSTATUS AgxwCddCopyRowLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION *Source, uint64_t SourceApertureOffset,
    uint64_t SourceOffset,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    SIZE_T ByteCount)
{
    SIZE_T copied = 0u;

    while (copied < ByteCount) {
        AGXW_CDD_ALIAS_MDL source_storage;
        AGXW_CDD_ALIAS_MDL destination_storage;
        AGXW_CDD_MAPPED_SPAN source_span;
        AGXW_CDD_MAPPED_SPAN destination_span;
        SIZE_T chunk = ByteCount - copied;
        NTSTATUS status;

        RtlZeroMemory(&source_storage, sizeof(source_storage));
        RtlZeroMemory(&destination_storage, sizeof(destination_storage));
        RtlZeroMemory(&source_span, sizeof(source_span));
        RtlZeroMemory(&destination_span, sizeof(destination_span));
        status = AgxwCddMapSpanLocked(
            Adapter, Source, SourceApertureOffset,
            SourceOffset + copied, chunk, &source_storage, &source_span);
        if (!NT_SUCCESS(status))
            return status;
        status = AgxwCddMapSpanLocked(
            Adapter, Destination, DestinationApertureOffset,
            DestinationOffset + copied, chunk,
            &destination_storage, &destination_span);
        if (!NT_SUCCESS(status)) {
            AgxwCddUnmapSpan(&source_storage, &source_span);
            return status;
        }
        if (chunk > source_span.ByteCount)
            chunk = source_span.ByteCount;
        if (chunk > destination_span.ByteCount)
            chunk = destination_span.ByteCount;
        if (chunk == 0u) {
            AgxwCddUnmapSpan(
                &destination_storage, &destination_span);
            AgxwCddUnmapSpan(&source_storage, &source_span);
            return STATUS_INVALID_BUFFER_SIZE;
        }
        KeFlushIoBuffers(source_span.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(destination_span.Bytes, source_span.Bytes, chunk);
        KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&destination_storage, &destination_span);
        AgxwCddUnmapSpan(&source_storage, &source_span);
        copied += chunk;
    }
    return STATUS_SUCCESS;
}

/* Copy one row from a source that lives only at a GPU virtual address.
 *
 * The GDI context declares Caps.NoPatchingRequired, so dxgkrnl addresses the
 * CDD blit source by GPU VA and never maps it into the aperture segment. The
 * aperture ledger therefore cannot describe it, and neither can the shadow
 * fallback, whose per-page invariants only hold for an allocation the GPU page
 * tables actually reference. The destination primary IS aperture-mapped, so
 * this walks the source through the UAT and writes the destination with the
 * same bounded span mapper every other row copy uses. */
static NTSTATUS AgxwCddCopyRowFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    SIZE_T ByteCount, uint64_t *FailureVa)
{
    SIZE_T completed = 0u;

    if (Adapter == NULL || CopySource == NULL || Destination == NULL ||
        SourceVirtualAddress == 0u || ByteCount == 0u)
        return STATUS_INVALID_PARAMETER;
    if (SourceOffset > UINT64_MAX - SourceVirtualAddress ||
        (uint64_t)ByteCount >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset))
        return STATUS_INTEGER_OVERFLOW;

    while (completed < ByteCount) {
        AGXW_CDD_ALIAS_MDL destination_storage;
        AGXW_CDD_MAPPED_SPAN destination_span;
        SIZE_T requested = ByteCount - completed;
        NTSTATUS status;
        int result;

        RtlZeroMemory(&destination_storage, sizeof(destination_storage));
        RtlZeroMemory(&destination_span, sizeof(destination_span));
        status = AgxwCddMapSpanLocked(
            Adapter, Destination, DestinationApertureOffset,
            DestinationOffset + completed, requested,
            &destination_storage, &destination_span);
        if (!NT_SUCCESS(status))
            return status;
        if (destination_span.ByteCount == 0u) {
            AgxwCddUnmapSpan(&destination_storage, &destination_span);
            return STATUS_INVALID_BUFFER_SIZE;
        }
        KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        result = agxw_dma_copy_from_gpu(
            CopySource,
            SourceVirtualAddress + SourceOffset + (uint64_t)completed,
            destination_span.Bytes, destination_span.ByteCount,
            FailureVa);
        KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&destination_storage, &destination_span);
        if (result != AGXW_DMA_COPY_OK)
            return STATUS_DEVICE_DATA_ERROR;
        completed += destination_span.ByteCount;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddFillRowLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    SIZE_T PixelCount, UINT Color)
{
    SIZE_T completed = 0u;

    while (completed < PixelCount) {
        AGXW_CDD_ALIAS_MDL destination_storage;
        AGXW_CDD_MAPPED_SPAN destination_span;
        SIZE_T requested_pixels = PixelCount - completed;
        SIZE_T mapped_pixels;
        SIZE_T index;
        NTSTATUS status;

        RtlZeroMemory(&destination_storage, sizeof(destination_storage));
        RtlZeroMemory(&destination_span, sizeof(destination_span));
        if (requested_pixels > MAXSIZE_T / sizeof(UINT32))
            return STATUS_INTEGER_OVERFLOW;
        status = AgxwCddMapSpanLocked(
            Adapter, Destination, DestinationApertureOffset,
            DestinationOffset + completed * sizeof(UINT32),
            requested_pixels * sizeof(UINT32),
            &destination_storage, &destination_span);
        if (!NT_SUCCESS(status))
            return status;
        mapped_pixels = destination_span.ByteCount / sizeof(UINT32);
        if (mapped_pixels == 0u) {
            AgxwCddUnmapSpan(
                &destination_storage, &destination_span);
            return STATUS_INVALID_BUFFER_SIZE;
        }
        KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        for (index = 0u; index < mapped_pixels; index++)
            ((UINT32 *)destination_span.Bytes)[index] = (UINT32)Color;
        KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&destination_storage, &destination_span);
        completed += mapped_pixels;
    }
    return STATUS_SUCCESS;
}

/* No mapping is created at the scheduler boundary.  The complete fallback
 * ledger was preflighted before the first row; address each retained 16-KiB
 * alias/backing pair directly and mirror destination bytes into both views.
 * VidMm/CDD observes Alias while AGX/DCP scans Backing.  gpu_dirty==0 and a
 * zero writer count make Alias authoritative for every source byte. */
static NTSTATUS AgxwCddCopyFallbackRowLocked(
    const AGXW_ALLOCATION *Source, uint64_t SourceOffset,
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    SIZE_T ByteCount)
{
    SIZE_T copied = 0u;
    PAGXW_ADAPTER adapter;

    if (Source == NULL || Destination == NULL || ByteCount == 0u ||
        Source->Adapter == NULL || Source->Adapter != Destination->Adapter ||
        SourceOffset >= Source->Plan.allocation_size ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        (uint64_t)ByteCount >
            Source->Plan.allocation_size - SourceOffset ||
        (uint64_t)ByteCount >
            Destination->Plan.allocation_size - DestinationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = Source->Adapter;
    while (copied < ByteCount) {
        uint64_t source_position = SourceOffset + copied;
        uint64_t destination_position = DestinationOffset + copied;
        SIZE_T source_page = (SIZE_T)(
            source_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T destination_page = (SIZE_T)(
            destination_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T source_page_offset = (SIZE_T)(
            source_position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T destination_page_offset = (SIZE_T)(
            destination_position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T chunk = ByteCount - copied;
        PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
            &Source->FallbackRecords[source_page];
        PAGXW_ALLOCATION_FALLBACK_RECORD destination_record =
            &Destination->FallbackRecords[destination_page];
        PVOID source_mapping;
        PVOID destination_mapping;

        if (chunk > NTASI_AGX_BO_UAT_PAGE_SIZE - source_page_offset)
            chunk = NTASI_AGX_BO_UAT_PAGE_SIZE - source_page_offset;
        if (chunk > NTASI_AGX_BO_UAT_PAGE_SIZE - destination_page_offset)
            chunk = NTASI_AGX_BO_UAT_PAGE_SIZE - destination_page_offset;
        source_mapping = AgxwMemorySourceAliasMapLocked(
            adapter, &source_record->Alias, 0u);
        if (source_mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        destination_mapping = AgxwMemorySourceAliasMapLocked(
            adapter, &destination_record->Alias, 1u);
        if (destination_mapping == NULL) {
            AgxwMemorySourceAliasUnmapLocked(
                adapter, &source_record->Alias, source_mapping, 0u);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        KeFlushIoBuffers(source_record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(destination_record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(destination_record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            (PUCHAR)destination_mapping +
                destination_page_offset,
            (const PUCHAR)source_mapping +
                source_page_offset,
            chunk);
        RtlCopyMemory(
            (PUCHAR)destination_record->Backing.CpuAddress +
                destination_page_offset,
            (const PUCHAR)source_mapping +
                source_page_offset,
            chunk);
        KeFlushIoBuffers(destination_record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(destination_record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            adapter, &destination_record->Alias,
            destination_mapping, 1u);
        AgxwMemorySourceAliasUnmapLocked(
            adapter, &source_record->Alias, source_mapping, 0u);
        copied += chunk;
    }
    return STATUS_SUCCESS;
}

/* GPU-VA source into a fallback-backed destination.
 *
 * This is the combination the CDD blit actually presents on this target: the
 * source exists only at a GPU virtual address (dxgkrnl never placed it in a
 * segment), and the primary is served by its shadow records rather than an
 * aperture mapping.  Read straight into the alias mapping, then mirror into the
 * backing page exactly as the fill path does, so both views of the primary stay
 * identical. */
static NTSTATUS AgxwCddCopyFallbackRowFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    SIZE_T ByteCount, uint64_t *FailureVa)
{
    SIZE_T completed = 0u;

    if (Adapter == NULL || CopySource == NULL || Destination == NULL ||
        Destination->FallbackRecords == NULL ||
        SourceVirtualAddress == 0u || ByteCount == 0u ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        (uint64_t)ByteCount >
            Destination->Plan.allocation_size - DestinationOffset ||
        SourceOffset > UINT64_MAX - SourceVirtualAddress ||
        (uint64_t)ByteCount >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset)) {
        return STATUS_INVALID_PARAMETER;
    }

    while (completed < ByteCount) {
        uint64_t position = DestinationOffset + (uint64_t)completed;
        SIZE_T page_index =
            (SIZE_T)(position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T page_offset =
            (SIZE_T)(position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T chunk = (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset;
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        PVOID mapping;
        int result;

        if (page_index >= Destination->ShadowPageCount)
            return STATUS_INVALID_ADDRESS;
        if (chunk > ByteCount - completed)
            chunk = ByteCount - completed;
        record = &Destination->FallbackRecords[page_index];
        if (record->Alias.Mdl == NULL || record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &record->Alias, 0u);
        if (mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        KeFlushIoBuffers(record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        result = agxw_dma_copy_from_gpu(
            CopySource,
            SourceVirtualAddress + SourceOffset + (uint64_t)completed,
            (PUCHAR)mapping + page_offset, chunk, FailureVa);
        if (result == AGXW_DMA_COPY_OK) {
            const UCHAR *bytes = (const UCHAR *)mapping + page_offset;
            ULONG acc = 0u;
            SIZE_T scan;

            /* OR every byte we just pulled in.  A whole-surface copy that
             * reports success and still paints black is ambiguous: the source
             * may be blank, or we may be reading the wrong pages.  This says
             * which, without another build. */
            for (scan = 0u; scan < chunk; scan++)
                acc |= bytes[scan];
            if (acc != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddVaCopyNonZeroPages);
                (VOID)InterlockedCompareExchange(
                    &Adapter->CddVaCopyFirstNonZeroOffset,
                    (LONG)(uint32_t)(DestinationOffset +
                                     (uint64_t)completed),
                    0);
            }
            (VOID)InterlockedOr(&Adapter->CddVaCopyByteOr, (LONG)acc);
            (VOID)InterlockedIncrement(&Adapter->CddVaCopyPagesCopied);
            RtlCopyMemory(
                (PUCHAR)record->Backing.CpuAddress + page_offset,
                (PUCHAR)mapping + page_offset, chunk);
        }
        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &record->Alias, mapping, 0u);
        if (result != AGXW_DMA_COPY_OK)
            return STATUS_DEVICE_DATA_ERROR;
        completed += chunk;
    }
    return STATUS_SUCCESS;
}

/* Whole-surface GPU-VA copy into a fallback-backed destination.
 *
 * The per-row entry point costs a destination alias map plus a UAT walk plus a
 * physical read for every row -- roughly 8000 of each for a 3024x1964 blit,
 * every present, synchronously under DeviceLock. That is what tripped
 * VIDEO_TDR_FAILURE on 0.1.312.
 *
 * CDD's blit is congruent: full surface, identical geometry, zero delta. So the
 * two images are byte-identical in layout and destination page N is exactly
 * source bytes [N*page, (N+1)*page). Walking the destination pages ONCE and
 * pulling one page-sized range each collapses it to ~1450 of each. */
static NTSTATUS AgxwCddCopyLinearFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress,
    const AGXW_ALLOCATION *Destination, SIZE_T ByteCount,
    uint64_t *FailureVa)
{
    SIZE_T completed = 0u;

    if (Adapter == NULL || CopySource == NULL || Destination == NULL ||
        Destination->FallbackRecords == NULL ||
        SourceVirtualAddress == 0u || ByteCount == 0u ||
        (uint64_t)ByteCount > Destination->Plan.allocation_size ||
        (uint64_t)ByteCount > UINT64_MAX - SourceVirtualAddress) {
        return STATUS_INVALID_PARAMETER;
    }

    while (completed < ByteCount) {
        SIZE_T page_index =
            (SIZE_T)((uint64_t)completed / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T chunk = (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        PVOID mapping;
        int result;

        if (page_index >= Destination->ShadowPageCount)
            return STATUS_INVALID_ADDRESS;
        if (chunk > ByteCount - completed)
            chunk = ByteCount - completed;
        record = &Destination->FallbackRecords[page_index];
        if (record->Alias.Mdl == NULL || record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &record->Alias, 0u);
        if (mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        KeFlushIoBuffers(record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        result = agxw_dma_copy_from_gpu(
            CopySource, SourceVirtualAddress + (uint64_t)completed,
            mapping, chunk, FailureVa);
        if (result == AGXW_DMA_COPY_OK) {
            const UCHAR *bytes = (const UCHAR *)mapping;
            ULONG acc = 0u;
            SIZE_T scan;

            for (scan = 0u; scan < chunk; scan++)
                acc |= bytes[scan];
            if (acc != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddVaCopyNonZeroPages);
                (VOID)InterlockedCompareExchange(
                    &Adapter->CddVaCopyFirstNonZeroOffset,
                    (LONG)(uint32_t)completed, 0);
            }
            (VOID)InterlockedOr(&Adapter->CddVaCopyByteOr, (LONG)acc);
            (VOID)InterlockedIncrement(&Adapter->CddVaCopyPagesCopied);
            RtlCopyMemory(record->Backing.CpuAddress, mapping, chunk);
        }
        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &record->Alias, mapping, 0u);
        if (result != AGXW_DMA_COPY_OK)
            return STATUS_DEVICE_DATA_ERROR;
        completed += chunk;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddFillFallbackRowLocked(
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    SIZE_T PixelCount, UINT Color)
{
    SIZE_T completed = 0u;
    PAGXW_ADAPTER adapter;

    if (Destination == NULL || Destination->Adapter == NULL ||
        PixelCount == 0u ||
        PixelCount > MAXSIZE_T / sizeof(UINT32) ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        (uint64_t)(PixelCount * sizeof(UINT32)) >
            Destination->Plan.allocation_size - DestinationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = Destination->Adapter;
    while (completed < PixelCount) {
        uint64_t position =
            DestinationOffset + completed * sizeof(UINT32);
        SIZE_T page_index = (SIZE_T)(
            position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T page_offset = (SIZE_T)(
            position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T pixels = PixelCount - completed;
        SIZE_T page_pixels =
            (NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset) /
                sizeof(UINT32);
        SIZE_T index;
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Destination->FallbackRecords[page_index];
        PVOID destination_mapping;

        if (pixels > page_pixels)
            pixels = page_pixels;
        destination_mapping = AgxwMemorySourceAliasMapLocked(
            adapter, &record->Alias, 0u);
        if (destination_mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        KeFlushIoBuffers(record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        for (index = 0u; index < pixels; index++) {
            ((UINT32 *)((PUCHAR)destination_mapping + page_offset))[index]
                = (UINT32)Color;
            ((UINT32 *)((PUCHAR)record->Backing.CpuAddress + page_offset))[index]
                = (UINT32)Color;
        }
        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            adapter, &record->Alias, destination_mapping, 0u);
        completed += pixels;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwExecuteCddPresentInternal(
    PAGXW_ADAPTER Adapter, HANDLE SourceAllocation,
    uint64_t SourceResidentOffset, HANDLE DestinationAllocation,
    uint64_t DestinationResidentOffset, BOOLEAN UseResidentOffsets,
    const RECT *DestinationRects,
    UINT RectCount, const RECT *SourceRect,
    const RECT *DestinationRect, UINT Color, BOOLEAN ColorFill,
    uint64_t SourceVirtualAddress,
    const struct agxw_dma_copy_source *CopySource)
{
    BOOLEAN source_va_route = FALSE;
    uint64_t source_va_failure = 0u;
    AGXW_ALLOCATION *source;
    AGXW_ALLOCATION *destination;
    uint64_t source_aperture = 0u;
    uint64_t destination_aperture = 0u;
    BOOLEAN source_fallback = FALSE;
    BOOLEAN destination_fallback = FALSE;
    struct agxw_aperture_resolve_diag source_resolve_diag;
    uint64_t source_pitch = 0u;
    uint64_t destination_pitch = 0u;
    int64_t delta_x = 0;
    int64_t delta_y = 0;
    UINT rect_index;
    ULONG trace_stage = AGXW_CDD_EXECUTE_STAGE_ENTRY;
    ULONG source_state = 0u;
    ULONG destination_state = 0u;
    NTSTATUS source_resolve_status = STATUS_PENDING;
    NTSTATUS destination_resolve_status = STATUS_PENDING;
    NTSTATUS status = STATUS_SUCCESS;

    RtlZeroMemory(&source_resolve_diag, sizeof(source_resolve_diag));
    AgxwCddTraceReset(Adapter, SourceRect, DestinationRect);
    if (Adapter == NULL || DestinationAllocation == NULL ||
        DestinationRects == NULL || RectCount == 0u ||
        DestinationRect == NULL || (!ColorFill && SourceRect == NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        AgxwCddTraceFinish(
            Adapter, trace_stage, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    AgxwMemoryLock(Adapter);
    trace_stage = AGXW_CDD_EXECUTE_STAGE_LIFECYCLE;
    AgxwCddTraceStage(Adapter, trace_stage);
    if (Adapter->Stopping || !Adapter->Started ||
        !Adapter->HardwarePrepared || !Adapter->DisplayStarted) {
        status = STATUS_DEVICE_NOT_READY;
        goto exit;
    }
    destination = AgxwAllocationFromDriverHandle(
        DestinationAllocation, Adapter);
    AgxwAdoptNoteCddTouchLocked(Adapter, destination);
    destination_state =
        AgxwCddAllocationStateLocked(Adapter, destination);
    AgxwCddTraceAllocation(
        Adapter, destination, destination_state, FALSE);
    trace_stage = AGXW_CDD_EXECUTE_STAGE_DESTINATION_HANDLE;
    AgxwCddTraceStage(Adapter, trace_stage);
    status = UseResidentOffsets
                 ? AgxwCddAllocationReadyAtOffsetLocked(
                       Adapter, destination, TRUE,
                       DestinationResidentOffset,
                       &destination_resolve_status)
                 : AgxwCddAllocationReadyLocked(
                       Adapter, destination, TRUE,
                       &destination_aperture,
                       &destination_resolve_status, NULL);
    if (!UseResidentOffsets && status == STATUS_NOT_FOUND &&
        destination_resolve_status == STATUS_NOT_FOUND) {
        status = AgxwMemoryCompleteFallbackReadyLocked(
            Adapter, destination, TRUE, TRUE, NULL, NULL);
        if (NT_SUCCESS(status)) {
            destination_fallback = TRUE;
            destination_resolve_status = STATUS_SUCCESS;
        }
    }
    if (NT_SUCCESS(status) && UseResidentOffsets)
        destination_aperture = DestinationResidentOffset;
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationResolveStatus,
        (LONG)destination_resolve_status);
    if (!NT_SUCCESS(status)) {
        trace_stage = destination_resolve_status == STATUS_PENDING
                          ? AGXW_CDD_EXECUTE_STAGE_DESTINATION_METADATA
                          : AGXW_CDD_EXECUTE_STAGE_DESTINATION_RESOLVE;
        goto exit;
    }
    trace_stage = AGXW_CDD_EXECUTE_STAGE_DESTINATION_RESOLVE;
    AgxwCddTraceStage(Adapter, trace_stage);

    source = NULL;
    if (!ColorFill) {
        source = AgxwAllocationFromDriverHandle(SourceAllocation, Adapter);
        AgxwAdoptNoteCddTouchLocked(Adapter, source);
        source_state = AgxwCddAllocationStateLocked(Adapter, source);
        AgxwCddTraceAllocation(
            Adapter, source, source_state, TRUE);
        trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_HANDLE;
        AgxwCddTraceStage(Adapter, trace_stage);
        /* Prefer the GPU virtual address whenever dxgkrnl gave us one.
         *
         * The shadow fallback can validate this surface STRUCTURALLY while
         * containing nothing: its records exist and every per-page invariant
         * holds, but nothing ever syncs a CPU-authored CDD surface into them,
         * so the backing pages stay unwritten.  Copying from there succeeds and
         * delivers a black frame -- measured on 0.1.310, where the blit
         * executed cleanly and the scanout buffer came out exactly zero.  The
         * GPU VA is the only view that holds the bytes the OS actually wrote. */
        if (!UseResidentOffsets && SourceVirtualAddress != 0u &&
            CopySource != NULL) {
            source_va_route = TRUE;
            source_resolve_status = STATUS_SUCCESS;
            status = STATUS_SUCCESS;
            (VOID)InterlockedIncrement(&Adapter->CddVaCopyAttempts);
        } else {
        status = UseResidentOffsets
                     ? AgxwCddAllocationReadyAtOffsetLocked(
                           Adapter, source, FALSE,
                           SourceResidentOffset,
                           &source_resolve_status)
                     : AgxwCddAllocationReadyLocked(
                           Adapter, source, FALSE,
                           &source_aperture,
                           &source_resolve_status, &source_resolve_diag);
        if (!UseResidentOffsets && status == STATUS_NOT_FOUND &&
            source_resolve_status == STATUS_NOT_FOUND) {
            SIZE_T fallback_page = MAXSIZE_T;
            ULONG fallback_predicate = AGXW_CDD_FB_PRED_NONE;

            status = AgxwMemoryCompleteFallbackReadyLocked(
                Adapter, source, FALSE, FALSE,
                &fallback_page, &fallback_predicate);
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailPageIndex,
                fallback_page == MAXSIZE_T ? -1 : (LONG)fallback_page);
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailPredicate,
                (LONG)fallback_predicate);
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailRecordState,
                (fallback_page != MAXSIZE_T &&
                 source->FallbackRecords != NULL &&
                 fallback_page < source->ShadowPageCount)
                    ? (LONG)AgxwDisplayCompatibilityRecordState(
                          &source->FallbackRecords[fallback_page])
                    : 0);
            if (NT_SUCCESS(status)) {
                source_fallback = TRUE;
                source_resolve_status = STATUS_SUCCESS;
            } else if (SourceVirtualAddress != 0u && CopySource != NULL) {
                /* Neither the aperture ledger nor the shadow records can
                 * describe this surface, because dxgkrnl never placed it in a
                 * segment -- it only ever gave us a GPU virtual address.  Read
                 * it through the page tables instead.  The destination is
                 * written through whichever route resolved it. */
                source_va_route = TRUE;
                source_resolve_status = STATUS_SUCCESS;
                status = STATUS_SUCCESS;
                (VOID)InterlockedIncrement(&Adapter->CddVaCopyAttempts);
            }
        }
        if (NT_SUCCESS(status) && UseResidentOffsets)
            source_aperture = SourceResidentOffset;
        }
        (VOID)InterlockedExchange(
            &Adapter->CddPresentExecuteSourceResolveStatus,
            (LONG)source_resolve_status);
        AgxwCddPublishSourceResolveDiag(Adapter, &source_resolve_diag);
        if (!NT_SUCCESS(status)) {
            trace_stage = source_resolve_status == STATUS_PENDING
                              ? AGXW_CDD_EXECUTE_STAGE_SOURCE_METADATA
                              : AGXW_CDD_EXECUTE_STAGE_SOURCE_RESOLVE;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_RESOLVE;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (source == destination) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY;
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        if (!source_va_route && source_fallback != destination_fallback) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY;
            status = STATUS_INVALID_DEVICE_STATE;
            goto exit;
        }
        if (!source_va_route && !source_fallback &&
            (source_aperture == destination_aperture ||
             (source_aperture < destination_aperture &&
              source->Plan.allocation_size >
                  destination_aperture - source_aperture) ||
             (destination_aperture < source_aperture &&
              destination->Plan.allocation_size >
                  source_aperture - destination_aperture))) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY;
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_FORMAT;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (!AgxwCddFormatsByteCompatible(
                source->Format, destination->Format)) {
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_EXTENTS;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (
            (int64_t)SourceRect->right - SourceRect->left !=
                (int64_t)DestinationRect->right - DestinationRect->left ||
            (int64_t)SourceRect->bottom - SourceRect->top !=
                (int64_t)DestinationRect->bottom - DestinationRect->top) {
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_RECT;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (!AgxwCddRectInside(
                SourceRect, source->Width, source->Height)) {
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        delta_x = (int64_t)SourceRect->left - DestinationRect->left;
        delta_y = (int64_t)SourceRect->top - DestinationRect->top;
    }
    /* Validate every rectangle before changing the destination. A malformed
     * later rectangle therefore cannot leave a partially updated primary. */
    for (rect_index = 0u; rect_index < RectCount; rect_index++) {
        const RECT *destination_rect = &DestinationRects[rect_index];

        trace_stage = AGXW_CDD_EXECUTE_STAGE_DESTINATION_RECT;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (!AgxwCddRectInside(
                destination_rect, destination->Width,
                destination->Height)) {
            status = STATUS_INVALID_PARAMETER;
            goto exit;
        }
        if (!ColorFill) {
            int64_t source_left =
                (int64_t)destination_rect->left + delta_x;
            int64_t source_top =
                (int64_t)destination_rect->top + delta_y;
            int64_t source_right =
                (int64_t)destination_rect->right + delta_x;
            int64_t source_bottom =
                (int64_t)destination_rect->bottom + delta_y;

            trace_stage = AGXW_CDD_EXECUTE_STAGE_TRANSLATED_SOURCE_RECT;
            AgxwCddTraceStage(Adapter, trace_stage);
            if (source_left < 0 || source_top < 0 ||
                source_right <= source_left ||
                source_bottom <= source_top ||
                (uint64_t)source_right > (uint64_t)source->Width ||
                (uint64_t)source_bottom > (uint64_t)source->Height) {
                status = STATUS_INVALID_PARAMETER;
                goto exit;
            }
        }
    }
    destination_pitch = (uint64_t)agxw_alloc_pitch(
        (uint32_t)destination->Width, destination->Plan.flags);
    source_pitch = (source != NULL)
                       ? (uint64_t)agxw_alloc_pitch(
                             (uint32_t)source->Width, source->Plan.flags)
                       : destination_pitch;
    (VOID)InterlockedExchange(
        &Adapter->CddSourcePitch, (LONG)source_pitch);
    (VOID)InterlockedExchange(
        &Adapter->CddDestinationPitch, (LONG)destination_pitch);
    trace_stage = AGXW_CDD_EXECUTE_STAGE_COPY;
    AgxwCddTraceStage(Adapter, trace_stage);
    /* Congruent whole-surface blit: identical geometry, zero delta, one rect
     * covering everything. That is what CDD issues, and it lets the copy run as
     * one linear pass over the destination pages instead of per row. */
    if (source_va_route && destination_fallback && !ColorFill &&
        RectCount == 1u && delta_x == 0 && delta_y == 0 &&
        source_pitch == destination_pitch &&
        source_pitch == (uint64_t)destination->Width * sizeof(UINT32) &&
        source->Width == destination->Width &&
        source->Height == destination->Height &&
        DestinationRects[0].left == 0 && DestinationRects[0].top == 0 &&
        (uint64_t)DestinationRects[0].right == (uint64_t)destination->Width &&
        (uint64_t)DestinationRects[0].bottom ==
            (uint64_t)destination->Height) {
        uint64_t surface_bytes =
            (uint64_t)destination->Width * (uint64_t)destination->Height *
            sizeof(UINT32);

        if (surface_bytes != 0u &&
            surface_bytes <= destination->Plan.allocation_size &&
            surface_bytes <= (uint64_t)MAXSIZE_T) {
            status = AgxwCddCopyLinearFromGpuVaLocked(
                Adapter, CopySource, SourceVirtualAddress, destination,
                (SIZE_T)surface_bytes, &source_va_failure);
            if (!NT_SUCCESS(status))
                goto exit;
            trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;
            goto exit;
        }
    }
    for (rect_index = 0u; rect_index < RectCount; rect_index++) {
        const RECT *destination_rect = &DestinationRects[rect_index];
        LONG row;

        for (row = destination_rect->top;
             row < destination_rect->bottom; row++) {
            /* Each surface has its own stride. Using width*4 for a surface
             * the KMD gave a 128-byte-aligned pitch shears the image by the
             * difference on every row -- visible as diagonal tearing. */
            uint64_t destination_offset =
                (uint64_t)(UINT)row * destination_pitch +
                (uint64_t)(UINT)destination_rect->left * sizeof(UINT32);
            SIZE_T pixels =
                (SIZE_T)(destination_rect->right -
                         destination_rect->left);

            if (ColorFill) {
                status = destination_fallback
                             ? AgxwCddFillFallbackRowLocked(
                                   destination, destination_offset,
                                   pixels, Color)
                             : AgxwCddFillRowLocked(
                                   Adapter, destination,
                                   destination_aperture,
                                   destination_offset, pixels, Color);
            } else {
                uint64_t source_row =
                    (uint64_t)((int64_t)row + delta_y);
                uint64_t source_column =
                    (uint64_t)((int64_t)destination_rect->left + delta_x);
                uint64_t source_offset =
                    source_row * source_pitch +
                    source_column * sizeof(UINT32);

                if (source_va_route) {
                    status = destination_fallback
                                 ? AgxwCddCopyFallbackRowFromGpuVaLocked(
                                       Adapter, CopySource,
                                       SourceVirtualAddress, source_offset,
                                       destination, destination_offset,
                                       pixels * sizeof(UINT32),
                                       &source_va_failure)
                                 : AgxwCddCopyRowFromGpuVaLocked(
                                       Adapter, CopySource,
                                       SourceVirtualAddress, source_offset,
                                       destination, destination_aperture,
                                       destination_offset,
                                       pixels * sizeof(UINT32),
                                       &source_va_failure);
                } else {
                    status = source_fallback
                                 ? AgxwCddCopyFallbackRowLocked(
                                       source, source_offset, destination,
                                       destination_offset,
                                       pixels * sizeof(UINT32))
                                 : AgxwCddCopyRowLocked(
                                       Adapter, source, source_aperture,
                                       source_offset, destination,
                                       destination_aperture,
                                       destination_offset,
                                       pixels * sizeof(UINT32));
                }
            }
            if (!NT_SUCCESS(status))
                goto exit;
        }
    }
    trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;

exit:
    if (source_va_route && Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->CddVaCopyLastStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &Adapter->CddVaCopyFailureVaLow,
            (LONG)(uint32_t)source_va_failure);
        (VOID)InterlockedExchange(
            &Adapter->CddVaCopyFailureVaHigh,
            (LONG)(uint32_t)(source_va_failure >> 32));
        if (NT_SUCCESS(status))
            (VOID)InterlockedIncrement(&Adapter->CddVaCopySuccesses);
    }
    AgxwMemoryUnlock(Adapter);
    AgxwCddTraceFinish(Adapter, trace_stage, status);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwExecuteCddPresent(
    PAGXW_ADAPTER Adapter, HANDLE SourceAllocation,
    HANDLE DestinationAllocation, const RECT *DestinationRects,
    UINT RectCount, const RECT *SourceRect,
    const RECT *DestinationRect, UINT Color, BOOLEAN ColorFill,
    uint64_t SourceVirtualAddress,
    const struct agxw_dma_copy_source *CopySource)
{
    return AgxwExecuteCddPresentInternal(
        Adapter, SourceAllocation, 0u, DestinationAllocation, 0u,
        FALSE, DestinationRects, RectCount, SourceRect,
        DestinationRect, Color, ColorFill,
        SourceVirtualAddress, CopySource);
}

_Use_decl_annotations_
NTSTATUS AgxwExecuteCddPresentResident(
    PAGXW_ADAPTER Adapter, HANDLE SourceAllocation,
    uint64_t SourceApertureOffset, HANDLE DestinationAllocation,
    uint64_t DestinationApertureOffset,
    const RECT *DestinationRects, UINT RectCount,
    const RECT *SourceRect, const RECT *DestinationRect,
    UINT Color, BOOLEAN ColorFill)
{
    return AgxwExecuteCddPresentInternal(
        Adapter, SourceAllocation, SourceApertureOffset,
        DestinationAllocation, DestinationApertureOffset, TRUE,
        DestinationRects, RectCount, SourceRect, DestinationRect,
        Color, ColorFill, 0u, NULL);
}

/* DeviceLock is held at PASSIVE_LEVEL. Build one exact AGX-visible native-page
 * vector for scanout. Direct 4-KiB groups retain their durable aperture-map
 * generation; fragmented groups retain the sparse fallback record/generation.
 * Phase 1 validates the complete range. Phase 2 performs only bounded counter
 * increments, so a refused request cannot leave a partial pin. */
_Use_decl_annotations_
/* Copy the application's primary into the driver-owned backing pages that were
 * substituted for it.
 *
 * Only reachable for a primary that is not natively 16KiB-contiguous.  The
 * backing is what DCP actually scans out, so this copy is not an optimisation
 * detail -- it is the only thing that makes the panel show the current frame.
 * It must therefore run on every present of such a surface, not just at map
 * time, which is why it is factored out of the map path. */
static NTSTATUS AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    SIZE_T page_index;

    if (Adapter == NULL || Allocation == NULL ||
        Allocation->FallbackRecords == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    for (page_index = 0u; page_index < Allocation->ShadowPageCount;
         page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[page_index];
        PVOID source_mapping;

        source_mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &record->Alias, 0u);
        if (source_mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            record->Backing.CpuAddress, source_mapping,
            NTASI_AGX_BO_UAT_PAGE_SIZE);
        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &record->Alias, source_mapping, 0u);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyInBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    }
    return STATUS_SUCCESS;
}

/* Per-present refresh of a fallback-backed scanout surface.  Takes the memory
 * lock; the map path already holds it and calls the Locked helper directly. */
NTSTATUS AgxwResyncDisplayFallbackBacking(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    AgxwMemoryLock(Adapter);
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    status = allocation == NULL
                 ? STATUS_INVALID_HANDLE
                 : AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
                       Adapter, allocation);
    AgxwMemoryUnlock(Adapter);
    return status;
}

NTSTATUS AgxwReferenceDisplayPhysicalPagesLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t ApertureOffset, SIZE_T Length,
    PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
    SIZE_T ReferenceCapacity, SIZE_T *ReferenceCount)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    uint64_t supplied_offset = ApertureOffset;
    SIZE_T native_count;
    SIZE_T native_index;
    BOOLEAN complete_fallback = FALSE;
    BOOLEAN adopted = FALSE;
    NTSTATUS status;

    if (ReferenceCount != NULL)
        *ReferenceCount = 0u;
    if (Adapter == NULL || allocation == NULL || References == NULL ||
        ReferenceCount == NULL || Length == 0u ||
        Length > allocation->Plan.allocation_size ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    /* Scanout-donor adoption: this primary's displayed content IS its donor.
     * Resolve every physical page from the donor, whose pages are exactly
     * what Honeykrisp's UAT mapping lets DWM render into.  The retention and
     * release machinery below then pins the DONOR's records/mappings, because
     * every reference carries the resolved allocation.  The adopter's own
     * PrimaryAddress says nothing about the donor's aperture placement, so
     * the donor is resolved from its own ledger (supplied offset zero). */
#if AGXW_ENABLE_SCANOUT_ADOPTION
    if (allocation->AdoptSevered) {
        (VOID)InterlockedIncrement(
            &Adapter->AdoptDisplayReferenceFailures);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (allocation->ContentDonor != NULL) {
        AGXW_ALLOCATION *donor = allocation->ContentDonor;

        if (!AgxwAllocationValid(donor, Adapter) ||
            donor->ContentAdopter != allocation ||
            donor->Plan.allocation_size !=
                allocation->Plan.allocation_size ||
            Length > donor->Plan.allocation_size) {
            (VOID)InterlockedIncrement(
                &Adapter->AdoptDisplayReferenceFailures);
            return STATUS_INVALID_DEVICE_STATE;
        }
        allocation = donor;
        adopted = TRUE;
        supplied_offset = 0u;
        ApertureOffset = 0u;
        (VOID)InterlockedIncrement(&Adapter->AdoptDisplayReferences);
    }
#endif
    status = AgxwResolveDisplayApertureOffsetLocked(
        Adapter, allocation, Length, &ApertureOffset, NULL);
    if (status == STATUS_NOT_FOUND && supplied_offset == 0u) {
        status = AgxwMemoryCompleteFallbackReadyLocked(
            Adapter, allocation, TRUE, TRUE, NULL, NULL);
        complete_fallback = NT_SUCCESS(status) ? TRUE : FALSE;
    }
    if (!NT_SUCCESS(status) ||
        (!complete_fallback &&
         ((ApertureOffset &
           (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
          ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
          (uint64_t)Length >
              (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset))) {
        return NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    }
    native_count =
        (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
            NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (native_count == 0u || native_count > ReferenceCapacity)
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(
        References,
        native_count * sizeof(*References));
    if (complete_fallback) {
        /* The complete-ledger preflight above validated every allocation
         * record, including pages beyond the visible scanout byte count.
         * Publish only the prefix DCP consumes, then share the ordinary
         * fallback-retention commit below. */
        for (native_index = 0u; native_index < native_count; native_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &allocation->FallbackRecords[native_index];
            PAGXW_DISPLAY_PHYSICAL_REFERENCE reference =
                &References[native_index];

            if (InterlockedCompareExchange(
                    &record->DisplayReferenceCount, 0, 0) >=
                0x7fffffffL) {
                RtlSecureZeroMemory(
                    References,
                    native_count * sizeof(*References));
                return STATUS_INVALID_DEVICE_STATE;
            }
            reference->PhysicalAddress =
                record->Backing.PhysicalPages[0];
            reference->Allocation = allocation;
            reference->Generation = record->Lookup.Generation;
            reference->Record = record;
            reference->Fallback = 1u;
        }
        /* The source alias is CPU-authoritative for every clean page. Copy
         * the complete primary into the already-admitted backing before DCP
         * maps it, so first scanout does not depend on a later dirty rect.
         * All fallible validation and capacity checks have completed; this
         * commit has no partial-failure exit. */
        status = AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
            Adapter, allocation);
        if (!NT_SUCCESS(status)) {
            RtlSecureZeroMemory(
                References,
                native_count * sizeof(*References));
            return status;
        }
        goto retain;
    }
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
        SIZE_T record_index;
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
             allocation->FallbackRecords != NULL &&
             record_index < allocation->ShadowPageCount;
             record_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &allocation->FallbackRecords[record_index];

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

retain:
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
    AgxwDiagLatchScanoutSampleLocked(
        Adapter, References, native_count,
        allocation->Plan.cached, adopted);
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
    UINT gdi_pitch = 0u;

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
    /* A standard or UMD-created desktop primary is shared, linear, resident
     * in the aperture, and textureable by the render device.  The WDDM 2.0
     * OpenAllocation contract therefore requires the GDI/DWM open to publish
     * its row pitch.  Returning zero made the open itself look successful but
     * left the dedicated GDI device with an unusable primary description;
     * CCD then discarded the otherwise validated VidPN before CommitVidPn.
     * Geometry is immutable after CreateAllocation and the compact standard
     * descriptor already pins this driver's packed four-byte layout. */
    if (allocation->Plan.primary && allocation->Describable &&
        allocation->Width <= MAXULONG / 4u) {
        gdi_pitch = allocation->Width * 4u;
    }
    AgxwMemoryUnlock(adapter);

    RtlZeroMemory(&release, sizeof(release));
    release.ReleaseHandle = release_handle;
    release.Type = DXGK_HANDLE_ALLOCATION;
    adapter->DxgkInterface.DxgkCbReleaseHandleData(release);

    info->hDeviceSpecificAllocation = open;
    /* Subresource zero starts at the allocation base.  Pitch is required for
     * the shared GDI-compatible primary and remains zero for render-only
     * allocations, exactly as DXGKARG_OPENALLOCATION specifies. */
    ((DXGKARG_OPENALLOCATION *)pOpenAllocation)->SubresourceOffset = 0u;
    ((DXGKARG_OPENALLOCATION *)pOpenAllocation)->Pitch = gdi_pitch;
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
    NTSTATUS status;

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
    allocation->Adapter = adapter;
    allocation->Plan = plan;
    allocation->ShadowPageCount = shadow_pages;
    if (plan.primary) {
        status = AgxwMemoryPrimaryArenaReserve(
            adapter, allocation, shadow_pages);
        if (!NT_SUCCESS(status)) {
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return status;
        }
    }
    status = AgxwMemoryFallbackRecordsProvision(
        adapter, shadow_pages, allocation, FALSE,
        AGXW_ALLOCATION_SHADOW_META_TAG,
        &allocation->FallbackRecords);
    if (!NT_SUCCESS(status)) {
        AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
        allocation->Adapter = NULL;
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return status;
    }
    if (plan.primary) {
        status = AgxwMemoryPrimaryArenaAttach(adapter, allocation);
        if (!NT_SUCCESS(status)) {
            AgxwMemoryDestroyAllocationFallbackAdmission(
                adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return status;
        }
    }

    if (pCreateAllocation->Flags.Resource) {
        resource = (AGXW_RESOURCE *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*resource), AGXW_RESOURCE_POOL_TAG);
        if (resource == NULL) {
            AgxwMemoryDestroyAllocationFallbackAdmission(
                adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(resource, sizeof(*resource));
    }

    allocation->Magic = AGXW_ALLOCATION_MAGIC;
    allocation->Resource = resource;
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
    if (adapter->AllocationCount >= AGXW_MAX_ALLOCATIONS ||
        shadow_pages > (SIZE_T)MAXLONG ||
        InterlockedCompareExchange(
            &adapter->AllocationFallbackCapacity, 0, 0) >
            MAXLONG - (LONG)shadow_pages) {
        AgxwMemoryUnlock(adapter);
        if (resource != NULL) {
            ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
        }
        AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
        allocation->Adapter = NULL;
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
#if AGXW_ENABLE_SCANOUT_ADOPTION
    adapter->AllocationCreateGeneration++;
    allocation->CreateGeneration = adapter->AllocationCreateGeneration;
    allocation->ScanoutDonor = plan.scanout_donor != 0u ? TRUE : FALSE;
    if (plan.adopt_content != 0u) {
        ULONG failure_reason = AGXW_ADOPT_FAIL_NONE;
        AGXW_ALLOCATION *donor = AgxwAdoptConsumeLatchLocked(
            adapter, plan.allocation_size, &failure_reason);

        if (donor == NULL) {
            /* Fail the whole create: a primary whose displayed content is
             * not the donor DWM rendered into must never exist. */
            (VOID)InterlockedIncrement(&adapter->AdoptFailureCount);
            (VOID)InterlockedExchange(
                &adapter->AdoptLastFailureReason, (LONG)failure_reason);
            AgxwMemoryUnlock(adapter);
            if (resource != NULL) {
                ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
            }
            AgxwMemoryDestroyAllocationFallbackAdmission(
                adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return STATUS_INVALID_PARAMETER;
        }
        allocation->ContentDonor = donor;
        donor->ContentAdopter = allocation;
        (VOID)InterlockedIncrement(&adapter->AdoptSuccessCount);
        (VOID)InterlockedIncrement(&adapter->AdoptActiveCount);
    }
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */
    allocation->Next = adapter->AllocationList;
    adapter->AllocationList = allocation;
    adapter->AllocationCount++;
    (VOID)InterlockedExchangeAdd(
        &adapter->AllocationFallbackCapacity, (LONG)shadow_pages);
#if AGXW_ENABLE_SCANOUT_ADOPTION
    if (allocation->ScanoutDonor) {
        AgxwAdoptLatchDonorLocked(adapter, allocation);
    }
#endif
    AgxwMemoryUnlock(adapter);

    /* This miniport registers the WDDM 2.0 (0x5023) DDI.  At that boundary
     * VidMm consumes this union as the byte Alignment member.  Writing the
     * newer compressed page-size view produced the measured non-power-of-two
     * value 0x41000 for CDD's shared primary, so GPUVA mapping failed before
     * CommitVidPn.  A byte-exact 64-KiB alignment, 64-KiB-rounded Size, and
     * the segment's Use64KBPages capability are the documented WDDM 2.0
     * inputs that let VidMm select 64-KiB PTEs.  VidMm may still convert a
     * range to 4-KiB PTEs in system memory; the admission above provisions
     * every native fallback needed for that conversion. */
    info->Alignment = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;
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
    /* D3DDDI_ALLOCATIONINFO2::Primary makes Cached (and the other system-
     * memory backing flags) illegal in this KMD output.  PRIMARY admission
     * already excludes WRITEBACK, but retain the explicit output guard at
     * the WDDM boundary so a future policy extension cannot regress desktop
     * topology activation into dxgkrnl's pre-commit rejection. */
    info->FlagsWddm2.Cached = plan.primary ? 0u : plan.cached;
    /* Keep large-page mapping enabled when the UMD permits it; the admitted
     * fallback remains available for a legal later 4-KiB conversion. */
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
    UINT refresh_hz;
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
    refresh_hz = adapter->Display.ActiveRefreshHz;
    AgxwMemoryUnlock(adapter);

    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ &&
        refresh_hz != ASI_DISP_J414S_REFRESH_HZ) {
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }

    pDescribeAllocation->Width = width;
    pDescribeAllocation->Height = height;
    pDescribeAllocation->Format = format;
    pDescribeAllocation->MultisampleMethod.NumSamples = 1u;
    pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0u;
    pDescribeAllocation->RefreshRate.Numerator = refresh_hz;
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
                allocation->FallbackRecords;
            SIZE_T record_index;

            /* Prove the complete registry set before removing its first
             * member, so allocation retirement is transactional. */
            for (record_index = 0u;
                 records != NULL &&
                 record_index < allocation->ShadowPageCount;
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
                        &record->DisplayReferenceCount, 0, 0) != 0) {
                    AgxwMemoryUnlock(adapter);
                    return STATUS_INVALID_DEVICE_STATE;
                }
            }
            for (record_index = 0u;
                 records != NULL &&
                 record_index < allocation->ShadowPageCount;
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
        AgxwAdoptUnlinkForDestroyLocked(adapter, allocation);
        *link = allocation->Next;
        adapter->AllocationCount--;
        (VOID)InterlockedExchangeAdd(
            &adapter->AllocationFallbackCapacity,
            -(LONG)allocation->ShadowPageCount);
        if (allocation->Resource != NULL &&
            AgxwResourceValid(allocation->Resource, adapter) &&
            allocation->Resource->Allocation == allocation) {
            allocation->Resource->Allocation = NULL;
        }
        allocation->Magic = 0;
        allocation->Resource = NULL;
        allocation->Next = NULL;
        AgxwMemoryUnlock(adapter);
        AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
        allocation->Adapter = NULL;
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
    }

    if (pDestroyAllocation->Flags.DestroyResource) {
        resource->Magic = 0;
        ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * v51 diagnostics: adoption counters plus the on-demand panel-source read.
 *
 * The sampler maps the physical pages latched by the most recent successful
 * display page-reference (the exact pages the display transport was given)
 * and ORs their bytes.  scanout_sample_byte_or != 0 is therefore direct
 * evidence that the memory the panel scans out contains pixels -- the
 * one-boot verdict for scanout-donor adoption.  Bounded: at most
 * AGXW_DIAG_SCANOUT_SAMPLE_MAX native pages, first 4 KiB of each, mapped
 * read-only once per query.  Runs only from the PASSIVE QueryAdapterInfo
 * path; a benign race against surface eviction can at worst sample stale
 * pixels, never write anything.
 * ------------------------------------------------------------------------- */

#if AGXW_ENABLE_SCANOUT_ADOPTION
typedef struct _AGXW_DIAG_SAMPLE_MDL {
    MDL Mdl;
    PFN_NUMBER Pfns[AGXW_DIAG_SCANOUT_SAMPLE_MAX];
} AGXW_DIAG_SAMPLE_MDL;

_Use_decl_annotations_
VOID AgxwFillAdoptionDiagnostics(
    PAGXW_ADAPTER Adapter, struct agxw_paging_diagnostics *Diagnostics)
{
    uint64_t sample[AGXW_DIAG_SCANOUT_SAMPLE_MAX];
    AGXW_DIAG_SAMPLE_MDL mdl_storage;
    PPFN_NUMBER pfns;
    PVOID mapping;
    LONG count;
    LONG cached;
    LONG adopted;
    LONG generation;
    LONG index;
    uint32_t byte_or = 0u;
    uint32_t nonzero_pages = 0u;

    if (Adapter == NULL || Diagnostics == NULL)
        return;
    Diagnostics->adopt_donor_latch_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDonorLatchCount, 0, 0);
    Diagnostics->adopt_donor_latch_overwrites =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDonorLatchOverwrites, 0, 0);
    Diagnostics->adopt_success_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptSuccessCount, 0, 0);
    Diagnostics->adopt_failure_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptFailureCount, 0, 0);
    Diagnostics->adopt_last_failure_reason =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptLastFailureReason, 0, 0);
    Diagnostics->adopt_active_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptActiveCount, 0, 0);
    Diagnostics->adopt_severed_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptSeveredCount, 0, 0);
    Diagnostics->adopt_display_references =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDisplayReferences, 0, 0);
    Diagnostics->adopt_display_reference_failures =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDisplayReferenceFailures, 0, 0);
    Diagnostics->adopt_cdd_touch_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptCddTouchCount, 0, 0);
    Diagnostics->scanout_sample_status = (int32_t)STATUS_NOT_FOUND;
    Diagnostics->scanout_sample_pages = 0u;
    Diagnostics->scanout_sample_nonzero_pages = 0u;
    Diagnostics->scanout_sample_byte_or = 0u;
    Diagnostics->scanout_sample_adopted = 0u;
    Diagnostics->scanout_sample_generation = 0u;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        Diagnostics->scanout_sample_status =
            (int32_t)STATUS_INVALID_DEVICE_STATE;
        return;
    }
    AgxwMemoryLock(Adapter);
    count = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleCount, 0, 0);
    cached = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleCached, 0, 0);
    adopted = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleAdopted, 0, 0);
    generation = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleGeneration, 0, 0);
    if (count > 0 && count <= (LONG)AGXW_DIAG_SCANOUT_SAMPLE_MAX) {
        RtlCopyMemory(sample, (const VOID *)Adapter->DiagScanoutSamplePhysical,
                      (SIZE_T)count * sizeof(sample[0]));
    }
    AgxwMemoryUnlock(Adapter);

    Diagnostics->scanout_sample_adopted = adopted != 0 ? 1u : 0u;
    Diagnostics->scanout_sample_generation = (uint32_t)generation;
    if (count <= 0 || count > (LONG)AGXW_DIAG_SCANOUT_SAMPLE_MAX) {
        return; /* nothing referenced for display yet: NOT_FOUND stands */
    }
    for (index = 0; index < count; index++) {
        if (sample[index] == 0u ||
            sample[index] >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (sample[index] & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
            Diagnostics->scanout_sample_status =
                (int32_t)STATUS_INVALID_ADDRESS;
            return;
        }
    }
    RtlZeroMemory(&mdl_storage, sizeof(mdl_storage));
    MmInitializeMdl(&mdl_storage.Mdl, NULL,
                    (SIZE_T)count * PAGE_SIZE);
    mdl_storage.Mdl.MdlFlags |= MDL_PAGES_LOCKED;
    pfns = MmGetMdlPfnArray(&mdl_storage.Mdl);
    for (index = 0; index < count; index++) {
        pfns[index] = (PFN_NUMBER)(sample[index] >> PAGE_SHIFT);
    }
    mapping = MmMapLockedPagesSpecifyCache(
        &mdl_storage.Mdl, KernelMode,
        cached != 0 ? MmCached : MmWriteCombined, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute | MdlMappingNoWrite);
    if (mapping == NULL) {
        Diagnostics->scanout_sample_status =
            (int32_t)STATUS_INSUFFICIENT_RESOURCES;
        return;
    }
    for (index = 0; index < count; index++) {
        const UCHAR *page = (const UCHAR *)mapping +
                            (SIZE_T)index * PAGE_SIZE;
        uint32_t page_or = 0u;
        SIZE_T offset;

        for (offset = 0u; offset < PAGE_SIZE; offset++) {
            page_or |= page[offset];
        }
        byte_or |= page_or;
        if (page_or != 0u)
            nonzero_pages++;
    }
    MmUnmapLockedPages(mapping, &mdl_storage.Mdl);
    Diagnostics->scanout_sample_status = (int32_t)STATUS_SUCCESS;
    Diagnostics->scanout_sample_pages = (uint32_t)count;
    Diagnostics->scanout_sample_nonzero_pages = nonzero_pages;
    Diagnostics->scanout_sample_byte_or = byte_or;
}
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */
