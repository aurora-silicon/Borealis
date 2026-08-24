/* SPDX-License-Identifier: MIT */
/*
 * WDDM 2 CPU-virtual page-table updates for the AGX UAT.
 *
 * DXGK_PTE is a Windows description, not the hardware descriptor. VidMm
 * always describes leaf updates in 4 KiB units even though this GPU walks
 * 16 KiB pages. Four Windows entries therefore become one UAT leaf after the
 * portable paging core proves that they are physically contiguous and have
 * identical attributes. Upper levels remain one entry for one table pointer.
 *
 * The operation is deliberately transactional from VidMm's perspective:
 * every source entry is converted into nonpaged staging memory before the
 * first destination descriptor changes. Commit uses aligned atomic 64-bit
 * exchanges. Once commit starts there is no fallible operation, so an error
 * can never expose a partly validated page table. Explicit FLUSH_TLB performs
 * the required per-ASID TLBI after a memory barrier.
 */

#include "AppleAgxWddm.h"

struct agxw_paging_dma_token {
    uint32_t magic;
    uint16_t version;
    uint16_t operation;
};

C_ASSERT(sizeof(struct agxw_paging_dma_token) == AGXW_PAGING_DMA_TOKEN_SIZE);

#define AGXW_APERTURE_POOL_TAG 'PWGA'
#define AGXW_APERTURE_PFN_POOL_TAG 'FWGA'
#define AGXW_PAGE_TABLE_SHADOW_POOL_TAG 'SWGA'
#define AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG 'TWGA'
#define AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG 'LWGA'
#define AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY 16384u
#define AGXW_DXGK_PTE_KNOWN_FLAGS_MASK ((UINT64_C(1) << 19) - 1u)
#define AGXW_WDDM_PAGE_SIZE UINT64_C(4096)
#define AGXW_VA_LIMIT (UINT64_C(1) << AGXW_VA_BITS)
#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
/* The portable contract owns the complete 64-KiB Honeykrisp zero anchor.
 * Keep the VA-interlock triage census on that same span. */
#define AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE 185u
#define AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS \
    (AGXW_PAGING_MAX_STAGED_ENTRIES + 1u)

#define AGXW_PAGE_TABLE_TWIN_FREE 0u
#define AGXW_PAGE_TABLE_TWIN_PREPARED 1u
#define AGXW_PAGE_TABLE_TWIN_LIVE 2u
/* Allocate the fixed transaction reserve in bounded slabs, not 4,096
 * individual MmAllocateContiguousMemory calls.  On Windows ARM64 each call
 * can trade pages and initiate a system-wide cache sweep.  The old loop was
 * caught twice in that path during AddDevice; one boot accumulated enough
 * time at DISPATCH_LEVEL to trip 0x133.  A 4-MiB slab retains the exact same
 * 16-KiB physical-contiguity contract for all 4,096 twins with only 16
 * allocator/cache-maintenance transactions. */
#define AGXW_PAGE_TABLE_TWINS_PER_SLAB 256u
#define AGXW_PAGE_TABLE_TWIN_SLAB_COUNT \
    ((AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY + \
      AGXW_PAGE_TABLE_TWINS_PER_SLAB - 1u) / \
     AGXW_PAGE_TABLE_TWINS_PER_SLAB)

typedef struct _AGXW_PAGE_TABLE_TWIN_RECORD {
    PVOID CpuAddress;
    PHYSICAL_ADDRESS PhysicalAddress;
    ULONG State;
} AGXW_PAGE_TABLE_TWIN_RECORD, *PAGXW_PAGE_TABLE_TWIN_RECORD;

typedef struct _AGXW_PAGE_TABLE_TWIN_SLAB {
    PVOID AllocationCpuAddress;
    SIZE_T AllocationSize;
    PVOID AlignedCpuAddress;
    PHYSICAL_ADDRESS AlignedPhysicalAddress;
    ULONG FirstTwinIndex;
    ULONG TwinCount;
} AGXW_PAGE_TABLE_TWIN_SLAB, *PAGXW_PAGE_TABLE_TWIN_SLAB;

/* Records remain the first member so the existing adapter field continues to
 * point at the same array ABI while also owning the slab teardown metadata.
 * No AGXW_ADAPTER field or crash-snapshot offset needs to move. */
typedef struct _AGXW_PAGE_TABLE_TWIN_RESERVE {
    AGXW_PAGE_TABLE_TWIN_RECORD
        Records[AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY];
    AGXW_PAGE_TABLE_TWIN_SLAB
        Slabs[AGXW_PAGE_TABLE_TWIN_SLAB_COUNT];
} AGXW_PAGE_TABLE_TWIN_RESERVE, *PAGXW_PAGE_TABLE_TWIN_RESERVE;

_Static_assert(offsetof(AGXW_PAGE_TABLE_TWIN_RESERVE, Records) == 0u,
               "table-twin reserve record ABI");

typedef struct _AGXW_PAGE_TABLE_TRANSACTION_SHADOW {
    PAGXW_PAGE_TABLE_SHADOW Shadow;
    uint64_t CanonicalPhysicalAddress;
    SIZE_T BackingAperturePage;
    uint64_t BackingGeneration;
    HANDLE OwnerProcess;
    BOOLEAN NewShadow;
    BOOLEAN BackingBound;
} AGXW_PAGE_TABLE_TRANSACTION_SHADOW,
    *PAGXW_PAGE_TABLE_TRANSACTION_SHADOW;

typedef struct _AGXW_PAGE_TABLE_TRANSACTION {
    PAGXW_ADAPTER Adapter;
    ULONG ShadowCount;
    ULONG ReclaimCount;
    AGXW_PAGE_TABLE_TRANSACTION_SHADOW
        Shadow[AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS];
    PAGXW_PAGE_TABLE_SHADOW Reclaim[AGXW_PAGE_TABLE_SHADOW_CAPACITY];
} AGXW_PAGE_TABLE_TRANSACTION, *PAGXW_PAGE_TABLE_TRANSACTION;

_Static_assert(sizeof(DXGK_PTE) == 16u, "DXGK_PTE ABI drift");
_Static_assert(offsetof(DXGK_PTE, Flags) == 0u, "DXGK_PTE.Flags ABI drift");
_Static_assert(offsetof(DXGK_PTE, PageAddress) == 8u,
               "DXGK_PTE.PageAddress ABI drift");
_Static_assert(sizeof(DXGK_UPDATEPAGETABLEFLAGS) == sizeof(UINT),
               "DXGK_UPDATEPAGETABLEFLAGS ABI drift");
_Static_assert(PAGE_SIZE == AGXW_WDDM_PAGE_SIZE,
               "WDDM aperture pages must be 4 KiB");

static NTSTATUS AgxwAllocatePageTableTwinSlab(
    PAGXW_PAGE_TABLE_TWIN_SLAB Slab, ULONG FirstTwinIndex,
    ULONG TwinCount, PAGXW_PAGE_TABLE_TWIN_RECORD Records)
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS raw_physical;
    PHYSICAL_ADDRESS aligned_physical;
    SIZE_T twin_bytes;
    SIZE_T allocation_size;
    SIZE_T alignment_offset;
    PVOID raw;
    PUCHAR aligned;
    ULONG index;

    if (Slab == NULL || Records == NULL || TwinCount == 0u ||
        TwinCount > AGXW_PAGE_TABLE_TWINS_PER_SLAB ||
        FirstTwinIndex >= AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY ||
        TwinCount > AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY - FirstTwinIndex)
        return STATUS_INVALID_PARAMETER;
    twin_bytes = (SIZE_T)TwinCount * (SIZE_T)AGXW_PAGE_SIZE;
    if (twin_bytes / (SIZE_T)AGXW_PAGE_SIZE != (SIZE_T)TwinCount ||
        twin_bytes > MAXSIZE_T - ((SIZE_T)AGXW_PAGE_SIZE - PAGE_SIZE))
        return STATUS_INTEGER_OVERFLOW;
    /* Windows guarantees a page-aligned contiguous allocation.  Reserve the
     * maximum additional 12 KiB needed to align that physical run to the
     * AGX native 16-KiB page boundary, then carve fixed-size twins from it. */
    allocation_size = twin_bytes + ((SIZE_T)AGXW_PAGE_SIZE - PAGE_SIZE);
    lowest.QuadPart = (LONGLONG)PAGE_SIZE;
    highest.QuadPart =
        (LONGLONG)(AGXW_PHYSICAL_ADDRESS_LIMIT - UINT64_C(1));
    boundary.QuadPart = 0;
    raw = MmAllocateContiguousMemorySpecifyCache(
        allocation_size, lowest, highest, boundary, MmCached);
    if (raw == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    raw_physical = MmGetPhysicalAddress(raw);
    if (raw_physical.QuadPart <= 0) {
        MmFreeContiguousMemory(raw);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    alignment_offset =
        ((SIZE_T)AGXW_PAGE_SIZE -
         ((SIZE_T)raw_physical.QuadPart &
          ((SIZE_T)AGXW_PAGE_SIZE - 1u))) &
        ((SIZE_T)AGXW_PAGE_SIZE - 1u);
    if (alignment_offset > allocation_size ||
        twin_bytes > allocation_size - alignment_offset) {
        MmFreeContiguousMemory(raw);
        return STATUS_INTEGER_OVERFLOW;
    }
    aligned = (PUCHAR)raw + alignment_offset;
    aligned_physical.QuadPart =
        raw_physical.QuadPart + (LONGLONG)alignment_offset;
    if (((uint64_t)aligned_physical.QuadPart &
         (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)aligned_physical.QuadPart >=
            AGXW_PHYSICAL_ADDRESS_LIMIT ||
        twin_bytes > AGXW_PHYSICAL_ADDRESS_LIMIT -
                         (uint64_t)aligned_physical.QuadPart) {
        MmFreeContiguousMemory(raw);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    RtlZeroMemory(aligned, twin_bytes);
    KeMemoryBarrier();
    Slab->AllocationCpuAddress = raw;
    Slab->AllocationSize = allocation_size;
    Slab->AlignedCpuAddress = aligned;
    Slab->AlignedPhysicalAddress = aligned_physical;
    Slab->FirstTwinIndex = FirstTwinIndex;
    Slab->TwinCount = TwinCount;
    for (index = 0u; index < TwinCount; index++) {
        PAGXW_PAGE_TABLE_TWIN_RECORD record =
            &Records[FirstTwinIndex + index];

        record->CpuAddress =
            aligned + (SIZE_T)index * (SIZE_T)AGXW_PAGE_SIZE;
        record->PhysicalAddress.QuadPart =
            aligned_physical.QuadPart +
            (LONGLONG)((SIZE_T)index * (SIZE_T)AGXW_PAGE_SIZE);
        record->State = AGXW_PAGE_TABLE_TWIN_FREE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwAllocatePagingDmaTwin(
    PVOID *HardwareOut, PHYSICAL_ADDRESS *PhysicalOut)
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    PVOID hardware;

    if (HardwareOut != NULL) {
        *HardwareOut = NULL;
    }
    if (PhysicalOut != NULL) {
        RtlZeroMemory(PhysicalOut, sizeof(*PhysicalOut));
    }
    if (HardwareOut == NULL || PhysicalOut == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    lowest.QuadPart = (LONGLONG)AGXW_WDDM_LARGE_PAGE_SIZE;
    highest.QuadPart =
        (LONGLONG)(AGXW_PHYSICAL_ADDRESS_LIMIT - UINT64_C(1));
    boundary.QuadPart = (LONGLONG)AGXW_WDDM_LARGE_PAGE_SIZE;
    hardware = MmAllocateContiguousMemorySpecifyCache(
        (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE, lowest, highest,
        boundary, MmCached);
    if (hardware == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    physical = MmGetPhysicalAddress(hardware);
    if (physical.QuadPart <= 0 ||
        ((uint64_t)physical.QuadPart &
         (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)physical.QuadPart >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        AGXW_WDDM_LARGE_PAGE_SIZE >
            AGXW_PHYSICAL_ADDRESS_LIMIT -
                (uint64_t)physical.QuadPart) {
        MmFreeContiguousMemory(hardware);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    RtlZeroMemory(hardware, (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE);
    KeMemoryBarrier();
    *HardwareOut = hardware;
    *PhysicalOut = physical;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwFreePagingDmaTwin(
    PVOID *Hardware, PHYSICAL_ADDRESS *PhysicalAddress)
{
    if (Hardware != NULL && *Hardware != NULL) {
        MmFreeContiguousMemory(*Hardware);
        *Hardware = NULL;
    }
    if (PhysicalAddress != NULL) {
        RtlZeroMemory(PhysicalAddress, sizeof(*PhysicalAddress));
    }
}

static VOID AgxwPageTableShadowDiscardBacking(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD twin;

    if (Shadow == NULL)
        return;
    twin = (PAGXW_PAGE_TABLE_TWIN_RECORD)Shadow->TwinRecord;
    if (twin != NULL) {
        if (twin->CpuAddress != NULL)
            RtlZeroMemory(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        if (twin->State != AGXW_PAGE_TABLE_TWIN_FREE && Adapter != NULL)
            (VOID)InterlockedDecrement(
                &Adapter->PageTableTwinReserveInUse);
        twin->State = AGXW_PAGE_TABLE_TWIN_FREE;
    }
    RtlZeroMemory(Shadow, sizeof(*Shadow));
}

static NTSTATUS AgxwInitializePageTableTransactionState(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    PAGXW_PAGE_TABLE_TWIN_SLAB slabs;
    ULONG slab_index;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL ||
        Adapter->PageTableTwinReserveRecords != NULL ||
        Adapter->PageTableTransactionStorage != NULL)
        return STATUS_INVALID_PARAMETER;

    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*reserve),
        AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    if (reserve == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(reserve, sizeof(*reserve));
    records = reserve->Records;
    slabs = reserve->Slabs;
    Adapter->PageTableTwinReserveRecords = records;
    Adapter->PageTableTwinReserveCapacity =
        AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY;
    for (slab_index = 0u;
         slab_index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         slab_index++) {
        ULONG first =
            slab_index * AGXW_PAGE_TABLE_TWINS_PER_SLAB;
        ULONG remaining =
            Adapter->PageTableTwinReserveCapacity - first;
        ULONG count = remaining < AGXW_PAGE_TABLE_TWINS_PER_SLAB
                          ? remaining
                          : AGXW_PAGE_TABLE_TWINS_PER_SLAB;

        status = AgxwAllocatePageTableTwinSlab(
            &slabs[slab_index], first, count, records);
        if (!NT_SUCCESS(status))
            return status;
    }

    Adapter->PageTableTransactionStorageSize =
        sizeof(AGXW_PAGE_TABLE_TRANSACTION);
    Adapter->PageTableTransactionStorage = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        Adapter->PageTableTransactionStorageSize,
        AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    if (Adapter->PageTableTransactionStorage == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(
        Adapter->PageTableTransactionStorage,
        Adapter->PageTableTransactionStorageSize);
    Adapter->PageTableShadowGeneration = 0u;
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveHighWater, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveExhaustions, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionFaultAfter, 0);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionPrepareOrdinal, 0);
    return STATUS_SUCCESS;
}

static VOID AgxwDestroyPageTableTransactionState(PAGXW_ADAPTER Adapter)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    PAGXW_PAGE_TABLE_TWIN_SLAB slabs;
    ULONG index;

    if (Adapter == NULL)
        return;
    if (Adapter->PageTableShadows != NULL) {
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow =
                &Adapter->PageTableShadows[index];

            AgxwPageTableShadowDiscardBacking(Adapter, shadow);
        }
    }
    records = (PAGXW_PAGE_TABLE_TWIN_RECORD)
        Adapter->PageTableTwinReserveRecords;
    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)records;
    slabs = reserve != NULL ? reserve->Slabs : NULL;
    for (index = 0u;
         slabs != NULL && index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         index++) {
        if (slabs[index].AllocationCpuAddress != NULL) {
            RtlZeroMemory(
                slabs[index].AlignedCpuAddress,
                (SIZE_T)slabs[index].TwinCount *
                    (SIZE_T)AGXW_PAGE_SIZE);
            MmFreeContiguousMemory(slabs[index].AllocationCpuAddress);
        }
    }
    if (reserve != NULL) {
        RtlZeroMemory(reserve, sizeof(*reserve));
        ExFreePoolWithTag(
            reserve, AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    }
    if (Adapter->PageTableTransactionStorage != NULL) {
        RtlZeroMemory(
            Adapter->PageTableTransactionStorage,
            Adapter->PageTableTransactionStorageSize);
        ExFreePoolWithTag(
            Adapter->PageTableTransactionStorage,
            AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    }
    Adapter->PageTableTwinReserveRecords = NULL;
    Adapter->PageTableTwinReserveCapacity = 0u;
    Adapter->PageTableTransactionStorage = NULL;
    Adapter->PageTableTransactionStorageSize = 0u;
    Adapter->PageTableShadowGeneration = 0u;
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionInUse, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwInitializePagingState(PAGXW_ADAPTER Adapter)
{
    SIZE_T mapping_bytes;
    SIZE_T aperture_pfn_bytes;
    SIZE_T shadow_bytes;
    SIZE_T lookup_bytes;
    NTSTATUS status;

    if (Adapter == NULL || Adapter->ApertureMappings != NULL ||
        Adapter->AperturePagePfns != NULL ||
        Adapter->PageTableShadows != NULL ||
        Adapter->AllocationShadowLookupBuckets != NULL ||
        Adapter->AllocationFallbackRecords != NULL ||
        Adapter->AllocationLeafTransactionStorage != NULL ||
        Adapter->ApertureSegmentSize < PAGE_SIZE ||
        (Adapter->ApertureSegmentSize & (PAGE_SIZE - 1u)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    mapping_bytes = (SIZE_T)AGXW_APERTURE_MAPPING_CAPACITY *
                    sizeof(*Adapter->ApertureMappings);
    Adapter->ApertureMappings =
        (PAGXW_APERTURE_MAPPING)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, mapping_bytes, AGXW_APERTURE_POOL_TAG);
    if (Adapter->ApertureMappings == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Adapter->ApertureMappings, mapping_bytes);
    Adapter->ApertureMappingCapacity = AGXW_APERTURE_MAPPING_CAPACITY;
    Adapter->ApertureMappingCount = 0u;
    Adapter->ApertureMappingGeneration = 0u;

    Adapter->AperturePageCount =
        Adapter->ApertureSegmentSize / PAGE_SIZE;
    if (Adapter->AperturePageCount > MAXSIZE_T / sizeof(PFN_NUMBER)) {
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->AperturePageCount = 0u;
        return STATUS_INTEGER_OVERFLOW;
    }
    aperture_pfn_bytes =
        Adapter->AperturePageCount * sizeof(PFN_NUMBER);
    Adapter->AperturePagePfns = (PPFN_NUMBER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, aperture_pfn_bytes,
        AGXW_APERTURE_PFN_POOL_TAG);
    if (Adapter->AperturePagePfns == NULL) {
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->AperturePageCount = 0u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlFillMemory(
        Adapter->AperturePagePfns, aperture_pfn_bytes, 0xff);

    shadow_bytes = (SIZE_T)AGXW_PAGE_TABLE_SHADOW_CAPACITY *
                   sizeof(*Adapter->PageTableShadows);
    Adapter->PageTableShadows =
        (PAGXW_PAGE_TABLE_SHADOW)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, shadow_bytes,
            AGXW_PAGE_TABLE_SHADOW_POOL_TAG);
    if (Adapter->PageTableShadows == NULL) {
        RtlFillMemory(
            Adapter->AperturePagePfns, aperture_pfn_bytes, 0xff);
        ExFreePoolWithTag(
            Adapter->AperturePagePfns, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->AperturePagePfns = NULL;
        Adapter->AperturePageCount = 0u;
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Adapter->PageTableShadows, shadow_bytes);
    Adapter->PageTableShadowCapacity = AGXW_PAGE_TABLE_SHADOW_CAPACITY;
    Adapter->PageTableShadowCount = 0u;
    status = AgxwInitializePageTableTransactionState(Adapter);
    if (!NT_SUCCESS(status)) {
        AgxwDestroyPagingState(Adapter);
        return status;
    }
    lookup_bytes =
        (SIZE_T)AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY *
        sizeof(*Adapter->AllocationShadowLookupBuckets);
    Adapter->AllocationShadowLookupBuckets =
        (PAGXW_SHADOW_LOOKUP_ENTRY *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, lookup_bytes,
            AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG);
    if (Adapter->AllocationShadowLookupBuckets == NULL) {
        AgxwDestroyPagingState(Adapter);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(
        Adapter->AllocationShadowLookupBuckets, lookup_bytes);
    Adapter->AllocationShadowLookupCapacity =
        AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY;
    Adapter->AllocationShadowLookupCount = 0u;
    Adapter->AllocationShadowLookupGeneration = 0u;
    /* Paging-DMA twins are process-owned. Keep the historical adapter fields
     * zero to preserve the append-only crash ABI without retaining a writable
     * alias shared by unrelated clients. */
    Adapter->PagingDmaTwinCpuAddress = NULL;
    RtlZeroMemory(&Adapter->PagingDmaTwinPhysicalAddress,
                  sizeof(Adapter->PagingDmaTwinPhysicalAddress));
    Adapter->GdiKmdProcess = NULL;
    Adapter->GdiInternalContextCount = 0;
    RtlZeroMemory(Adapter->PagingBufferTracks,
                  sizeof(Adapter->PagingBufferTracks));
    Adapter->PagingBufferTrackClock = 0u;
    KeInitializeEvent(
        &Adapter->AllocationShadowSubmissionEvent,
        SynchronizationEvent, TRUE);
    /* Notification, not synchronization: several submits may be waiting on the
     * same retirement and all of them must wake. The waiter clears it while
     * holding DeviceLock, which is the same lock retirement needs, so a wake
     * cannot be lost between the clear and the wait. */
    KeInitializeEvent(
        &Adapter->PriorEventRetirementEvent, NotificationEvent, FALSE);
    (VOID)InterlockedExchange(
        &Adapter->AllocationShadowSubmissionOwned, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDestroyPagingState(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    AgxwFreePagingDmaTwin(
        &Adapter->PagingDmaTwinCpuAddress,
        &Adapter->PagingDmaTwinPhysicalAddress);
    Adapter->GdiKmdProcess = NULL;
    Adapter->GdiInternalContextCount = 0;
    AgxwDestroyAllocationFallbackPool(Adapter);
    if (Adapter->AllocationShadowLookupBuckets != NULL) {
        /* Entries are embedded in live allocation metadata. Normal stop
         * destroys allocations first; bucket storage owns no entry objects. */
        RtlZeroMemory(
            Adapter->AllocationShadowLookupBuckets,
            (SIZE_T)Adapter->AllocationShadowLookupCapacity *
                sizeof(*Adapter->AllocationShadowLookupBuckets));
        ExFreePoolWithTag(
            Adapter->AllocationShadowLookupBuckets,
            AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG);
        Adapter->AllocationShadowLookupBuckets = NULL;
        Adapter->AllocationShadowLookupCapacity = 0u;
        Adapter->AllocationShadowLookupCount = 0u;
        Adapter->AllocationShadowLookupGeneration = 0u;
    }
    if (Adapter->PageTableShadows != NULL) {
        AgxwDestroyPageTableTransactionState(Adapter);
        RtlZeroMemory(
            Adapter->PageTableShadows,
            (SIZE_T)Adapter->PageTableShadowCapacity *
                sizeof(*Adapter->PageTableShadows));
        ExFreePoolWithTag(
            Adapter->PageTableShadows, AGXW_PAGE_TABLE_SHADOW_POOL_TAG);
        Adapter->PageTableShadows = NULL;
        Adapter->PageTableShadowCapacity = 0u;
        Adapter->PageTableShadowCount = 0u;
    }
    if (Adapter->ApertureMappings != NULL) {
        RtlZeroMemory(
            Adapter->ApertureMappings,
            (SIZE_T)Adapter->ApertureMappingCapacity *
                sizeof(*Adapter->ApertureMappings));
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->ApertureMappingCount = 0u;
    }
    if (Adapter->AperturePagePfns != NULL) {
        RtlFillMemory(
            Adapter->AperturePagePfns,
            Adapter->AperturePageCount * sizeof(PFN_NUMBER), 0xff);
        ExFreePoolWithTag(
            Adapter->AperturePagePfns, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->AperturePagePfns = NULL;
        Adapter->AperturePageCount = 0u;
    }
    RtlZeroMemory(Adapter->PagingBufferTracks,
                  sizeof(Adapter->PagingBufferTracks));
    Adapter->PagingBufferTrackClock = 0u;
}

static BOOLEAN AgxwApertureRangeValid(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages)
{
    SIZE_T aperture_pages;

    if (Adapter == NULL || NumberOfPages == 0u ||
        Adapter->ApertureSegmentSize < PAGE_SIZE) {
        return FALSE;
    }
    aperture_pages = Adapter->ApertureSegmentSize / PAGE_SIZE;
    return OffsetInPages < aperture_pages &&
           NumberOfPages <= aperture_pages - OffsetInPages;
}

static BOOLEAN AgxwApertureRangesOverlap(
    SIZE_T FirstOffset, SIZE_T FirstPages,
    SIZE_T SecondOffset, SIZE_T SecondPages)
{
    return FirstOffset < SecondOffset + SecondPages &&
           SecondOffset < FirstOffset + FirstPages;
}

static ULONG AgxwApertureFindFreeLocked(PAGXW_ADAPTER Adapter,
                                        ULONG Exclude0, ULONG Exclude1)
{
    ULONG index;

    for (index = 0u; index < Adapter->ApertureMappingCapacity; index++) {
        if (index != Exclude0 && index != Exclude1 &&
            !Adapter->ApertureMappings[index].InUse) {
            return index;
        }
    }
    return MAXULONG;
}

static BOOLEAN AgxwApertureMdlValid(PMDL Mdl, ULONG MdlOffset,
                                    SIZE_T NumberOfPages)
{
    ULONG byte_count;
    ULONG page_count;
    PPFN_NUMBER pfns;
    SIZE_T index;

    if (Mdl == NULL || NumberOfPages == 0u) {
        return FALSE;
    }
    byte_count = MmGetMdlByteCount(Mdl);
    if (byte_count == 0u) {
        return FALSE;
    }
    page_count = ADDRESS_AND_SIZE_TO_SPAN_PAGES(
        MmGetMdlVirtualAddress(Mdl), byte_count);
    if ((SIZE_T)MdlOffset > (SIZE_T)page_count ||
        NumberOfPages > (SIZE_T)page_count - (SIZE_T)MdlOffset) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Mdl);
    for (index = 0u; index < NumberOfPages; index++) {
        uint64_t pfn = (uint64_t)pfns[(SIZE_T)MdlOffset + index];

        if (pfn >= (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            return FALSE;
        }
    }
    return TRUE;
}

/* DeviceLock is held. The PFN snapshot, unlike the callback MDL, remains
 * valid until the matching UNMAP transaction replaces it. */
static BOOLEAN AgxwApertureSnapshotMatchesLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages,
    PMDL Mdl, ULONG MdlOffset)
{
    PPFN_NUMBER pfns;
    SIZE_T page;

    if (Adapter == NULL || Adapter->AperturePagePfns == NULL ||
        OffsetInPages > Adapter->AperturePageCount ||
        NumberOfPages > Adapter->AperturePageCount - OffsetInPages ||
        !AgxwApertureMdlValid(Mdl, MdlOffset, NumberOfPages)) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Mdl);
    for (page = 0u; page < NumberOfPages; page++) {
        if (Adapter->AperturePagePfns[OffsetInPages + page] !=
            pfns[(SIZE_T)MdlOffset + page]) {
            return FALSE;
        }
    }
    return TRUE;
}

/* DeviceLock is held and every fallible part of MAP has completed. */
static VOID AgxwApertureSnapshotMapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages,
    PMDL Mdl, ULONG MdlOffset)
{
    PPFN_NUMBER pfns = MmGetMdlPfnArray(Mdl);
    SIZE_T page;

    for (page = 0u; page < NumberOfPages; page++) {
        Adapter->AperturePagePfns[OffsetInPages + page] =
            pfns[(SIZE_T)MdlOffset + page];
    }
    KeMemoryBarrier();
}

/* DeviceLock is held and every fallible part of UNMAP has completed. Dummy
 * translations remain in the interval ledger, but deferred scanout must
 * never treat them as allocation pixels. */
static VOID AgxwApertureSnapshotUnmapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages)
{
    SIZE_T page;

    for (page = 0u; page < NumberOfPages; page++) {
        Adapter->AperturePagePfns[OffsetInPages + page] =
            AGXW_APERTURE_INVALID_PFN;
    }
    KeMemoryBarrier();
}

/* DeviceLock must be held. VidMm writes parent DXGK_PTEs with the system
 * physical address of a child table's canonical CPU alias. That address can
 * be only 4 KiB aligned and its four PFNs need not be contiguous, so AGX must
 * consume the physically contiguous hardware twin instead. The canonical PA
 * is captured while VidMm's CPU alias is valid in the creating UPDATE
 * callback. Never pass a retained alias back to MmGetPhysicalAddress here:
 * VidMm may revoke that VA before a later parent update, and the PA field is
 * the ledger's durable identity. Return FALSE only for corrupt/ambiguous
 * shadow state; a successful NULL result means the address is not a
 * driver-shadowed page table. */
static BOOLEAN AgxwFindPageTableShadowByCanonicalPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_PAGE_TABLE_SHADOW found = NULL;
    PAGXW_PAGE_TABLE_SHADOW unowned = NULL;
    ULONG index;
    ULONG active_seen = 0u;

    if (ShadowOut != NULL) {
        *ShadowOut = NULL;
    }
    if (Adapter == NULL || ShadowOut == NULL || CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        Adapter->PageTableShadows == NULL) {
        return FALSE;
    }

    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return FALSE;
    }
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_seen < Adapter->PageTableShadowCount;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        const uint64_t identity = shadow->CanonicalPhysicalAddress;

        if (!shadow->InUse) {
            continue;
        }
        active_seen++;
        if (identity == 0u ||
            (identity & (PAGE_SIZE - 1u)) != 0u ||
            identity >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
            return FALSE;
        }
        if (identity != CanonicalPhysical) {
            continue;
        }
        if (shadow->HardwareCpuAddress == NULL ||
            shadow->HardwarePhysicalAddress.QuadPart <= 0 ||
            ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart &
             (AGXW_PAGE_SIZE - 1u)) != 0u ||
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >=
                AGXW_PHYSICAL_ADDRESS_LIMIT) {
            return FALSE;
        }
        if (OwnerProcess != NULL) {
            if (shadow->OwnerProcess == OwnerProcess) {
                if (found != NULL) {
                    return FALSE;
                }
                found = shadow;
            } else if (shadow->OwnerProcess == NULL) {
                if (unowned != NULL) {
                    return FALSE;
                }
                unowned = shadow;
            }
            /* A different process is allowed to retain a distinct hardware
             * twin for the same recycled canonical PFN. */
        } else {
            if (found != NULL) {
                return FALSE;
            }
            found = shadow;
        }
    }
    *ShadowOut = found != NULL ? found : unowned;
    return TRUE;
}

/* DeviceLock must be held. */
static VOID AgxwReleasePageTableShadowLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    if (Adapter == NULL || Shadow == NULL || !Shadow->InUse) {
        return;
    }
    AgxwPageTableShadowDiscardBacking(Adapter, Shadow);
    if (Adapter->PageTableShadowCount != 0u) {
        Adapter->PageTableShadowCount--;
    }
}

/* DeviceLock must be held. A KMD process object can outlive its last device
 * and the VidMm page-table allocations that device used. If VidMm recycles a
 * canonical PFN for a different process before DestroyProcess, the old
 * unbound hardware twin is stale. Reclaim it only after proving that neither
 * a device, VM slot nor published UAT root can still reach it. */
static BOOLEAN AgxwPageTableTransactionAppendReclaimLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    ULONG index;

    if (Transaction == NULL || Shadow == NULL)
        return FALSE;
    for (index = 0u; index < Transaction->ReclaimCount; index++) {
        if (Transaction->Reclaim[index] == Shadow)
            return TRUE;
    }
    if (Transaction->ReclaimCount >=
        AGXW_PAGE_TABLE_SHADOW_CAPACITY)
        return FALSE;
    Transaction->Reclaim[Transaction->ReclaimCount++] = Shadow;
    return TRUE;
}

/* Validate every stale canonical-PFN owner without changing the live ledger.
 * Reclaimable objects are transferred only by the final no-fail commit. */
static BOOLEAN AgxwPageTableTransactionPreflightOwnerLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, HANDLE RequestedOwner)
{
    PAGXW_ADAPTER Adapter;
    ULONG index;
    ULONG active_remaining;

    if (Transaction == NULL || Transaction->Adapter == NULL ||
        RequestedOwner == NULL)
        return TRUE;
    Adapter = Transaction->Adapter;
    if (
        Adapter->PageTableShadows == NULL) {
        return TRUE;
    }
    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return FALSE;
    }
    active_remaining = Adapter->PageTableShadowCount;
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_remaining != 0u;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        PAGXW_PROCESS owner = NULL;
        PAGXW_PROCESS process;
        uint32_t device_references = 0u;
        uint32_t vm_references = 0u;
        uint32_t vm_index;
        int action;

        if (!shadow->InUse) {
            continue;
        }
        active_remaining--;
        if (shadow->CanonicalPhysicalAddress != CanonicalPhysical ||
            shadow->OwnerProcess == NULL ||
            shadow->OwnerProcess == RequestedOwner) {
            continue;
        }

        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == shadow->OwnerProcess) {
                owner = process;
                break;
            }
        }
        if (owner != NULL) {
            if (owner->Magic != AGXW_PROCESS_MAGIC ||
                owner->Adapter != Adapter) {
                return FALSE;
            }
            device_references = owner->DeviceReferences;
        }
        for (vm_index = 0u; vm_index < AGXW_VM_MAX_USER_CONTEXTS;
             vm_index++) {
            const struct agxw_vm_slot *slot =
                &Adapter->VmTable.slots[vm_index];
            const struct agxw_uat_context *context =
                &Adapter->UserUat.contexts[vm_index];

            if (slot->state != AGXW_VM_SLOT_FREE &&
                slot->description.process_cookie ==
                    (uint64_t)(ULONG_PTR)shadow->OwnerProcess) {
                vm_references++;
            }
            if (context->state != AGXW_UAT_CONTEXT_FREE &&
                context->root.physical_address ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart) {
                vm_references++;
            }
        }
        action = agxw_page_table_shadow_owner_action(
            (uint64_t)(ULONG_PTR)shadow->OwnerProcess,
            (uint64_t)(ULONG_PTR)RequestedOwner,
            shadow->BackingBound ? 1u : 0u,
            device_references, vm_references);
        if (action == AGXW_SHADOW_OWNER_REFUSE) {
            return FALSE;
        }
        if (action == AGXW_SHADOW_OWNER_RECLAIM) {
            if (!AgxwPageTableTransactionAppendReclaimLocked(
                    Transaction, shadow))
                return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN AgxwFindPageTableApertureBackingLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    SIZE_T *AperturePage, uint64_t *Generation)
{
    BOOLEAN found = FALSE;
    ULONG mapping_index;

    if (AperturePage != NULL)
        *AperturePage = 0u;
    if (Generation != NULL)
        *Generation = 0u;
    if (Adapter == NULL || AperturePage == NULL || Generation == NULL ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL)
        return FALSE;
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        SIZE_T relative;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Allocation != NULL || mapping->Generation == 0u ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (relative = 0u;
             relative + AGXW_PAGES_PER_UAT_PAGE <=
                 mapping->NumberOfPages;
             relative++) {
            SIZE_T page = mapping->OffsetInPages + relative;

            if (((uint64_t)Adapter->AperturePagePfns[page] <<
                 PAGE_SHIFT) != CanonicalPhysical)
                continue;
            if (found)
                return FALSE;
            *AperturePage = page;
            *Generation = mapping->Generation;
            found = TRUE;
        }
    }
    return found;
}

/* DeviceLock must be held. MAP_APERTURE_SEGMENT can legally follow the first
 * CPU_VIRTUAL UPDATE_PAGE_TABLE. Bind every provisional shadow whose CPU pages
 * now resolve through the published MDL. Once bound, upper-table descriptors,
 * SetRootPageTable and exact unmap all use the stable MDL identity. */
static VOID AgxwBindProvisionalPageTableShadowsLocked(
    PAGXW_ADAPTER Adapter)
{
    ULONG index;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        SIZE_T aperture_page;
        uint64_t generation;

        if (!shadow->InUse || shadow->BackingBound) {
            continue;
        }
        if (!AgxwFindPageTableApertureBackingLocked(
                Adapter, shadow->CanonicalPhysicalAddress,
                &aperture_page, &generation)) {
            continue;
        }
        shadow->BackingAperturePage = aperture_page;
        shadow->BackingGeneration = generation;
        shadow->LastBackingAperturePage = aperture_page;
        shadow->LastBackingGeneration = generation;
        shadow->BackingBound = TRUE;
        Adapter->PageTableShadowGeneration++;
        if (Adapter->PageTableShadowGeneration == 0u)
            Adapter->PageTableShadowGeneration++;
        shadow->Generation = Adapter->PageTableShadowGeneration;
    }
}

static NTSTATUS AgxwPageTableTransactionBeginLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_PAGE_TABLE_TRANSACTION *TransactionOut)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (Adapter == NULL || TransactionOut == NULL ||
        Adapter->PageTableTransactionStorage == NULL ||
        Adapter->PageTableTransactionStorageSize <
            sizeof(AGXW_PAGE_TABLE_TRANSACTION) ||
        InterlockedCompareExchange(
            &Adapter->PageTableTransactionInUse, 1, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    transaction = (PAGXW_PAGE_TABLE_TRANSACTION)
        Adapter->PageTableTransactionStorage;
    /* Header only. The release path scrubs the used prefix, so the arrays are
     * already clean up to the counts, and an entry above the counts can never
     * be read. */
    transaction->ShadowCount = 0u;
    transaction->ReclaimCount = 0u;
    transaction->Adapter = Adapter;
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionPrepareOrdinal, 0);
    *TransactionOut = transaction;
    return STATUS_SUCCESS;
}

static PAGXW_PAGE_TABLE_TWIN_RECORD AgxwPageTableTwinReserveLocked(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD records =
        (PAGXW_PAGE_TABLE_TWIN_RECORD)
            Adapter->PageTableTwinReserveRecords;
    ULONG index;

    for (index = 0u;
         records != NULL && index < Adapter->PageTableTwinReserveCapacity;
         index++) {
        LONG in_use;
        LONG high_water;

        if (records[index].State != AGXW_PAGE_TABLE_TWIN_FREE)
            continue;
        records[index].State = AGXW_PAGE_TABLE_TWIN_PREPARED;
        in_use = InterlockedIncrement(
            &Adapter->PageTableTwinReserveInUse);
        high_water = InterlockedCompareExchange(
            &Adapter->PageTableTwinReserveHighWater, 0, 0);
        while (in_use > high_water &&
               InterlockedCompareExchange(
                   &Adapter->PageTableTwinReserveHighWater,
                   in_use, high_water) != high_water) {
            high_water = InterlockedCompareExchange(
                &Adapter->PageTableTwinReserveHighWater, 0, 0);
        }
        return &records[index];
    }
    (VOID)InterlockedIncrement(
        &Adapter->PageTableTwinReserveExhaustions);
    return NULL;
}

static BOOLEAN AgxwPageTableTransactionFaultInjected(
    PAGXW_ADAPTER Adapter)
{
    LONG ordinal = InterlockedIncrement(
        &Adapter->PageTableTransactionPrepareOrdinal);
    LONG fail_after = InterlockedCompareExchange(
        &Adapter->PageTableTransactionFaultAfter, 0, 0);

    return agxw_page_table_transaction_fault_hit(
               (uint32_t)fail_after, (uint32_t)ordinal) != 0
               ? TRUE
               : FALSE;
}

static PAGXW_PAGE_TABLE_TRANSACTION_SHADOW
AgxwPageTableTransactionFindPrepared(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, HANDLE OwnerProcess)
{
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW unowned = NULL;
    ULONG index;

    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];

        if (plan->CanonicalPhysicalAddress != CanonicalPhysical)
            continue;
        if (OwnerProcess == NULL || plan->OwnerProcess == OwnerProcess)
            return plan;
        if (plan->OwnerProcess == NULL) {
            if (unowned != NULL)
                return NULL;
            unowned = plan;
        }
    }
    return unowned;
}

static BOOLEAN AgxwPageTableShadowLiveValid(
    PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD twin;

    if (Shadow == NULL || !Shadow->InUse || Shadow->Prepared ||
        Shadow->HardwareCpuAddress == NULL ||
        Shadow->HardwarePhysicalAddress.QuadPart <= 0 ||
        ((uint64_t)Shadow->HardwarePhysicalAddress.QuadPart &
         (AGXW_PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    twin = (PAGXW_PAGE_TABLE_TWIN_RECORD)Shadow->TwinRecord;
    return twin != NULL && twin->State == AGXW_PAGE_TABLE_TWIN_LIVE &&
           twin->CpuAddress == Shadow->HardwareCpuAddress &&
           twin->PhysicalAddress.QuadPart ==
               Shadow->HardwarePhysicalAddress.QuadPart;
}

static NTSTATUS AgxwPageTableTransactionPrepareNewLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, PVOID VidMmCpuAddress,
    HANDLE OwnerProcess, BOOLEAN BackingBound,
    SIZE_T BackingAperturePage, uint64_t BackingGeneration,
    PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    PAGXW_PAGE_TABLE_TWIN_RECORD twin = NULL;
    ULONG index;

    if (Transaction->ShadowCount >=
        AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (AgxwPageTableTransactionFaultInjected(Adapter))
        return STATUS_INSUFFICIENT_RESOURCES;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        if (!Adapter->PageTableShadows[index].InUse &&
            !Adapter->PageTableShadows[index].Prepared) {
            shadow = &Adapter->PageTableShadows[index];
            break;
        }
    }
    if (shadow == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    shadow->Prepared = TRUE;
    twin = AgxwPageTableTwinReserveLocked(Adapter);
    if (twin == NULL) {
        AgxwPageTableShadowDiscardBacking(Adapter, shadow);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    shadow->TwinRecord = twin;
    shadow->HardwareCpuAddress = twin->CpuAddress;
    shadow->HardwarePhysicalAddress = twin->PhysicalAddress;
    if (VidMmCpuAddress != NULL)
        RtlCopyMemory(
            twin->CpuAddress, VidMmCpuAddress,
            (SIZE_T)AGXW_PAGE_SIZE);
    else
        RtlZeroMemory(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    shadow->CanonicalPhysicalAddress = CanonicalPhysical;
    shadow->OwnerProcess = OwnerProcess;
    shadow->BackingBound = BackingBound;
    shadow->BackingAperturePage = BackingAperturePage;
    shadow->BackingGeneration = BackingGeneration;
    if (BackingBound && BackingGeneration != 0u) {
        shadow->LastBackingAperturePage = BackingAperturePage;
        shadow->LastBackingGeneration = BackingGeneration;
    }
    shadow->Prepared = TRUE;

    plan = &Transaction->Shadow[Transaction->ShadowCount++];
    RtlZeroMemory(plan, sizeof(*plan));
    plan->Shadow = shadow;
    plan->CanonicalPhysicalAddress = CanonicalPhysical;
    plan->BackingAperturePage = BackingAperturePage;
    plan->BackingGeneration = BackingGeneration;
    plan->OwnerProcess = OwnerProcess;
    plan->NewShadow = TRUE;
    plan->BackingBound = BackingBound;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPageTableTransactionPrepareShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, PVOID VidMmCpuAddress,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    SIZE_T backing_aperture_page = 0u;
    uint64_t backing_generation = 0u;
    BOOLEAN has_backing;

    if (ShadowOut != NULL)
        *ShadowOut = NULL;
    if (CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        ShadowOut == NULL)
        return STATUS_INVALID_PARAMETER;

    plan = AgxwPageTableTransactionFindPrepared(
        Transaction, CanonicalPhysical, OwnerProcess);
    if (plan != NULL) {
        if (OwnerProcess != NULL && plan->OwnerProcess == NULL)
            plan->OwnerProcess = OwnerProcess;
        *ShadowOut = plan->Shadow;
        return STATUS_SUCCESS;
    }

    has_backing = AgxwFindPageTableApertureBackingLocked(
        Adapter, CanonicalPhysical,
        &backing_aperture_page, &backing_generation);
    if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
            Adapter, CanonicalPhysical, OwnerProcess, &shadow)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 192);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (OwnerProcess != NULL &&
        (shadow == NULL || shadow->OwnerProcess != OwnerProcess) &&
        !AgxwPageTableTransactionPreflightOwnerLocked(
            Transaction, CanonicalPhysical, OwnerProcess)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 191);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow == NULL) {
        return AgxwPageTableTransactionPrepareNewLocked(
            Transaction, CanonicalPhysical, VidMmCpuAddress,
            OwnerProcess, has_backing, backing_aperture_page,
            backing_generation, ShadowOut);
    }
    if (!AgxwPageTableShadowLiveValid(shadow)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 193);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow->CanonicalPhysicalAddress != CanonicalPhysical) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 194);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (has_backing && shadow->BackingBound &&
        (shadow->BackingAperturePage != backing_aperture_page ||
         shadow->BackingGeneration != backing_generation)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 195);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (OwnerProcess != NULL && shadow->OwnerProcess != NULL &&
        shadow->OwnerProcess != OwnerProcess) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 196);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Transaction->ShadowCount >=
        AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        return STATUS_INSUFFICIENT_RESOURCES;
    plan = &Transaction->Shadow[Transaction->ShadowCount++];
    RtlZeroMemory(plan, sizeof(*plan));
    plan->Shadow = shadow;
    plan->CanonicalPhysicalAddress = CanonicalPhysical;
    plan->OwnerProcess = OwnerProcess != NULL
                             ? OwnerProcess : shadow->OwnerProcess;
    plan->BackingBound = has_backing ? TRUE : shadow->BackingBound;
    plan->BackingAperturePage = has_backing
                                    ? backing_aperture_page
                                    : shadow->BackingAperturePage;
    plan->BackingGeneration = has_backing
                                  ? backing_generation
                                  : shadow->BackingGeneration;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPageTableTransactionPrepareCpuShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PVOID VidMmCpuAddress, HANDLE OwnerProcess,
    PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PHYSICAL_ADDRESS canonical;

    if (VidMmCpuAddress == NULL)
        return STATUS_INVALID_PARAMETER;
    canonical = MmGetPhysicalAddress(VidMmCpuAddress);
    if (canonical.QuadPart <= 0)
        return STATUS_DATATYPE_MISALIGNMENT;
    return AgxwPageTableTransactionPrepareShadowLocked(
        Transaction, (uint64_t)canonical.QuadPart,
        VidMmCpuAddress, OwnerProcess, ShadowOut);
}

/* Release the shared page-table transaction, zeroing only what was used.
 *
 * The transaction embeds Shadow[2049] and Reclaim[4096] -- about 130 KB -- and
 * a typical UPDATE_PAGE_TABLE fills one to three shadow slots. Zeroing the
 * whole object at begin AND again at commit/abort was ~260 KB of memset per
 * paging operation, under DeviceLock, to scrub a few hundred used bytes. Under
 * a MakeResident burst that is tens of MB/s of pure memset on the paging
 * thread.
 *
 * Only the prefixes are zeroed because only the prefixes are ever read: every
 * iteration in this file is bounded by ShadowCount or ReclaimCount, never by
 * the array capacity, and each shadow plan is explicitly zeroed as it is
 * appended (AgxwPageTableTransactionAppendShadow). Entries above the counts
 * are unreachable by construction, so scrubbing them bought nothing. */
static VOID AgxwPageTableTransactionScrubLocked(
    _Inout_ PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    ULONG shadow_count = Transaction->ShadowCount;
    ULONG reclaim_count = Transaction->ReclaimCount;

    if (shadow_count > AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        shadow_count = AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS;
    if (reclaim_count > AGXW_PAGE_TABLE_SHADOW_CAPACITY)
        reclaim_count = AGXW_PAGE_TABLE_SHADOW_CAPACITY;
    if (shadow_count != 0u) {
        RtlZeroMemory(Transaction->Shadow,
                      (SIZE_T)shadow_count * sizeof(Transaction->Shadow[0]));
    }
    if (reclaim_count != 0u) {
        RtlZeroMemory(Transaction->Reclaim,
                      (SIZE_T)reclaim_count * sizeof(Transaction->Reclaim[0]));
    }
    Transaction->Adapter = NULL;
    Transaction->ShadowCount = 0u;
    Transaction->ReclaimCount = 0u;
}

static VOID AgxwPageTableTransactionAbortLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    PAGXW_ADAPTER Adapter;
    ULONG index;

    if (Transaction == NULL || Transaction->Adapter == NULL)
        return;
    Adapter = Transaction->Adapter;
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];

        if (plan->NewShadow)
            AgxwPageTableShadowDiscardBacking(Adapter, plan->Shadow);
    }
    AgxwPageTableTransactionScrubLocked(Transaction);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionInUse, 0);
}

/* All resource work and semantic validation has completed. This routine is a
 * mechanical ownership transfer: it allocates, maps, copies and validates
 * nothing, so no prefix of the hierarchy can become live on failure. */
static VOID AgxwPageTableTransactionCommitLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    ULONG index;

    for (index = 0u; index < Transaction->ReclaimCount; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = Transaction->Reclaim[index];
        PAGXW_PROCESS process;

        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == shadow->OwnerProcess &&
                process->RootPhysicalAddress ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart) {
                process->RootPhysicalAddress = 0u;
                process->RootEntries = 0u;
                break;
            }
        }
        AgxwReleasePageTableShadowLocked(Adapter, shadow);
    }
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];
        PAGXW_PAGE_TABLE_SHADOW shadow = plan->Shadow;

        shadow->CanonicalPhysicalAddress =
            plan->CanonicalPhysicalAddress;
        shadow->BackingAperturePage = plan->BackingAperturePage;
        shadow->BackingGeneration = plan->BackingGeneration;
        if (plan->BackingBound && plan->BackingGeneration != 0u) {
            shadow->LastBackingAperturePage =
                plan->BackingAperturePage;
            shadow->LastBackingGeneration =
                plan->BackingGeneration;
        }
        shadow->OwnerProcess = plan->OwnerProcess;
        shadow->BackingBound = plan->BackingBound;
        Adapter->PageTableShadowGeneration++;
        if (Adapter->PageTableShadowGeneration == 0u)
            Adapter->PageTableShadowGeneration++;
        shadow->Generation = Adapter->PageTableShadowGeneration;
        if (plan->NewShadow) {
            PAGXW_PAGE_TABLE_TWIN_RECORD twin =
                (PAGXW_PAGE_TABLE_TWIN_RECORD)shadow->TwinRecord;

            if (twin != NULL)
                twin->State = AGXW_PAGE_TABLE_TWIN_LIVE;
            shadow->Prepared = FALSE;
            shadow->InUse = TRUE;
            Adapter->PageTableShadowCount++;
        }
    }
    AgxwPageTableTransactionScrubLocked(Transaction);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionInUse, 0);
}

/* DeviceLock must be held. DestroyProcess calls this only after device and VM
 * references are gone, so no hardware root can still name these twins. This
 * is the deterministic lifetime boundary for UPDATE-before-MAP provisional
 * shadows, which never acquire an MDL identity and therefore cannot rely on a
 * later UNMAP_APERTURE_SEGMENT callback for collection. */
_Use_decl_annotations_
VOID AgxwReleasePageTableShadowsForProcessLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    ULONG index;

    if (Adapter == NULL || ProcessHandle == NULL ||
        Adapter->PageTableShadows == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->OwnerProcess == ProcessHandle) {
            AgxwReleasePageTableShadowLocked(Adapter, shadow);
        }
    }
}

/* DeviceLock must be held. Partial destruction of one 16 KiB hardware table
 * is never representable and must be refused before the aperture split. */
static NTSTATUS AgxwPageTableShadowUnmapPreflightLocked(
    PAGXW_ADAPTER Adapter, SIZE_T FirstAperturePage,
    SIZE_T NumberOfPages,
    PAGXW_PAGE_TABLE_TRANSACTION *TransactionOut)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction = NULL;
    ULONG index;
    NTSTATUS status;

    if (TransactionOut == NULL)
        return STATUS_INVALID_PARAMETER;
    *TransactionOut = NULL;
    status = AgxwPageTableTransactionBeginLocked(
        Adapter, &transaction);
    if (!NT_SUCCESS(status))
        return status;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        int classification;

        if (!shadow->InUse || !shadow->BackingBound) {
            continue;
        }
        classification = agxw_page_table_shadow_unmap_classify(
            shadow->BackingAperturePage, FirstAperturePage,
            NumberOfPages);
        if (classification == AGXW_SHADOW_UNMAP_PARTIAL) {
            AgxwPageTableTransactionAbortLocked(transaction);
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    *TransactionOut = transaction;
    return STATUS_SUCCESS;
}

/* Keep process-owned twins alive across VidMm eviction: a root or parent
 * descriptor may still reach them. DestroyProcess is the exact final
 * ownership boundary. */
static VOID AgxwDetachPageTableShadowsForUnmapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T FirstAperturePage,
    SIZE_T NumberOfPages)
{
    ULONG index;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        if (!shadow->InUse || !shadow->BackingBound) {
            continue;
        }
        if (agxw_page_table_shadow_unmap_classify(
                shadow->BackingAperturePage, FirstAperturePage,
                NumberOfPages) == AGXW_SHADOW_UNMAP_CONTAINED) {
            /* Preserve LastBacking* as the exact owner-qualified historical
             * identity for a later per-context SetRootPageTable callback. */
            shadow->BackingAperturePage = 0u;
            shadow->BackingGeneration = 0u;
            shadow->BackingBound = FALSE;
            Adapter->PageTableShadowGeneration++;
            if (Adapter->PageTableShadowGeneration == 0u)
                Adapter->PageTableShadowGeneration++;
            shadow->Generation = Adapter->PageTableShadowGeneration;
        }
    }
}

/* DeviceLock must be held. */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuPhysicalAddressLocked(
    PAGXW_ADAPTER Adapter, const D3DGPU_PHYSICAL_ADDRESS *Address,
    SIZE_T Length, HANDLE OwnerProcess, uint64_t *PhysicalAddress)
{
    uint64_t offset;
    ULONG index;
    ULONG active_seen = 0u;

    if (PhysicalAddress != NULL) {
        *PhysicalAddress = 0u;
    }
    if (Adapter == NULL || Address == NULL || PhysicalAddress == NULL ||
        Length == 0u || Address->Padding != 0u ||
        (Address->SegmentOffset & (PAGE_SIZE - 1u)) != 0u ||
        (Length & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    offset = Address->SegmentOffset;
    if (offset >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Length > AGXW_PHYSICAL_ADDRESS_LIMIT - offset) {
        return FALSE;
    }
    if (Address->SegmentId == 0u) {
        PAGXW_PAGE_TABLE_SHADOW shadow = NULL;

        /* UPDATE_PAGE_TABLE parent entries, FLUSH_TLB and SetRootPageTable all
         * name the canonical first PFN even when VidMm's four backing PFNs are
         * discontiguous. Prefer the exact hardware twin before considering a
         * directly walkable aligned system address. */
        if (Length == (SIZE_T)AGXW_PAGE_SIZE) {
            if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                    Adapter, offset, OwnerProcess, &shadow)) {
                return FALSE;
            }
            if (shadow != NULL) {
                *PhysicalAddress =
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
                return TRUE;
            }
        }
        *PhysicalAddress = offset;
        return TRUE;
    }
    if (Address->SegmentId == AGXW_SEGMENT_LOCAL) {
        uint64_t local_physical = 0u;

        if (agxw_backing_pool_local_physical(
                &Adapter->BackingPoolPartition, offset, (uint64_t)Length,
                (uint64_t)PAGE_SIZE, &local_physical) !=
                AGXW_BACKING_POOL_OK ||
            local_physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (uint64_t)Length >
                AGXW_PHYSICAL_ADDRESS_LIMIT - local_physical) {
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->LocalSegmentRangeRejects);
            return FALSE;
        }
        *PhysicalAddress = local_physical;
        return TRUE;
    }
    if (Address->SegmentId != AGXW_SEGMENT_APERTURE ||
        Adapter->ApertureMappings == NULL ||
        offset >= (uint64_t)Adapter->ApertureSegmentSize ||
        (uint64_t)Length >
            (uint64_t)Adapter->ApertureSegmentSize - offset) {
        return FALSE;
    }

    if (Adapter->ApertureMappingCount >
        Adapter->ApertureMappingCapacity) {
        return FALSE;
    }
    for (index = 0u;
         index < Adapter->ApertureMappingCapacity &&
             active_seen < Adapter->ApertureMappingCount;
         index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];
        SIZE_T request_page = (SIZE_T)(offset / PAGE_SIZE);
        SIZE_T request_pages = Length / PAGE_SIZE;
        SIZE_T relative_page;

        if (!mapping->InUse) {
            continue;
        }
        active_seen++;
        if (request_page < mapping->OffsetInPages ||
            request_page - mapping->OffsetInPages > mapping->NumberOfPages ||
            request_pages > mapping->NumberOfPages -
                                (request_page - mapping->OffsetInPages)) {
            continue;
        }
        relative_page = request_page - mapping->OffsetInPages;
        if (mapping->Dummy) {
            /* DummyPage is one 4 KiB page repeated over the unmapped aperture
             * range. It can safely satisfy a single system PTE, but it cannot
             * masquerade as a contiguous 16 KiB hardware page table. */
            if (request_pages != 1u ||
                mapping->DummyPage.QuadPart < 0 ||
                ((uint64_t)mapping->DummyPage.QuadPart &
                 (PAGE_SIZE - 1u)) != 0u ||
                (uint64_t)mapping->DummyPage.QuadPart >=
                    AGXW_PHYSICAL_ADDRESS_LIMIT) {
                return FALSE;
            }
            *PhysicalAddress = (uint64_t)mapping->DummyPage.QuadPart;
            return TRUE;
        } else {
            PFN_NUMBER first_pfn;
            uint64_t first;
            SIZE_T page;

            if (Adapter->AperturePagePfns == NULL ||
                request_page > Adapter->AperturePageCount ||
                request_pages >
                    Adapter->AperturePageCount - request_page) {
                return FALSE;
            }
            first_pfn = Adapter->AperturePagePfns[request_page];
            if (first_pfn == AGXW_APERTURE_INVALID_PFN) {
                return FALSE;
            }
            first = (uint64_t)first_pfn << PAGE_SHIFT;

            if (request_pages == AGXW_PAGES_PER_UAT_PAGE) {
                PAGXW_PAGE_TABLE_SHADOW shadow = NULL;

                if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                        Adapter, first, OwnerProcess, &shadow))
                    return FALSE;
                if (shadow != NULL && shadow->BackingBound &&
                    shadow->BackingAperturePage == request_page &&
                    shadow->BackingGeneration == mapping->Generation &&
                    shadow->HardwarePhysicalAddress.QuadPart > 0) {
                    *PhysicalAddress =
                        (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
                    return TRUE;
                }
            }

            for (page = 1u; page < request_pages; page++) {
                uint64_t physical =
                    (uint64_t)Adapter->AperturePagePfns[
                        request_page + page] << PAGE_SHIFT;

                if (Adapter->AperturePagePfns[request_page + page] ==
                        AGXW_APERTURE_INVALID_PFN ||
                    physical != first + (uint64_t)page * PAGE_SIZE) {
                    return FALSE;
                }
            }
            if (first >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                (uint64_t)Length > AGXW_PHYSICAL_ADDRESS_LIMIT - first) {
                return FALSE;
            }
            *PhysicalAddress = first;
            return TRUE;
        }
    }
    return FALSE;
}

/* DeviceLock must be held. VidMm may issue the per-context SetRoot callback
 * after UNMAP_APERTURE_SEGMENT has removed the live MDL/PFN provenance. This
 * resolver accepts only the exact formerly bound table twin for the same
 * process and latest desired root, and only while no live mapping has reused
 * any page in the requested 16-KiB aperture range. */
_Use_decl_annotations_
BOOLEAN AgxwResolveHistoricalPageTableRootLocked(
    PAGXW_ADAPTER Adapter,
    CONST D3DGPU_PHYSICAL_ADDRESS *Address,
    HANDLE OwnerProcess,
    uint64_t DesiredRoot,
    uint64_t *PhysicalAddress,
    UINT *Detail)
{
    PAGXW_PAGE_TABLE_SHADOW found = NULL;
    SIZE_T request_page;
    SIZE_T request_end;
    ULONG active_mappings = 0u;
    ULONG active_shadows = 0u;
    ULONG index;
    UINT mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_ABSENT;

    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (Detail != NULL)
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_ABSENT;
    if (Adapter == NULL || Address == NULL || OwnerProcess == NULL ||
        PhysicalAddress == NULL || Detail == NULL ||
        Address->Padding != 0u ||
        Address->SegmentId != AGXW_SEGMENT_APERTURE ||
        (Address->SegmentOffset & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        Address->SegmentOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        AGXW_PAGE_SIZE >
            (uint64_t)Adapter->ApertureSegmentSize -
                Address->SegmentOffset ||
        DesiredRoot == 0u ||
        (DesiredRoot & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (DesiredRoot >> 48) != 0u) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
        return FALSE;
    }
    if (Adapter->ApertureMappings == NULL ||
        Adapter->ApertureMappingCount >
            Adapter->ApertureMappingCapacity ||
        Adapter->PageTableShadows == NULL ||
        Adapter->PageTableShadowCount >
            Adapter->PageTableShadowCapacity) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }

    request_page = (SIZE_T)(Address->SegmentOffset / PAGE_SIZE);
    request_end = request_page + AGXW_PAGES_PER_UAT_PAGE;
    if (request_end < request_page ||
        request_end > Adapter->AperturePageCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
        return FALSE;
    }
    for (index = 0u; index < Adapter->ApertureMappingCapacity; index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];
        SIZE_T mapping_end;

        if (!mapping->InUse)
            continue;
        active_mappings++;
        if (mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
            return FALSE;
        }
        mapping_end = mapping->OffsetInPages + mapping->NumberOfPages;
        if (request_page < mapping_end &&
            mapping->OffsetInPages < request_end) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LIVE_OVERLAP;
            return FALSE;
        }
    }
    if (active_mappings != Adapter->ApertureMappingCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (!shadow->InUse)
            continue;
        active_shadows++;
        if (shadow->LastBackingGeneration == 0u ||
            shadow->LastBackingAperturePage != request_page)
            continue;
        if (shadow->Prepared || shadow->BackingBound ||
            !AgxwPageTableShadowLiveValid(shadow)) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
            continue;
        }
        if (shadow->OwnerProcess != OwnerProcess) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_OWNER;
            continue;
        }
        if ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart !=
                DesiredRoot ||
            !agxw_page_table_historical_root_match(
                Address->SegmentId, Address->SegmentOffset, 0u,
                shadow->InUse ? 1u : 0u,
                shadow->Prepared ? 1u : 0u,
                shadow->BackingBound ? 1u : 0u,
                (uint64_t)shadow->LastBackingAperturePage,
                shadow->LastBackingGeneration,
                shadow->OwnerProcess == OwnerProcess ? 1u : 0u,
                (uint64_t)shadow->HardwarePhysicalAddress.QuadPart,
                DesiredRoot)) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_ROOT;
            continue;
        }
        if (found != NULL) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_AMBIGUOUS;
            return FALSE;
        }
        found = shadow;
    }
    if (active_shadows != Adapter->PageTableShadowCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }
    if (found == NULL) {
        *Detail = mismatch_detail;
        return FALSE;
    }
    *PhysicalAddress =
        (uint64_t)found->HardwarePhysicalAddress.QuadPart;
    *Detail = AGXW_SET_ROOT_DETAIL_SUCCESS_HISTORY;
    return TRUE;
}

/* DeviceLock must be held.  Hardware twins already live in sixteen physically
 * contiguous slabs.  Resolve through that ownership ledger directly instead
 * of linearly scanning all 4,096 shadow objects for every command-stream read.
 * A LIVE reserve record is equivalent to an InUse shadow: transaction commit
 * publishes both under DeviceLock and shadow release returns the record to
 * FREE before the lock is dropped. */
static BOOLEAN AgxwResolvePageTableTwinSpanLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, SIZE_T Length,
    uint64_t *CpuCookie)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    ULONG slab_index;

    if (CpuCookie != NULL)
        *CpuCookie = 0u;
    if (Adapter == NULL || CpuCookie == NULL || Length == 0u ||
        PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Length >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress ||
        Adapter->PageTableTwinReserveRecords == NULL ||
        Adapter->PageTableTwinReserveCapacity !=
            AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY)
        return FALSE;

    records = (PAGXW_PAGE_TABLE_TWIN_RECORD)
        Adapter->PageTableTwinReserveRecords;
    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)records;
    for (slab_index = 0u;
         slab_index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         slab_index++) {
        PAGXW_PAGE_TABLE_TWIN_SLAB slab = &reserve->Slabs[slab_index];
        uint64_t base;
        uint64_t slab_bytes;
        uint64_t offset;
        uint64_t twin_offset;
        SIZE_T within_twin;
        ULONG twin_in_slab;
        ULONG record_index;
        PAGXW_PAGE_TABLE_TWIN_RECORD record;

        if (slab->AlignedCpuAddress == NULL ||
            slab->AlignedPhysicalAddress.QuadPart <= 0 ||
            slab->TwinCount == 0u ||
            slab->TwinCount > AGXW_PAGE_TABLE_TWINS_PER_SLAB ||
            slab->FirstTwinIndex >=
                Adapter->PageTableTwinReserveCapacity ||
            slab->TwinCount > Adapter->PageTableTwinReserveCapacity -
                                  slab->FirstTwinIndex)
            return FALSE;
        base = (uint64_t)slab->AlignedPhysicalAddress.QuadPart;
        slab_bytes = (uint64_t)slab->TwinCount * AGXW_PAGE_SIZE;
        if ((base & (AGXW_PAGE_SIZE - 1u)) != 0u ||
            base >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            slab_bytes > AGXW_PHYSICAL_ADDRESS_LIMIT - base)
            return FALSE;
        if (PhysicalAddress < base ||
            PhysicalAddress - base >= slab_bytes)
            continue;

        offset = PhysicalAddress - base;
        within_twin = (SIZE_T)(offset & (AGXW_PAGE_SIZE - 1u));
        if (Length > (SIZE_T)AGXW_PAGE_SIZE - within_twin)
            return FALSE;
        twin_in_slab = (ULONG)(offset / AGXW_PAGE_SIZE);
        record_index = slab->FirstTwinIndex + twin_in_slab;
        record = &records[record_index];
        twin_offset = (uint64_t)twin_in_slab * AGXW_PAGE_SIZE;
        if (record->State != AGXW_PAGE_TABLE_TWIN_LIVE ||
            record->CpuAddress !=
                (PVOID)((PUCHAR)slab->AlignedCpuAddress +
                        (SIZE_T)twin_offset) ||
            record->PhysicalAddress.QuadPart <= 0 ||
            (uint64_t)record->PhysicalAddress.QuadPart !=
                base + twin_offset)
            return FALSE;
        *CpuCookie = (uint64_t)(ULONG_PTR)(
            (PUCHAR)record->CpuAddress + within_twin);
        return TRUE;
    }
    return FALSE;
}

/* DeviceLock must be held. Imported tables are allocationless VidMm paging
 * allocations; ordinary BO MDLs are deliberately excluded from this reverse
 * lookup so a large render allocation cannot be mistaken for a page table. */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuCpuPageLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, uint64_t *CpuCookie)
{
    if ((PhysicalAddress & (AGXW_PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    return AgxwResolvePageTableTwinSpanLocked(
        Adapter, PhysicalAddress, (SIZE_T)AGXW_PAGE_SIZE, CpuCookie);
}

/* DeviceLock must be held. Resolve only memory whose lifetime is represented
 * by the live paging ledgers. This is the submission-read counterpart to the
 * table-only resolver above: a UAT walk proves the physical address, and this
 * function proves that the CPU alias still belongs to the same retained MDL
 * (or to a retained hardware table twin). */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuReadbackCpuSpanLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, SIZE_T Length,
    uint64_t *CpuCookie)
{
    return AgxwResolvePageTableTwinSpanLocked(
        Adapter, PhysicalAddress, Length, CpuCookie);
}

static VOID AgxwPagingLock(PAGXW_ADAPTER Adapter)
{
    /* BuildPagingBuffer is PASSIVE_LEVEL in the WDK contract. A push lock in a
     * critical region preserves that IRQL, so the staging allocation and any
     * future page-table backend allocation remain legal. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

static VOID AgxwPagingUnlock(PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

static BOOLEAN AgxwPagingAdapterReady(const PAGXW_ADAPTER Adapter)
{
    /* Firmware state is deliberately absent from this predicate.  Every
     * supported paging operation mutates CPU aliases and driver-owned table
     * twins; the firmware observes them only after a later submission.  A
     * protocol/completion fault can therefore clear FirmwareBooted before
     * dxgkrnl invokes ResetFromTimeout, while VidMm must keep issuing UPDATEs
     * to tear down the failed process.  Gating those UPDATEs on either a live
     * firmware endpoint or a completed TDR stop creates an unbounded
     * INSUFFICIENT_DMA_BUFFER retry storm and prevents ResetFromTimeout from
     * ever reaching its physical-stop boundary.  Stopping is the sole point
     * at which these retained paging resources cease to be usable. */
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared &&
           Adapter->HardwareState.started != 0u && Adapter->Uat != NULL &&
           Adapter->UserUat.kernel_root_configured != 0u;
}

static BOOLEAN AgxwPagingRootAddressValid(
    const D3DGPU_PHYSICAL_ADDRESS *Address)
{
    return Address != NULL && Address->Padding == 0u &&
           agxw_root_page_table_address_validate(
               Address->SegmentId, Address->SegmentOffset) == 0;
}

static BOOLEAN AgxwDxgkPteConvert(const DXGK_PTE *Source,
                                  struct agxw_dxgk_pte *Destination)
{
    if (Source == NULL || Destination == NULL ||
        (Source->Flags & ~AGXW_DXGK_PTE_KNOWN_FLAGS_MASK) != 0u) {
        return FALSE;
    }

    RtlZeroMemory(Destination, sizeof(*Destination));
    if (Source->Valid != 0u &&
        agxw_dxgk_pte_address_to_bytes(
            Source->PageAddress, &Destination->page_address) != 0) {
        return FALSE;
    }
    Destination->valid = (uint8_t)Source->Valid;
    Destination->zero = (uint8_t)Source->Zero;
    Destination->cache_coherent = (uint8_t)Source->CacheCoherent;
    Destination->read_only = (uint8_t)Source->ReadOnly;
    Destination->no_execute = (uint8_t)Source->NoExecute;
    Destination->large_page = (uint8_t)Source->LargePage;
    Destination->segment = (uint8_t)Source->Segment;
    Destination->physical_adapter_index =
        (uint8_t)Source->PhysicalAdapterIndex;
    Destination->page_table_page_size =
        (uint8_t)Source->PageTablePageSize;
    return TRUE;
}

static UINT AgxwUpdateFlagsValue(
    const DXGK_UPDATEPAGETABLEFLAGS *Flags)
{
    UINT value;

    RtlCopyMemory(&value, Flags, sizeof(value));
    return value;
}

static BOOLEAN AgxwPagingOwnersValidLocked(
    PAGXW_ADAPTER Adapter, HANDLE DeviceHandle, HANDLE AllocationHandle)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)DeviceHandle;
    struct agxw_allocation_plan plan;

    if (DeviceHandle != NULL &&
        (device->Magic != AGXW_DEVICE_MAGIC ||
         device->Adapter != Adapter)) {
        return FALSE;
    }
    if (AllocationHandle == NULL) {
        /* System page-table commits are allocationless. The MDL/PFN array is
         * sufficient provenance and rejecting this path bugchecks paging. */
        return TRUE;
    }
    return AgxwGetAllocationPagingPlan(Adapter, AllocationHandle, &plan);
}

static NTSTATUS AgxwMapApertureSegment(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    const SIZE_T offset = Args->MapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->MapApertureSegment.NumberOfPages;
    PAGXW_APERTURE_MAPPING overlap = NULL;
    ULONG overlap_index = MAXULONG;
    ULONG index;

    if (Args->MapApertureSegment.SegmentId != AGXW_SEGMENT_APERTURE ||
        (Args->MapApertureSegment.Flags.Value & ~0x1u) != 0u ||
        Adapter->AperturePagePfns == NULL ||
        !AgxwApertureRangeValid(Adapter, offset, pages) ||
        !AgxwApertureMdlValid(
            Args->MapApertureSegment.pMdl,
            Args->MapApertureSegment.MdlOffset, pages) ||
        !AgxwPagingOwnersValidLocked(
            Adapter, Args->MapApertureSegment.hDevice,
            Args->MapApertureSegment.hAllocation)) {
        return STATUS_INVALID_PARAMETER;
    }
    for (index = 0u; index < Adapter->ApertureMappingCapacity; index++) {
        PAGXW_APERTURE_MAPPING current =
            &Adapter->ApertureMappings[index];

        if (!current->InUse ||
            !AgxwApertureRangesOverlap(
                offset, pages, current->OffsetInPages,
                current->NumberOfPages)) {
            continue;
        }
        if (overlap != NULL) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        overlap = current;
        overlap_index = index;
    }

    if (overlap != NULL && !overlap->Dummy) {
        /* A duplicate Map callback is harmless and can occur while VidMm
         * rebuilds a paging buffer. Any different overlap would destroy PFN
         * provenance for one of the mappings and is refused atomically. */
        if (overlap->OffsetInPages == offset &&
            overlap->NumberOfPages == pages &&
            overlap->Device == Args->MapApertureSegment.hDevice &&
            overlap->Allocation == Args->MapApertureSegment.hAllocation &&
            overlap->MapFlags == Args->MapApertureSegment.Flags.Value &&
            AgxwApertureSnapshotMatchesLocked(
                Adapter, offset, pages,
                Args->MapApertureSegment.pMdl,
                Args->MapApertureSegment.MdlOffset)) {
            return STATUS_SUCCESS;
        }
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (overlap != NULL) {
        SIZE_T old_end = overlap->OffsetInPages + overlap->NumberOfPages;
        SIZE_T map_end = offset + pages;
        BOOLEAN need_left = offset > overlap->OffsetInPages;
        BOOLEAN need_right = map_end < old_end;
        ULONG left_index = MAXULONG;
        ULONG right_index = MAXULONG;

        if (offset < overlap->OffsetInPages || map_end > old_end) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (need_left) {
            left_index = AgxwApertureFindFreeLocked(
                Adapter, overlap_index, MAXULONG);
            if (left_index == MAXULONG) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (need_right) {
            right_index = AgxwApertureFindFreeLocked(
                Adapter, overlap_index, left_index);
            if (right_index == MAXULONG) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        /* The full transaction is preflighted. Publish leftovers before
         * replacing the original slot, while DeviceLock excludes readers. */
        if (need_left) {
            Adapter->ApertureMappings[left_index] = *overlap;
            Adapter->ApertureMappings[left_index].NumberOfPages =
                offset - overlap->OffsetInPages;
            /* The left remnant starts where the original did, so it keeps the
             * original allocation-relative offset. */
            Adapter->ApertureMappingCount++;
        }
        if (need_right) {
            Adapter->ApertureMappings[right_index] = *overlap;
            Adapter->ApertureMappings[right_index].OffsetInPages = map_end;
            Adapter->ApertureMappings[right_index].NumberOfPages =
                old_end - map_end;
            /* The right remnant begins further into the allocation by exactly
             * the pages the new mapping consumed. */
            Adapter->ApertureMappings[right_index].AllocationPageOffset =
                overlap->AllocationPageOffset +
                (map_end - overlap->OffsetInPages);
            Adapter->ApertureMappingCount++;
        }
    } else {
        overlap_index = AgxwApertureFindFreeLocked(
            Adapter, MAXULONG, MAXULONG);
        if (overlap_index == MAXULONG) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        overlap = &Adapter->ApertureMappings[overlap_index];
        Adapter->ApertureMappingCount++;
    }

    RtlZeroMemory(overlap, sizeof(*overlap));
    overlap->OffsetInPages = offset;
    overlap->NumberOfPages = pages;
    overlap->AllocationPageOffset =
        (SIZE_T)Args->MapApertureSegment.MdlOffset;
    Adapter->ApertureMappingGeneration++;
    if (Adapter->ApertureMappingGeneration == 0u)
        Adapter->ApertureMappingGeneration++;
    overlap->Generation = Adapter->ApertureMappingGeneration;
    overlap->Device = Args->MapApertureSegment.hDevice;
    overlap->Allocation = Args->MapApertureSegment.hAllocation;
    overlap->MapFlags = Args->MapApertureSegment.Flags.Value;
    overlap->InUse = TRUE;
    AgxwApertureSnapshotMapLocked(
        Adapter, offset, pages, Args->MapApertureSegment.pMdl,
        Args->MapApertureSegment.MdlOffset);
    AgxwBindProvisionalPageTableShadowsLocked(Adapter);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwUnmapApertureSegment(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    const SIZE_T offset = Args->UnmapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->UnmapApertureSegment.NumberOfPages;
    const uint64_t dummy =
        (uint64_t)Args->UnmapApertureSegment.DummyPage.QuadPart;
    PAGXW_APERTURE_MAPPING mapping = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    ULONG mapping_index = MAXULONG;
    ULONG index;
    NTSTATUS status;

    if (Args->UnmapApertureSegment.SegmentId != AGXW_SEGMENT_APERTURE ||
        Adapter->AperturePagePfns == NULL ||
        !AgxwApertureRangeValid(Adapter, offset, pages) ||
        Args->UnmapApertureSegment.DummyPage.QuadPart < 0 ||
        (dummy & (PAGE_SIZE - 1u)) != 0u ||
        dummy >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        !AgxwPagingOwnersValidLocked(
            Adapter, Args->UnmapApertureSegment.hDevice,
            Args->UnmapApertureSegment.hAllocation)) {
        return STATUS_INVALID_PARAMETER;
    }

    for (index = 0u; index < Adapter->ApertureMappingCapacity; index++) {
        PAGXW_APERTURE_MAPPING current =
            &Adapter->ApertureMappings[index];
        SIZE_T relative;

        if (!current->InUse || offset < current->OffsetInPages) {
            continue;
        }
        relative = offset - current->OffsetInPages;
        if (relative <= current->NumberOfPages &&
            pages <= current->NumberOfPages - relative) {
            mapping = current;
            mapping_index = index;
            break;
        }
    }

    if (mapping == NULL) {
        /* dxgkrnl may issue an allocationless detach for system paging state
         * that never acquired a driver allocation. There is no hardware GART
         * to tear down in that case, and failing a paging detach is fatal. */
        return STATUS_SUCCESS;
    }
    if (mapping->Dummy && mapping->OffsetInPages == offset &&
        mapping->NumberOfPages == pages &&
        mapping->DummyPage.QuadPart ==
            Args->UnmapApertureSegment.DummyPage.QuadPart) {
        /* Exact replay of the same detach is idempotent. A partial range or a
         * new dummy page must continue through the split transaction below;
         * rewriting the outer span would change unrelated translations. */
        return STATUS_SUCCESS;
    }
    if ((Args->UnmapApertureSegment.hDevice != NULL &&
         mapping->Device != Args->UnmapApertureSegment.hDevice) ||
        (Args->UnmapApertureSegment.hAllocation != NULL &&
         mapping->Allocation != Args->UnmapApertureSegment.hAllocation)) {
        return STATUS_SUCCESS;
    }
    /* Direct scanout retains this exact durable aperture generation until the
     * display transport retires it. Splitting or replacing the interval would
     * redirect the physical vector while AppleDisplay still consumes it. */
    if (InterlockedCompareExchange(
            &mapping->DisplayReferenceCount, 0, 0) != 0) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 187);
        return STATUS_DEVICE_BUSY;
    }
    if (!mapping->Dummy) {
        status = AgxwPageTableShadowUnmapPreflightLocked(
            Adapter, offset, pages, &table_transaction);
        if (!NT_SUCCESS(status))
            return status;
    }

    {
        SIZE_T old_offset = mapping->OffsetInPages;
        SIZE_T old_end = old_offset + mapping->NumberOfPages;
        SIZE_T unmap_end = offset + pages;
        BOOLEAN need_left = offset > old_offset;
        BOOLEAN need_right = unmap_end < old_end;
        ULONG left_index = MAXULONG;
        ULONG right_index = MAXULONG;

        if (need_left) {
            left_index = AgxwApertureFindFreeLocked(
                Adapter, mapping_index, MAXULONG);
            if (left_index == MAXULONG) {
                AgxwPageTableTransactionAbortLocked(table_transaction);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (need_right) {
            right_index = AgxwApertureFindFreeLocked(
                Adapter, mapping_index, left_index);
            if (right_index == MAXULONG) {
                AgxwPageTableTransactionAbortLocked(table_transaction);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (!mapping->Dummy) {
            AgxwPageTableTransactionCommitLocked(table_transaction);
            table_transaction = NULL;
            AgxwDetachPageTableShadowsForUnmapLocked(
                Adapter, offset, pages);
        }
        if (need_left) {
            Adapter->ApertureMappings[left_index] = *mapping;
            Adapter->ApertureMappings[left_index].NumberOfPages =
                offset - old_offset;
            Adapter->ApertureMappingCount++;
        }
        if (need_right) {
            Adapter->ApertureMappings[right_index] = *mapping;
            Adapter->ApertureMappings[right_index].OffsetInPages = unmap_end;
            Adapter->ApertureMappings[right_index].NumberOfPages =
                old_end - unmap_end;
            Adapter->ApertureMappingCount++;
        }
    }

    RtlZeroMemory(mapping, sizeof(*mapping));
    mapping->OffsetInPages = offset;
    mapping->NumberOfPages = pages;
    mapping->DummyPage = Args->UnmapApertureSegment.DummyPage;
    mapping->Device = Args->UnmapApertureSegment.hDevice;
    mapping->Allocation = Args->UnmapApertureSegment.hAllocation;
    mapping->InUse = TRUE;
    mapping->Dummy = TRUE;
    AgxwApertureSnapshotUnmapLocked(Adapter, offset, pages);
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwNormalizeDxgkPteLocked(
    PAGXW_ADAPTER Adapter, struct agxw_dxgk_pte *Pte, SIZE_T Length,
    HANDLE OwnerProcess)
{
    D3DGPU_PHYSICAL_ADDRESS address;
    uint64_t physical;

    if (Pte == NULL || !Pte->valid) {
        return Pte != NULL;
    }
    RtlZeroMemory(&address, sizeof(address));
    address.SegmentId = Pte->segment;
    address.SegmentOffset = Pte->page_address;
    if (!AgxwResolveGpuPhysicalAddressLocked(
            Adapter, &address, Length, OwnerProcess, &physical)) {
        return FALSE;
    }
    Pte->page_address = physical;
    Pte->segment = 0u;
    return TRUE;
}

/* DeviceLock must be held. VidMm creates privileged DMA buffers itself, so
 * UPDATE_PAGE_TABLE is documented to carry a NULL hAllocation for them. Do
 * not turn that into a general allocationless-leaf escape: prove that every
 * original PTE names consecutive pages of one live, non-dummy aperture MAP
 * whose allocation handle was also NULL. The durable PFN snapshot is used
 * because the MAP callback's MDL is not owned past BuildPagingBuffer. */
static BOOLEAN AgxwAllocationlessDmaRunMappedLocked(
    PAGXW_ADAPTER Adapter, const struct agxw_dxgk_pte *Ptes,
    uint32_t EntryCount, SIZE_T EntryLength)
{
    SIZE_T pages_per_entry;
    SIZE_T total_pages;
    ULONG mapping_index;

    if (Adapter == NULL || Ptes == NULL || EntryCount == 0u ||
        Adapter->ApertureMappingCount == 0u ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL ||
        (EntryLength != (SIZE_T)AGXW_WDDM_PAGE_SIZE &&
         EntryLength != (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE) ||
        (EntryLength & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    pages_per_entry = EntryLength / PAGE_SIZE;
    if ((SIZE_T)EntryCount > MAXSIZE_T / pages_per_entry) {
        return FALSE;
    }
    total_pages = (SIZE_T)EntryCount * pages_per_entry;

    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        SIZE_T relative;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Allocation != NULL ||
            mapping->NumberOfPages < total_pages ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages) {
            continue;
        }
        for (relative = 0u;
             relative <= mapping->NumberOfPages - total_pages;
             relative++) {
            SIZE_T entry;
            BOOLEAN match = TRUE;

            for (entry = 0u; entry < (SIZE_T)EntryCount && match;
                 entry++) {
                const struct agxw_dxgk_pte *pte = &Ptes[entry];
                SIZE_T subpage;

                if (!pte->valid || pte->zero || pte->large_page ||
                    pte->physical_adapter_index != 0u ||
                    (pte->page_address & (PAGE_SIZE - 1u)) != 0u ||
                    (pte->segment != 0u &&
                     pte->segment != AGXW_SEGMENT_APERTURE)) {
                    match = FALSE;
                    break;
                }
                for (subpage = 0u; subpage < pages_per_entry;
                     subpage++) {
                    SIZE_T aperture_page =
                        mapping->OffsetInPages + relative +
                        entry * pages_per_entry + subpage;
                    PFN_NUMBER snapshot =
                        Adapter->AperturePagePfns[aperture_page];

                    if (snapshot == AGXW_APERTURE_INVALID_PFN) {
                        match = FALSE;
                        break;
                    }
                    if (pte->segment == 0u) {
                        uint64_t expected =
                            pte->page_address +
                            (uint64_t)subpage * PAGE_SIZE;

                        if (expected >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                            (uint64_t)snapshot !=
                                (expected >> PAGE_SHIFT)) {
                            match = FALSE;
                            break;
                        }
                    } else if ((pte->page_address >> PAGE_SHIFT) +
                                   subpage !=
                               (uint64_t)aperture_page) {
                        match = FALSE;
                        break;
                    }
                }
            }
            if (match) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* DeviceLock must be held. Every kernel-owned lightweight SystemContext or
 * InternalContext can receive a scheduler DMA pool. VidMm has mapped these as
 * either sixteen discontiguous 4-KiB PFNs for a 64-KiB allocation or four
 * contiguous PFNs for one native 16-KiB page. Both requests are handleless and
 * can arrive before CreateContext. The portable validator pins their complete
 * geometry and proves the substituted per-process twin group by group. */
static BOOLEAN AgxwPagingDmaTwinUpdateValidLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    UINT Flags, BOOLEAN Repeat, uint64_t *TwinPhysicalAddress)
{
    struct agxw_dxgk_pte entries[
        AGXW_WDDM_LARGE_PAGE_SIZE / AGXW_WDDM_PAGE_SIZE];
    uint64_t twin_physical = 0u;
    uint32_t index;

    if (TwinPhysicalAddress != NULL)
        *TwinPhysicalAddress = 0u;
    if (Adapter == NULL || Update == NULL || Repeat ||
        TwinPhysicalAddress == NULL ||
        (Flags != 0u && Flags != 0x2u) ||
        !AgxwProcessPagingDmaTwinLocked(
            Adapter, Update->hProcess, &twin_physical) ||
        (twin_physical &
         (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        Update->hAllocation != NULL || Update->PageTableLevel != 0u ||
        Update->DriverProtection != 0u ||
        Update->AllocationOffsetInBytes != 0u ||
        (Update->NumPageTableEntries != AGXW_PTE_GROUP_COALESCE_4K &&
         Update->NumPageTableEntries !=
             AGXW_WDDM_LARGE_PAGE_SIZE / PAGE_SIZE) ||
        Update->pPageTableEntries == NULL ||
        Update->pPageTableEntries64KB != NULL) {
        return FALSE;
    }
    for (index = 0u; index < Update->NumPageTableEntries; index++) {
        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[index], &entries[index])) {
            return FALSE;
        }
    }
    if (agxw_paging_dma_twin_leaf_span_validate(
            entries, Update->NumPageTableEntries, Update->StartIndex,
            (uint64_t)Update->FirstPteVirtualAddress,
            twin_physical, AGXW_PHYSICAL_ADDRESS_LIMIT) != 0) {
        return FALSE;
    }
    *TwinPhysicalAddress = twin_physical;
    return TRUE;
}

static NTSTATUS AgxwValidateAllocationRange(
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    const struct agxw_allocation_plan *Plan,
    BOOLEAN HasPlan,
    uint64_t LogicalPageSize)
{
    uint64_t length;

    if (Update->PageTableLevel != 0u) {
        return STATUS_SUCCESS;
    }
    if (LogicalPageSize != AGXW_WDDM_PAGE_SIZE &&
        LogicalPageSize != AGXW_WDDM_LARGE_PAGE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((uint64_t)Update->NumPageTableEntries >
        UINT64_MAX / LogicalPageSize) {
        return STATUS_INVALID_PARAMETER;
    }
    length = (uint64_t)Update->NumPageTableEntries * LogicalPageSize;
    if (Update->hAllocation == NULL) {
        return STATUS_SUCCESS; /* valid PTEs are rejected during translation */
    }
    if (!HasPlan || Update->AllocationOffsetInBytes > Plan->allocation_size ||
        length > Plan->allocation_size - Update->AllocationOffsetInBytes) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Update->AllocationOffsetInBytes & (LogicalPageSize - 1u)) != 0u ||
        (length & (LogicalPageSize - 1u)) != 0u) {
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    return STATUS_SUCCESS;
}

static VOID AgxwGetLocalLeafDisposition(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    const struct agxw_dxgk_pte *SourceGroups,
    uint32_t GroupCount,
    LONG *DirectNativePages,
    LONG *UnexpectedShadowPages,
    LONG *MixedNativePages)
{
    uint32_t direct = 0u;
    uint32_t unexpected = 0u;
    uint32_t mixed = 0u;

    if (DirectNativePages == NULL || UnexpectedShadowPages == NULL ||
        MixedNativePages == NULL)
        return;
    *DirectNativePages = 0;
    *UnexpectedShadowPages = 0;
    *MixedNativePages = 0;
    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    AgxwAllocationLeafTransactionRangeDisposition(
        Transaction, SourceGroups, GroupCount,
        Adapter->BackingPoolPartition.vidmm_local_base,
        Adapter->BackingPoolPartition.vidmm_local_size,
        &direct, &unexpected, &mixed);
    *DirectNativePages = (LONG)direct;
    *UnexpectedShadowPages = (LONG)unexpected;
    *MixedNativePages = (LONG)mixed;
}

static NTSTATUS AgxwPrepareLeafEntries64K(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN AllowAllocationlessDma,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut,
    LONG *ZeroCopyDelta,
    LONG *LocalDirectDelta,
    LONG *LocalUnexpectedDelta,
    LONG *LocalMixedDelta)
{
    uint32_t input_count;
    uint32_t input_index;
    LONG zero_copy_delta = 0;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (ZeroCopyDelta != NULL)
        *ZeroCopyDelta = 0;
    if (LocalDirectDelta != NULL)
        *LocalDirectDelta = 0;
    if (LocalUnexpectedDelta != NULL)
        *LocalUnexpectedDelta = 0;
    if (LocalMixedDelta != NULL)
        *LocalMixedDelta = 0;

    if (TransactionOut == NULL || ZeroCopyDelta == NULL ||
        LocalDirectDelta == NULL || LocalUnexpectedDelta == NULL ||
        LocalMixedDelta == NULL ||
        OutputCount == 0u ||
        OutputCount % AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    input_count = OutputCount / AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
    for (input_index = 0u; input_index < input_count; input_index++) {
        struct agxw_dxgk_pte pte;
        BOOLEAN allocationless_dma;
        uint32_t source_index = Repeat ? 0u : input_index;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[source_index], &pte)) {
            return STATUS_DATA_ERROR;
        }
        allocationless_dma =
            AllowAllocationlessDma &&
            AgxwAllocationlessDmaRunMappedLocked(
                Adapter, &pte, 1u,
                (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE);
        if (!AgxwNormalizeDxgkPteLocked(
                Adapter, &pte, (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE,
                Update->hProcess)) {
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if (pte.valid && !HasPlan && !allocationless_dma) {
            return STATUS_INVALID_HANDLE;
        }
        /* CreateAllocation and the resident aperture segment both require
         * VidMm's 64-KiB page format. One normalized source PTE therefore
         * names a physically contiguous 64-KiB run, which the AGX UAT can
         * address directly as four 16-KiB leaves. */
        if (HasPlan) {
            uint32_t native_page;

            for (native_page = 0u;
                 native_page < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
                 native_page++) {
                uint32_t output_index =
                    input_index * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE +
                    native_page;
                uint32_t subpage;

                for (subpage = 0u;
                     subpage < AGXW_PTE_GROUP_COALESCE_4K; subpage++) {
                    struct agxw_dxgk_pte *group_pte =
                        &Adapter->PagingLeafSourceGroups[
                            output_index * AGXW_PTE_GROUP_COALESCE_4K +
                            subpage];

                    *group_pte = pte;
                    if (pte.valid) {
                        group_pte->page_address =
                            pte.page_address +
                            (uint64_t)native_page * AGXW_PAGE_SIZE +
                            (uint64_t)subpage * AGXW_WDDM_PAGE_SIZE;
                    }
                }
            }
        } else if (agxw_pte_expand_64k(
                       &pte, DriverProtection,
                       &Staged[input_index *
                               AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE]) != 0) {
            return STATUS_DATATYPE_MISALIGNMENT;
        }
        if (pte.valid && (HasPlan || allocationless_dma))
            zero_copy_delta++;
    }
    if (HasPlan) {
        NTSTATUS status = AgxwPrepareAllocationLeafTransactionLocked(
            Adapter, Update->hAllocation,
            Update->AllocationOffsetInBytes,
            Adapter->PagingLeafSourceGroups, OutputCount,
            DriverProtection, Staged, TransactionOut);

        if (!NT_SUCCESS(status))
            return status;
        AgxwGetLocalLeafDisposition(
            Adapter, *TransactionOut, Adapter->PagingLeafSourceGroups,
            OutputCount, LocalDirectDelta, LocalUnexpectedDelta,
            LocalMixedDelta);
    }
    *ZeroCopyDelta = zero_copy_delta;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareLeafEntries(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN AllowAllocationlessDma,
    uint64_t PagingDmaTwinAddress,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut,
    LONG *ZeroCopyDelta,
    LONG *LocalDirectDelta,
    LONG *LocalUnexpectedDelta,
    LONG *LocalMixedDelta)
{
    uint32_t output_index;
    LONG zero_copy_delta = 0;

    if (TransactionOut == NULL || ZeroCopyDelta == NULL ||
        LocalDirectDelta == NULL || LocalUnexpectedDelta == NULL ||
        LocalMixedDelta == NULL)
        return STATUS_INVALID_PARAMETER;
    *TransactionOut = NULL;
    *ZeroCopyDelta = 0;
    *LocalDirectDelta = 0;
    *LocalUnexpectedDelta = 0;
    *LocalMixedDelta = 0;

    for (output_index = 0; output_index < OutputCount; output_index++) {
        struct agxw_dxgk_pte *group =
            &Adapter->PagingLeafSourceGroups[
                output_index * AGXW_PTE_GROUP_COALESCE_4K];
        BOOLEAN allocationless_dma;
        uint32_t group_index;

        /* Preserve original segment/PFN identity until the complete
         * allocationless DMA group has been proven against the MAP ledger. */
        for (group_index = 0;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            uint32_t source_index =
                Repeat ? 0u
                       : output_index * AGXW_PTE_GROUP_COALESCE_4K +
                             group_index;

            if (!AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[source_index],
                    &group[group_index])) {
                return STATUS_DATA_ERROR;
            }
        }
        allocationless_dma = PagingDmaTwinAddress != 0u;
        if (PagingDmaTwinAddress != 0u) {
            uint64_t twin =
                PagingDmaTwinAddress +
                (uint64_t)output_index * AGXW_PAGE_SIZE;

            for (group_index = 0;
                 group_index < AGXW_PTE_GROUP_COALESCE_4K;
                 group_index++) {
                group[group_index].page_address =
                    twin + (uint64_t)group_index * PAGE_SIZE;
                group[group_index].segment = 0u;
            }
        } else {
            allocationless_dma =
                AllowAllocationlessDma &&
                AgxwAllocationlessDmaRunMappedLocked(
                    Adapter, group, AGXW_PTE_GROUP_COALESCE_4K,
                    (SIZE_T)AGXW_WDDM_PAGE_SIZE);
        }
        for (group_index = 0;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, &group[group_index],
                    (SIZE_T)AGXW_WDDM_PAGE_SIZE,
                    Update->hProcess)) {
                return STATUS_CONFLICTING_ADDRESSES;
            }
            if (group[group_index].valid) {
                /* DXGK_PTE.CacheCoherent selects the GPU-side UAT memory
                 * attribute; WDDM does not promise it equals the allocation's
                 * CPU caching flag. The portable encoder validates both legal
                 * UAT policies, so only missing allocation ownership is an
                 * error here. */
                if (!HasPlan && !allocationless_dma) {
                    return STATUS_INVALID_HANDLE;
                }
            }
        }
        if (!HasPlan) {
            /* Handleless paging leaves have no allocation-owned native
             * backing.  Keep them fail-closed unless the GDI twin or live
             * aperture proof above made the four source pages representable
             * as one attribute-identical AGX leaf. */
            if (group[0].valid && allocationless_dma)
                zero_copy_delta++;
            if (agxw_pte_group_coalesce(
                    group, AGXW_PTE_GROUP_COALESCE_4K,
                    DriverProtection,
                    &Staged[output_index]) != 0) {
                return STATUS_DATATYPE_MISALIGNMENT;
            }
        }
    }
    if (HasPlan) {
        NTSTATUS status = AgxwPrepareAllocationLeafTransactionLocked(
            Adapter, Update->hAllocation,
            Update->AllocationOffsetInBytes,
            Adapter->PagingLeafSourceGroups, OutputCount,
            DriverProtection, Staged, TransactionOut);

        if (!NT_SUCCESS(status))
            return status;
        zero_copy_delta = (LONG)
            AgxwAllocationLeafTransactionDirectValidCount(*TransactionOut);
        AgxwGetLocalLeafDisposition(
            Adapter, *TransactionOut, Adapter->PagingLeafSourceGroups,
            OutputCount, LocalDirectDelta, LocalUnexpectedDelta,
            LocalMixedDelta);
    }
    *ZeroCopyDelta = zero_copy_delta;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareTableEntries(
    PAGXW_ADAPTER Adapter,
    PAGXW_PAGE_TABLE_TRANSACTION TableTransaction,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN Repeat,
    uint64_t *Staged,
    uint32_t OutputCount)
{
    uint32_t output_index;

    for (output_index = 0; output_index < OutputCount; output_index++) {
        struct agxw_dxgk_pte pte;
        PAGXW_PAGE_TABLE_SHADOW child_shadow = NULL;
        uint32_t source_index = Repeat ? 0u : output_index;
        NTSTATUS status;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[source_index], &pte)) {
            (VOID)InterlockedExchange(
                &Adapter->PagingFailureDetail, 181);
            return STATUS_INVALID_PARAMETER;
        }

        /* Windows can publish a parent PTE before the child's first UPDATE or
         * MAP callback. Segment 0 then contains only the child's canonical
         * first 4 KiB PFN, which is often not 16 KiB aligned and says nothing
         * about the other three PFNs. Materialize/reuse the process-owned AGX
         * twin before encoding the parent pointer. Later child callbacks bind
         * their CPU/MDL identity to this exact provisional shadow. */
        if (pte.valid && pte.segment == 0u) {
            if (pte.zero) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 182);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.large_page) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 183);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.physical_adapter_index != 0u) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 184);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.page_table_page_size > 1u ||
                (Update->PageTableLevel != 1u &&
                 pte.page_table_page_size != 0u)) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 185);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.page_address == 0u ||
                (pte.page_address & (PAGE_SIZE - 1u)) != 0u) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 186);
                return STATUS_INVALID_PARAMETER;
            }
            status = AgxwPageTableTransactionPrepareShadowLocked(
                TableTransaction, pte.page_address, NULL,
                Update->hProcess, &child_shadow);
            if (!NT_SUCCESS(status)) {
                LONG detail = InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0);

                if (detail < 191) {
                    (VOID)InterlockedExchange(
                        &Adapter->PagingFailureDetail, 188);
                }
                return status;
            }
            if (child_shadow == NULL ||
                child_shadow->HardwarePhysicalAddress.QuadPart <= 0) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 189);
                return STATUS_INVALID_DEVICE_STATE;
            }
            pte.page_address =
                (uint64_t)child_shadow->HardwarePhysicalAddress.QuadPart;
            pte.segment = 0u;
        } else if (!AgxwNormalizeDxgkPteLocked(
                       Adapter, &pte, (SIZE_T)AGXW_PAGE_SIZE,
                       Update->hProcess)) {
            return STATUS_CONFLICTING_ADDRESSES;
        }

        /* DriverProtection is the UMD's leaf-mapping metadata and VidMm
         * propagates it while constructing the intermediate tables for that
         * VA.  AGX non-leaf descriptors carry no leaf permissions or object
         * semantics, so validate the bits once at the request boundary and
         * deliberately encode the parent pointer with zero protection. */
        if (agxw_table_pte_from_dxgk(
                &pte, Update->PageTableLevel, 0u,
                &Staged[output_index]) != 0) {
            (VOID)InterlockedExchange(
                &Adapter->PagingFailureDetail, 190);
            return STATUS_INVALID_PARAMETER;
        }
    }
    return STATUS_SUCCESS;
}

enum agxw_paging_update_detail {
    AGXW_UPDATE_DETAIL_NONE = 0,
    AGXW_UPDATE_DETAIL_HEADER = 1,
    AGXW_UPDATE_DETAIL_PROCESS = 2,
    AGXW_UPDATE_DETAIL_FLAGS = 3,
    AGXW_UPDATE_DETAIL_64K_LEVEL = 4,
    AGXW_UPDATE_DETAIL_PROTECTION = 5,
    AGXW_UPDATE_DETAIL_PARTIAL_CLEAR = 6,
    AGXW_UPDATE_DETAIL_INITIAL_PTE = 7,
    AGXW_UPDATE_DETAIL_SPAN = 8,
    AGXW_UPDATE_DETAIL_VA = 9,
    AGXW_UPDATE_DETAIL_ALLOCATION = 10,
    AGXW_UPDATE_DETAIL_ALLOCATION_RANGE = 11,
    AGXW_UPDATE_DETAIL_SHADOW = 12,
    AGXW_UPDATE_DETAIL_STAGING = 13,
    AGXW_UPDATE_DETAIL_CHILD_SHADOW = 14,
    AGXW_UPDATE_DETAIL_INITIAL_ENCODE = 15,
    AGXW_UPDATE_DETAIL_LEAF_64K = 16,
    AGXW_UPDATE_DETAIL_LEAF_4K = 17,
    AGXW_UPDATE_DETAIL_TABLE = 18
};

/* Virtual paging context-resolution refusals. The low nibble carries the
 * agxw_set_root_system_context_class of the SystemContext that issued the
 * operation (0 unknown, 1 companion, 2 adapter-global), so a crash record names
 * the context shape instead of only the fact that resolution failed.
 *
 * These stay below 161 on purpose. AgxwUpdatePageTable preserves an already
 * recorded detail when it reads >= 161/181/191, so a stale virtual-paging code
 * in that range would silently suppress a later page-table refusal detail. */
#define AGXW_PAGING_DETAIL_VIRTUAL_FILL_NO_PROCESS 100
#define AGXW_PAGING_DETAIL_VIRTUAL_TRANSFER_NO_DEVICE 120

static NTSTATUS AgxwUpdateRefuse(
    PAGXW_ADAPTER Adapter, enum agxw_paging_update_detail Detail,
    NTSTATUS Status)
{
    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, (LONG)Detail);
    return Status;
}

static VOID AgxwCaptureUpdate(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{
    struct agxw_allocation_plan plan;
    struct agxw_dxgk_pte pte;
    uint64_t first_va = 0u;
    uint64_t allocation_offset = 0u;
    uint64_t allocation_size = 0u;
    uint64_t driver_protection = 0u;
    uint64_t first_pte_flags = 0u;
    uint64_t pte_address = 0u;
    UINT flags = 0u;

    /* The first rejected UPDATE_PAGE_TABLE is the actionable one.  VidMm can
     * issue more recovery paging after the public boundary returns BUSY; do
     * not let a later valid callback erase the exact failing shape/detail. */
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0) {
        return;
    }
    /* Roughly forty-five interlocked full-barrier stores follow, on every
     * UPDATE_PAGE_TABLE, and they are pure telemetry: the capture exists to
     * describe a REJECTED update, and a rejection latches PagingPoisoned above.
     * The driver's own contract is explicit that "level 0 means no telemetry
     * whatsoever, down to the individual InterlockedIncrement"; this site
     * predates that rule. Under a MakeResident burst it is thousands of
     * uncontended-but-serializing RMWs per second inside DeviceLock. */
    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;

    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, AGXW_UPDATE_DETAIL_NONE);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateLevel, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateStartIndex, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateEntryCount, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationPresent, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateMode, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePtePageSize, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteValid, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteSegment, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteNoExecute, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteReadOnly, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstPteZero, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteLargePage, 0);
    if (Update != NULL) {
        flags = AgxwUpdateFlagsValue(&Update->Flags);
        first_va = (uint64_t)Update->FirstPteVirtualAddress;
        allocation_offset = (uint64_t)Update->AllocationOffsetInBytes;
        driver_protection = Update->DriverProtection;
        if (Update->hAllocation != NULL &&
            AgxwGetAllocationPagingPlan(
                Adapter, Update->hAllocation, &plan)) {
            allocation_size = plan.allocation_size;
        }
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateLevel, (LONG)Update->PageTableLevel);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateStartIndex, (LONG)Update->StartIndex);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateEntryCount,
            (LONG)Update->NumPageTableEntries);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateAllocationPresent,
            Update->hAllocation != NULL ? 1 : 0);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateMode, (LONG)Update->UpdateMode);

        RtlZeroMemory(&pte, sizeof(pte));
        if (Update->pPageTableEntries != NULL) {
            first_pte_flags = Update->pPageTableEntries[0].Flags;
        }
        if (Update->pPageTableEntries != NULL &&
            AgxwDxgkPteConvert(&Update->pPageTableEntries[0], &pte)) {
            pte_address = pte.page_address;
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePtePageSize,
                (LONG)pte.page_table_page_size);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePteValid, (LONG)pte.valid);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePteSegment, (LONG)pte.segment);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteNoExecute,
                (LONG)pte.no_execute);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteReadOnly,
                (LONG)pte.read_only);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteZero, (LONG)pte.zero);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteLargePage,
                (LONG)pte.large_page);
        }
    }
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFlags, (LONG)flags);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstVaLow, (LONG)(uint32_t)first_va);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstVaHigh, (LONG)(uint32_t)(first_va >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationOffsetLow,
        (LONG)(uint32_t)allocation_offset);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationOffsetHigh,
        (LONG)(uint32_t)(allocation_offset >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdatePteAddressLow, (LONG)(uint32_t)pte_address);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdatePteAddressHigh,
        (LONG)(uint32_t)(pte_address >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateDriverProtectionLow,
        (LONG)(uint32_t)driver_protection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateDriverProtectionHigh,
        (LONG)(uint32_t)(driver_protection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionLow,
        (LONG)(uint32_t)driver_protection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionHigh,
        (LONG)(uint32_t)(driver_protection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateProtectionCanonicalizationReason,
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteFlagsLow,
        (LONG)(uint32_t)first_pte_flags);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteFlagsHigh,
        (LONG)(uint32_t)(first_pte_flags >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationSizeLow,
        (LONG)(uint32_t)allocation_size);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationSizeHigh,
        (LONG)(uint32_t)(allocation_size >> 32));
}

/* DeviceLock is held by BuildPagingBuffer. A non-fixed zero USC decision must
 * be based on a complete same-process inventory: any live/transitional slot
 * that cannot be traced through its VM to a valid KMD device makes the proof
 * incomplete and therefore preserves the raw USC bit. */
static VOID AgxwInspectProcessUscWindowsLocked(
    PAGXW_ADAPTER Adapter,
    HANDLE ProcessHandle,
    uint64_t UpdateBase,
    uint64_t UpdateSize,
    uint32_t *LiveWindowCount,
    BOOLEAN *InventoryComplete,
    BOOLEAN *OverlapsWindow)
{
    uint64_t update_end;
    uint32_t index;

    if (LiveWindowCount == NULL || InventoryComplete == NULL ||
        OverlapsWindow == NULL) {
        return;
    }
    *LiveWindowCount = 0u;
    *InventoryComplete = FALSE;
    *OverlapsWindow = FALSE;
    if (Adapter == NULL || ProcessHandle == NULL || UpdateSize == 0u ||
        (UpdateBase & AGXW_PAGE_MASK) != 0u ||
        (UpdateSize & AGXW_PAGE_MASK) != 0u ||
        UpdateBase > UINT64_MAX - UpdateSize) {
        return;
    }
    update_end = UpdateBase + UpdateSize;
    *InventoryComplete = TRUE;

    for (index = 0u; index < AGXW_MAX_CONTEXTS; index++) {
        const struct agxw_context_slot *slot =
            &Adapter->ContextTable.slots[index];
        PAGXW_DEVICE device;
        uint32_t vm_id;
        uint64_t usc_base;
        uint64_t usc_end;

        if (slot->state == AGXW_CONTEXT_SLOT_FREE)
            continue;
        if (slot->state != AGXW_CONTEXT_SLOT_LIVE) {
            *InventoryComplete = FALSE;
            continue;
        }
        if ((slot->description.private_flags &
             AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u) {
            /* The VA-interlock context is deliberately queue-less: it is the
             * first same-process owner available while VidMm establishes the
             * user root and therefore is valid only in this exact shape. */
            if (slot->description.private_flags !=
                    AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK ||
                slot->backend_materialized != 0u ||
                slot->backend_cookie != 0u) {
                *InventoryComplete = FALSE;
                continue;
            }
        } else if (slot->backend_materialized == 0u ||
                   slot->backend_cookie == 0u) {
            *InventoryComplete = FALSE;
            continue;
        }

        vm_id = slot->description.vm_id;
        if (vm_id == 0u || vm_id >= AGXW_VM_CONTEXT_COUNT) {
            *InventoryComplete = FALSE;
            continue;
        }
        device = Adapter->UserDevices[vm_id];
        if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
            device->Adapter != Adapter || device->VmId != vm_id ||
            device->KmdProcess == NULL) {
            *InventoryComplete = FALSE;
            continue;
        }
        if (device->KmdProcess != ProcessHandle)
            continue;

        (*LiveWindowCount)++;
        usc_base = slot->description.usc_exec_base;
        if ((usc_base & AGXW_PAGE_MASK) != 0u ||
            !agxw_va_range_is_user(
                usc_base, AGXW_USC_EXEC_WINDOW_SIZE)) {
            *InventoryComplete = FALSE;
            continue;
        }
        usc_end = usc_base + AGXW_USC_EXEC_WINDOW_SIZE;
        if (UpdateBase < usc_end && usc_base < update_end)
            *OverlapsWindow = TRUE;
    }
}

static VOID AgxwCaptureEffectiveUpdateProtection(
    PAGXW_ADAPTER Adapter,
    uint64_t EffectiveDriverProtection,
    uint32_t CanonicalizationReason)
{
    /* Preserve the first poisoned callback exactly like AgxwCaptureUpdate. */
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0) {
        return;
    }
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionLow,
        (LONG)(uint32_t)EffectiveDriverProtection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionHigh,
        (LONG)(uint32_t)(EffectiveDriverProtection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateProtectionCanonicalizationReason,
        (LONG)CanonicalizationReason);
    if (CanonicalizationReason !=
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE) {
        (VOID)InterlockedIncrement(
            &Adapter->PagingUpdateProtectionCanonicalizationCount);
    }
}

/* DeviceLock is held. Resolve the exact process object and decide whether
 * this UPDATE publishes, replays, or merely prepares a replacement root
 * before any table transaction becomes live.  A publish candidate remains
 * stable until commit because process destruction takes the same lock. */
static BOOLEAN AgxwPageTableRootPreflightLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    uint64_t RootPhysicalAddress, UINT RootEntries,
    BOOLEAN InitialUpdate,
    PAGXW_PROCESS *PublishProcess)
{
    PAGXW_PROCESS process;
    UINT expected_entries = agxw_page_table_entry_count(2u);
    int action;

    if (PublishProcess == NULL)
        return FALSE;
    *PublishProcess = NULL;

    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == ProcessHandle)
            break;
    }
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter || process->NumPasid != 1u)
        return FALSE;

    action = agxw_page_table_root_update_action(
        process->RootPhysicalAddress, process->RootEntries,
        RootPhysicalAddress, RootEntries, expected_entries,
        InitialUpdate ? 1u : 0u);
    if (action == AGXW_ROOT_UPDATE_REFUSE)
        return FALSE;
    if (action == AGXW_ROOT_UPDATE_PUBLISH)
        *PublishProcess = process;
    return TRUE;
}

/* Preflight already retained this exact object under DeviceLock. Publish is
 * assignment-only and therefore cannot strand a committed table update. */
static VOID AgxwPageTableRootCommitLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PROCESS Process,
    uint64_t RootPhysicalAddress, UINT RootEntries)
{
    uint32_t matching_vms = 0u;
    uint32_t index;

    (VOID)InterlockedExchange(
        &Adapter->RootPublishNewRootLow,
        (LONG)(uint32_t)RootPhysicalAddress);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishNewRootHigh,
        (LONG)(uint32_t)(RootPhysicalAddress >> 32));
    (VOID)InterlockedExchange(
        &Adapter->RootPublishOldRootLow,
        (LONG)(uint32_t)Process->RootPhysicalAddress);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishOldRootHigh,
        (LONG)(uint32_t)(Process->RootPhysicalAddress >> 32));
    (VOID)InterlockedExchange(
        &Adapter->RootPublishDeviceReferences,
        (LONG)Process->DeviceReferences);
    for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
        const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];

        if (slot->state != AGXW_VM_SLOT_FREE &&
            slot->description.process_cookie ==
                (uint64_t)(ULONG_PTR)Process)
            matching_vms++;
    }
    (VOID)InterlockedExchange(
        &Adapter->RootPublishMatchingVmCount, (LONG)matching_vms);
    Process->RootPhysicalAddress = RootPhysicalAddress;
    Process->RootEntries = RootEntries;
    (VOID)InterlockedExchange(&Adapter->RootPublishFailureReason, 0);
}

static NTSTATUS AgxwUpdatePageTable(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{
    struct agxw_allocation_plan plan;
    struct agxw_dxgk_pte initial_table_pte;
    struct agxw_dxgk_pte repeated_pte;
    struct agxw_dxgk_pte repeated_group[AGXW_PTE_GROUP_COALESCE_4K];
    PAGXW_ALLOCATION_LEAF_TRANSACTION leaf_transaction = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    PAGXW_PAGE_TABLE_SHADOW table_shadow;
    PAGXW_PROCESS root_process = NULL;
    volatile LONG64 *canonical_destination;
    volatile LONG64 *hardware_destination;
    uint64_t *staged = Adapter->PagingStaging;
    uint32_t destination_index;
    uint32_t group_size;
    uint32_t output_count;
    UINT flags;
    uint64_t logical_page_size = AGXW_WDDM_PAGE_SIZE;
    uint64_t effective_driver_protection = 0u;
    BOOLEAN has_plan = FALSE;
    BOOLEAN allow_allocationless_dma = FALSE;
    BOOLEAN use_paging_dma_twin = FALSE;
    uint64_t paging_dma_twin_address = 0u;
    BOOLEAN partial_initial_clear = FALSE;
    BOOLEAN initial_table_leaf = FALSE;
    BOOLEAN entries_prepared = FALSE;
    BOOLEAN repeat;
    BOOLEAN use64k;
    NTSTATUS status;
    LONG zero_copy_64k_delta = 0;
    LONG zero_copy_4k_delta = 0;
    LONG local_direct_delta = 0;
    LONG local_unexpected_delta = 0;
    LONG local_mixed_delta = 0;
    uint32_t protection_reason =
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE;
    uint32_t index;

    AgxwCaptureUpdate(Adapter, Update);

    if (Update == NULL || Update->PageTableAddress.CpuVirtual == NULL ||
        Update->pPageTableEntries == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) &
         (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        Update->Reserved0 != 0u || Update->pPageTableEntries64KB != NULL) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_HEADER, STATUS_INVALID_PARAMETER);
    }
    if (Update->hProcess != NULL &&
        !AgxwProcessHandleValid(Adapter, Update->hProcess)) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_PROCESS, STATUS_INVALID_HANDLE);
    }

    flags = AgxwUpdateFlagsValue(&Update->Flags);
    /* Repeat, InitialUpdate, NotifyEviction and Use64KBPages are the complete
     * WDDM 2.0 flag set. DualPteSupported=0 means the 64 KiB entries remain in
     * pPageTableEntries; pPageTableEntries64KB stays NULL. */
    if ((flags & ~0xfu) != 0u) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_FLAGS, STATUS_NOT_SUPPORTED);
    }
    repeat = (flags & 0x1u) != 0u ? TRUE : FALSE;
    use64k = (flags & 0x8u) != 0u ? TRUE : FALSE;
    /* The privileged DMA-pool allocation is created by VidMm, not by the
     * miniport, so its first GPU mapping has no hAllocation. Keep this
     * exception initial/non-repeated and require leaf preparation to prove
     * every source page against one live allocationless aperture MAP. */
    allow_allocationless_dma =
        Update->hAllocation == NULL && !repeat &&
        (flags == 0x2u || flags == 0xau) &&
        Update->AllocationOffsetInBytes == 0u;
    use_paging_dma_twin = AgxwPagingDmaTwinUpdateValidLocked(
        Adapter, Update, flags, repeat, &paging_dma_twin_address);
    if (use64k) {
        if (Update->PageTableLevel != 0u) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_64K_LEVEL,
                STATUS_INVALID_PARAMETER);
        }
        logical_page_size = AGXW_WDDM_LARGE_PAGE_SIZE;
    }
    group_size = Update->PageTableLevel == 0u
                     ? AGXW_PTE_GROUP_COALESCE_4K
                     : AGXW_PTE_GROUP_NATIVE_16K;
    if ((Update->DriverProtection & ~(uint64_t)AGXW_VAPROT_ALL) != 0u) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_PROTECTION,
            STATUS_INVALID_PARAMETER);
    }

    /* VidMm's paging-process initialization on Windows 11 clears logical leaf
     * indices 1..8191 with one repeated zero PTE. The AGX leaf has 2048
     * physical 16 KiB entries, so this first-time invalid clear must round out
     * to groups 0..2047. Never grant that rounding to a valid PTE or a live
     * update: doing so could unmap or replace neighbouring 4 KiB state. */
    if (!use64k && Update->PageTableLevel == 0u &&
        group_size == AGXW_PTE_GROUP_COALESCE_4K && repeat &&
        (flags & 0x2u) != 0u &&
        ((Update->StartIndex % group_size) != 0u ||
         (Update->NumPageTableEntries % group_size) != 0u)) {
        uint32_t group_index;
        uint64_t encoded = UINT64_MAX;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[0], &repeated_pte) ||
            repeated_pte.valid) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_PARTIAL_CLEAR,
                STATUS_INVALID_PARAMETER);
        }
        for (group_index = 0u;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            repeated_group[group_index] = repeated_pte;
        }
        if (agxw_pte_group_coalesce(
                repeated_group, AGXW_PTE_GROUP_COALESCE_4K,
                Update->DriverProtection, &encoded) != 0 || encoded != 0u) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_PARTIAL_CLEAR,
                STATUS_INVALID_PARAMETER);
        }
        partial_initial_clear = TRUE;
    }

    /* The next paging-process callback maps one VidMm-owned page-table
     * allocation through a logical leaf PTE. It has no KMD allocation handle,
     * and its wire PA is only the canonical first 4 KiB PFN. Admit only the
     * exact captured InitialUpdate shape; the existing hardware-table shadow
     * lookup below must prove and substitute its contiguous 16 KiB AGX twin. */
    RtlZeroMemory(&initial_table_pte, sizeof(initial_table_pte));
    if (!use64k && Update->PageTableLevel == 0u &&
        Update->hAllocation == NULL &&
        Update->NumPageTableEntries == 1u && flags == 0x2u) {
        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[0], &initial_table_pte)) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                STATUS_INVALID_PARAMETER);
        }
        if (agxw_initial_table_leaf_span(
                Update->PageTableLevel, Update->StartIndex,
                Update->NumPageTableEntries, 1u, repeat ? 1u : 0u, 1u,
                initial_table_pte.valid, &destination_index,
                &output_count) == 0) {
            if (Update->DriverProtection != 0u ||
                initial_table_pte.zero != 0u ||
                initial_table_pte.large_page != 0u ||
                initial_table_pte.segment != 0u ||
                initial_table_pte.physical_adapter_index != 0u ||
                initial_table_pte.page_table_page_size != 0u) {
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                    STATUS_INVALID_PARAMETER);
            }
            initial_table_leaf = TRUE;
        }
    }
    if (!initial_table_leaf) {
        int span_status = use64k
                              ? agxw_update_page_table_span_64k(
                                    Update->StartIndex,
                                    Update->NumPageTableEntries,
                                    &destination_index, &output_count)
                              : agxw_update_page_table_span(
                                    Update->PageTableLevel,
                                    Update->StartIndex,
                                    Update->NumPageTableEntries, group_size,
                                    partial_initial_clear ? 1u : 0u,
                                    &destination_index, &output_count);
        if (span_status != 0) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_SPAN,
                STATUS_INVALID_PARAMETER);
        }
    }

    if (Update->PageTableLevel == 0u) {
        if (agxw_leaf_update_va_validate(
                Update->FirstPteVirtualAddress,
                Update->NumPageTableEntries,
                logical_page_size,
                partial_initial_clear ? 1u : 0u) != 0) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_VA,
                STATUS_INVALID_PARAMETER);
        }
    }

    RtlZeroMemory(&plan, sizeof(plan));
    if (Update->hAllocation != NULL) {
        has_plan = AgxwGetAllocationPagingPlan(
            Adapter, Update->hAllocation, &plan);
        if (!has_plan) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_ALLOCATION,
                STATUS_INVALID_HANDLE);
        }
    }
    status = AgxwValidateAllocationRange(
        Update, &plan, has_plan, logical_page_size);
    if (!NT_SUCCESS(status)) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_ALLOCATION_RANGE, status);
    }

    effective_driver_protection = Update->DriverProtection;
    if (has_plan && Update->PageTableLevel == 0u) {
        uint64_t update_size =
            (uint64_t)Update->NumPageTableEntries * logical_page_size;
        uint32_t live_window_count;
        BOOLEAN inventory_complete;
        BOOLEAN overlaps_window;

        AgxwInspectProcessUscWindowsLocked(
            Adapter, Update->hProcess,
            (uint64_t)Update->FirstPteVirtualAddress, update_size,
            &live_window_count, &inventory_complete, &overlaps_window);
        effective_driver_protection =
            agxw_update_protection_canonicalize(
                Update->DriverProtection,
                (uint64_t)Update->FirstPteVirtualAddress, update_size,
                live_window_count, inventory_complete ? 1u : 0u,
                overlaps_window ? 1u : 0u, &protection_reason);
        AgxwCaptureEffectiveUpdateProtection(
            Adapter, effective_driver_protection, protection_reason);
    }

    if (output_count > AGXW_PAGING_MAX_STAGED_ENTRIES) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING,
            STATUS_INVALID_PARAMETER);
    }

    /* Prepare the complete leaf transaction before publishing even the page-
     * table twin that will receive it.  This makes late semantic/resource
     * failures incapable of leaving a shadow table or an allocation prefix
     * behind.  The transaction remains private until the final no-fail
     * commit below. */
    if (!initial_table_leaf && Update->PageTableLevel == 0u) {
        if (use64k) {
            status = AgxwPrepareLeafEntries64K(
                Adapter, Update, has_plan, allow_allocationless_dma,
                repeat, effective_driver_protection, staged, output_count,
                &leaf_transaction,
                &zero_copy_64k_delta, &local_direct_delta,
                &local_unexpected_delta, &local_mixed_delta);
        } else {
            status = AgxwPrepareLeafEntries(
                Adapter, Update, has_plan, allow_allocationless_dma,
                use_paging_dma_twin ? paging_dma_twin_address : 0u,
                repeat, effective_driver_protection,
                staged, output_count,
                &leaf_transaction, &zero_copy_4k_delta,
                &local_direct_delta, &local_unexpected_delta,
                &local_mixed_delta);
        }
        if (!NT_SUCCESS(status)) {
            enum agxw_paging_update_detail detail =
                use64k ? AGXW_UPDATE_DETAIL_LEAF_64K
                       : AGXW_UPDATE_DETAIL_LEAF_4K;

            if (!use64k && InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0) >= 161) {
                return status;
            }
            return AgxwUpdateRefuse(Adapter, detail, status);
        }
        entries_prepared = TRUE;
    }
    status = AgxwPageTableTransactionBeginLocked(
        Adapter, &table_transaction);
    if (!NT_SUCCESS(status)) {
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SHADOW, status);
    }
    status = AgxwPageTableTransactionPrepareCpuShadowLocked(
        table_transaction, Update->PageTableAddress.CpuVirtual,
        Update->hProcess, &table_shadow);
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        if (InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 191) {
            return status;
        }
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SHADOW, status);
    }

    if (initial_table_leaf) {
        PAGXW_PAGE_TABLE_SHADOW child_shadow = NULL;

        if (output_count != 1u) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_CHILD_SHADOW,
                STATUS_INVALID_PARAMETER);
        }
        status = AgxwPageTableTransactionPrepareShadowLocked(
            table_transaction, initial_table_pte.page_address, NULL,
            Update->hProcess, &child_shadow);
        if (!NT_SUCCESS(status) || child_shadow == NULL) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            if (InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0) >= 191) {
                return NT_SUCCESS(status)
                           ? STATUS_INVALID_DEVICE_STATE
                           : status;
            }
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_CHILD_SHADOW,
                NT_SUCCESS(status) ? STATUS_INVALID_DEVICE_STATE : status);
        }
        initial_table_pte.page_address =
            (uint64_t)child_shadow->HardwarePhysicalAddress.QuadPart;
        initial_table_pte.segment = 0u;
        if (agxw_pte_group_coalesce(
                &initial_table_pte, AGXW_PTE_GROUP_NATIVE_16K,
                Update->DriverProtection, &staged[0]) != 0 ||
            staged[0] == 0u) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_INITIAL_ENCODE,
                STATUS_INVALID_PARAMETER);
        }
        status = STATUS_SUCCESS;
    } else if (entries_prepared) {
        status = STATUS_SUCCESS;
    } else {
        status = AgxwPrepareTableEntries(
            Adapter, table_transaction, Update, repeat, staged,
            output_count);
    }
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        enum agxw_paging_update_detail detail =
            use64k ? AGXW_UPDATE_DETAIL_LEAF_64K
                   : (Update->PageTableLevel == 0u
                          ? AGXW_UPDATE_DETAIL_LEAF_4K
                          : AGXW_UPDATE_DETAIL_TABLE);
        if (detail == AGXW_UPDATE_DETAIL_TABLE &&
            InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 181) {
            return status;
        }
        if (detail == AGXW_UPDATE_DETAIL_LEAF_4K &&
            InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 161) {
            return status;
        }
        return AgxwUpdateRefuse(Adapter, detail, status);
    }

    if (Update->PageTableLevel == 2u && Update->hProcess != NULL) {
        if (!AgxwPageTableRootPreflightLocked(
                Adapter, Update->hProcess,
                (uint64_t)table_shadow->HardwarePhysicalAddress.QuadPart,
                agxw_page_table_entry_count(2u),
                (flags & 0x2u) != 0u ? TRUE : FALSE,
                &root_process)) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return STATUS_INVALID_DEVICE_STATE;
        }
    }

    canonical_destination =
        (volatile LONG64 *)Update->PageTableAddress.CpuVirtual +
        destination_index;
    hardware_destination =
        (volatile LONG64 *)table_shadow->HardwareCpuAddress +
        destination_index;

    /* All validation, allocation, source gathering, alias creation, table-
     * shadow resolution, and PTE encoding has completed.  Commit cannot fail:
     * dirty old bytes copy through mappings proven during preflight, embedded
     * lookup entries publish under DeviceLock, then the exact staged PTE image
     * becomes canonical and hardware-visible. */
    AgxwCommitAllocationLeafTransactionLocked(leaf_transaction);
    leaf_transaction = NULL;
    AgxwPageTableTransactionCommitLocked(table_transaction);
    table_transaction = NULL;
    if (zero_copy_64k_delta != 0)
        (VOID)InterlockedExchangeAdd(
            &Adapter->ZcLeaf64KValidCount, zero_copy_64k_delta);
    if (zero_copy_4k_delta != 0)
        (VOID)InterlockedExchangeAdd(
            &Adapter->ZcLeaf4KValidCount, zero_copy_4k_delta);
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (local_direct_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentNativeLeafPages,
                (LONG64)local_direct_delta);
        if (local_unexpected_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentUnexpectedShadowPages,
                (LONG64)local_unexpected_delta);
        if (local_mixed_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentMixedNativePages,
                (LONG64)local_mixed_delta);
    }

    /* All fallible work is complete. VidMm's allocation is the persisted
     * canonical copy; AGX walks the physically contiguous hardware twin.
     * Mirroring the exact hardware-format bytes makes eviction/remap lossless.
     *
     * PageTableAddress.CpuVirtual is an OS-provided paging alias whose ARM64
     * memory type is not guaranteed to support exclusive accesses. The first
     * live initial update proved that InterlockedExchange64 emits LDAXR/STLXR
     * and traps with STATUS_ILLEGAL_INSTRUCTION on this alias. DeviceLock is
     * the sole paging writer, each destination is naturally 64-bit aligned,
     * and FlushTlb is the visibility boundary, so ordinary volatile 64-bit
     * stores are the required contract here. Publish canonical first, then
     * the live hardware table. */
    for (index = 0; index < output_count; index++) {
        canonical_destination[index] = (LONG64)staged[index];
        hardware_destination[index] = (LONG64)staged[index];
    }
    KeMemoryBarrier();
    if (Update->PageTableLevel == 0u && Update->hProcess != NULL &&
        output_count != 0u) {
        uint64_t first_binding_va =
            (uint64_t)Update->FirstPteVirtualAddress &
            ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);

        /* The hardware-format image is now committed and DeviceLock still
         * excludes remap/destroy. Publish the exact cache provenance for
         * direct leaves; shadow and invalid leaves remove any older binding. */
        AgxwDirectBindingApplyPageTableUpdateLocked(
            Adapter, Update->hProcess, Update->hAllocation,
            first_binding_va, staged, output_count);
    }
    if (root_process != NULL)
        AgxwPageTableRootCommitLocked(
            Adapter, root_process,
            (uint64_t)table_shadow->HardwarePhysicalAddress.QuadPart,
            agxw_page_table_entry_count(2u));
    /* VidMm owns the process hierarchy and can replace a hardware-table twin
     * while servicing any level of the logical update. That can orphan a
     * descriptor below which the queue mapper installed KMD-only scratch
     * leaves even though the allocation record and root PA are unchanged.
     * Mark every configured generation for this process; the next submit or
     * teardown reconciles the exact owned mappings before using them. */
    if (Update->hProcess != NULL) {
        uint64_t mutation_va = 0u;
        uint64_t mutation_length = 0u;

        /* A leaf callback gives the exact AGX-native span that changed.
         * Upper-level replacement can affect an unknown subtree and therefore
         * passes an unprovable span, forcing conservative invalidation. */
        if (Update->PageTableLevel == 0u && output_count != 0u) {
            mutation_va =
                (uint64_t)Update->FirstPteVirtualAddress &
                ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);
            mutation_length =
                (uint64_t)output_count * NTASI_AGX_UAT_PAGE_SIZE;
        }
        AgxwNoteUserUatProcessPageTableMutationLocked(
            Adapter, Update->hProcess, mutation_va, mutation_length);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwFlushTlb(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_FLUSHTLB *Flush)
{
    uint32_t index;
    uint32_t observed_live = 0u;
    uint32_t invalidated = 0u;
    uint64_t targets = 0u;
    uint64_t root_physical = 0u;
    BOOLEAN conservative_all = FALSE;

    if (Flush == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Adapter->UserUat.live_count == 0u) {
        BOOLEAN tables_empty =
            Adapter->VmTable.live_count == 0u ? TRUE : FALSE;

        for (index = 0u;
             tables_empty && index < AGXW_VM_MAX_USER_CONTEXTS;
             index++) {
            if (Adapter->VmTable.slots[index].state !=
                    AGXW_VM_SLOT_FREE ||
                Adapter->UserUat.contexts[index].state !=
                    AGXW_UAT_CONTEXT_FREE) {
                tables_empty = FALSE;
            }
        }
        /* Paging-process tables are initialized before a user ASID exists.
         * There is no hardware translation to invalidate yet, and returning
         * success avoids turning harmless initialization into a paging
         * dependency cycle.  A mismatched zero counter is instead treated as
         * an identity ambiguity and falls through to all-ASID invalidation. */
        if (tables_empty) {
            KeMemoryBarrier();
            return STATUS_SUCCESS;
        }
        conservative_all = TRUE;
    }
    if (Adapter->UserUat.ops.tlbi_asid == NULL ||
        !Adapter->HardwarePrepared) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!Adapter->FirmwareBooted) {
        /* A terminal completion/protocol fault closes every submission
         * producer before it clears FirmwareBooted.  VidMm must still be able
         * to retire CPU page-table updates while dxgkrnl transitions into
         * ResetFromTimeout, but there is no legal GPU consumer to invalidate
         * in that interval.  Treat this FLUSH as the CPU visibility barrier;
         * the later physical stop/reset owns hardware cache destruction. */
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    }

    /* A full-ASID invalidation does not depend on the range or root hint.
     * Treat malformed/stale callback identity as a request to invalidate more,
     * never as a semantic paging failure which dxgmms2 cannot repair. */
    if (!conservative_all &&
        (!AgxwPagingRootAddressValid(&Flush->RootPageTableAddress) ||
        Flush->StartVirtualAddress > Flush->EndVirtualAddress ||
        Flush->StartVirtualAddress > AGXW_VA_LIMIT ||
        Flush->EndVirtualAddress > AGXW_VA_LIMIT ||
        (Flush->StartVirtualAddress &
         (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
        (Flush->EndVirtualAddress &
         (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
        (Flush->hProcess != NULL &&
         !AgxwProcessHandleValid(Adapter, Flush->hProcess)))) {
        conservative_all = TRUE;
    }
    if (!conservative_all &&
        (!AgxwResolveGpuPhysicalAddressLocked(
             Adapter, &Flush->RootPageTableAddress,
             (SIZE_T)AGXW_PAGE_SIZE, Flush->hProcess,
             &root_physical) ||
         root_physical == 0u ||
         (root_physical & (AGXW_PAGE_SIZE - 1u)) != 0u)) {
        conservative_all = TRUE;
    }

    /* CreateDevice can precede CreateContext/SetRootPageTable. Such a VM still
     * owns its temporary driver root and cannot cache translations from
     * VidMm's root, so it is intentionally skipped. This lets MapGpuVA finish
     * without invalidating unrelated ASIDs or introducing a paging cycle. */
    KeMemoryBarrier();
    if (!conservative_all) {
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];
            struct agxw_uat_context context;
            uint32_t vm_id = index + 1u;
            int backend_result;
            int action;

            RtlZeroMemory(&context, sizeof(context));
            backend_result = agxw_uat_backend_context_lookup(
                &Adapter->UserUat, vm_id, &context);
            action = agxw_flush_tlb_slot_action(
                slot->state == AGXW_VM_SLOT_FREE ? 1u : 0u,
                slot->state == AGXW_VM_SLOT_LIVE ? 1u : 0u,
                slot->vm_id, vm_id,
                backend_result == AGXW_UAT_BACKEND_OK ? 1u : 0u,
                Flush->hProcess != NULL ? 1u : 0u,
                slot->description.process_cookie ==
                        (uint64_t)(ULONG_PTR)Flush->hProcess
                    ? 1u
                    : 0u,
                context.root_owned, context.root.physical_address,
                root_physical);
            if (action == AGXW_FLUSH_SLOT_FALLBACK_ALL) {
                conservative_all = TRUE;
                break;
            }
            if (slot->state == AGXW_VM_SLOT_LIVE)
                observed_live++;
            if (action == AGXW_FLUSH_SLOT_TARGET)
                targets |= UINT64_C(1) << index;
        }
        if (observed_live != Adapter->VmTable.live_count ||
            observed_live != Adapter->UserUat.live_count) {
            conservative_all = TRUE;
        }
    }

    if (conservative_all) {
        /* A stale table identity or half-transitioned VM makes filtering less
         * trustworthy, not the invalidation itself.  Invalidating all 63 user
         * ASIDs is bounded, allocation-free, and cannot expose memory. */
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
            invalidated++;
        }
    } else {
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            if ((targets & (UINT64_C(1) << index)) == 0u)
                continue;
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
            invalidated++;
        }
    }
    /* Zero targets is valid: page-table initialization and MapGpuVA commonly
     * happen before a context binds this VidMm root to any hardware ASID. */
    AGXW_UNUSED(invalidated);
    return STATUS_SUCCESS;
}

/* Live SystemContext registry: the robust replacement for the per-buffer
 * address heuristics that preceded it.  DXGKARG_BUILDPAGINGBUFFER.hSystemContext
 * (d3dkmddi.h, base struct, present at every DDI version) is the driver's own
 * PAGXW_CONTEXT for the paging stream whose DMA buffer is being built.  The two
 * streams dxgmms2 drives are distinct contexts on distinct device classes:
 *
 *  - UpdateGpuVirtualAddress companion: a SystemContext admitted on an ORDINARY
 *    user device (SystemContext && !Device->SystemDevice).  Its packet
 *    completion is what advances the caller's monitored fence, so EVERY op must
 *    emit a token -- a byte-free op lets dxgmms2 skip SubmitCommand and strands
 *    the fence at N forever (the Honeykrisp device-open / vkcompute hang).
 *
 *  - Adapter-global paging context: a SystemContext on the SYSTEM paging device
 *    (SystemContext && Device->SystemDevice).  dxgkrnl completes its byte-free
 *    packets inline on the CPU and waits synchronously on that immediate
 *    completion (CreateSynchronizationObject fence-storage residency); forcing
 *    those through the scheduler wedged 0.1.162.  Keep the 0.1.161-proven
 *    aligned-packet-start rule: only a fresh 4-KiB-aligned start tokens.
 *
 * All three routines run under DeviceLock (Create/DestroyContext via
 * AgxwContextLock; BuildPagingBuffer via AgxwPagingLock -- the same push lock),
 * so the set is never observed mid-mutation and a classified pointer is never
 * dereferenced (classification is stored at register time). */
/* DeviceLock must be held. */
_Use_decl_annotations_
UINT AgxwPagingClassifySystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    ULONG index;

    if (Context == NULL) {
        return AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            return Adapter->PagingCtxReg[index].IsCompanion
                       ? AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION
                       : AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
        }
    }
    return AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
}

/* DeviceLock owns the live SystemContext registry and device lifetime. Return
 * only the ordinary companion device carried by a still-registered paging
 * context. Virtual paging aliases live in that device's process UAT; the
 * adapter-global paging context deliberately has no process VM. */
static PAGXW_DEVICE AgxwPagingDeviceFromSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)Context;
    ULONG index;

    if (Adapter == NULL || Context == NULL)
        return NULL;
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context != Context)
            continue;
        if (!Adapter->PagingCtxReg[index].IsCompanion ||
            context->Magic != AGXW_CONTEXT_MAGIC ||
            context->Adapter != Adapter || !context->SystemContext ||
            context->Device == NULL ||
            context->Device->Magic != AGXW_DEVICE_MAGIC ||
            context->Device->Adapter != Adapter ||
            context->Device->SystemDevice ||
            context->Device->KmdProcess == NULL ||
            context->Device->VmId == 0u ||
            context->Device->VmId >= AGXW_VM_CONTEXT_COUNT ||
            Adapter->UserDevices[context->Device->VmId] != context->Device)
            return NULL;
        return context->Device;
    }
    return NULL;
}

/* DeviceLock owns the live SystemContext registry and device lifetime. Return
 * the KMD process of ANY still-registered paging SystemContext, companion or
 * adapter-global.
 *
 * VIRTUAL_FILL needs a process handle and nothing else: it resolves every leaf
 * through the direct-binding registry keyed by (process, allocation), never
 * through a UAT root.  VidMm issues those fills from its own worker thread
 * (ProcessDeferredCommand -> PageInOneAllocation -> CommitResource ->
 * TransferToSegment -> FillAllocation), which runs on the adapter-global paging
 * context -- the one that is deliberately rootless.  Requiring a companion
 * device there refused a fill dxgmms2 treats as must-succeed and bugchecked
 * 0.1.845 with 0x10E/0xB.  Keep this predicate exactly as permissive as the
 * hardware-proven 0.1.844 shape. */
static HANDLE AgxwPagingProcessFromSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)Context;
    ULONG index;

    if (Adapter == NULL || Context == NULL)
        return NULL;
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context != Context)
            continue;
        if (context->Magic != AGXW_CONTEXT_MAGIC ||
            context->Adapter != Adapter || !context->SystemContext ||
            context->Device == NULL ||
            context->Device->Magic != AGXW_DEVICE_MAGIC ||
            context->Device->Adapter != Adapter)
            return NULL;
        return context->Device->KmdProcess;
    }
    return NULL;
}

_Use_decl_annotations_
VOID AgxwPagingRegisterSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context, BOOLEAN IsCompanion)
{
    ULONG index;

    if (Adapter == NULL || Context == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            Adapter->PagingCtxReg[index].IsCompanion = IsCompanion;
            return;
        }
    }
    if (Adapter->PagingCtxRegCount < AGXW_PAGING_CTX_REG_CAP) {
        Adapter->PagingCtxReg[Adapter->PagingCtxRegCount].Context = Context;
        Adapter->PagingCtxReg[Adapter->PagingCtxRegCount].IsCompanion =
            IsCompanion;
        Adapter->PagingCtxRegCount++;
    }
    /* Overflow (>AGXW_PAGING_CTX_REG_CAP live SystemContexts) leaves the newest
     * unclassified; classify then returns UNKNOWN -> the aligned-start rule,
     * the safe conservative default. */
}

_Use_decl_annotations_
VOID AgxwPagingUnregisterSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    ULONG index;

    if (Adapter == NULL || Context == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            Adapter->PagingCtxReg[index] =
                Adapter->PagingCtxReg[Adapter->PagingCtxRegCount - 1u];
            Adapter->PagingCtxRegCount--;
            return;
        }
    }
}

static NTSTATUS AgxwPagingFailClosed(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_BUILDPAGINGBUFFER *Args,
    NTSTATUS InternalStatus)
{
    BOOLEAN poison = FALSE;

    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation,
            Args != NULL ? (LONG)Args->Operation : -1);
        (VOID)InterlockedIncrement(&Adapter->PagingFailureCount);
        /* Malformed or unrepresentable mapping input is refused before live
         * state changes and must not permanently disable an otherwise healthy
         * adapter.  Poison only statuses that prove retained driver state or
         * the hardware contract itself is no longer trustworthy. */
        poison = InternalStatus == STATUS_INVALID_DEVICE_STATE ||
                 InternalStatus == STATUS_DEVICE_NOT_READY ||
                 InternalStatus == STATUS_DEVICE_REMOVED ||
                 InternalStatus == STATUS_IO_TIMEOUT ||
                 InternalStatus == STATUS_DATA_ERROR ||
                 InternalStatus == STATUS_INTERNAL_ERROR;
        if (poison)
            (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
        /* This path is exceptional, not frame telemetry. Persist the exact
         * already-captured shape once while still at PASSIVE_LEVEL so a
         * watchdog reset cannot erase the first refusal. */
        (VOID)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(
            Adapter, AGXW_DIAG_PERSIST_FAILURE);
    }

    /* The WDDM callback contract permits only SUCCESS, ALLOCATION_BUSY, and
     * INSUFFICIENT_DMA_BUFFER. The latter is reserved for the explicit token-
     * capacity path because a larger DMA buffer really can repair it. No
     * paging state was published on this semantic failure, so report the only
     * legal fail-closed status and retain InternalStatus solely in telemetry.
     * Returning raw STATUS_INVALID_HANDLE here caused bugcheck 0x10E/0xB. */
    return STATUS_GRAPHICS_ALLOCATION_BUSY;
}

_Use_decl_annotations_
NTSTATUS AgxwBuildPagingBuffer(
    CONST HANDLE hAdapter,
    DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    struct agxw_paging_dma_token token;
    BOOLEAN emit_token;
    BOOLEAN packet_token_required = FALSE;
    BOOLEAN paging_lock_held = FALSE;
    BOOLEAN shadow_gate_acquired = FALSE;
    UINT pctx = AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    NTSTATUS status;

    if (adapter == NULL || pBuildPagingBuffer == NULL) {
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_INVALID_PARAMETER);
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return AgxwPagingFailClosed(
            adapter, NULL, STATUS_INVALID_DEVICE_STATE);
    }

    /* Per-operation census (IRQL-safe increments).  Runs BEFORE any FailClosed
     * or the switch so a rejected operation is still recorded.  UPDATE_PAGE_
     * TABLE / FLUSH_TLB are counted in the success path; MAP/UNMAP and any
     * unexpected operation code are counted here so the exact operation mix
     * dxgmms2 sends for the interlock is visible. */
    switch (pBuildPagingBuffer->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpMapCount);
        break;
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpUnmapCount);
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
    case DXGK_OPERATION_FLUSH_TLB:
        break; /* counted in the success path below */
    default:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpOtherCount);
        (VOID)InterlockedExchange(
            &adapter->VaDiagOpOtherLastCode,
            (LONG)pBuildPagingBuffer->Operation);
        (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(
            adapter, AGXW_DIAG_PERSIST_SUCCESS);
        break;
    }

    /* Ordinary CPU-virtual work needs a non-empty scheduler packet. With zero
     * emitted bytes dxgmms2 can skip SubmitCommand and strand the monitored
     * paging fence. Microsoft separately requires paging-process table
     * initialization to arrive with pDmaBuffer == NULL and be applied
     * immediately, so that exact CPU UPDATE shape intentionally emits no
     * token and has no scheduler fence to acknowledge. */
    emit_token = pBuildPagingBuffer->pDmaBuffer != NULL ? TRUE : FALSE;
    if (!emit_token &&
        (pBuildPagingBuffer->Operation != DXGK_OPERATION_UPDATE_PAGE_TABLE ||
         pBuildPagingBuffer->UpdatePageTable.UpdateMode !=
             DXGK_PAGETABLEUPDATE_CPU_VIRTUAL)) {
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_INVALID_PARAMETER);
    }
    AgxwPagingLock(adapter);
    paging_lock_held = TRUE;
    if (!AgxwPagingAdapterReady(adapter)) {
        AgxwPagingUnlock(adapter);
        paging_lock_held = FALSE;
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_DEVICE_NOT_READY);
    }
    if (emit_token) {
        BOOLEAN aligned =
            (((ULONG_PTR)pBuildPagingBuffer->pDmaBuffer) &
             (PAGE_SIZE - 1u)) == 0u;

        /* Classify the paging stream by its own context handle (the semantic
         * bit, not an address heuristic).  The UpdateGpuVirtualAddress
         * companion (SystemContext on an ordinary user device) must token
         * EVERY op so its packet submits and the monitored fence advances; a
         * byte-free companion op strands the fence at N forever (the device-
         * open / vkcompute hang).  The adapter-global paging context
         * (SystemContext on the system paging device) keeps the 0.1.161-proven
         * aligned-packet-start rule -- dxgkrnl completes its byte-free packets
         * inline and waits on them synchronously, so forcing them through the
         * scheduler wedged CreateSynchronizationObject (0.1.162).  An unknown
         * handle falls back to the conservative aligned-start rule. */
        pctx = AgxwPagingClassifySystemContextLocked(
            adapter, pBuildPagingBuffer->hSystemContext);
        if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsCompanionCount);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastCompanionCtxLow,
                (LONG)(uint32_t)(ULONG_PTR)pBuildPagingBuffer->hSystemContext);
        } else if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL) {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsGlobalCount);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastGlobalCtxLow,
                (LONG)(uint32_t)(ULONG_PTR)pBuildPagingBuffer->hSystemContext);
        } else {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsUnknownCount);
        }

        packet_token_required =
            (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) ? TRUE : aligned;

        if (packet_token_required &&
            pBuildPagingBuffer->DmaSize <
                (UINT)sizeof(struct agxw_paging_dma_token)) {
            if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION || aligned) {
                /* Never strand a companion, and keep the aligned-start
                 * retriable path: ask dxgmms2 for a larger buffer. */
                AgxwPagingUnlock(adapter);
                paging_lock_held = FALSE;
                return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            }
            /* Unaligned continuation on a non-companion stream with no room:
             * degrade to byte-free rather than looping on
             * INSUFFICIENT_DMA_BUFFER (the 0.1.162 spin). */
            packet_token_required = FALSE;
        }
    }

    switch (pBuildPagingBuffer->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
        status = AgxwMapApertureSegment(adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        status = AgxwUnmapApertureSegment(adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
        status = AgxwUpdatePageTable(
            adapter, &pBuildPagingBuffer->UpdatePageTable);
        if (status == STATUS_DEVICE_BUSY &&
            InterlockedCompareExchange(
                &adapter->PagingFailureDetail, 0, 0) ==
                AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE) {
            /* The exact fallback leaf is retained by GPU work.  UPDATE has
             * published nothing, and BuildPagingBuffer is PASSIVE, so wait
             * outside DeviceLock for completion's ownership gate.  Reacquire
             * the lock and rebuild the entire transaction from the original
             * callback arguments; generation/source validation is repeated
             * by AgxwUpdatePageTable before anything can commit. */
            AgxwPagingUnlock(adapter);
            paging_lock_held = FALSE;
            status = AgxwAcquireAllocationShadowSubmission(adapter);
            if (NT_SUCCESS(status)) {
                shadow_gate_acquired = TRUE;
                AgxwPagingLock(adapter);
                paging_lock_held = TRUE;
                if (!AgxwPagingAdapterReady(adapter)) {
                    status = STATUS_DEVICE_NOT_READY;
                } else {
                    status = AgxwUpdatePageTable(
                        adapter,
                        &pBuildPagingBuffer->UpdatePageTable);
                }
            }
        }
        break;
    case DXGK_OPERATION_FLUSH_TLB:
        status = AgxwFlushTlb(adapter, &pBuildPagingBuffer->FlushTlb);
        break;
    case DXGK_OPERATION_TRANSFER:
        /* Stage 5: the CPU performs the move and no DMA bytes are consumed;
         * see AgxwMemoryPagingTransferLocked. DeviceLock is already held. */
        status = AgxwMemoryPagingTransferLocked(
            adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
    {
        /* 0.1.846 measured this exactly: every virtual paging operation on this
         * hardware arrives on the adapter-global paging context, which is
         * rootless, so a companion device's VmId is never on offer.  Take the
         * process the fill path already proves works, and pass the user VM only
         * when a companion really did carry the request; VmId 0 tells the
         * transfer to resolve through the allocation instead of a UAT root. */
        HANDLE paging_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);
        PAGXW_DEVICE paging_device =
            AgxwPagingDeviceFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);

        if (paging_process == NULL) {
            (VOID)InterlockedExchange(
                &adapter->PagingFailureDetail,
                AGXW_PAGING_DETAIL_VIRTUAL_TRANSFER_NO_DEVICE +
                    (LONG)(pctx & 0xfu));
            status = STATUS_INVALID_HANDLE;
        } else {
            status = AgxwMemoryPagingTransferVirtualLocked(
                adapter, paging_process,
                paging_device != NULL ? paging_device->VmId : 0u,
                &pBuildPagingBuffer->TransferVirtual);
        }
        break;
    }
    case DXGK_OPERATION_VIRTUAL_FILL:
    {
        HANDLE paging_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);

        if (paging_process == NULL) {
            (VOID)InterlockedExchange(
                &adapter->PagingFailureDetail,
                AGXW_PAGING_DETAIL_VIRTUAL_FILL_NO_PROCESS +
                    (LONG)(pctx & 0xfu));
            status = STATUS_INVALID_HANDLE;
        } else {
            status = AgxwMemoryPagingFillVirtualLocked(
                adapter, paging_process,
                &pBuildPagingBuffer->FillVirtual);
        }
        break;
    }
    case DXGK_OPERATION_DISCARD_CONTENT:
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
        /* Nothing is cached outside the allocation's own pages, so there is
         * no driver state to drop or update.  Reporting success is truthful
         * here and lets VidMm proceed with eviction; refusing would strand the
         * allocation resident forever, which is the state Stage 5 exists to
         * end. */
        status = STATUS_SUCCESS;
        break;
    default:
        /* Anything still unimplemented is refused rather than reported as a
         * move that did not happen. */
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    if (paging_lock_held) {
        AgxwPagingUnlock(adapter);
        paging_lock_held = FALSE;
    }
    if (shadow_gate_acquired) {
        AgxwReleaseAllocationShadowSubmission(adapter);
        shadow_gate_acquired = FALSE;
    }
    if (!NT_SUCCESS(status)) {
        return AgxwPagingFailClosed(adapter, pBuildPagingBuffer, status);
    }

    /* The first token can already be scheduler-visible while dxgmms2 keeps
     * issuing byte-free CPU operations for this VA transaction.  Extend the
     * retained terminal to a quiet interval after this successful operation;
     * no hardware, allocation, or fallible paging work is introduced here. */
    AgxwCompletionNotePagingActivity(adapter);

    /* VA-interlock triage census (successful operations only).  The zero
     * page anchor at 1ull<<32 is the FIRST bind of every Honeykrisp device
     * open, so an UPDATE_PAGE_TABLE covering it proves dxgkrnl executed the
     * deferred UpdateGpuVirtualAddress ops; its absence proves the op was
     * parked upstream.  Token-vs-byte-free counts expose the "zero emitted
     * bytes lets dxgmms2 skip SubmitCommand and strand the monitored
     * fence" hazard documented above. */
    (VOID)InterlockedExchange(
        &adapter->VaDiagLastDmaPtrLow,
        (LONG)(uint32_t)(ULONG_PTR)pBuildPagingBuffer->pDmaBuffer);
    (VOID)InterlockedExchange(
        &adapter->VaDiagLastDmaSize, (LONG)pBuildPagingBuffer->DmaSize);
    if (pBuildPagingBuffer->Operation == DXGK_OPERATION_UPDATE_PAGE_TABLE) {
        uint64_t first_va = (uint64_t)
            pBuildPagingBuffer->UpdatePageTable.FirstPteVirtualAddress;

        UINT upt_flags = *(const UINT *)
            (const void *)&pBuildPagingBuffer->UpdatePageTable.Flags;
        LONG upt_info =
            ((LONG)pBuildPagingBuffer->UpdatePageTable.PageTableLevel << 24) |
            ((LONG)pBuildPagingBuffer->UpdatePageTable.UpdateMode << 16) |
            (pBuildPagingBuffer->UpdatePageTable.hAllocation != NULL
                 ? 0x100 : 0) |
            (pBuildPagingBuffer->UpdatePageTable.hProcess != NULL ? 0x1 : 0);

        (VOID)InterlockedIncrement(&adapter->VaDiagUptCount);
        /* Capture the distinguisher fields split by the token decision.  The
         * companion's stranded op lands in the byte-free slot; the residency
         * op that must stay byte-free lands there too -- comparing their VA /
         * flags / level / mode / alloc / process reveals a robust rule to
         * replace the fragile alignment heuristic. */
        if (emit_token && packet_token_required) {
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptVaLow, (LONG)(uint32_t)first_va);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptVaHigh,
                (LONG)(uint32_t)(first_va >> 32));
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptFlags, (LONG)upt_flags);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptInfo, upt_info);
        } else {
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptVaLow, (LONG)(uint32_t)first_va);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptVaHigh,
                (LONG)(uint32_t)(first_va >> 32));
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptFlags, (LONG)upt_flags);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptInfo, upt_info);
        }
        (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        if (first_va >= AGXW_HONEYKRISP_ZERO_PAGE_BASE &&
            first_va < AGXW_HONEYKRISP_ZERO_PAGE_BASE +
                       AGXW_HONEYKRISP_ZERO_PAGE_SPAN) {
            (VOID)InterlockedIncrement(&adapter->VaDiagUptZeroPageCount);
            (VOID)InterlockedExchange(
                &adapter->VaDiagUptZeroPageLevel,
                (LONG)pBuildPagingBuffer->UpdatePageTable.PageTableLevel);
            (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        }
    } else if (pBuildPagingBuffer->Operation == DXGK_OPERATION_FLUSH_TLB) {
        (VOID)InterlockedIncrement(&adapter->VaDiagFlushTlbCount);
    }

    if (!emit_token || !packet_token_required) {
        (VOID)InterlockedIncrement(&adapter->VaDiagByteFreeCount);
        if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
            /* Should stay at ~0 once the rule holds: a byte-free companion op
             * strands its monitored fence. */
            (VOID)InterlockedIncrement(&adapter->VaDiagCompanionBfCount);
        }
        AgxwVaDiagFlushIfDirty(
            adapter, AGXW_DIAG_PERSIST_SUCCESS);
        return STATUS_SUCCESS;
    }
    if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
        (VOID)InterlockedIncrement(&adapter->VaDiagCompanionTokCount);
    }

    /* The operation itself is complete in the CPU aliases. Emit one durable
     * no-op token solely to force the paging SubmitCommand boundary; that
     * DDI reports DMA_COMPLETED and lets dxgkrnl advance the monitored
     * UpdateGpuVirtualAddress fence. The cursor is advanced by eight bytes so
     * dxgmms2 accounts the emitted bytes. Token emission is per PACKET, not
     * per operation: aligned packet starts and each packet on a tracked
     * (UpdateGpuVirtualAddress companion) buffer get exactly one token, so no
     * interlock bind slips through byte-free, while all other operations stay
     * byte-free and keep VidMm's immediate CPU completion. */
    token.magic = AGXW_PAGING_DMA_TOKEN_MAGIC;
    token.version = AGXW_PAGING_DMA_TOKEN_VERSION;
    token.operation = (uint16_t)pBuildPagingBuffer->Operation;
    RtlCopyMemory(pBuildPagingBuffer->pDmaBuffer, &token, sizeof(token));
    pBuildPagingBuffer->pDmaBuffer =
        (UCHAR *)pBuildPagingBuffer->pDmaBuffer + sizeof(token);
    (VOID)InterlockedIncrement(&adapter->VaDiagTokenCount);
    AgxwVaDiagFlushIfDirty(
        adapter, AGXW_DIAG_PERSIST_SUCCESS);
    /* DmaSize is the input capacity, not an output cursor.  The WDDM paging
     * ABI records consumption solely by advancing pDmaBuffer; Microsoft's
     * render-only and compute-only samples both preserve DmaSize.  Mutating
     * both fields corrupts dxgmms2's packet accounting on a reused paging
     * buffer. */
    return STATUS_SUCCESS;
}
