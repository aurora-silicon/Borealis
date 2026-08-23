#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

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
UMD_BUILDER = (ROOT / "umd/build-macos.sh").read_text()
DXVK_BUILDER = (ROOT / "gpu/dxvk-port/build-d3d11-windows.sh").read_text()
DXVK_SYNC_PATCH = (
    ROOT / "gpu/dxvk-port/patches/0004-windows-lost-wake-fallback.patch"
).read_text()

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
    # The production floor is REACHING 0068; a manifest whose range extends
    # beyond it (0069+) is a superset and must not fail the package.  The
    # builder therefore extracts the range end and compares numerically.
    require("0030 through [0-9]{4}" in BUILDER and
            "honeykrisp_patch_end" in BUILDER and
            "-lt 68" in BUILDER and
            "HONEYKRISP_RENDER_AB_PACKAGE" in BUILDER and
            "diagnostic legacy-render A/B" in BUILDER,
            "package builder neither requires production through-0068 nor "
            "isolates the explicit diagnostic render A/B")
    checks += 1

    sync_additions = "\n".join(
        line[1:] for line in DXVK_SYNC_PATCH.splitlines()
        if line.startswith("+") and not line.startswith("+++")
    )
    for proof in (
        "TryAcquireSRWLockExclusive",
        "TryAcquireSRWLockShared",
        "TryEnterCriticalSection",
        "lock.unlock();",
        "Sleep(1);",
        "std::chrono::steady_clock",
    ):
        require(proof in sync_additions,
                f"DXVK Windows lost-wake fallback does not contain {proof}")
        checks += 1
    require("patch_list=($port/patches/*.patch(N))" in DXVK_BUILDER,
            "DXVK UMD build does not apply the complete ordered patch set")
    checks += 1
    require("0004-windows-lost-wake-fallback.patch" in UMD_BUILDER,
            "Triton UMD build does not reject a stale DXVK backend")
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
