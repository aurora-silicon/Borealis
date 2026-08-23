#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static contract for validating outputs carried by real D3DKMT submits."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCH = (ROOT / "patches/0087-validate-real-submit-output-fences.patch").read_text()
REMOVE = (ROOT / "patches/0088-remove-real-submit-retire-poison.patch").read_text()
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
assert "0088-remove-real-submit-retire-poison.patch" in BUILD
assert BUILD.index("0086-trace-first-queue-timeline-gap.patch") < BUILD.index(
    "0087-validate-real-submit-output-fences.patch"
)
assert BUILD.index("0087-validate-real-submit-output-fences.patch") < BUILD.index(
    "0088-remove-real-submit-retire-poison.patch"
)

# 0087's passive signal-current history remains useful. Its live-disproven
# private-retire wait and device-loss action must be removed exactly once by
# the immediately following forward patch.
removed_lines = "\n".join(
    line[1:] for line in REMOVE.splitlines()
    if line.startswith("-") and not line.startswith("---")
)
for fragment in (
    "if (n_out > 1)",
    "agx_d3dkmt_poll_cpu_fences",
    "agx_d3dkmt_mark_device_lost",
    "errno = EIO",
):
    assert fragment in removed_lines
assert "+   if (n_out > 1)" not in REMOVE
assert "signal_current" not in REMOVE

print("real-submit output-fence contract: PASS (intrusive retire gate removed)")
