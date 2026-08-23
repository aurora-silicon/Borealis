#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin the ordered CPU completion path for DXVK signal-only submits."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCH = (ROOT / "patches" / "0085-complete-signal-only-empty-submit-on-cpu.patch").read_text()
BUILD = (ROOT / "build-windows.sh").read_text()


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"signal-only-empty-submit: FAIL: {message}")


added = "\n".join(
    line[1:] for line in PATCH.splitlines()
    if line.startswith("+") and not line.startswith("+++")
)

shape = "submit->wait_count == 0 && submit->signal_count != 0"
require(shape in added, "fast path is not restricted to signal-only submits")
wait = added.index("dev->vk.sync->timeline_wait")
signal = added.index("dev->vk.sync->timeline_signal")
success = added.index("return VK_SUCCESS;", signal)
require(wait < signal < success,
        "queue completion is not observed before output publication")
require("queue->drm.syncobj" in added and
        "queue->drm.timeline_value" in added,
        "wait is not tied to the queue's exact submitted point")
require("DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL" in added and
        "DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT" in added,
        "CPU wait does not retain the queue timeline contract")
require(added.count("return vk_error(dev, VK_ERROR_DEVICE_LOST);") == 2,
        "wait and output-signal failures are not both fail-closed")
require(PATCH.count("dev->vk.sync->transfer") == 0,
        "signal-only fix introduces another unobservable GPU transfer")

p84 = BUILD.index("0084-fix-empty-submit-sync-transfer.patch")
p85 = BUILD.index("0085-complete-signal-only-empty-submit-on-cpu.patch")
require(p84 < p85, "0085 is not applied after the general transfer fix")
require("0030 through 0088" in BUILD, "shipping manifest omits 0085-0088")


def submit(wait_result: int, signal_results: list[int]) -> tuple[str, int]:
    signaled = 0
    if wait_result:
        return "device-lost", signaled
    for result in signal_results:
        if result:
            return "device-lost", signaled
        signaled += 1
    return "success", signaled


require(submit(0, [0, 0]) == ("success", 2),
        "successful ordered publication model failed")
require(submit(-1, [0]) == ("device-lost", 0),
        "failed queue wait published an output")
require(submit(0, [0, -1]) == ("device-lost", 1),
        "output signal failure was hidden")

print("signal-only-empty-submit: PASS (queue wait precedes CPU output signal)")
