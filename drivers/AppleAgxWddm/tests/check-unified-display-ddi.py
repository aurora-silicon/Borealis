#!/usr/bin/env python3
"""Pin the single-FDO AGX+DCP display/flip ownership contract."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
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
DISPLAY_RTKIT = (
    ROOT.parent / "AppleDisplay" / "AppleDisplayRtkitPlatform.c"
).read_text(encoding="utf-8")
DCPEP_RUNTIME = (
    ROOT.parent / "AppleDcp" / "AppleDcpDcpepRuntimeCore.c"
).read_text(encoding="utf-8")
DCPEP_RUNTIME_HEADER = (
    ROOT.parent / "AppleDcp" / "AppleDcpDcpepRuntimeCore.h"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"unified-display-ddi: FAIL: {message}")


checks = 0

for token in (
    "caps->PresentationCaps.AlignmentShift = 2;",
    "caps->PresentationCaps.MaxTextureWidthShift = 1;",
    "caps->PresentationCaps.MaxTextureHeightShift = 0;",
):
    require(token in CAPS, f"native presentation caps omit {token}")
    checks += 1
require("caps->PresentationCaps.DriverSupportsCddDwmInterop = 1;" in CAPS and
        "caps->PresentationCaps.NoScreenToScreenBlt = 0;" in CAPS,
        "implemented CDD/DWM offscreen-to-primary present contract is not advertised")
checks += 1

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
# pinned to WDDM 2.1, so the embedded AppleDisplay compilation must pin that
# same interface before dispmprt.h selects DXGKRNL_INTERFACE's layout. A live
# mismatch shifted Started and made three impossible NULL/state predicates
# return STATUS_INVALID_PARAMETER during unified StartDevice.
pin = ("#define DXGKDDI_INTERFACE_VERSION " + "\\" + "\n" +
       "    APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION")
require("APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION 0x6003" in
        DISPLAY_HEADER and pin in DISPLAY_HEADER,
        "embedded AppleDisplay does not pin the WDDM 2.1 structure layout")
require(DISPLAY_HEADER.index("APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION") <
        DISPLAY_HEADER.index("#include <dispmprt.h>"),
        "embedded DDI pin occurs after the WDK layout was selected")
# Matching the two constants by hand is what let them drift in the first place.
# The miniport header holds them equal at compile time; require that mechanism
# to exist, not just that today's two numbers happen to agree.
require("_Static_assert(APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION ==" in
        HEADER,
        "nothing forces the embedded AppleDisplay DDI pin to track the "
        "miniport's; the two can silently diverge again")
checks += 3
require("EmbeddedAbiReserve[0xB00u]" in DISPLAY_HEADER and
        "defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)" in DISPLAY_HEADER,
        "embedded AppleDisplay does not preserve the AGX crash-snapshot ABI")
checks += 1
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

# Full-WDDM2 rejects a driver-created NOTSPECIFIED target at pfnAddMode, so the
# driver publishes only the explicit timing.  DMM may nevertheless own the
# timing-unspecified fixed-active-size constraint already; validation must
# accept that inherited representation so cofunctional enumeration can leave a
# compatible nonempty set unchanged.
signal_fill = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.index("static VOID AppleDisplayFillSignalInfo"):
    DISPLAY_LIBRARY.index("static BOOLEAN AppleDisplaySourceModeMatches")
]
require("ASI_DISP_J414S_REFRESH_HZ" in signal_fill and
        "T->pclk_10khz * 10000ull" in signal_fill and
        "T->hactive + (ULONG)T->hblank" in signal_fill and
        "T->vactive + (ULONG)T->vblank" in signal_fill and
        signal_fill.count("AppleDisplayGcdUlong") == 2 and
        "hactive * (ULONGLONG)T->vactive" not in signal_fill,
        "target signal is not the canonical EDID/DCP raster")
checks += 1
target_match = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.index("static BOOLEAN AppleDisplayTargetModeMatches"):
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayValidatePath")
]
target_add = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.rindex("static NTSTATUS AppleDisplayAddSingleTargetMode"):
    DISPLAY_LIBRARY.rindex("static NTSTATUS AppleDisplaySourceModeSetNeedsRebuild")
]
require("AppleDisplayFillNotSpecifiedSignalInfo" in DISPLAY_LIBRARY and
        "AppleDisplayFillSignalInfo" in target_match and
        "AppleDisplayFillNotSpecifiedSignalInfo" in target_match and
        target_match.count("AppleDisplaySignalInfosEqual") == 2 and
        "AppleDisplayFillNotSpecifiedSignalInfo" not in target_add,
        "target validation/publication do not distinguish inherited DMM constraint")
checks += 1
require("target_native_add_status" in target_add and
        "target_fallback_add_status" in target_add and
        "STATUS_NOT_SUPPORTED" in target_add and
        target_add.count("ModeSetInterface->pfnAddMode") == 1,
        "target mode enumeration is not the single WDDM2 explicit mode")
checks += 1

cofunc = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayEnumVidPnCofuncModalityInner"):
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayCommitVidPnInner")
]
require("BOOLEAN SupportFieldsChanged = FALSE;" in cofunc and
        cofunc.count("SupportFieldsChanged = TRUE;") == 2 and
        "Diagnostics->LastScalingSupportAfter !=" in cofunc and
        "Diagnostics->LastRotationSupportAfter !=" in cofunc and
        "if (SupportFieldsChanged && !Device->PathEverLive)" in cofunc and
        "RotationSupport.Offset0 = 1;" in cofunc and
        "pfnUpdatePathSupportInfo" in cofunc and
        "Diagnostics->PathUpdates++;" in cofunc and
        "SupportFieldsDetermined" not in cofunc,
        "cofunc does not preserve the stable support fixed point")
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
        "DxgkCbQueueDpc" in set_address and
        "AgxwDisplayReserveFlipSlot" in set_address and
        "slot->Ready" in set_address and
        "AgxwDisplayPublicationEnter" in set_address,
        "SetVidPnSourceAddress does not retain then defer the primary")
checks += 1
require("AgxwDisplayPublishLock" not in DISPLAY and
        "DisplayFlipPublishLock" not in DISPLAY and
        "DisplayFlipSlots" in DISPLAY and
        "AgxwDisplayTakeNextFlip" in DISPLAY,
        "DIRQL flip publication still uses a cross-IRQL busy-wait lock")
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
require("PresentScanout" in worker and
        "AgxwDisplayDrainOneCompletion" in worker and
        "APPLE_DISPLAY_PRESENT_COMPLETED" in DISPLAY and
        "DisplayFlipDisplayedAddress" in worker,
        "PASSIVE worker does not wait for exact v3 completion before "
        "publishing displayed address")
checks += 1
require("DxgkCbNotifyInterrupt" not in worker,
        "PASSIVE flip worker calls the DIRQL notification callback directly")
checks += 1

vsync = DISPLAY[
    DISPLAY.index("static BOOLEAN AgxwDisplayNotifyVsyncSynchronized"):
    worker_start
]
require("DXGK_INTERRUPT_CRTC_VSYNC" in vsync and
        "AgxwSynchronizeDxgkInterrupt" in vsync,
        "periodic CRTC notification is not synchronized to displayed pixels")
checks += 1
vsync_sync_callback = DISPLAY[
    DISPLAY.index("static BOOLEAN AgxwDisplayNotifyVsyncSynchronized"):
    DISPLAY.index("/* Refresh a fallback-backed scanout surface")
]
require("DxgkCbNotifyInterrupt" in vsync_sync_callback and
        "AgxwCompletionQueueDpc" not in vsync_sync_callback,
        "synchronized VSync callback still queues a DPC from its DIRQL "
        "boundary")
checks += 1
vsync_timer = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayVsyncTimerCallback(",
                  DISPLAY.index("static VOID AgxwDisplayVsyncWorker(")):
    DISPLAY.index("NTSTATUS AgxwControlDisplayVsync")
]
vsync_worker = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayVsyncWorker(",
                  DISPLAY.index("static BOOLEAN AgxwDisplayVsyncCanNotify")):
    DISPLAY.index("static VOID AgxwDisplayVsyncTimerCallback(",
                  DISPLAY.index("static VOID AgxwDisplayVsyncWorker("))
]
require("DisplayFlipDisplayedAddress" in vsync_worker and
        "DisplayFlipReportedScanoutPa" not in vsync_worker,
        "CRTC VSync does not report the exact completed VidMm primary address")
checks += 1
require("DxgkCbSynchronizeExecution" not in vsync_timer and
        "ExQueueWorkItem" in vsync_timer and
        "DisplayVsyncWorkQueued" in vsync_timer and
        "AgxwSynchronizeDxgkInterrupt" in vsync_worker and
        vsync_worker.index("AgxwSynchronizeDxgkInterrupt") <
        vsync_worker.index("AgxwCompletionQueueDpc(adapter)") and
        "NT_SUCCESS(synchronizeStatus)" in vsync_worker and
        "callbackResult" in vsync_worker and
        "ExReleaseRundownProtection" in vsync_worker,
        "60 Hz notification does not synchronize at PASSIVE and request its "
        "matching DPC only after the DIRQL boundary unwinds")
checks += 1
require("DxgkCbIndicateChildStatus" not in vsync,
        "vsync DPC must not synthesize display-connection events")
checks += 1
query_child_status = DISPLAY_LIBRARY[
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayQueryChildStatusInner"):
    DISPLAY_LIBRARY.index("static NTSTATUS AppleDisplayQueryDeviceDescriptorInner")
]
require("HpdAwarenessAlwaysConnected" in DISPLAY_LIBRARY and
        "KeSetTimer(&Device->ChildConnectTimer" in query_child_status and
        "ChildStatus->HotPlug.Connected = TRUE;" in query_child_status and
        "APPLE_DISPLAY_CHILD_CONNECT_CONNECTED" in DISPLAY_LIBRARY and
        "AppleDisplayQuiesceChildConnect(Device);" in DISPLAY_LIBRARY and
        "ChildConnectRundown" in DISPLAY_HEADER and
        "AppleDisplayFillNotSpecifiedSignalInfo" in DISPLAY_LIBRARY and
        "target_fallback_add_status" in DISPLAY_LIBRARY,
        "fixed internal-panel connection contract is missing")
checks += 1
require("ExAllocateTimer" in DISPLAY and
        "EX_TIMER_HIGH_RESOLUTION" in DISPLAY and
        "ExSetTimer" in DISPLAY and
        "DisplayVsyncPeriod100ns" in DISPLAY and
        "KeSetTimerEx" not in DISPLAY and
        "AGXW_DISPLAY_VSYNC_PERIOD_MS" not in DISPLAY,
        "full display adapter does not use its exact 100-ns high-resolution cadence")
checks += 1
require("asi_disp_j414s_select_fixed_refresh" in DISPLAY_LIBRARY and
        "EnableFixed120Hz" in DISPLAY_LIBRARY and
        "Fixed120Enabled" in DISPLAY_LIBRARY and
        "SelectedTimingFps16_16" in DISPLAY_LIBRARY and
        "ActiveRefreshHz" in DISPLAY_HEADER and
        "ActiveVsyncPeriod100ns" in DISPLAY_HEADER and
        "STATUS_GRAPHICS_INVALID_FREQUENCY" in DISPLAY_LIBRARY,
        "fixed 120 Hz is not gated by measured DCP/dcpep state or resume mismatch")
checks += 1
require("Platform->DcpepReady &&" in DISPLAY_RTKIT and
        "Platform->Fixed120Enabled" in DISPLAY_RTKIT and
        "asi_disp_j414s_refresh_from_selected_fps" in DISPLAY_RTKIT and
        "EffectiveRefreshHz == ASI_DISP_J414S_REFRESH_HZ" in DISPLAY_RTKIT and
        "ASI_DISP_SWAP_FRAME_NS_60HZ" in DISPLAY_RTKIT and
        "ASI_DISP_SWAP_FRAME_NS_120HZ" in DISPLAY_RTKIT,
        "DCP timing and swap epoch do not share the default-off fixed-rate gate")
checks += 1
rtkit_boot = DISPLAY_RTKIT[
    DISPLAY_RTKIT.index("NTSTATUS AppleDisplayRtkitPlatformBoot"):
    DISPLAY_RTKIT.index("NTSTATUS AppleDisplayRtkitPlatformQuiesce")
]
dcpep_start = rtkit_boot.index("ASI_DCPEP_ENDPOINT")
iboot_endpoint = rtkit_boot.index("ASI_DCP_IB_ENDPOINT", dcpep_start)
afk_ready = rtkit_boot.index("NTASI_AFK_STATE_STARTED", iboot_endpoint)
iboot_discover = rtkit_boot.index("asi_dcp_iboot_runtime_discover", afk_ready)
panel_power = rtkit_boot.index("AppleDisplayIbootSetPower", iboot_discover)
hpd_ready = rtkit_boot.index(
    "if (!Hpd || Platform->TimingCount == 0", panel_power
)
timing_select = rtkit_boot.index("APPLE_DISPLAY_DCP_BOOT_TIMING", hpd_ready)
require(dcpep_start < iboot_endpoint < afk_ready < iboot_discover <
        panel_power < hpd_ready < timing_select,
        "dcpep does not follow the reference RTKit-before-iBoot ordering")
checks += 1
dcpep_pump = DISPLAY_RTKIT[
    DISPLAY_RTKIT.index("static int AppleDisplayDcpepPump"):
    DISPLAY_RTKIT.index("static uint64_t AppleDisplayDcpepNowUs")
]
require("ASI_DCP_DCPEP_INIT_TIMEOUT_US UINT64_C(500000)" in
        DCPEP_RUNTIME_HEADER and
        "ASI_DCP_DCPEP_WAIT_INTERVAL_US 100u" in DCPEP_RUNTIME_HEADER and
        "ops->now_us" in DCPEP_RUNTIME and
        "init_elapsed_us >= ASI_DCP_DCPEP_INIT_TIMEOUT_US" in DCPEP_RUNTIME and
        "KeDelayExecutionThread" in dcpep_pump,
        "dcpep readiness is not governed by the bounded PASSIVE elapsed-time contract")
checks += 1
# A busy-wait in the shared pump is permitted ONLY in its gated bring-up
# form: the stall must sit behind the DcpepPumpSpin flag (so the present
# path and IBOOT mode keep the historical tick sleep), and the flag may only
# be armed inside the wall-clock-deadline bracket of the IOMFB open.  An
# ungated KeStallExecutionProcessor here is still a contract violation.
if "KeStallExecutionProcessor" in dcpep_pump:
    require("if (Platform != NULL && Platform->DcpepPumpSpin)" in dcpep_pump,
            "dcpep pump busy-wait is not gated behind DcpepPumpSpin")
    checks += 1
    bring_up = DISPLAY_RTKIT[
        DISPLAY_RTKIT.index("static NTSTATUS AppleDisplayIomfbClientBringUp"):
        DISPLAY_RTKIT.index("static VOID AppleDisplayIomfbClientTeardown")
    ]
    require(bring_up.index("call_deadline_us =") <
            bring_up.index("Platform->DcpepPumpSpin = TRUE") <
            bring_up.index("Platform->DcpepPumpSpin = FALSE") <
            bring_up.index("call_deadline_us = 0"),
            "DcpepPumpSpin is not bracketed inside the armed open deadline")
    checks += 1
    require("Platform->DcpepPumpSpin = TRUE" not in
            DISPLAY_RTKIT.replace(bring_up, ""),
            "DcpepPumpSpin is armed outside the IOMFB open chain")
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
    DISPLAY.index("BOOLEAN AgxwDisplayScanoutIsLiveForAllocation")
]
require("ExCancelTimer" in quiesce and
        "ExWaitForRundownProtectionRelease" not in quiesce and
        "ExDeleteTimer" in final_display and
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
