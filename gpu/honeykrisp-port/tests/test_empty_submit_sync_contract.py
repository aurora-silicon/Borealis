#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Contract checks for authoritative D3DKMT empty-submit synchronization."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCH = (ROOT / "patches" / "0084-fix-empty-submit-sync-transfer.patch").read_text()
BUILD = (ROOT / "build-windows.sh").read_text()


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"empty-submit-sync: FAIL: {message}")


added = "\n".join(
    line[1:] for line in PATCH.splitlines()
    if line.startswith("+") and not line.startswith("+++")
)

require(".Flags = AGX_KMT_CREATECONTEXT_SYNCHRONIZATIONONLY" in PATCH and
        "-.Flags = AGX_KMT_CREATECONTEXT_SYNCHRONIZATIONONLY" in
        PATCH.replace("-      ", "-"),
        "live-rejected SynchronizationOnly flag is not removed")
require(".flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK" in added and
        ".usc_exec_base = ws->policy.usc_base" in added,
        "transfer context is not the proven lightweight VM-only shape")
require("agxw_context_private_validate(&priv, sizeof(priv), ws->policy.usc_base," in
        PATCH and "ws->policy.usc_size" in PATCH,
        "transfer context is not prevalidated against the device USC window")
require(".pPrivateDriverData = &priv" in PATCH and
        ".PrivateDriverDataSize = sizeof(priv)" in PATCH,
        "transfer context does not carry its validated private contract")
require("agx_d3dkmt_fail(st);" in added,
        "context-create rejection remains silent")
require(added.count("return vk_error(dev, VK_ERROR_DEVICE_LOST);") == 2,
        "wait and signal transfer failures are not both fail-closed")
require(PATCH.count("dev->vk.sync->transfer") >= 4,
        "patch does not replace both ignored transfer calls")

p83 = BUILD.index("0083-cache-submit-readset-membership.patch")
p84 = BUILD.index("0084-fix-empty-submit-sync-transfer.patch")
require(p83 < p84, "0084 is not applied after the bridge/read-set overlay")
require("0030 through 0088" in BUILD, "shipping manifest omits 0084-0088")

for results, expected in (
    ([0, 0], "success"),
    ([-1], "device-lost"),
    ([0, -1], "device-lost"),
):
    verdict = "success"
    for result in results:
        if result:
            verdict = "device-lost"
            break
    require(verdict == expected,
            f"model returned {verdict}, expected {expected}")

print("empty-submit-sync: PASS (lightweight VM-only context, authoritative transfers)")
