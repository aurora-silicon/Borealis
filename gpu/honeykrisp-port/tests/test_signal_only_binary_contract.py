#!/usr/bin/env python3
"""Signal-only empty submits must preserve binary versus timeline semantics."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCH = (ROOT / "patches/0089-signal-binary-empty-submit-output.patch").read_text()
BUILD = (ROOT / "build-windows.sh").read_text()

assert "signal->sync->flags & VK_SYNC_IS_TIMELINE" in PATCH
assert "timeline_signal(" in PATCH
assert "uint64_t output_point = signal->signal_value;" in PATCH
assert "dev->vk.sync->signal(dev->vk.sync, &output_syncobj, 1)" in PATCH
added = "\n".join(
    line[1:] for line in PATCH.splitlines()
    if line.startswith("+") and not line.startswith("+++")
)
assert added.count("return vk_error(dev, VK_ERROR_DEVICE_LOST);") == 2
assert "0089-signal-binary-empty-submit-output.patch" in BUILD
assert BUILD.index("0088-remove-real-submit-retire-poison.patch") < BUILD.index(
    "0089-signal-binary-empty-submit-output.patch"
)


def publish(is_timeline: bool, api_value: int, binary_epoch: int) -> int:
    return api_value if is_timeline else binary_epoch + 1


assert publish(True, 7, 3) == 7
assert publish(False, 0, 0) == 1
assert publish(False, 0, 9) == 10

print("signal-only binary contract: PASS (binary epoch advances; timeline exact)")
