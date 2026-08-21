#!/usr/bin/env python3
"""Static ordering/retirement gate for the WDDM 2.1 MPO path."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text()
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text()
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text()
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text()
APPLE_DISPLAY = (ROOT.parent / "AppleDisplay" / "AppleDisplay.c").read_text()


def require(fragment: str, text: str, why: str) -> None:
    if fragment not in text:
        raise SystemExit(f"KMD MPO contract FAIL: {why}")


require("AGXW_DISPLAY_MPO_STATE DisplayMpoFlipStates", HEADER,
        "PresentId has no per-flip ownership")
require("adapter->DisplayPendingMpoState = mpo_state", DISPLAY,
        "MPO identity is not transferred to the pending DCP present")
require("AgxwDisplayPublishLatchedMpoState", DISPLAY,
        "MPO completion is not tied to physical latch")
require("DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2", DISPLAY,
        "MPO3 has no type-10 completion")
require("notify.MpoInfo2.PresentId = PresentId", DISPLAY,
        "type-10 completion loses the accepted PresentId")
require("DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY;", DISPLAY,
        "base MPO has no type-7 completion")
require("notify.MpoInfo.PlaneAttributes =", DISPLAY,
        "base type-7 completion does not echo latched attributes")
require("DisplayVsyncMpoEnabled", DISPLAY,
        "type-7 interrupt enable is not tracked independently")
require("DisplayVsyncMpo2Enabled", DISPLAY,
        "type-10 interrupt enable is not tracked independently")
require("AgxwMpo3AttributesSupported", DISPLAY,
        "MPO3 check does not validate the one-plane geometry")
require("plane->OutputFlags.Value = 0u", DISPLAY,
        "SetMPO3 leaves output flags undefined")
require("SupportMultiPlaneOverlayImmediateFlip = FALSE", CAPS,
        "caps claim an immediate MPO path")
require("MaxQueuedMultiPlaneOverlayFlipVSync = 1", CAPS,
        "unproven queued MPO depth is advertised")
require("AgxwDisplayQueueMpoPlaneDisable(adapter, &mpo_state)", DISPLAY,
        "plane disable bypasses the physical DCP queue")
if DISPLAY.count("AgxwDisplayQueueMpoPlaneDisable(adapter, &mpo_state)") < 2:
    raise SystemExit("KMD MPO contract FAIL: base and MPO3 disable diverge")
if "DxgkDdiCheckMultiPlaneOverlaySupport2 =" in ENTRY or \
        "DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay2 =" in ENTRY:
    raise SystemExit("KMD MPO contract FAIL: incomplete WDDM 2.0 pair registered")
mpo3_start = DISPLAY.index(
    "NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3")
internal_start = DISPLAY.rindex(
    "static NTSTATUS AgxwSetVidPnSourceAddressInternal")
if "AppleDisplayLibrarySetVidPnSourceVisibility" in DISPLAY[
        mpo3_start:internal_start]:
    raise SystemExit("KMD MPO contract FAIL: plane disable withdraws VidPN source")
require("~UINT32_C(0x0000001d)", DISPLAY,
        "MPO3 rejects shared-primary or independent-flip transitions")
present_v3 = APPLE_DISPLAY[
    APPLE_DISPLAY.index("static NTSTATUS AppleDisplayPresentScanoutV3("):
    APPLE_DISPLAY.index("static NTSTATUS AppleDisplayRegisterPresentCompletion(")]
require("AppleDisplayBlackInheritedFrameBuffer(Device)", present_v3,
        "plane-off can publish stale inherited pixels")

# Metadata must be complete before Ready makes the slot visible to the worker.
state = DISPLAY.index("*slot_mpo_state = *MpoState")
ready = DISPLAY.index("InterlockedExchange(&slot->Ready, 1)", state)
if state > ready:
    raise SystemExit("KMD MPO contract FAIL: metadata published after Ready")

print("apple-agx-mpo-contract: OK")
