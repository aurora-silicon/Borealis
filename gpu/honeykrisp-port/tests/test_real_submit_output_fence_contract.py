#!/usr/bin/env python3
"""Static contract for validating outputs carried by real D3DKMT submits."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCH = (ROOT / "patches/0087-validate-real-submit-output-fences.patch").read_text()
BUILD = (ROOT / "build-windows.sh").read_text()


def require(fragment: str) -> None:
    assert fragment in PATCH, f"missing real-submit output contract: {fragment}"


require("#endif")
require("if (n_out > 1)")
require("ctx->fence_cpu == NULL")
require("agx_d3dkmt_poll_cpu_fences")
require("2000, NULL")
require("for (uint32_t i = 0; i < n_out; ++i)")
require("current < signal_values[i]")
require("agx_d3dkmt_diag_sync_gap")
require("agx_d3dkmt_mark_device_lost")
require("signal_current")
require('" signal%u=%u:%llu/%llu"')
assert "n_out == 1" not in PATCH, "render-only submits must remain asynchronous"
assert "CreateFileA(" not in PATCH, "0087 must reuse the first-wins 0086 writer"
assert "0087-validate-real-submit-output-fences.patch" in BUILD
assert BUILD.index("0086-trace-first-queue-timeline-gap.patch") < BUILD.index(
    "0087-validate-real-submit-output-fences.patch"
)

print("real-submit output-fence contract: PASS")
