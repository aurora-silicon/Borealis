/* SPDX-License-Identifier: MIT */
/*
 * WDDM 2 process identity and VidMm root-page-table publication.
 *
 * CreateProcess gives every dxgkrnl process an explicit nonpaged KMD object.
 * One physical adapter means exactly one PASID slot is accepted. Dxgkrnl may
 * omit pPasid when the platform does not expose a GPUVA IOMMU PASID; that
 * single implicit slot is represented by PASID 0. CreateDevice copies this
 * object into the portable VM's process_cookie, which lets
 * SetRootPageTable resolve hContext -> VM -> process without guessing from an
 * opaque handle.
 *
 * VidMm owns the root allocation. The driver only replaces the temporary
 * root used to create the ASID with VidMm's 16 KiB-aligned physical address.
 * The portable UAT transaction publishes the new TTBR before freeing the old
 * driver-owned root; failure preserves the old hardware binding. Because the
 * DDI has no return value, any failure is latched for later execution paths.
 * BuildPagingBuffer deliberately remains usable so a bad root notification
 * cannot wedge VidMm's paging thread forever.
 */

#include "AppleAgxWddm.h"

#define AGXW_PROCESS_POOL_TAG 'PXGA'
#define AGXW_PROCESS_SUPPORTED_FLAGS 0x3u

_Static_assert(sizeof(D3DGPU_PHYSICAL_ADDRESS) == 16u,
               "D3DGPU_PHYSICAL_ADDRESS ABI drift");

static VOID AgxwProcessLock(PAGXW_ADAPTER Adapter)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

static VOID AgxwProcessUnlock(PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

static VOID AgxwTraceDestroyProcessResult(
    PAGXW_ADAPTER Adapter, UINT32 Detail, NTSTATUS Status)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->ProcessDestroyLastDetail, (LONG)Detail);
    (VOID)InterlockedExchange(
        &Adapter->ProcessDestroyLastStatus, (LONG)Status);
    if (NT_SUCCESS(Status))
        (VOID)InterlockedIncrement(&Adapter->ProcessDestroySuccessCount);
    else
        (VOID)InterlockedIncrement(&Adapter->ProcessDestroyFailureCount);
}

static VOID AgxwTraceCreateProcess(
    _In_opt_ PAGXW_ADAPTER Adapter, UINT32 Detail, NTSTATUS Status,
    _In_opt_ const DXGKARG_CREATEPROCESS *Args)
{
    AgxwWriteAdmissionTrace(
        Adapter != NULL ? Adapter->PhysicalDeviceObject : NULL,
        AGXW_ADMISSION_CREATE_PROCESS, Detail, Status,
        Args != NULL ? Args->Flags.Value : UINT32_MAX,
        Args != NULL ? Args->NumPasid : UINT32_MAX,
        Args != NULL && Args->pPasid != NULL ? 1u : 0u);
}

/* DeviceLock must be held. Pointer equality is checked before dereference. */
static PAGXW_PROCESS AgxwProcessFindLocked(PAGXW_ADAPTER Adapter,
                                           HANDLE ProcessHandle)
{
    PAGXW_PROCESS process;

    if (Adapter == NULL || ProcessHandle == NULL) {
        return NULL;
    }
    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == ProcessHandle) {
            return process;
        }
    }
    return NULL;
}

static BOOLEAN AgxwProcessAdapterReady(const PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared && Adapter->FirmwareBooted &&
           Adapter->HardwareState.started != 0u &&
           Adapter->StartPolicy.create_devices != 0u && Adapter->Uat != NULL;
}

/* DeviceLock must be held by every caller. */
_Use_decl_annotations_
BOOLEAN AgxwProcessHandleValid(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    PAGXW_PROCESS process =
        AgxwProcessFindLocked(Adapter, ProcessHandle);

    return process != NULL && process->Magic == AGXW_PROCESS_MAGIC &&
           process->Adapter == Adapter;
}

/* DeviceLock must be held by every caller. */
_Use_decl_annotations_
BOOLEAN AgxwProcessDeviceCompatible(PAGXW_ADAPTER Adapter,
                                    HANDLE ProcessHandle, ULONG Pasid)
{
    PAGXW_PROCESS process =
        AgxwProcessFindLocked(Adapter, ProcessHandle);

    return process != NULL && process->Magic == AGXW_PROCESS_MAGIC &&
           process->Adapter == Adapter && process->NumPasid == 1u &&
           process->Pasid == Pasid;
}

/* DeviceLock must be held. This reference is what keeps a system-process KMD
 * object alive: system devices deliberately own no user VM slot, so the VM
 * table alone cannot provide their lifetime edge. */
_Use_decl_annotations_
BOOLEAN AgxwProcessDeviceReferenceLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, ULONG Pasid,
    BOOLEAN *SystemProcessOwner)
{
    PAGXW_PROCESS process =
        AgxwProcessFindLocked(Adapter, ProcessHandle);

    if (SystemProcessOwner != NULL) {
        *SystemProcessOwner = FALSE;
    }
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter || process->NumPasid != 1u ||
        process->Pasid != Pasid || process->DeviceReferences == MAXULONG ||
        SystemProcessOwner == NULL) {
        return FALSE;
    }
    /* Dxgkrnl owns both ordinary render devices and scheduler SystemDevices
     * from the same system-process object. The two CreateDevice families use
     * different SystemDevice bits, so process identity plus PASID—not flag
     * parity—is the durable lifetime edge. */
    process->DeviceReferences++;
    *SystemProcessOwner = (process->Flags & 0x1u) != 0u ? TRUE : FALSE;
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwProcessDeviceDereferenceLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    PAGXW_PROCESS process =
        AgxwProcessFindLocked(Adapter, ProcessHandle);

    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter || process->DeviceReferences == 0u) {
        return FALSE;
    }
    process->DeviceReferences--;
    return TRUE;
}

/* DeviceLock must be held. A WDDM GPU-VA root belongs to the process, not to
 * an individual D3DKMT device. Vulkan legitimately opens separate physical-
 * and logical-device thunks in one process, so later device ASIDs must adopt
 * this already-published root instead of waiting for a second SetRoot call
 * that dxgkrnl does not issue. */
_Use_decl_annotations_
BOOLEAN AgxwProcessRootSnapshotLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, ULONG Pasid,
    uint64_t *RootPhysicalAddress, UINT *RootEntries)
{
    PAGXW_PROCESS process =
        AgxwProcessFindLocked(Adapter, ProcessHandle);
    UINT expected_entries = agxw_page_table_entry_count(2u);

    if (RootPhysicalAddress != NULL)
        *RootPhysicalAddress = 0u;
    if (RootEntries != NULL)
        *RootEntries = 0u;
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter || process->NumPasid != 1u ||
        process->Pasid != Pasid || RootPhysicalAddress == NULL ||
        RootEntries == NULL || expected_entries == 0u)
        return FALSE;
    if (process->RootPhysicalAddress == 0u)
        return process->RootEntries == 0u;
    if ((process->RootPhysicalAddress & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        process->RootEntries != expected_entries)
        return FALSE;
    *RootPhysicalAddress = process->RootPhysicalAddress;
    *RootEntries = process->RootEntries;
    return TRUE;
}

/* DeviceLock must be held. VidMm's CPU_VIRTUAL level-2 update identifies the
 * exact root table before it necessarily calls the optional SetRootPageTable
 * notification. The root's AGX hardware twin is the address the firmware can
 * walk, so capture it at this allocation-free paging boundary and require a
 * later notification, if any, to agree exactly. */
_Use_decl_annotations_
BOOLEAN AgxwProcessRootPublishFromPagingLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    uint64_t RootPhysicalAddress, UINT RootEntries)
{
    PAGXW_PROCESS process =
        AgxwProcessFindLocked(Adapter, ProcessHandle);
    UINT expected_entries = agxw_page_table_entry_count(2u);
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
        process != NULL ? (LONG)(uint32_t)process->RootPhysicalAddress : 0);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishOldRootHigh,
        process != NULL
            ? (LONG)(uint32_t)(process->RootPhysicalAddress >> 32)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishDeviceReferences,
        process != NULL ? (LONG)process->DeviceReferences : 0);
    for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
        const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];

        if (slot->state != AGXW_VM_SLOT_FREE &&
            slot->description.process_cookie ==
                (uint64_t)(ULONG_PTR)ProcessHandle)
            matching_vms++;
    }
    (VOID)InterlockedExchange(
        &Adapter->RootPublishMatchingVmCount, (LONG)matching_vms);

    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter || process->NumPasid != 1u ||
        RootPhysicalAddress == 0u ||
        (RootPhysicalAddress & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        expected_entries == 0u || RootEntries != expected_entries) {
        (VOID)InterlockedExchange(&Adapter->RootPublishFailureReason, 1);
        return FALSE;
    }
    if (process->RootPhysicalAddress != 0u &&
        (process->RootPhysicalAddress != RootPhysicalAddress ||
         process->RootEntries != RootEntries)) {
        (VOID)InterlockedExchange(&Adapter->RootPublishFailureReason, 2);
        return FALSE;
    }
    process->RootPhysicalAddress = RootPhysicalAddress;
    process->RootEntries = RootEntries;
    (VOID)InterlockedExchange(&Adapter->RootPublishFailureReason, 0);
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwCreateProcess(CONST HANDLE hAdapter,
                           DXGKARG_CREATEPROCESS *pArgs)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    PAGXW_PROCESS process;
    PAGXW_PROCESS current;

    AgxwTraceCreateProcess(adapter, 0u, STATUS_PENDING, pArgs);

    if (pArgs != NULL) {
        pArgs->hKmdProcess = NULL;
    }
    if (adapter == NULL || pArgs == NULL || pArgs->hDxgkProcess == NULL ||
        pArgs->NumPasid != 1u) {
        AgxwTraceCreateProcess(adapter, 1u, STATUS_INVALID_PARAMETER, pArgs);
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        AgxwTraceCreateProcess(adapter, 2u, STATUS_INVALID_DEVICE_STATE,
                               pArgs);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* This WDDM 2.0 implementation supports ordinary, system, and GDI
     * processes. VM/container semantics arrived in later WDDM revisions and
     * cannot safely be treated as ordinary process ownership. */
    if ((pArgs->Flags.Value & ~AGXW_PROCESS_SUPPORTED_FLAGS) != 0u) {
        AgxwTraceCreateProcess(adapter, 3u, STATUS_NOT_SUPPORTED, pArgs);
        return STATUS_NOT_SUPPORTED;
    }
    if (!AgxwProcessAdapterReady(adapter)) {
        AgxwTraceCreateProcess(adapter, 4u, STATUS_DEVICE_NOT_READY, pArgs);
        return STATUS_DEVICE_NOT_READY;
    }

    process = (PAGXW_PROCESS)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*process), AGXW_PROCESS_POOL_TAG);
    if (process == NULL) {
        AgxwTraceCreateProcess(adapter, 5u, STATUS_INSUFFICIENT_RESOURCES,
                               pArgs);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(process, sizeof(*process));
    process->Magic = AGXW_PROCESS_MAGIC;
    process->Adapter = adapter;
    process->DxgkProcess = pArgs->hDxgkProcess;
    process->Flags = pArgs->Flags.Value;
    process->NumPasid = pArgs->NumPasid;
    /* A GPU-MMU adapter without platform GPUVA-IOMMU support still has one
     * physical adapter, but dxgkrnl intentionally supplies no PASID array.
     * Its subsequent system-device CreateDevice uses Pasid 0, so preserve a
     * single coherent identity instead of rejecting system-process creation. */
    process->Pasid = pArgs->pPasid != NULL ? pArgs->pPasid[0] : 0u;

    AgxwProcessLock(adapter);
    if (!AgxwProcessAdapterReady(adapter)) {
        AgxwProcessUnlock(adapter);
        ExFreePoolWithTag(process, AGXW_PROCESS_POOL_TAG);
        AgxwTraceCreateProcess(adapter, 6u, STATUS_DEVICE_NOT_READY, pArgs);
        return STATUS_DEVICE_NOT_READY;
    }
    /* Dxgkrnl creates this object once per DXGPROCESS. Refuse duplicate
     * identity instead of introducing two process cookies for one VA space. */
    for (current = adapter->ProcessList; current != NULL;
         current = current->Next) {
        if (current->DxgkProcess == pArgs->hDxgkProcess) {
            AgxwProcessUnlock(adapter);
            ExFreePoolWithTag(process, AGXW_PROCESS_POOL_TAG);
            AgxwTraceCreateProcess(adapter, 7u,
                                   STATUS_OBJECT_NAME_COLLISION, pArgs);
            return STATUS_OBJECT_NAME_COLLISION;
        }
    }
    process->Next = adapter->ProcessList;
    adapter->ProcessList = process;
    AgxwProcessUnlock(adapter);

    pArgs->hKmdProcess = process;
    AgxwTraceCreateProcess(adapter, 0x80000000u, STATUS_SUCCESS, pArgs);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyProcess(CONST HANDLE hAdapter, CONST HANDLE hKmdProcess)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    PAGXW_PROCESS process;
    PAGXW_PROCESS *link;
    uint32_t index;

    if (adapter == NULL || hKmdProcess == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    (VOID)InterlockedIncrement(&adapter->ProcessDestroyEntryCount);

    AgxwProcessLock(adapter);
    process = AgxwProcessFindLocked(adapter, hKmdProcess);
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != adapter) {
        AgxwProcessUnlock(adapter);
        AgxwTraceDestroyProcessResult(
            adapter, 1u, STATUS_INVALID_HANDLE);
        return STATUS_INVALID_HANDLE;
    }
    if (process->DeviceReferences != 0u) {
        AgxwProcessUnlock(adapter);
        AgxwTraceDestroyProcessResult(
            adapter, 2u, STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }
    /* WDDM destroys devices before their process object. Retaining the object
     * on an ordering violation keeps every VmTable process_cookie valid. */
    for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
        const struct agxw_vm_slot *slot = &adapter->VmTable.slots[index];

        if (slot->state != AGXW_VM_SLOT_FREE &&
            slot->description.process_cookie ==
                (uint64_t)(ULONG_PTR)process) {
            AgxwProcessUnlock(adapter);
            AgxwTraceDestroyProcessResult(
                adapter, 3u, STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }
    }
    link = &adapter->ProcessList;
    while (*link != NULL && *link != process) {
        link = &(*link)->Next;
    }
    if (*link == NULL) {
        AgxwProcessUnlock(adapter);
        AgxwTraceDestroyProcessResult(
            adapter, 4u, STATUS_DRIVER_INTERNAL_ERROR);
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    *link = process->Next;
    AgxwReleasePageTableShadowsForProcessLocked(adapter, hKmdProcess);
    process->Next = NULL;
    process->Magic = 0u;
    process->Adapter = NULL;
    AgxwProcessUnlock(adapter);

    ExFreePoolWithTag(process, AGXW_PROCESS_POOL_TAG);
    AgxwTraceDestroyProcessResult(adapter, 0u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
SIZE_T AgxwGetRootPageTableSize(
    CONST HANDLE hAdapter, DXGKARG_GETROOTPAGETABLESIZE *pArgs)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT root_entries = agxw_page_table_entry_count(2u);

    /* PageTableLevelCount is three, so VidMm must not call this DDI. Return a
     * contract-correct defensive answer: the root decodes eight entries but
     * its segment allocation is one full 16 KiB GPU page. */
    if (adapter == NULL || pArgs == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        pArgs->PhysicalAdapterIndex != 0u || root_entries == 0u ||
        pArgs->NumberOfPte > root_entries) {
        return 0u;
    }
    pArgs->NumberOfPte = root_entries;
    return (SIZE_T)AGXW_PAGE_SIZE;
}

static BOOLEAN AgxwRootAddressValid(
    const D3DGPU_PHYSICAL_ADDRESS *Address)
{
    return Address != NULL && Address->Padding == 0u &&
           agxw_root_page_table_address_validate(
               Address->SegmentId, Address->SegmentOffset) == 0;
}

static VOID AgxwPoisonPaging(PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL) {
        (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    }
}

_Use_decl_annotations_
VOID AgxwSetRootPageTable(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SETROOTPAGETABLE *pSetPageTable)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    PAGXW_PROCESS process;
    struct agxw_vm_slot slot;
    uint32_t vm_id;
    uint64_t root_physical;
    NTSTATUS mapper_status = STATUS_SUCCESS;
    UINT root_entries = agxw_page_table_entry_count(2u);
    int32_t platform_status;
    int result;

    if (adapter == NULL || pSetPageTable == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        pSetPageTable->hContext == NULL || root_entries == 0u ||
        pSetPageTable->NumEntries != root_entries ||
        !AgxwRootAddressValid(&pSetPageTable->Address) ||
        !AgxwProcessAdapterReady(adapter)) {
        AgxwPoisonPaging(adapter);
        return;
    }

    /* The context wrapper performs generation-safe resolution under the
     * DeviceLock. Call it before taking our own non-recursive push lock. */
    if (!AgxwResolveContextVmId(
            pSetPageTable->hContext, adapter, &vm_id)) {
        AgxwPoisonPaging(adapter);
        return;
    }

    AgxwProcessLock(adapter);
    if (!AgxwProcessAdapterReady(adapter) ||
        agxw_vm_lookup(&adapter->VmTable, vm_id, &slot) != AGXW_VM_OK) {
        AgxwProcessUnlock(adapter);
        AgxwPoisonPaging(adapter);
        return;
    }
    process = AgxwProcessFindLocked(
        adapter, (HANDLE)(ULONG_PTR)slot.description.process_cookie);
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != adapter ||
        process->Pasid != slot.description.pasid) {
        AgxwProcessUnlock(adapter);
        AgxwPoisonPaging(adapter);
        return;
    }
    if (!AgxwResolveGpuPhysicalAddressLocked(
            adapter, &pSetPageTable->Address, (SIZE_T)AGXW_PAGE_SIZE,
            (HANDLE)process, &root_physical) ||
        root_physical == 0u ||
        (root_physical & (AGXW_PAGE_SIZE - 1u)) != 0u) {
        AgxwProcessUnlock(adapter);
        AgxwPoisonPaging(adapter);
        return;
    }

    result = agxw_uat_backend_context_set_root(
        &adapter->UserUat, vm_id, root_physical,
        &platform_status);
    if (result == AGXW_UAT_BACKEND_OK) {
        process->RootPhysicalAddress = root_physical;
        process->RootEntries = pSetPageTable->NumEntries;
        mapper_status = AgxwConfigureUserUatVmLocked(adapter, vm_id);
    }
    AgxwProcessUnlock(adapter);

    if (result != AGXW_UAT_BACKEND_OK || !NT_SUCCESS(mapper_status)) {
        AGXW_UNUSED(platform_status);
        AgxwPoisonPaging(adapter);
    }
}
