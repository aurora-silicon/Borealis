/* SPDX-License-Identifier: MIT */
/*
 * Generation-qualified direct-page CPU cache provenance.
 *
 * AGX user leaves name 16-KiB physical pages while Windows owns four exact
 * 4-KiB PFNs underneath. A PFN is never mapped transiently as MmCached merely
 * because a submit named it: UpdatePageTable publishes the process/VA,
 * allocation generation, physical identity and VidMm CPU cache class here.
 * Submit validates both indices under DeviceLock before choosing either the
 * WB clean path or the WC write-buffer publication path.
 */

#include "AppleAgxWddm.h"

#define AGXW_DIRECT_BINDING_RUNTIME_TAG 'rDGA'
#define AGXW_DIRECT_BINDING_TABLE_TAG   'tDGA'
#define AGXW_DIRECT_BINDING_INITIAL_CAPACITY 1024u
#define AGXW_DIRECT_BINDING_MAX_CAPACITY (1u << 20)
#define AGXW_DIRECT_BINDING_SLOT_LIVE 1u

typedef struct _AGXW_DIRECT_BINDING_RUNTIME {
    struct agxw_direct_binding_registry Registry;
    SIZE_T BindingBytes;
    SIZE_T PfnBytes;
    uint64_t PfnConflictMutationGeneration;
    BOOLEAN Poisoned;
} AGXW_DIRECT_BINDING_RUNTIME, *PAGXW_DIRECT_BINDING_RUNTIME;

static PAGXW_PROCESS AgxwDirectBindingProcessLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    PAGXW_PROCESS process = (PAGXW_PROCESS)ProcessHandle;

    if (Adapter == NULL || process == NULL ||
        process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter ||
        process->DirectBindingGeneration == 0u)
        return NULL;
    return process;
}

static VOID AgxwDirectBindingNoteMutationLocked(PAGXW_PROCESS Process)
{
    if (Process == NULL || Process->DirectBindingMutationGeneration == 0u)
        return;
    if (Process->DirectBindingMutationGeneration == UINT64_MAX) {
        /* Never wrap onto a certificate that may still carry an old epoch. */
        Process->DirectBindingMutationGeneration = 0u;
        return;
    }
    Process->DirectBindingMutationGeneration++;
}

static VOID AgxwDirectBindingNotePfnConflictMutationLocked(
    PAGXW_DIRECT_BINDING_RUNTIME Runtime)
{
    if (Runtime == NULL || Runtime->PfnConflictMutationGeneration == 0u)
        return;
    if (Runtime->PfnConflictMutationGeneration == UINT64_MAX) {
        Runtime->PfnConflictMutationGeneration = 0u;
        return;
    }
    Runtime->PfnConflictMutationGeneration++;
}

_Use_decl_annotations_
uint64_t AgxwDirectBindingMutationGenerationLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    PAGXW_PROCESS process =
        AgxwDirectBindingProcessLocked(Adapter, ProcessHandle);

    if (process == NULL)
        return 0u;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    if (runtime == NULL || runtime->Poisoned)
        return 0u;
    return process->DirectBindingMutationGeneration;
}

_Use_decl_annotations_
uint64_t AgxwDirectBindingPfnConflictGenerationLocked(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;

    if (Adapter == NULL)
        return 0u;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    if (runtime == NULL || runtime->Poisoned)
        return 0u;
    return runtime->PfnConflictMutationGeneration;
}

static VOID AgxwDirectBindingFreeTables(
    struct agxw_direct_binding_registry *Registry,
    SIZE_T BindingBytes, SIZE_T PfnBytes)
{
    if (Registry == NULL)
        return;
    if (Registry->bindings != NULL) {
        RtlZeroMemory(Registry->bindings, BindingBytes);
        ExFreePoolWithTag(Registry->bindings, AGXW_DIRECT_BINDING_TABLE_TAG);
    }
    if (Registry->pfns != NULL) {
        RtlZeroMemory(Registry->pfns, PfnBytes);
        ExFreePoolWithTag(Registry->pfns, AGXW_DIRECT_BINDING_TABLE_TAG);
    }
    RtlZeroMemory(Registry, sizeof(*Registry));
}

static NTSTATUS AgxwDirectBindingAllocateTables(
    uint32_t BindingCapacity,
    struct agxw_direct_binding_registry *Registry,
    SIZE_T *BindingBytes, SIZE_T *PfnBytes)
{
    struct agxw_direct_binding_entry *bindings;
    struct agxw_direct_pfn_entry *pfns;
    uint32_t pfn_capacity;
    SIZE_T binding_bytes;
    SIZE_T pfn_bytes;

    if (Registry == NULL || BindingBytes == NULL || PfnBytes == NULL ||
        BindingCapacity < AGXW_DIRECT_BINDING_INITIAL_CAPACITY ||
        BindingCapacity > AGXW_DIRECT_BINDING_MAX_CAPACITY ||
        (BindingCapacity & (BindingCapacity - 1u)) != 0u ||
        BindingCapacity > UINT32_MAX / AGXW_DIRECT_BINDING_SUBPAGES)
        return STATUS_INVALID_PARAMETER;
    pfn_capacity = BindingCapacity * AGXW_DIRECT_BINDING_SUBPAGES;
    if ((SIZE_T)BindingCapacity >
            MAXSIZE_T / sizeof(*bindings) ||
        (SIZE_T)pfn_capacity > MAXSIZE_T / sizeof(*pfns))
        return STATUS_INTEGER_OVERFLOW;
    binding_bytes = (SIZE_T)BindingCapacity * sizeof(*bindings);
    pfn_bytes = (SIZE_T)pfn_capacity * sizeof(*pfns);
    bindings = (struct agxw_direct_binding_entry *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, binding_bytes,
        AGXW_DIRECT_BINDING_TABLE_TAG);
    pfns = (struct agxw_direct_pfn_entry *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, pfn_bytes,
        AGXW_DIRECT_BINDING_TABLE_TAG);
    if (bindings == NULL || pfns == NULL) {
        if (bindings != NULL)
            ExFreePoolWithTag(bindings, AGXW_DIRECT_BINDING_TABLE_TAG);
        if (pfns != NULL)
            ExFreePoolWithTag(pfns, AGXW_DIRECT_BINDING_TABLE_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (agxw_direct_binding_registry_init(
            Registry, bindings, BindingCapacity,
            pfns, pfn_capacity) != AGXW_DIRECT_BINDING_OK) {
        ExFreePoolWithTag(bindings, AGXW_DIRECT_BINDING_TABLE_TAG);
        ExFreePoolWithTag(pfns, AGXW_DIRECT_BINDING_TABLE_TAG);
        return STATUS_INVALID_DEVICE_STATE;
    }
    *BindingBytes = binding_bytes;
    *PfnBytes = pfn_bytes;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwDirectBindingEnsureLocked(
    PAGXW_ADAPTER Adapter, uint32_t AdditionalBindings,
    PAGXW_DIRECT_BINDING_RUNTIME *OutRuntime)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    uint32_t required;
    uint32_t capacity;

    if (OutRuntime != NULL)
        *OutRuntime = NULL;
    if (Adapter == NULL || OutRuntime == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    if (runtime == NULL) {
        NTSTATUS status;

        runtime = (PAGXW_DIRECT_BINDING_RUNTIME)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*runtime),
            AGXW_DIRECT_BINDING_RUNTIME_TAG);
        if (runtime == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        RtlZeroMemory(runtime, sizeof(*runtime));
        runtime->PfnConflictMutationGeneration = 1u;
        status = AgxwDirectBindingAllocateTables(
            AGXW_DIRECT_BINDING_INITIAL_CAPACITY,
            &runtime->Registry, &runtime->BindingBytes,
            &runtime->PfnBytes);
        if (!NT_SUCCESS(status)) {
            ExFreePoolWithTag(runtime, AGXW_DIRECT_BINDING_RUNTIME_TAG);
            return status;
        }
        Adapter->DirectBindingRegistry = runtime;
    }
    if (runtime->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (AdditionalBindings > UINT32_MAX - runtime->Registry.binding_live)
        return STATUS_INTEGER_OVERFLOW;
    required = runtime->Registry.binding_live + AdditionalBindings;
    capacity = runtime->Registry.binding_capacity;
    while ((uint64_t)required * 10u >= (uint64_t)capacity * 7u) {
        if (capacity >= AGXW_DIRECT_BINDING_MAX_CAPACITY)
            return STATUS_INSUFFICIENT_RESOURCES;
        capacity *= 2u;
    }
    if (capacity != runtime->Registry.binding_capacity ||
        runtime->Registry.binding_tombstones >
            runtime->Registry.binding_live) {
        struct agxw_direct_binding_registry replacement;
        SIZE_T binding_bytes = 0u;
        SIZE_T pfn_bytes = 0u;
        NTSTATUS status = AgxwDirectBindingAllocateTables(
            capacity, &replacement, &binding_bytes, &pfn_bytes);

        if (!NT_SUCCESS(status))
            return status;
        if (agxw_direct_binding_registry_rehash(
                &replacement, &runtime->Registry) !=
            AGXW_DIRECT_BINDING_OK) {
            AgxwDirectBindingFreeTables(
                &replacement, binding_bytes, pfn_bytes);
            runtime->Poisoned = TRUE;
            return STATUS_INVALID_DEVICE_STATE;
        }
        AgxwDirectBindingFreeTables(
            &runtime->Registry, runtime->BindingBytes,
            runtime->PfnBytes);
        runtime->Registry = replacement;
        runtime->BindingBytes = binding_bytes;
        runtime->PfnBytes = pfn_bytes;
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingRegistryGrowths);
    }
    *OutRuntime = runtime;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDirectBindingRelease(PAGXW_ADAPTER Adapter)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;

    if (Adapter == NULL)
        return;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    Adapter->DirectBindingRegistry = NULL;
    if (runtime == NULL)
        return;
    AgxwDirectBindingFreeTables(
        &runtime->Registry, runtime->BindingBytes, runtime->PfnBytes);
    RtlZeroMemory(runtime, sizeof(*runtime));
    ExFreePoolWithTag(runtime, AGXW_DIRECT_BINDING_RUNTIME_TAG);
}

static struct agxw_direct_binding_key AgxwDirectBindingKey(
    const AGXW_PROCESS *Process, uint64_t GpuVa)
{
    struct agxw_direct_binding_key key;

    key.process_cookie = (uintptr_t)Process;
    key.process_generation = Process->DirectBindingGeneration;
    key.gpu_va = GpuVa & ~(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    return key;
}

_Use_decl_annotations_
VOID AgxwDirectBindingApplyPageTableUpdateLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    HANDLE AllocationHandle, uint64_t FirstGpuVa,
    const uint64_t *EncodedPtes, uint32_t PageCount)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    PAGXW_PROCESS process;
    uintptr_t allocation_cookie = 0u;
    uint64_t allocation_generation = 0u;
    enum agxw_direct_cache_class cache_class =
        AGXW_DIRECT_CACHE_UNKNOWN;
    BOOLEAN allocation_known;
    uint64_t paging_twin_physical = 0u;
    BOOLEAN paging_twin_known;
    NTSTATUS ensure_status;
    uint32_t page;

    if (Adapter == NULL || ProcessHandle == NULL || EncodedPtes == NULL ||
        PageCount == 0u || FirstGpuVa == 0u ||
        (FirstGpuVa & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        PageCount > (UINT64_MAX - FirstGpuVa) /
                        AGXW_DIRECT_BINDING_PAGE_SIZE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    process = AgxwDirectBindingProcessLocked(Adapter, ProcessHandle);
    if (process == NULL)
        return;
    allocation_known = AgxwGetAllocationBindingIdentityLocked(
        Adapter, AllocationHandle, &allocation_cookie,
        &allocation_generation, &cache_class);
    paging_twin_known = !allocation_known &&
        AgxwProcessPagingDmaTwinLocked(
            Adapter, ProcessHandle, &paging_twin_physical);
    ensure_status = AgxwDirectBindingEnsureLocked(
        Adapter, allocation_known || paging_twin_known ? PageCount : 0u,
        &runtime);
    if (!NT_SUCCESS(ensure_status)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingRegistryPublishFailures);
        return;
    }
    for (page = 0u; page < PageCount; page++) {
        struct agxw_direct_binding_key key = AgxwDirectBindingKey(
            process, FirstGpuVa +
                         (uint64_t)page * AGXW_DIRECT_BINDING_PAGE_SIZE);
        struct ntasi_agx_uat_prot protection;
        uint64_t physical = 0u;
        BOOLEAN direct = FALSE;
        BOOLEAN conflict_mutation = FALSE;
        int result;

        if ((allocation_known || paging_twin_known) &&
            ntasi_agx_uat_pte_valid_page(EncodedPtes[page]) &&
            ntasi_agx_uat_pte_decode(
                &ntasi_agx_uat_params_g13g14, EncodedPtes[page],
                &physical, &protection) == NTASI_AGX_UAT_OK) {
            if (allocation_known) {
                PAGXW_ALLOCATION owner = NULL;
                SIZE_T owner_page = 0u;

                direct = AgxwLookupAllocationShadowPhysicalLocked(
                             Adapter, physical, &owner, &owner_page) ==
                         STATUS_NOT_FOUND;
            } else {
                direct = physical >= paging_twin_physical &&
                    physical - paging_twin_physical <
                        AGXW_WDDM_LARGE_PAGE_SIZE;
            }
        }
        if (!direct) {
            result = agxw_direct_binding_registry_key_conflicts(
                &runtime->Registry, &key);
            if (result < 0) {
                runtime->Poisoned = TRUE;
                return;
            }
            conflict_mutation = result == 1;
            result = agxw_direct_binding_registry_remove(
                &runtime->Registry, &key);
            if (result == AGXW_DIRECT_BINDING_OK) {
                AgxwDirectBindingNoteMutationLocked(process);
                if (conflict_mutation)
                    AgxwDirectBindingNotePfnConflictMutationLocked(runtime);
                if (AgxwDiagnosticsCountersEnabled(Adapter))
                    (VOID)InterlockedIncrement64(
                        &Adapter->DirectBindingRegistryRemovePages);
            }
            continue;
        }
        result = agxw_direct_binding_registry_key_conflicts(
            &runtime->Registry, &key);
        if (result < 0) {
            runtime->Poisoned = TRUE;
            return;
        }
        conflict_mutation = result == 1;
        result = agxw_direct_binding_registry_pfn_conflicts(
            &runtime->Registry, physical,
            allocation_known ? cache_class
                             : AGXW_DIRECT_CACHE_WRITEBACK);
        if (result < 0) {
            runtime->Poisoned = TRUE;
            return;
        }
        conflict_mutation = conflict_mutation || result == 1;
        result = agxw_direct_binding_registry_publish(
            &runtime->Registry, &key,
            allocation_known ? allocation_cookie : (uintptr_t)process,
            allocation_known ? allocation_generation
                             : process->DirectBindingGeneration,
            physical,
            allocation_known ? cache_class
                             : AGXW_DIRECT_CACHE_WRITEBACK,
            NULL);
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            if (result == AGXW_DIRECT_BINDING_OK)
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingRegistryPublishPages);
            else
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingRegistryPublishFailures);
        }
        if (result != AGXW_DIRECT_BINDING_OK) {
            runtime->Poisoned = TRUE;
            return;
        }
        AgxwDirectBindingNoteMutationLocked(process);
        if (conflict_mutation)
            AgxwDirectBindingNotePfnConflictMutationLocked(runtime);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwDirectBindingApplyKmdMapLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    uint64_t DeviceAddress, const uint64_t *PhysicalPages,
    SIZE_T PageCount, enum agxw_direct_cache_class CacheClass,
    uintptr_t OwnerCookie, uint64_t OwnerGeneration)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    PAGXW_PROCESS process;
    SIZE_T page;
    NTSTATUS status;

    if (Adapter == NULL || ProcessHandle == NULL || PhysicalPages == NULL ||
        PageCount == 0u || PageCount > UINT32_MAX || DeviceAddress == 0u ||
        (DeviceAddress & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        PageCount > (UINT64_MAX - DeviceAddress) /
                        AGXW_DIRECT_BINDING_PAGE_SIZE ||
        CacheClass < AGXW_DIRECT_CACHE_WRITEBACK ||
        CacheClass > AGXW_DIRECT_CACHE_WRITECOMBINED ||
        OwnerCookie == (uintptr_t)0u || OwnerGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    process = AgxwDirectBindingProcessLocked(Adapter, ProcessHandle);
    if (process == NULL)
        return STATUS_INVALID_HANDLE;
    status = AgxwDirectBindingEnsureLocked(
        Adapter, (uint32_t)PageCount, &runtime);
    if (!NT_SUCCESS(status))
        return status;
    for (page = 0u; page < PageCount; page++) {
        struct agxw_direct_binding_key key = AgxwDirectBindingKey(
            process, DeviceAddress +
                         (uint64_t)page * AGXW_DIRECT_BINDING_PAGE_SIZE);
        int old_conflict = agxw_direct_binding_registry_key_conflicts(
            &runtime->Registry, &key);
        int new_conflict = agxw_direct_binding_registry_pfn_conflicts(
            &runtime->Registry, PhysicalPages[page], CacheClass);
        int result;

        if (old_conflict < 0 || new_conflict < 0) {
            runtime->Poisoned = TRUE;
            return STATUS_INVALID_DEVICE_STATE;
        }
        result = agxw_direct_binding_registry_publish(
            &runtime->Registry, &key, OwnerCookie, OwnerGeneration,
            PhysicalPages[page], CacheClass, NULL);

        if (result != AGXW_DIRECT_BINDING_OK) {
            runtime->Poisoned = TRUE;
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingRegistryPublishFailures);
            return STATUS_INVALID_DEVICE_STATE;
        }
        AgxwDirectBindingNoteMutationLocked(process);
        if (old_conflict == 1 || new_conflict == 1)
            AgxwDirectBindingNotePfnConflictMutationLocked(runtime);
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingRegistryPublishPages);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDirectBindingRemoveRangeLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    uint64_t DeviceAddress, SIZE_T PageCount)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    PAGXW_PROCESS process;
    SIZE_T page;

    if (Adapter == NULL || ProcessHandle == NULL || DeviceAddress == 0u ||
        PageCount == 0u ||
        (DeviceAddress & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        PageCount > (UINT64_MAX - DeviceAddress) /
                        AGXW_DIRECT_BINDING_PAGE_SIZE)
        return;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    process = AgxwDirectBindingProcessLocked(Adapter, ProcessHandle);
    if (runtime == NULL || runtime->Poisoned || process == NULL)
        return;
    for (page = 0u; page < PageCount; page++) {
        struct agxw_direct_binding_key key = AgxwDirectBindingKey(
            process, DeviceAddress +
                         (uint64_t)page * AGXW_DIRECT_BINDING_PAGE_SIZE);
        int conflict = agxw_direct_binding_registry_key_conflicts(
            &runtime->Registry, &key);

        if (conflict < 0) {
            runtime->Poisoned = TRUE;
            return;
        }

        if (agxw_direct_binding_registry_remove(
                &runtime->Registry, &key) == AGXW_DIRECT_BINDING_OK) {
            AgxwDirectBindingNoteMutationLocked(process);
            if (conflict == 1)
                AgxwDirectBindingNotePfnConflictMutationLocked(runtime);
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingRegistryRemovePages);
        }
    }
}

_Use_decl_annotations_
VOID AgxwDirectBindingRemoveProcessLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    PAGXW_PROCESS process;
    BOOLEAN conflict_mutation = FALSE;
    uint32_t removed;

    if (Adapter == NULL)
        return;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    process = AgxwDirectBindingProcessLocked(Adapter, ProcessHandle);
    if (runtime == NULL || process == NULL)
        return;
    {
        uint32_t slot;

        for (slot = 0u; slot < runtime->Registry.binding_capacity; slot++) {
            const struct agxw_direct_binding_entry *entry =
                &runtime->Registry.bindings[slot];
            int conflict;

            if (entry->state != AGXW_DIRECT_BINDING_SLOT_LIVE ||
                entry->key.process_cookie != (uintptr_t)process ||
                entry->key.process_generation !=
                    process->DirectBindingGeneration)
                continue;
            conflict = agxw_direct_binding_registry_pfn_conflicts(
                &runtime->Registry, entry->physical_address,
                (enum agxw_direct_cache_class)entry->cache_class);
            if (conflict < 0)
                runtime->Poisoned = TRUE;
            else if (conflict == 1)
                conflict_mutation = TRUE;
        }
    }
    removed = agxw_direct_binding_registry_remove_process(
        &runtime->Registry, (uintptr_t)process,
        process->DirectBindingGeneration);
    if (removed != 0u && conflict_mutation)
        AgxwDirectBindingNotePfnConflictMutationLocked(runtime);
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (VOID)InterlockedExchangeAdd64(
            &Adapter->DirectBindingRegistryRemovePages,
            (LONG64)removed);
}

_Use_decl_annotations_
VOID AgxwDirectBindingRemoveAllocationLocked(
    PAGXW_ADAPTER Adapter, uintptr_t AllocationCookie,
    uint64_t AllocationGeneration)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    BOOLEAN conflict_mutation = FALSE;
    uint32_t removed;

    if (Adapter == NULL || AllocationCookie == (uintptr_t)0u ||
        AllocationGeneration == 0u)
        return;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    if (runtime == NULL)
        return;
    {
        uint32_t slot;

        /* Allocation retirement can happen after VidMm withdrew its runtime
         * handle. Invalidate every process certificate that named one of its
         * bindings before removing the registry entries. DeviceLock keeps
         * each process cookie live for the complete scan. */
        for (slot = 0u; slot < runtime->Registry.binding_capacity; slot++) {
            const struct agxw_direct_binding_entry *entry =
                &runtime->Registry.bindings[slot];
            PAGXW_PROCESS process;

            if (entry->state != AGXW_DIRECT_BINDING_SLOT_LIVE ||
                entry->allocation_cookie != AllocationCookie ||
                entry->allocation_generation != AllocationGeneration)
                continue;
            {
                int conflict = agxw_direct_binding_registry_pfn_conflicts(
                    &runtime->Registry, entry->physical_address,
                    (enum agxw_direct_cache_class)entry->cache_class);

                if (conflict < 0)
                    runtime->Poisoned = TRUE;
                else if (conflict == 1)
                    conflict_mutation = TRUE;
            }
            process = AgxwDirectBindingProcessLocked(
                Adapter, (HANDLE)entry->key.process_cookie);
            if (process != NULL &&
                process->DirectBindingGeneration ==
                    entry->key.process_generation)
                AgxwDirectBindingNoteMutationLocked(process);
        }
    }
    removed = agxw_direct_binding_registry_remove_allocation(
        &runtime->Registry, AllocationCookie, AllocationGeneration);
    if (removed != 0u && conflict_mutation)
        AgxwDirectBindingNotePfnConflictMutationLocked(runtime);
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (VOID)InterlockedExchangeAdd64(
            &Adapter->DirectBindingRegistryRemovePages,
            (LONG64)removed);
}

_Use_decl_annotations_
NTSTATUS AgxwDirectBindingClassifyLocked(
    PAGXW_ADAPTER Adapter, uint32_t VmId,
    uint64_t GpuVa, uint64_t PhysicalAddress,
    enum agxw_direct_cache_class *CacheClass)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    PAGXW_DEVICE device;
    PAGXW_PROCESS process;
    struct agxw_direct_binding_key key;
    uintptr_t owner_cookie = (uintptr_t)0u;
    uint64_t owner_generation = 0u;
    int result;

    if (CacheClass != NULL)
        *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
    if (Adapter == NULL || CacheClass == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT || GpuVa == 0u ||
        PhysicalAddress == 0u ||
        (GpuVa & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        (PhysicalAddress & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_PARAMETER;
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (VOID)InterlockedIncrement64(&Adapter->DirectBindingLookupPages);
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    device = Adapter->UserDevices[VmId];
    if (runtime == NULL || runtime->Poisoned || device == NULL ||
        device->Magic != AGXW_DEVICE_MAGIC || device->Adapter != Adapter ||
        device->KmdProcess == NULL) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingLookupMissing);
        return STATUS_NOT_FOUND;
    }
    process = AgxwDirectBindingProcessLocked(Adapter, device->KmdProcess);
    if (process == NULL)
        return STATUS_INVALID_HANDLE;
    key = AgxwDirectBindingKey(process, GpuVa);
    result = agxw_direct_binding_registry_lookup(
        &runtime->Registry, &key,
        PhysicalAddress & ~(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u),
        CacheClass, NULL, &owner_cookie, &owner_generation);
    if (result == AGXW_DIRECT_BINDING_OK) {
        if (owner_cookie == (uintptr_t)device->UserUatState) {
            if (owner_generation != process->DirectBindingGeneration ||
                *CacheClass != AGXW_DIRECT_CACHE_WRITEBACK)
                result = AGXW_DIRECT_BINDING_STALE;
        } else if (owner_cookie == (uintptr_t)process) {
            uint64_t twin_physical = 0u;

            if (owner_generation != process->DirectBindingGeneration ||
                *CacheClass != AGXW_DIRECT_CACHE_WRITEBACK ||
                !AgxwProcessPagingDmaTwinLocked(
                    Adapter, process, &twin_physical) ||
                PhysicalAddress < twin_physical ||
                PhysicalAddress - twin_physical >=
                    AGXW_WDDM_LARGE_PAGE_SIZE)
                result = AGXW_DIRECT_BINDING_STALE;
        } else {
            uintptr_t live_cookie = (uintptr_t)0u;
            uint64_t live_generation = 0u;
            enum agxw_direct_cache_class live_class =
                AGXW_DIRECT_CACHE_UNKNOWN;

            if (!AgxwGetAllocationBindingIdentityLocked(
                    Adapter, (HANDLE)owner_cookie, &live_cookie,
                    &live_generation, &live_class) ||
                live_cookie != owner_cookie ||
                live_generation != owner_generation ||
                live_class != *CacheClass)
                result = AGXW_DIRECT_BINDING_STALE;
        }
        if (result != AGXW_DIRECT_BINDING_OK)
            *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
    }
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        volatile LONG64 *counter;

        if (result == AGXW_DIRECT_BINDING_OK &&
            *CacheClass == AGXW_DIRECT_CACHE_WRITEBACK)
            counter = &Adapter->DirectBindingLookupWriteback;
        else if (result == AGXW_DIRECT_BINDING_OK &&
                 *CacheClass == AGXW_DIRECT_CACHE_WRITECOMBINED)
            counter = &Adapter->DirectBindingLookupWriteCombined;
        else if (result == AGXW_DIRECT_BINDING_NOT_FOUND)
            counter = &Adapter->DirectBindingLookupMissing;
        else if (result == AGXW_DIRECT_BINDING_CONFLICT)
            counter = &Adapter->DirectBindingLookupConflicts;
        else
            counter = &Adapter->DirectBindingLookupStale;
        (VOID)InterlockedIncrement64(counter);
    }
    switch (result) {
    case AGXW_DIRECT_BINDING_OK:
        return STATUS_SUCCESS;
    case AGXW_DIRECT_BINDING_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case AGXW_DIRECT_BINDING_CONFLICT:
        /* STATUS_CONFLICTING_ADDRESSES means an optional USC VA was unmapped
         * to the submit wrappers. A cache-class conflict is never optional. */
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_DIRECT_BINDING_STALE:
    default:
        return STATUS_RETRY;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwDirectBindingResolveAllocationLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    HANDLE AllocationHandle, uint64_t GpuVa,
    uint64_t *PhysicalAddress,
    enum agxw_direct_cache_class *CacheClass)
{
    PAGXW_DIRECT_BINDING_RUNTIME runtime;
    PAGXW_PROCESS process;
    struct agxw_direct_binding_key key;
    uintptr_t expected_cookie = (uintptr_t)0u;
    uint64_t expected_generation = 0u;
    enum agxw_direct_cache_class expected_class =
        AGXW_DIRECT_CACHE_UNKNOWN;
    uintptr_t owner_cookie = (uintptr_t)0u;
    uint64_t owner_generation = 0u;
    int result;

    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (CacheClass != NULL)
        *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
    if (Adapter == NULL || ProcessHandle == NULL ||
        AllocationHandle == NULL || GpuVa == 0u ||
        (GpuVa & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        PhysicalAddress == NULL || CacheClass == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    runtime = (PAGXW_DIRECT_BINDING_RUNTIME)Adapter->DirectBindingRegistry;
    process = AgxwDirectBindingProcessLocked(Adapter, ProcessHandle);
    if (runtime == NULL || runtime->Poisoned)
        return STATUS_NOT_FOUND;
    if (process == NULL)
        return STATUS_INVALID_HANDLE;
    if (!AgxwGetAllocationBindingIdentityLocked(
            Adapter, AllocationHandle, &expected_cookie,
            &expected_generation, &expected_class))
        return STATUS_INVALID_HANDLE;
    key = AgxwDirectBindingKey(process, GpuVa);
    result = agxw_direct_binding_registry_lookup_key(
        &runtime->Registry, &key, PhysicalAddress, CacheClass,
        NULL, &owner_cookie, &owner_generation);
    if (result == AGXW_DIRECT_BINDING_OK &&
        (owner_cookie != expected_cookie ||
         owner_generation != expected_generation ||
         *CacheClass != expected_class)) {
        *PhysicalAddress = 0u;
        *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
        result = AGXW_DIRECT_BINDING_STALE;
    }
    switch (result) {
    case AGXW_DIRECT_BINDING_OK:
        return STATUS_SUCCESS;
    case AGXW_DIRECT_BINDING_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case AGXW_DIRECT_BINDING_CONFLICT:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_DIRECT_BINDING_STALE:
    default:
        return STATUS_RETRY;
    }
}
