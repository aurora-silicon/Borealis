#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Freeze the useful UTM/Neptune full-WDDM precedent.

UTM is a WDDM 1.3 full display adapter; Aurora is WDDM 2.0. The common
execution and VidPN floors must remain while Aurora delegates panel policy to
the embedded AppleDisplay implementation rather than duplicating it.
"""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
RENDER = (ROOT / "km" / "AppleAgxWddmRender.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"utm-render-parity: FAIL: {message}")


# Common floor observed in the working UTM/Neptune miniport. WDDM2 replaces
# its patched-address user submission with SubmitCommandVirtual but retains
# the legacy Patch/Submit pair for system paging packets.
common = {
    "DxgkDdiAddDevice": "AgxwAddDevice",
    "DxgkDdiStartDevice": "AgxwStartDevice",
    "DxgkDdiStopDevice": "AgxwStopDevice",
    "DxgkDdiCreateDevice": "AgxwCreateDevice",
    "DxgkDdiDestroyDevice": "AgxwDestroyDevice",
    "DxgkDdiCreateContext": "AgxwCreateContext",
    "DxgkDdiDestroyContext": "AgxwDestroyContext",
    "DxgkDdiCreateAllocation": "AgxwCreateAllocation",
    "DxgkDdiDestroyAllocation": "AgxwDestroyAllocation",
    "DxgkDdiOpenAllocation": "AgxwOpenAllocation",
    "DxgkDdiCloseAllocation": "AgxwCloseAllocation",
    "DxgkDdiDescribeAllocation": "AgxwDescribeAllocation",
    "DxgkDdiBuildPagingBuffer": "AgxwBuildPagingBuffer",
    "DxgkDdiPatch": "AgxwPatch",
    "DxgkDdiSubmitCommand": "AgxwSubmitCommand",
    "DxgkDdiRender": "AgxwRender",
    "DxgkDdiPresent": "AgxwPresent",
    "DxgkDdiPreemptCommand": "AgxwPreemptCommand",
    "DxgkDdiQueryCurrentFence": "AgxwQueryCurrentFence",
    "DxgkDdiQueryEngineStatus": "AgxwQueryEngineStatus",
    "DxgkDdiResetFromTimeout": "AgxwResetFromTimeout",
    "DxgkDdiRestartFromTimeout": "AgxwRestartFromTimeout",
}
for field, callback in common.items():
    require(f"init.{field} = {callback};" in ENTRY,
            f"working-reference floor omits {field}")

for field in (
    "DxgkDdiCreateProcess",
    "DxgkDdiDestroyProcess",
    "DxgkDdiGetRootPageTableSize",
    "DxgkDdiSetRootPageTable",
    "DxgkDdiSubmitCommandVirtual",
):
    require(f"init.{field}" in ENTRY, f"WDDM2 GPUVA extension omits {field}")

# The split-adapter experiment was falsified live (DWM stayed on WARP). One
# physical full adapter must publish the same minimum display callback floor.
for field in (
    "DxgkDdiCommitVidPn",
    "DxgkDdiEnumVidPnCofuncModality",
    "DxgkDdiIsSupportedVidPn",
    "DxgkDdiSetVidPnSourceAddress",
    "DxgkDdiSetVidPnSourceVisibility",
    "DxgkDdiSetPointerPosition",
    "DxgkDdiSetPointerShape",
):
    require(f"init.{field}" in ENTRY,
            f"full WDDM adapter omits {field}")

require("agxw_render_build(" in RENDER and
        "agxw_submit_preflight_build(" in RENDER,
        "Render is not the bounded UTM-style DMA translator")
require("STATUS_GRAPHICS_CANNOTCOLORCONVERT" in RENDER,
        "pre-Stage4 Present does not fail through a legal recoverable status")

print("utm-render-parity: OK (execution + VidPN floor + WDDM2 GPUVA)")
