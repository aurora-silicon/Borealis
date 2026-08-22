#!/usr/bin/env python3
"""Static gate for Triton's WDDM 2.1 one-plane MPO handoff."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DXGI = (ROOT / "compat" / "tritonDxgi.c").read_text()
HEADER = (ROOT / "vendor" / "triton" / "triton.h").read_text()


def require(fragment: str, text: str, why: str) -> None:
    if fragment not in text:
        raise SystemExit(f"MPO contract FAIL: {why}")


require("PFNDDXGIDDI_PRESENT_MULTIPLANE_OVERLAYCB", HEADER,
        "device does not retain the runtime MPO callback")
require("MaxPlanes = 1u", DXGI, "UMD does not advertise one plane")
require("NumCapabilityGroups = 1u", DXGI,
        "UMD plane/group capabilities disagree")
require("DXGI_DDI_MULTIPLANE_OVERLAY_FEATURE_CAPS_RGB", DXGI,
        "group zero is not restricted to RGB")
require("pfnPresentMultiplaneOverlayCb", DXGI,
        "DXGI install does not capture the runtime callback")
require("pD->pfnPresentMpoCb", DXGI,
        "MPO present does not call the MPO callback")
require("cb.AllocationInfoCount = 1u", DXGI,
        "enabled plane does not publish exactly one allocation")
require("NULL, 0u, FALSE, args->pDXGIContext", DXGI,
        "disabled/empty plane does not publish zero allocations")
require("tritonPresentPublishDirect(pD)", DXGI,
        "MPO publication can outrun Honeykrisp submission")
if "DxgiPresentMultiplaneOverlay unsupported" in DXGI:
    raise SystemExit("MPO contract FAIL: legacy unsupported stub remains")

print("triton-mpo-contract: OK")
