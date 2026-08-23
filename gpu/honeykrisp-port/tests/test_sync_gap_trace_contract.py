#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static contract for the first-gap-only D3DKMT synchronization trace."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCH = (ROOT / "patches/0086-trace-first-queue-timeline-gap.patch").read_text()
BUILD = (ROOT / "build-windows.sh").read_text()


def require(fragment: str) -> None:
    assert fragment in PATCH, f"missing sync-gap contract: {fragment}"


require("#if AGX_GPU_DIAG >= 2")
require("#if defined(_WIN32) && AGX_GPU_DIAG >= 2")
require("AGX_D3DKMT_DIAG_SUBMIT_RING 16u")
require("diag_sync_gap_dumped")
require("if (observed < queue_point)")
require("agx_d3dkmt_diag_sync_gap")
require("agx_d3dkmt_sync_current(s)")
require("callback_mask |= 1u")
require("callback_mask |= 2u")
require("callback_mask |= 4u")
require("agx_d3dkmt_sync.log")
require("FILE_APPEND_DATA")
assert PATCH.count("CreateFileA(") == 1, "trace must write only at first gap"
assert "0086-trace-first-queue-timeline-gap.patch" in BUILD
assert BUILD.index("0085-complete-signal-only-empty-submit-on-cpu.patch") < BUILD.index(
    "0086-trace-first-queue-timeline-gap.patch"
)

print("sync-gap trace contract: PASS")
