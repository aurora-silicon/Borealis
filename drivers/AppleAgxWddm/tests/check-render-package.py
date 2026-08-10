#!/usr/bin/env python3
"""Freeze the atomic Triton/DXVK/Honeykrisp DriverStore package contract."""

from __future__ import annotations

import json
import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
DRIVER = ROOT / "drivers" / "AppleAgxWddm"
INF = (DRIVER / "AppleAgxWddm.inx").read_text(encoding="utf-8")
CDF = (DRIVER / "AppleAgxWddm.cdf").read_text(encoding="utf-8")
BUILDER = (ROOT / "tools/internal/driver/build-apple-agx-wddm-package.sh").read_text()
VERIFIER = (ROOT / "tools/internal/driver/verify-apple-agx-wddm-package.sh").read_text()

BUNDLE = (
    "AuroraD3D11Triton.dll",
    "dxvk_d3d11.dll",
    "dxvk_dxgi.dll",
    "vulkan_asahi.dll",
    "asahi_d3dkmt_icd.json",
)


def active_lines(text: str) -> list[str]:
    return [line.split(";", 1)[0].strip() for line in text.splitlines()]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"render-package: FAIL: {message}")


def main() -> None:
    checks = 0
    active = active_lines(INF)
    for member in BUNDLE:
        require(any(re.match(rf"^{re.escape(member)}\s*=\s*1\s*,", line)
                    for line in active), f"{member} missing from SourceDisksFiles")
        checks += 1
        require(any(re.match(rf"^{re.escape(member)}\s*,,,0$", line)
                    for line in active), f"{member} missing from CopyFiles")
        checks += 1
        require(f"<HASH>{member}={member}" in CDF,
                f"{member} missing from CDF")
        checks += 1
        require(member in BUILDER and member in VERIFIER,
                f"{member} is not covered by package build and verification")
        checks += 1

    require(any("UserModeDriverName" in line and
                line.count("%13%\\AuroraD3D11Triton.dll") == 3
                for line in active), "native UMD registration is not Triton")
    checks += 1
    require(not any(re.match(
                    r"^HKR\s*,\s*,\s*UserModeDListDriverName\s*,", line)
                    for line in active),
            "live-falsified hybrid dList is still registered")
    checks += 1
    require(not any(re.match(
                    r"^HKR\s*,\s*,\s*RenderOnlyAdapter\s*,", line)
                    for line in active),
            "full display adapter is still registered as render-only")
    checks += 1
    require(not any(re.match(r"^AuroraD3D11\.dll\s*(?:=|,,,)", line)
                    for line in active), "trap-only skeleton is still packaged")
    checks += 1
    require(any("SOFTWARE\\Khronos\\Vulkan\\Drivers" in line and
                '"%13%\\asahi_d3dkmt_icd.json"' in line and
                line.endswith(",%REG_DWORD%,0") for line in active),
            "machine-wide enabled Vulkan ICD registration is absent")
    checks += 1
    require("0030 through 0055" in BUILDER and
            "D3DKMT USC W^X path through 0055" in BUILDER,
            "package builder does not require the current D3DKMT/AGX patch set")
    checks += 1

    manifest = json.loads((DRIVER / "asahi_d3dkmt_icd.json").read_text())
    require(manifest.get("file_format_version") == "1.0.0",
            "unexpected Vulkan manifest version")
    checks += 1
    icd = manifest.get("ICD", {})
    require(icd.get("library_path") == ".\\vulkan_asahi.dll",
            "ICD is not loaded from beside its DriverStore manifest")
    checks += 1
    require(str(icd.get("api_version", "")).startswith("1.4."),
            "ICD manifest is not Vulkan 1.4")
    checks += 1
    require(icd.get("library_arch") == "64", "ICD is not 64-bit-only")
    checks += 1

    for proof in (
        "vk_icdGetInstanceProcAddr",
        "vk_icdGetPhysicalDeviceProcAddr",
        "vk_icdNegotiateLoaderICDInterfaceVersion",
        "DXVK_DXGI.DLL",
        "OpenAdapter10_2",
    ):
        require(proof in VERIFIER, f"package verifier does not prove {proof}")
        checks += 1

    print(f"render-package: OK ({checks} checks; atomic real userspace bundle)")


if __name__ == "__main__":
    main()
