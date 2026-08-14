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
create_device = DEVICE.index("NTSTATUS AgxwCreateDevice")
require("AgxwProcessDeviceCompatible" in DEVICE and
        DEVICE.index("AgxwDeviceLock(adapter);", create_device) <
        DEVICE.index("AgxwProcessDeviceCompatible", create_device),
        "CreateDevice does not validate process identity at its locked commit")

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
require("#define AGXW_PAGING_DIAGNOSTICS_VERSION 48u" in CONTRACT and
        "sizeof(struct agxw_paging_diagnostics) == 7744" in CONTRACT and
        "sizeof(AGXW_ADAPTER) == 0x552c8u" in HEADER and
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

print("process-root-ddi: OK (47 checks)")
