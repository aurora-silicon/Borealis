#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Compile-time contract for zero-cost production GPU diagnostics."""

import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
TRITON_LOG = (ROOT / "umd/vendor/triton/triton_log.h").read_text(
    encoding="utf-8"
)
NPT_COMMON = (ROOT / "umd/compat/npt_common.h").read_text(encoding="utf-8")
NPT_LOG = (ROOT / "umd/compat/npt_log.c").read_text(encoding="utf-8")
TRITON_QUERY = (ROOT / "umd/vendor/triton/tritonQuery.c").read_text(
    encoding="utf-8"
)
TRITON_DXGI = (ROOT / "umd/compat/tritonDxgi.c").read_text(encoding="utf-8")
UMD_BUILD = (ROOT / "umd/build-macos.sh").read_text(encoding="utf-8")
HK_BUILD = (ROOT / "gpu/honeykrisp-port/build-windows.sh").read_text(
    encoding="utf-8"
)
PACKAGE_BUILD = (
    ROOT / "tools/internal/driver/build-apple-agx-wddm-package.sh"
).read_text(encoding="utf-8")
HK_DIAG_PATCH = (
    ROOT
    / "gpu/honeykrisp-port/patches/0082-compile-gate-Windows-forensics.patch"
).read_text(encoding="utf-8")
HK_BRIDGE_APPLY = (
    ROOT / "gpu/honeykrisp-port/bridge/apply-bridge.sh"
).read_text(encoding="utf-8")
INF = (ROOT / "drivers/AppleAgxWddm/AppleAgxWddm.inx").read_text(
    encoding="utf-8"
)
KMD = "\n".join(
    (ROOT / path).read_text(encoding="utf-8")
    for path in (
        "drivers/AppleAgxWddm/km/AppleAgxWddm.c",
        "drivers/AppleAgxWddm/km/AppleAgxWddmProbe.c",
        "drivers/AppleAgxWddm/km/AppleAgxWddm.h",
    )
)


class GpuDiagContract(unittest.TestCase):
    def test_triton_hot_path_logging_is_level_two_only(self) -> None:
        self.assertIn("#if AGX_GPU_DIAG >= 2", TRITON_LOG)
        quiet = TRITON_LOG[TRITON_LOG.index("#else", TRITON_LOG.index("#if AGX_GPU_DIAG >= 2")) :]
        self.assertIn("#define TR_LOG(...) ((void)0)", quiet)
        self.assertIn("#define TR_STUB(...) ((void)0)", quiet)
        self.assertIn("#if AGX_GPU_DIAG >= 2", NPT_COMMON)
        self.assertIn("#define npt_log(...) ((void)0)", NPT_COMMON)
        self.assertIn("#if AGX_GPU_DIAG >= 2\n#include <signal.h>", NPT_LOG)

    def test_builds_default_to_zero_and_validate_domain(self) -> None:
        self.assertIn("gpu_diag=${AGX_GPU_DIAG:-0}", UMD_BUILD)
        self.assertIn("-DAGX_GPU_DIAG=$gpu_diag", UMD_BUILD)
        self.assertIn("gpu_diag=${AGX_GPU_DIAG:-0}", HK_BUILD)
        self.assertIn("-DAGX_GPU_DIAG=$gpu_diag", HK_BUILD)
        self.assertNotIn("HONEYKRISP_UAT_DIAG", HK_BUILD)
        self.assertIn("0082-compile-gate-Windows-forensics.patch", HK_BUILD)
        self.assertGreaterEqual(HK_DIAG_PATCH.count("#if AGX_GPU_DIAG >= 2"), 6)
        self.assertIn("#define ntagx_bo_log_enabled() false", HK_DIAG_PATCH)
        self.assertIn(
            "#define ntagx_completion_counters_report(...) ((void)0)",
            HK_DIAG_PATCH,
        )
        self.assertGreaterEqual(HK_BRIDGE_APPLY.count("#if AGX_GPU_DIAG >= 2"), 2)
        for source in (UMD_BUILD, HK_BUILD):
            self.assertRegex(source, r"0\|1\|2\)\s*;;")
            self.assertIn('print "GPU diagnostics: $gpu_diag"', source)
        self.assertIn("gpu_diag=${AGX_GPU_DIAG:-0}", PACKAGE_BUILD)
        self.assertIn(
            'grep -Fxq "GPU diagnostics: $gpu_diag" "$manifest"',
            PACKAGE_BUILD,
        )
        self.assertIn("$umd_build/TRITON-BUILD-MANIFEST.txt", PACKAGE_BUILD)

    def test_kmd_defaults_off_and_forensic_package_is_explicit(self) -> None:
        self.assertRegex(
            INF,
            r"(?m)^HKR,,AgxwDiagnosticsLevel,0x00010001,2\s*$",
        )
        self.assertIn(
            "This is a bounded correctness A/B with CDD still disabled and full\n"
            "; diagnostics retained.",
            INF,
        )
        self.assertIn(
            "adapter->TunableDiagnosticsLevel = (LONG)AGXW_DIAG_LEVEL_OFF;",
            KMD,
        )
        self.assertIn("value = AGXW_DIAG_LEVEL_OFF;", KMD)
        null_gate = KMD[KMD.index("AgxwDiagnosticsLevel(") :]
        self.assertIn("return AGXW_DIAG_LEVEL_OFF;", null_gate)

    def test_capability_sweeps_do_not_emit_per_query_file_logs(self) -> None:
        self.assertNotIn('TR_LOG("CheckMSQL', TRITON_QUERY)
        self.assertNotIn('TR_LOG("CheckFormatSupport', TRITON_QUERY)

    def test_present_content_readback_is_separately_opt_in(self) -> None:
        probe = TRITON_DXGI[
            TRITON_DXGI.index("static void tritonPresentProbeContent") :
            TRITON_DXGI.index("static HRESULT\ntritonSubmitPresent")
        ]
        self.assertIn('"TRITON_PRESENT_CONTENT_PROBE"', probe)
        self.assertLess(
            probe.index("if (probe_enabled == 0)"),
            probe.index("ID3D11Device1_CreateTexture2D"),
        )
        self.assertLess(
            probe.index("if (probe_enabled == 0)"),
            probe.index("ID3D11DeviceContext1_CopySubresourceRegion"),
        )


if __name__ == "__main__":
    unittest.main()
