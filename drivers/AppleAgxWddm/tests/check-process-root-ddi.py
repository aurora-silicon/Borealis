#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Structural gates for process identity and VidMm-root ownership."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text()
DEVICE = (ROOT / "km" / "AppleAgxWddmDevice.c").read_text()
PAGING = (ROOT / "km" / "AppleAgxWddmPaging.c").read_text()
PROCESS = (ROOT / "km" / "AppleAgxWddmProcess.c").read_text()
CONTEXT = (ROOT / "km" / "AppleAgxWddmContext.c").read_text()
CONTEXT_CORE = (ROOT / "core" / "agxw_context.c").read_text()
CONTEXT_TEST = (ROOT / "tests" / "AgxwContextTests.c").read_text()
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text()
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text()
CONTRACT = (ROOT / "core" / "agxw_contract.h").read_text()
PROBE = (ROOT / "tools" / "agxw-memory-probe.c").read_text()
UAT = (ROOT / "core" / "agxw_uat_backend.c").read_text()
KM_UAT = (ROOT / "km" / "AppleAgxWddmUat.c").read_text()
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text()


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"process-root-ddi: FAIL: {message}")


for name in (
    "CreateProcess",
    "DestroyProcess",
    "GetRootPageTableSize",
    "SetRootPageTable",
):
    require(f"init.DxgkDdi{name} = Agxw{name};" in DRIVER,
            f"{name} is not registered")

require("pArgs->NumPasid != 1u" in PROCESS and
        "pArgs->pPasid != NULL ? pArgs->pPasid[0] : 0u" in PROCESS and
        "pArgs->NumPasid != 1u || pArgs->pPasid == NULL" not in PROCESS,
        "single-adapter implicit-PASID identity is not pinned")
require("AgxwProcessFindLocked" in PROCESS and
        "if ((HANDLE)process == ProcessHandle)" in PROCESS,
        "opaque process handles are dereferenced before list validation")
require("*SystemProcessOwner = (process->Flags & 0x1u) != 0u" in PROCESS and
        "SystemProcessOwner == SystemDevice" not in PROCESS and
        "SystemProcessOwner != SystemDevice" not in PROCESS,
        "system-process ownership is not captured independently of device kind")
require("slot->description.process_cookie" in PROCESS and
        "return STATUS_DEVICE_BUSY;" in PROCESS,
        "DestroyProcess can free a live VM process_cookie")
require("ULONG PagingDmaContextReferences;" in HEADER and
        "PVOID PagingDmaTwinCpuAddress;" in HEADER and
        "PHYSICAL_ADDRESS PagingDmaTwinPhysicalAddress;" in HEADER and
        "AgxwProcessPagingDmaContextReferenceLocked(" in PROCESS and
        "AgxwProcessPagingDmaContextDereferenceLocked(" in PROCESS and
        "AgxwProcessPagingDmaTwinLocked(" in PROCESS and
        "process->PagingDmaContextReferences != 0u" in PROCESS and
        "AgxwAllocatePagingDmaTwin(" in PROCESS and
        "AgxwFreePagingDmaTwin(" in PROCESS,
        "kernel paging-DMA context ownership is not process-scoped or leak-checked")
process_twin = PROCESS[PROCESS.index("BOOLEAN AgxwProcessPagingDmaTwinLocked"):
                          PROCESS.index("HANDLE AgxwProcessOwnerPidLocked")]
require("process->PagingDmaContextReferences == 0u" not in process_twin and
        "process->PagingDmaTwinCpuAddress == NULL" in process_twin,
        "pre-CreateContext paging DMA admission still depends on callback ordering")
destroy_process = PROCESS[PROCESS.index("NTSTATUS AgxwDestroyProcess"):
                          PROCESS.index("SIZE_T AgxwGetRootPageTableSize")]
require("AgxwReleasePageTableShadowsForProcessLocked(" in destroy_process and
        destroy_process.index("slot->description.process_cookie") <
        destroy_process.index("AgxwReleasePageTableShadowsForProcessLocked(") <
        destroy_process.index("process->Magic = 0u;"),
        "DestroyProcess does not retire table twins after VM checks and before free")
require("AgxwProcessRootSnapshotLocked(" in PROCESS and
        "process->RootPhysicalAddress" in PROCESS and
        "process->RootEntries != expected_entries" in PROCESS,
        "a later device cannot safely adopt its process GPU-VA root")
require("AgxwPageTableRootPreflightLocked(" in PAGING and
        "AgxwPageTableRootCommitLocked(" in PAGING and
        "Update->PageTableLevel == 2u" in PAGING and
        "table_shadow->HardwarePhysicalAddress.QuadPart" in PAGING and
        PAGING.index("AgxwPageTableRootPreflightLocked(") <
        PAGING.index("AgxwPageTableRootCommitLocked("),
        "the CPU_VIRTUAL root update does not publish its AGX hardware twin")
require("AgxwEnsureUserUatConfiguredLocked(Device)" in QUEUE and
        "agxw_uat_backend_context_set_root(" in KM_UAT and
        "AgxwProcessRootSnapshotLocked(" in KM_UAT,
        "queue creation does not bind a later D3DKMT device to the process root")
ensure_start = KM_UAT.index("NTSTATUS AgxwEnsureUserUatConfiguredLocked")
ensure_uat = KM_UAT[
    ensure_start:
    KM_UAT.index("static NTSTATUS AgxwUserUatStatus", ensure_start)
]
require("state->Configured)\n        return STATUS_SUCCESS;" not in ensure_uat and
        "state->RootPhysicalAddress == process_root" in ensure_uat and
        "context.root.physical_address == process_root" in ensure_uat and
        "context.root_owned == 0u" in ensure_uat and
        ensure_uat.index("AgxwProcessRootSnapshotLocked(") <
        ensure_uat.index("return STATUS_SUCCESS;") <
        ensure_uat.index("agxw_uat_backend_context_set_root("),
        "a configured mapper can submit against a replaced process root")
require("AgxwFindProcessUserUatStateLocked(" in KM_UAT and
        "candidate->KmdProcess != Device->KmdProcess" in KM_UAT and
        "candidate->UserUatState == NULL" in KM_UAT and
        "device->UserUatState = shared_state;" in KM_UAT and
        "shared_state->ReferenceCount++;" in KM_UAT,
        "sibling devices do not share one mapper per process-root generation")
user_sync = KM_UAT[KM_UAT.index("static VOID AgxwUserUatSync"):
                   KM_UAT.index("static int32_t AgxwUserUatResolvePage")]
require("for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++)" in
        user_sync and
        "context.root.physical_address == state->RootPhysicalAddress" in
        user_sync and
        "asid_mask |= UINT64_C(1) << vm_id;" in user_sync and
        "AgxwUatTlbiAsidInstruction(vm_id);" in user_sync and
        user_sync.index("__dsb(_ARM64_BARRIER_SY);") <
        user_sync.index("AgxwUatTlbiAsidInstruction(vm_id);") <
        user_sync.rindex("__dsb(_ARM64_BARRIER_SY);") <
        user_sync.index("__isb(_ARM64_BARRIER_SY);"),
        "a process-root heap mutation does not invalidate every alias ASID")
require("candidate->KmdProcess != Device->KmdProcess" in QUEUE and
        "candidate->Pasid != Device->Pasid" in QUEUE and
        "candidate->Device->UserUatState != Device->UserUatState" not in
        QUEUE and
        "state->VmHeaps[Device->VmId] = candidate;" in QUEUE and
        "candidate->AliasCount++;" in QUEUE and
        "runtime->Device = replacement;" in QUEUE,
        "sibling root generations do not share one process DVA allocator")
require("AgxwQueueVmHeapBlockMapAllGenerationsLocked(" in QUEUE and
        "AgxwQueueVmHeapBlockUnmapAllGenerationsLocked(" in QUEUE and
        "AgxwQueueVmHeapStateSeenBeforeLocked(" in QUEUE,
        "process-heap block changes are not mirrored once per live root generation")
reconcile = QUEUE[
    QUEUE.index("static NTSTATUS AgxwQueueVmHeapReconcileStateLocked(",
                QUEUE.index("static NTSTATUS AgxwQueueVmHeapBlockUnmapAllGenerationsLocked")):
    QUEUE.index("static NTSTATUS AgxwQueueFindProcessVmRuntimeLocked")
]
require("AgxwUserUatStateNeedsQueueReconcileLocked(State)" in reconcile and
        "AgxwUserUatStateReconcilePagesLocked(" in reconcile and
        "AgxwUserUatStateMarkQueueReconciledLocked(State);" in reconcile and
        "block->Backing.PhysicalPages" in reconcile and
        "block->Backing.PageCount" in reconcile,
        "a VidMm parent replacement can leave owned queue leaves unreachable")
require("AgxwNoteUserUatProcessPageTableMutationLocked(" in PAGING and
        "if (Update->hProcess != NULL)" in PAGING and
        "PageTableMutationGeneration" in KM_UAT and
        "QueueReconciledGeneration" in KM_UAT,
        "parent-table commits do not invalidate the queue mapping proof")
provision = QUEUE[QUEUE.index("static NTSTATUS AgxwQueueVmHeapProvisionLocked"):
                  QUEUE.index("static NTSTATUS AgxwQueueVmHeapResolveLocked")]
require("AgxwQueueVmHeapBlockMapAllGenerationsLocked(" in provision and
        "AgxwQueueVmHeapBlockUnmapAllGenerationsLocked(" in provision and
        "if (Runtime->Poisoned)" in provision and
        "block->Mapped = TRUE;" in provision,
        "new process-heap backing lacks transactional generation rollback")
map_generation = QUEUE[
    QUEUE.index("NTSTATUS AgxwQueueMapProcessRootGenerationLocked"):
    QUEUE.index("NTSTATUS AgxwQueueUnmapProcessRootGenerationLocked")
]
unmap_generation = QUEUE[
    QUEUE.index("NTSTATUS AgxwQueueUnmapProcessRootGenerationLocked"):
    QUEUE.index("static NTSTATUS AgxwQueueVmHeapProvisionLocked")
]
require("AgxwUserUatStateMapPagesLocked(" in map_generation and
        "AgxwUserUatStateUnmapPagesLocked(" in map_generation and
        "goto rollback;" in map_generation and
        "AgxwUserUatStateUnmapPagesLocked(" in unmap_generation and
        "AgxwUserUatStateMapPagesLocked(" in unmap_generation and
        "goto rollback;" in unmap_generation,
        "root-generation mirror/withdraw operations are not rollback-safe")
migrate = KM_UAT[
    KM_UAT.index("NTSTATUS AgxwConfigureUserUatVmLocked"):
    KM_UAT.index("BOOLEAN AgxwResolveUserUatCpuSpanLocked")
]
require("AgxwConfigureFreshUserUatStateLocked(" in migrate and
        "shared_state->ReferenceCount++;" in migrate and
        "AgxwUnconfigureUserUatStateLocked(state)" in migrate and
        migrate.index("AgxwConfigureFreshUserUatStateLocked(") <
        migrate.index("state->ReferenceCount--;") <
        migrate.index("device->UserUatState = target_state;"),
        "SetRoot does not prepare the new mapper before retiring the old generation")
unconfigure = KM_UAT[
    KM_UAT.index("static NTSTATUS AgxwUnconfigureUserUatStateLocked"):
    KM_UAT.index("static NTSTATUS AgxwConfigureFreshUserUatStateLocked")
]
require("AgxwQueueUnmapProcessRootGenerationLocked(" in unconfigure and
        "AgxwQueueMapProcessRootGenerationLocked(" in unconfigure and
        unconfigure.index("AgxwQueueUnmapProcessRootGenerationLocked(") <
        unconfigure.index("agxw_kernel_uat_unconfigure(") <
        unconfigure.index("State->Configured = FALSE;"),
        "a retired mapper can outlive or lose its process-heap mirror")
require("vm_device = Adapter->UserDevices[vm_id];" in QUEUE and
        "AgxwQueueVmHeapDestroyLocked(vm_device);" in QUEUE,
        "backend teardown can skip a lower heap alias after detaching a "
        "higher-VM representative")
require("if (Adapter != NULL && Step != 0u)" in QUEUE and
        "QueueCreateFailureStep, 0" not in QUEUE,
        "a successful sibling queue can erase the last queue-create failure")
create_device = DEVICE.index("NTSTATUS AgxwCreateDevice")
require("AgxwProcessDeviceCompatible" in DEVICE and
        DEVICE.index("AgxwDeviceLock(adapter);", create_device) <
        DEVICE.index("AgxwProcessDeviceCompatible", create_device),
        "CreateDevice does not validate process identity at its locked commit")
destroy_device = DEVICE.index("NTSTATUS AgxwDestroyDevice")
destroy_heap = DEVICE.index("AgxwQueueVmHeapDestroyLocked(device)",
                            destroy_device)
destroy_preflight = DEVICE.index("agxw_vm_lookup(", destroy_device)
destroy_uat_preflight = DEVICE.index(
    "AgxwUserUatDeviceCanDestroyLocked(device)", destroy_device)
destroy_uat = DEVICE.index(
    "AgxwDestroyUserUatDeviceLocked(device)", destroy_device)
require(destroy_preflight < destroy_uat_preflight < destroy_heap < destroy_uat and
        "vm_slot.live_references != 0u" in
        DEVICE[destroy_preflight:destroy_heap] and
        "vm_slot.description.runtime_device_cookie" in
        DEVICE[destroy_preflight:destroy_heap] and
        "STATUS_DEVICE_BUSY" in DEVICE[destroy_preflight:destroy_heap],
        "DestroyDevice can irreversibly detach a shared root before its "
        "VM-live-reference busy check")

set_root = PROCESS[PROCESS.index("VOID AgxwSetRootPageTable"):]
set_root_lock = set_root.index("AgxwProcessLock(adapter);")
set_root_resolver = set_root.index("AgxwResolveSetRootContextLocked(")
require(set_root_lock < set_root_resolver and
        "AgxwResolveContextVmId(" not in set_root,
        "SetRoot-specific wrapper resolution is not DeviceLock serialized")
require("pSetPageTable->NumEntries != root_entries" in PROCESS and
        "Address->Padding == 0u" in PROCESS and
        "agxw_root_page_table_address_validate(" in PROCESS and
        "resolved_root & (AGXW_PAGE_SIZE - 1u)" in PROCESS,
        "VidMm root geometry/physical-address validation is incomplete")
require("agxw_uat_backend_context_set_root(" in PROCESS,
        "SetRoot does not publish VidMm's root into the resolved ASID")
require("AgxwResolveHistoricalPageTableRootLocked(" in set_root and
        "resolved_root != desired_root" in set_root and
        "process->RootPhysicalAddress" in set_root and
        "agxw_uat_backend_context_lookup(" in set_root,
        "SetRoot does not require exact live/historical desired-root identity")
require("agxw_uat_backend_context_set_root(\n"
        "        &adapter->UserUat, vm_id, desired_root" in set_root and
        "AgxwConfigureUserUatVmLocked(adapter, vm_id)" in set_root and
        "for (" not in set_root,
        "SetRoot mutates more than the one context VidMm serialized")
require("current_root != desired_root && context.root_owned == 0u" in
        set_root and
        "&adapter->UserUat, vm_id, current_root" in set_root and
        set_root.index("AgxwConfigureUserUatVmLocked(adapter, vm_id)") <
        set_root.index("&adapter->UserUat, vm_id, current_root"),
        "a failed mapper-generation migration does not restore its borrowed root")
require("AGXW_SET_ROOT_STAGE_ENTRY_NOT_READY" in set_root and
        "AGXW_SET_ROOT_DETAIL_ADAPTER_NOT_READY" in set_root and
        "FALSE, FALSE" in set_root and
        "AgxwSetRootFail(" in set_root and
        "AgxwPoisonPaging(Adapter);" in PROCESS,
        "SetRoot cannot distinguish benign teardown from healthy corruption")
resolver_body = CONTEXT[CONTEXT.index("BOOLEAN AgxwResolveSetRootContextLocked"):
                        CONTEXT.index("NTSTATUS AgxwResolveSubmitContextLocked")]
require("AgxwPagingClassifySystemContextLocked(" in resolver_body and
        "AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL" in resolver_body and
        "AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION" in resolver_body,
        "SystemContext SetRoot resolution is not pinned to its live registry")
require("agxw_set_root_context_kind_classify(&shape)" in resolver_body and
        "AGXW_SET_ROOT_CONTEXT_SYSTEM_ROOTLESS" in CONTEXT_CORE and
        "unregistered companion pointer is rejected" in CONTEXT_TEST and
        "exact live GDI internal wrapper owns its device VM" in CONTEXT_TEST,
        "SetRoot wrapper families lack portable adjacent-shape coverage")
require("AGXW_SET_ROOT_CONTEXT_GDI_INTERNAL" in resolver_body and
        "AGXW_SET_ROOT_CONTEXT_INTERNAL" in resolver_body and
        "AGXW_SET_ROOT_CONTEXT_SYSTEM_COMPANION" in resolver_body and
        "AGXW_SET_ROOT_CONTEXT_SYSTEM_ROOTLESS" in resolver_body and
        "Adapter->UserDevices[device->VmId] != device" in resolver_body and
        "vm_slot.description.process_cookie" in resolver_body and
        "vm_slot.description.pasid != device->Pasid" in resolver_body,
        "lightweight SetRoot wrappers do not prove their owning VM identity")
destroy_context = CONTEXT[CONTEXT.index("NTSTATUS AgxwDestroyContext"):
                          CONTEXT.index("BOOLEAN AgxwResolveContextVmId")]
require(destroy_context.index("AgxwContextLock(adapter);") <
        destroy_context.index("AgxwPagingUnregisterSystemContextLocked") <
        destroy_context.index("context->Magic = 0u;") and
        set_root_lock < set_root_resolver,
        "DestroyContext and SetRoot do not serialize wrapper lifetime")
rootless_start = set_root.index("/* The adapter-global SystemDevice")
rootless = set_root[rootless_start:
                    set_root.index("if (root_entries == 0u", rootless_start)]
require("AgxwSetRootTraceTerminal(" in rootless and
        "AGXW_SET_ROOT_DETAIL_SUCCESS_ROOTLESS_SYSTEM" in rootless and
        "AgxwSetRootFail(" not in rootless and
        "AgxwPoisonPaging" not in rootless and
        set_root.index("AGXW_SET_ROOT_DETAIL_SUCCESS_ROOTLESS_SYSTEM") <
        set_root.index("pSetPageTable->NumEntries != root_entries") <
        set_root.index("AgxwRootAddressValid(&pSetPageTable->Address)"),
        "rootless SystemDevice SetRoot callback is not a benign no-op")
require("SetRootCalls" in PROCESS and "SetRootSuccesses" in PROCESS and
        "SetRootFailures" in PROCESS and "SetRootHistoricalMatch" in PROCESS and
        "SetRootBackendResult" in PROCESS and "SetRootMapperStatus" in PROCESS,
        "SetRoot v43 diagnostics omit a causal decision boundary")
for field in (
    "SetRootCalls", "SetRootSuccesses", "SetRootFailures",
    "SetRootLastStage", "SetRootLastDetail", "SetRootContextLow",
    "SetRootSegmentId", "SetRootOffsetLow", "SetRootNumEntries",
    "SetRootVmId", "SetRootProcessLow", "SetRootDesiredLow",
    "SetRootCurrentLow", "SetRootResolvedLow", "SetRootHistoricalMatch",
    "SetRootBackendResult", "SetRootPlatformStatus", "SetRootMapperStatus",
    "SetRootContextKind", "SetRootDeviceLow", "SetRootDeviceHigh",
    "SetRootDeviceFlags",
):
    require(field in HEADER and f"Adapter->{field}" in CAPS,
            f"SetRoot v43 field {field} is not exported append-only")
require("#define AGXW_PAGING_DIAGNOSTICS_VERSION 116u" in CONTRACT and
        "sizeof(struct agxw_paging_diagnostics) == 10360" in CONTRACT and
        "sizeof(AGXW_ADAPTER) == 0x582b8u" in HEADER and
        'printf("SET_ROOT calls=%"' in PROBE and
        '" kind=%" PRIu32 " device=%"' in PROBE and
        "diagnostics.set_root_device_flags" in PROBE,
        "SetRoot v44 ABI/probe decoder is not pinned")
require("backend->ops.publish(" in UAT and
        UAT.index("backend->ops.publish(", UAT.index(
            "int agxw_uat_backend_context_set_root")) <
        UAT.index("context->root.physical_address = root_physical_address"),
        "portable root replacement mutates ownership before publication")

require("AgxwProcessHandleValid(Adapter, Flush->hProcess)" in PAGING and
        "slot->description.process_cookie" in PAGING,
        "FLUSH_TLB is not filtered by its KMD process handle")
flush = PAGING[PAGING.index("static NTSTATUS AgxwFlushTlb"):
               PAGING.index("static NTSTATUS AgxwPagingFailClosed")]
require("agxw_flush_tlb_slot_action(" in flush and
        "AGXW_FLUSH_SLOT_TARGET" in flush and
        "root_physical" in PAGING and
        "AgxwResolveGpuPhysicalAddressLocked" in PAGING,
        "FLUSH_TLB can invalidate an ASID not bound to the exact VidMm root")
require("if (action == AGXW_FLUSH_SLOT_FALLBACK_ALL)" in flush and
        "conservative_all = TRUE;" in flush and
        "observed_live != Adapter->VmTable.live_count" in flush and
        "if (conservative_all)" in flush and
        "index + 1u);" in flush,
        "FLUSH_TLB lacks a bounded all-ASID fallback for ambiguous identity")
paging_ready = PAGING[
    PAGING.index("static BOOLEAN AgxwPagingAdapterReady"):
    PAGING.index("static BOOLEAN AgxwPagingRootAddressValid")
]
build_paging = PAGING[PAGING.index("NTSTATUS AgxwBuildPagingBuffer"):]
require("PagingPoisoned" not in paging_ready and
        "PagingPoisoned" not in build_paging,
        "a SetRoot failure can deadlock VidMm by disabling paging DDIs")

print("process-root-ddi: OK (59 checks)")
