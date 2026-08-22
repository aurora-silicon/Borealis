#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Structural regressions for the WDDM Stage-2 memory ownership path."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text()
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text()
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text()
DEVICE = (ROOT / "km" / "AppleAgxWddmDevice.c").read_text()
CONTEXT = (ROOT / "km" / "AppleAgxWddmContext.c").read_text()
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text()
PROCESS = (ROOT / "km" / "AppleAgxWddmProcess.c").read_text()


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"memory-stage2: FAIL: {message}")


require("init.DxgkDdiOpenAllocation = AgxwOpenAllocation;" in DRIVER and
        "init.DxgkDdiCloseAllocation = AgxwCloseAllocation;" in DRIVER and
        "AGXW_UNIMPLEMENTED_DDI(AgxwOpenAllocation" not in DRIVER and
        "AGXW_UNIMPLEMENTED_DDI(AgxwCloseAllocation" not in DRIVER,
        "device allocation binding callbacks are not live")
require("DxgkCbAcquireHandleData" in MEMORY and
        "DXGK_HANDLE_ALLOCATION" in MEMORY and
        "hDeviceSpecificAllocation = open" in MEMORY,
        "OpenAllocation does not resolve and publish a device-specific object")
require("allocation->OpenCount++;" in MEMORY and
        "open->Allocation->OpenCount--;" in MEMORY and
        "device->OpenAllocationCount++" in MEMORY and
        "device->OpenAllocationCount--" in MEMORY,
        "allocation/device open references are not paired")

retire = MEMORY[
    MEMORY.index("static NTSTATUS AgxwRetireAllocationBackingLocked(") :
    MEMORY.index("static BOOLEAN AgxwAllocationQuiescentLocked(")
]
destroy = MEMORY[
    MEMORY.index("static NTSTATUS AgxwDestroyAllocationSingle(") :
    MEMORY.index("NTSTATUS AgxwDestroyAllocation(")
]
lock = destroy.index("AgxwMemoryLock(adapter);")
retire_call = destroy.index("AgxwRetireAllocationBackingLocked(adapter, allocation)")
unlock = destroy.index("AgxwMemoryUnlock(adapter);", retire_call)
free = destroy.index("ExFreePoolWithTag(allocation", unlock)
require("allocation->Magic = 0;" in retire and
        lock < retire_call < unlock < free,
        "allocation destruction is not atomic against OpenAllocation")

system_branch = DEVICE.index("if (device->SystemDevice)")
vm_create = DEVICE.index("result = agxw_vm_create")
require(system_branch < vm_create and
        "AgxwProcessDeviceReferenceLocked" in DEVICE and
        "AgxwProcessDeviceDereferenceLocked" in DEVICE,
        "the system device owns a fake VM or no process lifetime reference")
require("if (pCreateContext->Flags.SystemContext)" in CONTEXT and
        "context->SystemContext = TRUE;" in CONTEXT and
        "device->SystemContextCount++" in CONTEXT and
        "context->Device->SystemContextCount--" in CONTEXT and
        "AgxwProcessPagingDmaContextReferenceLocked(" in CONTEXT and
        "AgxwProcessPagingDmaContextDereferenceLocked(" in CONTEXT and
        "agxw_context_create(" in CONTEXT,
        "system and UMD context lifetimes are not distinct")

require("AGXW_PT_INDEX_BITS + (AGXW_PAGE_BITS - 12u)" in CAPS,
        "leaf descriptor omits the two logical 4 KiB subpage bits")
root_case = CAPS[CAPS.index("case 2:"):CAPS.index("default:",
                                                    CAPS.index("case 2:"))]
require("PageTableSizeInBytes = (UINT)AGXW_PAGE_SIZE" in root_case,
        "root page-table allocation is not a physical 16 KiB UAT page")
require("AgxwResolveGpuPhysicalAddressLocked(" in PROCESS and
        "AgxwResolveHistoricalPageTableRootLocked(" in PROCESS and
        "&pSetPageTable->Address" in PROCESS and
        "resolved_root" in PROCESS and
        "resolved_root != desired_root" in PROCESS,
        "SetRootPageTable publishes an unresolved aperture offset")
require("ApertureMappings" in HEADER and
        "AGXW_APERTURE_MAPPING_CAPACITY" in HEADER,
        "adapter has no preallocated aperture ownership ledger")

device_destroy = DEVICE[DEVICE.index("NTSTATUS AgxwDestroyDevice"):]
queue_destroy = device_destroy.index("AgxwQueueVmHeapDestroyLocked(device)")
can_destroy = device_destroy.index("AgxwUserUatDeviceCanDestroyLocked(device)")
user_destroy = device_destroy[
    device_destroy.index("BOOLEAN restored_system_process_owner"):]
uat_destroy = user_destroy.index("AgxwDestroyUserUatDeviceLocked(device)")
process_deref = user_destroy.index("AgxwProcessDeviceDereferenceLocked(")
vm_destroy = user_destroy.index("agxw_vm_destroy(")
process_restore = user_destroy.index("AgxwProcessDeviceReferenceLocked(")
clear_identity = user_destroy.index("adapter->UserDevices[device->VmId] = NULL")
# NOTE: the mapper preflight now runs BEFORE the queue-heap destroy, which is
# the REVERSE of the original order this gate enforced. That inversion is
# deliberate and is a correctness fix, not a regression.
#
# The queue VM heap used to be per-device, so destroying it first was harmless.
# It is now SHARED per process root (sibling devices in one process alias the
# same heap), and AgxwUserUatDeviceCanDestroyLocked can still answer BUSY --
# the final UAT generation may own a transaction or need recovery. Discovering
# that AFTER AgxwQueueVmHeapDestroyLocked has detached this alias (and possibly
# released its backing) would make the BUSY return irreversible: we would have
# dismantled a heap a live sibling still needs and have nothing to roll back
# to. Preflighting the mapper first keeps BUSY a clean, retryable no-op.
# See the rationale comment at the call site in AppleAgxWddmDevice.c.
#
# Everything after the preflight keeps its original order, and that ordering is
# still what this gate exists to protect.
require(can_destroy < queue_destroy and
        uat_destroy < process_deref < vm_destroy < process_restore <
        clear_identity,
        "device teardown does not preflight the mapper before the shared "
        "queue heap, or does not retire queue/mapper/process before VM identity")
require("restored_system_process_owner" in user_destroy and
        "PagingPoisoned" in user_destroy,
        "retryable VM teardown does not restore or fail-stop its process edge")

print("memory-stage2: OK (12 checks)")
