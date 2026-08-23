#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin safe teardown of the legacy, non-production donor/adopter ABI."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MEMORY = (ROOT / "km/AppleAgxWddmMemory.c").read_text(encoding="utf-8")
CONTRACT = (ROOT / "core/agxw_contract.h").read_text(encoding="utf-8")
HEADER = (ROOT / "km/AppleAgxWddm.h").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"atomic-scanout-resource: FAIL: {message}")


pair = MEMORY[
    MEMORY.index("static NTSTATUS AgxwCreateAtomicScanoutPair(") :
    MEMORY.index("static VOID AgxwRecordCreateAllocationFailure(")
]
create = MEMORY[
    MEMORY.index("NTSTATUS AgxwCreateAllocation(") :
    MEMORY.index("static NTSTATUS AgxwDescribeAllocationImpl(")
]
open_allocation = MEMORY[
    MEMORY.index("NTSTATUS AgxwOpenAllocation(") :
    MEMORY.index("static NTSTATUS AgxwCloseAllocationSingle(")
]
close_allocation = MEMORY[
    MEMORY.index("NTSTATUS AgxwCloseAllocation(") :
    MEMORY.index("DxgkDdiValidateUpdateAllocationProperty")
]
destroy = MEMORY[MEMORY.index("NTSTATUS AgxwDestroyAllocation(") :]

require("#define AGXW_ATOMIC_SCANOUT_ALLOCATIONS 2u" in CONTRACT,
        "the atomic pair count is not explicit")
require("request->Flags.Resource" in pair and
        "resource_private->allocation_count !=\n            AGXW_ATOMIC_SCANOUT_ALLOCATIONS" in pair,
        "the pair is not one resource containing exactly two allocations")
require("AGXW_ALLOC_SCANOUT_DONOR" in pair and
        "AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING" in pair and
        "primary_private->flags & AGXW_ALLOC_SCANOUT_DONOR" in pair,
        "donor/adopter roles are not validated fail-closed")
require("AGXW_WDDM_LARGE_PAGE_MASK" in pair and
        pair.count("AGXW_WDDM_LARGE_PAGE_MASK") >= 6,
        "the pair does not require equal 64-KiB-rounded allocation sizes")
require(pair.index("donor_request = *request;") <
        pair.index("status = AgxwCreateAllocationImpl(\n        hAdapter, &donor_request") <
        pair.index("primary_request = *request;") <
        pair.index("status = AgxwCreateAllocationImpl(\n        hAdapter, &primary_request"),
        "the donor is not created immediately before its adopter")
require("donor_request.pPrivateDriverData = NULL;" in pair and
        "donor_request.PrivateDriverDataSize = 0u;" in pair and
        "single_private.allocation_count = 1u;" in pair,
        "the two inner creates do not preserve the KMD's validated resource shapes")
require("primary->ContentDonor != donor" in pair and
        "donor->ContentAdopter != primary" in pair and
        "donor_resource->SecondAllocation = primary;" in pair and
        "primary->Resource = donor_resource;" in pair and
        "request->hResource = donor_resource;" in pair,
        "the successful pair is not merged into one KMD resource")
require(pair.index("destroy_list[0] = primary;") <
        pair.index("destroy_list[0] = donor;"),
        "pair rollback can retire the donor before the adopter")
require(create.count("AgxwCreateAtomicScanoutPair(") == 2 and
        "BOOLEAN atomic_request;" in create and
        "status = atomic_request" in create,
        "initial create and bounded resource retry do not share the atomic route")
require("AGXW_ATOMIC_ALLOCATION_TRACE_ENTRY" in HEADER and
        "AGXW_ATOMIC_ALLOCATION_TRACE_RETRY" in HEADER and
        "AGXW_ATOMIC_ALLOCATION_TRACE_EXIT" in HEADER and
        "sizeof(struct agxw_atomic_allocation_trace) == 80u" in HEADER and
        create.count("AgxwWriteAtomicAllocationTrace(") == 3,
        "atomic entry/retry/exit evidence is not independently persistent")
require("AgxwOpenAllocationImpl(hDevice, &one)" in open_allocation and
        "AgxwCloseAllocation(hDevice, &close)" in open_allocation and
        "AgxwCloseAllocationSingle(hDevice, &one)" in close_allocation,
        "open/close do not cover both allocations with rollback")
require("Retire the adopter before the donor" in destroy and
        destroy.index("ordered[0] = second;") <
        destroy.index("AgxwDestroyAllocationSingle(hAdapter, &one)") <
        destroy.index("one.Flags.DestroyResource = 1u;"),
        "resource destroy does not retire adopter, donor, then resource")

print("atomic-scanout-resource: OK (legacy-only donor/adopter teardown)")
