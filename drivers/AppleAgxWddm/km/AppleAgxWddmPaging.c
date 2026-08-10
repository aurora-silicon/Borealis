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
#define AGXW_PAGE_TABLE_SHADOW_POOL_TAG 'SWGA'
#define AGXW_DXGK_PTE_KNOWN_FLAGS_MASK ((UINT64_C(1) << 19) - 1u)
#define AGXW_WDDM_PAGE_SIZE UINT64_C(4096)
#define AGXW_VA_LIMIT (UINT64_C(1) << AGXW_VA_BITS)
#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
/* Honeykrisp's fixed zero-page anchor (agx_abi AGX_ZERO_PAGE_ADDRESS,
 * 1ull << 32, 16 KiB) -- the first VA-interlock bind of every device open.
 * Used only by the VA-interlock triage census. */
#define AGXW_VA_DIAG_ZERO_PAGE_BASE (UINT64_C(1) << 32)
#define AGXW_VA_DIAG_ZERO_PAGE_SPAN UINT64_C(0x4000)

_Static_assert(sizeof(DXGK_PTE) == 16u, "DXGK_PTE ABI drift");
_Static_assert(offsetof(DXGK_PTE, Flags) == 0u, "DXGK_PTE.Flags ABI drift");
_Static_assert(offsetof(DXGK_PTE, PageAddress) == 8u,
               "DXGK_PTE.PageAddress ABI drift");
_Static_assert(sizeof(DXGK_UPDATEPAGETABLEFLAGS) == sizeof(UINT),
               "DXGK_UPDATEPAGETABLEFLAGS ABI drift");
_Static_assert(PAGE_SIZE == AGXW_WDDM_PAGE_SIZE,
               "WDDM aperture pages must be 4 KiB");

_Use_decl_annotations_
NTSTATUS AgxwInitializePagingState(PAGXW_ADAPTER Adapter)
{
    SIZE_T mapping_bytes;
    SIZE_T shadow_bytes;

    if (Adapter == NULL || Adapter->ApertureMappings != NULL ||
        Adapter->PageTableShadows != NULL) {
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

    shadow_bytes = (SIZE_T)AGXW_PAGE_TABLE_SHADOW_CAPACITY *
                   sizeof(*Adapter->PageTableShadows);
    Adapter->PageTableShadows =
        (PAGXW_PAGE_TABLE_SHADOW)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, shadow_bytes,
            AGXW_PAGE_TABLE_SHADOW_POOL_TAG);
    if (Adapter->PageTableShadows == NULL) {
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Adapter->PageTableShadows, shadow_bytes);
    Adapter->PageTableShadowCapacity = AGXW_PAGE_TABLE_SHADOW_CAPACITY;
    Adapter->PageTableShadowCount = 0u;
    RtlZeroMemory(Adapter->PagingBufferTracks,
                  sizeof(Adapter->PagingBufferTracks));
    Adapter->PagingBufferTrackClock = 0u;
    KeInitializeEvent(
        &Adapter->AllocationShadowSubmissionEvent,
        SynchronizationEvent, TRUE);
    (VOID)InterlockedExchange(
        &Adapter->AllocationShadowSubmissionOwned, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDestroyPagingState(PAGXW_ADAPTER Adapter)
{
    ULONG index;

    if (Adapter == NULL) {
        return;
    }
    if (Adapter->PageTableShadows != NULL) {
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow =
                &Adapter->PageTableShadows[index];

            if (shadow->InUse && shadow->HardwareCpuAddress != NULL) {
                MmFreeContiguousMemory(shadow->HardwareCpuAddress);
            }
        }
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

/* DeviceLock must be held. */
static PAGXW_PAGE_TABLE_SHADOW AgxwFindPageTableShadowLocked(
    PAGXW_ADAPTER Adapter, PMDL BackingMdl, ULONG BackingMdlOffset,
    HANDLE OwnerProcess)
{
    ULONG index;
    ULONG active_seen = 0u;

    if (Adapter == NULL || BackingMdl == NULL ||
        Adapter->PageTableShadows == NULL) {
        return NULL;
    }
    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return NULL;
    }
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_seen < Adapter->PageTableShadowCount;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (!shadow->InUse) {
            continue;
        }
        active_seen++;
        if (shadow->BackingMdl == BackingMdl &&
            shadow->BackingMdlOffset == BackingMdlOffset &&
            (OwnerProcess == NULL || shadow->OwnerProcess == NULL ||
             shadow->OwnerProcess == OwnerProcess)) {
            return shadow;
        }
    }
    return NULL;
}

/* DeviceLock must be held. VidMm is allowed to initialize the CPU alias before
 * it maps the page-table allocation into the aperture. Such a shadow has no
 * MDL identity yet and is found by its exact 16 KiB CPU alias. */
static PAGXW_PAGE_TABLE_SHADOW AgxwFindProvisionalPageTableShadowLocked(
    PAGXW_ADAPTER Adapter, PVOID VidMmCpuAddress, HANDLE OwnerProcess)
{
    ULONG index;
    ULONG active_seen = 0u;

    if (Adapter == NULL || VidMmCpuAddress == NULL ||
        Adapter->PageTableShadows == NULL) {
        return NULL;
    }
    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return NULL;
    }
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_seen < Adapter->PageTableShadowCount;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (!shadow->InUse) {
            continue;
        }
        active_seen++;
        if (shadow->BackingMdl == NULL &&
            shadow->VidMmCpuAddress == VidMmCpuAddress &&
            (OwnerProcess == NULL || shadow->OwnerProcess == NULL ||
             shadow->OwnerProcess == OwnerProcess)) {
            return shadow;
        }
    }
    return NULL;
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
    PVOID hardware;

    if (Adapter == NULL || Shadow == NULL || !Shadow->InUse) {
        return;
    }
    hardware = Shadow->HardwareCpuAddress;
    RtlZeroMemory(Shadow, sizeof(*Shadow));
    if (Adapter->PageTableShadowCount != 0u) {
        Adapter->PageTableShadowCount--;
    }
    if (hardware != NULL) {
        MmFreeContiguousMemory(hardware);
    }
}

/* DeviceLock must be held. A KMD process object can outlive its last device
 * and the VidMm page-table allocations that device used. If VidMm recycles a
 * canonical PFN for a different process before DestroyProcess, the old
 * unbound hardware twin is stale. Reclaim it only after proving that neither
 * a device, VM slot nor published UAT root can still reach it. */
static BOOLEAN AgxwReconcilePageTableShadowOwnerLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    HANDLE RequestedOwner)
{
    ULONG index;
    ULONG active_remaining;

    if (Adapter == NULL || RequestedOwner == NULL ||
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
            shadow->BackingMdl != NULL ? 1u : 0u,
            device_references, vm_references);
        if (action == AGXW_SHADOW_OWNER_REFUSE) {
            return FALSE;
        }
        if (action == AGXW_SHADOW_OWNER_RECLAIM) {
            if (owner != NULL && owner->RootPhysicalAddress ==
                                     (uint64_t)shadow->
                                         HardwarePhysicalAddress.QuadPart) {
                owner->RootPhysicalAddress = 0u;
                owner->RootEntries = 0u;
            }
            AgxwReleasePageTableShadowLocked(Adapter, shadow);
        }
    }
    return TRUE;
}

static BOOLEAN AgxwCpuPagesMatchMdlRange(
    PVOID CpuAddress, PMDL Mdl, ULONG MdlOffset)
{
    PPFN_NUMBER pfns;
    SIZE_T page;

    if (CpuAddress == NULL || Mdl == NULL ||
        (((ULONG_PTR)CpuAddress) & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Mdl);
    for (page = 0u; page < AGXW_PAGES_PER_UAT_PAGE; page++) {
        PHYSICAL_ADDRESS physical = MmGetPhysicalAddress(
            (PUCHAR)CpuAddress + page * PAGE_SIZE);

        if (physical.QuadPart < 0 ||
            ((uint64_t)physical.QuadPart >> PAGE_SHIFT) !=
                (uint64_t)pfns[(SIZE_T)MdlOffset + page]) {
            return FALSE;
        }
    }
    return TRUE;
}

/*
 * DeviceLock must be held. Resolve VidMm's CPU alias back to the aperture MDL
 * identity. The fast path uses the canonical MDL system mapping. The PFN path
 * handles a distinct resident CPU alias without assuming the four pages are
 * physically contiguous.
 */
static BOOLEAN AgxwFindPageTableBackingLocked(
    PAGXW_ADAPTER Adapter, PVOID VidMmCpuAddress,
    PMDL *BackingMdl, ULONG *BackingMdlOffset)
{
    ULONG index;
    ULONG active_seen = 0u;
    ULONG_PTR address;

    if (BackingMdl != NULL) {
        *BackingMdl = NULL;
    }
    if (BackingMdlOffset != NULL) {
        *BackingMdlOffset = 0u;
    }
    if (Adapter == NULL || VidMmCpuAddress == NULL || BackingMdl == NULL ||
        BackingMdlOffset == NULL || Adapter->ApertureMappings == NULL ||
        (((ULONG_PTR)VidMmCpuAddress) & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    address = (ULONG_PTR)VidMmCpuAddress;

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
        ULONG_PTR start;
        SIZE_T byte_count;
        SIZE_T relative_pages;

        if (!mapping->InUse) {
            continue;
        }
        active_seen++;
        if (mapping->Dummy || mapping->Mdl == NULL ||
            mapping->Allocation != NULL ||
            mapping->NumberOfPages < AGXW_PAGES_PER_UAT_PAGE ||
            mapping->CpuAddress == NULL) {
            continue;
        }
        if (mapping->NumberOfPages > MAXULONG_PTR / PAGE_SIZE ||
            (SIZE_T)mapping->MdlOffset > MAXULONG_PTR / PAGE_SIZE) {
            continue;
        }
        start = (ULONG_PTR)mapping->CpuAddress +
                (ULONG_PTR)mapping->MdlOffset * PAGE_SIZE;
        byte_count = mapping->NumberOfPages * PAGE_SIZE;
        if (address < start || address - start > byte_count ||
            AGXW_PAGE_SIZE > byte_count - (address - start) ||
            ((address - start) & (PAGE_SIZE - 1u)) != 0u) {
            continue;
        }
        relative_pages = (address - start) / PAGE_SIZE;
        if (relative_pages > MAXULONG - mapping->MdlOffset) {
            return FALSE;
        }
        *BackingMdl = mapping->Mdl;
        *BackingMdlOffset =
            mapping->MdlOffset + (ULONG)relative_pages;
        return TRUE;
    }

    active_seen = 0u;
    for (index = 0u;
         index < Adapter->ApertureMappingCapacity &&
             active_seen < Adapter->ApertureMappingCount;
         index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];
        SIZE_T relative_pages;

        if (!mapping->InUse) {
            continue;
        }
        active_seen++;
        if (mapping->Dummy || mapping->Mdl == NULL ||
            mapping->Allocation != NULL ||
            mapping->NumberOfPages < AGXW_PAGES_PER_UAT_PAGE) {
            continue;
        }
        for (relative_pages = 0u;
             relative_pages + AGXW_PAGES_PER_UAT_PAGE <=
                 mapping->NumberOfPages;
             relative_pages++) {
            SIZE_T mdl_page =
                (SIZE_T)mapping->MdlOffset + relative_pages;

            if (mdl_page > MAXULONG) {
                return FALSE;
            }
            if (AgxwCpuPagesMatchMdlRange(
                    VidMmCpuAddress, mapping->Mdl, (ULONG)mdl_page)) {
                *BackingMdl = mapping->Mdl;
                *BackingMdlOffset = (ULONG)mdl_page;
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* DeviceLock must be held. The paging-process leaf can publish a valid PTE for
 * a freshly allocated page table before VidMm supplies either its CPU alias or
 * MAP_APERTURE_SEGMENT. Once the MDL arrives, bind that canonical first PFN to
 * the exact four-page table allocation without assuming the remaining PFNs
 * are physically contiguous. */
static BOOLEAN AgxwFindPageTableBackingByCanonicalPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    PMDL *BackingMdl, ULONG *BackingMdlOffset, PVOID *VidMmCpuAddress)
{
    PMDL found_mdl = NULL;
    ULONG found_offset = 0u;
    PVOID found_cpu = NULL;
    ULONG mapping_index;
    ULONG active_seen = 0u;

    if (BackingMdl != NULL) {
        *BackingMdl = NULL;
    }
    if (BackingMdlOffset != NULL) {
        *BackingMdlOffset = 0u;
    }
    if (VidMmCpuAddress != NULL) {
        *VidMmCpuAddress = NULL;
    }
    if (Adapter == NULL || BackingMdl == NULL ||
        BackingMdlOffset == NULL || VidMmCpuAddress == NULL ||
        CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        Adapter->ApertureMappings == NULL) {
        return FALSE;
    }

    if (Adapter->ApertureMappingCount >
        Adapter->ApertureMappingCapacity) {
        return FALSE;
    }
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity &&
             active_seen < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        PPFN_NUMBER pfns;
        SIZE_T relative_page;

        if (!mapping->InUse) {
            continue;
        }
        active_seen++;
        if (mapping->Dummy || mapping->Mdl == NULL ||
            mapping->Allocation != NULL ||
            mapping->NumberOfPages < AGXW_PAGES_PER_UAT_PAGE) {
            continue;
        }
        pfns = MmGetMdlPfnArray(mapping->Mdl);
        for (relative_page = 0u;
             relative_page + AGXW_PAGES_PER_UAT_PAGE <=
                 mapping->NumberOfPages;
             relative_page++) {
            SIZE_T mdl_page =
                (SIZE_T)mapping->MdlOffset + relative_page;
            uint64_t physical;
            PVOID cpu = NULL;

            if (mdl_page > MAXULONG) {
                return FALSE;
            }
            physical = (uint64_t)pfns[mdl_page] << PAGE_SHIFT;
            if (physical != CanonicalPhysical) {
                continue;
            }
            if (found_mdl != NULL) {
                return FALSE; /* one canonical page cannot own two tables */
            }
            if (mapping->CpuAddress != NULL) {
                if (mdl_page > MAXULONG_PTR / PAGE_SIZE) {
                    return FALSE;
                }
                cpu = (PUCHAR)mapping->CpuAddress +
                      mdl_page * PAGE_SIZE;
            }
            found_mdl = mapping->Mdl;
            found_offset = (ULONG)mdl_page;
            found_cpu = cpu;
        }
    }

    *BackingMdl = found_mdl;
    *BackingMdlOffset = found_offset;
    *VidMmCpuAddress = found_cpu;
    return TRUE;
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
        PAGXW_PAGE_TABLE_SHADOW existing;
        PMDL backing_mdl;
        ULONG backing_mdl_offset;
        PVOID vidmm_cpu;

        if (!shadow->InUse || shadow->BackingMdl != NULL) {
            continue;
        }
        if (shadow->VidMmCpuAddress != NULL) {
            if (!AgxwFindPageTableBackingLocked(
                    Adapter, shadow->VidMmCpuAddress, &backing_mdl,
                    &backing_mdl_offset)) {
                continue;
            }
            vidmm_cpu = shadow->VidMmCpuAddress;
        } else {
            if (!AgxwFindPageTableBackingByCanonicalPhysicalLocked(
                    Adapter, shadow->CanonicalPhysicalAddress, &backing_mdl,
                    &backing_mdl_offset, &vidmm_cpu) ||
                backing_mdl == NULL) {
                continue;
            }
        }
        existing = AgxwFindPageTableShadowLocked(
            Adapter, backing_mdl, backing_mdl_offset,
            shadow->OwnerProcess);
        if (existing != NULL && existing != shadow) {
            /* A stable shadow already owns this hardware identity. The
             * provisional copy was never addressable by firmware and can be
             * discarded without changing the live table. */
            AgxwReleasePageTableShadowLocked(Adapter, shadow);
            continue;
        }
        shadow->BackingMdl = backing_mdl;
        shadow->BackingMdlOffset = backing_mdl_offset;
        if (vidmm_cpu != NULL) {
            shadow->VidMmCpuAddress = vidmm_cpu;
        }
    }
}

static NTSTATUS AgxwAllocatePageTableHardwareTwin(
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

    lowest.QuadPart = (LONGLONG)AGXW_PAGE_SIZE;
    highest.QuadPart =
        (LONGLONG)(AGXW_PHYSICAL_ADDRESS_LIMIT - UINT64_C(1));
    boundary.QuadPart = (LONGLONG)AGXW_PAGE_SIZE;
    hardware = MmAllocateContiguousMemorySpecifyCache(
        (SIZE_T)AGXW_PAGE_SIZE, lowest, highest, boundary, MmCached);
    if (hardware == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    physical = MmGetPhysicalAddress(hardware);
    if (physical.QuadPart <= 0 ||
        ((uint64_t)physical.QuadPart & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)physical.QuadPart >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        AGXW_PAGE_SIZE > AGXW_PHYSICAL_ADDRESS_LIMIT -
                             (uint64_t)physical.QuadPart) {
        MmFreeContiguousMemory(hardware);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    *HardwareOut = hardware;
    *PhysicalOut = physical;
    return STATUS_SUCCESS;
}

/* DeviceLock must be held. */
static NTSTATUS AgxwGetOrCreatePageTableShadowLocked(
    PAGXW_ADAPTER Adapter, PVOID VidMmCpuAddress, HANDLE OwnerProcess,
    PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PHYSICAL_ADDRESS canonical;
    PHYSICAL_ADDRESS physical;
    PAGXW_PAGE_TABLE_SHADOW shadow;
    PMDL backing_mdl;
    ULONG backing_mdl_offset;
    PVOID hardware;
    ULONG index;
    BOOLEAN has_backing;
    NTSTATUS status;

    if (ShadowOut != NULL) {
        *ShadowOut = NULL;
    }
    if (Adapter == NULL || VidMmCpuAddress == NULL || ShadowOut == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    canonical = MmGetPhysicalAddress(VidMmCpuAddress);
    if (canonical.QuadPart <= 0 ||
        ((uint64_t)canonical.QuadPart & (PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)canonical.QuadPart >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    has_backing = AgxwFindPageTableBackingLocked(
        Adapter, VidMmCpuAddress, &backing_mdl, &backing_mdl_offset);

    shadow = has_backing
                 ? AgxwFindPageTableShadowLocked(
                       Adapter, backing_mdl, backing_mdl_offset,
                       OwnerProcess)
                 : NULL;
    if (shadow == NULL &&
        !AgxwFindPageTableShadowByCanonicalPhysicalLocked(
            Adapter, (uint64_t)canonical.QuadPart, OwnerProcess,
            &shadow)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 192);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* The overwhelmingly common UPDATE path revisits a table already owned
     * by this process.  Its exact owner match proves that a recycled PFN is
     * not being adopted, so do not rescan the entire shadow ledger and every
     * VM slot.  Reconciliation is required only before adopting an unowned
     * twin or creating a new owner for this canonical PFN. */
    if (OwnerProcess != NULL &&
        (shadow == NULL || shadow->OwnerProcess != OwnerProcess) &&
        !AgxwReconcilePageTableShadowOwnerLocked(
            Adapter, (uint64_t)canonical.QuadPart, OwnerProcess)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 191);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow == NULL) {
        shadow = AgxwFindProvisionalPageTableShadowLocked(
            Adapter, VidMmCpuAddress, OwnerProcess);
    }
    if (shadow != NULL) {
        if (shadow->HardwareCpuAddress == NULL ||
            shadow->HardwarePhysicalAddress.QuadPart <= 0 ||
            ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart &
             (AGXW_PAGE_SIZE - 1u)) != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 193);
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (shadow->CanonicalPhysicalAddress != 0u &&
            shadow->CanonicalPhysicalAddress !=
                (uint64_t)canonical.QuadPart) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 194);
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (has_backing) {
            if (shadow->BackingMdl != NULL &&
                (shadow->BackingMdl != backing_mdl ||
                 shadow->BackingMdlOffset != backing_mdl_offset)) {
                (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 195);
                return STATUS_INVALID_DEVICE_STATE;
            }
            shadow->BackingMdl = backing_mdl;
            shadow->BackingMdlOffset = backing_mdl_offset;
        }
        if (OwnerProcess != NULL) {
            if (shadow->OwnerProcess != NULL &&
                shadow->OwnerProcess != OwnerProcess) {
                (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 196);
                return STATUS_INVALID_DEVICE_STATE;
            }
            shadow->OwnerProcess = OwnerProcess;
        }
        shadow->VidMmCpuAddress = VidMmCpuAddress;
        shadow->CanonicalPhysicalAddress =
            (uint64_t)canonical.QuadPart;
        *ShadowOut = shadow;
        return STATUS_SUCCESS;
    }

    shadow = NULL;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        if (!Adapter->PageTableShadows[index].InUse) {
            shadow = &Adapter->PageTableShadows[index];
            break;
        }
    }
    if (shadow == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = AgxwAllocatePageTableHardwareTwin(&hardware, &physical);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Preserve VidMm's hardware-format bytes across aperture eviction. The
     * first creation is followed by InitialUpdate; a remap copies the exact
     * mirrored bytes left in VidMm's canonical allocation. */
    RtlCopyMemory(hardware, VidMmCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    RtlZeroMemory(shadow, sizeof(*shadow));
    shadow->BackingMdl = has_backing ? backing_mdl : NULL;
    shadow->BackingMdlOffset = has_backing ? backing_mdl_offset : 0u;
    shadow->VidMmCpuAddress = VidMmCpuAddress;
    shadow->HardwareCpuAddress = hardware;
    shadow->HardwarePhysicalAddress = physical;
    shadow->CanonicalPhysicalAddress = (uint64_t)canonical.QuadPart;
    shadow->OwnerProcess = OwnerProcess;
    shadow->InUse = TRUE;
    Adapter->PageTableShadowCount++;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
}

/* DeviceLock must be held. A parent-table PTE or allocationless InitialUpdate
 * can name a freshly allocated child page table before VidMm supplies its CPU
 * alias or aperture MDL. Create a zeroed AGX twin keyed by the canonical first
 * PFN; a later CPU_VIRTUAL UPDATE or MAP binds the aliases to this same object.
 * The canonical PFN is only 4 KiB aligned and is never assumed to describe
 * four contiguous pages. */
static NTSTATUS AgxwGetOrCreateInitialPageTableShadowLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical, HANDLE OwnerProcess,
    PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    PHYSICAL_ADDRESS physical;
    PVOID hardware;
    ULONG index;
    NTSTATUS status;

    if (ShadowOut != NULL) {
        *ShadowOut = NULL;
    }
    if (Adapter == NULL || ShadowOut == NULL || CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
            Adapter, CanonicalPhysical, OwnerProcess, &shadow)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 192);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (OwnerProcess != NULL &&
        (shadow == NULL || shadow->OwnerProcess != OwnerProcess) &&
        !AgxwReconcilePageTableShadowOwnerLocked(
            Adapter, CanonicalPhysical, OwnerProcess)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 191);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow != NULL) {
        if (OwnerProcess != NULL) {
            if (shadow->OwnerProcess != NULL &&
                shadow->OwnerProcess != OwnerProcess) {
                (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 196);
                return STATUS_INVALID_DEVICE_STATE;
            }
            shadow->OwnerProcess = OwnerProcess;
        }
        *ShadowOut = shadow;
        return STATUS_SUCCESS;
    }

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        if (!Adapter->PageTableShadows[index].InUse) {
            shadow = &Adapter->PageTableShadows[index];
            break;
        }
    }
    if (shadow == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = AgxwAllocatePageTableHardwareTwin(&hardware, &physical);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(hardware, (SIZE_T)AGXW_PAGE_SIZE);
    RtlZeroMemory(shadow, sizeof(*shadow));
    shadow->HardwareCpuAddress = hardware;
    shadow->HardwarePhysicalAddress = physical;
    shadow->CanonicalPhysicalAddress = CanonicalPhysical;
    /* The global/system paging process can publish parent links with a NULL
     * hProcess. Such a provisional twin is driver-lifetime-owned until a
     * later CPU/MAP callback supplies process or MDL identity; never clear an
     * already established owner when replaying that NULL system shape. */
    shadow->OwnerProcess = OwnerProcess;
    shadow->InUse = TRUE;
    Adapter->PageTableShadowCount++;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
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
static BOOLEAN AgxwPageTableShadowUnmapPreflightLocked(
    PAGXW_ADAPTER Adapter, PMDL BackingMdl,
    ULONG FirstMdlPage, SIZE_T NumberOfPages)
{
    ULONG index;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        if (!shadow->InUse || shadow->BackingMdl != BackingMdl) {
            continue;
        }
        if (agxw_page_table_shadow_unmap_classify(
                shadow->BackingMdlOffset, FirstMdlPage,
                NumberOfPages) == AGXW_SHADOW_UNMAP_PARTIAL) {
            return FALSE;
        }
    }
    return TRUE;
}

/* DeviceLock must be held; preflight has already proven whole-table ranges. */
static VOID AgxwReleasePageTableShadowsForUnmapLocked(
    PAGXW_ADAPTER Adapter, PMDL BackingMdl,
    ULONG FirstMdlPage, SIZE_T NumberOfPages)
{
    ULONG index;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        if (!shadow->InUse || shadow->BackingMdl != BackingMdl) {
            continue;
        }
        if (agxw_page_table_shadow_unmap_classify(
                shadow->BackingMdlOffset, FirstMdlPage,
                NumberOfPages) == AGXW_SHADOW_UNMAP_CONTAINED) {
            AgxwReleasePageTableShadowLocked(Adapter, shadow);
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
            PPFN_NUMBER pfns = MmGetMdlPfnArray(mapping->Mdl);
            SIZE_T first_index =
                (SIZE_T)mapping->MdlOffset + relative_page;
            uint64_t first = (uint64_t)pfns[first_index] << PAGE_SHIFT;
            SIZE_T page;

            if (request_pages == AGXW_PAGES_PER_UAT_PAGE &&
                first_index <= MAXULONG) {
                PAGXW_PAGE_TABLE_SHADOW shadow =
                    AgxwFindPageTableShadowLocked(
                        Adapter, mapping->Mdl, (ULONG)first_index,
                        OwnerProcess);

                if (shadow != NULL &&
                    shadow->HardwarePhysicalAddress.QuadPart > 0) {
                    *PhysicalAddress =
                        (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
                    return TRUE;
                }
            }

            for (page = 1u; page < request_pages; page++) {
                uint64_t physical =
                    (uint64_t)pfns[first_index + page] << PAGE_SHIFT;

                if (physical != first + (uint64_t)page * PAGE_SIZE) {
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

/* DeviceLock must be held. Imported tables are allocationless VidMm paging
 * allocations; ordinary BO MDLs are deliberately excluded from this reverse
 * lookup so a large render allocation cannot be mistaken for a page table. */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuCpuPageLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, uint64_t *CpuCookie)
{
    ULONG mapping_index;
    ULONG shadow_index;

    if (CpuCookie != NULL) {
        *CpuCookie = 0u;
    }
    if (Adapter == NULL || CpuCookie == NULL ||
        (PhysicalAddress & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        return FALSE;
    }
    if (Adapter->PageTableShadows != NULL) {
        for (shadow_index = 0u;
             shadow_index < Adapter->PageTableShadowCapacity;
             shadow_index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow =
                &Adapter->PageTableShadows[shadow_index];

            if (shadow->InUse && shadow->HardwareCpuAddress != NULL &&
                shadow->HardwarePhysicalAddress.QuadPart > 0 &&
                (uint64_t)shadow->HardwarePhysicalAddress.QuadPart ==
                    PhysicalAddress) {
                *CpuCookie =
                    (uint64_t)(ULONG_PTR)shadow->HardwareCpuAddress;
                return TRUE;
            }
        }
    }
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        PPFN_NUMBER pfns;
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy || mapping->Mdl == NULL ||
            mapping->CpuAddress == NULL || mapping->Allocation != NULL ||
            mapping->NumberOfPages < AGXW_PTE_GROUP_COALESCE_4K) {
            continue;
        }
        pfns = MmGetMdlPfnArray(mapping->Mdl);
        for (page = 0u;
             page + AGXW_PTE_GROUP_COALESCE_4K <=
                 mapping->NumberOfPages;
             page++) {
            SIZE_T pfn_index = (SIZE_T)mapping->MdlOffset + page;
            uint64_t first = (uint64_t)pfns[pfn_index] << PAGE_SHIFT;
            SIZE_T subpage;

            if (first != PhysicalAddress) {
                continue;
            }
            for (subpage = 1u;
                 subpage < AGXW_PTE_GROUP_COALESCE_4K;
                 subpage++) {
                if (((uint64_t)pfns[pfn_index + subpage] << PAGE_SHIFT) !=
                    first + (uint64_t)subpage * PAGE_SIZE) {
                    break;
                }
            }
            if (subpage == AGXW_PTE_GROUP_COALESCE_4K) {
                *CpuCookie = (uint64_t)(ULONG_PTR)(
                    (PUCHAR)mapping->CpuAddress +
                    ((SIZE_T)mapping->MdlOffset + page) * PAGE_SIZE);
                return TRUE;
            }
        }
    }
    return FALSE;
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
    uint64_t page_base;
    SIZE_T page_offset;
    SIZE_T required_pages;
    ULONG shadow_index;
    ULONG mapping_index;

    if (CpuCookie != NULL) {
        *CpuCookie = 0u;
    }
    if (Adapter == NULL || CpuCookie == NULL || Length == 0u ||
        PhysicalAddress == 0u || PhysicalAddress >=
            AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Length >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress) {
        return FALSE;
    }

    if (Adapter->PageTableShadows != NULL) {
        for (shadow_index = 0u;
             shadow_index < Adapter->PageTableShadowCapacity;
             shadow_index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow =
                &Adapter->PageTableShadows[shadow_index];
            uint64_t base;
            uint64_t offset;

            if (!shadow->InUse || shadow->HardwareCpuAddress == NULL ||
                shadow->HardwarePhysicalAddress.QuadPart <= 0) {
                continue;
            }
            base = (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
            if (PhysicalAddress < base) {
                continue;
            }
            offset = PhysicalAddress - base;
            if (offset >= AGXW_PAGE_SIZE ||
                (uint64_t)Length > AGXW_PAGE_SIZE - offset) {
                continue;
            }
            *CpuCookie = (uint64_t)(ULONG_PTR)(
                (PUCHAR)shadow->HardwareCpuAddress + (SIZE_T)offset);
            return TRUE;
        }
    }

    page_base = PhysicalAddress & ~(uint64_t)(PAGE_SIZE - 1u);
    page_offset = (SIZE_T)(PhysicalAddress - page_base);
    if (Length > MAXSIZE_T - page_offset) {
        return FALSE;
    }
    required_pages =
        (page_offset + Length - 1u) / PAGE_SIZE + 1u;
    if (required_pages == 0u || Adapter->ApertureMappings == NULL) {
        return FALSE;
    }
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCapacity;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        PPFN_NUMBER pfns;
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy || mapping->Mdl == NULL ||
            mapping->CpuAddress == NULL ||
            required_pages > mapping->NumberOfPages) {
            continue;
        }
        pfns = MmGetMdlPfnArray(mapping->Mdl);
        for (page = 0u; page < mapping->NumberOfPages; page++) {
            SIZE_T pfn_index;
            SIZE_T subpage;

            if (page > MAXULONG - mapping->MdlOffset) {
                break;
            }
            pfn_index = (SIZE_T)mapping->MdlOffset + page;
            if (((uint64_t)pfns[pfn_index] << PAGE_SHIFT) != page_base ||
                required_pages > mapping->NumberOfPages - page) {
                continue;
            }
            for (subpage = 1u; subpage < required_pages; subpage++) {
                uint64_t expected =
                    page_base + (uint64_t)subpage * PAGE_SIZE;

                if (((uint64_t)pfns[pfn_index + subpage] << PAGE_SHIFT) !=
                    expected) {
                    break;
                }
            }
            if (subpage != required_pages ||
                pfn_index > MAXSIZE_T / PAGE_SIZE) {
                continue;
            }
            *CpuCookie = (uint64_t)(ULONG_PTR)(
                (PUCHAR)mapping->CpuAddress +
                pfn_index * PAGE_SIZE + page_offset);
            return TRUE;
        }
    }
    return FALSE;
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
    PVOID mdl_system_address;
    PVOID cpu_page_base = NULL;
    ULONG overlap_index = MAXULONG;
    ULONG index;

    if (Args->MapApertureSegment.SegmentId != AGXW_SEGMENT_APERTURE ||
        (Args->MapApertureSegment.Flags.Value & ~0x1u) != 0u ||
        !AgxwApertureRangeValid(Adapter, offset, pages) ||
        !AgxwApertureMdlValid(
            Args->MapApertureSegment.pMdl,
            Args->MapApertureSegment.MdlOffset, pages) ||
        !AgxwPagingOwnersValidLocked(
            Adapter, Args->MapApertureSegment.hDevice,
            Args->MapApertureSegment.hAllocation)) {
        return STATUS_INVALID_PARAMETER;
    }
    mdl_system_address = MmGetSystemAddressForMdlSafe(
        Args->MapApertureSegment.pMdl,
        NormalPagePriority | MdlMappingNoExecute);
    if (mdl_system_address != NULL) {
        cpu_page_base =
            (PUCHAR)mdl_system_address -
            MmGetMdlByteOffset(Args->MapApertureSegment.pMdl);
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
            overlap->Mdl == Args->MapApertureSegment.pMdl &&
            overlap->MdlOffset == Args->MapApertureSegment.MdlOffset &&
            overlap->Device == Args->MapApertureSegment.hDevice &&
            overlap->Allocation == Args->MapApertureSegment.hAllocation &&
            overlap->MapFlags == Args->MapApertureSegment.Flags.Value) {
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
            Adapter->ApertureMappingCount++;
        }
        if (need_right) {
            Adapter->ApertureMappings[right_index] = *overlap;
            Adapter->ApertureMappings[right_index].OffsetInPages = map_end;
            Adapter->ApertureMappings[right_index].NumberOfPages =
                old_end - map_end;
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
    overlap->Mdl = Args->MapApertureSegment.pMdl;
    overlap->MdlOffset = Args->MapApertureSegment.MdlOffset;
    overlap->CpuAddress = cpu_page_base;
    overlap->Device = Args->MapApertureSegment.hDevice;
    overlap->Allocation = Args->MapApertureSegment.hAllocation;
    overlap->MapFlags = Args->MapApertureSegment.Flags.Value;
    overlap->InUse = TRUE;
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
    SIZE_T mapping_relative = 0u;
    ULONG mapping_index = MAXULONG;
    ULONG index;

    if (Args->UnmapApertureSegment.SegmentId != AGXW_SEGMENT_APERTURE ||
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
            mapping_relative = relative;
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
    if (!mapping->Dummy && mapping->Mdl != NULL) {
        SIZE_T first_mdl_page =
            (SIZE_T)mapping->MdlOffset + mapping_relative;

        if (first_mdl_page > MAXULONG ||
            !AgxwPageTableShadowUnmapPreflightLocked(
                Adapter, mapping->Mdl, (ULONG)first_mdl_page, pages)) {
            return STATUS_INVALID_DEVICE_STATE;
        }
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
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (need_right) {
            right_index = AgxwApertureFindFreeLocked(
                Adapter, mapping_index, left_index);
            if (right_index == MAXULONG) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (!mapping->Dummy && mapping->Mdl != NULL) {
            AgxwReleasePageTableShadowsForUnmapLocked(
                Adapter, mapping->Mdl,
                mapping->MdlOffset + (ULONG)mapping_relative, pages);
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
            if (!mapping->Dummy) {
                Adapter->ApertureMappings[right_index].MdlOffset +=
                    (ULONG)(unmap_end - old_offset);
            }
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

static NTSTATUS AgxwPrepareLeafEntries64K(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN Repeat,
    uint64_t *Staged,
    uint32_t OutputCount)
{
    uint32_t input_count;
    uint32_t input_index;

    if (OutputCount == 0u ||
        OutputCount % AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    input_count = OutputCount / AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
    for (input_index = 0u; input_index < input_count; input_index++) {
        struct agxw_dxgk_pte pte;
        uint32_t source_index = Repeat ? 0u : input_index;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[source_index], &pte)) {
            return STATUS_DATA_ERROR;
        }
        if (!AgxwNormalizeDxgkPteLocked(
                Adapter, &pte, (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE,
                Update->hProcess)) {
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if (pte.valid && !HasPlan) {
            return STATUS_INVALID_HANDLE;
        }
        /* Zero-copy UMA: encode the four 16K UAT leaves DIRECTLY from the
         * normalized SOURCE physical address.  The MinimumPageSize=64K
         * allocation contract guarantees each 64K logical page is a single 64K-
         * aligned physically-contiguous run, so agxw_pte_expand_64k (which
         * enforces exactly that) maps the same DRAM the CPU writes -- no shadow,
         * no copy.  A valid PTE that fails the 64K-contiguity check is a broken
         * contract: refuse, never fall back to a copy. */
        if (agxw_pte_expand_64k(
                &pte, Update->DriverProtection,
                &Staged[input_index *
                        AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE]) != 0) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 200);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
        if (pte.valid) {
            (VOID)InterlockedIncrement(&Adapter->ZcLeaf64KValidCount);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareLeafEntries(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN Repeat,
    uint64_t *Staged,
    uint32_t OutputCount)
{
    struct agxw_dxgk_pte group[AGXW_PTE_GROUP_COALESCE_4K];
    uint32_t output_index;

    for (output_index = 0; output_index < OutputCount; output_index++) {
        uint32_t group_index;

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
                if (!HasPlan) {
                    return STATUS_INVALID_HANDLE;
                }
            }
        }
        /* Zero-copy UMA: coalesce the 4x4K SOURCE PTEs into one 16K UAT leaf.
         * agxw_pte_group_coalesce enforces 4x4K physical contiguity + attribute
         * uniformity; a valid discontiguous group is a contract violation
         * (should never occur under the 64K allocation contract) -> refuse, no
         * copy.  ZcLeaf4KValidCount is expected to stay 0 on hardware; a nonzero
         * value means an allocation slipped through as 4K-granular. */
        if (agxw_pte_group_coalesce(
                group, AGXW_PTE_GROUP_COALESCE_4K,
                Update->DriverProtection, &Staged[output_index]) != 0) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 201);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
        if (group[0].valid) {
            (VOID)InterlockedIncrement(&Adapter->ZcLeaf4KValidCount);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareTableEntries(
    PAGXW_ADAPTER Adapter,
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
            status = AgxwGetOrCreateInitialPageTableShadowLocked(
                Adapter, pte.page_address, Update->hProcess,
                &child_shadow);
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
    struct agxw_dxgk_pte pte;
    uint64_t first_va = 0u;
    uint64_t allocation_offset = 0u;
    uint64_t pte_address = 0u;
    UINT flags = 0u;

    /* The first rejected UPDATE_PAGE_TABLE is the actionable one.  VidMm can
     * issue more recovery paging after the public boundary returns BUSY; do
     * not let a later valid callback erase the exact failing shape/detail. */
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0) {
        return;
    }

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
    if (Update != NULL) {
        flags = AgxwUpdateFlagsValue(&Update->Flags);
        first_va = (uint64_t)Update->FirstPteVirtualAddress;
        allocation_offset = (uint64_t)Update->AllocationOffsetInBytes;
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
}

static NTSTATUS AgxwUpdatePageTable(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{
    struct agxw_allocation_plan plan;
    struct agxw_dxgk_pte initial_table_pte;
    struct agxw_dxgk_pte repeated_pte;
    struct agxw_dxgk_pte repeated_group[AGXW_PTE_GROUP_COALESCE_4K];
    PAGXW_PAGE_TABLE_SHADOW table_shadow;
    volatile LONG64 *canonical_destination;
    volatile LONG64 *hardware_destination;
    uint64_t *staged = Adapter->PagingStaging;
    uint32_t destination_index;
    uint32_t group_size;
    uint32_t output_count;
    UINT flags;
    uint64_t logical_page_size = AGXW_WDDM_PAGE_SIZE;
    BOOLEAN has_plan = FALSE;
    BOOLEAN partial_initial_clear = FALSE;
    BOOLEAN initial_table_leaf = FALSE;
    BOOLEAN repeat;
    BOOLEAN use64k;
    NTSTATUS status;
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
    status = AgxwGetOrCreatePageTableShadowLocked(
        Adapter, Update->PageTableAddress.CpuVirtual, Update->hProcess,
        &table_shadow);
    if (!NT_SUCCESS(status)) {
        if (InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 191) {
            return status;
        }
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SHADOW, status);
    }

    if (output_count > AGXW_PAGING_MAX_STAGED_ENTRIES) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING,
            STATUS_INVALID_PARAMETER);
    }

    if (initial_table_leaf) {
        PAGXW_PAGE_TABLE_SHADOW child_shadow = NULL;

        if (output_count != 1u) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_CHILD_SHADOW,
                STATUS_INVALID_PARAMETER);
        }
        status = AgxwGetOrCreateInitialPageTableShadowLocked(
            Adapter, initial_table_pte.page_address, Update->hProcess,
            &child_shadow);
        if (!NT_SUCCESS(status) || child_shadow == NULL) {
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
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_INITIAL_ENCODE,
                STATUS_INVALID_PARAMETER);
        }
        status = STATUS_SUCCESS;
    } else if (use64k) {
        status = AgxwPrepareLeafEntries64K(
            Adapter, Update, has_plan, repeat, staged, output_count);
    } else if (Update->PageTableLevel == 0u) {
        status = AgxwPrepareLeafEntries(
            Adapter, Update, has_plan, repeat, staged, output_count);
    } else {
        status = AgxwPrepareTableEntries(
            Adapter, Update, repeat, staged, output_count);
    }
    if (!NT_SUCCESS(status)) {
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

    canonical_destination =
        (volatile LONG64 *)Update->PageTableAddress.CpuVirtual +
        destination_index;
    hardware_destination =
        (volatile LONG64 *)table_shadow->HardwareCpuAddress +
        destination_index;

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
    if (Update->PageTableLevel == 2u && Update->hProcess != NULL) {
        uint64_t root_physical =
            (uint64_t)table_shadow->HardwarePhysicalAddress.QuadPart;

        if (!AgxwProcessRootPublishFromPagingLocked(
                Adapter, Update->hProcess, root_physical,
                agxw_page_table_entry_count(2u))) {
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwFlushTlb(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_FLUSHTLB *Flush)
{
    uint32_t index;
    uint32_t invalidated = 0u;
    uint64_t root_physical;

    if (Flush == NULL ||
        !AgxwPagingRootAddressValid(&Flush->RootPageTableAddress) ||
        Flush->StartVirtualAddress > Flush->EndVirtualAddress ||
        Flush->StartVirtualAddress > AGXW_VA_LIMIT ||
        Flush->EndVirtualAddress > AGXW_VA_LIMIT ||
        (Flush->StartVirtualAddress & (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
        (Flush->EndVirtualAddress & (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Flush->hProcess != NULL &&
        !AgxwProcessHandleValid(Adapter, Flush->hProcess)) {
        return STATUS_INVALID_HANDLE;
    }
    if (!AgxwResolveGpuPhysicalAddressLocked(
            Adapter, &Flush->RootPageTableAddress,
            (SIZE_T)AGXW_PAGE_SIZE, Flush->hProcess,
            &root_physical) ||
        root_physical == 0u ||
        (root_physical & (AGXW_PAGE_SIZE - 1u)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Adapter->UserUat.live_count == 0u) {
        /* Paging-process tables are initialized before a user ASID exists.
         * There is no hardware translation to invalidate yet, and returning
         * success avoids turning harmless initialization into a paging
         * dependency cycle. */
        return STATUS_SUCCESS;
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

    /* CreateDevice can precede CreateContext/SetRootPageTable. Such a VM still
     * owns its temporary driver root and cannot cache translations from
     * VidMm's root, so it is intentionally skipped. This lets MapGpuVA finish
     * without invalidating unrelated ASIDs or introducing a paging cycle. */
    KeMemoryBarrier();
    for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
        const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];
        struct agxw_uat_context context;
        uint32_t vm_id;

        if (slot->state == AGXW_VM_SLOT_FREE) {
            continue;
        }
        if (slot->state != AGXW_VM_SLOT_LIVE ||
            slot->vm_id != index + 1u) {
            return STATUS_DRIVER_INTERNAL_ERROR;
        }
        if (Flush->hProcess != NULL &&
            slot->description.process_cookie !=
                (uint64_t)(ULONG_PTR)Flush->hProcess) {
            continue;
        }
        vm_id = slot->vm_id;
        if (agxw_uat_backend_context_lookup(
                &Adapter->UserUat, vm_id, &context) !=
            AGXW_UAT_BACKEND_OK) {
            return STATUS_DRIVER_INTERNAL_ERROR;
        }
        if (context.root_owned == 0u &&
            context.root.physical_address ==
                root_physical) {
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, vm_id);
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
typedef enum _AGXW_PCTX_CLASS {
    AGXW_PCTX_UNKNOWN = 0,
    AGXW_PCTX_COMPANION,
    AGXW_PCTX_GLOBAL
} AGXW_PCTX_CLASS;

/* DeviceLock must be held. */
static AGXW_PCTX_CLASS AgxwPagingClassifyContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    ULONG index;

    if (Context == NULL) {
        return AGXW_PCTX_UNKNOWN;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            return Adapter->PagingCtxReg[index].IsCompanion
                       ? AGXW_PCTX_COMPANION
                       : AGXW_PCTX_GLOBAL;
        }
    }
    return AGXW_PCTX_UNKNOWN;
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
    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation,
            Args != NULL ? (LONG)Args->Operation : -1);
        (VOID)InterlockedIncrement(&Adapter->PagingFailureCount);
        (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    }

    /* The target dxgmms2 accepts only INSUFFICIENT_DMA_BUFFER as a retriable
     * failure for CPU-virtual UPDATE_PAGE_TABLE. ALLOCATION_BUSY is valid for
     * allocation-ownership operations, but dxgmms2 bugchecks when it escapes
     * this path. No DMA bytes were emitted, so request a larger/retried buffer
     * while the captured internal failure remains latched for diagnosis. */
    return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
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
    AGXW_PCTX_CLASS pctx = AGXW_PCTX_UNKNOWN;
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
        AgxwVaDiagFlushIfDirty(adapter);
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
    if (!AgxwPagingAdapterReady(adapter)) {
        AgxwPagingUnlock(adapter);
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
        pctx = AgxwPagingClassifyContextLocked(
            adapter, pBuildPagingBuffer->hSystemContext);
        if (pctx == AGXW_PCTX_COMPANION) {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsCompanionCount);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastCompanionCtxLow,
                (LONG)(uint32_t)(ULONG_PTR)pBuildPagingBuffer->hSystemContext);
        } else if (pctx == AGXW_PCTX_GLOBAL) {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsGlobalCount);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastGlobalCtxLow,
                (LONG)(uint32_t)(ULONG_PTR)pBuildPagingBuffer->hSystemContext);
        } else {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsUnknownCount);
        }

        packet_token_required =
            (pctx == AGXW_PCTX_COMPANION) ? TRUE : aligned;

        if (packet_token_required &&
            pBuildPagingBuffer->DmaSize <
                (UINT)sizeof(struct agxw_paging_dma_token)) {
            if (pctx == AGXW_PCTX_COMPANION || aligned) {
                /* Never strand a companion, and keep the aligned-start
                 * retriable path: ask dxgmms2 for a larger buffer. */
                AgxwPagingUnlock(adapter);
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
        break;
    case DXGK_OPERATION_FLUSH_TLB:
        status = AgxwFlushTlb(adapter, &pBuildPagingBuffer->FlushTlb);
        break;
    default:
        /* EvictionSegmentSet remains zero, so VidMm has no reason to issue a
         * transfer/fill operation. Refusing one is safer than consuming no DMA
         * bytes and claiming a move completed. */
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    AgxwPagingUnlock(adapter);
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
        if (first_va >= AGXW_VA_DIAG_ZERO_PAGE_BASE &&
            first_va < AGXW_VA_DIAG_ZERO_PAGE_BASE +
                       AGXW_VA_DIAG_ZERO_PAGE_SPAN) {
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
        if (pctx == AGXW_PCTX_COMPANION) {
            /* Should stay at ~0 once the rule holds: a byte-free companion op
             * strands its monitored fence. */
            (VOID)InterlockedIncrement(&adapter->VaDiagCompanionBfCount);
        }
        AgxwVaDiagFlushIfDirty(adapter);
        return STATUS_SUCCESS;
    }
    if (pctx == AGXW_PCTX_COMPANION) {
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
    AgxwVaDiagFlushIfDirty(adapter);
    /* DmaSize is the input capacity, not an output cursor.  The WDDM paging
     * ABI records consumption solely by advancing pDmaBuffer; Microsoft's
     * render-only and compute-only samples both preserve DmaSize.  Mutating
     * both fields corrupts dxgmms2's packet accounting on a reused paging
     * buffer. */
    return STATUS_SUCCESS;
}
