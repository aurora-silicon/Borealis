#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin the D3D11 Signal queue-submission boundary used by Triton."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCH = (ROOT / "patches/0011-wait-for-d3d11-signal-submission.patch").read_text()
BUILD = (ROOT / "build-d3d11-windows.sh").read_text()
UMD_BUILD = (ROOT.parents[1] / "umd/build-macos.sh").read_text()


def require(fragment: str) -> None:
    assert fragment in PATCH, f"missing D3D11 Signal submission contract: {fragment}"


require("D3D11ImmediateContext::Signal")
require("ExecuteFlush(GpuFlushType::ExplicitFlush, nullptr, true, true)")
require("BOOL                        WaitForSubmission = FALSE")
require("bool synchronizeSubmission = WaitForSubmission")
require("m_submitStatus.result.load() == VK_SUCCESS")
require("DXGI_ERROR_DEVICE_REMOVED")
assert "waitForIdle" not in PATCH
assert "waitForResource" not in PATCH
assert "waitForFence" not in PATCH
assert "patch_list=($port/patches/*.patch(N))" in BUILD
assert "0011-wait-for-d3d11-signal-submission.patch" in UMD_BUILD

# The fourth argument occurs only at Signal. Existing ExecuteFlush call sites
# inherit FALSE and therefore remain asynchronous outside the existing 11on12
# behavior.
assert PATCH.count("nullptr, true, true") == 1
assert PATCH.count("WaitForSubmission = FALSE") == 1

print("d3d11-signal-submission contract: PASS")
