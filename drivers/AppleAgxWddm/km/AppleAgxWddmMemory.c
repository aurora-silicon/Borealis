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
#define AGXW_ALLOCATION_READ_RETENTION_TAG 'DQGA'
#define AGXW_READ_RETENTION_SNAPSHOT_TAG 'NQGA'
#define AGXW_READ_PUBLICATION_PLAN_TAG 'PQGA'
#define AGXW_READ_PUBLICATION_PLAN_MAX_PAGES 65536u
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
    /* HISTORICAL NOTE (2026-08-18): a persistent per-alias system mapping was
     * tried here to avoid map/unmap on every touch.  It was reverted.  The
     * justification was a suspected TLB-shootdown IPI storm, and measurement
     * later showed the IPI rate is identical with the GPU switched off -- so
     * the cost it removed was never real -- while the cached pointer outlived
     * a rebind and faulted on an unmapped VA (KiDispatchException with
     * far=0xfffff7..0005000, unwind failure, recursive dispatch, stack blown).
     * The bounded two-slot scratch window below is correct because the mapping
     * cannot outlive the copy that took it.  Do not reintroduce a cached
     * mapping without an invalidation tied to every rebind AND a measurement
     * showing it matters. */
    /* System mapping held for the life of the current bind.
     *
     * The display copy paths used to map and unmap this page through a
     * two-slot reserved window on every touch.  A 3024x1964 primary is 1450
     * 16-KiB pages, so one composed frame performed 1450 map/unmap pairs, and
     * every MmUnmapReservedMapping is a TLB invalidation that IPIs the other
     * nine processors -- about thirteen thousand IPIs per frame.  Measured
     * over ninety seconds of a GPU-active session: 1,421,888 IPI accepts
     * against 38,221 hardware interrupts, 1.85M accepts total (~20,500/s) with
     * 214,079 of them spurious.  That storm, not any single long routine, is
     * what kept the machine at raised IRQL until the DPC watchdog fired.
     *
     * The PFNs behind the alias belong to VidMm and change on every rebind, so
     * the mapping is dropped in Bind and Release; within one bind it is stable
     * and costs nothing to keep. */
    PVOID ResidentVa;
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
    /* Cached VM read snapshots keep allocation identity alive between
     * submissions without blocking VidMm leaf replacement. Active borrowers
     * separately hold SubmissionReferenceCount. */
    volatile LONG ReadMappingReferenceCount;
    /* dxgkrnl never retries a failed DxgkDdiDestroyAllocation, so refusing a
     * destroy leaks the allocation's backing-pool lease for the life of the
     * adapter.  When a reference is genuinely still outstanding the allocation
     * is instead marked DestroyPending: the runtime handle dies immediately and
     * DestroyAllocation returns success, while the backing is retired by the
     * reaper once the last reference drops. */
    volatile LONG DestroyPending;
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
    BOOLEAN DirectScanout;
    BOOLEAN AdoptSevered;
    /* Non-zero once a GPU write into this allocation has COMPLETED.
     *
     * AgxwBackingPoolLeaseLocked zeroes every new lease, so a freshly created
     * primary is black by construction. The display worker's only content gate
     * asks whether a GPU write is in FLIGHT, which is false for a buffer
     * nobody has drawn into yet, so a brand-new primary was publishable the
     * instant SetVidPnSourceAddress named it. Measured 2026-08-21 on 0.1.712:
     * opening the Start menu published such a primary and the panel sampled
     * SCANOUT_FULL byte_or=0x00 nonzero_pages=0/1450 -- every page black --
     * while the flip itself completed normally. 0.1.696 measured the same
     * thing during a Notepad open.
     *
     * This is deliberately NOT gated on the diagnostics level: it is a
     * functional ordering input, not telemetry. */
    volatile LONG GpuWriteCompletedCount;
};

typedef struct _AGXW_ALLOCATION_FALLBACK_RECORD {
    ULONG State; /* 0 free, 1 transaction-private, 2 live */
    UCHAR BackingOwnership; /* enum agxw_shadow_backing_ownership */
    PAGXW_ALLOCATION Allocation;
    SIZE_T PageIndex;
    AGXW_KERNEL_ALLOCATION Backing;
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    struct ntasi_agx_bo_shadow_page Page;
    AGXW_SHADOW_LOOKUP_ENTRY Lookup;
    /* Nonzero only after this exact source identity has been copied into the
     * backing during the adapter's active final-submit sync epoch. DeviceLock
     * serializes the stamp with rebind, release, and every submit walk. */
    uint64_t LastCopyInSyncEpoch;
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
    PVOID *ElasticCpuPages;
    PAGXW_ADAPTER Adapter;
    ULONG PoolFirstPage;
    PVOID PoolCpuAddress;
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
    AGXW_ALLOCATION *Allocation;
    AGXW_ALLOCATION *SecondAllocation;
    ULONG AllocationCount;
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
/* v91: WHICH call site last saw AgxwMemorySourceAliasMapLocked return NULL
 * on the CDD present path (adapter CddAliasMapFailSite).  The v72 cause
 * counters (no_mdl / slot_busy / map_failed) say WHY; the site+page pair says
 * WHERE, separating "one poisoned page" from "load-dependent refusals". */
#define AGXW_CDD_ALIAS_SITE_NONE          0u
#define AGXW_CDD_ALIAS_SITE_LINEAR_DEST   1u
#define AGXW_CDD_ALIAS_SITE_ROWVA_DEST    2u
#define AGXW_CDD_ALIAS_SITE_ROWVA_SRCPROBE 3u
#define AGXW_CDD_ALIAS_SITE_ROW_SOURCE    4u
#define AGXW_CDD_ALIAS_SITE_ROW_DEST      5u
#define AGXW_CDD_ALIAS_SITE_FILL_DEST     6u
#define AGXW_CDD_ALIAS_SITE_REFRESH_PAGE  7u
#define AGXW_CDD_ALIAS_SITE_LINEAR_OVERLAY 8u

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
    BOOLEAN AllowUncommittedForRead,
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

/* Accumulate (never overwrite) the ENTRY refusal reasons: several can be true
 * at once, and a last-wins latch would hide the first and most explanatory. */
static VOID AgxwNoteCreateAllocationEntryReason(
    PAGXW_ADAPTER Adapter, uint32_t Reason)
{
    LONG seen;
    LONG want;

    if (Adapter == NULL || Reason == 0u)
        return;
    do {
        seen = InterlockedCompareExchange(
            &Adapter->CreateAllocationEntryReason, 0, 0);
        want = seen | (LONG)Reason;
        if (want == seen)
            return;
    } while (InterlockedCompareExchange(
                 &Adapter->CreateAllocationEntryReason, want, seen) != seen);
}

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

/* These allocation-owned native pages are the authoritative storage domain.
 * VidMm's source PFNs remain bound for residency/accounting and CPU visibility,
 * but they must never be gathered back over completed GPU content. */
static BOOLEAN AgxwAllocationOwnsCanonicalBacking(
    const AGXW_ALLOCATION *Allocation)
{
    return Allocation != NULL &&
           (Allocation->DirectScanout || Allocation->ScanoutDonor);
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
    return record->State == 2u &&
                   record->BackingOwnership == AGXW_SHADOW_BACKING_LIVE &&
                   record->Allocation == Allocation &&
                   record->PageIndex == PageIndex
               ? &record->Backing
               : NULL;
}

/* Latch the page index and call site of the most recent alias-map NULL on
 * the CDD path.  Last-wins on purpose (same rationale as the flip-reject
 * latch): a first-failure latch would pin a boot-time one-off and hide the
 * one refusing every frame. */
static VOID AgxwCddNoteAliasMapFail(
    PAGXW_ADAPTER Adapter, SIZE_T PageIndex, ULONG Site)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddAliasMapFailPage,
        PageIndex > (SIZE_T)MAXLONG ? -1 : (LONG)PageIndex);
    (VOID)InterlockedExchange(
        &Adapter->CddAliasMapFailSite, (LONG)Site);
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
    return record->State == 2u &&
                   record->BackingOwnership == AGXW_SHADOW_BACKING_LIVE &&
                   record->Allocation == Allocation &&
                   record->PageIndex == PageIndex
               ? record
               : NULL;
}

_Use_decl_annotations_
NTSTATUS AgxwBeginAllocationShadowCopyEpochLocked(
    PAGXW_ADAPTER Adapter, uint64_t *EpochOut)
{
    AGXW_ALLOCATION *allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD reserve_records;
    uint64_t epoch;
    uint8_t reset_page_epochs;
    ULONG reserve_index;

    if (EpochOut != NULL)
        *EpochOut = 0u;
    if (Adapter == NULL || EpochOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->AllocationShadowActiveCopyEpoch != 0u) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    epoch = agxw_shadow_copy_epoch_advance(
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->AllocationShadowCopyEpochs, 0, 0),
        &reset_page_epochs);
    if (epoch == 0u)
        return STATUS_INTEGER_OVERFLOW;
    if (reset_page_epochs != 0u) {
        /* Epoch zero is never active.  On the theoretical 2^64-submit wrap,
         * clear every allocation-owned and transaction-reserve stamp before
         * epoch one can compare equal to an ancient live record. */
        for (allocation = Adapter->AllocationList;
             allocation != NULL; allocation = allocation->Next) {
            SIZE_T page_index;

            for (page_index = 0u;
                 allocation->FallbackRecords != NULL &&
                 page_index < allocation->ShadowPageCount;
                 page_index++) {
                allocation->FallbackRecords[page_index]
                    .LastCopyInSyncEpoch = 0u;
            }
        }
        reserve_records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
            Adapter->AllocationFallbackRecords;
        for (reserve_index = 0u;
             reserve_records != NULL &&
             reserve_index < Adapter->AllocationFallbackRecordCapacity;
             reserve_index++) {
            reserve_records[reserve_index].LastCopyInSyncEpoch = 0u;
        }
    }
    (VOID)InterlockedExchange64(
        &Adapter->AllocationShadowCopyEpochs, (LONG64)epoch);
    Adapter->AllocationShadowActiveCopyEpoch = epoch;
    *EpochOut = epoch;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwEndAllocationShadowCopyEpochLocked(
    PAGXW_ADAPTER Adapter, uint64_t Epoch)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Epoch == 0u || Adapter->AllocationShadowActiveCopyEpoch != Epoch)
        status = STATUS_INVALID_DEVICE_STATE;
    /* Never let an internal mismatch leave standalone display/paging callers
     * inheriting a stale submit epoch. The submit still fails closed. */
    Adapter->AllocationShadowActiveCopyEpoch = 0u;
    return status;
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
    SIZE_T phase;
    SIZE_T taken = 0u;
    SIZE_T index;

    if (References == NULL || ReferenceCount == 0u)
        return;
    step = (ReferenceCount + AGXW_DIAG_SCANOUT_SAMPLE_MAX - 1u) /
           AGXW_DIAG_SCANOUT_SAMPLE_MAX;
    if (step == 0u)
        step = 1u;
    /* Rotate the phase by generation: slot 0 starts at page 0, then 1, then
     * 2 ... so `step` consecutive latches together cover every reference.  A
     * fixed phase re-reads the same 1% of the primary forever, which is how
     * a sparse-but-present desktop reads back as a flat 0x00. */
    phase = (SIZE_T)((ULONG)InterlockedCompareExchange(
                &Adapter->DiagScanoutSampleGeneration, 0, 0)) % step;
    for (index = phase;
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

    /* Retain EVERY reference, not a sample of them, so the diagnostics query
     * can OR the whole primary on demand.  NonPagedPoolNx is legal at this
     * IRQL; on failure the wide probe simply reports no pages and the 64-slot
     * sample above still stands. */
    if ((LONG)ReferenceCount >
        InterlockedCompareExchange(&Adapter->DiagScanoutFullCapacity, 0, 0)) {
        PVOID grown = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, ReferenceCount * sizeof(uint64_t),
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);

        if (grown != NULL) {
            PVOID stale = Adapter->DiagScanoutFullPages;

            (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCount, 0);
            Adapter->DiagScanoutFullPages = grown;
            (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCapacity,
                                      (LONG)ReferenceCount);
            if (stale != NULL)
                ExFreePoolWithTag(stale,
                                  AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        }
    }
    if (Adapter->DiagScanoutFullPages != NULL &&
        (LONG)ReferenceCount <=
            InterlockedCompareExchange(
                &Adapter->DiagScanoutFullCapacity, 0, 0)) {
        uint64_t *full = (uint64_t *)Adapter->DiagScanoutFullPages;

        for (index = 0u; index < ReferenceCount; index++)
            full[index] = References[index].PhysicalAddress;
        (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCount,
                                  (LONG)ReferenceCount);
    }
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
        *ZoneFirstPage = Adapter->BackingPoolPartition.kmd_cached_first_page;
        *ZonePageCount = Adapter->BackingPoolPartition.kmd_cached_page_count;
        *ZoneData = Adapter->BackingPoolData;
        return Adapter->BackingPoolData != NULL &&
               Adapter->BackingPoolCachedDataLength ==
                   (SIZE_T)*ZonePageCount *
                       NTASI_AGX_BO_UAT_PAGE_SIZE;
    }
    if (CacheType == MmNonCached) {
        *ZoneFirstPage =
            Adapter->BackingPoolPartition.kmd_noncached_first_page;
        *ZonePageCount =
            Adapter->BackingPoolPartition.kmd_noncached_page_count;
        *ZoneData = Adapter->BackingPoolNonCachedData;
        return Adapter->BackingPoolNonCachedData != NULL &&
               Adapter->BackingPoolNonCachedDataLength ==
                   (SIZE_T)*ZonePageCount *
                       NTASI_AGX_BO_UAT_PAGE_SIZE;
    }
    return FALSE;
}

static NTSTATUS AgxwBackingPoolLeaseLocked(
    PAGXW_ADAPTER Adapter, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType, BOOLEAN AllowCachedSpill,
    ULONG *FirstPage, PVOID *CpuAddress)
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
        /*
         * ONE-WAY SPILL: cached -> noncached.
         *
         * The zones are not symmetric.  Noncached is the STRICTER attribute,
         * so serving a cached request from the noncached half is always
         * correct -- it only forgoes caching.  The reverse is not: a scanout
         * donor in the cached half would be scanned by DCP while the CPU could
         * hold those lines dirty, so noncached never spills.
         *
         * This is what lets the 25/75 split work.  Measured with a live
         * desktop at that split: the cached half was down to 735 free pages
         * (largest run 268) and DWM was refused a 23 MB surface, while the
         * noncached half had 3170 free with a 2048-page run that would have
         * satisfied it.  The elastic path cannot always cover the gap either,
         * because it must find the whole allocation CONTIGUOUS and 23 MB of
         * contiguous system memory is not dependable.
         */
        BOOLEAN spilled = FALSE;

        if (CacheType == MmCached && AllowCachedSpill) {
            ULONG spill_first =
                Adapter->BackingPoolPartition.kmd_noncached_first_page;
            ULONG spill_pages =
                Adapter->BackingPoolPartition.kmd_noncached_page_count;
            /* The cached->noncached spill may consume only the HEAD of the
             * noncached zone; its TAIL is reserved for scanout donors, which
             * need one CONTIGUOUS full-screen run in a zone that never grows
             * and never downgrades.  Without this the spill fragments the zone
             * and the first donor create fails 0xC000009A at
             * FALLBACK_PROVISION.  A cached request that only fits inside the
             * reserve is refused so the caller can apply a class-specific
             * policy. Direct MmNonCached leases (donors, firmware) are
             * unchanged: they still search the whole zone; only the cached
             * spill is bounded. */
            ULONG spillable_pages =
                spill_pages > AGXW_BACKING_POOL_DONOR_RESERVE_PAGES
                    ? spill_pages - AGXW_BACKING_POOL_DONOR_RESERVE_PAGES
                    : 0u;

            if (PageCount <= spillable_pages) {
                first = RtlFindClearBits(
                    &Adapter->BackingPoolBitmap, PageCount, spill_first);
                if (first != 0xffffffffu && first >= spill_first &&
                    first <= spill_first + spillable_pages - PageCount) {
                    zone_first = spill_first;
                    zone_pages = spill_pages;
                    zone_data = Adapter->BackingPoolNonCachedData;
                    spilled = zone_data != NULL;
                }
            }
        }
        if (!spilled) {
            (VOID)InterlockedIncrement(&Adapter->BackingPoolLeaseFailures);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        (VOID)InterlockedIncrement(&Adapter->BackingPoolCachedSpillCount);
    }
    if (first > Adapter->BackingPoolPageCount - PageCount) {
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    RtlSetBits(&Adapter->BackingPoolBitmap, first, PageCount);
    /* ZERO_ON_LEASE is authenticated in the v1 header.  Zero the exact range
     * before any MDL/PFN identity is published to an allocation.
     *
     * RtlZeroMemory, NOT RtlSecureZeroMemory.  The "secure" variant is
     * SPECIFIED to defeat the optimizer -- it writes through volatile and
     * lowers to a byte-at-a-time loop (`strb wzr, [x10], #0x1`).  Here that
     * means zeroing PageCount * 16 KiB one byte at a time WHILE HOLDING the
     * memory lock, and a lease can be thousands of pages; part of this pool
     * is the noncached zone, where every single byte is its own bus
     * transaction.
     *
     * Caught by sampling guest CPU state ~1 Hz through a live session:
     * AgxwBackingPoolLeaseLocked+0x24c was the hottest driver frame on the
     * machine, and stalling this path is what pushes GPU submission past
     * dxgkrnl's timeout into 0x116 VIDEO_TDR_ERROR.
     *
     * Nothing is lost by the change: the secure variant exists to stop dead-
     * store elimination of secrets that are never read again, and this range
     * is published to an allocation immediately afterwards, so the compiler
     * could not have elided it in the first place. */
    RtlZeroMemory(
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

/* Direct scanout deliberately advertises NonCpuVisiblePrimary.  Its DCP
 * readiness is therefore the allocation-owned backing/lookup contract, not
 * the CPU alias contract used by CDD.  Keep this separate so no CDD caller can
 * accidentally treat a GPU-only primary as lockable. */
static NTSTATUS AgxwMemoryDirectBackingReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    SIZE_T expected_pages;
    SIZE_T page_index;

    if (Adapter == NULL ||
        !AgxwAllocationValid(Allocation, Adapter) ||
        !Allocation->Describable || !Allocation->DirectScanout ||
        Allocation->Plan.direct_scanout == 0u ||
        Allocation->Plan.primary == 0u ||
        Allocation->Plan.shareable == 0u ||
        Allocation->Plan.cached != 0u ||
        Allocation->Plan.cpu_visible != 0u ||
        Allocation->Plan.vm_private != 0u ||
        InterlockedCompareExchange(
            &Allocation->DisplayReferenceCount, 0, 0) <= 0 ||
        Allocation->Plan.allocation_size == 0u ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T ||
        (Allocation->Plan.allocation_size &
         (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        Allocation->FallbackRecords == NULL) {
        return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
    }
    expected_pages = (SIZE_T)(
        Allocation->Plan.allocation_size / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (expected_pages == 0u ||
        expected_pages != Allocation->ShadowPageCount)
        return STATUS_INVALID_BUFFER_SIZE;

    for (page_index = 0u; page_index < expected_pages; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[page_index];
        AGXW_ALLOCATION *lookup_allocation = NULL;
        SIZE_T lookup_page = 0u;
        uint64_t physical;

        if (record->State != 2u || record->Allocation != Allocation ||
            record->PageIndex != page_index || record->Page.bound == 0u ||
            record->Page.source_count !=
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
            record->Page.gpu_dirty != 0u ||
            record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.PhysicalPages == NULL ||
            record->Backing.PageCount != 1u ||
            record->Backing.Size != NTASI_AGX_BO_UAT_PAGE_SIZE ||
            record->Lookup.Allocation != Allocation ||
            record->Lookup.PageIndex != page_index ||
            record->Lookup.Record != record ||
            record->Lookup.Generation == 0u) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        physical = record->Backing.PhysicalPages[0];
        if (physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
            record->Lookup.PhysicalAddress != physical ||
            !NT_SUCCESS(AgxwFindAllocationShadowPhysicalLocked(
                Adapter, physical, &lookup_allocation, &lookup_page)) ||
            lookup_allocation != Allocation || lookup_page != page_index) {
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwBackingPoolLease(
    PAGXW_ADAPTER Adapter, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType, BOOLEAN AllowCachedSpill,
    ULONG *FirstPage, PVOID *CpuAddress)
{
    NTSTATUS status;

    AgxwMemoryLock(Adapter);
    status = AgxwBackingPoolLeaseLocked(
        Adapter, PageCount, CacheType, AllowCachedSpill,
        FirstPage, CpuAddress);
    AgxwMemoryUnlock(Adapter);
    return status;
}

/* Which carveout zone owns this pool page index.  See the note in
 * AgxwBackingPoolReleaseLocked: after the one-way cached->noncached spill, an
 * allocation's CacheType no longer identifies its zone. */
static BOOLEAN AgxwBackingPoolZoneForPage(
    PAGXW_ADAPTER Adapter, ULONG FirstPage,
    ULONG *ZoneFirstPage, ULONG *ZonePageCount, PUCHAR *ZoneData)
{
    static const MEMORY_CACHING_TYPE classes[2] = { MmCached, MmNonCached };
    ULONG index;

    if (Adapter == NULL || ZoneFirstPage == NULL || ZonePageCount == NULL ||
        ZoneData == NULL)
        return FALSE;
    for (index = 0u; index < ARRAYSIZE(classes); index++) {
        ULONG first = 0u;
        ULONG pages = 0u;
        PUCHAR data = NULL;

        if (!AgxwBackingPoolCacheClass(
                Adapter, classes[index], &first, &pages, &data))
            continue;
        if (FirstPage >= first && FirstPage < first + pages) {
            *ZoneFirstPage = first;
            *ZonePageCount = pages;
            *ZoneData = data;
            return TRUE;
        }
    }
    return FALSE;
}

static VOID AgxwBackingPoolReleaseLocked(
    PAGXW_ADAPTER Adapter, ULONG FirstPage, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType)
{
    ULONG clear;
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;

    /* Resolve by PAGE INDEX, not CacheType.  A cached request may have spilled
     * into the noncached half, so its CacheType no longer says where its pages
     * are; asking by CacheType resolved the wrong zone and tripped the range
     * assertion below on the first free of a spilled lease (measured: bugcheck
     * 0xC4 'AWX5' with FirstPage 56718, which is in the noncached zone). */
    AGXW_UNUSED(CacheType);
    if (Adapter == NULL || PageCount == 0u ||
        PageCount > Adapter->BackingPoolPageCount ||
        FirstPage > Adapter->BackingPoolPageCount - PageCount ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        !AgxwBackingPoolZoneForPage(
            Adapter, FirstPage, &zone_first, &zone_pages, &zone_data) ||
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
     * barrier may another allocation observe the range as free.
     *
     * RtlZeroMemory for the same reason as the lease path above: the secure
     * variant's byte-at-a-time volatile loop is ruinous over 16 KiB pages of
     * (partly noncached) pool memory held under the lock. */
    RtlZeroMemory(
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

/* Chunked elastic backing shared by both consumers of the pool.
 *
 * Allocates NativePages 16 KiB pages from contiguous system memory in modest
 * chunks -- contiguity is only required WITHIN a UAT page -- fills
 * PhysicalPages with the per-page physical bases.  Kernel allocations request
 * one contiguous system VA through Mdl; fallback blocks instead request a CPU
 * pointer for every native page, avoiding the 16-bit MDL Size ceiling.  The
 * record is retained on the adapter so the free path can find it by its first
 * mapped address.
 *
 * CACHED only: a noncached system allocation would leave a cached linear-map
 * alias behind, the ARM64 hazard the carveout exists to avoid. */
static NTSTATUS AgxwBackingPoolElasticAllocateLocked(
    PAGXW_ADAPTER Adapter, SIZE_T NativePages, PMDL CallerMdl,
    uint64_t *PhysicalPages, PVOID *CpuAddress, PVOID *CpuPages)
{
    /* The mapping MDL is allocated here and owned by the record.
     *
     * It must NOT be borrowed from the caller: the block path's
     * BackingMdlStorage is an array of one MDL per 16 KiB record, so
     * initialising a single block-spanning MDL over it overruns into the
     * following entries, and the per-record loop then re-initialises the same
     * bytes underneath a live mapping -- bugcheck 0xDA SYSTEM_PTE_MISUSE
     * (P1 0x302). */
    PAGXW_ELASTIC_RECORD record = NULL;
    PMDL Mdl = CallerMdl;
    SIZE_T mdl_bytes;
    BOOLEAN owns_mdl = FALSE;
    SIZE_T chunk_pages = AGXW_ELASTIC_CHUNK_PAGES;
    SIZE_T chunk_bytes;
    SIZE_T chunk_count;
    SIZE_T chunk_index;
    SIZE_T record_bytes;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PPFN_NUMBER pfns;
    PVOID mapped = NULL;
    BOOLEAN page_mapped = CpuPages != NULL;

    if (Adapter == NULL || PhysicalPages == NULL ||
        CpuAddress == NULL || NativePages == 0u ||
        (page_mapped && CallerMdl != NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *CpuAddress = NULL;
    if (page_mapped)
        RtlZeroMemory(CpuPages, NativePages * sizeof(*CpuPages));
    /* The caller may supply the MDL it will keep in its own record -- the
     * mapping and the recorded MDL MUST be the same object, or later
     * KeFlushIoBuffers calls run against an MDL with no PFN vector and fault on
     * the mapped view (measured: KiDispatchException with
     * far=0xfffff7da40005000, unwind failure, recursive dispatch, stack blown).
     * The block path cannot supply one -- its storage is an array of per-record
     * MDLs -- and instead supplies CpuPages.  NULL means "allocate and own one"
     * only for the contiguous-VA mode. */
    if (Mdl == NULL && !page_mapped) {
        mdl_bytes = AgxwBackingPoolKernelMdlSize(
            NativePages * NTASI_AGX_BO_UAT_PAGE_SIZE);
        if (mdl_bytes == 0u)
            return STATUS_INTEGER_OVERFLOW;
        Mdl = (PMDL)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, mdl_bytes,
            AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        if (Mdl == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        owns_mdl = TRUE;
    }
    if (chunk_pages > NativePages)
        chunk_pages = NativePages;
    chunk_bytes = chunk_pages * NTASI_AGX_BO_UAT_PAGE_SIZE;
    chunk_count = (NativePages + chunk_pages - 1u) / chunk_pages;
    low.QuadPart = 0;
    high.QuadPart = MAXLONGLONG;
    boundary.QuadPart = 0;
    record_bytes = FIELD_OFFSET(AGXW_ELASTIC_RECORD, Chunks) +
                   chunk_count * sizeof(PVOID);
    record = (PAGXW_ELASTIC_RECORD)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, record_bytes,
        AGXW_BACKING_POOL_KERNEL_PA_TAG);
    if (record == NULL) {
        (VOID)InterlockedIncrement(&Adapter->BackingPoolElasticFailures);
        if (owns_mdl)
            ExFreePoolWithTag(Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    record->ChunkBytes = chunk_bytes + NTASI_AGX_BO_UAT_PAGE_SIZE;
    record->ChunkCount = 0u;
    if (!page_mapped) {
        MmInitializeMdl(
            Mdl, NULL, (ULONG)(NativePages * NTASI_AGX_BO_UAT_PAGE_SIZE));
        pfns = MmGetMdlPfnArray(Mdl);
    } else {
        pfns = NULL;
    }
    for (chunk_index = 0u; chunk_index < chunk_count; chunk_index++) {
        SIZE_T pages_here = NativePages - chunk_index * chunk_pages;
        PHYSICAL_ADDRESS raw_physical;
        uint64_t aligned_physical;
        PVOID raw;
        SIZE_T page_in_chunk;

        if (pages_here > chunk_pages)
            pages_here = chunk_pages;
        raw = MmAllocateContiguousMemorySpecifyCacheNode(
            record->ChunkBytes, low, high, boundary, MmCached,
            MM_ANY_NODE_OK);
        if (raw == NULL) {
            (VOID)InterlockedIncrement(
                &Adapter->BackingPoolElasticFailures);
            goto fail;
        }
        record->Chunks[record->ChunkCount++] = raw;
        raw_physical = MmGetPhysicalAddress(raw);
        aligned_physical =
            ((uint64_t)raw_physical.QuadPart +
             NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) &
            ~((uint64_t)NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
        for (page_in_chunk = 0u; page_in_chunk < pages_here;
             page_in_chunk++) {
            SIZE_T native_index = chunk_index * chunk_pages + page_in_chunk;
            uint64_t page_physical =
                aligned_physical +
                (uint64_t)page_in_chunk * NTASI_AGX_BO_UAT_PAGE_SIZE;
            SIZE_T sub;
            SIZE_T aligned_offset =
                (SIZE_T)(aligned_physical -
                         (uint64_t)raw_physical.QuadPart);

            PhysicalPages[native_index] = page_physical;
            if (page_mapped) {
                CpuPages[native_index] =
                    (PUCHAR)raw + aligned_offset +
                    page_in_chunk * NTASI_AGX_BO_UAT_PAGE_SIZE;
            }
            for (sub = 0u;
                 !page_mapped &&
                 sub < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE; sub++) {
                SIZE_T windows_index =
                    native_index *
                        (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE) + sub;

                pfns[windows_index] = (PFN_NUMBER)(
                    (page_physical + sub * PAGE_SIZE) >> PAGE_SHIFT);
            }
        }
    }
    if (page_mapped) {
        mapped = CpuPages[0];
    } else {
        Mdl->MdlFlags |= MDL_PAGES_LOCKED;
        mapped = MmMapLockedPagesSpecifyCache(
            Mdl, KernelMode, MmCached, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
        if (mapped == NULL) {
            (VOID)InterlockedIncrement(&Adapter->BackingPoolElasticFailures);
            goto fail;
        }
    }
    record->CpuAddress = mapped;
    record->Mdl = Mdl;
    record->OwnsMdl = owns_mdl ? 1u : 0u;
    InsertTailList(&Adapter->BackingPoolElasticList, &record->Link);
    (VOID)InterlockedAdd(
        &Adapter->BackingPoolElasticPages, (LONG)NativePages);
    *CpuAddress = mapped;
    return STATUS_SUCCESS;

fail:
    {
        ULONG unwind;

        for (unwind = 0u; unwind < record->ChunkCount; unwind++)
            MmFreeContiguousMemorySpecifyCache(
                record->Chunks[unwind], record->ChunkBytes, MmCached);
    }
    ExFreePoolWithTag(record, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    if (owns_mdl)
        ExFreePoolWithTag(Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    return STATUS_INSUFFICIENT_RESOURCES;
}

/* Release an elastic block by its mapped address.  FALSE means the address is
 * not elastic, so the caller falls through to the bitmap path. */
static BOOLEAN AgxwBackingPoolElasticReleaseLocked(
    PAGXW_ADAPTER Adapter, PVOID CpuAddress, SIZE_T NativePages)
{
    PLIST_ENTRY entry;

    if (Adapter == NULL || CpuAddress == NULL)
        return FALSE;
    for (entry = Adapter->BackingPoolElasticList.Flink;
         entry != &Adapter->BackingPoolElasticList;
         entry = entry->Flink) {
        PAGXW_ELASTIC_RECORD record =
            CONTAINING_RECORD(entry, AGXW_ELASTIC_RECORD, Link);
        ULONG chunk;

        if (record->CpuAddress != CpuAddress)
            continue;
        RemoveEntryList(&record->Link);
        if (record->Mdl != NULL)
            MmUnmapLockedPages(record->CpuAddress, record->Mdl);
        for (chunk = 0u; chunk < record->ChunkCount; chunk++)
            MmFreeContiguousMemorySpecifyCache(
                record->Chunks[chunk], record->ChunkBytes, MmCached);
        if (record->OwnsMdl)
            ExFreePoolWithTag(
                record->Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        ExFreePoolWithTag(record, AGXW_BACKING_POOL_KERNEL_PA_TAG);
        (VOID)InterlockedAdd(
            &Adapter->BackingPoolElasticPages, -(LONG)NativePages);
        return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwBackingPoolAllocateKernelLocked(
    PAGXW_ADAPTER Adapter, SIZE_T Size,
    MEMORY_CACHING_TYPE CacheType, BOOLEAN AllowCachedSpill,
    PAGXW_KERNEL_ALLOCATION Allocation)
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
    BOOLEAN elastic_mapped = FALSE;
    uint64_t physical_base = 0u;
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
        Adapter, (ULONG)native_pages, CacheType, AllowCachedSpill,
        &first_page, &cpu_address);
    if (NT_SUCCESS(status)) {
        physical_base = Adapter->BackingPoolHeader.data_base +
                        (uint64_t)first_page * NTASI_AGX_BO_UAT_PAGE_SIZE;
    } else if (CacheType == MmCached) {
        /* Cached requests may outgrow both carveout halves; see the GPU MEMORY
         * ARCHITECTURE note in AppleAgxWddm.h.  One implementation, shared with
         * the display shadow/fallback block path -- an earlier revision had a
         * second copy inlined here, and its failure path freed a record that
         * was already linked into BackingPoolElasticList, corrupting the list
         * (bugcheck 0x139 KERNEL_SECURITY_CHECK_FAILURE, P1=3). */
        status = AgxwBackingPoolElasticAllocateLocked(
            Adapter, native_pages, mdl, physical_pages, &cpu_address, NULL);
        if (!NT_SUCCESS(status))
            goto fail;
        elastic_mapped = TRUE;
    } else {
        goto fail;
    }

    if (!elastic_mapped) {
        MmInitializeMdl(mdl, cpu_address, (ULONG)Size);
        pfns = MmGetMdlPfnArray(mdl);
        windows_pages = Size / PAGE_SIZE;
        for (windows_page = 0u; windows_page < windows_pages;
             windows_page++) {
            uint64_t physical = physical_base + windows_page * PAGE_SIZE;

            pfns[windows_page] = (PFN_NUMBER)(physical >> PAGE_SHIFT);
        }
        mdl->MdlFlags |= MDL_PAGES_LOCKED | MDL_MAPPED_TO_SYSTEM_VA;
        mdl->MappedSystemVa = cpu_address;
        for (native_page = 0u; native_page < native_pages; native_page++) {
            physical_pages[native_page] =
                physical_base +
                (uint64_t)native_page * NTASI_AGX_BO_UAT_PAGE_SIZE;
        }
    }
    Allocation->Mdl = mdl;
    Allocation->CpuAddress = cpu_address;
    Allocation->PhysicalPages = physical_pages;
    Allocation->PageCount = native_pages;
    Allocation->Size = Size;
    Allocation->CacheType = CacheType;
    return STATUS_SUCCESS;

fail:
    /* An elastic block that was published is owned by the adapter list, so it
     * is released through the same path any other free takes -- never freed
     * here, which is what corrupted the list in an earlier revision. */
    if (elastic_mapped && cpu_address != NULL)
        (void)AgxwBackingPoolElasticReleaseLocked(
            Adapter, cpu_address, native_pages);
    if (physical_pages != NULL) {
        RtlZeroMemory(
            physical_pages, native_pages * sizeof(*physical_pages));
        ExFreePoolWithTag(
            physical_pages, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    }
    if (mdl != NULL) {
        RtlZeroMemory(mdl, mdl_size);
        ExFreePoolWithTag(mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    }
    return status;
}

/* Which carveout zone physically contains this CPU address, if any.
 *
 * The release path cannot ask AgxwBackingPoolCacheClass() with the
 * allocation's CacheType any more: a cached request that spilled into the
 * noncached half would be resolved to the wrong zone and its bitmap bits freed
 * at the wrong offsets.  Address containment is the only reliable answer, and
 * "in neither zone" is exactly the elastic case. */
static BOOLEAN AgxwBackingPoolZoneForAddress(
    PAGXW_ADAPTER Adapter, PVOID CpuAddress,
    ULONG *ZoneFirstPage, ULONG *ZonePageCount, PUCHAR *ZoneData)
{
    static const MEMORY_CACHING_TYPE classes[2] = { MmCached, MmNonCached };
    ULONG index;

    if (Adapter == NULL || CpuAddress == NULL || ZoneFirstPage == NULL ||
        ZonePageCount == NULL || ZoneData == NULL)
        return FALSE;
    for (index = 0u; index < ARRAYSIZE(classes); index++) {
        ULONG first = 0u;
        ULONG pages = 0u;
        PUCHAR data = NULL;

        if (!AgxwBackingPoolCacheClass(
                Adapter, classes[index], &first, &pages, &data) ||
            data == NULL)
            continue;
        if ((PUCHAR)CpuAddress >= data &&
            (PUCHAR)CpuAddress <
                data + (SIZE_T)pages * NTASI_AGX_BO_UAT_PAGE_SIZE) {
            *ZoneFirstPage = first;
            *ZonePageCount = pages;
            *ZoneData = data;
            return TRUE;
        }
    }
    return FALSE;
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
    /* Elastic allocations live in contiguous system memory, not the carveout,
     * so none of the zone geometry below applies to them.  They are recognised
     * by falling outside the cached zone; the raw base and length come from the
     * header in the block's own alignment prefix. */
    /* Resolve the owning zone by ADDRESS, not by CacheType: a cached request
     * may have been spilled into the noncached half, so its CacheType no
     * longer identifies where its pages live.  Only an allocation that is in
     * neither zone is elastic. */
    if (Allocation->CpuAddress != NULL &&
        !AgxwBackingPoolZoneForAddress(
            Adapter, Allocation->CpuAddress,
            &zone_first, &zone_pages, &zone_data)) {
        SIZE_T elastic_pages = Allocation->PageCount;
        PAGXW_ELASTIC_RECORD record = NULL;
        PLIST_ENTRY entry;

        for (entry = Adapter->BackingPoolElasticList.Flink;
             entry != &Adapter->BackingPoolElasticList;
             entry = entry->Flink) {
            PAGXW_ELASTIC_RECORD candidate =
                CONTAINING_RECORD(entry, AGXW_ELASTIC_RECORD, Link);

            if (candidate->CpuAddress == Allocation->CpuAddress) {
                record = candidate;
                break;
            }
        }
        if (record == NULL) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575836u, (ULONG_PTR)Adapter,
                (ULONG_PTR)Allocation, 4u);
        }
        RemoveEntryList(&record->Link);

        if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575836u, (ULONG_PTR)Adapter,
                (ULONG_PTR)Allocation, 3u);
        }
        /* Drop the system mapping BEFORE the chunks it points at are
         * returned; the mapping was created by MmMapLockedPagesSpecifyCache
         * over a hand-built PFN vector, so it must be torn down explicitly. */
        if (Allocation->Mdl != NULL && Allocation->CpuAddress != NULL)
            MmUnmapLockedPages(Allocation->CpuAddress, Allocation->Mdl);
        if (Allocation->PhysicalPages != NULL) {
            RtlZeroMemory(
                Allocation->PhysicalPages,
                elastic_pages * sizeof(*Allocation->PhysicalPages));
            ExFreePoolWithTag(
                Allocation->PhysicalPages,
                AGXW_BACKING_POOL_KERNEL_PA_TAG);
        }
        if (Allocation->Mdl != NULL) {
            SIZE_T elastic_mdl_size =
                AgxwBackingPoolKernelMdlSize(Allocation->Size);

            if (elastic_mdl_size != 0u)
                RtlZeroMemory(Allocation->Mdl, elastic_mdl_size);
            ExFreePoolWithTag(
                Allocation->Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        }
        RtlZeroMemory(Allocation, sizeof(*Allocation));
        {
            ULONG chunk;

            for (chunk = 0u; chunk < record->ChunkCount; chunk++)
                MmFreeContiguousMemorySpecifyCache(
                    record->Chunks[chunk], record->ChunkBytes, MmCached);
        }
        ExFreePoolWithTag(record, AGXW_BACKING_POOL_KERNEL_PA_TAG);
        (VOID)InterlockedAdd(
            &Adapter->BackingPoolElasticPages, -(LONG)elastic_pages);
        return;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Allocation->Mdl == NULL || Allocation->CpuAddress == NULL ||
        Allocation->PhysicalPages == NULL || Allocation->PageCount == 0u ||
        Allocation->PageCount > MAXULONG ||
        Allocation->Size !=
            Allocation->PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE ||
        !AgxwBackingPoolZoneForAddress(
            Adapter, Allocation->CpuAddress,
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
    RtlZeroMemory(
        Allocation->PhysicalPages,
        Allocation->PageCount * sizeof(*Allocation->PhysicalPages));
    ExFreePoolWithTag(
        Allocation->PhysicalPages, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    RtlZeroMemory(Allocation->Mdl, mdl_size);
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
        Adapter, Size, CacheType, TRUE, Allocation);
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

_Use_decl_annotations_
BOOLEAN AgxwGetAllocationBindingIdentityLocked(
    PAGXW_ADAPTER Adapter,
    HANDLE AllocationHandle,
    uintptr_t *AllocationCookie,
    uint64_t *AllocationGeneration,
    enum agxw_direct_cache_class *CacheClass)
{
    const AGXW_ALLOCATION *allocation;

    if (AllocationCookie != NULL)
        *AllocationCookie = (uintptr_t)0u;
    if (AllocationGeneration != NULL)
        *AllocationGeneration = 0u;
    if (CacheClass != NULL)
        *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
    if (Adapter == NULL || AllocationHandle == NULL ||
        AllocationCookie == NULL || AllocationGeneration == NULL ||
        CacheClass == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL || allocation->CreateGeneration == 0u)
        return FALSE;
    *AllocationCookie = (uintptr_t)allocation;
    *AllocationGeneration = allocation->CreateGeneration;
    *CacheClass = allocation->Plan.cached != 0u
                      ? AGXW_DIRECT_CACHE_WRITEBACK
                      : AGXW_DIRECT_CACHE_WRITECOMBINED;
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

/* Which reservation a slot names.  Slots below AGXW_SOURCE_ALIAS_SCRATCH_COUNT
 * are the two single-page windows; AGXW_SOURCE_ALIAS_BATCH_SLOT is the one
 * batched window.  Both are reserved by StartDevice and both are leased
 * through the same mask, so the exclusion invariant, the IRQL ceiling and the
 * unmap bugcheck below cover the batched window for free. */
static PVOID AgxwMemorySourceAliasWindow(
    const AGXW_ADAPTER *Adapter, ULONG Slot)
{
    if (Adapter == NULL)
        return NULL;
    if (Slot == AGXW_SOURCE_ALIAS_BATCH_SLOT)
        return Adapter->AllocationSourceAliasBatchScratch;
    if (Slot == AGXW_CDD_BATCH_DESTINATION_SLOT)
        return Adapter->AllocationCddDestinationBatchScratch;
    if (Slot < AGXW_SOURCE_ALIAS_SCRATCH_COUNT)
        return Adapter->AllocationSourceAliasScratch[Slot];
    return NULL;
}

static PVOID AgxwMemorySourceAliasMapLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    ULONG Slot)
{
    PVOID window = AgxwMemorySourceAliasWindow(Adapter, Slot);
    PVOID mapping;
    ULONG bit;

    if (Adapter == NULL || Alias == NULL || Alias->Mdl == NULL ||
        (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
        Slot > AGXW_CDD_BATCH_DESTINATION_SLOT ||
        KeGetCurrentIrql() > APC_LEVEL ||
        window == NULL)
        {
        if (Adapter != NULL && Alias != NULL && Alias->Mdl == NULL) {
            (VOID)InterlockedIncrement(&Adapter->AliasMapNullNoMdl);
        } else if (Adapter != NULL && Alias != NULL &&
                   Alias->Mdl != NULL &&
                   (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0) {
            /* v93: the ONE previously uncounted NULL branch, and it was the
             * live 0.1.601 failure: an alias whose MDL exists but was never
             * BOUND (MDL_PAGES_LOCKED is set only by
             * AgxwMemorySourceAliasBind).  All four causes now count. */
            (VOID)InterlockedIncrement(&Adapter->AliasMapNullUnbound);
        }
        return NULL;
    }
    bit = 1u << Slot;
    if ((Adapter->AllocationSourceAliasScratchMask & bit) != 0u) {
        (VOID)InterlockedIncrement(&Adapter->AliasMapNullSlotBusy);
        return NULL;
    }
    Adapter->AllocationSourceAliasScratchMask |= bit;
    mapping = MmMapLockedPagesWithReservedMapping(
        window,
        AGXW_ALLOCATION_ALIAS_MAPPING_TAG,
        Alias->Mdl, Alias->CacheType);
    if (mapping == NULL) {
        Adapter->AllocationSourceAliasScratchMask &= ~bit;
        (VOID)InterlockedIncrement(&Adapter->AliasMapNullMapFailed);
        (VOID)InterlockedExchange(
            &Adapter->AliasMapFailByteCount,
            (LONG)MmGetMdlByteCount(Alias->Mdl));
        (VOID)InterlockedExchange(
            &Adapter->AliasMapFailByteOffset,
            (LONG)MmGetMdlByteOffset(Alias->Mdl));
    }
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
        Mapping == NULL || Slot > AGXW_CDD_BATCH_DESTINATION_SLOT ||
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

/* ---------------------------------------------------------------------------
 * BATCHED source-alias mapping.
 *
 * A whole-surface fallback refresh used to take the single-page window above
 * once per native page: 1452 MmMapLockedPagesWithReservedMapping /
 * MmUnmapReservedMapping pairs for one 3024x1964 BGRA primary.  Every unmap
 * is a TLB shootdown that IPIs all ten processors, and the refresh runs on
 * every flip cache-hit, so a composing desktop kept the machine in a
 * permanent shootdown storm.  Measured live 2026-08-19, mid-boot:
 *
 *   cpu 4  ntoskrnl!KxFlushMultipleTb <- MiFlushTbList <- MiUnmapMdlCommon
 *          <- MmUnmapReservedMapping <- AppleAgxWddm.sys
 *   all other CPUs parked in ntoskrnl!HalProcessorIdle -- starved.
 *
 * A RUN of consecutive records is instead described by one scratch MDL whose
 * PFN array is the concatenation of the per-record alias PFN arrays, mapped
 * once into one adapter-lifetime reservation.  That is sound because the
 * per-record alias is nothing BUT durable source-PFN identity for pages VidMm
 * keeps resident (see AGXW_ALLOCATION_SOURCE_ALIAS and
 * AgxwMemorySourceAliasBind): the batch borrows the same PFNs under the same
 * MDL_PAGES_LOCKED contract and owns no page lifetime of its own.
 *
 * A SECOND scratch MDL describes the same run's backing pages, so the three
 * KeFlushIoBuffers the per-page path performed per page become three per run
 * over exactly the same physical pages.  No cache maintenance is dropped.
 *
 * This is NOT the persistent per-alias mapping reverted on 2026-08-18 (see the
 * historical note on AGXW_ALLOCATION_SOURCE_ALIAS): the batch mapping is taken
 * and released inside one copy, under the same lock, so nothing cached here
 * can outlive a rebind.
 * ------------------------------------------------------------------------ */
_Static_assert(
    sizeof(MDL) + (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES *
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES * sizeof(PFN_NUMBER) <
        0x8000u,
    "batch MDL must fit the signed CSHORT MDL.Size field");

typedef struct _AGXW_SOURCE_ALIAS_BATCH {
    PAGXW_ADAPTER Adapter;
    /* A run-sized alias, exactly the same kind of object a per-record alias
     * is: borrowed source PFNs and a cache type, no page ownership.  It is
     * passed to the SAME scratch map/unmap helpers, so the batched window
     * inherits their IRQL ceiling, slot exclusion and unmap bugcheck. */
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    AGXW_ALLOCATION_SOURCE_ALIAS BackingAlias;
    PMDL BackingMdl;
    PVOID Mapping;
    PVOID BackingMapping;
    PVOID BackingCpuAddress;
    SIZE_T PageCount;
} AGXW_SOURCE_ALIAS_BATCH;

static SIZE_T AgxwMemoryBatchMdlBytes(SIZE_T NativePages)
{
    SIZE_T bytes = sizeof(MDL) +
        NativePages * (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES *
            sizeof(PFN_NUMBER);

    return ALIGN_UP_BY(bytes, MEMORY_ALLOCATION_ALIGNMENT);
}

static VOID AgxwDisplaySeedWindowRelease(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->DisplaySeedSourceMdl == NULL)
        return;
    RtlZeroMemory(Adapter->DisplaySeedSourceMdl,
                  Adapter->DisplaySeedSourceMdlBytes);
    ExFreePoolWithTag(Adapter->DisplaySeedSourceMdl,
                      AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->DisplaySeedSourceMdl = NULL;
    Adapter->DisplaySeedSourceMdlBytes = 0u;
}

static VOID AgxwSubmitDirectFlushWindowRelease(PAGXW_ADAPTER Adapter)
{
    AgxwDisplaySeedWindowRelease(Adapter);
    AgxwSubmitScratchRelease(Adapter);
    if (Adapter != NULL && Adapter->SubmitDirectFlushSeenTable != NULL) {
        RtlZeroMemory(
            Adapter->SubmitDirectFlushSeenTable,
            (SIZE_T)Adapter->SubmitDirectFlushSeenCapacity *
                sizeof(*Adapter->SubmitDirectFlushSeenTable));
        ExFreePoolWithTag(
            Adapter->SubmitDirectFlushSeenTable,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->SubmitDirectFlushSeenTable = NULL;
        Adapter->SubmitDirectFlushSeenCapacity = 0u;
        Adapter->SubmitDirectFlushSeenEpoch = 0u;
    }
    if (Adapter == NULL || Adapter->SubmitDirectFlushMdl == NULL)
        return;
    RtlZeroMemory(
        Adapter->SubmitDirectFlushMdl, Adapter->SubmitDirectFlushMdlBytes);
    ExFreePoolWithTag(
        Adapter->SubmitDirectFlushMdl, AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->SubmitDirectFlushMdl = NULL;
    Adapter->SubmitDirectFlushMdlBytes = 0u;
    Adapter->SubmitDirectFlushPageCapacity = 0u;
}

/* One MDL big enough to describe AGXW_SOURCE_ALIAS_BATCH_PAGES native pages.
 * It owns no pages and no mapping: AgxwDirectFlushRunAdd stages borrowed PFNs
 * into it and AgxwDirectFlushRunPublishLocked maps, cleans and unmaps inside
 * one call, under the DeviceLock the read-set sync already holds. */
static BOOLEAN AgxwSubmitDirectFlushWindowProvision(PAGXW_ADAPTER Adapter)
{
    SIZE_T mdl_bytes;

    if (Adapter == NULL)
        return FALSE;
    mdl_bytes = AgxwMemoryBatchMdlBytes(AGXW_SOURCE_ALIAS_BATCH_PAGES);
    Adapter->SubmitDirectFlushMdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_bytes,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    if (Adapter->SubmitDirectFlushMdl == NULL)
        return FALSE;
    Adapter->SubmitDirectFlushMdlBytes = mdl_bytes;
    Adapter->SubmitDirectFlushPageCapacity = AGXW_SOURCE_ALIAS_BATCH_PAGES;
    {
        SIZE_T seen_bytes =
            (SIZE_T)AGXW_FINAL_SYNC_SEEN_CAPACITY *
                sizeof(*Adapter->SubmitDirectFlushSeenTable);

        /* This table now enforces physical-page deduplication. Counters are
         * still optional, but the set itself belongs to the submit path. */
        Adapter->SubmitDirectFlushSeenTable =
            (struct agxw_direct_page_seen_entry *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, seen_bytes,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        if (Adapter->SubmitDirectFlushSeenTable != NULL) {
            Adapter->SubmitDirectFlushSeenCapacity =
                AGXW_FINAL_SYNC_SEEN_CAPACITY;
        }
    }
    /* Seed source window. Sized for the seed window rather than the flush
     * capacity, because a seed maps source and destination at once and the
     * destination borrows the flush MDL above. Failure is not fatal: without
     * it seeding is refused and the old bounded gate behaviour stands. */
    {
        SIZE_T seed_bytes =
            AgxwMemoryBatchMdlBytes(AGXW_DISPLAY_SEED_WINDOW_PAGES);

        Adapter->DisplaySeedSourceMdl = (PMDL)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, seed_bytes,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->DisplaySeedSourceMdlBytes =
            Adapter->DisplaySeedSourceMdl != NULL ? seed_bytes : 0u;
    }
    AgxwSubmitScratchProvision(Adapter);
    return TRUE;
}

static VOID AgxwMemorySourceAliasBatchRelease(PAGXW_ADAPTER Adapter)
{
    SIZE_T mdl_bytes;

    if (Adapter == NULL)
        return;
    AgxwSubmitDirectFlushWindowRelease(Adapter);
    mdl_bytes = Adapter->AllocationSourceAliasBatchMdlBytes;
    if (Adapter->AllocationSourceAliasBatchScratch != NULL) {
        MmFreeMappingAddress(
            Adapter->AllocationSourceAliasBatchScratch,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        Adapter->AllocationSourceAliasBatchScratch = NULL;
    }
    if (Adapter->AllocationCddDestinationBatchScratch != NULL) {
        MmFreeMappingAddress(
            Adapter->AllocationCddDestinationBatchScratch,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        Adapter->AllocationCddDestinationBatchScratch = NULL;
    }
    if (Adapter->AllocationSourceAliasBatchMdl != NULL) {
        RtlZeroMemory(
            Adapter->AllocationSourceAliasBatchMdl, mdl_bytes);
        ExFreePoolWithTag(
            Adapter->AllocationSourceAliasBatchMdl,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->AllocationSourceAliasBatchMdl = NULL;
    }
    if (Adapter->AllocationSourceAliasBatchBackingMdl != NULL) {
        RtlZeroMemory(
            Adapter->AllocationSourceAliasBatchBackingMdl, mdl_bytes);
        ExFreePoolWithTag(
            Adapter->AllocationSourceAliasBatchBackingMdl,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->AllocationSourceAliasBatchBackingMdl = NULL;
    }
    Adapter->AllocationSourceAliasBatchMdlBytes = 0u;
    Adapter->AllocationSourceAliasBatchPageCapacity = 0u;
}

/* Attach the two scratch MDLs to the reservation StartDevice already took.
 *
 * The reservation itself is NOT taken here.  Reserving system PTEs is a
 * StartDevice-only privilege in this driver, matching the two single-page
 * windows, so AgxwAcquireBackingPool calls MmAllocateMappingAddress and then
 * this helper completes the object.
 *
 * Failure is never fatal.  A NULL batch window leaves the whole-surface copy
 * on the unchanged single-page path: slower, still correct. */
static BOOLEAN AgxwMemorySourceAliasBatchProvision(PAGXW_ADAPTER Adapter)
{
    SIZE_T mdl_bytes;

    if (Adapter == NULL ||
        Adapter->AllocationSourceAliasBatchScratch == NULL) {
        return FALSE;
    }
    mdl_bytes = AgxwMemoryBatchMdlBytes(AGXW_SOURCE_ALIAS_BATCH_PAGES);
    Adapter->AllocationSourceAliasBatchMdlBytes = mdl_bytes;
    Adapter->AllocationSourceAliasBatchMdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_bytes,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->AllocationSourceAliasBatchBackingMdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_bytes,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    if (Adapter->AllocationSourceAliasBatchMdl == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL) {
        AgxwMemorySourceAliasBatchRelease(Adapter);
        return FALSE;
    }
    Adapter->AllocationSourceAliasBatchPageCapacity =
        AGXW_SOURCE_ALIAS_BATCH_PAGES;
    /* Independent of the alias window: this one needs no reserved VA and no
     * scratch slot, so its failure must not fail the alias provisioning. */
    (VOID)AgxwSubmitDirectFlushWindowProvision(Adapter);
    return TRUE;
}

/* Map the longest run of records starting at StartIndex that can share one
 * mapping, and return its length in native pages.  0 means "no batch": the
 * caller must fall back to the single-page window for THAT page and try again
 * at the next one, so a single odd record costs one slow page, never the
 * whole surface.
 *
 * *Usable is cleared when the batch window itself is unavailable -- absent, or
 * refused by the mapping call.  That is a property of the adapter, not of one
 * record, so the caller must stop attempting batches for the rest of the copy:
 * without it every remaining page would pay a full run scan and two PFN-array
 * fills before falling back, which is slower than never having tried. */
static SIZE_T AgxwMemorySourceAliasBatchMapLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION_FALLBACK_RECORD Records,
    SIZE_T StartIndex, SIZE_T LimitIndex,
    AGXW_SOURCE_ALIAS_BATCH *Batch,
    BOOLEAN *Usable)
{
    MEMORY_CACHING_TYPE cache;
    MEMORY_CACHING_TYPE backing_cache;
    PPFN_NUMBER source_pfns;
    PPFN_NUMBER backing_pfns;
    SIZE_T capacity;
    SIZE_T run;
    SIZE_T index;

    if (Batch == NULL || Usable == NULL)
        return 0u;
    RtlZeroMemory(Batch, sizeof(*Batch));
    if (Adapter == NULL || Records == NULL ||
        KeGetCurrentIrql() > APC_LEVEL ||
        Adapter->AllocationSourceAliasBatchScratch == NULL ||
        Adapter->AllocationSourceAliasBatchMdl == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL ||
        Adapter->AllocationSourceAliasBatchPageCapacity == 0u) {
        *Usable = FALSE;
        return 0u;
    }
    if (StartIndex >= LimitIndex)
        return 0u;
    capacity = (SIZE_T)Adapter->AllocationSourceAliasBatchPageCapacity;
    /* Everything the single-page window implicitly relied on is made explicit
     * here, because a run is only admissible if every record in it agrees:
     * one cache type per mapping and one 16-KiB leaf per record at ByteOffset
     * 0. Backing CPU virtual addresses need NOT be contiguous: cached spill
     * and elastic blocks legitimately stitch an allocation from multiple
     * chunks. The backing PFNs are mapped into the second pre-reserved batch
     * window below, so virtual chunk boundaries cannot reject an otherwise
     * valid physical record run. */
    cache = Records[StartIndex].Alias.CacheType;
    backing_cache = Records[StartIndex].Backing.CacheType;
    run = 0u;
    for (index = StartIndex; index < LimitIndex && run < capacity; index++) {
        const AGXW_ALLOCATION_FALLBACK_RECORD *record = &Records[index];

        if (record->Alias.Mdl == NULL ||
            (record->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
            record->Alias.CacheType != cache ||
            MmGetMdlByteCount(record->Alias.Mdl) !=
                NTASI_AGX_BO_UAT_PAGE_SIZE ||
            MmGetMdlByteOffset(record->Alias.Mdl) != 0u ||
            record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.CacheType != backing_cache ||
            (record->Backing.Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
            MmGetMdlByteCount(record->Backing.Mdl) !=
                NTASI_AGX_BO_UAT_PAGE_SIZE ||
            MmGetMdlByteOffset(record->Backing.Mdl) != 0u)
            break;
        run++;
    }
    /* One page through a batch costs strictly more than one page through the
     * single-page window, so do not take the batch for it. */
    if (run < 2u)
        return 0u;
    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchMdl, NULL,
        run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE);
    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchBackingMdl, NULL,
        run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE);
    source_pfns = MmGetMdlPfnArray(Adapter->AllocationSourceAliasBatchMdl);
    backing_pfns =
        MmGetMdlPfnArray(Adapter->AllocationSourceAliasBatchBackingMdl);
    for (index = 0u; index < run; index++) {
        const AGXW_ALLOCATION_FALLBACK_RECORD *record =
            &Records[StartIndex + index];

        RtlCopyMemory(
            &source_pfns[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
            MmGetMdlPfnArray(record->Alias.Mdl),
            (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES *
                sizeof(PFN_NUMBER));
        RtlCopyMemory(
            &backing_pfns[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
            MmGetMdlPfnArray(record->Backing.Mdl),
            (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES *
                sizeof(PFN_NUMBER));
    }
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags |= MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags |=
        MDL_PAGES_LOCKED;
    Batch->Alias.Mdl = Adapter->AllocationSourceAliasBatchMdl;
    Batch->Alias.CacheType = cache;
    Batch->BackingAlias.Mdl =
        Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->BackingAlias.CacheType = backing_cache;
    Batch->Mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->Alias, AGXW_SOURCE_ALIAS_BATCH_SLOT);
    if (Batch->Mapping == NULL) {
        Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        (VOID)InterlockedIncrement(
            &Adapter->AllocationSourceAliasBatchMapFailures);
        RtlZeroMemory(Batch, sizeof(*Batch));
        *Usable = FALSE;
        return 0u;
    }
    Batch->BackingMapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->BackingAlias,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    if (Batch->BackingMapping == NULL) {
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &Batch->Alias, Batch->Mapping,
            AGXW_SOURCE_ALIAS_BATCH_SLOT);
        Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        (VOID)InterlockedIncrement(
            &Adapter->AllocationSourceAliasBatchMapFailures);
        RtlZeroMemory(Batch, sizeof(*Batch));
        *Usable = FALSE;
        return 0u;
    }
    Batch->Adapter = Adapter;
    Batch->BackingMdl = Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->BackingCpuAddress = Batch->BackingMapping;
    Batch->PageCount = run;
    (VOID)InterlockedIncrement(&Adapter->AllocationSourceAliasBatchMaps);
    (VOID)InterlockedExchangeAdd(
        &Adapter->AllocationSourceAliasBatchMappedPages, (LONG)run);
    if ((LONG)run > InterlockedCompareExchange(
                        &Adapter->AllocationSourceAliasBatchLargestRun, 0, 0))
        (VOID)InterlockedExchange(
            &Adapter->AllocationSourceAliasBatchLargestRun, (LONG)run);
    return run;
}

static VOID AgxwMemorySourceAliasBatchUnmapLocked(
    AGXW_SOURCE_ALIAS_BATCH *Batch)
{
    PAGXW_ADAPTER adapter;

    if (Batch == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575837u, 0u, 0u, 0u);
    adapter = Batch->Adapter;
    if (adapter == NULL || Batch->Alias.Mdl == NULL ||
        Batch->Mapping == NULL || Batch->BackingAlias.Mdl == NULL ||
        Batch->BackingMapping == NULL ||
        Batch->Alias.Mdl != adapter->AllocationSourceAliasBatchMdl)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575837u, (ULONG_PTR)adapter,
                     (ULONG_PTR)Batch->Mapping, Batch->PageCount);
    /* Same helper the single-page windows use: it owns the IRQL ceiling, the
     * slot-exclusion release and the paired-lease bugcheck. */
    AgxwMemorySourceAliasUnmapLocked(
        adapter, &Batch->BackingAlias, Batch->BackingMapping,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    AgxwMemorySourceAliasUnmapLocked(
        adapter, &Batch->Alias, Batch->Mapping,
        AGXW_SOURCE_ALIAS_BATCH_SLOT);
    Batch->Alias.Mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    if (Batch->BackingMdl != NULL)
        Batch->BackingMdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
}

/* Every allocation admits dense record and MDL metadata here.  Display,
 * shared and externally visible allocations also take one eager bitmap range.
 * Ordinary VM-private allocations leave each backing inactive and lease one
 * physical native page only when a fragmented REPLACE needs it.  Transaction
 * records are source-PFN metadata only; replacement retains the live
 * allocation record's physical identity.
 *
 * This matches Asahi's ownership boundary: gem::new_object admits the BO,
 * while mmu::bind_object obtains its SG table when the VM mapping is created.
 * WDDM has already supplied source PFNs, so only an unrepresentable 4-KiB
 * group needs extra driver-owned storage. */
static NTSTATUS AgxwMemoryFallbackRecordsProvision(
    PAGXW_ADAPTER Adapter, SIZE_T RecordCount,
    PAGXW_ALLOCATION Owner, BOOLEAN TransactionReserve,
    BOOLEAN EagerBacking,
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
        TransactionReserve == (Owner != NULL) ||
        (TransactionReserve && EagerBacking)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!TransactionReserve && EagerBacking &&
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
        block->PoolCacheType = Owner->Plan.shadow_cached
                                   ? MmCached : MmNonCached;
        RtlZeroMemory(block->BackingMdlStorage, backing_mdl_size);
        RtlZeroMemory(
            block->PhysicalPages,
            RecordCount * sizeof(*block->PhysicalPages));
        /* Shared, imported and display-capable allocations remain eager until
         * their backing ledger becomes per-VM. Keep those leases inside the
         * boot-reserved AGBP extent: cached requests may use the bounded head
         * of the noncached zone, while the four-donor tail stays unavailable
         * to spill. Runtime contiguous system allocation in this DDI caused
         * the measured 0x133 MM address-space-swap DPC timeout. */
        status = EagerBacking
                     ? AgxwBackingPoolLease(
                           Adapter, (ULONG)RecordCount,
                           block->PoolCacheType, TRUE,
                           &block->PoolFirstPage, &lease_cpu)
                     : STATUS_SUCCESS;
        if (!NT_SUCCESS(status))
            goto fail;
        if (EagerBacking) {
            if (block->PoolFirstPage >=
                Adapter->BackingPoolPartition.kmd_noncached_first_page) {
                block->PoolCacheType = MmNonCached;
            }
            block->PoolPageCount = (ULONG)RecordCount;
            block->PoolCpuAddress = lease_cpu;
            block->PoolLeaseActive = TRUE;
        }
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
        if (!TransactionReserve && EagerBacking) {
            PMDL backing_mdl =
                (PMDL)((PUCHAR)block->BackingMdlStorage +
                       index * mdl_stride);
            PPFN_NUMBER pfns;
            SIZE_T subpage;
            /* An elastic block's pages are scattered across chunks, so the
             * physical bases were filled by the allocator and must not be
             * recomputed from a carveout offset. */
            uint64_t physical =
                block->PoolFirstPage == AGXW_BACKING_POOL_PAGE_ELASTIC
                    ? block->PhysicalPages[index]
                    : Adapter->BackingPoolHeader.data_base +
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
                block->PoolFirstPage == AGXW_BACKING_POOL_PAGE_ELASTIC
                    ? block->ElasticCpuPages[index]
                    : (PUCHAR)lease_cpu +
                          index * NTASI_AGX_BO_UAT_PAGE_SIZE;
            record->Backing.PhysicalPages =
                &block->PhysicalPages[index];
            record->Backing.PageCount = 1u;
            record->Backing.Size = NTASI_AGX_BO_UAT_PAGE_SIZE;
            record->Backing.CacheType = block->PoolCacheType;
            record->BackingOwnership = AGXW_SHADOW_BACKING_LIVE;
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
            RtlZeroMemory(
                block->PhysicalPages,
                RecordCount * sizeof(*block->PhysicalPages));
            ExFreePoolWithTag(
                block->PhysicalPages,
                AGXW_ALLOCATION_SHADOW_POOL_TAG);
        }
        if (block->ElasticCpuPages != NULL) {
            RtlZeroMemory(
                block->ElasticCpuPages,
                RecordCount * sizeof(*block->ElasticCpuPages));
            ExFreePoolWithTag(
                block->ElasticCpuPages,
                AGXW_ALLOCATION_SHADOW_POOL_TAG);
        }
        if (block->BackingMdlStorage != NULL) {
            RtlZeroMemory(
                block->BackingMdlStorage, backing_mdl_size);
            ExFreePoolWithTag(
                block->BackingMdlStorage,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        }
        if (block->AliasMdlStorage != NULL) {
            RtlZeroMemory(
                block->AliasMdlStorage, alias_mdl_size);
            ExFreePoolWithTag(
                block->AliasMdlStorage,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        }
        RtlZeroMemory(block, block_size);
        ExFreePoolWithTag(block, RecordsTag);
    }
    return status;
}

static PAGXW_ALLOCATION_FALLBACK_BLOCK AgxwMemoryFallbackBlockForRecord(
    PAGXW_ALLOCATION_FALLBACK_RECORD Record, SIZE_T *IndexOut)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    SIZE_T index;

    if (Record == NULL || Record->TransactionReserve ||
        Record->Allocation == NULL ||
        Record->Allocation->FallbackRecords == NULL ||
        Record < Record->Allocation->FallbackRecords ||
        Record >= Record->Allocation->FallbackRecords +
                      Record->Allocation->ShadowPageCount) {
        return NULL;
    }
    index = (SIZE_T)(Record - Record->Allocation->FallbackRecords);
    block = CONTAINING_RECORD(
        Record->Allocation->FallbackRecords,
        AGXW_ALLOCATION_FALLBACK_BLOCK, Records);
    if (block->Magic != AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC ||
        block->RecordCount != Record->Allocation->ShadowPageCount ||
        block->BackingMdlStorage == NULL || block->PhysicalPages == NULL ||
        block->AliasMdlStride != AgxwMemoryLeafMdlStride()) {
        return NULL;
    }
    if (IndexOut != NULL)
        *IndexOut = index;
    return block;
}

/* DeviceLock is held.  This is the sole sparse physical-acquire point.  The
 * record remains transaction-private until commit changes PREPARED to LIVE,
 * so any later prepare failure can return this exact one-page lease. */
static NTSTATUS AgxwMemoryFallbackPrepareSparseBackingLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    PMDL mdl;
    PPFN_NUMBER pfns;
    PVOID cpu_address = NULL;
    uint64_t *physical_slot;
    uint64_t physical;
    ULONG first_page = 0u;
    SIZE_T index;
    SIZE_T subpage;
    NTSTATUS status;

    if (Adapter == NULL || Record == NULL || Record->State != 1u ||
        Record->Allocation == NULL ||
        Record->Allocation->Plan.sparse_shadow == 0u ||
        Record->BackingOwnership != AGXW_SHADOW_BACKING_INACTIVE ||
        Record->Backing.Mdl != NULL || Record->Backing.CpuAddress != NULL ||
        Record->Backing.PhysicalPages != NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    block = AgxwMemoryFallbackBlockForRecord(Record, &index);
    if (block == NULL || block->PoolLeaseActive ||
        block->ElasticCpuPages != NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    mdl = (PMDL)((PUCHAR)block->BackingMdlStorage +
                 index * block->AliasMdlStride);
    physical_slot = &block->PhysicalPages[index];
    if (*physical_slot != 0u)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(mdl, block->AliasMdlStride);
    status = AgxwBackingPoolLeaseLocked(
        Adapter, 1u, Record->Allocation->Plan.shadow_cached != 0u
                         ? MmCached : MmNonCached,
        TRUE, &first_page, &cpu_address);
    if (!NT_SUCCESS(status)) {
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        return status;
    }
    if (first_page >= Adapter->BackingPoolPageCount || cpu_address == NULL) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u,
            Record->Allocation->Plan.shadow_cached != 0u
                ? MmCached : MmNonCached);
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    physical = Adapter->BackingPoolHeader.data_base +
               (uint64_t)first_page * NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u,
            Record->Allocation->Plan.shadow_cached != 0u
                ? MmCached : MmNonCached);
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    *physical_slot = physical;
    MmInitializeMdl(mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        pfns[subpage] = (PFN_NUMBER)(
            (physical + subpage * PAGE_SIZE) >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    Record->Backing.Mdl = mdl;
    Record->Backing.CpuAddress = cpu_address;
    Record->Backing.PhysicalPages = physical_slot;
    Record->Backing.PageCount = 1u;
    Record->Backing.Size = NTASI_AGX_BO_UAT_PAGE_SIZE;
    Record->Backing.CacheType =
        first_page >= Adapter->BackingPoolPartition.kmd_noncached_first_page
            ? MmNonCached
            : MmCached;
    if (agxw_shadow_backing_transition(
            &Record->BackingOwnership,
            AGXW_SHADOW_BACKING_PREPARE) != AGXW_MEMORY_OK) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u, Record->Backing.CacheType);
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        RtlZeroMemory(&Record->Backing, sizeof(Record->Backing));
        return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

/* DeviceLock is held.  Abort releases PREPARED; shadow-to-direct and destroy
 * release LIVE.  Eager records never call this because their backing belongs
 * to the allocation-wide lease. */
static VOID AgxwMemoryFallbackReleaseSparseBackingLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    enum agxw_shadow_backing_event Event)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    PMDL mdl;
    uint64_t *physical_slot;
    uint64_t physical;
    ULONG first_page = 0u;
    ULONG zone_first = 0u;
    ULONG zone_pages = 0u;
    PUCHAR zone_data = NULL;
    SIZE_T index;
    BOOLEAN pool_backed;

    block = AgxwMemoryFallbackBlockForRecord(Record, &index);
    if (Adapter == NULL || block == NULL ||
        Record->Allocation->Plan.sparse_shadow == 0u ||
        Record->Backing.Mdl == NULL || Record->Backing.CpuAddress == NULL ||
        Record->Backing.PhysicalPages == NULL ||
        Record->Backing.PageCount != 1u ||
        Record->Backing.Size != NTASI_AGX_BO_UAT_PAGE_SIZE) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            Record != NULL ? Record->BackingOwnership : 0u, Event);
    }
    mdl = Record->Backing.Mdl;
    physical_slot = Record->Backing.PhysicalPages;
    physical = *physical_slot;
    pool_backed = AgxwBackingPoolZoneForAddress(
        Adapter, Record->Backing.CpuAddress,
        &zone_first, &zone_pages, &zone_data);
    if (physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        (!pool_backed && Record->Backing.CacheType != MmCached)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            (ULONG_PTR)physical, 1u);
    }
    if (pool_backed) {
        if (physical < Adapter->BackingPoolHeader.data_base ||
            (physical - Adapter->BackingPoolHeader.data_base) %
                    NTASI_AGX_BO_UAT_PAGE_SIZE != 0u ||
            (physical - Adapter->BackingPoolHeader.data_base) /
                    NTASI_AGX_BO_UAT_PAGE_SIZE > MAXULONG) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575838u, (ULONG_PTR)Record,
                (ULONG_PTR)physical, 2u);
        }
        first_page = (ULONG)(
            (physical - Adapter->BackingPoolHeader.data_base) /
            NTASI_AGX_BO_UAT_PAGE_SIZE);
        if (first_page >= Adapter->BackingPoolPageCount ||
            first_page < zone_first || first_page >= zone_first + zone_pages ||
            Record->Backing.CpuAddress !=
                zone_data + (SIZE_T)(first_page - zone_first) *
                                NTASI_AGX_BO_UAT_PAGE_SIZE) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575838u, (ULONG_PTR)Record,
                first_page, Adapter->BackingPoolPageCount);
        }
    }
    if (agxw_shadow_backing_transition(
            &Record->BackingOwnership, Event) != AGXW_MEMORY_OK) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            Record->BackingOwnership, Event);
    }
    if (pool_backed) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u, Record->Backing.CacheType);
    } else if (!AgxwBackingPoolElasticReleaseLocked(
                   Adapter, Record->Backing.CpuAddress, 1u)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            (ULONG_PTR)Record->Backing.CpuAddress, 3u);
    }
    *physical_slot = 0u;
    RtlZeroMemory(mdl, block->AliasMdlStride);
    RtlZeroMemory(&Record->Backing, sizeof(Record->Backing));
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
        UCHAR expected_ownership = block->PoolLeaseActive
                                       ? AGXW_SHADOW_BACKING_LIVE
                                       : AGXW_SHADOW_BACKING_INACTIVE;

        if (Records[index].BackingOwnership != expected_ownership) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575838u, (ULONG_PTR)&Records[index],
                Records[index].BackingOwnership, expected_ownership);
        }
        AgxwMemorySourceAliasRelease(&Records[index].Alias);
        RtlZeroMemory(&Records[index].Backing,
                      sizeof(Records[index].Backing));
    }
    if (block->PoolLeaseActive) {
        if (block->PoolFirstPage == AGXW_BACKING_POOL_PAGE_ELASTIC) {
            AgxwMemoryLock(block->Adapter);
            (void)AgxwBackingPoolElasticReleaseLocked(
                block->Adapter, block->PoolCpuAddress,
                block->PoolPageCount);
            AgxwMemoryUnlock(block->Adapter);
        } else {
            AgxwBackingPoolRelease(
                block->Adapter, block->PoolFirstPage, block->PoolPageCount,
                block->PoolCacheType);
        }
        block->PoolLeaseActive = FALSE;
    }
    if (block->PhysicalPages != NULL) {
        RtlZeroMemory(
            block->PhysicalPages,
            RecordCount * sizeof(*block->PhysicalPages));
        ExFreePoolWithTag(
            block->PhysicalPages,
            AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    if (block->ElasticCpuPages != NULL) {
        RtlZeroMemory(
            block->ElasticCpuPages,
            RecordCount * sizeof(*block->ElasticCpuPages));
        ExFreePoolWithTag(
            block->ElasticCpuPages,
            AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    if (block->BackingMdlStorage != NULL) {
        RtlZeroMemory(
            block->BackingMdlStorage,
            RecordCount * block->AliasMdlStride);
        ExFreePoolWithTag(
            block->BackingMdlStorage,
            AGXW_ALLOCATION_SHADOW_META_TAG);
    }
    if (block->AliasMdlStorage != NULL) {
        RtlZeroMemory(
            block->AliasMdlStorage,
            RecordCount * block->AliasMdlStride);
        ExFreePoolWithTag(
            block->AliasMdlStorage,
            AGXW_ALLOCATION_SHADOW_META_TAG);
    }
    RtlZeroMemory(block, block->AllocationSize);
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
/* Stage one source page into the adapter staging buffer.
 *
 * Kept for the page-table transaction path only, which needs the bytes held
 * somewhere it can still abandon: it stages, then decides whether to publish.
 * The per-submit shadow sync does NOT come through here, because for it the
 * staging round trip was a second full copy of every page for nothing. See
 * AgxwMemoryCopySourceIntoShadowLocked. */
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
    KeFlushIoBuffers(Alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    source_mapping = AgxwMemorySourceAliasMapLocked(Adapter, Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(
        Adapter->AllocationShadowStaging, source_mapping,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(Adapter, Alias, source_mapping, 0u);
    return STATUS_SUCCESS;
}

/* Copy one source page straight into its shadow backing.
 *
 * This used to route through Adapter->AllocationShadowStaging: source ->
 * staging, unmap, staging -> backing. That bounce copied every page TWICE and
 * bought nothing. The destination is backing->CpuAddress, a persistent kernel
 * mapping that is valid for the whole life of the allocation, so both ends can
 * be live at once and one copy does the job.
 *
 * Measured on a live desktop: 2,237 shadow pages per submit at 16 KiB each is
 * about 36 MB of real work and was 72 MB with the bounce. The single
 * adapter-wide staging buffer also serialised every shadow copy in the driver
 * against every other one, which this removes as a side effect.
 *
 * The cache discipline is unchanged and still ordered the same way. The source
 * pages are CPU-authored through VidMm mappings, and on Apple Silicon reading
 * those PFNs through a raw physical path can bypass dirty CPU lines and gather
 * stale DRAM (the measured first BG/EOT meta-shader page came back all zero),
 * so the alias is cleaned before the read and the native 16 KiB shadow MDL is
 * cleaned after the write. Nothing is published earlier than before: the
 * caller still marks the page only after this returns success. */
static NTSTATUS AgxwMemoryCopySourceIntoShadowLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_KERNEL_ALLOCATION Backing)
{
    PVOID source_mapping;

    if (Adapter == NULL || Alias == NULL || SourcePa == NULL ||
        Alias->Mdl == NULL || Backing == NULL ||
        Backing->CpuAddress == NULL || Backing->Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(Alias, SourcePa)) {
        return STATUS_INVALID_PARAMETER;
    }

    KeFlushIoBuffers(Alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(
        Backing->CpuAddress, source_mapping, NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, Alias, source_mapping, 0u);
    KeFlushIoBuffers(Backing->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyInBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    return STATUS_SUCCESS;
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
    if (AgxwAllocationOwnsCanonicalBacking(Allocation))
        return STATUS_SUCCESS;
    if (agxw_shadow_copy_epoch_is_duplicate(
            Adapter->AllocationShadowActiveCopyEpoch,
            record->LastCopyInSyncEpoch) != 0) {
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInCandidatePages);
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInSameSyncSkips);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyInSameSyncSkipBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
        return STATUS_SUCCESS;
    }
    if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInCandidatePages);
    }
    status = AgxwMemoryCopySourceIntoShadowLocked(
        Adapter, &record->Alias, page->source_pa,
        AgxwMemoryShadowBackingAt(Allocation, PageIndex));
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
        record->LastCopyInSyncEpoch =
            Adapter->AllocationShadowActiveCopyEpoch;
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInUniquePages);
    }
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
    BOOLEAN found[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES] = { FALSE };
    SIZE_T remaining = NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
    SIZE_T subpage;
    ULONG index;

    if (Adapter == NULL || Allocation == NULL || SourcePa == NULL ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL) {
        return FALSE;
    }
    /* One pass over the mapping ledger for all four subpages, not one pass
     * each.
     *
     * The subpages are the four 4-KiB PFNs of a single native 16-KiB page, so
     * they belong to the same allocation and therefore to the same candidate
     * mappings. Scanning the whole 4096-slot ledger once per subpage repeated
     * identical work four times, and the inner PFN walk with it: for a
     * 5808-page allocation that is roughly 12,000 comparisons plus 16,000 slot
     * iterations per page, and a full-surface copy-out is O(pages x allocation
     * pages) on top. Hoisting the ledger walk is exactly semantics-preserving
     * -- the same mappings are examined and the same PFNs compared, in the same
     * order -- it just stops repeating the search once per subpage.
     *
     * The early exit is on all four being found, so a page whose subpages live
     * in different mappings still resolves; only the redundant re-walking is
     * removed. */
    for (index = 0u;
         index < Adapter->ApertureMappingCapacity && remaining != 0u;
         index++) {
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
                                 mapping->NumberOfPages &&
             remaining != 0u;
             aperture_page++) {
            PFN_NUMBER have = Adapter->AperturePagePfns[aperture_page];

            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                if (found[subpage])
                    continue;
                if (have == (PFN_NUMBER)(SourcePa[subpage] >> PAGE_SHIFT)) {
                    found[subpage] = TRUE;
                    remaining--;
                    break;
                }
            }
        }
    }
    return remaining == 0u ? TRUE : FALSE;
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
            Allocation->Plan.shadow_cached != 0u, &prepared_backing);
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
            if (!record->TransactionReserve && record->Allocation != NULL &&
                record->Allocation->Plan.sparse_shadow != 0u &&
                record->BackingOwnership ==
                    AGXW_SHADOW_BACKING_PREPARED) {
                AgxwMemoryFallbackReleaseSparseBackingLocked(
                    adapter, record, AGXW_SHADOW_BACKING_ABORT);
            }
            AgxwMemorySourceAliasRelease(&record->Alias);
            RtlZeroMemory(&record->Page, sizeof(record->Page));
            RtlZeroMemory(&record->Lookup, sizeof(record->Lookup));
            record->LastCopyInSyncEpoch = 0u;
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
    /* Plain zero, not the secure variant.
     *
     * This runs at the end of every SUCCESSFUL commit, not only on abort, so
     * it is on the paging hot path: at 512 pages it is about 32 KiB per
     * UPDATE_PAGE_TABLE. RtlSecureZeroMemory lowers to a byte-at-a-time loop on
     * this target -- this driver measured it itself and documented the
     * disassembly in AgxwBackingPoolLeaseLocked -- so the secure variant costs
     * roughly an order of magnitude more for no benefit here.
     *
     * The secure variant exists to stop a compiler eliding a scrub before a
     * FREE. This buffer is adapter-owned scratch that is reused, never freed,
     * and every field is written before it is read again. The page-table
     * transaction next door already plain-zeroes the identical shape for the
     * identical reason. */
    RtlZeroMemory(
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
        /* A free allocation record can be reused after a failed transaction;
         * it must never inherit the same-submit authority of its old source. */
        record->LastCopyInSyncEpoch = 0u;
        if (record->TransactionReserve) {
            if (record->BackingOwnership !=
                AGXW_SHADOW_BACKING_INACTIVE) {
                return NULL;
            }
            record->Allocation = Allocation;
            record->PageIndex = PageIndex;
        } else if (record->Allocation != Allocation ||
                   record->PageIndex != PageIndex) {
            return NULL;
        } else if (record->BackingOwnership !=
                       (Allocation->Plan.sparse_shadow != 0u
                            ? AGXW_SHADOW_BACKING_INACTIVE
                            : AGXW_SHADOW_BACKING_LIVE)) {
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
    struct agxw_backing_pool_v1_partition partition;
    PHYSICAL_ADDRESS physical;
    PHYSICAL_ADDRESS observed;
    PVOID header_mapping = NULL;
    PUCHAR cached_mapping = NULL;
    PUCHAR noncached_mapping = NULL;
    PULONG bitmap = NULL;
    SIZE_T bitmap_bytes;
    SIZE_T cached_bytes = 0u;
    SIZE_T noncached_bytes = 0u;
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
        cached_bytes = (SIZE_T)
            Adapter->BackingPoolPartition.kmd_cached_size;
        noncached_bytes = (SIZE_T)
            Adapter->BackingPoolPartition.kmd_noncached_size;
        if (Adapter->BackingPoolMapping == NULL ||
            Adapter->BackingPoolData == NULL ||
            Adapter->BackingPoolNonCachedData == NULL ||
            Adapter->BackingPoolMappingLength !=
                (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE ||
            Adapter->BackingPoolCachedDataLength != cached_bytes ||
            Adapter->BackingPoolNonCachedDataLength != noncached_bytes ||
            Adapter->BackingPoolHeader.reservation_base != Range->start ||
            Adapter->BackingPoolHeader.reservation_size != Range->length ||
            Adapter->BackingPoolPartition.vidmm_local_size !=
                AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE ||
            Adapter->AllocationFallbackRecords == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        result = agxw_backing_pool_v1_validate(
            Adapter->BackingPoolMapping,
            (size_t)AGXW_BACKING_POOL_V1_HEADER_SIZE,
            Range->start, Range->length, &header);
        if (result != AGXW_BACKING_POOL_OK ||
            agxw_backing_pool_v1_partition_local(
                &header, AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE,
                AGXW_BACKING_POOL_DONOR_RESERVE_PAGES,
                &partition) != AGXW_BACKING_POOL_OK ||
            RtlCompareMemory(
                &partition, &Adapter->BackingPoolPartition,
                sizeof(partition)) != sizeof(partition)) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        return STATUS_SUCCESS;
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
    result = agxw_backing_pool_v1_partition_local(
        &header, AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE,
        AGXW_BACKING_POOL_DONOR_RESERVE_PAGES, &partition);
    if (result != AGXW_BACKING_POOL_OK ||
        partition.kmd_cached_size > (uint64_t)MAXSIZE_T ||
        partition.kmd_noncached_size > (uint64_t)MAXSIZE_T) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    cached_bytes = (SIZE_T)partition.kmd_cached_size;
    noncached_bytes = (SIZE_T)partition.kmd_noncached_size;
    observed = MmGetPhysicalAddress(header_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart != Range->start) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    /* The cache classes are disjoint physical ranges, so no PFN has the
     * architecturally forbidden cached/noncached CPU alias pair. */
    physical.QuadPart = (LONGLONG)partition.kmd_cached_base;
    cached_mapping = (PUCHAR)MmMapIoSpaceEx(
        physical, cached_bytes, PAGE_READWRITE);
    physical.QuadPart = (LONGLONG)partition.kmd_noncached_base;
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
        (uint64_t)observed.QuadPart != partition.kmd_cached_base) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(
        cached_mapping + cached_bytes - PAGE_SIZE);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            partition.kmd_cached_base + cached_bytes - PAGE_SIZE) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(noncached_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            partition.kmd_noncached_base) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(
        noncached_mapping + noncached_bytes - PAGE_SIZE);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            partition.kmd_noncached_base + noncached_bytes - PAGE_SIZE) {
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
    Adapter->BackingPoolPartition = partition;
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
    /* AGXW_SOURCE_ALIAS_SCRATCH_COUNT single-page windows, then TWO batched
     * windows of AGXW_SOURCE_ALIAS_BATCH_PAGES.  The first serves fallback
     * alias/backing refreshes; a direct aperture copy needs source and
     * destination mapped simultaneously and therefore owns the second.
     * StartDevice is the only place
     * in this driver allowed to reserve system PTEs, so all of them are taken
     * here, from this one call site. */
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT + 2u;
         scratch_index++) {
        /* Reserve the payload PLUS a Windows page.
         *
         * MmMapLockedPagesWithReservedMapping needs room for the MDL's
         * ByteOffset as well as its ByteCount, so a reservation of exactly
         * NTASI_AGX_BO_UAT_PAGE_SIZE fails for any alias MDL that does not
         * start on a UAT-page boundary -- it returns NULL, and the CDD
         * fallback row copy turns that into STATUS_INSUFFICIENT_RESOURCES.
         *
         * Measured 2026-08-18 (0.1.546, contract v71): routing the CDD source
         * through the alias copy gave CDD_PRESENT executed=27/accepted=53
         * failures=26 status=0xC000009A while ALIAS_MAP_NULL no_mdl=0
         * slot_busy=0 and CDD_FB_ROW_REFUSE bad_param=0 bad_address=0 -- every
         * other refusal path proved clean, leaving only the reserved mapping
         * itself. The aliases were present and the slots free; the window was
         * simply too small.  The batched window carries the same slack for the
         * same reason. */
        BOOLEAN batch_window =
            scratch_index >= AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
        SIZE_T window_pages =
            batch_window ? (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES : 1u;
        PVOID reservation = MmAllocateMappingAddress(
            window_pages * NTASI_AGX_BO_UAT_PAGE_SIZE + PAGE_SIZE,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);

        if (scratch_index == AGXW_SOURCE_ALIAS_SCRATCH_COUNT) {
            /* The batched window is a throughput optimisation, not a
             * correctness requirement: without it the whole-surface fallback
             * copy simply keeps using the single-page windows.  Never fail
             * StartDevice over it.
             *
             * The ready-check above already makes a second acquire idempotent,
             * so this release is belt-and-braces: it guarantees the assignment
             * below can never orphan an earlier reservation. */
            AgxwMemorySourceAliasBatchRelease(Adapter);
            Adapter->AllocationSourceAliasBatchScratch = reservation;
            if (!AgxwMemorySourceAliasBatchProvision(Adapter))
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationSourceAliasBatchProvisionFailures);
            continue;
        }
        if (scratch_index ==
                AGXW_SOURCE_ALIAS_SCRATCH_COUNT + 1u) {
            Adapter->AllocationCddDestinationBatchScratch = reservation;
            /* Unlike the original fallback batch, this window has no safe
             * page-at-a-time substitute on a fullscreen path.  A missing
             * reservation makes that frame fail/drop; it must not regress
             * into thousands of runtime mappings. */
            continue;
        }
        Adapter->AllocationSourceAliasScratch[scratch_index] = reservation;
        if (reservation == NULL) {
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
    AgxwMemorySourceAliasBatchRelease(Adapter);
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
    RtlZeroMemory(&Adapter->BackingPoolPartition,
                  sizeof(Adapter->BackingPoolPartition));
    Adapter->BackingPoolMapping = NULL;
    Adapter->BackingPoolData = NULL;
    Adapter->BackingPoolNonCachedData = NULL;
    Adapter->BackingPoolMappingLength = 0u;
    Adapter->BackingPoolCachedDataLength = 0u;
    Adapter->BackingPoolNonCachedDataLength = 0u;
fail:
    if (bitmap != NULL) {
        RtlZeroMemory(bitmap, bitmap_bytes);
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
    AgxwMemorySourceAliasBatchRelease(Adapter);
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
    if (Adapter->DiagScanoutFullPages != NULL) {
        PVOID pages = Adapter->DiagScanoutFullPages;

        Adapter->DiagScanoutFullPages = NULL;
        (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCount, 0);
        (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCapacity, 0);
        ExFreePoolWithTag(pages, AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
    }
    bitmap_bytes =
        ((SIZE_T)Adapter->BackingPoolPageCount + 31u) / 32u *
        sizeof(ULONG);
    RtlZeroMemory(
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
    RtlZeroMemory(
        &Adapter->BackingPoolHeader,
        sizeof(Adapter->BackingPoolHeader));
    RtlZeroMemory(
        &Adapter->BackingPoolPartition,
        sizeof(Adapter->BackingPoolPartition));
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
        NULL, TRUE, FALSE,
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
        RtlZeroMemory(
            Adapter->AllocationLeafTransactionStorage,
            Adapter->AllocationLeafTransactionStorageSize);
        ExFreePoolWithTag(
            Adapter->AllocationLeafTransactionStorage,
            AGXW_ALLOCATION_FALLBACK_TAG);
    }
    if (Adapter->AllocationLeafTransactionStaging != NULL) {
        RtlZeroMemory(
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
        if (!plan->PreparedRecord->TransactionReserve &&
            allocation->Plan.sparse_shadow != 0u) {
            status = AgxwMemoryFallbackPrepareSparseBackingLocked(
                Adapter, plan->PreparedRecord);
            if (!NT_SUCCESS(status))
                goto fail;
        }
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
        if (AgxwAllocationOwnsCanonicalBacking(allocation)) {
            PAGXW_KERNEL_ALLOCATION canonical =
                plan->WasBound ? &plan->OldRecord->Backing
                               : &plan->PreparedRecord->Backing;

            if (canonical->CpuAddress == NULL || canonical->Mdl == NULL) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto fail;
            }
            KeFlushIoBuffers(canonical->Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            RtlCopyMemory(
                Adapter->AllocationShadowStaging,
                canonical->CpuAddress,
                NTASI_AGX_BO_UAT_PAGE_SIZE);
        } else {
            status = AgxwMemoryGatherSourcePageLocked(
                Adapter, &plan->PreparedRecord->Alias, source_pa);
            if (!NT_SUCCESS(status))
                goto fail;
        }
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

_Use_decl_annotations_
VOID AgxwAllocationLeafTransactionRangeDisposition(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    const struct agxw_dxgk_pte *SourceGroups,
    uint32_t GroupCount,
    uint64_t PhysicalBase,
    uint64_t PhysicalSize,
    uint32_t *DirectNativePages,
    uint32_t *UnexpectedShadowPages,
    uint32_t *MixedNativePages)
{
    uint64_t physical_end = 0u;
    uint32_t direct = 0u;
    uint32_t unexpected = 0u;
    uint32_t mixed = 0u;
    uint32_t index;

    if (DirectNativePages != NULL)
        *DirectNativePages = 0u;
    if (UnexpectedShadowPages != NULL)
        *UnexpectedShadowPages = 0u;
    if (MixedNativePages != NULL)
        *MixedNativePages = 0u;
    if (Transaction == NULL || SourceGroups == NULL ||
        DirectNativePages == NULL || UnexpectedShadowPages == NULL ||
        MixedNativePages == NULL || GroupCount == 0u ||
        Transaction->PageCount != GroupCount || PhysicalSize == 0u ||
        PhysicalBase > UINT64_MAX - PhysicalSize)
        return;
    physical_end = PhysicalBase + PhysicalSize;
    for (index = 0u; index < GroupCount; index++) {
        const struct agxw_dxgk_pte *source =
            &SourceGroups[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        uint32_t local_subpages = 0u;
        uint32_t subpage;

        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            if (source[subpage].valid && source[subpage].segment == 0u &&
                source[subpage].page_address >= PhysicalBase &&
                source[subpage].page_address < physical_end &&
                PAGE_SIZE <= physical_end - source[subpage].page_address)
                local_subpages++;
        }
        if (local_subpages == 0u)
            continue;
        if (local_subpages != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
            mixed++;
            continue;
        }
        if (Transaction->Page[index].Action ==
                AGXW_LEAF_TRANSACTION_DIRECT &&
            Transaction->Page[index].Valid) {
            direct++;
        } else {
            unexpected++;
        }
    }
    *DirectNativePages = direct;
    *UnexpectedShadowPages = unexpected;
    *MixedNativePages = mixed;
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
    Record->LastCopyInSyncEpoch = 0u;
    (VOID)InterlockedExchange(&Record->DisplayReferenceCount, 0);
    if (!Record->TransactionReserve && Record->Allocation != NULL &&
        Record->Allocation->Plan.sparse_shadow != 0u) {
        AgxwMemoryFallbackReleaseSparseBackingLocked(
            Adapter, Record, AGXW_SHADOW_BACKING_RELEASE);
    }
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
            if (publish_record->Allocation->Plan.sparse_shadow != 0u &&
                agxw_shadow_backing_transition(
                    &publish_record->BackingOwnership,
                    AGXW_SHADOW_BACKING_COMMIT) != AGXW_MEMORY_OK) {
                KeBugCheckEx(
                    DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x41575838u, (ULONG_PTR)publish_record,
                    publish_record->BackingOwnership,
                    AGXW_SHADOW_BACKING_COMMIT);
            }
        }
        publish_record->State = 2u;
        publish_record->LastCopyInSyncEpoch =
            adapter->AllocationShadowActiveCopyEpoch;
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
        if (adapter->AllocationShadowActiveCopyEpoch != 0u) {
            (VOID)InterlockedIncrement64(
                &adapter->AllocationShadowCopyInCandidatePages);
            (VOID)InterlockedIncrement64(
                &adapter->AllocationShadowCopyInUniquePages);
        }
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

/* Resolve a physical page to its owning shadow allocation WITHOUT copying.
 *
 * The per-submit read set walks pages in VA order, which is also allocation
 * page order, so the caller can use this to group consecutive pages of one
 * allocation into a single batched copy instead of paying a map and a
 * TLB-shootdown unmap for each of them. STATUS_NOT_FOUND still means "this is
 * a direct leaf", exactly as the copying path reports it. */
NTSTATUS AgxwLookupAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    return AgxwLookupAllocationShadowPhysicalCachedLocked(
        Adapter, PhysicalAddress, NULL, NULL, NULL,
        AllocationOut, PageIndexOut);
}

static NTSTATUS AgxwSubmissionShadowOwnerValidateLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    const struct agxw_submit_owner_resolution *Owner,
    PAGXW_ALLOCATION *AllocationOut, SIZE_T *PageIndexOut)
{
    PAGXW_ALLOCATION allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    uint64_t physical;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || PhysicalAddress == 0u || Owner == NULL ||
        AllocationOut == NULL || PageIndexOut == NULL ||
        Owner->kind != AGXW_SUBMIT_OWNER_SHADOW ||
        Owner->allocation_identity == 0u || Owner->generation == 0u)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    allocation = (PAGXW_ALLOCATION)Owner->allocation_identity;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        Owner->page_index >= allocation->ShadowPageCount)
        return STATUS_RETRY;
    record = AgxwMemoryFallbackAtLocked(allocation, Owner->page_index);
    if (record == NULL || record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != Owner->page_index ||
        record->Lookup.PhysicalAddress != physical ||
        record->Lookup.Generation != Owner->generation)
        return STATUS_RETRY;
    if (record->State != 2u || record->Allocation != allocation ||
        record->PageIndex != Owner->page_index ||
        record->Backing.PhysicalPages == NULL ||
        record->Backing.PhysicalPages[0] != physical ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    *AllocationOut = allocation;
    *PageIndexOut = Owner->page_index;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwLookupAllocationShadowPhysicalCachedLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    struct agxw_submit_resolution_cache *ResolutionCache,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    struct agxw_submit_owner_resolution owner;
    PAGXW_ALLOCATION allocation = NULL;
    SIZE_T page_index = 0u;
    uint64_t physical;
    NTSTATUS status;
    int cache_result;
    enum agxw_submit_owner_cache_action cache_action;
    enum agxw_submit_owner_shadow_validation shadow_validation;
    BOOLEAN owner_publication_allowed = TRUE;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || PhysicalAddress == 0u ||
        AllocationOut == NULL || PageIndexOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    RtlZeroMemory(&owner, sizeof(owner));
    if (ResolutionCache != NULL && ResolutionCache->storage != NULL) {
        if (Resolution == NULL || Token == NULL ||
            Resolution->walk_status != NTASI_AGX_UAT_OK ||
            Resolution->physical != physical)
            return STATUS_INVALID_PARAMETER;
        cache_result = agxw_submit_resolution_lookup_owner(
            ResolutionCache, Resolution, Token, &owner);
        shadow_validation = AGXW_SUBMIT_OWNER_SHADOW_NOT_APPLICABLE;
        status = STATUS_SUCCESS;
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT &&
            owner.kind == AGXW_SUBMIT_OWNER_SHADOW) {
            status = AgxwSubmissionShadowOwnerValidateLocked(
                Adapter, physical, &owner, AllocationOut, PageIndexOut);
            shadow_validation = NT_SUCCESS(status)
                                    ? AGXW_SUBMIT_OWNER_SHADOW_VALID
                                    : status == STATUS_RETRY
                                          ? AGXW_SUBMIT_OWNER_SHADOW_STALE
                                          : AGXW_SUBMIT_OWNER_SHADOW_INVALID;
        }
        cache_action = agxw_submit_owner_cache_resolve_action(
            cache_result, &owner,
            Adapter->AllocationShadowLookupGeneration,
            shadow_validation);
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_DIRECT)
            return STATUS_NOT_FOUND;
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_SHADOW)
            return STATUS_SUCCESS;
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_RETRY)
            return STATUS_RETRY;
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_ERROR) {
            return cache_result == AGXW_SUBMIT_RESOLUTION_HIT &&
                           owner.kind == AGXW_SUBMIT_OWNER_SHADOW
                       ? status
                       : STATUS_INVALID_DEVICE_STATE;
        }
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT) {
            /* Only a generation-qualified proof that became stale is
             * demoted to the exact registry. Contradictions and malformed
             * cache results were handled above and remain fail-closed. */
            ResolutionCache->owner_stale++;
            owner_publication_allowed = FALSE;
            cache_result = AGXW_SUBMIT_RESOLUTION_MISS;
        }
    }
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, physical, &allocation, &page_index);
    if (status == STATUS_NOT_FOUND) {
        if (owner_publication_allowed && ResolutionCache != NULL &&
            ResolutionCache->storage != NULL) {
            owner.generation = Adapter->AllocationShadowLookupGeneration;
            owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
            cache_result = agxw_submit_resolution_publish_owner(
                ResolutionCache, Resolution, Token, &owner);
            if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
                return STATUS_RETRY;
            if (cache_result != AGXW_SUBMIT_RESOLUTION_HIT &&
                cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
                return STATUS_INVALID_DEVICE_STATE;
        }
        return STATUS_NOT_FOUND;
    }
    if (!NT_SUCCESS(status))
        return status;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        /* AgxwFindAllocationShadowPhysicalLocked already validated the live
         * shadow binding. Only capture the generation-qualified identity
         * needed by a later cache hit; the consumer retains its unchanged
         * full record validation. */
        if (record == NULL || record->Lookup.Allocation != allocation ||
            record->Lookup.PageIndex != page_index ||
            record->Lookup.PhysicalAddress != physical ||
            record->Lookup.Generation == 0u)
            return STATUS_INVALID_DEVICE_STATE;
        owner.allocation_identity = (uintptr_t)allocation;
        owner.page_index = page_index;
        owner.generation = record->Lookup.Generation;
        owner.kind = AGXW_SUBMIT_OWNER_SHADOW;
    }
    *AllocationOut = allocation;
    *PageIndexOut = page_index;
    if (owner_publication_allowed && ResolutionCache != NULL &&
        ResolutionCache->storage != NULL) {
        cache_result = agxw_submit_resolution_publish_owner(
            ResolutionCache, Resolution, Token, &owner);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
            return STATUS_RETRY;
        if (cache_result != AGXW_SUBMIT_RESOLUTION_HIT &&
            cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

/* Does this page need a source->shadow copy right now?
 *
 * Split out of the per-page sync so a caller can group consecutive pages that
 * all need one and copy them through a single mapping. The predicate is
 * exactly the set of early-outs the per-page path already had, in the same
 * order, so a page this declines is a page that path would have declined. */
static BOOLEAN AgxwAllocationShadowPageNeedsGpuCopyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation, SIZE_T PageIndex,
    BOOLEAN AccountSameSyncSkip)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record =
        AgxwMemoryFallbackAtLocked(Allocation, PageIndex);
    PAGXW_KERNEL_ALLOCATION backing;

    if (Adapter == NULL || record == NULL || record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return FALSE;
    if (record->Page.gpu_dirty != 0u)
        return FALSE;
    if (AgxwAllocationOwnsCanonicalBacking(Allocation))
        return FALSE;
    if (!AgxwMemorySourceAliasMatches(&record->Alias, record->Page.source_pa))
        return FALSE;
    backing = AgxwMemoryShadowBackingAt(Allocation, PageIndex);
    if (backing == NULL || backing->CpuAddress == NULL ||
        backing->Mdl == NULL) {
        return FALSE;
    }
    if (agxw_shadow_copy_epoch_is_duplicate(
            Adapter->AllocationShadowActiveCopyEpoch,
            record->LastCopyInSyncEpoch) != 0) {
        if (AccountSameSyncSkip) {
            (VOID)InterlockedIncrement64(
                &Adapter->AllocationShadowCopyInCandidatePages);
            (VOID)InterlockedIncrement64(
                &Adapter->AllocationShadowCopyInSameSyncSkips);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInSameSyncSkipBytes,
                (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
        }
        return FALSE;
    }
    return TRUE;
}

/* Copy a run of consecutive shadow pages through ONE mapping.
 *
 * The per-page path costs a map and an unmap for every 16 KiB, and
 * MmUnmapReservedMapping is a multi-CPU TLB shootdown: measured live, one CPU
 * sat in KxFlushMultipleTb <- MiFlushTbList <- MmUnmapReservedMapping while
 * every other processor idled, starved by the shootdown traffic. The declared
 * read set syncs about 2,237 shadow pages per submit, so that was 2,237
 * shootdowns per submit.
 *
 * The batched window already existed and the shadow WRITEBACK path already
 * used it; only this read direction was still per page. A 512-page batch turns
 * those 2,237 pairs into about five.
 *
 * Pages that do not need a copy break the run rather than being copied
 * needlessly, and a run the batch declines falls back to the per-page path, so
 * no page is ever skipped. Cache ordering is unchanged: clean the source
 * aliases before the read, clean the native shadow after the write. */
NTSTATUS AgxwSyncAllocationShadowRunForGpuLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T FirstPage, SIZE_T PageCount)
{
    SIZE_T limit;
    SIZE_T index;

    if (Adapter == NULL || Allocation == NULL || PageCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (FirstPage >= Allocation->ShadowPageCount ||
        PageCount > Allocation->ShadowPageCount - FirstPage)
        return STATUS_INVALID_PARAMETER;
    limit = FirstPage + PageCount;

    for (index = FirstPage; index < limit;) {
        AGXW_SOURCE_ALIAS_BATCH batch;
        BOOLEAN usable = TRUE;
        SIZE_T run_end;
        SIZE_T run;
        SIZE_T byte_count;

        if (!AgxwAllocationShadowPageNeedsGpuCopyLocked(
                Adapter, Allocation, index, TRUE)) {
            index++;
            continue;
        }
        run_end = index + 1u;
        while (run_end < limit &&
               AgxwAllocationShadowPageNeedsGpuCopyLocked(
                   Adapter, Allocation, run_end, FALSE))
            run_end++;
        if (run_end - index < 2u) {
            NTSTATUS status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, Allocation, index);

            if (!NT_SUCCESS(status))
                return status;
            index = run_end;
            continue;
        }
        run = AgxwMemorySourceAliasBatchMapLocked(
            Adapter, Allocation->FallbackRecords, index, run_end,
            &batch, &usable);
        if (run < 2u) {
            NTSTATUS status;

            if (run != 0u)
                AgxwMemorySourceAliasBatchUnmapLocked(&batch);
            /* The batch refused this page's shape; the single-page window
             * still handles it. */
            status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, Allocation, index);
            if (!NT_SUCCESS(status))
                return status;
            index++;
            continue;
        }
        byte_count = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
        if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInCandidatePages,
                (LONG64)run);
        }
        KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(batch.BackingMapping, batch.Mapping, byte_count);
        KeMemoryBarrier();
        KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasBatchUnmapLocked(&batch);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyInBytes, (LONG64)byte_count);
        if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
            SIZE_T copied_page;

            for (copied_page = index;
                 copied_page < index + run; copied_page++) {
                Allocation->FallbackRecords[copied_page]
                    .LastCopyInSyncEpoch =
                        Adapter->AllocationShadowActiveCopyEpoch;
            }
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInUniquePages,
                (LONG64)run);
        }
        index += run;
    }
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
    /* A SCANOUT_DONOR's allocation-owned noncached backing is its canonical
     * storage: Honeykrisp renders there and DCP scans those exact pages.  The
     * VidMm PFNs retained alongside it exist for residency/accounting only.
     *
     * Copying those PFNs into the backing before every fragment write erased
     * the previous composed desktop with stale zeroes.  DWM commonly redraws
     * only dirty tiles, so the following GPU terminal contained just a taskbar
     * strip or an icon and the next flip immediately returned to black.  Live
     * v97 evidence made the transition unambiguous: 10,308/20,300 donor pages
     * were nonzero at successful completion, while the same DCP surface later
     * scanned 0/1450.  Never import a second, non-authoritative storage domain
     * into a donor. */
    if (AgxwAllocationOwnsCanonicalBacking(allocation))
        return STATUS_SUCCESS;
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

/* Batched cache maintenance for direct pages.
 *
 * AgxwFlushDirectPhysicalForDeviceLocked above is correct and stays as the
 * exact fallback, but it costs one MmMapLockedPagesSpecifyCache and one
 * MmUnmapLockedPages per 16 KiB page -- a system-PTE allocation and a TLB
 * teardown each.  The declared read set is the whole live BO table, so an
 * ordinary idle-desktop submit ran that about 9,000 times (measured 0.1.710:
 * 12,080 native pages walked per submit, 9.0 ms of a 14.75 ms submit).
 *
 * An MDL names pages by PFN, not by physical range, so a run does NOT have to
 * be physically contiguous to share one mapping.  Stage the PFNs directly into
 * the pre-allocated window and clean the whole run in one KeFlushIoBuffers.
 * The pages cleaned and the direction of the clean are unchanged; only the
 * number of transient mappings falls.
 *
 * Deferring a page's clean to the end of the run is safe because no GPU work
 * can start until the whole read-set sync returns: the caller holds DeviceLock
 * across it and the firmware is not kicked until long after.  Shadow pages are
 * disjoint from direct pages by construction -- a page is direct exactly when
 * the shadow lookup misses -- so a deferred clean can never race a shadow copy
 * of the same page. */
VOID AgxwDirectFlushRunBegin(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    BOOLEAN DeviceWritesMemory)
{
    AgxwDirectFlushRunBeginAccounted(
        Adapter, Run, DeviceWritesMemory,
        AgxwDirectFlushAccountingReadSet);
}

VOID AgxwDirectFlushRunBeginAccounted(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    BOOLEAN DeviceWritesMemory, AGXW_DIRECT_FLUSH_ACCOUNTING Accounting)
{
    ULONG epoch = 0u;

    if (Run == NULL)
        return;
    Run->PageCount = 0u;
    Run->SeenEpoch = 0u;
    Run->CandidatePages = 0u;
    Run->UniquePages = 0u;
    Run->DuplicatePages = 0u;
    Run->OverflowPages = 0u;
    Run->WriteCombinedPages = 0u;
    Run->DeviceWritesMemory = DeviceWritesMemory;
    Run->CensusEnabled =
        Adapter != NULL &&
        Accounting == AgxwDirectFlushAccountingReadSet &&
        AgxwDiagnosticsCountersEnabled(Adapter);
    Run->CensusPublished = FALSE;
    Run->HostWritesReleased = FALSE;
    Run->WcCertificateDevice = NULL;
    Run->WcCertificatePublished = FALSE;
    Run->WcCertificatePublishFailed = FALSE;
    Run->Accounting = (UCHAR)Accounting;
    Run->Usable = Adapter != NULL &&
                  Adapter->SubmitDirectFlushMdl != NULL &&
                  Adapter->SubmitDirectFlushPageCapacity != 0u;
    if (Adapter != NULL &&
        Adapter->SubmitDirectFlushSeenTable != NULL &&
        Adapter->SubmitDirectFlushSeenCapacity != 0u) {
        epoch = ++Adapter->SubmitDirectFlushSeenEpoch;
        if (epoch == 0u) {
            RtlZeroMemory(
                Adapter->SubmitDirectFlushSeenTable,
                (SIZE_T)Adapter->SubmitDirectFlushSeenCapacity *
                    sizeof(*Adapter->SubmitDirectFlushSeenTable));
            epoch = ++Adapter->SubmitDirectFlushSeenEpoch;
        }
        Run->SeenEpoch = epoch;
    }
}

static BOOLEAN AgxwDirectFlushRunObservePage(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN Run,
    uint64_t PhysicalAddress)
{
    int duplicate;

    if (Adapter == NULL || Run == NULL)
        return FALSE;
    duplicate = agxw_direct_page_census_add(
        Adapter->SubmitDirectFlushSeenTable,
        Adapter->SubmitDirectFlushSeenCapacity, Run->SeenEpoch,
        PhysicalAddress, &Run->CandidatePages, &Run->UniquePages,
        &Run->DuplicatePages, &Run->OverflowPages);
    return duplicate == 1;
}

static VOID AgxwDirectFlushRunPublishCensus(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN Run)
{
    if (Adapter == NULL || Run == NULL || Run->CensusPublished ||
        !Run->CensusEnabled)
        return;
    Run->CensusPublished = TRUE;
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectCandidatePages,
        (LONG64)Run->CandidatePages);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectUniquePages,
        (LONG64)Run->UniquePages);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectDuplicatePages,
        (LONG64)Run->DuplicatePages);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectOverflowPages,
        (LONG64)Run->OverflowPages);
}

static VOID AgxwDirectFlushRunNoteFallback(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    if (Run->Accounting == AgxwDirectFlushAccountingReadSet) {
        (VOID)InterlockedIncrement64(
            &Adapter->SubmitPerfReadSetFlushFallbackPages);
    } else if (Run->Accounting == AgxwDirectFlushAccountingVmPrivate) {
        (VOID)InterlockedIncrement64(
            &Adapter->VmPrivateCleanFallbackPages);
    }
}

static NTSTATUS AgxwDirectFlushRunPublishLocked(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    PMDL mdl;
    PVOID mapped_address;
    LARGE_INTEGER start;
    BOOLEAN measure;

    if (Adapter == NULL || Run == NULL || Run->PageCount == 0u)
        return STATUS_SUCCESS;
    mdl = Adapter->SubmitDirectFlushMdl;
    if (mdl == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    /* One QPC pair per RUN, not per page: at 512 pages a run this is about
     * 24 samples per submit, which does not perturb the thing it measures. */
    measure = AgxwDiagnosticsCountersEnabled(Adapter) &&
              Run->Accounting == AgxwDirectFlushAccountingReadSet;
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;

    /* The PFN array was filled in place by AgxwDirectFlushRunAdd.
     * MmInitializeMdl rewrites the header only, so it must run after staging
     * and before mapping, once the final length is known. */
    MmInitializeMdl(
        mdl, NULL,
        (SIZE_T)Run->PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    mapped_address = MmMapLockedPagesSpecifyCache(
        mdl, KernelMode, MmCached, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (mapped_address == NULL) {
        mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        Run->Usable = FALSE;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KeFlushIoBuffers(mdl, Run->DeviceWritesMemory, TRUE);
    KeMemoryBarrier();
    MmUnmapLockedPages(mapped_address, mdl);
    mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        if (end.QuadPart >= start.QuadPart) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfReadSetFlushTicks,
                end.QuadPart - start.QuadPart);
        }
    }
    if (Run->Accounting == AgxwDirectFlushAccountingReadSet) {
        (VOID)InterlockedIncrement64(&Adapter->SubmitPerfReadSetFlushRuns);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetFlushPages,
            (LONG64)Run->PageCount);
    } else if (Run->Accounting == AgxwDirectFlushAccountingVmPrivate) {
        (VOID)InterlockedIncrement64(&Adapter->VmPrivateCleanRuns);
    }
    Run->PageCount = 0u;
    return STATUS_SUCCESS;
}

/* Preserve every already-staged page when the batched mapping cannot be
 * created. The old fallback switched later additions to the single-page path
 * but left the full staged run behind; Finish then saw Usable == FALSE and
 * discarded it. That could publish a submit whose oldest direct pages had
 * never changed cache ownership. The normal batched path is untouched. */
static NTSTATUS AgxwDirectFlushRunPublishFallbackLocked(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    const ULONG subpages_per_native =
        NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE;
    PPFN_NUMBER pfns;
    ULONG page_index;

    if (Adapter == NULL || Run == NULL || Run->PageCount == 0u)
        return STATUS_SUCCESS;
    if (Adapter->SubmitDirectFlushMdl == NULL ||
        Run->PageCount > Adapter->SubmitDirectFlushPageCapacity)
        return STATUS_INVALID_DEVICE_STATE;
    pfns = MmGetMdlPfnArray(Adapter->SubmitDirectFlushMdl);
    if (pfns == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    for (page_index = 0u; page_index < Run->PageCount; page_index++) {
        const SIZE_T first = (SIZE_T)page_index * subpages_per_native;
        const uint64_t physical = (uint64_t)pfns[first] << PAGE_SHIFT;
        ULONG subpage;
        NTSTATUS status;

        for (subpage = 1u; subpage < subpages_per_native; subpage++) {
            if (pfns[first + subpage] != pfns[first] + subpage)
                return STATUS_DATA_ERROR;
        }
        AgxwDirectFlushRunNoteFallback(Adapter, Run);
        status = AgxwFlushDirectPhysicalForDeviceLocked(
            Adapter, physical, Run->DeviceWritesMemory);
        if (!NT_SUCCESS(status))
            return status;
    }
    Run->PageCount = 0u;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunAdd(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    uint64_t PhysicalAddress)
{
    const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
    uint64_t physical = PhysicalAddress & ~page_mask;
    PPFN_NUMBER pfns;
    ULONG subpage;

    if (Adapter == NULL || Run == NULL)
        return STATUS_INVALID_PARAMETER;
    if (AgxwDirectFlushRunObservePage(Adapter, Run, physical)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingPhysicalDedupPages);
        return STATUS_SUCCESS;
    }
    if (!Run->Usable) {
        AgxwDirectFlushRunNoteFallback(Adapter, Run);
        return AgxwFlushDirectPhysicalForDeviceLocked(
            Adapter, physical,
            Run->DeviceWritesMemory);
    }
    if (Run->PageCount >= Adapter->SubmitDirectFlushPageCapacity) {
        NTSTATUS status =
            AgxwDirectFlushRunPublishLocked(Adapter, Run);

        if (!NT_SUCCESS(status)) {
            /* The window itself failed. Publish every PFN already staged
             * before switching this and later pages to the exact path. */
            status = AgxwDirectFlushRunPublishFallbackLocked(Adapter, Run);
            if (!NT_SUCCESS(status))
                return status;
            AgxwDirectFlushRunNoteFallback(Adapter, Run);
            return AgxwFlushDirectPhysicalForDeviceLocked(
                Adapter, physical,
                Run->DeviceWritesMemory);
        }
    }
    pfns = MmGetMdlPfnArray(Adapter->SubmitDirectFlushMdl);
    if (pfns == NULL) {
        Run->Usable = FALSE;
        AgxwDirectFlushRunNoteFallback(Adapter, Run);
        return AgxwFlushDirectPhysicalForDeviceLocked(
            Adapter, physical,
            Run->DeviceWritesMemory);
    }
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE; subpage++) {
        pfns[(SIZE_T)Run->PageCount *
                 (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE) +
             subpage] =
            (PFN_NUMBER)((physical +
                          (uint64_t)subpage * PAGE_SIZE) >> PAGE_SHIFT);
    }
    Run->PageCount++;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunAddWriteCombined(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    uint64_t PhysicalAddress)
{
    const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
    uint64_t physical = PhysicalAddress & ~page_mask;

    if (Adapter == NULL || Run == NULL)
        return STATUS_INVALID_PARAMETER;
    if (AgxwDirectFlushRunObservePage(Adapter, Run, physical)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingPhysicalDedupPages);
        return STATUS_SUCCESS;
    }
    Run->WriteCombinedPages++;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunNoteReplayedWriteCombined(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run, uint64_t Pages)
{
    if (Adapter == NULL || Run == NULL || Pages == 0u)
        return STATUS_INVALID_PARAMETER;
    /* No per-page observe on purpose: a valid read-range certificate already
     * proved every page WRITE-COMBINED direct under a pfn-conflict epoch that
     * excludes cross-class aliasing, and within-class duplicates only inflate
     * the ordered-page count. The pages still participate in the candidate
     * census and, through WriteCombinedPages, in the run's single local
     * publication barrier at Finish. */
    if (Run->CandidatePages <= UINT64_MAX - Pages)
        Run->CandidatePages += Pages;
    else
        Run->CandidatePages = UINT64_MAX;
    if (Run->WriteCombinedPages <= UINT64_MAX - Pages)
        Run->WriteCombinedPages += Pages;
    else
        Run->WriteCombinedPages = UINT64_MAX;
    return STATUS_SUCCESS;
}

static ULONG_PTR AgxwDirectFlushDrainWriteCombinedIpi(ULONG_PTR Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeFlushWriteBuffer();
    KeMemoryBarrier();
    return 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunFinish(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    NTSTATUS status;

    if (Adapter == NULL || Run == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Run->PageCount == 0u) {
        status = STATUS_SUCCESS;
    } else if (!Run->Usable) {
        status = AgxwDirectFlushRunPublishFallbackLocked(Adapter, Run);
    } else {
        status = AgxwDirectFlushRunPublishLocked(Adapter, Run);
    }
    if (Run->WriteCombinedPages != 0u) {
        if (Run->HostWritesReleased) {
            /* The v5 producer barrier joined every legal host writer before
             * submission. Match Asahi with one local publication barrier. */
            KeFlushWriteBuffer();
            KeMemoryBarrier();
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingWcLocalPublications);
        } else {
            (VOID)KeIpiGenericCall(
                AgxwDirectFlushDrainWriteCombinedIpi, 0u);
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingWcBroadcastPublications);
        }
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingWcPublicationCalls);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->DirectBindingWcOrderedPages,
                (LONG64)Run->WriteCombinedPages);
        }
    }
    AgxwDirectFlushRunPublishCensus(Adapter, Run);
    return status;
}

/* Seed a freshly created scanout surface with the image currently on the panel.
 *
 * DWM rebuilds its mode-sized composition chain whenever the window set
 * changes, and dxgkrnl then retargets scanout onto a member of the new chain
 * with an address-set that promises no content (ModeChange,
 * SharedPrimaryTransition, IndependentFlipExclusive). Every backing-pool lease
 * is zeroed, so that member is black, and DWM being damage-driven will not
 * compose into it until the next damage event -- seconds away on a static
 * desktop. Publishing it is what the operator sees as the panel blanking on
 * every app open and recovering the moment anything is touched.
 *
 * Withholding the flip instead does not work and three builds proved it:
 * holding breaks the dequeue loop and the worker re-arms immediately, so any
 * bound on the hold is also the only bound on a spin (0.1.715 held=90121,
 * 0.1.717 held=1138296, both poisoning paging), and an unbounded hold never
 * releases because the completed-write signal never fires for surfaces that are
 * not composed through the shadow-reference path (0.1.719, nothing ever
 * presented).
 *
 * Copying is the honest option: after it, the new primary genuinely contains
 * the pixels being displayed, so publishing it is truthful and the flip
 * completes normally. The cost objection does not apply here. This is NOT the
 * per-frame full-surface copy that direct scanout removed in 0.1.710; it runs
 * once per composition-chain transition, measured at roughly 52 primaries per
 * session, and the same range is already memset at lease by
 * AgxwBackingPoolLeaseLocked. */
NTSTATUS AgxwDisplaySeedScanoutPagesLocked(
    PAGXW_ADAPTER Adapter,
    const uint64_t *SourcePages, const uint64_t *DestinationPages,
    SIZE_T PageCount, BOOLEAN Cached)
{
    MEMORY_CACHING_TYPE cache = Cached ? MmCached : MmWriteCombined;
    SIZE_T done = 0u;

    if (Adapter == NULL || SourcePages == NULL || DestinationPages == NULL ||
        PageCount == 0u || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->SubmitDirectFlushMdl == NULL ||
        Adapter->DisplaySeedSourceMdl == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    while (done < PageCount) {
        SIZE_T window = PageCount - done;
        PMDL source_mdl = Adapter->DisplaySeedSourceMdl;
        PMDL destination_mdl = Adapter->SubmitDirectFlushMdl;
        PPFN_NUMBER source_pfns;
        PPFN_NUMBER destination_pfns;
        PVOID source_map;
        PVOID destination_map;
        SIZE_T index;

        if (window > AGXW_DISPLAY_SEED_WINDOW_PAGES)
            window = AGXW_DISPLAY_SEED_WINDOW_PAGES;
        for (index = 0u; index < window; index++) {
            uint64_t source = SourcePages[done + index];
            uint64_t destination = DestinationPages[done + index];

            /* Refuse the whole seed rather than copy a partial frame: a
             * half-seeded primary is worse than the black one, because it
             * looks like corruption instead of like a missing frame. */
            if (source == 0u || destination == 0u ||
                source >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                destination >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                (source & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
                (destination & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
                return STATUS_INVALID_PARAMETER;
            }
        }
        MmInitializeMdl(source_mdl, NULL,
                        window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        MmInitializeMdl(destination_mdl, NULL,
                        window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        source_mdl->MdlFlags |= MDL_PAGES_LOCKED;
        destination_mdl->MdlFlags |= MDL_PAGES_LOCKED;
        source_pfns = MmGetMdlPfnArray(source_mdl);
        destination_pfns = MmGetMdlPfnArray(destination_mdl);
        if (source_pfns == NULL || destination_pfns == NULL) {
            source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            return STATUS_INVALID_DEVICE_STATE;
        }
        for (index = 0u; index < window; index++) {
            SIZE_T sub;

            for (sub = 0u;
                 sub < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE; sub++) {
                source_pfns[index * (NTASI_AGX_BO_UAT_PAGE_SIZE /
                                     PAGE_SIZE) + sub] =
                    (PFN_NUMBER)((SourcePages[done + index] >>
                                  PAGE_SHIFT) + sub);
                destination_pfns[index * (NTASI_AGX_BO_UAT_PAGE_SIZE /
                                          PAGE_SIZE) + sub] =
                    (PFN_NUMBER)((DestinationPages[done + index] >>
                                  PAGE_SHIFT) + sub);
            }
        }
        source_map = MmMapLockedPagesSpecifyCache(
            source_mdl, KernelMode, cache, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute | MdlMappingNoWrite);
        if (source_map == NULL) {
            source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        destination_map = MmMapLockedPagesSpecifyCache(
            destination_mdl, KernelMode, cache, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
        if (destination_map == NULL) {
            MmUnmapLockedPages(source_map, source_mdl);
            source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(destination_map, source_map,
                      window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        /* Publish the copied bytes to the device before the surface can be
         * handed to DCP. The destination is a scanout page: the display
         * controller reads it, so the write must be visible to a non-CPU
         * consumer, exactly as the direct read-set path requires. */
        KeFlushIoBuffers(destination_mdl, FALSE, TRUE);
        KeMemoryBarrier();
        MmUnmapLockedPages(destination_map, destination_mdl);
        MmUnmapLockedPages(source_map, source_mdl);
        source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        done += window;
    }
    (VOID)InterlockedIncrement64(&Adapter->DisplaySeedCount);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->DisplaySeedPages, (LONG64)PageCount);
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

struct _AGXW_READ_RETENTION_SNAPSHOT {
    volatile LONG ReferenceCount;
    PAGXW_ADAPTER Adapter;
    uintptr_t VmIdentity;
    uint64_t MappingGeneration;
    uint64_t ShadowGeneration;
    struct agxw_submit_publication_authority PublicationAuthority;
    uint64_t VisitedPages;
    uint32_t RangeCount;
    BOOLEAN ShadowGenerationBound;
    SIZE_T PublicationBytes;
    struct agxw_submit_publication_plan PublicationPlan;
    struct agxw_read_retention Retention;
    struct agxw_submit_read_range Ranges[1];
};

static intptr_t AgxwReadRetentionRetainMapping(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;
    LONG references;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return (intptr_t)(LONG)STATUS_DELETE_PENDING;
    references = InterlockedIncrement(
        &allocation->ReadMappingReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(
            &allocation->ReadMappingReferenceCount);
        return (intptr_t)(LONG)STATUS_INTEGER_OVERFLOW;
    }
    return AGXW_READ_RETENTION_OK;
}

static intptr_t AgxwReadRetentionValidateMapping(
    void *Context, uintptr_t AllocationIdentity, uint8_t Active)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) <= 0 ||
        (Active != 0u && InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) <= 0))
        return (intptr_t)(LONG)STATUS_INVALID_DEVICE_STATE;
    return AGXW_READ_RETENTION_OK;
}

static VOID AgxwReadRetentionReleaseMapping(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) <= 0 ||
        InterlockedDecrement(
            &allocation->ReadMappingReferenceCount) < 0) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583au, (ULONG_PTR)adapter,
            (ULONG_PTR)allocation, 1u);
    }
}

static intptr_t AgxwReadRetentionAcquireSubmission(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;
    LONG references;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) <= 0 ||
        InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return (intptr_t)(LONG)STATUS_DELETE_PENDING;
    references = InterlockedIncrement(
        &allocation->SubmissionReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(
            &allocation->SubmissionReferenceCount);
        return (intptr_t)(LONG)STATUS_INTEGER_OVERFLOW;
    }
    return AGXW_READ_RETENTION_OK;
}

static VOID AgxwReadRetentionReleaseSubmission(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) <= 0 ||
        InterlockedDecrement(
            &allocation->SubmissionReferenceCount) < 0) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583bu, (ULONG_PTR)adapter,
            (ULONG_PTR)allocation, 1u);
    }
}

static PVOID AgxwReadRetentionAllocate(void *Context, size_t Bytes)
{
    AGXW_UNUSED(Context);
    return ExAllocatePool2(
        POOL_FLAG_NON_PAGED, Bytes,
        AGXW_ALLOCATION_READ_RETENTION_TAG);
}

static VOID AgxwReadRetentionFree(void *Context, void *Allocation)
{
    AGXW_UNUSED(Context);
    ExFreePoolWithTag(
        Allocation, AGXW_ALLOCATION_READ_RETENTION_TAG);
}

static const struct agxw_read_retention_ops gAgxwReadRetentionOps = {
    NULL,
    AgxwReadRetentionRetainMapping,
    AgxwReadRetentionValidateMapping,
    AgxwReadRetentionReleaseMapping,
    AgxwReadRetentionAcquireSubmission,
    AgxwReadRetentionReleaseSubmission,
    AgxwReadRetentionAllocate,
    AgxwReadRetentionFree,
};

static NTSTATUS AgxwReadRetentionResultToStatus(intptr_t Result)
{
    switch (Result) {
    case AGXW_READ_RETENTION_OK:
        return STATUS_SUCCESS;
    case AGXW_READ_RETENTION_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_READ_RETENTION_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_READ_RETENTION_ERR_CAPACITY:
    case AGXW_READ_RETENTION_ERR_NOMEM:
        return STATUS_INSUFFICIENT_RESOURCES;
    default:
        return Result < 0 ? (NTSTATUS)(LONG)Result
                          : STATUS_INVALID_DEVICE_STATE;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotCreateLocked(
    PAGXW_ADAPTER Adapter, uintptr_t VmIdentity,
    uint64_t MappingGeneration,
    const struct agxw_submit_read_range *Ranges,
    uint32_t RangeCount,
    PAGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    PAGXW_READ_RETENTION_SNAPSHOT snapshot;
    SIZE_T snapshot_bytes;

    if (Snapshot != NULL)
        *Snapshot = NULL;
    if (Adapter == NULL || VmIdentity == 0u || MappingGeneration == 0u ||
        Snapshot == NULL || RangeCount > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (RangeCount != 0u && Ranges == NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    snapshot_bytes = FIELD_OFFSET(
        AGXW_READ_RETENTION_SNAPSHOT, Ranges) +
        (SIZE_T)RangeCount * sizeof(*Ranges);
    snapshot = (PAGXW_READ_RETENTION_SNAPSHOT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, snapshot_bytes,
        AGXW_READ_RETENTION_SNAPSHOT_TAG);
    if (snapshot == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(snapshot, snapshot_bytes);
    snapshot->ReferenceCount = 1;
    snapshot->Adapter = Adapter;
    snapshot->VmIdentity = VmIdentity;
    snapshot->MappingGeneration = MappingGeneration;
    snapshot->RangeCount = RangeCount;
    agxw_read_retention_init(&snapshot->Retention);
    if (RangeCount != 0u) {
        RtlCopyMemory(
            snapshot->Ranges, Ranges,
            (SIZE_T)RangeCount * sizeof(*Ranges));
    }
    *Snapshot = snapshot;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotBeginPublicationPlanLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t DirectBindingMutationGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration)
{
    struct agxw_submit_publication_page *pages;
    uint64_t capacity64 = 0u;
    uint32_t index;
    SIZE_T bytes;

    if (Snapshot == NULL || Snapshot->PublicationPlan.pages != NULL ||
        Snapshot->Retention.active_submissions != 0u ||
        DirectBindingMutationGeneration == 0u ||
        PfnConflictGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Snapshot->RangeCount; index++) {
        const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
        uint64_t first;
        uint64_t end;
        uint64_t pages_in_range;

        if (Snapshot->Ranges[index].length == 0u ||
            Snapshot->Ranges[index].gpu_va >
                UINT64_MAX - Snapshot->Ranges[index].length)
            return STATUS_INVALID_PARAMETER;
        first = Snapshot->Ranges[index].gpu_va & ~page_mask;
        end = Snapshot->Ranges[index].gpu_va +
              Snapshot->Ranges[index].length;
        pages_in_range = ((end - 1u) & ~page_mask) /
                             NTASI_AGX_BO_UAT_PAGE_SIZE -
                         first / NTASI_AGX_BO_UAT_PAGE_SIZE + 1u;
        if (pages_in_range > AGXW_READ_PUBLICATION_PLAN_MAX_PAGES ||
            capacity64 > AGXW_READ_PUBLICATION_PLAN_MAX_PAGES -
                             pages_in_range)
            return STATUS_BUFFER_OVERFLOW;
        capacity64 += pages_in_range;
    }
    if (capacity64 == 0u)
        return STATUS_NOT_FOUND;
    bytes = (SIZE_T)capacity64 * sizeof(*pages);
    pages = (struct agxw_submit_publication_page *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED | POOL_FLAG_UNINITIALIZED,
        bytes, AGXW_READ_PUBLICATION_PLAN_TAG);
    if (pages == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (agxw_submit_publication_plan_init(
            &Snapshot->PublicationPlan, pages, (uint32_t)capacity64) !=
        AGXW_SUBMIT_RESOLUTION_HIT) {
        ExFreePoolWithTag(pages, AGXW_READ_PUBLICATION_PLAN_TAG);
        return STATUS_INVALID_DEVICE_STATE;
    }
    Snapshot->PublicationBytes = bytes;
    Snapshot->PublicationAuthority.vm_identity = Snapshot->VmIdentity;
    Snapshot->PublicationAuthority.mapping_generation =
        Snapshot->MappingGeneration;
    Snapshot->PublicationAuthority.direct_binding_generation =
        DirectBindingMutationGeneration;
    Snapshot->PublicationAuthority.pfn_conflict_generation =
        PfnConflictGeneration;
    Snapshot->PublicationAuthority.shadow_lookup_generation =
        ShadowLookupGeneration;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    return Snapshot != NULL && Snapshot->PublicationPlan.pages != NULL &&
           Snapshot->PublicationPlan.valid != 0u &&
           Snapshot->PublicationPlan.sealed == 0u &&
           Snapshot->Retention.active_submissions == 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotRecordDirectPageLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t GpuVa, uint64_t PhysicalAddress,
    enum agxw_direct_cache_class CacheClass)
{
    int result;

    if (!AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(Snapshot))
        return STATUS_INVALID_DEVICE_STATE;
    result = agxw_submit_publication_plan_append(
        &Snapshot->PublicationPlan, GpuVa, PhysicalAddress, CacheClass);
    if (result == AGXW_SUBMIT_RESOLUTION_HIT)
        return STATUS_SUCCESS;
    return result == AGXW_SUBMIT_RESOLUTION_ERR_FULL
               ? STATUS_BUFFER_OVERFLOW
               : STATUS_DATA_ERROR;
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (Snapshot == NULL || Snapshot->Retention.active_submissions != 0u)
        return;
    if (Snapshot->PublicationPlan.pages != NULL) {
        ExFreePoolWithTag(
            Snapshot->PublicationPlan.pages,
            AGXW_READ_PUBLICATION_PLAN_TAG);
    }
    Snapshot->PublicationBytes = 0u;
    RtlZeroMemory(
        &Snapshot->PublicationAuthority,
        sizeof(Snapshot->PublicationAuthority));
    RtlZeroMemory(
        &Snapshot->PublicationPlan, sizeof(Snapshot->PublicationPlan));
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotSealPublicationPlanLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (!AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(Snapshot))
        return STATUS_INVALID_DEVICE_STATE;
    return agxw_submit_publication_plan_seal(
               &Snapshot->PublicationPlan) ==
                   AGXW_SUBMIT_RESOLUTION_HIT
               ? STATUS_SUCCESS
               : STATUS_DATA_ERROR;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotPublicationEpochMatchesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uintptr_t VmIdentity, uint64_t MappingGeneration,
    uint64_t DirectBindingMutationGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration)
{
    struct agxw_submit_publication_authority current;

    RtlZeroMemory(&current, sizeof(current));
    current.vm_identity = VmIdentity;
    current.mapping_generation = MappingGeneration;
    current.direct_binding_generation = DirectBindingMutationGeneration;
    current.pfn_conflict_generation = PfnConflictGeneration;
    current.shadow_lookup_generation = ShadowLookupGeneration;
    return Snapshot != NULL && Snapshot->PublicationPlan.pages != NULL &&
           Snapshot->PublicationPlan.valid != 0u &&
           Snapshot->PublicationPlan.sealed != 0u &&
           Snapshot->Retention.active_submissions != 0u &&
           agxw_submit_publication_authority_matches(
               &Snapshot->PublicationAuthority, &current) ==
               AGXW_SUBMIT_RESOLUTION_HIT;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotStagePublicationRangeLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uint64_t GpuVa, uint64_t Length,
    PAGXW_DIRECT_FLUSH_RUN FlushRun,
    PAGXW_DIRECT_RANGE_PUBLICATION Publication)
{
    uint32_t first_page = 0u;
    uint32_t page_count = 0u;
    uint32_t index;
    int lookup;

    if (Publication != NULL)
        RtlZeroMemory(Publication, sizeof(*Publication));
    if (Adapter == NULL || Snapshot == NULL || Snapshot->Adapter != Adapter ||
        Snapshot->Retention.active_submissions == 0u || FlushRun == NULL ||
        Publication == NULL)
        return STATUS_INVALID_PARAMETER;
    lookup = agxw_submit_publication_plan_lookup_span(
        &Snapshot->PublicationPlan, GpuVa, Length,
        &first_page, &page_count);
    if (lookup == AGXW_SUBMIT_RESOLUTION_MISS)
        return STATUS_NOT_FOUND;
    if (lookup != AGXW_SUBMIT_RESOLUTION_HIT)
        return STATUS_RETRY;
    for (index = 0u; index < page_count; index++) {
        const struct agxw_submit_publication_page *page =
            &Snapshot->PublicationPlan.pages[first_page + index];
        NTSTATUS status;

        if (page->cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED) {
            status = AgxwDirectFlushRunAddWriteCombined(
                Adapter, FlushRun, page->physical);
            if (NT_SUCCESS(status) &&
                FlushRun->WcCertificateDevice != NULL) {
                BOOLEAN inserted = FALSE;
                NTSTATUS certificate_status =
                    AgxwUserUatWcCertificatePublishPageLocked(
                        (PAGXW_DEVICE)FlushRun->WcCertificateDevice,
                        page->gpu_va, page->physical, &inserted);

                if (NT_SUCCESS(certificate_status)) {
                    if (inserted)
                        FlushRun->WcCertificatePublished = TRUE;
                } else {
                    /* Certificate population is optional. The retained plan
                     * already proved this page under the same authority; keep
                     * the publication and disable only later certificate
                     * capture, exactly as the exact walk does. */
                    FlushRun->WcCertificatePublishFailed = TRUE;
                    FlushRun->WcCertificateDevice = NULL;
                }
            }
        } else if (page->cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
            status = InterlockedCompareExchange(
                         &Adapter->TunableDirectFlushPolicy, 0, 0) != 0
                         ? STATUS_SUCCESS
                         : AgxwDirectFlushRunAdd(
                               Adapter, FlushRun, page->physical);
        } else {
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (!NT_SUCCESS(status))
            return status;
        Publication->Pages++;
        if (page->cache_class == AGXW_DIRECT_CACHE_WRITEBACK)
            Publication->WritebackPages++;
        else
            Publication->WriteCombinedPages++;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotBindShadowGenerationLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot, uint64_t ShadowGeneration)
{
    if (Snapshot == NULL || Snapshot->Adapter == NULL ||
        Snapshot->Retention.active_submissions != 0u)
        return STATUS_INVALID_PARAMETER;
    if (Snapshot->ShadowGenerationBound) {
        return Snapshot->ShadowGeneration == ShadowGeneration
                   ? STATUS_SUCCESS
                   : STATUS_RETRY;
    }
    Snapshot->ShadowGeneration = ShadowGeneration;
    Snapshot->ShadowGenerationBound = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotVisitPhysicalLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t PhysicalAddress,
    BOOLEAN *RetainedNewAllocation,
    BOOLEAN *ShadowOwned)
{
    return AgxwReadRetentionSnapshotVisitPhysicalCachedLocked(
        Adapter, Snapshot, PhysicalAddress, NULL, NULL, NULL,
        RetainedNewAllocation, ShadowOwned);
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotVisitPhysicalCachedLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t PhysicalAddress,
    struct agxw_submit_resolution_cache *ResolutionCache,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    BOOLEAN *RetainedNewAllocation,
    BOOLEAN *ShadowOwned)
{
    PAGXW_ALLOCATION allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    SIZE_T page_index;
    uint64_t physical;
    uint8_t retained_new = 0u;
    intptr_t result;
    NTSTATUS status;

    if (RetainedNewAllocation != NULL)
        *RetainedNewAllocation = FALSE;
    if (ShadowOwned != NULL)
        *ShadowOwned = FALSE;
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter || PhysicalAddress == 0u ||
        Snapshot->Retention.active_submissions != 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    status = AgxwLookupAllocationShadowPhysicalCachedLocked(
        Adapter, physical, ResolutionCache, Resolution, Token,
        &allocation, &page_index);
    if (status == STATUS_NOT_FOUND)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(status))
        return status;
    if (ShadowOwned != NULL)
        *ShadowOwned = TRUE;
    record = AgxwMemoryFallbackAtLocked(allocation, page_index);
    if (record == NULL || record->State != 2u ||
        record->Allocation != allocation || record->PageIndex != page_index ||
        record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != page_index ||
        record->Lookup.PhysicalAddress != physical ||
        record->Lookup.Generation == 0u ||
        record->Backing.PhysicalPages == NULL ||
        record->Backing.PhysicalPages[0] != physical ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    result = agxw_read_retention_visit_resolved(
        &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter,
        (uintptr_t)allocation, &retained_new);
    if (RetainedNewAllocation != NULL)
        *RetainedNewAllocation = retained_new != 0u ? TRUE : FALSE;
    return AgxwReadRetentionResultToStatus(result);
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotMatchesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uintptr_t VmIdentity, uint64_t MappingGeneration,
    uint64_t ShadowGeneration,
    const struct agxw_submit_read_range *Ranges,
    uint32_t RangeCount)
{
    if (Snapshot == NULL || VmIdentity == 0u || MappingGeneration == 0u ||
        RangeCount > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (RangeCount != 0u && Ranges == NULL))
        return FALSE;
    return agxw_read_retention_key_matches(
               Snapshot->VmIdentity, Snapshot->MappingGeneration,
               Snapshot->ShadowGeneration,
               Snapshot->ShadowGenerationBound ? 1u : 0u,
               Snapshot->Ranges, Snapshot->RangeCount,
               VmIdentity, MappingGeneration, ShadowGeneration,
               Ranges, RangeCount,
               sizeof(*Ranges)) != 0;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotEpochMatchesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uintptr_t VmIdentity, uint64_t MappingGeneration,
    uint64_t ShadowGeneration)
{
    return Snapshot != NULL && VmIdentity != 0u &&
           MappingGeneration != 0u &&
           Snapshot->VmIdentity == VmIdentity &&
           Snapshot->MappingGeneration == MappingGeneration &&
           (!Snapshot->ShadowGenerationBound ||
            Snapshot->ShadowGeneration == ShadowGeneration);
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotAdvanceDisjointMappingLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uintptr_t VmIdentity,
    uint64_t OldMappingGeneration,
    uint64_t NewMappingGeneration,
    uint64_t MutationVa,
    uint64_t MutationLength,
    uint64_t DirectBindingGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration)
{
    int overlap;

    if (Snapshot == NULL || Snapshot->Adapter == NULL || VmIdentity == 0u ||
        OldMappingGeneration == 0u || NewMappingGeneration == 0u ||
        OldMappingGeneration == NewMappingGeneration ||
        Snapshot->VmIdentity != VmIdentity ||
        Snapshot->MappingGeneration != OldMappingGeneration ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    overlap = agxw_read_retention_ranges_overlap_span(
        Snapshot->Ranges, Snapshot->RangeCount,
        MutationVa, MutationLength);
    if (overlap != 0)
        return FALSE;

    /* The retained ownership and UAT translations cover only Ranges, so an
     * exact disjoint leaf mutation cannot stale them. The direct-page plan
     * advances only if its global PFN-class and shadow-owner authorities did
     * not change; otherwise it remains stale and final sync walks exactly. */
    Snapshot->MappingGeneration = NewMappingGeneration;
    if (Snapshot->PublicationPlan.pages != NULL &&
        Snapshot->PublicationPlan.valid != 0u &&
        Snapshot->PublicationPlan.sealed != 0u) {
        (VOID)agxw_submit_publication_authority_advance_disjoint(
            &Snapshot->PublicationAuthority,
            OldMappingGeneration, NewMappingGeneration,
            DirectBindingGeneration, PfnConflictGeneration,
            ShadowLookupGeneration);
    }
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotAcquireSubmissionLocked(
    PAGXW_ADAPTER Adapter, PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return AgxwReadRetentionResultToStatus(
        agxw_read_retention_acquire_submission(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter));
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotReleaseSubmissionLocked(
    PAGXW_ADAPTER Adapter, PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return AgxwReadRetentionResultToStatus(
        agxw_read_retention_release_submission(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter));
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotValidateLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return AgxwReadRetentionResultToStatus(
        agxw_read_retention_validate(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter));
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotReferenceLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    LONG references;

    if (Snapshot == NULL)
        return;
    references = InterlockedIncrement(&Snapshot->ReferenceCount);
    if (references <= 1) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583cu, (ULONG_PTR)Snapshot,
            (ULONG_PTR)references, 1u);
    }
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotReleaseLocked(
    PAGXW_ADAPTER Adapter, PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    LONG references;
    SIZE_T snapshot_bytes;

    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter)
        return;
    references = InterlockedDecrement(&Snapshot->ReferenceCount);
    if (references > 0)
        return;
    if (references < 0 ||
        agxw_read_retention_release(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter) !=
            AGXW_READ_RETENTION_OK) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583du, (ULONG_PTR)Snapshot,
            (ULONG_PTR)references, 1u);
    }
    AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(Snapshot);
    snapshot_bytes = FIELD_OFFSET(
        AGXW_READ_RETENTION_SNAPSHOT, Ranges) +
        (SIZE_T)Snapshot->RangeCount * sizeof(Snapshot->Ranges[0]);
    RtlZeroMemory(Snapshot, snapshot_bytes);
    ExFreePoolWithTag(Snapshot, AGXW_READ_RETENTION_SNAPSHOT_TAG);
}

_Use_decl_annotations_
uint64_t AgxwReadRetentionSnapshotVisitedPagesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    return Snapshot != NULL ? Snapshot->VisitedPages : 0u;
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotNoteVisitedPageLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    AgxwReadRetentionSnapshotNoteVisitedPagesLocked(Snapshot, 1u);
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotNoteVisitedPagesLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot, uint64_t PageCount)
{
    if (Snapshot == NULL || PageCount == 0u ||
        Snapshot->VisitedPages == UINT64_MAX)
        return;
    if (PageCount > UINT64_MAX - Snapshot->VisitedPages)
        Snapshot->VisitedPages = UINT64_MAX;
    else
        Snapshot->VisitedPages += PageCount;
}

_Use_decl_annotations_
uint32_t AgxwReadRetentionSnapshotAllocationCountLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    return Snapshot != NULL ? Snapshot->Retention.count : 0u;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotContainsAllocationLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    PAGXW_ALLOCATION Allocation)
{
    return Snapshot != NULL && Allocation != NULL &&
           agxw_read_retention_contains(
               &Snapshot->Retention, (uintptr_t)Allocation) != 0;
}

_Use_decl_annotations_
NTSTATUS AgxwReferenceAllocationShadowPhysicalForSubmissionLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    return AgxwReferenceAllocationShadowPhysicalForSubmissionCachedLocked(
        Adapter, PhysicalAddress, NULL, NULL, NULL, Reference);
}

_Use_decl_annotations_
NTSTATUS AgxwReferenceAllocationShadowPhysicalForSubmissionCachedLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    struct agxw_submit_resolution_cache *ResolutionCache,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    PAGXW_ALLOCATION allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    SIZE_T page_index;
    uint64_t physical;
    LONG references;
    NTSTATUS status;

    if (Reference != NULL)
        RtlZeroMemory(Reference, sizeof(*Reference));
    if (Adapter == NULL || Reference == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    status = AgxwLookupAllocationShadowPhysicalCachedLocked(
        Adapter, physical, ResolutionCache, Resolution, Token,
        &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    record = AgxwMemoryFallbackAtLocked(allocation, page_index);
    if (record == NULL || record->State != 2u ||
        record->Allocation != allocation || record->PageIndex != page_index ||
        record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != page_index ||
        record->Lookup.PhysicalAddress != physical ||
        record->Lookup.Generation == 0u ||
        record->Backing.PhysicalPages == NULL ||
        record->Backing.PhysicalPages[0] != physical ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    page = &record->Page;
    references = InterlockedIncrement(&allocation->SubmissionReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(&allocation->SubmissionReferenceCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    Reference->Allocation = allocation;
    Reference->PageIndex = record->PageIndex;
    Reference->PhysicalAddress = record->Backing.PhysicalPages[0];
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
    RtlZeroMemory(Reference, sizeof(*Reference));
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
    if (page->gpu_dirty != 0u) {
        /* The adapter-wide shadow submission gate keeps GPU writers
         * serialized through their terminal.  A CPU-inaccessible allocation
         * may therefore begin the next GPU write while its previous completed
         * bytes remain authoritative in the same native backing.  Record the
         * prior ownership so a failed new terminal preserves those bytes.
         * CPU-visible allocations are always published at completion and a
         * dirty page here still means a broken ownership transition. */
        if (Reference->Allocation->Plan.cpu_visible != 0u ||
            AgxwAllocationOwnsCanonicalBacking(Reference->Allocation))
            return STATUS_DEVICE_BUSY;
        Reference->GpuDirtyPreexisting = 1u;
        Reference->GpuWriteOwned = 1u;
        return STATUS_SUCCESS;
    }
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
    BOOLEAN CopyOut,
    BOOLEAN ClearDirty)
{
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    PAGXW_KERNEL_ALLOCATION backing;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    PVOID source_mapping = NULL;
    SIZE_T subpage;
    NTSTATUS status;
    uint32_t diagnostic_page_or = 0u;

    if (Reference->Finalized != 0u)
        return STATUS_SUCCESS;
    status = AgxwValidateSubmissionShadowReferenceLocked(
        Adapter, Reference, &page);
    if (!NT_SUCCESS(status))
        return status;
    if (Reference->GpuWriteOwned == 0u) {
        if (page->cpu_authoritative == 0u)
            return STATUS_INVALID_DEVICE_STATE;
        /* MarkDirty deliberately accepts a CPU-authoritative page without
         * taking GPU ownership.  It still retained one allocation lifetime
         * reference, which must terminalize exactly once here. */
        Reference->Finalized = 1u;
        if (InterlockedDecrement(
                &Reference->Allocation->SubmissionReferenceCount) < 0) {
            (VOID)InterlockedExchange(
                &Reference->Allocation->SubmissionReferenceCount, 0);
            return STATUS_INVALID_DEVICE_STATE;
        }
        return STATUS_SUCCESS;
    }
    record = AgxwMemoryFallbackAtLocked(
        Reference->Allocation, Reference->PageIndex);
    if (record == NULL)
        return STATUS_RETRY;
    alias = &record->Alias;
    backing = &record->Backing;
    if ((CopyOut || ClearDirty) &&
        (Reference->Allocation->ScanoutDonor ||
         Reference->Allocation->DirectScanout) &&
        AgxwDiagnosticsCaptureEnabled(Adapter)) {
        const volatile UCHAR *bytes =
            (const volatile UCHAR *)backing->CpuAddress;
        SIZE_T quarter;
        SIZE_T byte;

        /* The donor carveout has one permanent noncached CPU mapping.  Read
         * that mapping directly: creating a cached diagnostic alias for DCP
         * memory would itself violate the ARM64 attribute contract.  Four
         * cacheline-sized probes cover the page without putting a 16 KiB scan
         * inside the completion lock. */
        KeMemoryBarrier();
        for (quarter = 0u; quarter < 4u; quarter++) {
            SIZE_T offset =
                quarter * (NTASI_AGX_BO_UAT_PAGE_SIZE / 4u);

            for (byte = 0u; byte < 16u; byte++)
                diagnostic_page_or |= bytes[offset + byte];
        }
        Reference->DiagnosticSampled = 1u;
        Reference->DiagnosticByteOr = (uint8_t)diagnostic_page_or;
        (VOID)InterlockedIncrement(
            &Adapter->ScanoutWritebackSamplePages);
        if (diagnostic_page_or != 0u) {
            (VOID)InterlockedIncrement(
                &Adapter->ScanoutWritebackNonzeroPages);
            (VOID)InterlockedOr(
                &Adapter->ScanoutWritebackByteOr,
                (LONG)diagnostic_page_or);
        }
        (VOID)InterlockedExchange(
            &Adapter->ScanoutWritebackLastPageOr,
            (LONG)diagnostic_page_or);
    }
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
    if (ClearDirty && page->gpu_dirty != 0u) {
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
        Adapter, Reference, TRUE, TRUE);

    if (!NT_SUCCESS(status))
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowSyncFailures);
    return status;
}

_Use_decl_annotations_
BOOLEAN AgxwAllocationShadowReferenceNeedsCpuPublishLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || Reference == NULL ||
        Reference->Allocation == NULL)
        return TRUE;
    allocation = Reference->Allocation;
    if (!AgxwAllocationValid(allocation, Adapter))
        return TRUE;
    return allocation->Plan.cpu_visible != 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwCompleteAllocationShadowReferenceLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference,
    BOOLEAN Succeeded)
{
    AGXW_ALLOCATION *allocation;
    BOOLEAN copy_out;
    BOOLEAN clear_dirty;
    BOOLEAN had_gpu_write;
    NTSTATUS status;

    if (Adapter == NULL || Reference == NULL ||
        Reference->Allocation == NULL)
        return STATUS_INVALID_PARAMETER;
    allocation = Reference->Allocation;
    if (!AgxwAllocationValid(allocation, Adapter))
        return STATUS_INVALID_DEVICE_STATE;

    had_gpu_write = Reference->GpuWriteOwned != 0u;
    copy_out = Succeeded && allocation->Plan.cpu_visible != 0u;
    /* Successful GPU-only resources keep their native backing authoritative.
     * Canonical direct-scanout backing also needs no copy, but clears the bit
     * so the display worker observes the exact firmware terminal.  A failed
     * submission clears only dirtiness first acquired by that submission;
     * otherwise it preserves the preceding completed GPU contents. */
    clear_dirty = copy_out || AgxwAllocationOwnsCanonicalBacking(allocation) ||
                  (!Succeeded && Reference->GpuDirtyPreexisting == 0u);
    status = AgxwFinalizeAllocationShadowReferenceLocked(
        Adapter, Reference, copy_out, clear_dirty);
    if (!NT_SUCCESS(status)) {
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowSyncFailures);
    } else if (Succeeded && had_gpu_write) {
        /* The firmware terminal for this reference is in. Whatever else this
         * allocation is, it now holds bytes a GPU write produced, so the
         * display worker may publish it. Recorded before the diagnostics gate
         * below because publication correctness must not depend on the
         * diagnostics level. */
        (VOID)InterlockedIncrement(&allocation->GpuWriteCompletedCount);
    }
    if (NT_SUCCESS(status) && Succeeded && had_gpu_write &&
        AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (AgxwAllocationOwnsCanonicalBacking(allocation)) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitPerfWritebackCanonicalRefs);
        } else if (!copy_out) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitPerfWritebackDeferredRefs);
        }
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwCopyAllocationShadowReferenceRunForCpuLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE *References,
    uint32_t ReferenceCount)
{
    AGXW_SOURCE_ALIAS_BATCH batch;
    PAGXW_ALLOCATION allocation;
    SIZE_T first_page;
    SIZE_T run;
    SIZE_T byte_count;
    uint32_t index;
    BOOLEAN usable = TRUE;

    if (Adapter == NULL || References == NULL || ReferenceCount < 2u ||
        ReferenceCount > AGXW_SOURCE_ALIAS_BATCH_PAGES ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || References[0] == NULL ||
        References[0]->Allocation == NULL)
        return STATUS_INVALID_PARAMETER;
    allocation = References[0]->Allocation;
    first_page = References[0]->PageIndex;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        first_page >= allocation->ShadowPageCount ||
        (SIZE_T)ReferenceCount > allocation->ShadowPageCount - first_page)
        return STATUS_INVALID_PARAMETER;

    /* The hash table in the token backing only proves membership.  Re-prove
     * the ordered allocation identity and the still-live VidMm source PFNs
     * before mapping a larger alias; DeviceLock keeps both ledgers stable
     * through the copy. */
    for (index = 0u; index < ReferenceCount; index++) {
        PAGXW_SUBMISSION_SHADOW_REFERENCE reference = References[index];
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        NTSTATUS status;

        if (reference == NULL || reference->Allocation != allocation ||
            reference->PageIndex != first_page + index ||
            reference->GpuWriteOwned == 0u ||
            reference->Finalized != 0u)
            return STATUS_INVALID_DEVICE_STATE;
        status = AgxwValidateAllocationShadowReferenceForSubmissionLocked(
            Adapter, reference);
        if (!NT_SUCCESS(status))
            return status;
        record = AgxwMemoryFallbackAtLocked(
            allocation, reference->PageIndex);
        if (record == NULL ||
            !AgxwAllocationSourcePagesMapped(
                Adapter, allocation, reference->SourcePa) ||
            !AgxwMemorySourceAliasMatches(
                &record->Alias, reference->SourcePa))
            return STATUS_NOT_FOUND;
    }

    run = AgxwMemorySourceAliasBatchMapLocked(
        Adapter, allocation->FallbackRecords, first_page,
        first_page + ReferenceCount, &batch, &usable);
    if (run != ReferenceCount) {
        if (run != 0u)
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
        return usable ? STATUS_NOT_SUPPORTED :
                        STATUS_INSUFFICIENT_RESOURCES;
    }
    byte_count = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;

    /* This is byte-for-byte the former per-page publication boundary: read
     * the GPU-owned cached shadow only after invalidation, copy into the
     * cache-class-correct VidMm alias, then clean it for all CPU consumers.
     * The only change is one map/flush/unmap per run instead of per page. */
    KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(batch.Mapping, batch.BackingMapping, byte_count);
    KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasBatchUnmapLocked(&batch);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyOutBytes, (LONG64)byte_count);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    return AgxwFinalizeAllocationShadowReferenceLocked(
        Adapter, Reference, FALSE, TRUE);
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
            FALSE, &failed_page, &failed_predicate);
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
    SIZE_T MappingByteCount;
    PMDL Mdl;
    BOOLEAN IoSpaceMapping;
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
    BOOLEAN AllowUncommittedForRead,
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

        /* State 2 means the page's leaf transaction was COMMITTED, and
         * `State = 2u` is assigned in exactly one place --
         * AgxwCommitAllocationLeafTransactionLocked. A CPU-authored CDD
         * SOURCE is never committed across its whole extent: measured
         * 2026-08-18, pages 0..127 of the 5808-page desktop surface were
         * committed and page 128 onward had their MDLs but no commit
         * (CDD_FALLBACK_FAIL page=128 predicate=3 record_state=0x18). The
         * readiness scan stopped there, the fallback route was refused, and
         * the blit fell through to the GPU VA -- which reads a view WITHOUT
         * the compositor's writes. That was the black desktop.
         *
         * Committing matters for GPU visibility. It does not matter for a
         * CPU-side READ of the compositor's own pages: with Alias.Mdl and a
         * valid Backing present the bytes are readable regardless. So a
         * read-only caller may accept an uncommitted page; every writer still
         * demands State 2.
         *
         * DO NOT extend this to Page.bound (PRED_UNBOUND). It was tried in
         * 0.1.542 and REGRESSED: CDD_PRESENT went from failures=0 to
         * failures=4 and the refusal simply moved to PRED_SUBPAGES at page 47
         * -- earlier than the page 1024 that relaxing State alone reached.
         * Relaxing invariants one at a time just walks to the next one,
         * because these records really are not fully provisioned; the fix is
         * to COMPLETE the source's shadow (commit/bind it), not to bypass the
         * checks that notice it is incomplete. State is relaxed here only
         * because it is a pure GPU-visibility marker and measurably cost
         * nothing (failures stayed 0). */
        if (record->State != 2u &&
            !(AllowUncommittedForRead && record->Alias.Mdl != NULL &&
              record->Backing.Mdl != NULL &&
              record->Backing.CpuAddress != NULL))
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

/* How many pages share the failure that stopped the readiness scan, and where
 * the last one is.
 *
 * The scan reports only the FIRST bad page, which cannot tell "a handful of
 * stragglers" from "everything past here is unprovisioned" -- and that
 * distinction is the entire shape of the fix.  Measured on 2026-08-18 the
 * first bad page walked 128 -> 766 of 5808 as invariants were relaxed, always
 * a contiguous prefix, i.e. a surface that is provisioned only at the top.
 * A 766/5808 prefix is ~259 of 1964 rows, which is what a vertically cut-off
 * desktop looks like from the panel.
 *
 * Only the cheap per-record predicates can be re-evaluated here; anything
 * needing the physical/lookup walk reports zero rather than a wrong number. */
static VOID AgxwCddFallbackFailureCensus(
    _In_ const AGXW_ALLOCATION *Allocation, _In_ ULONG Predicate,
    _Out_ SIZE_T *LikeCount, _Out_ SIZE_T *LastPage)
{
    SIZE_T page_index;

    *LikeCount = 0u;
    *LastPage = MAXSIZE_T;
    if (Allocation == NULL || Allocation->FallbackRecords == NULL ||
        Allocation->ShadowPageCount == 0u)
        return;
    for (page_index = 0u; page_index < Allocation->ShadowPageCount;
         page_index++) {
        const AGXW_ALLOCATION_FALLBACK_RECORD *record =
            &Allocation->FallbackRecords[page_index];
        BOOLEAN matches;

        switch (Predicate) {
        case AGXW_CDD_FB_PRED_STATE:
            matches = record->State != 2u;
            break;
        case AGXW_CDD_FB_PRED_UNBOUND:
            matches = record->Page.bound == 0u;
            break;
        case AGXW_CDD_FB_PRED_SUBPAGES:
            matches = record->Page.source_count !=
                      NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
            break;
        case AGXW_CDD_FB_PRED_GPU_DIRTY:
            matches = record->Page.gpu_dirty != 0u;
            break;
        default:
            return;
        }
        if (matches) {
            (*LikeCount)++;
            *LastPage = page_index;
        }
    }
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
        /* REFRESH FROM THE SOURCE ALIAS BEFORE READING THE MIRROR.
         *
         * This backing is a MIRROR of the allocation's real pages, and it is
         * only ever filled at MapScanout time or on a flip cache-hit, so a
         * reader that trusts it without refreshing sees structurally valid but
         * stale bytes -- the "executed counts green, panel byte-zero"
         * signature this driver has recorded repeatedly.
         *
         * CORRECTION (2026-08-17): an earlier version of this comment blamed
         * DCP for "never reporting a surface retired", citing get_or_map=19
         * against map_scanout=1.  That reading was wrong and cost real time.
         * A high get_or_map with a low map_scanout is the CACHE-HIT signature
         * -- the surface is already mapped and being reused, which is the
         * healthy case -- not a mapping failure.  Retirement counters
         * (DISPLAY_SCANOUT retirements=) are the field that actually answers
         * that question; read those before drawing conclusions here.
         *
         * Pull each page from record->Alias, the live VidMm alias holding the
         * pixels the compositor just wrote, before copying it out.  This is
         * the same gather the shadow path already uses, so it inherits its
         * ownership checks; a page it declines to refresh keeps the previous
         * mirror contents rather than failing the frame. */
        {
            /* Separate "the guard withheld the pixels" from "the source has
             * none": record why the refresh did or did not happen, sample the
             * alias itself, and sample the mirror we are about to read. */
            NTSTATUS refresh_status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, Allocation, page_index);

            if (!NT_SUCCESS(refresh_status)) {
                (VOID)InterlockedIncrement(&Adapter->AliasRefreshFailed);
            } else if (record->Page.gpu_dirty != 0u) {
                (VOID)InterlockedIncrement(&Adapter->AliasRefreshSkippedDirty);
            } else {
                (VOID)InterlockedIncrement(&Adapter->AliasRefreshOk);
            }
            if (record->Alias.Mdl != NULL &&
                AgxwDiagnosticsCaptureEnabled(Adapter)) {
                /* Bounded slot-1 window, NOT MmGetSystemAddressForMdlSafe:
                 * the "safe" call would leave a PERMANENT system mapping on
                 * this DISPLAYED PRIMARY's record MDL -- the exact MDL every
                 * CDD present must reserved-map -- and it goes stale on the
                 * next rebind.  This is a diagnostics-only sample, so a busy
                 * or refused window simply skips the sample. */
                PVOID sample_mapping = AgxwMemorySourceAliasMapLocked(
                    Adapter, &record->Alias, 1u);

                if (sample_mapping != NULL) {
                    const UCHAR *alias_bytes = (const UCHAR *)sample_mapping;
                    ULONG probe_or = 0u;
                    SIZE_T probe_index;

                    for (probe_index = 0u; probe_index < 128u; probe_index++)
                        probe_or |= alias_bytes[probe_index];
                    (VOID)InterlockedOr(&Adapter->AliasByteOr, (LONG)probe_or);
                    (VOID)InterlockedIncrement(&Adapter->AliasPagesSampled);
                    if (probe_or != 0u)
                        (VOID)InterlockedIncrement(&Adapter->AliasPagesNonZero);
                    AgxwMemorySourceAliasUnmapLocked(
                        Adapter, &record->Alias, sample_mapping, 1u);
                }
            }
            if (backing->CpuAddress != NULL &&
                AgxwDiagnosticsCaptureEnabled(Adapter)) {
                ULONG mirror_or = 0u;
                SIZE_T probe_index;
                const UCHAR *mirror = (const UCHAR *)backing->CpuAddress;

                for (probe_index = 0u; probe_index < 128u; probe_index++)
                    mirror_or |= mirror[probe_index];
                (VOID)InterlockedOr(
                    &Adapter->AliasMirrorByteOr, (LONG)mirror_or);
            }
        }

        KeFlushIoBuffers(backing->Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            (PUCHAR)Destination + copied,
            (const PUCHAR)backing->CpuAddress + page_offset,
            chunk);
        if (AgxwDiagnosticsCaptureEnabled(Adapter)) {
            /* v54: sample what this blit actually READ.  An all-zero scanout
             * buffer alone cannot distinguish "the compositor handed us a
             * black frame" from "we read pages nothing renders into"; this
             * does.  Bounded to a few words per 16-KiB page, but it is still
             * a read of every chunk of a 23 MiB frame. */
            const UCHAR *probe =
                (const UCHAR *)backing->CpuAddress + page_offset;
            SIZE_T probe_index;
            ULONG probe_or = 0u;

            for (probe_index = 0u;
                 probe_index < 64u && probe_index < chunk; probe_index++)
                probe_or |= probe[probe_index];
            if (chunk > 128u) {
                for (probe_index = chunk / 2u;
                     probe_index < (chunk / 2u) + 64u &&
                     probe_index < chunk; probe_index++)
                    probe_or |= probe[probe_index];
            }
            (VOID)InterlockedOr(
                &Adapter->CddCopySourceByteOr, (LONG)probe_or);
            (VOID)InterlockedIncrement(&Adapter->CddCopySourceChunks);
            if (probe_or != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddCopySourceNonZeroChunks);
            }
        }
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
    if (Span != NULL && Span->Mapping != NULL) {
        if (Span->IoSpaceMapping) {
            if (Span->MappingByteCount == 0u)
                KeBugCheckEx(
                    DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x4157583au, (ULONG_PTR)Span, 0u, 0u);
            MmUnmapIoSpace(Span->Mapping, Span->MappingByteCount);
        } else if (Span->Mdl != NULL) {
            MmUnmapLockedPages(Span->Mapping, Span->Mdl);
        }
    }
    if (Span != NULL)
        RtlZeroMemory(Span, sizeof(*Span));
    if (Storage != NULL)
        RtlZeroMemory(Storage, sizeof(*Storage));
}

/* Map at most one WDDM large page from the VidMm-owned local range. The range
 * has no permanent KMD alias; this temporary mapping exists only for a paging
 * transfer or fill and uses the allocation's declared cache class. */
static NTSTATUS AgxwMapLocalPhysicalSpanLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t PhysicalAddress,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    SIZE_T page_offset;
    SIZE_T maximum_bytes;
    SIZE_T page_count;
    SIZE_T mapping_bytes;
    PPFN_NUMBER pfns;
    SIZE_T index;
    PHYSICAL_ADDRESS mapping_physical;

    if (Adapter == NULL || Allocation == NULL || Storage == NULL ||
        Span == NULL || RequestedBytes == 0u)
        return STATUS_INVALID_PARAMETER;
    if (PhysicalAddress <
            Adapter->BackingPoolPartition.vidmm_local_base ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)RequestedBytes >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress ||
        agxw_backing_pool_local_physical(
            &Adapter->BackingPoolPartition,
            PhysicalAddress -
                Adapter->BackingPoolPartition.vidmm_local_base,
            (uint64_t)RequestedBytes, 1u, &PhysicalAddress) !=
            AGXW_BACKING_POOL_OK) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->LocalSegmentRangeRejects);
        return STATUS_INVALID_ADDRESS;
    }

    page_offset = (SIZE_T)(PhysicalAddress & (PAGE_SIZE - 1u));
    maximum_bytes =
        (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY * PAGE_SIZE - page_offset;
    if (RequestedBytes > maximum_bytes)
        RequestedBytes = maximum_bytes;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (page_count == 0u ||
        page_count > (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY)
        return STATUS_INVALID_ADDRESS;

    mapping_bytes = page_count * PAGE_SIZE;
    mapping_physical.QuadPart = (LONGLONG)(
        PhysicalAddress & ~(uint64_t)(PAGE_SIZE - 1u));
    RtlZeroMemory(Storage, sizeof(*Storage));
    RtlZeroMemory(Span, sizeof(*Span));
    Span->Mapping = MmMapIoSpaceEx(
        mapping_physical, mapping_bytes,
        Allocation->Plan.cached != 0u
            ? PAGE_READWRITE
            : PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (Span->Mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    MmInitializeMdl(&Storage->Mdl, Span->Mapping, (ULONG)mapping_bytes);
    Storage->Mdl.MdlFlags |=
        MDL_PAGES_LOCKED | MDL_MAPPED_TO_SYSTEM_VA;
    Storage->Mdl.MappedSystemVa = Span->Mapping;
    pfns = MmGetMdlPfnArray(&Storage->Mdl);
    for (index = 0u; index < page_count; index++) {
        uint64_t page_physical =
            (PhysicalAddress & ~(uint64_t)(PAGE_SIZE - 1u)) +
            (uint64_t)index * PAGE_SIZE;

        if (page_physical >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
            MmUnmapIoSpace(Span->Mapping, mapping_bytes);
            RtlZeroMemory(Span, sizeof(*Span));
            RtlZeroMemory(Storage, sizeof(*Storage));
            return STATUS_INVALID_ADDRESS;
        }
        pfns[index] = (PFN_NUMBER)(page_physical >> PAGE_SHIFT);
    }
    Span->Bytes = (PUCHAR)Span->Mapping + page_offset;
    Span->ByteCount = RequestedBytes;
    Span->MappingByteCount = mapping_bytes;
    Span->Mdl = &Storage->Mdl;
    Span->IoSpaceMapping = TRUE;
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (VOID)InterlockedIncrement64(
            &Adapter->LocalSegmentTransferMapCount);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMapLocalSpanLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t SegmentAddress, uint64_t AllocationOffset,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    uint64_t physical;

    if (Adapter == NULL || Allocation == NULL || Storage == NULL ||
        Span == NULL || RequestedBytes == 0u ||
        AllocationOffset >= Allocation->Plan.allocation_size ||
        (uint64_t)RequestedBytes >
            Allocation->Plan.allocation_size - AllocationOffset)
        return STATUS_INVALID_PARAMETER;
    if (agxw_backing_pool_local_transfer_physical(
            &Adapter->BackingPoolPartition, SegmentAddress,
            AllocationOffset, (uint64_t)RequestedBytes, &physical) !=
            AGXW_BACKING_POOL_OK) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->LocalSegmentRangeRejects);
        return STATUS_INVALID_ADDRESS;
    }
    return AgxwMapLocalPhysicalSpanLocked(
        Adapter, Allocation, physical, RequestedBytes, Storage, Span);
}

typedef struct _AGXW_CDD_APERTURE_BATCH {
    AGXW_ALLOCATION_SOURCE_ALIAS SourceAlias;
    AGXW_ALLOCATION_SOURCE_ALIAS DestinationAlias;
    PVOID SourceMapping;
    PVOID DestinationMapping;
    PUCHAR SourceBytes;
    PUCHAR DestinationBytes;
    SIZE_T ByteCount;
} AGXW_CDD_APERTURE_BATCH, *PAGXW_CDD_APERTURE_BATCH;

/* Build two run-sized MDLs from the already-preflighted aperture PFN ledger
 * and map them into adapter-lifetime reservations.  This is the fullscreen
 * CDD copy primitive: never allocate a system mapping here and never fall
 * back to the per-row mapper when either reservation is unavailable. */
static NTSTATUS AgxwCddMapApertureBatchLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Source,
    uint64_t SourceApertureOffset, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, SIZE_T RequestedBytes,
    PAGXW_CDD_APERTURE_BATCH Batch)
{
    uint64_t source_absolute;
    uint64_t destination_absolute;
    SIZE_T source_first_page;
    SIZE_T destination_first_page;
    SIZE_T source_page_offset;
    SIZE_T destination_page_offset;
    SIZE_T source_page_count;
    SIZE_T destination_page_count;
    SIZE_T capacity_pages;
    PPFN_NUMBER source_pfns;
    PPFN_NUMBER destination_pfns;
    SIZE_T index;

    if (Batch == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Batch, sizeof(*Batch));
    if (Adapter == NULL || Source == NULL || Destination == NULL ||
        RequestedBytes == 0u ||
        Adapter->AllocationSourceAliasBatchScratch == NULL ||
        Adapter->AllocationCddDestinationBatchScratch == NULL ||
        Adapter->AllocationSourceAliasBatchMdl == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL ||
        Adapter->AllocationSourceAliasBatchPageCapacity == 0u ||
        SourceApertureOffset > UINT64_MAX - RequestedBytes ||
        DestinationApertureOffset > UINT64_MAX - RequestedBytes)
        return STATUS_INSUFFICIENT_RESOURCES;

    source_absolute = SourceApertureOffset;
    destination_absolute = DestinationApertureOffset;
    source_first_page = (SIZE_T)(source_absolute / PAGE_SIZE);
    destination_first_page = (SIZE_T)(destination_absolute / PAGE_SIZE);
    source_page_offset = (SIZE_T)(source_absolute & (PAGE_SIZE - 1u));
    destination_page_offset =
        (SIZE_T)(destination_absolute & (PAGE_SIZE - 1u));
    Batch->ByteCount = agxw_cdd_batch_chunk(
        RequestedBytes, source_page_offset, destination_page_offset);
    if (Batch->ByteCount == 0u)
        return STATUS_INVALID_BUFFER_SIZE;
    source_page_count =
        (source_page_offset + Batch->ByteCount + PAGE_SIZE - 1u) /
        PAGE_SIZE;
    destination_page_count =
        (destination_page_offset + Batch->ByteCount + PAGE_SIZE - 1u) /
        PAGE_SIZE;
    capacity_pages =
        (SIZE_T)Adapter->AllocationSourceAliasBatchPageCapacity *
        NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
    if (source_page_count == 0u || destination_page_count == 0u ||
        source_page_count > capacity_pages ||
        destination_page_count > capacity_pages ||
        source_first_page > Adapter->AperturePageCount ||
        source_page_count > Adapter->AperturePageCount - source_first_page ||
        destination_first_page > Adapter->AperturePageCount ||
        destination_page_count >
            Adapter->AperturePageCount - destination_first_page)
        return STATUS_INVALID_ADDRESS;

    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchMdl, NULL,
        source_page_count * PAGE_SIZE);
    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchBackingMdl, NULL,
        destination_page_count * PAGE_SIZE);
    source_pfns = MmGetMdlPfnArray(
        Adapter->AllocationSourceAliasBatchMdl);
    destination_pfns = MmGetMdlPfnArray(
        Adapter->AllocationSourceAliasBatchBackingMdl);
    for (index = 0u; index < source_page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[source_first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
            return STATUS_INVALID_ADDRESS;
        source_pfns[index] = pfn;
    }
    for (index = 0u; index < destination_page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[destination_first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
            return STATUS_INVALID_ADDRESS;
        destination_pfns[index] = pfn;
    }
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags |= MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags |=
        MDL_PAGES_LOCKED;
    Batch->SourceAlias.Mdl = Adapter->AllocationSourceAliasBatchMdl;
    Batch->SourceAlias.CacheType =
        Source->Plan.cached != 0u ? MmCached : MmWriteCombined;
    Batch->DestinationAlias.Mdl =
        Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->DestinationAlias.CacheType =
        Destination->Plan.cached != 0u ? MmCached : MmWriteCombined;
    Batch->SourceMapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->SourceAlias, AGXW_SOURCE_ALIAS_BATCH_SLOT);
    if (Batch->SourceMapping == NULL)
        goto map_failed;
    Batch->DestinationMapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->DestinationAlias,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    if (Batch->DestinationMapping == NULL) {
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &Batch->SourceAlias, Batch->SourceMapping,
            AGXW_SOURCE_ALIAS_BATCH_SLOT);
        goto map_failed;
    }
    Batch->SourceBytes =
        (PUCHAR)Batch->SourceMapping + source_page_offset;
    Batch->DestinationBytes =
        (PUCHAR)Batch->DestinationMapping + destination_page_offset;
    return STATUS_SUCCESS;

map_failed:
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
    return STATUS_INSUFFICIENT_RESOURCES;
}

static VOID AgxwCddUnmapApertureBatchLocked(
    PAGXW_ADAPTER Adapter, PAGXW_CDD_APERTURE_BATCH Batch)
{
    if (Adapter == NULL || Batch == NULL ||
        Batch->SourceMapping == NULL ||
        Batch->DestinationMapping == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575838u, (ULONG_PTR)Adapter,
                     Batch != NULL ? (ULONG_PTR)Batch->SourceMapping : 0u,
                     Batch != NULL
                         ? (ULONG_PTR)Batch->DestinationMapping : 0u);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Batch->DestinationAlias, Batch->DestinationMapping,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Batch->SourceAlias, Batch->SourceMapping,
        AGXW_SOURCE_ALIAS_BATCH_SLOT);
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
}

typedef struct _AGXW_CDD_DESTINATION_BATCH {
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    PVOID Mapping;
    PUCHAR Bytes;
    SIZE_T ByteCount;
} AGXW_CDD_DESTINATION_BATCH, *PAGXW_CDD_DESTINATION_BATCH;

/* Map only the direct aperture destination.  CDD's measured transition source
 * exists solely at a GPU VA, so the two-aperture helper above cannot represent
 * it.  The PFNs still come from the same preflighted aperture ledger and use
 * the same adapter-lifetime destination reservation; no mapping allocation is
 * permitted here. */
static NTSTATUS AgxwCddMapApertureDestinationBatchLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t AllocationOffset,
    SIZE_T RequestedBytes, PAGXW_CDD_DESTINATION_BATCH Batch)
{
    uint64_t absolute;
    SIZE_T first_page;
    SIZE_T page_offset;
    SIZE_T page_count;
    SIZE_T capacity_pages;
    PPFN_NUMBER pfns;
    SIZE_T index;

    if (Batch == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Batch, sizeof(*Batch));
    if (Adapter == NULL || Destination == NULL || RequestedBytes == 0u ||
        Adapter->AllocationCddDestinationBatchScratch == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL ||
        Adapter->AllocationSourceAliasBatchPageCapacity == 0u ||
        AllocationOffset > Destination->Plan.allocation_size ||
        (uint64_t)RequestedBytes >
            Destination->Plan.allocation_size - AllocationOffset ||
        DestinationApertureOffset > UINT64_MAX - AllocationOffset)
        return STATUS_INVALID_PARAMETER;

    absolute = DestinationApertureOffset + AllocationOffset;
    first_page = (SIZE_T)(absolute / PAGE_SIZE);
    page_offset = (SIZE_T)(absolute & (PAGE_SIZE - 1u));
    if (RequestedBytes > MAXSIZE_T - page_offset ||
        page_offset + RequestedBytes > MAXSIZE_T - (PAGE_SIZE - 1u))
        return STATUS_INVALID_BUFFER_SIZE;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    capacity_pages =
        (SIZE_T)Adapter->AllocationSourceAliasBatchPageCapacity *
        NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
    if (page_count == 0u || page_count > capacity_pages ||
        first_page > Adapter->AperturePageCount ||
        page_count > Adapter->AperturePageCount - first_page)
        return STATUS_INVALID_ADDRESS;

    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchBackingMdl, NULL,
        page_count * PAGE_SIZE);
    pfns = MmGetMdlPfnArray(
        Adapter->AllocationSourceAliasBatchBackingMdl);
    for (index = 0u; index < page_count; index++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
            return STATUS_INVALID_ADDRESS;
        pfns[index] = pfn;
    }
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags |=
        MDL_PAGES_LOCKED;
    Batch->Alias.Mdl = Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->Alias.CacheType =
        Destination->Plan.cached != 0u ? MmCached : MmWriteCombined;
    Batch->Mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->Alias, AGXW_CDD_BATCH_DESTINATION_SLOT);
    if (Batch->Mapping == NULL) {
        Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        RtlZeroMemory(Batch, sizeof(*Batch));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Batch->Bytes = (PUCHAR)Batch->Mapping + page_offset;
    Batch->ByteCount = RequestedBytes;
    return STATUS_SUCCESS;
}

static VOID AgxwCddUnmapApertureDestinationBatchLocked(
    PAGXW_ADAPTER Adapter, PAGXW_CDD_DESTINATION_BATCH Batch)
{
    if (Adapter == NULL || Batch == NULL || Batch->Alias.Mdl == NULL ||
        Batch->Mapping == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575839u, (ULONG_PTR)Adapter,
                     Batch != NULL ? (ULONG_PTR)Batch->Mapping : 0u, 0u);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Batch->Alias, Batch->Mapping,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    Batch->Alias.Mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
}

/* Execute one fullscreen direct-aperture copy with a statically bounded
 * number of map/flush/unmap operations.  At 3024x1964 this is three batches
 * (six reserved mappings), versus the captured 1964 row pairs.  DeviceLock
 * still protects the PFN ledger, but it can no longer be held by an unbounded
 * page/row loop: oversize work is refused before the first write and a budget
 * overrun stops before the next batch. */
static NTSTATUS AgxwCddCopyLinearApertureLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Source,
    uint64_t SourceApertureOffset, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, SIZE_T ByteCount)
{
    struct agxw_cdd_linear_plan plan;
    LARGE_INTEGER frequency;
    LARGE_INTEGER start;
    SIZE_T completed = 0u;
    uint32_t batches = 0u;

    if (Adapter == NULL || Source == NULL || Destination == NULL ||
        ByteCount == 0u ||
        agxw_cdd_linear_plan_offsets(
            (uint64_t)ByteCount,
            (SIZE_T)(SourceApertureOffset & (PAGE_SIZE - 1u)),
            (SIZE_T)(DestinationApertureOffset & (PAGE_SIZE - 1u)),
            &plan) != 0)
        return STATUS_NOT_SUPPORTED;
    start = KeQueryPerformanceCounter(&frequency);
    if (start.QuadPart < 0 || frequency.QuadPart <= 0)
        return STATUS_DEVICE_NOT_READY;

    while (completed < ByteCount) {
        AGXW_CDD_APERTURE_BATCH batch;
        NTSTATUS status = AgxwCddMapApertureBatchLocked(
            Adapter, Source, SourceApertureOffset + completed,
            Destination, DestinationApertureOffset + completed,
            ByteCount - completed, &batch);

        if (!NT_SUCCESS(status))
            return status;
        /* A noncached/write-combined allocation has no dirty CPU cache lines
         * to rendezvous across CPUs.  Calling KeFlushIoBuffers for it was pure
         * global-IPI overhead and is exactly where the hardware capture sat.
         * Preserve the WDDM cache-ownership boundary for genuinely cached
         * allocations only. */
        if (Source->Plan.cached != 0u) {
        /* CLEAN THEN INVALIDATE, because this source was written by the GPU.
         *
         * KeFlushIoBuffers' second argument is ReadOperation: FALSE cleans CPU
         * writes out before a device READ, TRUE invalidates CPU state so the
         * CPU can see what the device WROTE. A CDD blt copies a surface the GPU
         * just rendered, so the CPU is the reader and only the invalidate can
         * discard stale lines. Cleaning alone leaves them, and the copy
         * faithfully propagates whatever the CPU already had cached.
         *
         * Measured 0.1.775 on the boot spinner: CDD_PRESENT entry=47 blt=47
         * accepted=47 executed=47 failures=0 with CDD_COPY_SOURCE byte_or=0x00
         * over every sampled chunk -- 47 successful copies of nothing.
         *
         * The clean is KEPT and ordered first rather than replaced. Invalidate
         * alone would discard any genuinely pending CPU write to this source;
         * clean-then-invalidate is correct whichever side wrote it last. */
            KeFlushIoBuffers(batch.SourceAlias.Mdl, FALSE, TRUE);
            KeFlushIoBuffers(batch.SourceAlias.Mdl, TRUE, TRUE);
        }
        if (Destination->Plan.cached != 0u)
            KeFlushIoBuffers(batch.DestinationAlias.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            batch.DestinationBytes, batch.SourceBytes, batch.ByteCount);
        if (Destination->Plan.cached != 0u)
            KeFlushIoBuffers(batch.DestinationAlias.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        completed += batch.ByteCount;
        batches++;
        AgxwCddUnmapApertureBatchLocked(Adapter, &batch);
        if (completed < ByteCount) {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);

            if (now.QuadPart < 0 ||
                agxw_cdd_qpc_budget_expired(
                    (uint64_t)start.QuadPart, (uint64_t)now.QuadPart,
                    (uint64_t)frequency.QuadPart,
                    AGXW_CDD_COPY_LOCK_BUDGET_US) != 0)
                return STATUS_IO_TIMEOUT;
        }
    }
    return batches == plan.batch_count ? STATUS_SUCCESS
                                       : STATUS_INVALID_DEVICE_STATE;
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

/*
 * STAGE 5 -- eviction transfer.
 *
 * VidMm may only evict an allocation if the driver can move its bytes, and it
 * only asks when EvictionSegmentSet is non-zero.  Those two must ship together:
 * a non-zero set with no transfer deadlocks paging, and a transfer with a zero
 * set is dead code.  Until now both were absent, so nothing could ever be
 * evicted from the aperture and the 1 GiB carveout simply filled and stayed
 * full (measured: 65175/65536 pages leased, 161 new lease failures in 50 s, a
 * client device destroyed every ~8 s as each failed create lost its device).
 *
 * The paging buffer is CPU-written scratch here -- we report
 * DXGK_PAGETABLEUPDATE_CPU_VIRTUAL and the GPU never executes it -- so the move
 * is performed synchronously with the CPU and consumes zero DMA bytes.  Only
 * aperture<->system is implemented, because those are the only two places an
 * allocation of ours can live; anything else is refused rather than reported as
 * a move that did not happen.
 */
static NTSTATUS AgxwPagingTransferSideBegin(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    UINT SegmentId, LARGE_INTEGER SegmentAddress, MDL *Mdl, UINT MdlOffset,
    SIZE_T TransferProgress, uint64_t AllocationOffset,
    SIZE_T RequestedBytes,
    PAGXW_CDD_ALIAS_MDL Storage, PAGXW_CDD_MAPPED_SPAN Span,
    PUCHAR *Bytes, SIZE_T *Available)
{
    *Bytes = NULL;
    *Available = 0u;

    if (SegmentId == 0u) {
        /* System memory: VidMm owns the MDL and it is already locked.  The
         * mapping belongs to the MDL, so it is not unmapped per chunk. */
        PUCHAR base;
        SIZE_T mdl_bytes;
        SIZE_T skip;

        if (Mdl == NULL)
            return STATUS_INVALID_PARAMETER;
        base = (PUCHAR)MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority);
        if (base == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        mdl_bytes = MmGetMdlByteCount(Mdl);
        skip = (SIZE_T)MdlOffset * PAGE_SIZE;
        if (skip > mdl_bytes || TransferProgress > mdl_bytes - skip)
            return STATUS_INVALID_ADDRESS;
        skip += TransferProgress;
        if (skip >= mdl_bytes)
            return STATUS_INVALID_ADDRESS;
        *Bytes = base + skip;
        *Available = mdl_bytes - skip;
        if (*Available > RequestedBytes)
            *Available = RequestedBytes;
        return STATUS_SUCCESS;
    }

    if (SegmentAddress.QuadPart < 0)
        return STATUS_NOT_SUPPORTED;

    if (SegmentId == AGXW_SEGMENT_LOCAL) {
        NTSTATUS status = AgxwMapLocalSpanLocked(
            Adapter, Allocation, (uint64_t)SegmentAddress.QuadPart,
            AllocationOffset, RequestedBytes, Storage, Span);

        if (!NT_SUCCESS(status))
            return status;
        *Bytes = Span->Bytes;
        *Available = Span->ByteCount;
        return STATUS_SUCCESS;
    }

    if (SegmentId != AGXW_SEGMENT_APERTURE)
        return STATUS_NOT_SUPPORTED;

    {
        NTSTATUS status = AgxwCddMapSpanLocked(
            Adapter, Allocation, (uint64_t)SegmentAddress.QuadPart,
            AllocationOffset, RequestedBytes, Storage, Span);

        if (!NT_SUCCESS(status))
            return status;
        *Bytes = Span->Bytes;
        *Available = Span->ByteCount;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingTransferLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    AGXW_ALLOCATION *allocation;
    SIZE_T moved = 0u;
    SIZE_T total;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Args == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    total = Args->Transfer.TransferSize;
    if (total == 0u)
        return STATUS_SUCCESS;
    /* Same segment on both sides moves nothing and is not a legal request. */
    if (Args->Transfer.Source.SegmentId ==
        Args->Transfer.Destination.SegmentId)
        return STATUS_NOT_SUPPORTED;

    allocation = AgxwAllocationFromDriverHandle(
        Args->Transfer.hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if ((uint64_t)Args->Transfer.TransferOffset >
            allocation->Plan.allocation_size ||
        (uint64_t)total >
            allocation->Plan.allocation_size -
                (uint64_t)Args->Transfer.TransferOffset) {
        return STATUS_INVALID_ADDRESS;
    }

    /* A CPU-inaccessible DEFAULT resource may retain completed GPU bytes in
     * native backing across submissions.  Eviction is the boundary where
     * VidMm consumes the aperture/system backing again, so publish only the
     * affected dirty native pages immediately before an aperture->system
     * transfer.  Normal rendering never enters this path; readback through a
     * GPU copy targets a CPU-visible staging allocation whose completion is
     * already published eagerly. */
    if (Args->Transfer.Source.SegmentId != 0u) {
        if (InterlockedCompareExchange(
                &allocation->SubmissionReferenceCount, 0, 0) != 0) {
            if (Args->Transfer.Source.SegmentId == AGXW_SEGMENT_LOCAL &&
                AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->LocalSegmentTransferBusyRejects);
            return STATUS_DEVICE_BUSY;
        }
    }
    if (Args->Transfer.Source.SegmentId == AGXW_SEGMENT_APERTURE) {
        SIZE_T first_page =
            (SIZE_T)((uint64_t)Args->Transfer.TransferOffset /
                     NTASI_AGX_BO_UAT_PAGE_SIZE);
        uint64_t transfer_end =
            (uint64_t)Args->Transfer.TransferOffset + (uint64_t)total;
        SIZE_T end_page = transfer_end == 0u ? 0u : (SIZE_T)(
            1u + (transfer_end - 1u) / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T page_index;

        if (end_page > allocation->ShadowPageCount)
            return STATUS_INVALID_ADDRESS;
        for (page_index = first_page; page_index < end_page; page_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                AgxwMemoryFallbackAtLocked(allocation, page_index);

            if (record == NULL || record->Page.gpu_dirty == 0u)
                continue;
            status = AgxwMemoryCopyShadowToSourcePageLocked(
                Adapter, allocation, page_index);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationShadowSyncFailures);
                return status;
            }
        }
    }

    while (moved < total) {
        AGXW_CDD_ALIAS_MDL source_storage;
        AGXW_CDD_ALIAS_MDL destination_storage;
        AGXW_CDD_MAPPED_SPAN source_span;
        AGXW_CDD_MAPPED_SPAN destination_span;
        PUCHAR source_bytes = NULL;
        PUCHAR destination_bytes = NULL;
        SIZE_T source_available = 0u;
        SIZE_T destination_available = 0u;
        SIZE_T chunk = total - moved;
        uint64_t offset = (uint64_t)Args->Transfer.TransferOffset + moved;

        RtlZeroMemory(&source_storage, sizeof(source_storage));
        RtlZeroMemory(&destination_storage, sizeof(destination_storage));
        RtlZeroMemory(&source_span, sizeof(source_span));
        RtlZeroMemory(&destination_span, sizeof(destination_span));

        status = AgxwPagingTransferSideBegin(
            Adapter, allocation, Args->Transfer.Source.SegmentId,
            Args->Transfer.Source.SegmentAddress,
            Args->Transfer.Source.pMdl, Args->Transfer.MdlOffset,
            moved, offset, chunk, &source_storage, &source_span,
            &source_bytes, &source_available);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwPagingTransferSideBegin(
            Adapter, allocation, Args->Transfer.Destination.SegmentId,
            Args->Transfer.Destination.SegmentAddress,
            Args->Transfer.Destination.pMdl, Args->Transfer.MdlOffset,
            moved, offset, chunk, &destination_storage, &destination_span,
            &destination_bytes, &destination_available);
        if (!NT_SUCCESS(status)) {
            AgxwCddUnmapSpan(&source_storage, &source_span);
            break;
        }
        if (chunk > source_available)
            chunk = source_available;
        if (chunk > destination_available)
            chunk = destination_available;
        if (chunk == 0u) {
            AgxwCddUnmapSpan(&destination_storage, &destination_span);
            AgxwCddUnmapSpan(&source_storage, &source_span);
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        if (allocation->Plan.cached != 0u &&
            Args->Transfer.Source.SegmentId != 0u) {
            KeFlushIoBuffers(source_span.Mdl, FALSE, TRUE);
            KeFlushIoBuffers(source_span.Mdl, TRUE, TRUE);
        }
        if (allocation->Plan.cached != 0u &&
            Args->Transfer.Destination.SegmentId != 0u)
            KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(destination_bytes, source_bytes, chunk);
        if (allocation->Plan.cached != 0u &&
            Args->Transfer.Destination.SegmentId != 0u)
            KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&destination_storage, &destination_span);
        AgxwCddUnmapSpan(&source_storage, &source_span);
        moved += chunk;
    }
    if (NT_SUCCESS(status))
        (VOID)InterlockedAdd64(
            &Adapter->PagingTransferBytes, (LONG64)moved);
    else
        (VOID)InterlockedExchange(
            &Adapter->PagingTransferLastStatus, (LONG)status);
    (VOID)InterlockedIncrement(&Adapter->PagingTransferCount);
    if (NT_SUCCESS(status) && AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (Args->Transfer.Source.SegmentId == AGXW_SEGMENT_LOCAL)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferOutBytes, (LONG64)moved);
        if (Args->Transfer.Destination.SegmentId == AGXW_SEGMENT_LOCAL)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferInBytes, (LONG64)moved);
    }
    return status;
}

typedef struct _AGXW_PAGING_VIRTUAL_WALK_CONTEXT {
    PAGXW_ADAPTER Adapter;
    uint32_t VmId;
} AGXW_PAGING_VIRTUAL_WALK_CONTEXT,
    *PAGXW_PAGING_VIRTUAL_WALK_CONTEXT;

enum agxw_paging_virtual_backing_kind {
    AGXW_PAGING_VIRTUAL_BACKING_LOCAL = 1,
    AGXW_PAGING_VIRTUAL_BACKING_SHADOW = 2,
    AGXW_PAGING_VIRTUAL_BACKING_DIRECT = 3,
};

typedef struct _AGXW_PAGING_VIRTUAL_SIDE {
    enum agxw_paging_virtual_backing_kind Kind;
    uint64_t PhysicalAddress;
    PAGXW_ALLOCATION_FALLBACK_RECORD Shadow;
} AGXW_PAGING_VIRTUAL_SIDE, *PAGXW_PAGING_VIRTUAL_SIDE;

typedef struct _AGXW_PAGING_VIRTUAL_MAPPING {
    AGXW_CDD_ALIAS_MDL Storage;
    AGXW_CDD_MAPPED_SPAN Span;
    PUCHAR Bytes;
    SIZE_T ByteCount;
    PAGXW_ALLOCATION_FALLBACK_RECORD Shadow;
    BOOLEAN Write;
} AGXW_PAGING_VIRTUAL_MAPPING, *PAGXW_PAGING_VIRTUAL_MAPPING;

/* BuildPagingBuffer holds DeviceLock, so every page-table CPU twin and TTBAT
 * slot stays live while this reader is in use. Keep the same authenticated
 * read boundary as SubmitCommandVirtual: TTBAT comes from its stamped _CRS
 * aperture and descendants only from the exact VM's retained UAT pages. */
static int AgxwMemoryPagingVirtualRead64(
    void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    PAGXW_PAGING_VIRTUAL_WALK_CONTEXT context =
        (PAGXW_PAGING_VIRTUAL_WALK_CONTEXT)Context;
    PAGXW_ADAPTER adapter = context != NULL ? context->Adapter : NULL;
    const struct ntasi_agx_resource_range *ttbs;
    uint64_t cpu_cookie = 0u;
    uint64_t offset;

    if (adapter == NULL || Value == NULL)
        return -1;
    if (adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS] != NULL) {
        ttbs = &adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS];
        if (ttbs->start != 0u && PhysicalAddress >= ttbs->start) {
            offset = PhysicalAddress - ttbs->start;
            if (offset <= ttbs->length &&
                sizeof(*Value) <= ttbs->length - offset) {
                KeMemoryBarrier();
                RtlCopyMemory(
                    Value,
                    (const UCHAR *)adapter->ApertureBases[
                        NTASI_AGX_RESOURCE_TTBS] + (SIZE_T)offset,
                    sizeof(*Value));
                KeMemoryBarrier();
                return 0;
            }
        }
    }
    if (!AgxwResolveUserUatCpuSpanLocked(
            adapter, context->VmId, PhysicalAddress,
            sizeof(*Value), &cpu_cookie) &&
        !AgxwResolveGpuReadbackCpuSpanLocked(
            adapter, PhysicalAddress, sizeof(*Value), &cpu_cookie))
        return -1;
    KeMemoryBarrier();
    RtlCopyMemory(Value, (const void *)(ULONG_PTR)cpu_cookie, sizeof(*Value));
    KeMemoryBarrier();
    return 0;
}

static NTSTATUS AgxwMemoryPagingVirtualWalkLocked(
    PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t VirtualAddress,
    uint8_t RequiredPermissions,
    struct ntasi_agx_uat_walk_cache *WalkCache,
    uint64_t *PhysicalAddress)
{
    AGXW_PAGING_VIRTUAL_WALK_CONTEXT context;
    const struct ntasi_agx_resource_range *ttbs;
    uint64_t leaf = 0u;
    int result;

    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (Adapter == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT || VirtualAddress == 0u ||
        PhysicalAddress == NULL)
        return STATUS_INVALID_PARAMETER;
    ttbs = &Adapter->ResourceInventory.ranges[
        NTASI_AGX_RESOURCE_TTBS];
    if (ttbs->start == 0u ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS] == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    context.Adapter = Adapter;
    context.VmId = VmId;
    result = ntasi_agx_uat_walk_cached(
        &ntasi_agx_uat_params_g13g14,
        AgxwMemoryPagingVirtualRead64, &context,
        ttbs->start, VmId, VirtualAddress, WalkCache,
        PhysicalAddress, &leaf);
    if (result != NTASI_AGX_UAT_OK || *PhysicalAddress == 0u ||
        *PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT)
        return STATUS_INVALID_ADDRESS;
    if ((ntasi_agx_uat_perm_gpu(leaf) & RequiredPermissions) !=
        RequiredPermissions)
        return STATUS_ACCESS_DENIED;
    return STATUS_SUCCESS;
}

/* The rootless counterpart of AgxwMemoryPagingVirtualWalkLocked. The paging
 * context owns real page tables -- the driver wrote every one of their PTEs in
 * UPDATE_PAGE_TABLE -- it simply has no TTBAT slot to look a root up in. Walk
 * from the root those same transactions published for the process. The reader
 * is unchanged and still admits only retained hardware table twins, so this
 * widens the address authority without widening what memory can be read. */
static NTSTATUS AgxwMemoryPagingVirtualWalkRootLocked(
    PAGXW_ADAPTER Adapter, uint64_t RootPhysical, uint64_t VirtualAddress,
    uint8_t RequiredPermissions, uint64_t *PhysicalAddress)
{
    AGXW_PAGING_VIRTUAL_WALK_CONTEXT context;
    uint64_t leaf = 0u;
    int result;

    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (Adapter == NULL || RootPhysical == 0u || VirtualAddress == 0u ||
        PhysicalAddress == NULL)
        return STATUS_INVALID_PARAMETER;
    context.Adapter = Adapter;
    context.VmId = 0u;
    result = ntasi_agx_uat_walk_root(
        &ntasi_agx_uat_params_g13g14,
        AgxwMemoryPagingVirtualRead64, &context,
        RootPhysical, VirtualAddress, PhysicalAddress, &leaf);
    if (result != NTASI_AGX_UAT_OK || *PhysicalAddress == 0u ||
        *PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        *PhysicalAddress = 0u;
        return STATUS_INVALID_ADDRESS;
    }
    if ((ntasi_agx_uat_perm_gpu(leaf) & RequiredPermissions) !=
        RequiredPermissions) {
        *PhysicalAddress = 0u;
        return STATUS_ACCESS_DENIED;
    }
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwMemoryPagingVirtualRangeIsUser(
    uint64_t VirtualAddress, uint64_t Size)
{
    uint64_t first_page;
    uint64_t end;
    uint64_t page_end;

    if (VirtualAddress == 0u || Size == 0u ||
        VirtualAddress > UINT64_MAX - Size)
        return FALSE;
    first_page = VirtualAddress &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    end = VirtualAddress + Size;
    if (end > UINT64_MAX -
                  (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u))
        return FALSE;
    page_end = (end + AGXW_DIRECT_BINDING_PAGE_SIZE - 1u) &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    return page_end > first_page &&
           agxw_va_range_is_user(
               first_page, page_end - first_page) != 0;
}

/* Map a direct system-memory leaf only after the exact process/allocation UAT
 * and direct-binding registries have both authenticated its physical address.
 * This is not an arbitrary physical mapper. */
static NTSTATUS AgxwMapPagingDirectPhysicalSpanLocked(
    const AGXW_ALLOCATION *Allocation, uint64_t PhysicalAddress,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    SIZE_T page_offset;
    SIZE_T page_count;
    SIZE_T maximum_bytes;
    PPFN_NUMBER pfns;
    SIZE_T index;

    if (Allocation == NULL || Storage == NULL || Span == NULL ||
        RequestedBytes == 0u || PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)RequestedBytes >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress)
        return STATUS_INVALID_PARAMETER;
    page_offset = (SIZE_T)(PhysicalAddress & (PAGE_SIZE - 1u));
    maximum_bytes =
        (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY * PAGE_SIZE - page_offset;
    if (RequestedBytes > maximum_bytes)
        RequestedBytes = maximum_bytes;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (page_count == 0u ||
        page_count > (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY)
        return STATUS_INVALID_ADDRESS;

    RtlZeroMemory(Storage, sizeof(*Storage));
    RtlZeroMemory(Span, sizeof(*Span));
    MmInitializeMdl(
        &Storage->Mdl, NULL, (ULONG)(page_count * PAGE_SIZE));
    Storage->Mdl.MdlFlags |= MDL_PAGES_LOCKED;
    pfns = MmGetMdlPfnArray(&Storage->Mdl);
    for (index = 0u; index < page_count; index++) {
        uint64_t page_physical =
            (PhysicalAddress & ~(uint64_t)(PAGE_SIZE - 1u)) +
            (uint64_t)index * PAGE_SIZE;

        if (page_physical >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
            RtlZeroMemory(Storage, sizeof(*Storage));
            return STATUS_INVALID_ADDRESS;
        }
        pfns[index] = (PFN_NUMBER)(page_physical >> PAGE_SHIFT);
    }
    Span->Mapping = MmMapLockedPagesSpecifyCache(
        &Storage->Mdl, KernelMode,
        Allocation->Plan.cached != 0u ? MmCached : MmWriteCombined,
        NULL, FALSE, NormalPagePriority | MdlMappingNoExecute);
    if (Span->Mapping == NULL) {
        RtlZeroMemory(Storage, sizeof(*Storage));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Span->Bytes = (PUCHAR)Span->Mapping + page_offset;
    Span->ByteCount = RequestedBytes;
    Span->Mdl = &Storage->Mdl;
    return STATUS_SUCCESS;
}

/* Virtual-paging side-resolution refusal codes. 0.1.847 proved the transfer is
 * now entered and refused internally (operation 8, STATUS_NOT_FOUND, detail 0),
 * so the remaining question is purely which side and which step came up empty.
 * Encode both. Stays below 161 so AgxwUpdatePageTable's "keep the deeper
 * detail" thresholds cannot mistake it for a page-table code. */
#define AGXW_PAGING_DETAIL_SIDE_BASE 130
#define AGXW_PAGING_DETAIL_SIDE_SYSTEM 8

enum agxw_paging_side_step {
    AGXW_PAGING_SIDE_STEP_WALK = 1,
    AGXW_PAGING_SIDE_STEP_BINDING = 2,
    AGXW_PAGING_SIDE_STEP_IDENTITY = 3,
    AGXW_PAGING_SIDE_STEP_PARTITION = 4,
    AGXW_PAGING_SIDE_STEP_SHADOW_ABSENT = 5,
    AGXW_PAGING_SIDE_STEP_SHADOW_RECORD = 6,
    AGXW_PAGING_SIDE_STEP_ADDRESS = 7,
};

static NTSTATUS AgxwPagingSideRefuse(
    PAGXW_ADAPTER Adapter, BOOLEAN Local,
    enum agxw_paging_side_step Step, NTSTATUS Status)
{
    if (Adapter != NULL)
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            (LONG)(AGXW_PAGING_DETAIL_SIDE_BASE +
                   (Local ? 0 : AGXW_PAGING_DETAIL_SIDE_SYSTEM) +
                   (int)Step));
    return Status;
}

static NTSTATUS AgxwMemoryPagingVirtualResolveSideLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    HANDLE ProcessHandle, uint32_t VmId, HANDLE AllocationHandle,
    uint64_t VirtualAddress, uint64_t AllocationPageOffset,
    BOOLEAN Local, uint8_t RequiredPermissions,
    struct ntasi_agx_uat_walk_cache *WalkCache,
    uint64_t *LocalPhysicalBase,
    BOOLEAN *LocalPhysicalBaseValid, PAGXW_PAGING_VIRTUAL_SIDE Side)
{
    enum agxw_direct_cache_class cache_class =
        AGXW_DIRECT_CACHE_UNKNOWN;
    enum agxw_direct_cache_class expected_class;
    AGXW_ALLOCATION *shadow_allocation = NULL;
    SIZE_T shadow_page = 0u;
    uint64_t physical = 0u;
    uint64_t registered_physical = 0u;
    BOOLEAN rootless = (VmId == 0u);
    BOOLEAN walked = FALSE;
    NTSTATUS status;

    /* VmId 0 is lawful here and is in fact the only shape this hardware ever
     * produces: VidMm issues every virtual paging operation from the
     * adapter-global paging context, which has no user UAT root (0.1.846
     * measured AgxwVaClsCompanion=0 against AgxwVaClsGlobal=5676).  With no
     * root to walk, the allocation itself is the address authority -- exactly
     * as it already is for the hardware-proven VIRTUAL_FILL path. */
    if (Adapter == NULL || Allocation == NULL || ProcessHandle == NULL ||
        VmId >= AGXW_VM_CONTEXT_COUNT ||
        AllocationHandle == NULL || VirtualAddress == 0u ||
        LocalPhysicalBase == NULL || LocalPhysicalBaseValid == NULL ||
        Side == NULL ||
        (VirtualAddress & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        (AllocationPageOffset &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Side, sizeof(*Side));
    expected_class = Allocation->Plan.cached != 0u
                         ? AGXW_DIRECT_CACHE_WRITEBACK
                         : AGXW_DIRECT_CACHE_WRITECOMBINED;
    if (!rootless) {
        status = AgxwMemoryPagingVirtualWalkLocked(
            Adapter, VmId, VirtualAddress, RequiredPermissions,
            WalkCache, &physical);
        if (!NT_SUCCESS(status))
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_WALK, status);
        if ((physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_WALK,
                STATUS_INVALID_ADDRESS);
        walked = TRUE;
    } else {
        /* 0.1.848 named the remaining failure exactly: system side, shadow
         * absent. An eviction destination is plain VidMm system memory that no
         * shadow record and no direct binding describes -- only the PTE the
         * preceding UPDATE_PAGE_TABLE wrote does. That PTE is reachable: the
         * paging context has no TTBAT slot but it does have a published root.
         * Walk it. The binding and shadow paths below stay as corroboration,
         * and as the fallback for a process whose root is not yet published. */
        uint64_t root_physical = 0u;

        if (AgxwProcessPagingRootLocked(
                Adapter, ProcessHandle, &root_physical)) {
            status = AgxwMemoryPagingVirtualWalkRootLocked(
                Adapter, root_physical, VirtualAddress,
                RequiredPermissions, &physical);
            if (NT_SUCCESS(status)) {
                if ((physical &
                     (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
                    return AgxwPagingSideRefuse(
                        Adapter, Local, AGXW_PAGING_SIDE_STEP_WALK,
                        STATUS_INVALID_ADDRESS);
                walked = TRUE;
            } else {
                physical = 0u;
            }
        }
    }

    if (Local) {
        status = AgxwDirectBindingResolveAllocationLocked(
            Adapter, ProcessHandle, AllocationHandle, VirtualAddress,
            &registered_physical, &cache_class);
        if (!NT_SUCCESS(status))
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_BINDING, status);
        /* The registry entry is authenticated against the allocation's own
         * binding cookie and generation, so it is the same authority the fill
         * path already trusts.  When a root existed the two must agree; when it
         * did not, this IS the resolution. */
        if (!walked) {
            physical = registered_physical;
            if (physical == 0u ||
                (physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
                return AgxwPagingSideRefuse(
                    Adapter, Local, AGXW_PAGING_SIDE_STEP_ADDRESS,
                    STATUS_INVALID_ADDRESS);
        }
        if (registered_physical != physical ||
            cache_class != expected_class ||
            physical < AllocationPageOffset)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
        if (!*LocalPhysicalBaseValid) {
            uint64_t allocation_physical = 0u;

            *LocalPhysicalBase = physical - AllocationPageOffset;
            if (*LocalPhysicalBase <
                    Adapter->BackingPoolPartition.vidmm_local_base ||
                agxw_backing_pool_local_physical(
                    &Adapter->BackingPoolPartition,
                    *LocalPhysicalBase -
                        Adapter->BackingPoolPartition.vidmm_local_base,
                    Allocation->Plan.allocation_size,
                    AGXW_DIRECT_BINDING_PAGE_SIZE,
                    &allocation_physical) != AGXW_BACKING_POOL_OK ||
                allocation_physical != *LocalPhysicalBase)
                return AgxwPagingSideRefuse(
                    Adapter, Local, AGXW_PAGING_SIDE_STEP_PARTITION,
                    STATUS_INVALID_ADDRESS);
            *LocalPhysicalBaseValid = TRUE;
        } else if (*LocalPhysicalBase >
                       UINT64_MAX - AllocationPageOffset ||
                   physical != *LocalPhysicalBase + AllocationPageOffset) {
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
        }
        if (physical < Adapter->BackingPoolPartition.vidmm_local_base ||
            agxw_backing_pool_local_physical(
                &Adapter->BackingPoolPartition,
                physical -
                    Adapter->BackingPoolPartition.vidmm_local_base,
                AGXW_DIRECT_BINDING_PAGE_SIZE,
                AGXW_DIRECT_BINDING_PAGE_SIZE,
                &registered_physical) != AGXW_BACKING_POOL_OK ||
            registered_physical != physical)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_PARTITION,
                STATUS_INVALID_ADDRESS);
        Side->Kind = AGXW_PAGING_VIRTUAL_BACKING_LOCAL;
        Side->PhysicalAddress = physical;
        return STATUS_SUCCESS;
    }

    if (!walked) {
        /* No page-table root was available, so fall back to deriving the system
         * location from the allocation: both aliases name the same allocation
         * at the same offset, and the validation below already required the
         * walked address to agree with that record.  This cannot describe an
         * eviction destination -- plain VidMm system memory the allocation has
         * never owned -- which is exactly why the walk above exists. */
        SIZE_T rootless_page = (SIZE_T)(
            AllocationPageOffset / AGXW_DIRECT_BINDING_PAGE_SIZE);
        PAGXW_ALLOCATION_FALLBACK_RECORD rootless_record =
            AgxwMemoryFallbackAtLocked(Allocation, rootless_page);

        if (rootless_record != NULL &&
            rootless_record->Backing.PhysicalPages != NULL) {
            physical = rootless_record->Backing.PhysicalPages[0];
        } else {
            status = AgxwDirectBindingResolveAllocationLocked(
                Adapter, ProcessHandle, AllocationHandle, VirtualAddress,
                &registered_physical, &cache_class);
            if (!NT_SUCCESS(status))
                return AgxwPagingSideRefuse(
                    Adapter, Local,
                    AGXW_PAGING_SIDE_STEP_SHADOW_ABSENT, status);
            if (cache_class != expected_class)
                return AgxwPagingSideRefuse(
                    Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                    STATUS_INVALID_DEVICE_STATE);
            physical = registered_physical;
        }
        if (physical == 0u ||
            (physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_ADDRESS,
                STATUS_INVALID_ADDRESS);
    }

    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, physical, &shadow_allocation, &shadow_page);
    if (NT_SUCCESS(status)) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record;

        if (shadow_allocation != Allocation ||
            shadow_page != (SIZE_T)(
                AllocationPageOffset / AGXW_DIRECT_BINDING_PAGE_SIZE))
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
        record = AgxwMemoryFallbackAtLocked(Allocation, shadow_page);
        if (record == NULL || record->State != 2u ||
            record->Allocation != Allocation ||
            record->PageIndex != shadow_page ||
            record->Page.bound == 0u ||
            record->Page.source_count !=
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.Mdl == NULL ||
            record->Backing.PhysicalPages == NULL ||
            record->Backing.PhysicalPages[0] != physical ||
            record->Alias.Mdl == NULL)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_SHADOW_RECORD,
                STATUS_INVALID_DEVICE_STATE);
        Side->Kind = AGXW_PAGING_VIRTUAL_BACKING_SHADOW;
        Side->PhysicalAddress = physical;
        Side->Shadow = record;
        return STATUS_SUCCESS;
    }
    if (status != STATUS_NOT_FOUND)
        return AgxwPagingSideRefuse(
            Adapter, Local, AGXW_PAGING_SIDE_STEP_SHADOW_RECORD, status);

    status = AgxwDirectBindingResolveAllocationLocked(
        Adapter, ProcessHandle, AllocationHandle, VirtualAddress,
        &registered_physical, &cache_class);
    if (NT_SUCCESS(status)) {
        if (registered_physical != physical ||
            cache_class != expected_class)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
    } else if (!walked || status != STATUS_NOT_FOUND) {
        return AgxwPagingSideRefuse(
            Adapter, Local, AGXW_PAGING_SIDE_STEP_BINDING, status);
    }
    /* A walked leaf with no registry entry is the normal shape of an eviction
     * destination, not an error: VidMm hands the driver plain system memory the
     * allocation has never owned, so neither a shadow record nor a direct
     * binding can describe it. 0.1.849 proved the walk itself is sound -- it
     * runs over page tables this driver exclusively owns under DeviceLock,
     * rooted at a physical address the driver published, through a reader that
     * admits only retained hardware table twins -- so the PTE is the authority
     * and a registry hit is corroboration when available, not a precondition.
     * Requiring one refused a must-succeed transfer and froze DWM (0.1.850,
     * operation 8, STATUS_NOT_FOUND, detail 140). The partition check below is
     * the one rule that still must hold: a system side may never name AGBP
     * local memory. */
    if (physical >= Adapter->BackingPoolPartition.vidmm_local_base &&
        physical - Adapter->BackingPoolPartition.vidmm_local_base <
            Adapter->BackingPoolPartition.vidmm_local_size)
        return AgxwPagingSideRefuse(
            Adapter, Local, AGXW_PAGING_SIDE_STEP_PARTITION,
            STATUS_INVALID_DEVICE_STATE);
    Side->Kind = AGXW_PAGING_VIRTUAL_BACKING_DIRECT;
    Side->PhysicalAddress = physical;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMemoryPagingVirtualMapSideLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    const AGXW_PAGING_VIRTUAL_SIDE *Side, SIZE_T PageOffset,
    SIZE_T RequestedBytes, BOOLEAN Write,
    PAGXW_PAGING_VIRTUAL_MAPPING Mapping)
{
    NTSTATUS status;

    if (Adapter == NULL || Allocation == NULL || Side == NULL ||
        Mapping == NULL || RequestedBytes == 0u ||
        PageOffset >= AGXW_DIRECT_BINDING_PAGE_SIZE ||
        RequestedBytes > AGXW_DIRECT_BINDING_PAGE_SIZE - PageOffset)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Mapping, sizeof(*Mapping));
    Mapping->Write = Write;
    if (Side->Kind == AGXW_PAGING_VIRTUAL_BACKING_SHADOW) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = Side->Shadow;

        if (record == NULL || record->Allocation != Allocation)
            return STATUS_INVALID_DEVICE_STATE;
        /* Refresh CPU-authored system pages before reading or partially
         * overwriting the native shadow. A GPU-dirty shadow is already the
         * authoritative system-location image and intentionally skips gather. */
        status = AgxwMemoryCopySourceToShadowPageLocked(
            Adapter, Allocation, record->PageIndex);
        if (!NT_SUCCESS(status))
            return status;
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        Mapping->Bytes =
            (PUCHAR)record->Backing.CpuAddress + PageOffset;
        Mapping->ByteCount = RequestedBytes;
        Mapping->Shadow = record;
        return STATUS_SUCCESS;
    }
    if (Side->Kind == AGXW_PAGING_VIRTUAL_BACKING_LOCAL) {
        status = AgxwMapLocalPhysicalSpanLocked(
            Adapter, Allocation, Side->PhysicalAddress + PageOffset,
            RequestedBytes, &Mapping->Storage, &Mapping->Span);
    } else if (Side->Kind == AGXW_PAGING_VIRTUAL_BACKING_DIRECT) {
        status = AgxwMapPagingDirectPhysicalSpanLocked(
            Allocation, Side->PhysicalAddress + PageOffset,
            RequestedBytes, &Mapping->Storage, &Mapping->Span);
    } else {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!NT_SUCCESS(status))
        return status;
    if (Allocation->Plan.cached != 0u && !Write)
        KeFlushIoBuffers(Mapping->Span.Mdl, FALSE, TRUE);
    if (Allocation->Plan.cached != 0u)
        KeFlushIoBuffers(Mapping->Span.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    Mapping->Bytes = Mapping->Span.Bytes;
    Mapping->ByteCount = Mapping->Span.ByteCount;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMemoryPagingVirtualUnmapSideLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    PAGXW_PAGING_VIRTUAL_MAPPING Mapping)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Allocation == NULL || Mapping == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Mapping->Write && Mapping->Shadow != NULL) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = Mapping->Shadow;

        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        status = AgxwMemoryCopyShadowBytesToSourcePageLocked(
            Adapter, Allocation, record->PageIndex);
        if (NT_SUCCESS(status) && record->Page.gpu_dirty != 0u) {
            if (ntasi_agx_bo_shadow_complete_copy_out(&record->Page) !=
                NTASI_AGX_BO_BACKING_OK) {
                status = STATUS_INVALID_DEVICE_STATE;
            } else {
                (VOID)InterlockedDecrement(
                    &Adapter->AllocationShadowDirtyPages);
            }
        }
    } else if (Mapping->Write && Mapping->Span.Mdl != NULL) {
        if (Allocation->Plan.cached != 0u)
            KeFlushIoBuffers(Mapping->Span.Mdl, FALSE, TRUE);
        else
            KeFlushWriteBuffer();
        KeMemoryBarrier();
    }
    AgxwCddUnmapSpan(&Mapping->Storage, &Mapping->Span);
    RtlZeroMemory(Mapping, sizeof(*Mapping));
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingTransferVirtualLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, uint32_t VmId,
    const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *Transfer)
{
    PAGXW_ALLOCATION allocation;
    uint64_t allocation_end;
    uint64_t source_local_base = 0u;
    uint64_t destination_local_base = 0u;
    BOOLEAN source_local_base_valid = FALSE;
    BOOLEAN destination_local_base_valid = FALSE;
    BOOLEAN source_local;
    BOOLEAN destination_local;
    BOOLEAN identical_local = FALSE;
    struct ntasi_agx_uat_walk_cache walk_cache;
    uint64_t completed;
    NTSTATUS status = STATUS_SUCCESS;

    /* VmId 0 means the caller is the rootless adapter-global paging context.
     * That is the normal case on this hardware; see the side resolver. */
    if (Adapter == NULL || ProcessHandle == NULL ||
        VmId >= AGXW_VM_CONTEXT_COUNT || Transfer == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Transfer->TransferSizeInBytes == 0u)
        return STATUS_SUCCESS;
    if (Transfer->SourceVirtualAddress == 0u ||
        Transfer->DestinationVirtualAddress == 0u ||
        !AgxwMemoryPagingVirtualRangeIsUser(
            Transfer->SourceVirtualAddress,
            Transfer->TransferSizeInBytes) ||
        !AgxwMemoryPagingVirtualRangeIsUser(
            Transfer->DestinationVirtualAddress,
            Transfer->TransferSizeInBytes) ||
        Transfer->Flags.Reserved != 0u ||
        Transfer->AllocationOffsetInBytes >
            UINT64_MAX - Transfer->TransferSizeInBytes ||
        Transfer->SourceVirtualAddress >
            UINT64_MAX - Transfer->TransferSizeInBytes ||
        Transfer->DestinationVirtualAddress >
            UINT64_MAX - Transfer->TransferSizeInBytes)
        return STATUS_INVALID_ADDRESS;
    allocation_end = Transfer->AllocationOffsetInBytes +
        Transfer->TransferSizeInBytes;
    allocation = AgxwAllocationFromDriverHandle(
        Transfer->hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if (allocation_end > allocation->Plan.allocation_size ||
        allocation->Plan.native_local == 0u ||
        (allocation->Plan.supported_segment_set &
         AGXW_LOCAL_SEGMENT_SET) == 0u)
        return STATUS_INVALID_ADDRESS;
    if (InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return STATUS_DELETE_PENDING;
    if (InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &allocation->DisplayReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    switch (Transfer->TransferDirection) {
    case DXGK_MEMORY_TRANSFER_LOCAL_TO_SYSTEM:
        source_local = TRUE;
        destination_local = FALSE;
        break;
    case DXGK_MEMORY_TRANSFER_SYSTEM_TO_LOCAL:
        source_local = FALSE;
        destination_local = TRUE;
        break;
    case DXGK_MEMORY_TRANSFER_LOCAL_TO_LOCAL:
        source_local = TRUE;
        destination_local = TRUE;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }
    if (((uint64_t)Transfer->SourceVirtualAddress &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) !=
            (Transfer->AllocationOffsetInBytes &
             (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) ||
        ((uint64_t)Transfer->DestinationVirtualAddress &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) !=
            (Transfer->AllocationOffsetInBytes &
             (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)))
        return STATUS_INVALID_ADDRESS;
    RtlZeroMemory(&walk_cache, sizeof(walk_cache));

    /* Validate every source and destination leaf before the first copy. VidMm
     * can retry a refused paging operation; partial transfers are therefore
     * forbidden. DeviceLock makes the second pass use the same UAT, binding,
     * allocation-generation, and shadow-owner state. */
    completed = 0u;
    while (completed < Transfer->TransferSizeInBytes) {
        AGXW_PAGING_VIRTUAL_SIDE source;
        AGXW_PAGING_VIRTUAL_SIDE destination;
        uint64_t allocation_position =
            Transfer->AllocationOffsetInBytes + completed;
        uint64_t page_offset = allocation_position &
            (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
        uint64_t allocation_page_offset =
            allocation_position - page_offset;
        uint64_t source_page_va =
            Transfer->SourceVirtualAddress + completed - page_offset;
        uint64_t destination_page_va =
            Transfer->DestinationVirtualAddress + completed - page_offset;
        uint64_t chunk = AGXW_DIRECT_BINDING_PAGE_SIZE - page_offset;

        if (chunk > Transfer->TransferSizeInBytes - completed)
            chunk = Transfer->TransferSizeInBytes - completed;
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, source_page_va,
            allocation_page_offset, source_local,
            NTASI_AGX_UAT_PERM_R,
            &walk_cache,
            &source_local_base, &source_local_base_valid, &source);
        if (!NT_SUCCESS(status))
            return status;
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, destination_page_va,
            allocation_page_offset, destination_local,
            NTASI_AGX_UAT_PERM_W,
            &walk_cache,
            &destination_local_base, &destination_local_base_valid,
            &destination);
        if (!NT_SUCCESS(status))
            return status;
        completed += chunk;
    }

    if (source_local && destination_local) {
        uint64_t source_physical = source_local_base +
            Transfer->AllocationOffsetInBytes;
        uint64_t destination_physical = destination_local_base +
            Transfer->AllocationOffsetInBytes;

        if (source_physical == destination_physical) {
            identical_local = TRUE;
        } else if (source_physical <
                       destination_physical +
                           Transfer->TransferSizeInBytes &&
                   destination_physical <
                       source_physical + Transfer->TransferSizeInBytes) {
            /* Two independently mapped aliases can be copied retry-safely
             * only when the physical ranges are disjoint. A partially
             * completed overlapping move changes the remaining source for a
             * VidMm retry, so refuse it without a transaction-sized staging
             * buffer. */
            return STATUS_NOT_SUPPORTED;
        }
    }

    completed = identical_local ? Transfer->TransferSizeInBytes : 0u;
    while (completed < Transfer->TransferSizeInBytes) {
        AGXW_PAGING_VIRTUAL_SIDE source;
        AGXW_PAGING_VIRTUAL_SIDE destination;
        AGXW_PAGING_VIRTUAL_MAPPING source_mapping;
        AGXW_PAGING_VIRTUAL_MAPPING destination_mapping;
        uint64_t allocation_position =
            Transfer->AllocationOffsetInBytes + completed;
        SIZE_T page_offset = (SIZE_T)(allocation_position &
            (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u));
        uint64_t allocation_page_offset =
            allocation_position - page_offset;
        uint64_t source_page_va =
            Transfer->SourceVirtualAddress + completed - page_offset;
        uint64_t destination_page_va =
            Transfer->DestinationVirtualAddress + completed - page_offset;
        SIZE_T chunk = (SIZE_T)(
            AGXW_DIRECT_BINDING_PAGE_SIZE - page_offset);
        NTSTATUS destination_status;
        NTSTATUS source_status;

        if ((uint64_t)chunk >
            Transfer->TransferSizeInBytes - completed)
            chunk = (SIZE_T)(Transfer->TransferSizeInBytes - completed);
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, source_page_va,
            allocation_page_offset, source_local,
            NTASI_AGX_UAT_PERM_R,
            &walk_cache,
            &source_local_base, &source_local_base_valid, &source);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, destination_page_va,
            allocation_page_offset, destination_local,
            NTASI_AGX_UAT_PERM_W,
            &walk_cache,
            &destination_local_base, &destination_local_base_valid,
            &destination);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwMemoryPagingVirtualMapSideLocked(
            Adapter, allocation, &source, page_offset, chunk,
            FALSE, &source_mapping);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwMemoryPagingVirtualMapSideLocked(
            Adapter, allocation, &destination, page_offset, chunk,
            TRUE, &destination_mapping);
        if (!NT_SUCCESS(status)) {
            (VOID)AgxwMemoryPagingVirtualUnmapSideLocked(
                Adapter, allocation, &source_mapping);
            break;
        }
        if (source_mapping.ByteCount < chunk ||
            destination_mapping.ByteCount < chunk) {
            status = STATUS_INVALID_BUFFER_SIZE;
        } else {
            RtlMoveMemory(
                destination_mapping.Bytes, source_mapping.Bytes, chunk);
            KeMemoryBarrier();
        }
        destination_status = AgxwMemoryPagingVirtualUnmapSideLocked(
            Adapter, allocation, &destination_mapping);
        source_status = AgxwMemoryPagingVirtualUnmapSideLocked(
            Adapter, allocation, &source_mapping);
        if (NT_SUCCESS(status) && !NT_SUCCESS(destination_status))
            status = destination_status;
        if (NT_SUCCESS(status) && !NT_SUCCESS(source_status))
            status = source_status;
        if (!NT_SUCCESS(status))
            break;
        completed += chunk;
    }

    if (NT_SUCCESS(status))
        (VOID)InterlockedAdd64(
            &Adapter->PagingTransferBytes, (LONG64)completed);
    else
        (VOID)InterlockedExchange(
            &Adapter->PagingTransferLastStatus, (LONG)status);
    (VOID)InterlockedIncrement(&Adapter->PagingTransferCount);
    if (NT_SUCCESS(status) && AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (source_local)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferOutBytes,
                (LONG64)completed);
        if (destination_local)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferInBytes,
                (LONG64)completed);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingFillVirtualLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *Fill)
{
    AGXW_ALLOCATION *allocation;
    uint64_t destination;
    uint64_t allocation_offset;
    uint64_t fill_size;
    uint64_t first_page_va;
    uint64_t last_page_va;
    uint64_t first_physical = 0u;
    uint64_t allocation_page_offset;
    uint64_t allocation_physical_base;
    enum agxw_direct_cache_class cache_class =
        AGXW_DIRECT_CACHE_UNKNOWN;
    enum agxw_direct_cache_class expected_class;
    uint64_t page_va;
    NTSTATUS status;

    if (Adapter == NULL || ProcessHandle == NULL || Fill == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    fill_size = Fill->FillSizeInBytes;
    if (fill_size == 0u)
        return STATUS_SUCCESS;
    destination = (uint64_t)Fill->DestinationVirtualAddress;
    allocation_offset = Fill->AllocationOffsetInBytes;
    if (destination == 0u || fill_size > (uint64_t)MAXSIZE_T ||
        destination > UINT64_MAX - fill_size ||
        allocation_offset > UINT64_MAX - fill_size)
        return STATUS_INVALID_ADDRESS;
    allocation = AgxwAllocationFromDriverHandle(
        Fill->hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if (allocation_offset > allocation->Plan.allocation_size ||
        fill_size > allocation->Plan.allocation_size - allocation_offset)
        return STATUS_INVALID_ADDRESS;
    if (allocation->Plan.native_local == 0u ||
        (allocation->Plan.supported_segment_set &
         AGXW_LOCAL_SEGMENT_SET) == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return STATUS_DELETE_PENDING;
    if (InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &allocation->DisplayReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    first_page_va = destination &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    last_page_va = (destination + fill_size - 1u) &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    if ((destination - first_page_va) !=
        (allocation_offset &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)))
        return STATUS_INVALID_ADDRESS;
    allocation_page_offset = allocation_offset &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    expected_class = allocation->Plan.cached != 0u
                         ? AGXW_DIRECT_CACHE_WRITEBACK
                         : AGXW_DIRECT_CACHE_WRITECOMBINED;
    status = AgxwDirectBindingResolveAllocationLocked(
        Adapter, ProcessHandle, Fill->hAllocation, first_page_va,
        &first_physical, &cache_class);
    if (!NT_SUCCESS(status))
        return status;
    if (cache_class != expected_class ||
        first_physical < allocation_page_offset)
        return STATUS_INVALID_DEVICE_STATE;
    allocation_physical_base = first_physical - allocation_page_offset;

    /* Validate the whole allocation/GPUVA/physical relationship before the
     * first write. DeviceLock keeps both registries stable through the second
     * pass, so a stale leaf can never produce a partial semantic fill. */
    page_va = first_page_va;
    for (;;) {
        uint64_t physical = 0u;
        uint64_t page_allocation_offset;

        status = AgxwDirectBindingResolveAllocationLocked(
            Adapter, ProcessHandle, Fill->hAllocation, page_va,
            &physical, &cache_class);
        if (!NT_SUCCESS(status))
            return status;
        page_allocation_offset = allocation_page_offset +
            (page_va - first_page_va);
        if (page_allocation_offset < allocation_page_offset ||
            allocation_physical_base >
                UINT64_MAX - page_allocation_offset ||
            physical != allocation_physical_base +
                            page_allocation_offset ||
            cache_class != expected_class ||
            physical <
                Adapter->BackingPoolPartition.vidmm_local_base ||
            agxw_backing_pool_local_physical(
                &Adapter->BackingPoolPartition,
                physical -
                    Adapter->BackingPoolPartition.vidmm_local_base,
                AGXW_DIRECT_BINDING_PAGE_SIZE,
                AGXW_DIRECT_BINDING_PAGE_SIZE, &physical) !=
                AGXW_BACKING_POOL_OK)
            return STATUS_INVALID_DEVICE_STATE;
        if (page_va >= last_page_va)
            break;
        if (page_va > UINT64_MAX - AGXW_DIRECT_BINDING_PAGE_SIZE)
            return STATUS_INVALID_ADDRESS;
        page_va += AGXW_DIRECT_BINDING_PAGE_SIZE;
    }

    {
        uint64_t completed = 0u;
        uint64_t physical = allocation_physical_base + allocation_offset;

        while (completed < fill_size) {
            AGXW_CDD_ALIAS_MDL storage;
            AGXW_CDD_MAPPED_SPAN span;
            SIZE_T requested = (SIZE_T)(fill_size - completed);

            RtlZeroMemory(&storage, sizeof(storage));
            RtlZeroMemory(&span, sizeof(span));
            status = AgxwMapLocalPhysicalSpanLocked(
                Adapter, allocation, physical + completed,
                requested, &storage, &span);
            if (!NT_SUCCESS(status))
                return status;
            if (allocation->Plan.cached != 0u)
                KeFlushIoBuffers(span.Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            RtlFillMemory(
                span.Bytes, span.ByteCount, (UCHAR)Fill->FillPattern);
            if (allocation->Plan.cached != 0u)
                KeFlushIoBuffers(span.Mdl, FALSE, TRUE);
            else
                KeFlushWriteBuffer();
            KeMemoryBarrier();
            completed += span.ByteCount;
            AgxwCddUnmapSpan(&storage, &span);
        }
    }
    return STATUS_SUCCESS;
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
        /* CLEAN THEN INVALIDATE, because this source was written by the GPU.
         *
         * KeFlushIoBuffers' second argument is ReadOperation: FALSE cleans CPU
         * writes out before a device READ, TRUE invalidates CPU state so the
         * CPU can see what the device WROTE. A CDD blt copies a surface the GPU
         * just rendered, so the CPU is the reader and only the invalidate can
         * discard stale lines. Cleaning alone leaves them, and the copy
         * faithfully propagates whatever the CPU already had cached.
         *
         * Measured 0.1.775 on the boot spinner: CDD_PRESENT entry=47 blt=47
         * accepted=47 executed=47 failures=0 with CDD_COPY_SOURCE byte_or=0x00
         * over every sampled chunk -- 47 successful copies of nothing.
         *
         * The clean is KEPT and ordered first rather than replaced. Invalidate
         * alone would discard any genuinely pending CPU write to this source;
         * clean-then-invalidate is correct whichever side wrote it last. */
        KeFlushIoBuffers(source_span.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(source_span.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(destination_span.Bytes, source_span.Bytes, chunk);
        if (AgxwDiagnosticsCaptureEnabled(Adapter)) {
            /* Sample what we just READ.  Bounded to a few words per chunk,
             * but it is telemetry, so it stops when diagnostics do. */
            const UCHAR *probe = (const UCHAR *)source_span.Bytes;
            SIZE_T probe_index;
            ULONG probe_or = 0u;

            for (probe_index = 0u; probe_index < 64u &&
                 probe_index < chunk; probe_index++)
                probe_or |= probe[probe_index];
            if (chunk > 128u) {
                for (probe_index = chunk / 2u;
                     probe_index < (chunk / 2u) + 64u &&
                     probe_index < chunk; probe_index++)
                    probe_or |= probe[probe_index];
            }
            (VOID)InterlockedOr(&Adapter->CddCopySourceByteOr,
                                (LONG)probe_or);
            (VOID)InterlockedIncrement(&Adapter->CddCopySourceChunks);
            if (probe_or != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddCopySourceNonZeroChunks);
            }
        }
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
        Source->FallbackRecords == NULL ||
        Destination->FallbackRecords == NULL ||
        SourceOffset >= Source->Plan.allocation_size ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        (uint64_t)ByteCount >
            Source->Plan.allocation_size - SourceOffset ||
        (uint64_t)ByteCount >
            Destination->Plan.allocation_size - DestinationOffset) {
        if (Source != NULL && Source->Adapter != NULL)
            (VOID)InterlockedIncrement(
                &Source->Adapter->CddFallbackRowBadParam);
        return STATUS_INVALID_PARAMETER;
    }
    /* allocation_size is the GPU-visible size and is NOT a bound on the
     * shadow record array: a surface can be larger than the pages that were
     * shadowed for it.  Indexing FallbackRecords[] off the byte offset alone
     * -- which is what this loop used to do -- reads past the array and then
     * dereferences whatever it finds as an MDL.  The GPU-VA sibling already
     * checks ShadowPageCount per iteration; this one never did. */
    if ((SourceOffset + ByteCount + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
            NTASI_AGX_BO_UAT_PAGE_SIZE > Source->ShadowPageCount ||
        (DestinationOffset + ByteCount + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
            NTASI_AGX_BO_UAT_PAGE_SIZE > Destination->ShadowPageCount) {
        if (Source->Adapter != NULL)
            (VOID)InterlockedIncrement(
                &Source->Adapter->CddFallbackRowBadAddress);
        return STATUS_INVALID_ADDRESS;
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
        if (source_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                adapter, source_page, AGXW_CDD_ALIAS_SITE_ROW_SOURCE);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        destination_mapping = AgxwMemorySourceAliasMapLocked(
            adapter, &destination_record->Alias, 1u);
        if (destination_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                adapter, destination_page, AGXW_CDD_ALIAS_SITE_ROW_DEST);
            AgxwMemorySourceAliasUnmapLocked(
                adapter, &source_record->Alias, source_mapping, 0u);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        /* CLEAN THEN INVALIDATE, because this source was written by the GPU.
         *
         * KeFlushIoBuffers' second argument is ReadOperation: FALSE cleans CPU
         * writes out before a device READ, TRUE invalidates CPU state so the
         * CPU can see what the device WROTE. A CDD blt copies a surface the GPU
         * just rendered, so the CPU is the reader and only the invalidate can
         * discard stale lines. Cleaning alone leaves them, and the copy
         * faithfully propagates whatever the CPU already had cached.
         *
         * Measured 0.1.775 on the boot spinner: CDD_PRESENT entry=47 blt=47
         * accepted=47 executed=47 failures=0 with CDD_COPY_SOURCE byte_or=0x00
         * over every sampled chunk -- 47 successful copies of nothing.
         *
         * The clean is KEPT and ordered first rather than replaced. Invalidate
         * alone would discard any genuinely pending CPU write to this source;
         * clean-then-invalidate is correct whichever side wrote it last. */
        KeFlushIoBuffers(source_record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(source_record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(destination_record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(destination_record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        /* Sample what this route actually moves.
         *
         * The existing content probe lives in the GPU-VA sibling, so once the
         * source is routed here CDD_VA_CONTENT and ALIAS_VS_MIRROR both read
         * 0/0 and say NOTHING -- "still black" then becomes an absence of
         * measurement rather than a measurement of absence.  Reuse the same
         * counters (the probe prints them as CDD_VA_CONTENT) so this route is
         * not blind.  Bounded by the same budget, and it ORs the bytes we are
         * about to copy, i.e. the compositor's own pixels. */
        if (adapter != NULL &&
            InterlockedCompareExchange(
                &adapter->CddVaCopyPagesCopied, 0, 0) <
                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
            const UCHAR *probe_bytes =
                (const PUCHAR)source_mapping + source_page_offset;
            ULONG probe_or = 0u;
            SIZE_T probe_index;

            /* FULL byte-OR.  Never stride here -- measured, twice:
             *
             *   full OR (0.1.551, two boots)  0xff, 2322/4096 and 2150/4096
             *   256-byte stride (0.1.552/553) 0x00,    0/2868 and    0/3844
             *
             * Same buffer, same route: the stride reports a flat black
             * desktop where the full OR reports content on half the pages.
             * Compositor content is sparse WITHIN a 16 KiB chunk, so "BGRA
             * is never a single isolated non-zero byte in a span" -- which is
             * what the stride was justified with -- is simply false.
             *
             * The stride's other justification is dead too: it was believed
             * that ORing every byte cost 4% -> 20% present failures.  The
             * CHEAPER probe then measured 37%.  Probe cost is not what varies
             * the failure rate; that remains unexplained, and cheapening this
             * loop buys nothing but a false negative on the one question the
             * probe exists to answer. */
            for (probe_index = 0u; probe_index < chunk; probe_index++)
                probe_or |= probe_bytes[probe_index];
            (VOID)InterlockedOr(&adapter->CddVaCopyByteOr, (LONG)probe_or);
            (VOID)InterlockedIncrement(&adapter->CddVaCopyPagesCopied);
            if (probe_or != 0u) {
                (VOID)InterlockedIncrement(
                    &adapter->CddVaCopyNonZeroPages);
                (VOID)InterlockedCompareExchange(
                    &adapter->CddVaCopyFirstNonZeroOffset,
                    (LONG)(uint32_t)destination_position, 0);
            }
        }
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
            adapter, &destination_record->Alias, destination_mapping, 1u);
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
    const AGXW_ALLOCATION *Source,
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
        if (mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                Adapter, page_index, AGXW_CDD_ALIAS_SITE_ROWVA_DEST);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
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
             * which, without another build.
             *
             * Bounded to the first pages of the session: the question it
             * answers is answered once, and re-reading every byte of every
             * present for the life of the adapter doubles the cost of the
             * only remaining per-frame copy on the display path. */
            if (InterlockedCompareExchange(
                    &Adapter->CddVaCopyPagesCopied, 0, 0) <
                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
                for (scan = 0u; scan < chunk; scan++)
                    acc |= bytes[scan];
            }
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
            /* Read the SAME bytes through the SOURCE allocation's live VidMm
             * alias and publish them beside the GPU-VA result.  This is the
             * one comparison that separates the only two explanations for a
             * faithful blit of an all-zero surface, which cost this project
             * several sessions of guessing:
             *
             *   alias != 0 while CDD_VA_CONTENT == 0  -> the compositor DID
             *      draw and the UAT walk resolves different pages (shadow
             *      desync); fix the source resolve, not the compositor.
             *   alias == 0 and CDD_VA_CONTENT == 0    -> nothing was drawn;
             *      the display path is innocent, look upstream at rendering.
             *
             * Bounded by the same probe budget as the GPU-VA sample so it
             * cannot cost a frame once the question is answered.  Reported as
             * ALIAS_VS_MIRROR alias_byte_or / alias_nonzero, which until now
             * never sampled on this route (0/0). */
            /* NOT gated by the probe budget: the budget bounds the
             * diagnostic OR-scan only.  An earlier revision put the copy
             * itself behind it, which would have corrected exactly the first
             * AGXW_CDD_VA_CONTENT_PROBE_PAGES chunks of a session and then
             * silently reverted to the stale view -- a fix that measures as
             * working and then stops. */
            if (Source != NULL && Source->FallbackRecords != NULL) {
                uint64_t source_position = SourceOffset + (uint64_t)completed;
                SIZE_T source_index =
                    (SIZE_T)(source_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
                SIZE_T source_page_offset =
                    (SIZE_T)(source_position &
                             (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));

                if (source_index < Source->ShadowPageCount) {
                    PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                        &Source->FallbackRecords[source_index];

                    /* Attempt the map only for a BOUND alias (the same
                     * precondition the map itself enforces).  An unbound
                     * record's map was guaranteed NULL, so attempting it
                     * only buried real site-3 failures under benign noise --
                     * measured 0.1.603: ALIAS_MAP_NULL_UNBOUND=404, all of
                     * them this probe skipping unbound pages whose walk
                     * bytes are already the live direct-leaf pages.  The
                     * skip semantics are identical; the counter now stays
                     * zero unless something is actually wrong. */
                    if (source_record->Alias.Mdl != NULL &&
                        (source_record->Alias.Mdl->MdlFlags &
                         MDL_PAGES_LOCKED) != 0) {
                        /* Bounded slot-1 window, NOT
                         * MmGetSystemAddressForMdlSafe: the "safe" call
                         * attaches a PERMANENT system mapping to the record's
                         * MDL (MDL_MAPPED_TO_SYSTEM_VA survives every later
                         * rebind, whose PFN rewrite then leaves the cached
                         * MappedSystemVa pointing at the OLD pages), and a
                         * record MDL carrying a live system mapping is the
                         * one in-source state that can make the reserved-
                         * window map of that same MDL refuse.  Slot 1 is free
                         * on this route (slot 0 holds the destination).  A
                         * NULL here skips the overwrite exactly as a NULL
                         * from the old call did -- the DMA bytes stand -- but
                         * is now counted and located. */
                        PVOID alias_probe_mapping =
                            AgxwMemorySourceAliasMapLocked(
                                Adapter, &source_record->Alias, 1u);
                        PUCHAR alias_bytes = (PUCHAR)alias_probe_mapping;

                        if (alias_bytes == NULL) {
                            AgxwCddNoteAliasMapFail(
                                Adapter, source_index,
                                AGXW_CDD_ALIAS_SITE_ROWVA_SRCPROBE);
                        }
                        if (alias_bytes != NULL) {
                            ULONG alias_or = 0u;
                            SIZE_T alias_scan;
                            SIZE_T alias_span = chunk;

                            if (source_page_offset + alias_span >
                                NTASI_AGX_BO_UAT_PAGE_SIZE) {
                                alias_span = NTASI_AGX_BO_UAT_PAGE_SIZE -
                                             source_page_offset;
                            }
                            /* alias_or drives the COPY, so it must be
                             * computed every time -- only the diagnostic
                             * counters are budgeted. An earlier revision left
                             * this inside the budget, which would have stopped
                             * correcting after the first
                             * AGXW_CDD_VA_CONTENT_PROBE_PAGES chunks. */
                            for (alias_scan = 0u; alias_scan < alias_span;
                                 alias_scan++) {
                                alias_or |=
                                    alias_bytes[source_page_offset +
                                                alias_scan];
                            }
                            /* alias_or itself is load-bearing below (the
                             * copy USES the alias when it holds content), so
                             * only the census stores are gated here. */
                            if (AgxwDiagnosticsCountersEnabled(Adapter) &&
                                InterlockedCompareExchange(
                                    &Adapter->AliasPagesSampled, 0, 0) <
                                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
                                (VOID)InterlockedOr(
                                    &Adapter->AliasByteOr, (LONG)alias_or);
                                (VOID)InterlockedIncrement(
                                    &Adapter->AliasPagesSampled);
                                if (alias_or != 0u) {
                                    (VOID)InterlockedIncrement(
                                        &Adapter->AliasPagesNonZero);
                                }
                            }
                            /* USE the alias when it holds content.
                             *
                             * CDD authors this surface with the CPU and the VA
                             * route reads PHYSICAL memory, so it misses dirty
                             * write-back lines -- the call site in
                             * AppleAgxWddmSubmit.c says exactly this and gates
                             * an IPI drain (AgxwCddIpiDrain) on it. Even with
                             * that drain ENABLED the VA read still returns
                             * zeros while the allocation's own alias is full:
                             *
                             *   ALIAS_VS_MIRROR alias_byte_or=0xff 4096/4096
                             *   CDD_VA_CONTENT  byte_or=0x00 0/6524
                             *
                             * reproduced across two boots, both with DWM
                             * confirmed compositing ON THE GPU. (Earlier boots
                             * that sampled an EMPTY alias were boots where the
                             * zeroed Vulkan ICD had silently put DWM on WARP,
                             * so nothing was drawn at all -- that is why an
                             * earlier attempt at this copy appeared to fail.)
                             *
                             * Only overwrite when the alias actually has
                             * content: a blank alias must never clobber a DMA
                             * result that did read something. */
                            if (alias_or != 0u) {
                                RtlCopyMemory(
                                    (PUCHAR)mapping + page_offset,
                                    alias_bytes + source_page_offset,
                                    alias_span);
                            }
                        }
                        if (alias_probe_mapping != NULL) {
                            AgxwMemorySourceAliasUnmapLocked(
                                Adapter, &source_record->Alias,
                                alias_probe_mapping, 1u);
                        }
                    }
                }
            }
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

/* Does this SOURCE page have a live, bound alias to consult?  Mirrors the
 * exact precondition AgxwMemorySourceAliasMapLocked enforces (an MDL with
 * MDL_PAGES_LOCKED, which AgxwMemorySourceAliasBind alone sets), so a TRUE
 * here that still fails to map is a real fault, never an unbound page. */
static BOOLEAN AgxwCddSourceAliasBound(
    const AGXW_ALLOCATION *Source, SIZE_T PageIndex)
{
    const AGXW_ALLOCATION_FALLBACK_RECORD *record;

    if (Source == NULL || Source->FallbackRecords == NULL ||
        PageIndex >= Source->ShadowPageCount)
        return FALSE;
    record = &Source->FallbackRecords[PageIndex];
    return record->Alias.Mdl != NULL &&
           (record->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0;
}

/* Exact "does this span hold any non-zero byte" test, early-exit.  Used for
 * per-page content authority: it is NOT a sampling stride (those were measured
 * to false-negative on sparse compositor content); the early exit merely stops
 * at the first non-zero byte, which for BGRA desktop content is typically
 * within the first pixel. */
static BOOLEAN AgxwCddSpanHasContent(const VOID *Bytes, SIZE_T Length)
{
    const UCHAR *bytes = (const UCHAR *)Bytes;
    SIZE_T index;

    for (index = 0u; index < Length; index++) {
        if (bytes[index] != 0u)
            return TRUE;
    }
    return FALSE;
}

static NTSTATUS AgxwCddCopyMappedRectRowsFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    uint64_t SourcePitch, const AGXW_ALLOCATION *Source,
    PUCHAR DestinationMapping, PUCHAR BackingMapping,
    uint64_t DestinationPageBase, uint64_t DestinationOffset,
    uint64_t DestinationPitch, SIZE_T RowBytes, UINT RowCount,
    uint64_t *FailureVa)
{
    LARGE_INTEGER frequency;
    LARGE_INTEGER start;
    UINT row;

    if (Adapter == NULL || CopySource == NULL || Source == NULL ||
        DestinationMapping == NULL || SourceVirtualAddress == 0u ||
        RowBytes == 0u || RowCount == 0u ||
        DestinationOffset < DestinationPageBase)
        return STATUS_INVALID_PARAMETER;
    start = KeQueryPerformanceCounter(&frequency);
    if (start.QuadPart < 0 || frequency.QuadPart <= 0)
        return STATUS_DEVICE_NOT_READY;

    for (row = 0u; row < RowCount; row++) {
        uint64_t source_row = SourceOffset + (uint64_t)row * SourcePitch;
        uint64_t destination_row =
            DestinationOffset + (uint64_t)row * DestinationPitch;
        SIZE_T destination_relative = (SIZE_T)(
            destination_row - DestinationPageBase);
        PUCHAR destination_bytes =
            DestinationMapping + destination_relative;
        SIZE_T alias_done = 0u;
        int copy_result;

        copy_result = agxw_dma_copy_from_gpu(
            CopySource, SourceVirtualAddress + source_row,
            destination_bytes, RowBytes, FailureVa);
        if (copy_result != AGXW_DMA_COPY_OK)
            return STATUS_DEVICE_DATA_ERROR;

        while (alias_done < RowBytes) {
            uint64_t source_position = source_row + (uint64_t)alias_done;
            SIZE_T source_index = (SIZE_T)(
                source_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
            SIZE_T source_page_offset = (SIZE_T)(
                source_position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
            SIZE_T chunk =
                (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE - source_page_offset;

            if (chunk > RowBytes - alias_done)
                chunk = RowBytes - alias_done;
            if (AgxwCddSourceAliasBound(Source, source_index)) {
                PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                    &Source->FallbackRecords[source_index];
                PVOID alias_mapping = AgxwMemorySourceAliasMapLocked(
                    Adapter, &source_record->Alias, 1u);
                const UCHAR *alias_bytes;

                if (alias_mapping == NULL) {
                    AgxwCddNoteAliasMapFail(
                        Adapter, source_index,
                        AGXW_CDD_ALIAS_SITE_ROWVA_SRCPROBE);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                alias_bytes =
                    (const UCHAR *)alias_mapping + source_page_offset;
                if (AgxwCddSpanHasContent(alias_bytes, chunk)) {
                    RtlCopyMemory(
                        destination_bytes + alias_done,
                        alias_bytes, chunk);
                }
                AgxwMemorySourceAliasUnmapLocked(
                    Adapter, &source_record->Alias,
                    alias_mapping, 1u);
            }
            alias_done += chunk;
        }

        if (AgxwDiagnosticsCountersEnabled(Adapter) &&
            InterlockedCompareExchange(
                &Adapter->CddVaCopyPagesCopied, 0, 0) <
                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
            ULONG acc = 0u;
            SIZE_T scan;

            for (scan = 0u; scan < RowBytes; scan++)
                acc |= destination_bytes[scan];
            (VOID)InterlockedOr(&Adapter->CddVaCopyByteOr, (LONG)acc);
            (VOID)InterlockedIncrement(&Adapter->CddVaCopyPagesCopied);
            if (acc != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddVaCopyNonZeroPages);
                (VOID)InterlockedCompareExchange(
                    &Adapter->CddVaCopyFirstNonZeroOffset,
                    (LONG)(uint32_t)destination_row, 0);
            }
        }
        if (BackingMapping != NULL) {
            RtlCopyMemory(
                BackingMapping + destination_relative,
                destination_bytes, RowBytes);
        }

        if (row + 1u < RowCount) {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);

            if (now.QuadPart < 0 ||
                agxw_cdd_qpc_budget_expired(
                    (uint64_t)start.QuadPart, (uint64_t)now.QuadPart,
                    (uint64_t)frequency.QuadPart,
                    AGXW_CDD_COPY_LOCK_BUDGET_US) != 0)
                return STATUS_IO_TIMEOUT;
        }
    }
    return STATUS_SUCCESS;
}

/* Copy one strided GPU-VA dirty rectangle through a single destination batch
 * mapping.  The live 0.1.676 transition was 81x84 pixels: the old row helper
 * would map/unmap the destination 84 times (and conservatively estimated 168
 * total mappings), while the bounding span is only 62 native pages and fits
 * in the adapter-lifetime batch window.  Map that span once, update only the
 * row bytes, mirror those exact bytes into the scanout backing, then unmap.
 *
 * Source authority remains identical to the proven row/linear paths: the UAT
 * walk supplies the initial bytes and a nonblank bound VidMm alias overrides
 * them.  Blank aliases never erase nonblank GPU bytes.  The portable planner
 * bounds both the destination span and every possible source-alias map before
 * the first write; a QPC deadline is checked between rows so this transition
 * cannot recreate an unbounded DeviceLock residency. */
static NTSTATUS AgxwCddCopyFallbackRectFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    uint64_t SourcePitch, const AGXW_ALLOCATION *Source,
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    uint64_t DestinationPitch, SIZE_T RowBytes, UINT RowCount,
    uint64_t *FailureVa)
{
    struct agxw_cdd_rect_plan plan;
    AGXW_SOURCE_ALIAS_BATCH batch;
    SIZE_T destination_start_index;
    SIZE_T destination_limit_index;
    uint64_t source_span_bytes;
    uint64_t destination_mapped_bytes;
    BOOLEAN batch_usable = TRUE;
    SIZE_T run;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || CopySource == NULL || Source == NULL ||
        Destination == NULL || Destination->FallbackRecords == NULL ||
        SourceVirtualAddress == 0u || RowBytes == 0u || RowCount == 0u ||
        SourceOffset >= Source->Plan.allocation_size ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        agxw_cdd_rect_plan(
            SourceOffset, SourcePitch, DestinationOffset,
            DestinationPitch, (uint64_t)RowBytes, (uint32_t)RowCount,
            &plan) != 0) {
        return STATUS_NOT_SUPPORTED;
    }
    source_span_bytes =
        (uint64_t)(RowCount - 1u) * SourcePitch + (uint64_t)RowBytes;
    destination_mapped_bytes =
        (uint64_t)plan.destination_page_count *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (plan.destination_page_base > Destination->Plan.allocation_size ||
        destination_mapped_bytes >
            Destination->Plan.allocation_size -
            plan.destination_page_base) {
        return STATUS_INVALID_ADDRESS;
    }
    if (plan.destination_span_bytes >
            Destination->Plan.allocation_size - DestinationOffset ||
        source_span_bytes > Source->Plan.allocation_size - SourceOffset ||
        SourceVirtualAddress > UINT64_MAX - SourceOffset ||
        source_span_bytes >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset)) {
        return STATUS_INVALID_ADDRESS;
    }

    destination_start_index = (SIZE_T)(
        plan.destination_page_base / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (destination_start_index > Destination->ShadowPageCount ||
        (SIZE_T)plan.destination_page_count >
        Destination->ShadowPageCount - destination_start_index) {
        return STATUS_INVALID_ADDRESS;
    }
    destination_limit_index =
        destination_start_index + (SIZE_T)plan.destination_page_count;
    run = AgxwMemorySourceAliasBatchMapLocked(
        Adapter, Destination->FallbackRecords,
        destination_start_index, destination_limit_index,
        &batch, &batch_usable);
    if (run != (SIZE_T)plan.destination_page_count) {
        if (run != 0u)
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
        return batch_usable ? STATUS_NOT_SUPPORTED
                            : STATUS_INSUFFICIENT_RESOURCES;
    }

    if (Destination->Plan.cached != 0u) {
        KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
    }
    KeMemoryBarrier();
    status = AgxwCddCopyMappedRectRowsFromGpuVaLocked(
        Adapter, CopySource, SourceVirtualAddress,
        SourceOffset, SourcePitch, Source,
        (PUCHAR)batch.Mapping, (PUCHAR)batch.BackingCpuAddress,
        plan.destination_page_base, DestinationOffset,
        DestinationPitch, RowBytes, RowCount, FailureVa);
    if (Destination->Plan.cached != 0u) {
        KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
    }
    KeMemoryBarrier();
    AgxwMemorySourceAliasBatchUnmapLocked(&batch);
    return status;
}

/* The same bounded strided copy when the destination is a direct aperture
 * primary.  This is the exact 0.1.678 hardware route: source_va_route=TRUE,
 * destination_fallback=FALSE.  One retained-PFN destination mapping replaces
 * every per-row MmMap/MmUnmap pair; source authority and the deadline are
 * shared with the fallback helper above. */
static NTSTATUS AgxwCddCopyApertureRectFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    uint64_t SourcePitch, const AGXW_ALLOCATION *Source,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    uint64_t DestinationPitch, SIZE_T RowBytes, UINT RowCount,
    uint64_t *FailureVa)
{
    struct agxw_cdd_rect_plan plan;
    AGXW_CDD_DESTINATION_BATCH batch;
    uint64_t source_span_bytes;
    uint64_t destination_mapped_bytes;
    NTSTATUS status;

    if (Adapter == NULL || CopySource == NULL || Source == NULL ||
        Destination == NULL || SourceVirtualAddress == 0u ||
        RowBytes == 0u || RowCount == 0u ||
        SourceOffset >= Source->Plan.allocation_size ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        agxw_cdd_rect_plan(
            SourceOffset, SourcePitch, DestinationOffset,
            DestinationPitch, (uint64_t)RowBytes, (uint32_t)RowCount,
            &plan) != 0)
        return STATUS_NOT_SUPPORTED;

    source_span_bytes =
        (uint64_t)(RowCount - 1u) * SourcePitch + (uint64_t)RowBytes;
    destination_mapped_bytes =
        (uint64_t)plan.destination_page_count *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (plan.destination_page_base > Destination->Plan.allocation_size ||
        destination_mapped_bytes >
            Destination->Plan.allocation_size -
            plan.destination_page_base ||
        plan.destination_span_bytes >
            Destination->Plan.allocation_size - DestinationOffset ||
        source_span_bytes > Source->Plan.allocation_size - SourceOffset ||
        SourceVirtualAddress > UINT64_MAX - SourceOffset ||
        source_span_bytes >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset))
        return STATUS_INVALID_ADDRESS;

    status = AgxwCddMapApertureDestinationBatchLocked(
        Adapter, Destination, DestinationApertureOffset,
        plan.destination_page_base, (SIZE_T)destination_mapped_bytes,
        &batch);
    if (!NT_SUCCESS(status))
        return status;
    if (Destination->Plan.cached != 0u)
        KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    status = AgxwCddCopyMappedRectRowsFromGpuVaLocked(
        Adapter, CopySource, SourceVirtualAddress,
        SourceOffset, SourcePitch, Source,
        batch.Bytes, NULL, plan.destination_page_base,
        DestinationOffset, DestinationPitch,
        RowBytes, RowCount, FailureVa);
    if (Destination->Plan.cached != 0u)
        KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    AgxwCddUnmapApertureDestinationBatchLocked(Adapter, &batch);
    return status;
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
    const AGXW_ALLOCATION *Source,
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

    /* RANGE-MAP FIRST, one page at a time only as the fallback.
     *
     * The per-page shape of this loop -- map one 16 KiB destination record
     * through the single-page reserved window, copy, unmap, 1450 times per
     * present under the device lock -- is both the recorded TLB/IPI storm
     * (one shootdown per unmap) and the measured 0xC000009A source: under
     * concurrent present load the per-page MmMapLockedPagesWithReservedMapping
     * intermittently returns NULL (0.1.600: CDD_PRESENT failures 136/256,
     * failure rate DOUBLING while Explorer opened), and one NULL failed the
     * whole 23.7 MB blit.  The whole-surface refresh already routes the very
     * same records through the adapter's batched window and measured ZERO
     * failures in the same sessions (SCANOUT_BACKING resync=121
     * resync_failures=0), so this path now takes the identical route: one
     * mapping per run of up to AGXW_SOURCE_ALIAS_BATCH_PAGES records, PFNs
     * concatenated into the adapter-lifetime scratch MDLs reserved at
     * StartDevice.  No new allocation, no new backing-pool pages, no larger
     * footprint: the batch window and both scratch MDLs already exist.
     *
     * Failure semantics are unchanged and fail-closed: a page that cannot be
     * mapped still fails the present (never skipped, never faked), it is
     * merely no longer asked to survive 1450 separate map calls to get there.
     * The content probe keeps the same counters but adopts the row-path's
     * budget: the "does the source hold pixels" question is answered once per
     * session, not re-paid on every page of every present forever. */
    {
        BOOLEAN batch_usable = TRUE;

        while (completed < ByteCount) {
            SIZE_T page_index =
                (SIZE_T)((uint64_t)completed / NTASI_AGX_BO_UAT_PAGE_SIZE);
            SIZE_T chunk = (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
            PAGXW_ALLOCATION_FALLBACK_RECORD record;
            PVOID mapping;
            int result;

            if (page_index >= Destination->ShadowPageCount)
                return STATUS_INVALID_ADDRESS;
            if (batch_usable) {
                AGXW_SOURCE_ALIAS_BATCH batch;
                SIZE_T limit_index =
                    (SIZE_T)((ByteCount + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
                             NTASI_AGX_BO_UAT_PAGE_SIZE);
                SIZE_T run;

                if (limit_index > Destination->ShadowPageCount)
                    limit_index = Destination->ShadowPageCount;
                run = AgxwMemorySourceAliasBatchMapLocked(
                    Adapter, Destination->FallbackRecords, page_index,
                    limit_index, &batch, &batch_usable);
                if (run != 0u) {
                    SIZE_T run_done = 0u;
                    SIZE_T page;

                    KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
                    KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
                    KeMemoryBarrier();
                    result = AGXW_DMA_COPY_OK;
                    for (page = 0u;
                         page < run && completed + run_done < ByteCount;
                         page++) {
                        SIZE_T page_chunk =
                            (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
                        PUCHAR page_bytes =
                            (PUCHAR)batch.Mapping +
                            page * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
                        BOOLEAN page_written = FALSE;

                        if (page_chunk >
                            ByteCount - completed - run_done)
                            page_chunk = ByteCount - completed - run_done;
                        /* CONTENT-BASED AUTHORITY, decided per page from the
                         * bytes themselves, because NO trustworthy per-page
                         * last-writer signal exists: gpu_dirty is a WRITE-
                         * INTENT latch (set at submission validation for
                         * every writable shadow reference, long before -- or
                         * without -- any actual GPU write), and CPU writes
                         * through the VidMm section are invisible to this
                         * driver.  Two builds proved both global assumptions
                         * wrong in opposite directions: 0.1.603's
                         * unconditional alias overlay blanked the bound tail
                         * (70 pages, the taskbar), 0.1.604's gpu_dirty gate
                         * blanked the ENTIRE panel (0/1450 nonzero with
                         * failures=0 -- the walk bytes are blank and the
                         * alias held the content all along).
                         *
                         * ALIAS FIRST: the alias is the machinery's own
                         * canonical view -- completion copy-out writes GPU
                         * results back INTO it
                         * (AgxwFinalizeAllocationShadowReferenceLocked) --
                         * and it held the live bytes for 1380/1450 pages on
                         * 0.1.603.  A non-blank alias is copied and the walk
                         * is SKIPPED (no UAT walk, no physical read: the
                         * common case got cheaper).  A blank or absent alias
                         * falls to the walk, read into the adapter STAGING
                         * page -- never into the destination -- and only
                         * non-blank walk bytes are published.  A page with
                         * neither leaves the destination UNTOUCHED.  This
                         * loop is therefore structurally incapable of
                         * writing zeros over content; its worst failure mode
                         * is a stale page, never a blank one. */
                        if (AgxwCddSourceAliasBound(
                                Source, page_index + page)) {
                            PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                                &Source->FallbackRecords[page_index + page];
                            PVOID overlay = AgxwMemorySourceAliasMapLocked(
                                Adapter, &source_record->Alias, 1u);

                            if (overlay == NULL) {
                                AgxwCddNoteAliasMapFail(
                                    Adapter, page_index + page,
                                    AGXW_CDD_ALIAS_SITE_LINEAR_OVERLAY);
                                KeFlushIoBuffers(
                                    batch.Alias.Mdl, FALSE, TRUE);
                                KeFlushIoBuffers(
                                    batch.BackingMdl, FALSE, TRUE);
                                KeMemoryBarrier();
                                AgxwMemorySourceAliasBatchUnmapLocked(&batch);
                                return STATUS_INSUFFICIENT_RESOURCES;
                            }
                            if (AgxwCddSpanHasContent(overlay, page_chunk)) {
                                RtlCopyMemory(
                                    page_bytes, overlay, page_chunk);
                                page_written = TRUE;
                            }
                            AgxwMemorySourceAliasUnmapLocked(
                                Adapter, &source_record->Alias, overlay, 1u);
                        }
                        if (!page_written) {
                            result = agxw_dma_copy_from_gpu(
                                CopySource,
                                SourceVirtualAddress +
                                    (uint64_t)completed + (uint64_t)run_done,
                                Adapter->AllocationShadowStaging,
                                page_chunk, FailureVa);
                            if (result != AGXW_DMA_COPY_OK)
                                break;
                            if (AgxwCddSpanHasContent(
                                    Adapter->AllocationShadowStaging,
                                    page_chunk)) {
                                RtlCopyMemory(
                                    page_bytes,
                                    Adapter->AllocationShadowStaging,
                                    page_chunk);
                                page_written = TRUE;
                            }
                        }
                        if (InterlockedCompareExchange(
                                &Adapter->CddVaCopyPagesCopied, 0, 0) <
                            AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
                            ULONG acc = 0u;
                            SIZE_T scan;

                            for (scan = 0u; scan < page_chunk; scan++)
                                acc |= page_bytes[scan];
                            if (acc != 0u) {
                                (VOID)InterlockedIncrement(
                                    &Adapter->CddVaCopyNonZeroPages);
                                (VOID)InterlockedCompareExchange(
                                    &Adapter->CddVaCopyFirstNonZeroOffset,
                                    (LONG)(uint32_t)(completed + run_done),
                                    0);
                            }
                            (VOID)InterlockedOr(
                                &Adapter->CddVaCopyByteOr, (LONG)acc);
                            (VOID)InterlockedIncrement(
                                &Adapter->CddVaCopyPagesCopied);
                        }
                        run_done += page_chunk;
                    }
                    /* Publish exactly the pages that copied, even on a DMA
                     * failure mid-run -- identical to the per-page path,
                     * where each successful page reached the backing before
                     * the failing one aborted the present. */
                    if (run_done != 0u) {
                        RtlCopyMemory(
                            batch.BackingCpuAddress, batch.Mapping,
                            run_done);
                    }
                    KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
                    KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
                    KeMemoryBarrier();
                    AgxwMemorySourceAliasBatchUnmapLocked(&batch);
                    if (result != AGXW_DMA_COPY_OK)
                        return STATUS_DEVICE_DATA_ERROR;
                    completed += run_done;
                    continue;
                }
            }
            if (chunk > ByteCount - completed)
                chunk = ByteCount - completed;
            record = &Destination->FallbackRecords[page_index];
            if (record->Alias.Mdl == NULL || record->Backing.Mdl == NULL ||
                record->Backing.CpuAddress == NULL)
                return STATUS_INVALID_DEVICE_STATE;
            mapping = AgxwMemorySourceAliasMapLocked(
                Adapter, &record->Alias, 0u);
            if (mapping == NULL) {
                AgxwCddNoteAliasMapFail(
                    Adapter, page_index, AGXW_CDD_ALIAS_SITE_LINEAR_DEST);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            KeFlushIoBuffers(record->Alias.Mdl, TRUE, TRUE);
            KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            /* Same content-based authority as the batch run above: alias
             * first (skipping the walk when it holds content), walk into the
             * staging page otherwise, destination untouched when both are
             * blank.  No gpu_dirty term -- see the batch-run comment for the
             * two-build measurement that killed it. */
            result = AGXW_DMA_COPY_OK;
            {
                BOOLEAN page_written = FALSE;

                if (AgxwCddSourceAliasBound(Source, page_index)) {
                    PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                        &Source->FallbackRecords[page_index];
                    PVOID overlay = AgxwMemorySourceAliasMapLocked(
                        Adapter, &source_record->Alias, 1u);

                    if (overlay == NULL) {
                        AgxwCddNoteAliasMapFail(
                            Adapter, page_index,
                            AGXW_CDD_ALIAS_SITE_LINEAR_OVERLAY);
                        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
                        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
                        KeMemoryBarrier();
                        AgxwMemorySourceAliasUnmapLocked(
                            Adapter, &record->Alias, mapping, 0u);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }
                    if (AgxwCddSpanHasContent(overlay, chunk)) {
                        RtlCopyMemory(mapping, overlay, chunk);
                        page_written = TRUE;
                    }
                    AgxwMemorySourceAliasUnmapLocked(
                        Adapter, &source_record->Alias, overlay, 1u);
                }
                if (!page_written) {
                    result = agxw_dma_copy_from_gpu(
                        CopySource,
                        SourceVirtualAddress + (uint64_t)completed,
                        Adapter->AllocationShadowStaging, chunk,
                        FailureVa);
                    if (result == AGXW_DMA_COPY_OK &&
                        AgxwCddSpanHasContent(
                            Adapter->AllocationShadowStaging, chunk)) {
                        RtlCopyMemory(
                            mapping, Adapter->AllocationShadowStaging,
                            chunk);
                        page_written = TRUE;
                    }
                }
            }
            if (result == AGXW_DMA_COPY_OK) {
                if (InterlockedCompareExchange(
                        &Adapter->CddVaCopyPagesCopied, 0, 0) <
                    AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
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
                    (VOID)InterlockedOr(
                        &Adapter->CddVaCopyByteOr, (LONG)acc);
                    (VOID)InterlockedIncrement(
                        &Adapter->CddVaCopyPagesCopied);
                }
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
        if (destination_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                adapter, page_index, AGXW_CDD_ALIAS_SITE_FILL_DEST);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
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
            Adapter, destination, TRUE, TRUE, FALSE, NULL, NULL);
        if (NT_SUCCESS(status)) {
            destination_fallback = TRUE;
            destination_resolve_status = STATUS_SUCCESS;
        }
    }
    if (NT_SUCCESS(status) && UseResidentOffsets)
        destination_aperture = DestinationResidentOffset;
    /*
     * WRITE THROUGH THE VIEW THE PANEL IS ACTUALLY SCANNING.
     *
     * A display-live primary has two views of the same surface: the aperture
     * range resolved above, and the driver-owned complete-fallback backing
     * that DCP scans.  The fallback route was only taken when the aperture
     * resolve returned NOT_FOUND, so a primary that resolves BOTH ways took
     * the aperture path and the scanned pages never saw the bytes -- measured
     * with the compositor working: the blit read real pixels
     * (CDD_VA_CONTENT byte_or=0xff, 705 non-zero pages) and wrote 129/129
     * successfully, while SCANOUT_CONTENT stayed byte_or=0x00 across an
     * evenly-spread 64-page sample of the pages the display references.
     *
     * When the destination is the live scanout surface, prefer the fallback
     * route: AgxwCddCopyFallbackRowFromGpuVaLocked writes the alias AND the
     * backing, so one write lands in both views instead of only the one
     * nothing displays.
     */
    if (NT_SUCCESS(status) && !UseResidentOffsets && !destination_fallback &&
        AgxwDisplayScanoutIsLiveForAllocation(Adapter, DestinationAllocation)) {
        NTSTATUS scanned = AgxwMemoryCompleteFallbackReadyLocked(
            Adapter, destination, TRUE, TRUE, FALSE, NULL, NULL);

        if (NT_SUCCESS(scanned)) {
            destination_fallback = TRUE;
            destination_resolve_status = STATUS_SUCCESS;
        }
    }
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
        if (source == NULL) {
            status = STATUS_INVALID_PARAMETER;
            goto exit;
        }
        /* Use the GPU-VA copy engine with the source allocation as its
         * authority overlay.
         *
         * 0.1.535 sampled BOTH views of the SAME bytes inside the
         * same copy, with a live desktop and content on screen:
         *
         *     CDD_VA_CONTENT  byte_or=0x00 nonzero_pages=0/6610
         *     ALIAS_VS_MIRROR alias_byte_or=0xff alias_nonzero=4096/4096
         *
         * Every sampled page of the source's live VidMm alias holds content;
         * the UAT walk behind the same source GPU VA returns zeros.  The blit
         * was faithful all along -- it was faithfully copying the wrong pages,
         * and that is the whole black desktop.  DWM and LogonUI render
         * correctly.
         *
         * The linear GPU-VA helper now receives `source` and applies that
         * evidence page by page: a nonblank bound alias wins; otherwise the
         * UAT walk supplies the bytes. This preserves the measured alias
         * authority while allowing the congruent full-surface fast path.
         *
         * If this ever regresses, re-run the comparison before changing the
         * preference back -- ALIAS_VS_MIRROR vs CDD_VA_CONTENT answers it in
         * one boot ([[source-alias-vs-gpuva-probe]]), and guessing at it cost
         * several sessions. */
        {
            /* A valid BLT must have both the runtime allocation identity and
             * the virtual-address packet. Missing either is malformed and was
             * rejected above/below; the old `source == NULL` condition was
             * both inverted and unsafe because later validation unconditionally
             * dereferences source geometry. */
            if (!UseResidentOffsets && SourceVirtualAddress != 0u &&
                CopySource != NULL && source != NULL) {
                source_va_route = TRUE;
                source_resolve_status = STATUS_SUCCESS;
                status = STATUS_SUCCESS;
                (VOID)InterlockedIncrement(&Adapter->CddVaCopyAttempts);
            }
        }
        if (source_va_route) {
            /* resolved above */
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

            /* TRUE = read-only: this is the CDD blit's SOURCE, which we only
             * ever read.  See the State predicate for why an uncommitted page
             * is still readable from its alias. */
            status = AgxwMemoryCompleteFallbackReadyLocked(
                Adapter, source, FALSE, FALSE,
                TRUE, &fallback_page, &fallback_predicate);
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailPageIndex,
                fallback_page == MAXSIZE_T ? -1 : (LONG)fallback_page);
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailPredicate,
                (LONG)fallback_predicate);
            {
                SIZE_T like_count = 0u;
                SIZE_T last_page = MAXSIZE_T;

                AgxwCddFallbackFailureCensus(
                    source, fallback_predicate, &like_count, &last_page);
                (VOID)InterlockedExchange(
                    &Adapter->CddFallbackFailLikeCount,
                    like_count > (SIZE_T)MAXLONG ? -1 : (LONG)like_count);
                (VOID)InterlockedExchange(
                    &Adapter->CddFallbackFailLastPage,
                    last_page == MAXSIZE_T ? -1 : (LONG)last_page);
                (VOID)InterlockedExchange(
                    &Adapter->CddFallbackScannedPages,
                    (source != NULL &&
                     source->ShadowPageCount <= (SIZE_T)MAXLONG)
                        ? (LONG)source->ShadowPageCount : -1);
            }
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
                /* The 0.1.550 DIAGNOSTIC ROUTE that used to sit here --
                 * "readiness failed but the records exist, force the
                 * fallback route anyway, revert after the reading" -- is
                 * REVERTED.  The reading is in: 0.1.601 measured its exact
                 * failure shape live (ALIAS_MAP_FAIL_AT page=468 site=4,
                 * SCANOUT_WHERE first=0 last=467 longest_run=468, a
                 * deterministic top-third-only desktop).  The readiness scan
                 * refuses precisely because the source shadow is bound only
                 * for a prefix -- an ordinary allocation's records are bound
                 * ONLY where VidMm's 4-KiB groups were fragmented at
                 * UPDATE_PAGE_TABLE time (AgxwValidateOneAllocationShadowPage
                 * Locked binds non-primaries lazily like that) -- and the
                 * row copy it was forced into requires an alias for EVERY
                 * page, so it died at the first direct page, every time.
                 * Overriding a readiness refusal is exactly the "relax the
                 * predicate" fix the census machinery warns against.  Fall
                 * through to the GPU-VA route instead: it reads unbound
                 * (direct-leaf) pages through the UAT walk, which for a
                 * direct leaf IS the live VidMm page, and overlays bound
                 * pages from their live alias -- built for precisely this
                 * mixed bound/unbound shape. */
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
                Adapter, CopySource, SourceVirtualAddress, source,
                destination, (SIZE_T)surface_bytes, &source_va_failure);
            if (!NT_SUCCESS(status))
                goto exit;
            trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;
            goto exit;
        }
    }
    /* The captured 0.1.657 soft stall was this exact shape taking the generic
     * row path: 1964 iterations, two fresh mappings and three global cache
     * flushes per row, all under DeviceLock.  Direct aperture primaries have
     * one byte-identical linear layout, so use the pre-reserved two-window
     * batch path.  Failure never falls through to rows. */
    if (!source_va_route && !source_fallback && !destination_fallback &&
        !ColorFill && RectCount == 1u && delta_x == 0 && delta_y == 0 &&
        source_pitch == destination_pitch &&
        source_pitch == (uint64_t)destination->Width * sizeof(UINT32) &&
        source->Width == destination->Width &&
        source->Height == destination->Height &&
        DestinationRects[0].left == 0 && DestinationRects[0].top == 0 &&
        (uint64_t)DestinationRects[0].right ==
            (uint64_t)destination->Width &&
        (uint64_t)DestinationRects[0].bottom ==
            (uint64_t)destination->Height) {
        uint64_t surface_bytes =
            (uint64_t)destination->Width *
            (uint64_t)destination->Height * sizeof(UINT32);

        if (surface_bytes == 0u ||
            surface_bytes > destination->Plan.allocation_size ||
            surface_bytes > source->Plan.allocation_size ||
            surface_bytes > (uint64_t)MAXSIZE_T) {
            status = STATUS_INVALID_BUFFER_SIZE;
            goto exit;
        }
        status = AgxwCddCopyLinearApertureLocked(
            Adapter, source, source_aperture, destination,
            destination_aperture, (SIZE_T)surface_bytes);
        if (!NT_SUCCESS(status))
            goto exit;
        trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;
        goto exit;
    }
    /* Strided dirty-rectangle transition: keep the destination fallback
     * mapped once across the bounding span and update only the requested row
     * bytes.  STATUS_NOT_SUPPORTED means the portable preflight could not
     * prove the shape fits the fixed batch/source-map budgets, so the small
     * generic path below may still accept it; every operational failure is
     * terminal and never falls back after a partial write. */
    if (source_va_route && !ColorFill && RectCount == 1u) {
        const RECT *rect = &DestinationRects[0];
        uint64_t source_row =
            (uint64_t)((int64_t)rect->top + delta_y);
        uint64_t source_column =
            (uint64_t)((int64_t)rect->left + delta_x);
        uint64_t source_offset =
            source_row * source_pitch +
            source_column * sizeof(UINT32);
        uint64_t destination_offset =
            (uint64_t)(UINT)rect->top * destination_pitch +
            (uint64_t)(UINT)rect->left * sizeof(UINT32);
        SIZE_T row_bytes =
            (SIZE_T)(rect->right - rect->left) * sizeof(UINT32);
        UINT row_count = (UINT)(rect->bottom - rect->top);

        status = destination_fallback
                     ? AgxwCddCopyFallbackRectFromGpuVaLocked(
                           Adapter, CopySource, SourceVirtualAddress,
                           source_offset, source_pitch, source, destination,
                           destination_offset, destination_pitch,
                           row_bytes, row_count, &source_va_failure)
                     : AgxwCddCopyApertureRectFromGpuVaLocked(
                           Adapter, CopySource, SourceVirtualAddress,
                           source_offset, source_pitch, source, destination,
                           destination_aperture, destination_offset,
                           destination_pitch, row_bytes, row_count,
                           &source_va_failure);
        if (NT_SUCCESS(status)) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;
            goto exit;
        }
        if (status != STATUS_NOT_SUPPORTED)
            goto exit;
        status = STATUS_SUCCESS;
    }
    /* Dirty-rectangle compatibility work remains legal only while its entire
     * map count is small.  This preflight runs before the first write and
     * prevents any non-congruent frame from recreating the fullscreen row/
     * page storm through a less obvious rectangle shape. */
    {
        uint32_t row_mappings = 0u;

        for (rect_index = 0u; rect_index < RectCount; rect_index++) {
            const RECT *rect = &DestinationRects[rect_index];
            uint64_t rows =
                (uint64_t)((int64_t)rect->bottom - (int64_t)rect->top);
            uint64_t row_bytes =
                (uint64_t)((int64_t)rect->right - (int64_t)rect->left) *
                sizeof(UINT32);

            if (agxw_cdd_row_map_count_add(
                    rows, row_bytes, ColorFill ? 1u : 2u,
                    &row_mappings) != 0) {
                status = STATUS_NOT_SUPPORTED;
                goto exit;
            }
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
                                       source, destination,
                                       destination_offset,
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
    BOOLEAN batch_usable = TRUE;
    SIZE_T page_index;

    if (Adapter == NULL || Allocation == NULL ||
        Allocation->FallbackRecords == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Whole surface, one mapping per AGXW_SOURCE_ALIAS_BATCH_PAGES run: three
     * map/unmap pairs for the 1452-page primary instead of 1452, and three
     * multi-processor TLB shootdowns per refresh instead of 1452.  An
     * unprovisioned or busy batch window is not a failure to copy -- the
     * per-page window below is the unchanged original path. */
    page_index = 0u;
    while (page_index < Allocation->ShadowPageCount) {
        AGXW_SOURCE_ALIAS_BATCH batch;
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        PVOID source_mapping;
        SIZE_T run = 0u;

        if (batch_usable)
            run = AgxwMemorySourceAliasBatchMapLocked(
                Adapter, Allocation->FallbackRecords, page_index,
                Allocation->ShadowPageCount, &batch, &batch_usable);
        if (run != 0u) {
            SIZE_T bytes = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;

            /* Identical cache maintenance to the per-page sequence below,
             * over the identical physical pages, in three calls instead of
             * three per page: clean the source the compositor just wrote,
             * invalidate the backing DCP scans out, copy, clean the backing. */
            KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
            KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
            KeMemoryBarrier();
            RtlCopyMemory(
                batch.BackingCpuAddress, batch.Mapping, bytes);
            KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
            KeMemoryBarrier();
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInBytes, (LONG64)bytes);
            page_index += run;
            continue;
        }
        record = &Allocation->FallbackRecords[page_index];
        source_mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &record->Alias, 0u);
        if (source_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                Adapter, page_index, AGXW_CDD_ALIAS_SITE_REFRESH_PAGE);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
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
        (VOID)InterlockedIncrement(
            &Adapter->AllocationSourceAliasBatchPerPageCopies);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyInBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
        page_index++;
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

/* A CDD present writes the primary through its aperture/source pages, but a
 * section-backed primary's panel source is the driver-owned complete-fallback
 * backing published by AgxwReferenceDisplayPhysicalPagesLocked.  That backing
 * receives the primary's bytes at map time and on flip cache-hits ONLY -- and
 * CDD blts do not flip.  Every executed blt after the last flip therefore
 * landed in pages DCP never scans: executed counts green, panel permanently
 * stale (measured 0.1.325: CDD executed=54/54, SCANOUT_CONTENT byte_or=0x00,
 * nonzero_pages=0/64, black panel).  Refresh the backing whenever an executed
 * CDD present's destination is display-live.
 *
 * STATUS_NOT_FOUND means the destination has no display-retained complete
 * fallback backing: either nothing is scanning it, or the panel references
 * its aperture pages directly, which the blt already wrote.  Both need no
 * copy, so the caller treats NOT_FOUND as "nothing to refresh". */
NTSTATUS AgxwMemoryRefreshDisplayedFallback(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    BOOLEAN complete = TRUE;
    BOOLEAN live = FALSE;
    SIZE_T index;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    AgxwMemoryLock(Adapter);
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL) {
        AgxwMemoryUnlock(Adapter);
        return STATUS_INVALID_HANDLE;
    }
    if (allocation->FallbackRecords == NULL ||
        allocation->ShadowPageCount == 0u) {
        AgxwMemoryUnlock(Adapter);
        return STATUS_NOT_FOUND;
    }
    /* The copy helper below assumes the complete-fallback shape (every
     * record admitted and aliased); a fragmented partial ledger keeps its
     * existing map-time/cache-hit behaviour rather than risking a partial
     * mutation here. */
    for (index = 0u; index < allocation->ShadowPageCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &allocation->FallbackRecords[index];

        if (record->State != 2u || record->Allocation != allocation ||
            record->PageIndex != index) {
            complete = FALSE;
            break;
        }
        if (InterlockedCompareExchange(
                &record->DisplayReferenceCount, 0, 0) > 0)
            live = TRUE;
    }
    status = (complete && live)
                 ? AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
                       Adapter, allocation)
                 : STATUS_NOT_FOUND;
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
    BOOLEAN direct_backing = FALSE;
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
    /* A runtime-owned direct-scanout primary owns the DCP-safe backing.
     * Its SetVidPnSourceAddress value is a VidMm cookie, not a trustworthy
     * aperture offset, so resolve byte zero from the allocation-owned ledger.
     * Falling through with the caller's address makes resolution miss and
     * provisions a blank fallback mirror even though Honeykrisp renders into
     * the primary's own noncached pages (measured 0.1.614: donor=3, adopt=0,
     * fallback_backed=1, scanout byte_or=0). */
#if AGXW_ENABLE_SCANOUT_ADOPTION
    if (allocation->AdoptSevered) {
        (VOID)InterlockedIncrement(
            &Adapter->AdoptDisplayReferenceFailures);
        return STATUS_INVALID_DEVICE_STATE;
    }
#endif
    if (allocation->DirectScanout) {
        if (allocation->ContentDonor != NULL ||
            allocation->Plan.direct_scanout == 0u ||
            allocation->Plan.primary == 0u ||
            allocation->Plan.shareable == 0u ||
            allocation->Plan.cached != 0u ||
            allocation->Plan.cpu_visible != 0u) {
            (VOID)InterlockedIncrement(
                &Adapter->AdoptDisplayReferenceFailures);
            return STATUS_INVALID_DEVICE_STATE;
        }
        adopted = TRUE;
        direct_backing = TRUE;
        supplied_offset = 0u;
        ApertureOffset = 0u;
    }
#if AGXW_ENABLE_SCANOUT_ADOPTION
    else if (allocation->ContentDonor != NULL) {
        AGXW_ALLOCATION *donor = allocation->ContentDonor;

        /* Legacy two-allocation adoption: this primary's displayed content IS
         * its donor. Resolve and retain the donor's records/mappings, because
         * the adopter's PrimaryAddress says nothing about donor placement. */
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
    if (direct_backing) {
        /* Every primary leaf is deliberately encoded to these allocation-
         * owned 16-KiB records (AgxwValidateOneAllocationShadowPageLocked),
         * so they are the GPU render target as well as the DCP scanout
         * vector. Never resolve or synchronize through the VidMm alias here:
         * doing so copied zero source bytes over completed GPU output on
         * 0.1.615 before the first frame reached DCP. */
        status = AgxwMemoryDirectBackingReadyLocked(
            Adapter, allocation);
        complete_fallback = NT_SUCCESS(status) ? TRUE : FALSE;
    } else {
        status = AgxwResolveDisplayApertureOffsetLocked(
            Adapter, allocation, Length, &ApertureOffset, NULL);
        if (status == STATUS_NOT_FOUND && supplied_offset == 0u) {
            status = AgxwMemoryCompleteFallbackReadyLocked(
                Adapter, allocation, TRUE, TRUE, FALSE, NULL, NULL);
            complete_fallback = NT_SUCCESS(status) ? TRUE : FALSE;
        }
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
                RtlZeroMemory(
                    References,
                    native_count * sizeof(*References));
                return STATUS_INVALID_DEVICE_STATE;
            }
            reference->PhysicalAddress =
                record->Backing.PhysicalPages[0];
            reference->Allocation = allocation;
            reference->Generation = record->Lookup.Generation;
            reference->Record = record;
            reference->Fallback = direct_backing
                ? AGXW_DISPLAY_REFERENCE_DIRECT_BACKING
                : AGXW_DISPLAY_REFERENCE_FALLBACK;
        }
        /* The source alias is CPU-authoritative for every clean page. Copy
         * the complete primary into the already-admitted backing before DCP
         * maps it, so first scanout does not depend on a later dirty rect.
         * All fallible validation and capacity checks have completed; this
         * commit has no partial-failure exit. */
        if (!direct_backing) {
            status = AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
                Adapter, allocation);
            if (!NT_SUCCESS(status)) {
                RtlZeroMemory(
                    References,
                    native_count * sizeof(*References));
                return status;
            }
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
            reference->Fallback = AGXW_DISPLAY_REFERENCE_FALLBACK;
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
        RtlZeroMemory(reference, sizeof(*reference));
    }
}

_Use_decl_annotations_
/* Diagnostic only: name WHY a display reference is refused.  The CDD present
 * path publishes this mask so one boot separates "not our allocation" from a
 * describability/mapping refusal without adding AGXW_ADAPTER fields (the probe
 * pins its size). */
ULONG AgxwDescribeDisplayAllocationRefusal(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    ULONG mask = 0u;

    if (Adapter == NULL || AllocationHandle == NULL)
        return 0x00000001u;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL)
        return 0x00000002u;
    if (!allocation->Describable)
        mask |= 0x00000004u;
    if (!allocation->Plan.cpu_visible)
        mask |= 0x00000008u;
    if (allocation->Plan.vm_private)
        mask |= 0x00000010u;
    if (allocation->Plan.allocation_size == 0u)
        mask |= 0x00000020u;
    if (allocation->Plan.primary)
        mask |= 0x00000040u;
    if (allocation->FallbackRecords != NULL)
        mask |= 0x00000080u;
    if (allocation->ShadowPageCount != 0u)
        mask |= 0x00000100u;
    return mask;
}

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
        (!allocation->Plan.cpu_visible && !allocation->DirectScanout) ||
        allocation->Plan.vm_private ||
        allocation->Plan.allocation_size == 0u) {
        return FALSE;
    }
    /* A destroy-deferred allocation is only waiting for its last reference to
     * drop.  Taking a fresh display reference here would keep it alive forever
     * and scan out a buffer the runtime has already released. */
    if (InterlockedCompareExchange(
            (volatile LONG *)&allocation->DestroyPending, 0, 0) != 0) {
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
    View->ShadowPageCount = (ULONG)allocation->ShadowPageCount;
    View->Width = allocation->Width;
    View->Height = allocation->Height;
    View->Format = allocation->Format;
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwDisplayAllocationGpuWritePendingLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    SIZE_T page_index;

    if (Adapter == NULL || AllocationHandle == NULL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL || !allocation->DirectScanout)
        return FALSE;

    /* A direct primary is the Honeykrisp render target and the DCP surface.
     * Submit validation marks its exact backing pages gpu_dirty before the
     * firmware can write them; completion clears those bits only after the
     * PBE writes are visible. The display worker uses that ownership as the
     * cross-runtime ordering primitive instead of making Triton CPU-wait on
     * a second device's monitored fence. */
    for (page_index = 0u;
         page_index < allocation->ShadowPageCount; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        if (record != NULL && record->Page.gpu_dirty != 0u)
            return TRUE;
    }
    return FALSE;
}

/* TRUE when publishing this allocation would put a never-written buffer on the
 * panel. Only direct-scanout primaries are judged: everything else reaches the
 * panel through a path that already proves its content. */
_Use_decl_annotations_
BOOLEAN AgxwDisplayAllocationNeverWrittenLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL || !allocation->DirectScanout)
        return FALSE;
    /* An adopter reads the donor's pages, so the donor's history is the one
     * that matters. */
    if (allocation->ContentDonor != NULL)
        allocation = allocation->ContentDonor;
    return InterlockedCompareExchange(
               &allocation->GpuWriteCompletedCount, 0, 0) == 0;
}

_Use_decl_annotations_
BOOLEAN AgxwDisplayAllocationDestroyPending(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL)
        return FALSE;
    return InterlockedCompareExchange(
        &allocation->DestroyPending, 0, 0) != 0;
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
    enum agxw_diagnostics_persistence_reason reason;
    NTSTATUS status;

    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC) {
        adapter = device->Adapter;
    }
    if (pOpenAllocation != NULL) {
        flags = pOpenAllocation->Flags.Value;
        count = pOpenAllocation->NumAllocations;
        subresource = pOpenAllocation->SubresourceIndex;
    }
    if (pOpenAllocation != NULL &&
        pOpenAllocation->NumAllocations ==
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS &&
        pOpenAllocation->pOpenAllocation != NULL) {
        DXGKARG_OPENALLOCATION one = *pOpenAllocation;
        UINT opened = 0u;

        status = STATUS_SUCCESS;
        one.NumAllocations = 1u;
        for (UINT index = 0u;
             index < AGXW_ATOMIC_SCANOUT_ALLOCATIONS; index++) {
            one.pOpenAllocation = &pOpenAllocation->pOpenAllocation[index];
            status = AgxwOpenAllocationImpl(hDevice, &one);
            if (!NT_SUCCESS(status))
                break;
            opened++;
        }
        if (!NT_SUCCESS(status) && opened != 0u) {
            DXGKARG_CLOSEALLOCATION close;
            HANDLE handles[AGXW_ATOMIC_SCANOUT_ALLOCATIONS];

            for (UINT index = 0u; index < opened; index++)
                handles[index] =
                    pOpenAllocation->pOpenAllocation[index]
                        .hDeviceSpecificAllocation;
            RtlZeroMemory(&close, sizeof(close));
            close.NumAllocations = opened;
            close.pOpenHandleList = handles;
            (VOID)AgxwCloseAllocation(hDevice, &close);
        }
    } else {
        status = AgxwOpenAllocationImpl(hDevice, pOpenAllocation);
    }
    reason = NT_SUCCESS(status) ? AGXW_DIAG_PERSIST_SUCCESS
                                : AGXW_DIAG_PERSIST_FAILURE;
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
        /* The adapter-memory latches above remain available at COUNTERS.
         * Persistent success records require an explicit FULL run; a real
         * admission failure remains durable at every diagnostics level. */
        AgxwWriteDisplayAllocationTrace(adapter, reason);
        AgxwWriteAdmissionTrace(
            adapter, AGXW_ADMISSION_OPEN_ALLOCATION,
            flags, status, count, subresource,
            pOpenAllocation != NULL &&
                    pOpenAllocation->pOpenAllocation != NULL && count != 0u
                ? (UINT32)pOpenAllocation->pOpenAllocation[0].hAllocation
                : 0u,
            reason);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS AgxwCloseAllocationSingle(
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

NTSTATUS AgxwCloseAllocation(
    HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *pCloseAllocation)
{
    DXGKARG_CLOSEALLOCATION one;
    NTSTATUS status;

    if (pCloseAllocation == NULL ||
        pCloseAllocation->NumAllocations <=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE)
        return AgxwCloseAllocationSingle(hDevice, pCloseAllocation);
    if (pCloseAllocation->NumAllocations !=
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS ||
        pCloseAllocation->pOpenHandleList == NULL)
        return STATUS_INVALID_PARAMETER;
    one = *pCloseAllocation;
    one.NumAllocations = 1u;
    for (UINT index = 0u;
         index < AGXW_ATOMIC_SCANOUT_ALLOCATIONS; index++) {
        one.pOpenHandleList = &pCloseAllocation->pOpenHandleList[index];
        status = AgxwCloseAllocationSingle(hDevice, &one);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DxgkDdiValidateUpdateAllocationProperty (WDDM 2.1)
 *
 * D3DKMTUpdateAllocationProperty lets a user-mode driver retarget an existing
 * allocation's supported segment set, its preferred segment, or its
 * AccessedPhysically bit AFTER creation.  dxgkrnl asks this DDI first, and
 * applies the change only if the miniport agrees.
 *
 * Segment admission is an immutable per-allocation decision. The first
 * native-local gate admits only WC private BOs, while explicit writeback,
 * shared, imported, display, and page-table allocations remain aperture-only.
 * Therefore:
 *
 *   - SupportedSegmentSet must equal the allocation plan;
 *   - the preferred segment and direction must equal the allocation plan;
 *   - AccessedPhysically is decided once, at CreateAllocation, from the
 *     allocation plan.  Flipping it afterwards would invalidate residency and
 *     patch-location decisions that have already been made against the old
 *     value, and this driver has no path to redo them.
 *
 * A request that names those same values is therefore a no-op and is accepted;
 * anything else is refused.  Accepting a change we then would not make is the
 * failure mode worth avoiding here -- VidMm would believe the allocation had
 * moved and page against a segment that does not exist.
 *
 * AgxwAllocationFromDriverHandle recognizes both driver allocation cookies
 * used by this miniport. The plan is immutable after creation, so the live
 * handle's plan is the exact validator authority without a residency change.
 * ------------------------------------------------------------------------- */
_Use_decl_annotations_
NTSTATUS AgxwValidateUpdateAllocationProperty(
    CONST HANDLE hAdapter,
    CONST DXGKARG_VALIDATEUPDATEALLOCPROPERTY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_ALLOCATION *allocation;
    D3DDDI_SEGMENTPREFERENCE preferred = {0};

    if (adapter == NULL || Args == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    (VOID)InterlockedIncrement(&adapter->ValidateUpdateAllocPropertyCount);
    allocation = AgxwAllocationFromDriverHandle(
        Args->hAllocation, adapter);
    if (allocation == NULL)
        goto refuse;
    preferred.SegmentId0 = (UINT)allocation->Plan.preferred_segment;
    preferred.Direction0 = allocation->Plan.primary != 0u ? 1u : 0u;

    if (Args->SetSupportedSegmentSet != 0u &&
        Args->SupportedSegmentSet !=
            allocation->Plan.supported_segment_set) {
        goto refuse;
    }
    if (Args->SetPreferredSegment != 0u &&
        Args->PreferredSegment.Value != preferred.Value) {
        goto refuse;
    }
    if (Args->SetAccessedPhysically != 0u) {
        goto refuse;
    }
    /* Reserved must be zero: a bit this build does not know the meaning of is
     * a property we cannot have validated. */
    if (Args->Reserved != 0u) {
        goto refuse;
    }
    return STATUS_SUCCESS;

refuse:
    (VOID)InterlockedIncrement(
        &adapter->ValidateUpdateAllocPropertyRejectCount);
    return STATUS_INVALID_PARAMETER;
}

typedef struct _AGXW_CREATE_ALLOCATION_DIAGNOSTIC {
    ULONG Stage;
    uint64_t RequestedSize;
    ULONG CacheClass;
} AGXW_CREATE_ALLOCATION_DIAGNOSTIC;

static VOID AgxwWriteAtomicAllocationTrace(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_CREATEALLOCATION *Request,
    const AGXW_CREATE_ALLOCATION_DIAGNOSTIC *Diagnostic,
    NTSTATUS Status,
    UINT32 Phase)
{
    struct agxw_atomic_allocation_trace trace;
    HANDLE key = NULL;
    NTSTATUS open_status;
    UNICODE_STRING value_name;
    enum agxw_diagnostics_persistence_reason reason;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        Request == NULL || Diagnostic == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    reason = Phase == AGXW_ATOMIC_ALLOCATION_TRACE_EXIT &&
                     !NT_SUCCESS(Status)
                 ? AGXW_DIAG_PERSIST_FAILURE
                 : AGXW_DIAG_PERSIST_SUCCESS;
    if (!AgxwDiagnosticsPersistenceEnabled(Adapter, reason))
        return;

    RtlZeroMemory(&trace, sizeof(trace));
    trace.Magic = AGXW_ATOMIC_ALLOCATION_TRACE_MAGIC;
    trace.Version = AGXW_ATOMIC_ALLOCATION_TRACE_VERSION;
    trace.StructSize = (UINT32)sizeof(trace);
    trace.Phase = Phase;
    trace.RequestFlags = Request->Flags.Value;
    trace.NumAllocations = Request->NumAllocations;
    trace.ResourcePrivateSize = Request->PrivateDriverDataSize;
    trace.Status = (INT32)Status;
    trace.FailureStage = Diagnostic->Stage;
    trace.CacheClass = Diagnostic->CacheClass;
    trace.RequestedSize = Diagnostic->RequestedSize;
    trace.Sequence = (UINT32)InterlockedCompareExchange(
        &Adapter->DisplayAllocationTrace.CreateCalls, 0, 0) + 1u;

    if (Request->pAllocationInfo != NULL &&
        Request->NumAllocations != 0u) {
        trace.AllocationPrivateSizes =
            Request->pAllocationInfo[0].PrivateDriverDataSize &
            UINT32_C(0xffff);
        trace.OutputSize0 = (uint64_t)Request->pAllocationInfo[0].Size;
        if (Request->pAllocationInfo[0].hAllocation != NULL)
            trace.OutputHandleMask |= 1u;
        if (Request->NumAllocations > 1u) {
            trace.AllocationPrivateSizes |=
                (Request->pAllocationInfo[1].PrivateDriverDataSize &
                 UINT32_C(0xffff)) << 16;
            trace.OutputSize1 =
                (uint64_t)Request->pAllocationInfo[1].Size;
            if (Request->pAllocationInfo[1].hAllocation != NULL)
                trace.OutputHandleMask |= 2u;
        }
    }
    trace.ResourceOutputPresent = Request->hResource != NULL ? 1u : 0u;

    open_status = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(open_status))
        return;
    RtlInitUnicodeString(
        &value_name, AGXW_ATOMIC_ALLOCATION_TRACE_VALUE_NAME);
    (VOID)ZwSetValueKey(key, &value_name, 0, REG_BINARY,
                        &trace, (ULONG)sizeof(trace));
    ZwClose(key);
}

_Use_decl_annotations_
static NTSTATUS AgxwCreateAllocationImpl(
    HANDLE hAdapter, DXGKARG_CREATEALLOCATION *pCreateAllocation,
    AGXW_CREATE_ALLOCATION_DIAGNOSTIC *Diagnostic)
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

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ENTRY;
    Diagnostic->RequestedSize = 0u;
    Diagnostic->CacheClass = AGXW_CREATE_ALLOCATION_CACHE_UNKNOWN;
    /* ENTRY has several distinct INVALID_PARAMETER returns whose diagnoses are
     * opposite -- bad runtime arguments vs an adapter that went unusable under
     * a healthy-looking runtime. The stage number alone cannot separate them,
     * and the ambiguity cost a full hardware cycle. Name the predicate. */
    if (adapter == NULL || pCreateAllocation == NULL ||
        pCreateAllocation->pAllocationInfo == NULL) {
        if (adapter != NULL)
            AgxwNoteCreateAllocationEntryReason(
                adapter, AGXW_CREATE_ALLOCATION_ENTRY_NULL_ARGS);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwMemoryAdapterReady(adapter)) {
        uint32_t reason = 0u;

        if (adapter->Stopping)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_STOPPING;
        if (!adapter->Started)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NOT_STARTED;
        if (!adapter->HardwarePrepared)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_HARDWARE;
        if (!adapter->FirmwareBooted)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_FIRMWARE;
        if (adapter->Uat == NULL)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_UAT;
        if (InterlockedCompareExchange(
                &adapter->BackingPoolReady, 0, 0) == 0)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_POOL;
        AgxwNoteCreateAllocationEntryReason(adapter, reason);
        return STATUS_INVALID_PARAMETER;
    }
    if ((pCreateAllocation->Flags.Value & ~1u) != 0u) {
        AgxwNoteCreateAllocationEntryReason(
            adapter, AGXW_CREATE_ALLOCATION_ENTRY_BAD_FLAGS);
        return STATUS_INVALID_PARAMETER;
    }

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_CONTRACT;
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
    if (adapter != NULL) {
        (VOID)InterlockedExchange(
            &adapter->CreateAllocationLastDdiFlags,
            (LONG)pCreateAllocation->Flags.Value);
    }
    /* v94 adoption-chain attempt census: count the raw donor/adopt request bits
     * at ENTRY, before validation, so a REFUSED create still counts.  Against
     * the v92 success census (create_scanout_donor_count /
     * create_adopt_content_count) this separates "the UMD never emits the bit"
     * (attempts 0) from "the UMD emits it and the KMD refuses" (attempts >
     * successes, with CREATE_ALLOCATION_FAILURE / ADOPT naming the stage). */
    if (adapter != NULL && AgxwDiagnosticsCountersEnabled(adapter) &&
        private_data != NULL &&
        info->PrivateDriverDataSize >= sizeof(*private_data)) {
        if ((private_data->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0u)
            (VOID)InterlockedIncrement(
                &adapter->CreateScanoutDonorAttemptCount);
        if ((private_data->flags & AGXW_ALLOC_ADOPT_EXISTING) != 0u)
            (VOID)InterlockedIncrement(
                &adapter->CreateAdoptAttemptCount);
    }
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
    Diagnostic->RequestedSize = plan.requested_size;
    Diagnostic->CacheClass = plan.cached
                                 ? AGXW_CREATE_ALLOCATION_CACHE_CACHED
                                 : AGXW_CREATE_ALLOCATION_CACHE_NONCACHED;

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_METADATA;
    allocation = (AGXW_ALLOCATION *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*allocation), AGXW_ALLOCATION_POOL_TAG);
    if (allocation == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(allocation, sizeof(*allocation));

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_SIZE;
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
        Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_PRIMARY_RESERVE;
        status = AgxwMemoryPrimaryArenaReserve(
            adapter, allocation, shadow_pages);
        if (!NT_SUCCESS(status)) {
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return status;
        }
    }
    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_FALLBACK_PROVISION;
    status = AgxwMemoryFallbackRecordsProvision(
        adapter, shadow_pages, allocation, FALSE,
        plan.sparse_shadow == 0u ? TRUE : FALSE,
        AGXW_ALLOCATION_SHADOW_META_TAG,
        &allocation->FallbackRecords);
    if (!NT_SUCCESS(status)) {
        AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
        allocation->Adapter = NULL;
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return status;
    }
    if (plan.primary) {
        Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_PRIMARY_ATTACH;
        status = AgxwMemoryPrimaryArenaAttach(adapter, allocation);
        if (!NT_SUCCESS(status)) {
            AgxwMemoryDestroyAllocationFallbackAdmission(
                adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return status;
        }
    }

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_RESOURCE_METADATA;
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
        resource->AllocationCount = 1u;
    }

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ADMISSION_LIMIT;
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
    allocation->DirectScanout = plan.direct_scanout != 0u ? TRUE : FALSE;
    adapter->AllocationCreateGeneration++;
    if (adapter->AllocationCreateGeneration == 0u)
        adapter->AllocationCreateGeneration++;
    allocation->CreateGeneration = adapter->AllocationCreateGeneration;
#if AGXW_ENABLE_SCANOUT_ADOPTION
    allocation->ScanoutDonor = plan.scanout_donor != 0u ? TRUE : FALSE;
    if (plan.adopt_content != 0u) {
        Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ADOPT;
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
    /* A direct scanout primary owns its DCP-readable pages itself and needs no
     * PID latch.  Only the legacy standalone donor waits for a later adopter. */
    if (allocation->ScanoutDonor && !allocation->Plan.primary) {
        AgxwAdoptLatchDonorLocked(adapter, allocation);
    }
#endif
    AgxwMemoryUnlock(adapter);

    /* This miniport registers the WDDM 2.1 (0x6003) DDI.  Below WDDM 2.2
     * VidMm consumes this union as the byte Alignment member -- the compressed
     * MinimumPageSize/RecommendedPageSize view is a 2.2 reinterpretation of the
     * same four bytes, and the union itself carries no version guard, so
     * nothing in the headers will warn if this is written the wrong way round.
     * Writing the newer view produced the measured non-power-of-two value
     * 0x41000 for CDD's shared primary, so GPUVA mapping failed before
     * CommitVidPn.  A byte-exact 64-KiB alignment, 64-KiB-rounded Size, and
     * the segment's Use64KBPages capability are the documented inputs at this
     * revision that let VidMm select 64-KiB PTEs.  Re-check this the moment
     * AGXW_DDI_INTERFACE_VERSION reaches 0x700A.  VidMm may still convert a
     * range to 4-KiB PTEs in system memory; the admission above provisions
     * every native fallback needed for that conversion. */
    info->Alignment = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;
    info->Size = (SIZE_T)plan.allocation_size;
    info->PitchAlignedSize = 0;
    info->HintedBank.Value = 0;
    info->PreferredSegment.Value = 0;
    info->PreferredSegment.SegmentId0 = (UINT)plan.preferred_segment;
    /* PreferredSegment takes precedence over FromEndOfSegment.  A primary
     * therefore needs the preference's own top-down direction bit as well;
     * leaving Direction0 at zero made VidMm choose offset zero on 0.1.647
     * despite FromEndOfSegment=1, so SetAddress and every VSync cookie stayed
     * unmatchable. */
    info->PreferredSegment.Direction0 = plan.primary ? 1u : 0u;
    info->MmuSet = plan.supported_segment_set;
    info->SupportedWriteSegmentSet = plan.supported_segment_set;

    /* Stage 5: BuildPagingBuffer now implements TRANSFER (and answers
     * DISCARD_CONTENT/NOTIFY_RESIDENCY), so VidMm may evict to system memory.
     * Without this the aperture could never be relieved and the carveout
     * simply filled and stayed full.  System memory only -- evicting into the
     * aperture is what we are trying to relieve. */
    info->EvictionSegmentSet = 0;
    if (!plan.primary)
        info->EvictionSegmentSet = 1u << (AGXW_SEGMENT_APERTURE - 1u);
    info->PhysicalAdapterIndex = 0;
    info->FlagsWddm2.Value = 0;
    info->FlagsWddm2.CpuVisible = plan.cpu_visible;
    /* D3DDDI_ALLOCATIONINFO2::Primary makes Cached (and the other system-
     * memory backing flags) illegal in this KMD output.  PRIMARY admission
     * already excludes WRITEBACK, but retain the explicit output guard at
     * the WDDM boundary so a future policy extension cannot regress desktop
     * topology activation into dxgkrnl's pre-commit rejection. */
    info->FlagsWddm2.Cached = plan.primary ? 0u : plan.cached;
    /* A zero segment offset is a valid VidMm placement, but it is not a
     * usable CRTC_VSYNC retirement cookie: dxgkrnl compares the displayed
     * address against the effective PrimaryAddress it supplied to
     * SetVidPnSourceAddress.  Place scanout primaries from the high end of
     * the aperture so their segment address is nonzero without inventing a
     * second address space or changing the GPUVA contract.  The matching
     * PreferredSegment.Direction0 above is authoritative when a preferred
     * segment is present. */
    info->FlagsWddm2.FromEndOfSegment = plan.primary ? 1u : 0u;
    /* This display path consumes the allocation through DCP's physical-page
     * list, so a scanout primary is genuinely physically accessed.  Without
     * this bit VidMm upgrades our aperture-supported allocation to implicit
     * system memory: 0.1.647/648 then received PrimarySegment/Address 0/0,
     * issued no MAP_APERTURE operation, and could never retire a flip.  Keep
     * ordinary GPUVA render allocations virtual; only the physical scanout
     * class pays for persistent aperture residency. */
    info->FlagsWddm2.AccessedPhysically = plan.primary ? 1u : 0u;
    /* Keep large-page mapping enabled when the UMD permits it; the admitted
     * fallback remains available for a legal later 4-KiB conversion. */
    info->FlagsWddm2.DisableLargePageMapping =
        plan.disable_large_page_mapping;
    info->pAllocationUsageHint = NULL;
    /* The scanned-out primary must not be the allocation VidMm chooses to
     * move; everything else is ordinary. */
    info->AllocationPriority = plan.primary
                                   ? D3DDDI_ALLOCATIONPRIORITY_MAXIMUM
                                   : D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    info->hAllocation = allocation;

    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        if (plan.native_local != 0u) {
            (VOID)InterlockedIncrement64(
                &adapter->LocalSegmentEligibleAllocationCount);
            (VOID)InterlockedExchangeAdd64(
                &adapter->LocalSegmentEligibleAllocationBytes,
                (LONG64)plan.allocation_size);
        }
        if (plan.cached != 0u) {
            (VOID)InterlockedIncrement64(
                &adapter->CreateAllocationCachedCount);
            if (plan.sparse_shadow != 0u) {
                (VOID)InterlockedIncrement64(
                    &adapter->CreateAllocationSparseCachedCount);
            }
        } else {
            (VOID)InterlockedIncrement64(
                &adapter->CreateAllocationWriteCombinedCount);
            if (plan.sparse_shadow != 0u) {
                (VOID)InterlockedIncrement64(
                    &adapter->CreateAllocationSparseWriteCombinedCount);
            }
        }
    }

    /* v92 scanout-candidate census: classify this committed allocation so a
     * single boot shows whether DWM's full-screen composition surfaces are
     * reaching the kmd SHAREABLE (the export fix landed, DirectFlip becomes
     * possible) or still VM-private (the winsys export refusal forces the blt
     * path above the driver).  Non-fallible, gated, atomic; the plan is
     * already the final committed policy for this allocation. */
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        if (plan.shareable) {
            (VOID)InterlockedIncrement(&adapter->CreateShareableCount);
            if (plan.allocation_size >= AGXW_SCANOUT_CANDIDATE_MIN_BYTES) {
                (VOID)InterlockedIncrement(
                    &adapter->CreateScanoutCandidateCount);
            }
        }
        if (plan.scanout_donor) {
            (VOID)InterlockedIncrement(&adapter->CreateScanoutDonorCount);
        }
        if (plan.adopt_content) {
            (VOID)InterlockedIncrement(&adapter->CreateAdoptContentCount);
        }
        if (plan.primary) {
            (VOID)InterlockedIncrement(&adapter->CreatePrimaryCount);
        }
    }

    pCreateAllocation->hResource = resource;
    return STATUS_SUCCESS;
}

/* dxgkrnl permits multiple allocations in one resource only when they are
 * declared in the initial AllocateCb.  Direct scanout uses exactly one such
 * shape: [0] is Honeykrisp's noncached donor and [1] is the runtime primary
 * that adopts it.  Reuse the thoroughly-tested one-allocation creator for
 * each record, then merge their resource metadata before returning the single
 * atomic result to dxgkrnl.  No user-visible partial resource escapes on an
 * error. */
static NTSTATUS AgxwCreateAtomicScanoutPair(
    HANDLE hAdapter, DXGKARG_CREATEALLOCATION *request,
    AGXW_CREATE_ALLOCATION_DIAGNOSTIC *diagnostic)
{
    const struct agxw_resource_private *resource_private;
    const struct agxw_alloc_private *donor_private;
    const struct agxw_alloc_private *primary_private;
    struct agxw_alloc_private derived_primary_private;
    struct agxw_resource_private single_private;
    DXGKARG_CREATEALLOCATION donor_request;
    DXGKARG_CREATEALLOCATION primary_request;
    DXGKARG_DESTROYALLOCATION destroy;
    AGXW_RESOURCE *donor_resource;
    AGXW_RESOURCE *primary_resource;
    AGXW_ALLOCATION *donor;
    AGXW_ALLOCATION *primary;
    HANDLE destroy_list[1];
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const VOID *original_primary_private;
    UINT original_primary_private_size;
    NTSTATUS status;

    if (diagnostic == NULL)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ENTRY;
    diagnostic->RequestedSize = 0u;
    diagnostic->CacheClass = AGXW_CREATE_ALLOCATION_CACHE_UNKNOWN;
    if (adapter != NULL && request != NULL) {
        (VOID)InterlockedExchange(
            &adapter->CreateAllocationLastDdiFlags,
            (LONG)request->Flags.Value);
    }
    if (request == NULL || request->pAllocationInfo == NULL ||
        !request->Flags.Resource ||
        request->NumAllocations != AGXW_ATOMIC_SCANOUT_ALLOCATIONS ||
        request->PrivateDriverDataSize != sizeof(*resource_private))
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_CONTRACT;
    resource_private = (const struct agxw_resource_private *)
        request->pPrivateDriverData;
    donor_private = (const struct agxw_alloc_private *)
        request->pAllocationInfo[0].pPrivateDriverData;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_RESOURCE;
    if (agxw_resource_private_validate(
            resource_private, request->PrivateDriverDataSize) != 0 ||
        resource_private->allocation_count !=
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_DONOR_BLOB;
    if (agxw_alloc_private_validate(
            donor_private,
            request->pAllocationInfo[0].PrivateDriverDataSize) != 0)
        return STATUS_INVALID_PARAMETER;
    diagnostic->RequestedSize = donor_private->size;
    /* dxgkrnl accepts and forwards the two-allocation resource, but on the
     * live WDDM 2.1 callback path it does not preserve allocation #1's UMD
     * private blob (0.1.611: resource and donor validated, stage 13 failed on
     * every one of four DWM buffers).  Allocation #1 is not an independent
     * caller-controlled shape: by definition of this exact atomic envelope it
     * is the same-sized adopter of allocation #0.  Derive that private record
     * in the KMD from the already-validated donor, then feed it to the ordinary
     * one-allocation implementation.  This keeps the policy fail-closed while
     * avoiding dependence on metadata dxgkrnl discards. */
    derived_primary_private = *donor_private;
    derived_primary_private.flags &=
        ~(AGXW_ALLOC_SCANOUT_DONOR | AGXW_ALLOC_WRITEBACK |
          AGXW_ALLOC_VM_PRIVATE | AGXW_ALLOC_NO_CPU_MAP |
          AGXW_ALLOC_PITCH_ALIGN128);
    derived_primary_private.flags |=
        AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE |
        AGXW_ALLOC_ADOPT_EXISTING;
    primary_private = &derived_primary_private;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_PRIMARY_BLOB;
    if (agxw_alloc_private_validate(
            primary_private, sizeof(derived_primary_private)) != 0)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_DONOR_FLAGS;
    if ((donor_private->flags & AGXW_ALLOC_SCANOUT_DONOR) == 0u ||
        (donor_private->flags &
         (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING)) != 0u)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_PRIMARY_FLAGS;
    if ((primary_private->flags &
         (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING)) !=
            (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING) ||
        (primary_private->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0u)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_SIZE_OVERFLOW;
    if (donor_private->size >
            UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK ||
        primary_private->size >
            UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_SIZE_MISMATCH;
    if (((donor_private->size + AGXW_WDDM_LARGE_PAGE_MASK) &
         ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK) !=
            ((primary_private->size + AGXW_WDDM_LARGE_PAGE_MASK) &
             ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK))
        return STATUS_INVALID_PARAMETER;

    donor_request = *request;
    donor_request.pPrivateDriverData = NULL;
    donor_request.PrivateDriverDataSize = 0u;
    donor_request.hResource = NULL;
    donor_request.NumAllocations = 1u;
    donor_request.pAllocationInfo = &request->pAllocationInfo[0];
    status = AgxwCreateAllocationImpl(
        hAdapter, &donor_request, diagnostic);
    if (!NT_SUCCESS(status))
        return status;

    single_private = *resource_private;
    single_private.allocation_count = 1u;
    primary_request = *request;
    primary_request.pPrivateDriverData = &single_private;
    primary_request.PrivateDriverDataSize = sizeof(single_private);
    primary_request.hResource = NULL;
    primary_request.NumAllocations = 1u;
    primary_request.pAllocationInfo = &request->pAllocationInfo[1];
    original_primary_private =
        request->pAllocationInfo[1].pPrivateDriverData;
    original_primary_private_size =
        request->pAllocationInfo[1].PrivateDriverDataSize;
    request->pAllocationInfo[1].pPrivateDriverData =
        &derived_primary_private;
    request->pAllocationInfo[1].PrivateDriverDataSize =
        sizeof(derived_primary_private);
    status = AgxwCreateAllocationImpl(
        hAdapter, &primary_request, diagnostic);
    request->pAllocationInfo[1].pPrivateDriverData =
        (PVOID)original_primary_private;
    request->pAllocationInfo[1].PrivateDriverDataSize =
        original_primary_private_size;
    if (!NT_SUCCESS(status)) {
        RtlZeroMemory(&destroy, sizeof(destroy));
        destroy_list[0] = request->pAllocationInfo[0].hAllocation;
        destroy.hResource = donor_request.hResource;
        destroy.NumAllocations = 1u;
        destroy.pAllocationList = destroy_list;
        destroy.Flags.DestroyResource = 1u;
        (VOID)AgxwDestroyAllocation(hAdapter, &destroy);
        request->pAllocationInfo[0].hAllocation = NULL;
        return status;
    }

    donor_resource = (AGXW_RESOURCE *)donor_request.hResource;
    primary_resource = (AGXW_RESOURCE *)primary_request.hResource;
    donor = (AGXW_ALLOCATION *)request->pAllocationInfo[0].hAllocation;
    primary = (AGXW_ALLOCATION *)request->pAllocationInfo[1].hAllocation;
    AgxwMemoryLock(adapter);
    if (!AgxwResourceValid(donor_resource, adapter) ||
        !AgxwResourceValid(primary_resource, adapter) ||
        !AgxwAllocationValid(donor, adapter) ||
        !AgxwAllocationValid(primary, adapter) ||
        donor_resource->Allocation != donor ||
        primary_resource->Allocation != primary ||
        donor->Resource != donor_resource ||
        primary->Resource != primary_resource ||
        primary->ContentDonor != donor || donor->ContentAdopter != primary) {
        AgxwMemoryUnlock(adapter);
        /* The second create succeeded, so preserve adopter-before-donor order. */
        RtlZeroMemory(&destroy, sizeof(destroy));
        destroy_list[0] = primary;
        destroy.hResource = primary_resource;
        destroy.NumAllocations = 1u;
        destroy.pAllocationList = destroy_list;
        destroy.Flags.DestroyResource = 1u;
        (VOID)AgxwDestroyAllocation(hAdapter, &destroy);
        RtlZeroMemory(&destroy, sizeof(destroy));
        destroy_list[0] = donor;
        destroy.hResource = donor_resource;
        destroy.NumAllocations = 1u;
        destroy.pAllocationList = destroy_list;
        destroy.Flags.DestroyResource = 1u;
        (VOID)AgxwDestroyAllocation(hAdapter, &destroy);
        request->pAllocationInfo[0].hAllocation = NULL;
        request->pAllocationInfo[1].hAllocation = NULL;
        return STATUS_INVALID_DEVICE_STATE;
    }
    donor_resource->SecondAllocation = primary;
    donor_resource->AllocationCount = AGXW_ATOMIC_SCANOUT_ALLOCATIONS;
    primary->Resource = donor_resource;
    primary_resource->Allocation = NULL;
    primary_resource->Magic = 0u;
    primary_resource->Adapter = NULL;
    AgxwMemoryUnlock(adapter);
    ExFreePoolWithTag(primary_resource, AGXW_RESOURCE_POOL_TAG);
    request->hResource = donor_resource;
    return STATUS_SUCCESS;
}

static VOID AgxwRecordCreateAllocationFailure(
    PAGXW_ADAPTER Adapter,
    const AGXW_CREATE_ALLOCATION_DIAGNOSTIC *Diagnostic,
    NTSTATUS Status)
{
    if (Adapter == NULL || Diagnostic == NULL)
        return;

    AgxwMemoryLock(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureStage, (LONG)Diagnostic->Stage);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureStatus, (LONG)Status);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureRequestedSizeLow,
        (LONG)(uint32_t)Diagnostic->RequestedSize);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureRequestedSizeHigh,
        (LONG)(uint32_t)(Diagnostic->RequestedSize >> 32));
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureCacheClass,
        (LONG)Diagnostic->CacheClass);
    (VOID)InterlockedIncrement(&Adapter->CreateAllocationFailureCount);
    AgxwMemoryUnlock(Adapter);
}

_Use_decl_annotations_
NTSTATUS AgxwCreateAllocation(HANDLE hAdapter,
                              DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT32 flags = 0u;
    UINT32 count = 0u;
    UINT32 privateSizes = 0u;
    AGXW_CREATE_ALLOCATION_DIAGNOSTIC diagnostic;
    enum agxw_diagnostics_persistence_reason reason;
    BOOLEAN atomic_request;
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
    atomic_request = pCreateAllocation != NULL &&
                     pCreateAllocation->NumAllocations ==
                         AGXW_ATOMIC_SCANOUT_ALLOCATIONS;
    RtlZeroMemory(&diagnostic, sizeof(diagnostic));
    diagnostic.Stage = AGXW_CREATE_ALLOCATION_FAILURE_ENTRY;
    diagnostic.CacheClass = AGXW_CREATE_ALLOCATION_CACHE_UNKNOWN;
    if (atomic_request) {
        AgxwWriteAtomicAllocationTrace(
            adapter, pCreateAllocation, &diagnostic,
            STATUS_PENDING, AGXW_ATOMIC_ALLOCATION_TRACE_ENTRY);
    }

    /* Reclaim any deferred retirements first: their backing is exactly the
     * memory this create is about to ask for. */
    AgxwReapPendingDestroyAllocations(adapter);
    status = atomic_request
                 ? AgxwCreateAtomicScanoutPair(
                       hAdapter, pCreateAllocation, &diagnostic)
                 : AgxwCreateAllocationImpl(
                       hAdapter, pCreateAllocation, &diagnostic);
    if (status == STATUS_INSUFFICIENT_RESOURCES) {
        /* A reference may have dropped while the create was running. One
         * bounded retry costs nothing and converts a spurious
         * D3DERR_OUTOFVIDEOMEMORY into a normal allocation. */
        if (atomic_request) {
            AgxwWriteAtomicAllocationTrace(
                adapter, pCreateAllocation, &diagnostic, status,
                AGXW_ATOMIC_ALLOCATION_TRACE_RETRY);
        }
        AgxwReapPendingDestroyAllocations(adapter);
        status = atomic_request
                     ? AgxwCreateAtomicScanoutPair(
                           hAdapter, pCreateAllocation, &diagnostic)
                     : AgxwCreateAllocationImpl(
                           hAdapter, pCreateAllocation, &diagnostic);
    }
    if (!NT_SUCCESS(status))
        AgxwRecordCreateAllocationFailure(adapter, &diagnostic, status);
    reason = NT_SUCCESS(status) ? AGXW_DIAG_PERSIST_SUCCESS
                                : AGXW_DIAG_PERSIST_FAILURE;
    if (atomic_request) {
        AgxwWriteAtomicAllocationTrace(
            adapter, pCreateAllocation, &diagnostic, status,
            AGXW_ATOMIC_ALLOCATION_TRACE_EXIT);
    }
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
        /* The adapter-memory latches above remain available at COUNTERS.
         * Persistent success records require an explicit FULL run; a real
         * admission failure remains durable at every diagnostics level. */
        AgxwWriteDisplayAllocationTrace(adapter, reason);
        AgxwWriteAdmissionTrace(
            adapter,
            AGXW_ADMISSION_CREATE_ALLOCATION, flags, status, count,
            privateSizes,
            pCreateAllocation != NULL &&
                    pCreateAllocation->pAllocationInfo != NULL && count != 0u
                ? (UINT32)pCreateAllocation->pAllocationInfo[0].Size
                : 0u,
            reason);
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

    /* DxgkDdiDescribeAllocation documents SUCCESS/INVALID_PARAMETER only, so
     * STATUS_GRAPHICS_INVALID_FREQUENCY was an illegal return. It also fired
     * whenever ActiveRefreshHz was not exactly 60 or 120 -- including 0, its
     * value before the first mode set. */
    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ &&
        refresh_hz != ASI_DISP_J414S_REFRESH_HZ) {
        return STATUS_INVALID_PARAMETER;
    }

    pDescribeAllocation->Width = width;
    pDescribeAllocation->Height = height;
    pDescribeAllocation->Format = format;
    pDescribeAllocation->MultisampleMethod.NumSamples = 1u;
    pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0u;
    /* MUST equal the VidPN target mode's VSyncFreq (AppleDisplay.c ~2400).
     * This reported a rounded refresh_hz/1 = 60/1 while the only target mode we
     * publish is 2892500/48209 (59.99917 Hz). D3DKMTSetDisplayMode -- reached
     * ONLY on the exclusive-fullscreen path -- compares a primary's description
     * against the committed mode, so the two disagreed exactly when it mattered
     * and never otherwise. Measured 2026-08-19: SetFullscreenState returned
     * DXGI_ERROR_DEVICE_REMOVED for both flip and blt with no TDR and no PnP
     * restart, i.e. dxgkrnl faulted the mode set rather than resetting us. */
    AppleDisplayLibraryGetVSyncFrequency(
        &adapter->Display,
        &pDescribeAllocation->RefreshRate.Numerator,
        &pDescribeAllocation->RefreshRate.Denominator);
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
    enum agxw_diagnostics_persistence_reason reason;
    NTSTATUS status =
        AgxwDescribeAllocationImpl(hAdapter, pDescribeAllocation);

    reason = NT_SUCCESS(status) ? AGXW_DIAG_PERSIST_SUCCESS
                                : AGXW_DIAG_PERSIST_FAILURE;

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
        /* The adapter-memory latches above remain available at COUNTERS.
         * Persistent success records require an explicit FULL run; a real
         * admission failure remains durable at every diagnostics level. */
        AgxwWriteDisplayAllocationTrace(adapter, reason);
        AgxwWriteAdmissionTrace(
            adapter,
            AGXW_ADMISSION_DESCRIBE_ALLOCATION, 0u, status,
            pDescribeAllocation != NULL ? pDescribeAllocation->Width : 0u,
            pDescribeAllocation != NULL ? pDescribeAllocation->Height : 0u,
            pDescribeAllocation != NULL
                ? (UINT32)pDescribeAllocation->Format
                : 0u,
            reason);
    }
    return status;
}

_Use_decl_annotations_
/* Retire one allocation's backing under DeviceLock.
 *
 * Split out of AgxwDestroyAllocation so the deferred reaper runs the identical
 * transactional sequence: prove the whole record registry, then remove it.
 * On success the caller owns *Retired and must finish teardown outside the
 * lock (the admission destroy takes its own locks). */
static NTSTATUS AgxwRetireAllocationBackingLocked(
    PAGXW_ADAPTER adapter, AGXW_ALLOCATION *allocation)
{
    AGXW_ALLOCATION **link;

    link = &adapter->AllocationList;
    while (*link != NULL && *link != allocation) {
        link = &(*link)->Next;
    }
    if (*link != allocation || adapter->AllocationCount == 0u) {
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
    AgxwDirectBindingRemoveAllocationLocked(
        adapter, (uintptr_t)allocation, allocation->CreateGeneration);
    *link = allocation->Next;
    adapter->AllocationCount--;
    (VOID)InterlockedExchangeAdd(
        &adapter->AllocationFallbackCapacity,
        -(LONG)allocation->ShadowPageCount);
    if (allocation->Resource != NULL &&
        AgxwResourceValid(allocation->Resource, adapter) &&
        allocation->Resource->Allocation == allocation) {
        allocation->Resource->Allocation = NULL;
    } else if (allocation->Resource != NULL &&
               AgxwResourceValid(allocation->Resource, adapter) &&
               allocation->Resource->SecondAllocation == allocation) {
        allocation->Resource->SecondAllocation = NULL;
    }
    allocation->Magic = 0;
    allocation->Resource = NULL;
    allocation->Next = NULL;
    return STATUS_SUCCESS;
}

/* Is every per-allocation reference gone? These are the only references that
 * can legally reach the backing after the runtime handle is dead. */
static BOOLEAN AgxwAllocationQuiescentLocked(const AGXW_ALLOCATION *allocation)
{
    return allocation->OpenCount == 0u &&
           InterlockedCompareExchange(
               (volatile LONG *)&allocation->DisplayReferenceCount, 0, 0) == 0 &&
           InterlockedCompareExchange(
               (volatile LONG *)&allocation->SubmissionReferenceCount, 0, 0) == 0 &&
           InterlockedCompareExchange(
               (volatile LONG *)&allocation->ReadMappingReferenceCount,
               0, 0) == 0;
}

/* Reclaim allocations whose destroy was deferred and whose last reference has
 * since dropped. Runs the retirement under DeviceLock, finishes each teardown
 * outside it, and stops at the first entry that cannot retire so a permanently
 * wedged record cannot spin this loop. */
VOID AgxwReapPendingDestroyAllocations(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(
            &Adapter->DestroyAllocationPendingCount, 0, 0) == 0)
        return;

    for (;;) {
        AGXW_ALLOCATION *victim = NULL;
        AGXW_ALLOCATION *candidate;

        AgxwMemoryLock(Adapter);
        for (candidate = Adapter->AllocationList; candidate != NULL;
             candidate = candidate->Next) {
            if (InterlockedCompareExchange(
                    &candidate->DestroyPending, 0, 0) == 0)
                continue;
            if (!AgxwAllocationQuiescentLocked(candidate))
                continue;
            if (NT_SUCCESS(AgxwRetireAllocationBackingLocked(
                    Adapter, candidate))) {
                victim = candidate;
            }
            break;
        }
        if (victim != NULL) {
            (VOID)InterlockedDecrement(
                &Adapter->DestroyAllocationPendingCount);
            (VOID)InterlockedIncrement(
                &Adapter->DestroyAllocationReapedCount);
        }
        AgxwMemoryUnlock(Adapter);

        if (victim == NULL)
            return;
        AgxwMemoryDestroyAllocationFallbackAdmission(Adapter, victim);
        victim->Adapter = NULL;
        ExFreePoolWithTag(victim, AGXW_ALLOCATION_POOL_TAG);
    }
}

static NTSTATUS AgxwDestroyAllocationSingle(
    HANDLE hAdapter,
    const DXGKARG_DESTROYALLOCATION *pDestroyAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_ALLOCATION *allocation = NULL;
    AGXW_RESOURCE *resource;
    NTSTATUS retire_status;
    BOOLEAN retired = FALSE;
    BOOLEAN request_display_reap = FALSE;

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
    if (resource != NULL &&
        ((resource->Allocation != NULL &&
          resource->Allocation != allocation) ||
         (resource->SecondAllocation != NULL &&
          resource->SecondAllocation != allocation)) &&
        pDestroyAllocation->Flags.DestroyResource) {
        /* Never destroy a resource while its allocation still exists. */
        return STATUS_INVALID_DEVICE_STATE;
    }

    (VOID)InterlockedIncrement(&adapter->DestroyAllocationCalls);
    /* Opportunistic: a destroy is the most likely moment for an earlier
     * deferral to have become reapable. */
    AgxwReapPendingDestroyAllocations(adapter);

    if (allocation != NULL) {
        AgxwMemoryLock(adapter);

        /* A cached VM snapshot owns only allocation identity while inactive,
         * so destroy must detach every current cache that names this object.
         * An active borrower keeps its detached snapshot and submission
         * lifetime until completion; an inactive snapshot releases here and
         * can never pin deferred destroy waiting for a future mutation. */
        AgxwInvalidateUserUatReadRetentionAllocationLocked(
            adapter, allocation);

        /* Only per-allocation references may block retirement.  This used to
         * additionally refuse whenever the ADAPTER had any submission accepted,
         * any publication in flight, or any GPU-write-owned shadow page --
         * conditions that are essentially always true under a compositor
         * presenting at 60 Hz.  Since dxgkrnl does not retry a failed
         * DestroyAllocation, that turned every concurrent destroy into a
         * permanent backing-pool lease leak, and the pool then answered
         * D3DERR_OUTOFVIDEOMEMORY on a machine with a gigabyte free.  The
         * per-allocation counters below are the real safety property: a
         * submission holds SubmissionReferenceCount for exactly as long as it
         * can reach this allocation's shadow pages (including while it owns
         * them for GPU write), a cached VM mapping holds
         * ReadMappingReferenceCount until invalidation, and display references
         * are counted the same way. */
        if (!AgxwAllocationQuiescentLocked(allocation)) {
            /* Kill the runtime handle now, retire the backing later. */
            if (InterlockedCompareExchange(
                    &allocation->DestroyPending, 1, 0) == 0) {
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationDeferredCount);
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationPendingCount);
            }
            if (InterlockedCompareExchange(
                    &allocation->DisplayReferenceCount, 0, 0) != 0) {
                request_display_reap = TRUE;
            }
            if (allocation->Resource != NULL &&
                AgxwResourceValid(allocation->Resource, adapter) &&
                allocation->Resource->Allocation == allocation) {
                allocation->Resource->Allocation = NULL;
            } else if (allocation->Resource != NULL &&
                       AgxwResourceValid(allocation->Resource, adapter) &&
                       allocation->Resource->SecondAllocation == allocation) {
                allocation->Resource->SecondAllocation = NULL;
            }
            allocation->Resource = NULL;
            AgxwMemoryUnlock(adapter);
            if (request_display_reap) {
                (VOID)InterlockedExchange(
                    &adapter->DisplayRetirementReapRequested, 1);
                AgxwQueueDisplayFlipWorker(adapter);
            }
            if (pDestroyAllocation->Flags.DestroyResource) {
                resource->Magic = 0;
                ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
            }
            return STATUS_SUCCESS;
        }

        retire_status = AgxwRetireAllocationBackingLocked(adapter, allocation);
        if (NT_SUCCESS(retire_status)) {
            retired = TRUE;
        } else {
            /* The record registry is inconsistent -- do not free, but do not
             * refuse either: leave it pending so the reaper can retry rather
             * than leaking the lease outright. */
            if (InterlockedCompareExchange(
                    &allocation->DestroyPending, 1, 0) == 0) {
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationBusyCount);
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationPendingCount);
            }
            if (InterlockedCompareExchange(
                    &allocation->DisplayReferenceCount, 0, 0) != 0) {
                request_display_reap = TRUE;
            }
        }
        AgxwMemoryUnlock(adapter);

        if (request_display_reap) {
            (VOID)InterlockedExchange(
                &adapter->DisplayRetirementReapRequested, 1);
            AgxwQueueDisplayFlipWorker(adapter);
        }

        if (retired) {
            (VOID)InterlockedIncrement(&adapter->DestroyAllocationFreed);
            AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        }
    }

    if (pDestroyAllocation->Flags.DestroyResource) {
        resource->Magic = 0;
        ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwDestroyAllocation(
    HANDLE hAdapter,
    const DXGKARG_DESTROYALLOCATION *pDestroyAllocation)
{
    DXGKARG_DESTROYALLOCATION one;
    HANDLE ordered[AGXW_ATOMIC_SCANOUT_ALLOCATIONS];
    AGXW_ALLOCATION *first;
    AGXW_ALLOCATION *second;
    NTSTATUS status;

    if (pDestroyAllocation == NULL ||
        pDestroyAllocation->NumAllocations <=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE)
        return AgxwDestroyAllocationSingle(hAdapter, pDestroyAllocation);
    if (pDestroyAllocation->NumAllocations !=
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS ||
        pDestroyAllocation->pAllocationList == NULL)
        return STATUS_INVALID_PARAMETER;

    first = (AGXW_ALLOCATION *)pDestroyAllocation->pAllocationList[0];
    second = (AGXW_ALLOCATION *)pDestroyAllocation->pAllocationList[1];
    /* Retire the adopter before the donor regardless of dxgkrnl's list order. */
    if (first != NULL && second != NULL && first->ContentAdopter == second) {
        ordered[0] = second;
        ordered[1] = first;
    } else {
        ordered[0] = first;
        ordered[1] = second;
    }
    for (ULONG index = 0u;
         index < AGXW_ATOMIC_SCANOUT_ALLOCATIONS; index++) {
        RtlZeroMemory(&one, sizeof(one));
        one.NumAllocations = 1u;
        one.pAllocationList = &ordered[index];
        status = AgxwDestroyAllocationSingle(hAdapter, &one);
        if (!NT_SUCCESS(status))
            return status;
    }
    if (pDestroyAllocation->Flags.DestroyResource) {
        RtlZeroMemory(&one, sizeof(one));
        one.hResource = pDestroyAllocation->hResource;
        one.Flags.DestroyResource = 1u;
        status = AgxwDestroyAllocationSingle(hAdapter, &one);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * v52 backing-pool and CreateAllocation diagnostics.
 *
 * Lease/release and the failure latch both mutate under DeviceLock. Walk the
 * bitmap under that same lock so each used/free/largest-run triple is exact and
 * the multi-field CreateAllocation record cannot be torn across failures.
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
VOID AgxwFillMemoryDiagnostics(
    PAGXW_ADAPTER Adapter, struct agxw_paging_diagnostics *Diagnostics)
{
    struct agxw_backing_pool_zone_stats cached = {0};
    struct agxw_backing_pool_zone_stats noncached = {0};

    if (Adapter == NULL || Diagnostics == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    AgxwMemoryLock(Adapter);
    Diagnostics->backing_pool_lease_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseCount, 0, 0);
    Diagnostics->backing_pool_leased_pages =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0);
    Diagnostics->backing_pool_high_water_pages =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolHighWaterPages, 0, 0);
    Diagnostics->backing_pool_elastic_pages =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolElasticPages, 0, 0);
    Diagnostics->backing_pool_elastic_failures =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolElasticFailures, 0, 0);
    Diagnostics->backing_pool_cached_spill_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolCachedSpillCount, 0, 0);
    Diagnostics->backing_pool_lease_failures =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseFailures, 0, 0);
    if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) != 0 &&
        Adapter->BackingPoolBitmapBuffer != NULL &&
        Adapter->BackingPoolPageCount == AGXW_BACKING_POOL_V1_PAGE_COUNT &&
        agxw_backing_pool_zone_stats(
            (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
            Adapter->BackingPoolPageCount,
            Adapter->BackingPoolPartition.kmd_cached_first_page,
            Adapter->BackingPoolPartition.kmd_cached_page_count,
            &cached) ==
            AGXW_BACKING_POOL_OK &&
        agxw_backing_pool_zone_stats(
            (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
            Adapter->BackingPoolPageCount,
            Adapter->BackingPoolPartition.kmd_noncached_first_page,
            Adapter->BackingPoolPartition.kmd_noncached_page_count,
            &noncached) ==
            AGXW_BACKING_POOL_OK) {
        Diagnostics->backing_pool_cached_used_pages = cached.used_pages;
        Diagnostics->backing_pool_cached_free_pages = cached.free_pages;
        Diagnostics->backing_pool_cached_largest_free_run =
            cached.largest_free_run;
        Diagnostics->backing_pool_noncached_used_pages = noncached.used_pages;
        Diagnostics->backing_pool_noncached_free_pages = noncached.free_pages;
        Diagnostics->backing_pool_noncached_largest_free_run =
            noncached.largest_free_run;
    }
    Diagnostics->create_allocation_failure_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureCount, 0, 0);
    Diagnostics->alias_map_null_map_failed =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapNullMapFailed, 0, 0);
    Diagnostics->alias_map_fail_byte_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapFailByteCount, 0, 0);
    Diagnostics->alias_map_fail_byte_offset =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapFailByteOffset, 0, 0);
    Diagnostics->cdd_fallback_row_bad_param =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddFallbackRowBadParam, 0, 0);
    Diagnostics->cdd_fallback_row_bad_address =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddFallbackRowBadAddress, 0, 0);
    Diagnostics->alias_map_null_no_mdl = (uint32_t)InterlockedCompareExchange(
        &Adapter->AliasMapNullNoMdl, 0, 0);
    Diagnostics->alias_map_null_slot_busy =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapNullSlotBusy, 0, 0);
    Diagnostics->create_allocation_failure_stage =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureStage, 0, 0);
    Diagnostics->create_allocation_failure_status =
        InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureStatus, 0, 0);
    Diagnostics->create_allocation_failure_requested_size_low =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureRequestedSizeLow, 0, 0);
    Diagnostics->create_allocation_failure_requested_size_high =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureRequestedSizeHigh, 0, 0);
    Diagnostics->destroy_allocation_busy_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationBusyCount, 0, 0);
    Diagnostics->destroy_allocation_deferred_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationDeferredCount, 0, 0);
    Diagnostics->destroy_allocation_pending_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationPendingCount, 0, 0);
    Diagnostics->destroy_allocation_calls =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationCalls, 0, 0);
    Diagnostics->destroy_allocation_freed =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationFreed, 0, 0);
    Diagnostics->display_flip_poisoned =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0);
    Diagnostics->display_flip_poison_reason =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisonReason, 0, 0);
    Diagnostics->create_allocation_last_ddi_flags =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationLastDdiFlags, 0, 0);
    Diagnostics->cdd_copy_source_byte_or =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddCopySourceByteOr, 0, 0);
    Diagnostics->cdd_copy_source_nonzero_chunks =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddCopySourceNonZeroChunks, 0, 0);
    Diagnostics->cdd_copy_source_chunks =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddCopySourceChunks, 0, 0);
    Diagnostics->destroy_allocation_reaped_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationReapedCount, 0, 0);
    Diagnostics->create_allocation_failure_cache_class =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureCacheClass, 0, 0);
    Diagnostics->create_allocation_cached_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationCachedCount, 0, 0);
    Diagnostics->create_allocation_write_combined_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationWriteCombinedCount, 0, 0);
    Diagnostics->create_allocation_sparse_cached_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationSparseCachedCount, 0, 0);
    Diagnostics->create_allocation_sparse_write_combined_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationSparseWriteCombinedCount, 0, 0);
    AgxwMemoryUnlock(Adapter);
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
#define AGXW_DIAG_SCANOUT_SUBPAGES \
    ((SIZE_T)(NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE))

typedef struct _AGXW_DIAG_SAMPLE_MDL {
    MDL Mdl;
    PFN_NUMBER Pfns[AGXW_DIAG_SCANOUT_SAMPLE_MAX *
                    (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE)];
} AGXW_DIAG_SAMPLE_MDL;

/* Full-surface content scan.  Walks every retained scanout page in windows,
 * full byte-OR, no stride and no sampling.  PASSIVE only. */
VOID AgxwDiagScanoutFullScan(
    PAGXW_ADAPTER Adapter, struct agxw_paging_diagnostics *Diagnostics,
    LONG Cached, AGXW_DIAG_SAMPLE_MDL *Scratch)
{
    /* The caller's MDL scratch is reused deliberately: a second one here is
     * ~2 KiB that the linked-kernel-stack budget will not absorb once this
     * helper inlines (measured frame 0x1460 against a 0x1000 ceiling). */
    const uint64_t *full;
    LONG total;
    LONG done = 0;
    uint32_t byte_or = 0u;
    uint32_t nonzero_pages = 0u;
    uint32_t scanned = 0u;
    uint32_t first_nonzero = 0xffffffffu;
    uint32_t last_nonzero = 0u;
    uint32_t run = 0u;
    uint32_t longest_run = 0u;

    Diagnostics->scanout_first_nonzero_page = 0u;
    Diagnostics->scanout_last_nonzero_page = 0u;
    Diagnostics->scanout_longest_run_pages = 0u;
    Diagnostics->scanout_accum_byte_or = 0u;
    Diagnostics->scanout_accum_nonzero_pages = 0u;
    Diagnostics->scanout_accum_pages = 0u;
    Diagnostics->scanout_accum_generations = 0u;
    Diagnostics->scanout_base_low = 0u;
    Diagnostics->scanout_base_high = 0u;
    Diagnostics->scanout_base_pages = 0u;
    Diagnostics->scanout_base_contiguous = 0u;

    AgxwMemoryLock(Adapter);
    full = (const uint64_t *)Adapter->DiagScanoutFullPages;
    total = InterlockedCompareExchange(&Adapter->DiagScanoutFullCount, 0, 0);
    if (full == NULL || total <= 0) {
        AgxwMemoryUnlock(Adapter);
        return;
    }
    /* v91: the LIVE panel-source identity, for out-of-band capture.  These
     * are the exact physical pages the display transport was given (the
     * retained reference list this very scan reads), so an external reader
     * pointed at them sees what DCP scans -- unlike the pre-takeover
     * framebuffer base a capture tool may still be hardcoding.  contiguous=1
     * certifies the whole surface is one physical run (a single backing-pool
     * lease), so a linear read of pages*16KiB from base covers everything;
     * contiguous=0 means the list is scattered (elastic backing) and a
     * linear read is NOT valid past the first break. */
    {
        uint64_t scan_base = full[0];
        uint32_t scan_contiguous = 1u;
        LONG walk;

        for (walk = 0; walk < total; walk++) {
            if (full[walk] !=
                scan_base + (uint64_t)walk * NTASI_AGX_BO_UAT_PAGE_SIZE) {
                scan_contiguous = 0u;
                break;
            }
        }
        Diagnostics->scanout_base_low = (uint32_t)scan_base;
        Diagnostics->scanout_base_high = (uint32_t)(scan_base >> 32);
        Diagnostics->scanout_base_pages = (uint32_t)total;
        Diagnostics->scanout_base_contiguous = scan_contiguous;
    }

    while (done < total) {
        LONG window = total - done;
        PPFN_NUMBER pfns;
        PVOID mapping;
        LONG index;

        if (window > (LONG)AGXW_DIAG_SCANOUT_SAMPLE_MAX)
            window = (LONG)AGXW_DIAG_SCANOUT_SAMPLE_MAX;

        for (index = 0; index < window; index++) {
            uint64_t pa = full[done + index];

            if (pa == 0u || pa >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                (pa & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
                AgxwMemoryUnlock(Adapter);
                return; /* partial result is worse than none */
            }
        }
        RtlZeroMemory(Scratch, sizeof(*Scratch));
        MmInitializeMdl(&Scratch->Mdl, NULL,
                        (SIZE_T)window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        Scratch->Mdl.MdlFlags |= MDL_PAGES_LOCKED;
        pfns = MmGetMdlPfnArray(&Scratch->Mdl);
        for (index = 0; index < window; index++) {
            SIZE_T sub;

            for (sub = 0u; sub < AGXW_DIAG_SCANOUT_SUBPAGES; sub++) {
                pfns[(SIZE_T)index * AGXW_DIAG_SCANOUT_SUBPAGES + sub] =
                    (PFN_NUMBER)((full[done + index] >> PAGE_SHIFT) + sub);
            }
        }
        mapping = MmMapLockedPagesSpecifyCache(
            &Scratch->Mdl, KernelMode,
            Cached != 0 ? MmCached : MmWriteCombined, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute | MdlMappingNoWrite);
        if (mapping == NULL)
            break; /* report what was covered so far */
        for (index = 0; index < window; index++) {
            const UCHAR *page = (const UCHAR *)mapping +
                                (SIZE_T)index * NTASI_AGX_BO_UAT_PAGE_SIZE;
            uint32_t page_or = 0u;
            SIZE_T offset;

            for (offset = 0u; offset < NTASI_AGX_BO_UAT_PAGE_SIZE; offset++)
                page_or |= page[offset];
            byte_or |= page_or;
            if (page_or != 0u) {
                if (first_nonzero == 0xffffffffu)
                    first_nonzero = scanned;
                last_nonzero = scanned;
                nonzero_pages++;
                run++;
                if (run > longest_run)
                    longest_run = run;
            } else {
                run = 0u;
            }
            scanned++;
        }
        MmUnmapLockedPages(mapping, &Scratch->Mdl);
        done += window;
    }
    AgxwMemoryUnlock(Adapter);

    Diagnostics->scanout_accum_byte_or = byte_or;
    Diagnostics->scanout_accum_nonzero_pages = nonzero_pages;
    Diagnostics->scanout_accum_pages = scanned;
    Diagnostics->scanout_accum_generations = (uint32_t)total;
    Diagnostics->scanout_first_nonzero_page =
        (first_nonzero == 0xffffffffu) ? 0u : first_nonzero;
    Diagnostics->scanout_last_nonzero_page = last_nonzero;
    Diagnostics->scanout_longest_run_pages = longest_run;
}

_Use_decl_annotations_
VOID AgxwFillAdoptionDiagnostics(
    PAGXW_ADAPTER Adapter, struct agxw_paging_diagnostics *Diagnostics)
{
    LONG adopted;
    LONG generation;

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
    /* QueryAdapterInfo is a metadata path. It must not map or byte-scan the
     * live primary: that used to read about 24.8 MB per query while holding
     * DeviceLock and remapped noncached scanout PFNs as write-combined. Apart
     * from stalling submit/completion, that conflicting ARM64 alias was not a
     * safe observation. Preserve the cheap latched identity and make the
     * removed content capture explicit in its status. */
    Diagnostics->scanout_sample_status = (int32_t)STATUS_NOT_SUPPORTED;
    Diagnostics->scanout_sample_pages = 0u;
    Diagnostics->scanout_sample_nonzero_pages = 0u;
    Diagnostics->scanout_sample_byte_or = 0u;
    adopted = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleAdopted, 0, 0);
    generation = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleGeneration, 0, 0);
    Diagnostics->scanout_sample_adopted = adopted != 0 ? 1u : 0u;
    Diagnostics->scanout_sample_generation = (uint32_t)generation;
    Diagnostics->scanout_first_nonzero_page = 0u;
    Diagnostics->scanout_last_nonzero_page = 0u;
    Diagnostics->scanout_longest_run_pages = 0u;
    Diagnostics->scanout_accum_byte_or = 0u;
    Diagnostics->scanout_accum_nonzero_pages = 0u;
    Diagnostics->scanout_accum_pages = 0u;
    Diagnostics->scanout_accum_generations = 0u;
    Diagnostics->scanout_base_low = 0u;
    Diagnostics->scanout_base_high = 0u;
    Diagnostics->scanout_base_pages = 0u;
    Diagnostics->scanout_base_contiguous = 0u;
}
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */
