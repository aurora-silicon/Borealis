#!/usr/bin/env python3
"""Pin the WDDM 2.0 primary-allocation and queued-flip capability pair."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
PROBE = (ROOT / "km" / "AppleAgxWddmProbe.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"display-caps-contract: FAIL: {message}")


start = CAPS.index("static NTSTATUS AgxwQueryDriverCaps")
end = CAPS.index("static NTSTATUS AgxwQueryGpuMmuCaps", start)
driver_caps = CAPS[start:end]

for statement in (
    "caps->MemoryManagementCaps.SectionBackedPrimary = 1;",
    "caps->MemoryManagementCaps.NonCpuVisiblePrimary = 1;",
    "caps->PresentationCaps.NoScreenToScreenBlt = 0;",
    "caps->PresentationCaps.DriverSupportsCddDwmInterop = 1;",
    "caps->FlipCaps.FlipOnVSyncMmIo = TRUE;",
    "caps->MaxQueuedFlipOnVSync = 3;",
):
    require(driver_caps.count(statement) == 1,
            f"expected exactly one {statement}")

require("caps->MemoryManagementCaps.SectionBackedPrimary = 0;" not in
        driver_caps,
        "driver disabled the WDDM aperture/shared-primary contract")
require("caps->MemoryManagementCaps.NonCpuVisiblePrimary = 0;" not in
        driver_caps,
        "driver disabled the direct GPU/DCP primary contract")

require(driver_caps.index("caps->MemoryManagementCaps.SectionBackedPrimary = 1;") <
        driver_caps.index("caps->FlipCaps.FlipOnVSyncMmIo = TRUE;"),
        "section-backed primary must be declared before flip scheduling")
require(driver_caps.index("caps->FlipCaps.FlipOnVSyncMmIo = TRUE;") <
        driver_caps.index("caps->MaxQueuedFlipOnVSync = 3;"),
        "queue depth is not paired with the MMIO VSync flip capability")
require("caps->SupportSmoothRotation = FALSE;" in driver_caps,
        "fixed-panel rotation policy changed unexpectedly")
require("init.DxgkDdiGetStandardAllocationDriverData =" in ENTRY and
        "init.DxgkDdiSetVidPnSourceAddress = AgxwSetVidPnSourceAddress;" in ENTRY and
        "init.DxgkDdiControlInterrupt = AgxwControlInterrupt;" in ENTRY,
        "declared primary/flip capabilities lack their required DDIs")
require("allocation->Plan.primary && allocation->Describable" in MEMORY and
        "gdi_pitch = allocation->Width * 4u;" in MEMORY and
        "->Pitch = gdi_pitch;" in MEMORY,
        "shared linear primary open does not publish its GDI/DWM pitch")
require("AGXW_DISPLAY_ALLOCATION_TRACE_VERSION 1u" in HEADER and
        "sizeof(struct agxw_display_allocation_trace) == 104u" in HEADER and
        "AGXW_SET_ADDRESS_TRACE_VERSION 1u" in HEADER and
        "sizeof(struct agxw_set_address_trace) == 92u" in HEADER,
        "SetAddress evidence moved or changed the allocation trace ABI")
require("AgxwTraceSetAddressEntry(adapter, Args);" in DISPLAY and
        "AGXW_SET_ADDRESS_ALLOCATION" in DISPLAY and
        "AgxwTraceSetAddressResult(" in DISPLAY and
        "AgxwWriteSetAddressTrace(Adapter);" in DISPLAY,
        "SetAddress admission does not retain exact entry/reject evidence")
set_address_start = DISPLAY.rindex(
    "static NTSTATUS AgxwSetVidPnSourceAddressInternal(")
set_address = DISPLAY[set_address_start:]
reference_position = set_address.index("AgxwReferenceDisplayAllocation(")
trace_view_position = set_address.index(
    "AgxwTraceSetAddressAllocationView(adapter, &view);")
require(reference_position < trace_view_position and
        "AgxwMemoryLock(" not in
        DISPLAY[DISPLAY.index("static VOID AgxwTraceSetAddressEntry("):
                DISPLAY.index("static NTSTATUS AgxwTraceSetAddressResult(")],
        "DISPATCH-level SetAddress diagnostics can wait on DeviceLock")
require("AgxwAllocationIdentity(" not in DISPLAY and
        "AgxwAllocationIdentity(" not in MEMORY and
        "AgxwAllocationIdentity(" not in HEADER and
        "View->ShadowPageCount = (ULONG)allocation->ShadowPageCount;" in
        MEMORY and
        "&Adapter->FlipAllocShadowPages, (LONG)View->ShadowPageCount" in
        DISPLAY,
        "SetAddress shape telemetry is not copied through its lock-free view")
require("AgxwExecuteCddPresent(" in MEMORY and
        "RequirePrimary && !Allocation->Plan.primary" in MEMORY and
        "source == destination" in MEMORY,
        "CDD/DWM capability is not paired with bounded primary BLT/fill execution")
require("Adapter->SetAddressTrace.Magic = AGXW_SET_ADDRESS_TRACE_MAGIC;" in
        PROBE and
        "Adapter->SetAddressTrace.Version = AGXW_SET_ADDRESS_TRACE_VERSION;" in
        PROBE and
        "RtlInitUnicodeString(&value_name, AGXW_SET_ADDRESS_TRACE_VALUE_NAME);"
        in PROBE and
        "KeGetCurrentIrql() != PASSIVE_LEVEL" in PROBE,
        "SetAddress trace lacks initialized PASSIVE registry persistence")
require("Args->PrimarySegment != AGXW_SEGMENT_APERTURE" not in DISPLAY and
        "AgxwResolveDisplayApertureOffsetLocked(" in MEMORY and
        "mapping->NumberOfPages != allocation_pages" in MEMORY and
        "if (found)" in MEMORY,
        "section-backed primary is not resolved through one full allocation map")

print("display-caps-contract: PASS (15 checks)")
