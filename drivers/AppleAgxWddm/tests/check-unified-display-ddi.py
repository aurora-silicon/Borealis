#!/usr/bin/env python3
"""Pin the single-FDO AGX+DCP display/flip ownership contract."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
RESOURCES = (ROOT / "core" / "agxw_resources.c").read_text(encoding="utf-8")
DISPLAY_LIBRARY = (ROOT.parent / "AppleDisplay" / "AppleDisplay.c").read_text(
    encoding="utf-8"
)
DISPLAY_HEADER = (ROOT.parent / "AppleDisplay" / "AppleDisplay.h").read_text(
    encoding="utf-8"
)
DISPLAY_LIBRARY_HEADER = (
    ROOT.parent / "AppleDisplay" / "AppleDisplayLibrary.h"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"unified-display-ddi: FAIL: {message}")


checks = 0

for token in (
    "APPLE_DISPLAY_DEVICE Display;",
    "AppleDisplayLibrarySetResourceInventory",
    "AppleDisplayLibraryStartDevice",
    "AppleDisplayLibraryInterruptRoutine",
    "AppleDisplayLibraryDpcRoutine",
    "AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership",
):
    require(token in HEADER or token in ENTRY,
            f"embedded AppleDisplay seam omits {token}")
    checks += 1

require("adapter->ResourceInventory.unified_display_present" in ENTRY,
        "FULL start does not require the combined AGX+DCP+FB resource set")
checks += 1
for stage in (
    "AGXW_ADMISSION_DISPLAY_RESOURCE",
    "AGXW_ADMISSION_DISPLAY_START",
    "AGXW_ADMISSION_STANDARD_ALLOCATION",
    "AGXW_ADMISSION_CREATE_ALLOCATION",
    "AGXW_ADMISSION_OPEN_ALLOCATION",
    "AGXW_ADMISSION_DESCRIBE_ALLOCATION",
):
    require(stage in HEADER and (stage in ENTRY or stage in MEMORY),
            f"display admission loses {stage} evidence")
    checks += 1
require("AgxwGetStandardAllocationDriverDataImpl" in ENTRY and
        "AgxwCreateAllocationImpl" in MEMORY and
        "AgxwOpenAllocationImpl" in MEMORY and
        "AgxwDescribeAllocationImpl" in MEMORY,
        "display allocation admission wrappers do not preserve public DDIs")
checks += 1
require("AGXW_DISPLAY_ALLOCATION_TRACE_VALUE_NAME" in HEADER and
        "struct agxw_display_allocation_trace DisplayAllocationTrace;" in HEADER and
        "AgxwInitializeDisplayAllocationTrace(adapter);" in ENTRY and
        ENTRY.count("AgxwWriteDisplayAllocationTrace(adapter);") >= 1 and
        MEMORY.count("AgxwWriteDisplayAllocationTrace(adapter);") == 3,
        "display allocation call families are not retained independently")
checks += 1
require("adapter->Display.StartTelemetry.device_info_status" in ENTRY and
        "adapter->Display.StartTelemetry.dcp_prepare_status" in ENTRY and
        "adapter->Display.StartTelemetry.acquire_post_status" in ENTRY,
        "display-start breadcrumb omits the callback/DCP/POST split")
checks += 1

# APPLE_DISPLAY_DEVICE crosses a translation-unit boundary. AppleAgxWddm is
# pinned to WDDM 2.0, so the embedded AppleDisplay compilation must pin that
# same interface before dispmprt.h selects DXGKRNL_INTERFACE's layout. A live
# mismatch shifted Started and made three impossible NULL/state predicates
# return STATUS_INVALID_PARAMETER during unified StartDevice.
pin = ("#define DXGKDDI_INTERFACE_VERSION " + "\\" + "\n" +
       "    APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION")
require("APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION 0x5023" in
        DISPLAY_HEADER and pin in DISPLAY_HEADER,
        "embedded AppleDisplay does not pin the WDDM 2.0 structure layout")
require(DISPLAY_HEADER.index("APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION") <
        DISPLAY_HEADER.index("#include <dispmprt.h>"),
        "embedded DDI pin occurs after the WDK layout was selected")
checks += 2
for abi_field in ("DeviceSize", "StartedOffset", "InventoryReadyOffset"):
    require(abi_field in DISPLAY_LIBRARY_HEADER and
            abi_field in DISPLAY_LIBRARY,
            f"embedded layout handshake omits {abi_field}")
    checks += 1
require("DeviceSize != sizeof(*Device)" in DISPLAY_LIBRARY and
        "FIELD_OFFSET(APPLE_DISPLAY_DEVICE, Started)" in DISPLAY_LIBRARY and
        "FIELD_OFFSET(APPLE_DISPLAY_DEVICE, Started)" in ENTRY,
        "embedded initialization can touch mismatched caller storage")
checks += 1
embedded_start = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayStartDevice"):
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayStopDevice")
]
embedded_info = re.search(
    r"if \(Device->EmbeddedResourceInventoryReady\) \{(?P<ready>.*?)\} else \{(?P<fallback>.*?)\}",
    embedded_start,
    re.S,
)
require(embedded_info is not None,
        "display start does not split embedded inventory from standalone resource discovery")
require("DxgkInterface->DxgkCbGetDeviceInformation(" not in
        embedded_info.group("ready"),
        "embedded display start reissues DxgkCbGetDeviceInformation")
checks += 1
require("DxgkInterface->DxgkCbGetDeviceInformation(" in
        embedded_info.group("fallback"),
        "standalone display start lost resource discovery")
checks += 1
require("NTASI_AGX_RESOURCE_COUNT +" in RESOURCES and
        "ASI_DISP_DCP_MEMORY_RESOURCE_COUNT" in RESOURCES and
        "asi_disp_dcp_resources_validate" in RESOURCES,
        "combined _CRS is not normalized by the shared DCP validator")
checks += 1

# The BasicDisplay/KMDOD NOTSPECIFIED target was useful to the old standalone
# WDDM1.2 device, but live full-WDDM2 dxgkrnl rejects it even as the only mode
# with INVALID_FREQUENCY. Keep the single explicit timing accepted by WDDM2;
# the monitor set carries the identical signal.
target_match = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.index("static BOOLEAN AppleDisplayTargetModeMatches"):
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayValidatePath")
]
target_add = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayAddSingleTargetMode"):
    DISPLAY_LIBRARY.index("static BOOLEAN AppleDisplaySourceModeSetWasConsumed")
]
require("AppleDisplayFillNotSpecifiedSignalInfo" in DISPLAY_LIBRARY and
        "AppleDisplayFillSignalInfo" in target_match and
        target_match.count("AppleDisplaySignalInfosEqual") == 2,
        "target-mode support does not accept both proven timing shapes")
checks += 1
require("target_native_add_status" in target_add and
        "target_fallback_add_status" in target_add and
        "STATUS_NOT_SUPPORTED" in target_add and
        target_add.count("ModeSetInterface->pfnAddMode") == 1,
        "target mode enumeration is not the single WDDM2 explicit mode")
checks += 1

for field, callback in (
    ("DxgkDdiSetVidPnSourceAddress", "AgxwSetVidPnSourceAddress"),
    ("DxgkDdiControlInterrupt", "AgxwControlInterrupt"),
):
    require(f"init.{field} = {callback};" in ENTRY,
            f"{field} is not registered")
    checks += 1

# MMIO-flip programming may arrive at DIRQL. It may only retain and publish a
# fixed-size pending view there; all page walking/copying remains PASSIVE.
set_address = DISPLAY[
    DISPLAY.index("NTSTATUS AgxwSetVidPnSourceAddress"):
]
require("AgxwReferenceDisplayAllocation" in set_address and
        "DxgkCbQueueDpc" in set_address,
        "SetVidPnSourceAddress does not retain then defer the primary")
checks += 1
for forbidden in ("ExQueueWorkItem", "ExAcquirePushLock", "RtlCopyMemory"):
    require(forbidden not in set_address,
            f"DIRQL SetVidPnSourceAddress performs {forbidden}")
    checks += 1

worker_start = DISPLAY.rindex("static VOID AgxwDisplayFlipWorker")
worker = DISPLAY[
    worker_start:
    DISPLAY.index("VOID AgxwQueueDisplayFlipWorker")
]
require("AgxwCopyDisplayAllocationToFrameBuffer" in worker and
        "DisplayFlipDisplayedAddress" in worker,
        "PASSIVE worker does not copy before publishing displayed address")
checks += 1
require("DxgkCbNotifyInterrupt" not in worker,
        "PASSIVE flip worker calls the DIRQL notification callback directly")
checks += 1

vsync = DISPLAY[
    DISPLAY.index("static BOOLEAN AgxwDisplayNotifyVsyncSynchronized"):
    worker_start
]
require("DXGK_INTERRUPT_CRTC_VSYNC" in vsync and
        "DxgkCbSynchronizeExecution" in vsync and
        "DisplayFlipDisplayedAddress" in vsync,
        "periodic CRTC notification is not synchronized to displayed pixels")
checks += 1
require("DxgkCbIndicateChildStatus" not in vsync and
        "DisplayChildStatusAnnounced" not in HEADER,
        "always-connected panel must not generate periodic connection events")
checks += 1
require("HpdAwarenessAlwaysConnected" in DISPLAY_LIBRARY and
        "AppleDisplayFillNotSpecifiedSignalInfo" in DISPLAY_LIBRARY and
        "target_fallback_add_status" in DISPLAY_LIBRARY,
        "proven fixed-panel and BasicDisplay target-mode contract is missing")
checks += 1
require("KeSetTimerEx" in DISPLAY and
        "AGXW_DISPLAY_VSYNC_PERIOD_MS" in DISPLAY,
        "full display adapter has no steady refresh cadence")
checks += 1
require("init.DxgkDdiGetScanLine = AgxwGetScanLine;" in ENTRY and
        "init.DxgkDdiControlInterrupt = AgxwControlInterrupt;" in ENTRY,
        "GetScanLine and ControlInterrupt are not registered as a pair")
checks += 1
scanline = DISPLAY[
    DISPLAY.index("NTSTATUS AgxwGetScanLine"):
    DISPLAY.index("static VOID AgxwDisplayFlipWorker",
                  DISPLAY.index("NTSTATUS AgxwGetScanLine"))
]
require("Args->InVerticalBlank = TRUE;" in scanline and
        "Args->ScanLine = 0u;" in scanline and
        "return STATUS_SUCCESS;" in scanline,
        "scanline callback does not implement the no-raster-counter contract")
checks += 1
quiesce = DISPLAY[
    DISPLAY.index("NTSTATUS AgxwQuiesceDisplayFlip"):
    DISPLAY.index("VOID AgxwFinalizeDisplayFlip")
]
final_display = DISPLAY[
    DISPLAY.index("VOID AgxwFinalizeDisplayFlip"):
    DISPLAY.index("NTSTATUS AgxwCopyDisplayAllocationToFrameBuffer")
]
require("KeCancelTimer" in quiesce and
        "ExWaitForRundownProtectionRelease" not in quiesce and
        "ExWaitForRundownProtectionRelease" in final_display,
        "PnP stop can deadlock on synchronized vsync or final remove skips "
        "rundown")
checks += 1

require("DisplayReferenceCount" in MEMORY and
        "DisplayReferenceCount, 0, 0) != 0" in MEMORY,
        "allocation teardown ignores deferred display ownership")
checks += 1
stop_start = ENTRY.index("static NTSTATUS AgxwStopGpuDevice")
stop_end = ENTRY.index("static NTSTATUS AgxwStopDevice", stop_start)
stop = ENTRY[stop_start:stop_end]
finalize_start = ENTRY.index("static NTSTATUS AgxwFinalizePnpRetainedStop")
finalize_end = ENTRY.index("static NTSTATUS AgxwStartDevice", finalize_start)
finalize = ENTRY[finalize_start:finalize_end]
require("AgxwQuiesceDisplayFlip" in stop and
        stop.index("AgxwQuiesceDisplayFlip") <
        stop.index("adapter->PnpRetainedStop = TRUE") and
        "agxw_hardware_stop" not in stop and
        "agxw_hardware_stop" in finalize,
        "pending display source is not drained before retained GPU teardown")
checks += 1
remove_start = ENTRY.index("static NTSTATUS AgxwRemoveDevice")
remove_end = ENTRY.index("static VOID AgxwUnload", remove_start)
remove = ENTRY[remove_start:remove_end]
require(remove.index("AgxwFinalizePnpRetainedStop(adapter)") <
        remove.index("AgxwFinalizeDisplayFlip(adapter)") <
        remove.index("AppleDisplayLibraryRemoveEmbedded"),
        "RemoveDevice does not finalize vsync after retained hardware stop")
checks += 1

print(f"unified-display-ddi: OK ({checks} checks)")
