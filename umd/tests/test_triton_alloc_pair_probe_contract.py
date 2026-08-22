#!/usr/bin/env python3
"""Static safety/ABI gate for the disposable direct-scanout probe."""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
RESOURCE = (ROOT / "umd/compat/tritonResource.c").read_text(encoding="utf-8")
PROBE = (ROOT / "umd/probe/aurora_allocpair_probe.c").read_text(
    encoding="utf-8"
)
BUILD = (ROOT / "umd/build-macos.sh").read_text(encoding="utf-8")
RUNNER = (ROOT / "tools/gputriage/alloc-pair-probe.sh").read_text(
    encoding="utf-8"
)


class AllocatePairProbeContract(unittest.TestCase):
    @staticmethod
    def direct_helper() -> str:
        return RESOURCE[
            RESOURCE.index("tritonAllocateDirectScanout(") :
            RESOURCE.index("tritonRunDirectScanoutProbe(")
        ]

    @staticmethod
    def probe_body() -> str:
        return RESOURCE[
            RESOURCE.index("tritonRunDirectScanoutProbe(") :
            RESOURCE.index("static HRESULT\ntritonCreateAliasedTexture2D")
        ]

    def test_double_guard_and_unique_texture_shape(self) -> None:
        for token in (
            '"aurora-allocpair-probe.exe"',
            '"AURORA_ALLOC_PAIR_PROBE"',
            "strcmp(enabled, \"1\")",
            "TRITON_ALLOC_PAIR_PROBE_WIDTH 257u",
            "TRITON_ALLOC_PAIR_PROBE_HEIGHT 129u",
            "args->pPrimaryDesc == NULL",
            "bind == D3D11_BIND_SHADER_RESOURCE",
        ):
            self.assertIn(token, RESOURCE)
        self.assertIn("SetEnvironmentVariableA(ALLOC_PAIR_PROBE_ENV, \"1\")", PROBE)
        self.assertIn("desc.Width = ALLOC_PAIR_PROBE_WIDTH", PROBE)
        self.assertIn("desc.Height = ALLOC_PAIR_PROBE_HEIGHT", PROBE)

    def test_probe_performs_no_gpu_work_or_presentation(self) -> None:
        for forbidden in (
            "CreateSwapChain",
            "Present(",
            "Draw(",
            "Dispatch(",
            "ClearRenderTargetView",
            "Flush(",
        ):
            self.assertNotIn(forbidden, PROBE)
        self.assertIn("ID3D11Device_CreateTexture2D", PROBE)

    def test_one_allocation_uses_the_real_runtime_resource(self) -> None:
        direct = self.direct_helper()
        probe = self.probe_body()
        self.assertIn("allocate.hResource = hRTResource.handle", direct)
        self.assertIn("allocate.NumAllocations = 1u", direct)
        self.assertEqual(direct.count("pfnAllocateCb("), 1)
        self.assertEqual(probe.count("tritonAllocateDirectScanout("), 1)

    def test_exact_callback_private_data_shapes(self) -> None:
        body = self.direct_helper()
        for token in (
            "resource_private.allocation_count = 1u",
            "allocate.pPrivateDriverData = &resource_private",
            "AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE |",
            "AGXW_ALLOC_DIRECT_SCANOUT",
            "AGXW_ALLOC_NO_CPU_MAP",
            "info.Flags.Primary = 1u",
        ):
            self.assertIn(token, body)
        for forbidden in (
            "AGXW_ALLOC_SCANOUT_DONOR",
            "AGXW_ALLOC_ADOPT_EXISTING",
            "AGXW_ALLOC_PITCH_ALIGN128",
        ):
            self.assertNotIn(forbidden, body)

    def test_equal_64k_rounded_sizes(self) -> None:
        direct = self.direct_helper()
        probe = self.probe_body()
        self.assertIn("used_bytes + AGXW_WDDM_LARGE_PAGE_MASK", probe)
        self.assertIn("allocation_private.size = allocation_size", direct)
        self.assertNotIn("donor_private", direct)
        self.assertNotIn("adopter_private", direct)

    def test_pid_lock_and_resource_cleanup(self) -> None:
        direct = self.direct_helper()
        probe = self.probe_body()
        self.assertNotIn("AcquireSRWLockExclusive", direct)
        self.assertNotIn("ReleaseSRWLockExclusive", direct)
        imported = probe.index("tritonOpenLocalAllocationTexture(")
        release_import = probe.index("ID3D11Resource_Release(imported)")
        deallocate = probe.index("deallocate.hResource = hRTResource.handle")
        self.assertLess(imported, release_import)
        self.assertLess(release_import, deallocate)
        self.assertNotIn("deallocate.HandleList", probe)

    def test_probe_exercises_borrowed_import_and_requires_it_to_pass(self) -> None:
        probe = self.probe_body()
        self.assertIn(
            "pD, &desc, allocation, &imported", probe
        )
        self.assertIn("SUCCEEDED(import_hr)", probe)
        self.assertIn("import_hr=0x%08lx", probe)

    def test_verdict_build_and_interactive_runner(self) -> None:
        self.assertIn('TR_LOG("DIRECT_SCANOUT_PROBE verdict=%s', RESOURCE)
        self.assertIn('printf("ALLOC_PAIR_PROBE PASS', PROBE)
        self.assertIn("setvbuf(stdout, NULL, _IONBF, 0)", PROBE)
        self.assertIn("ALLOC_PAIR_PROBE create_texture begin", PROBE)
        self.assertIn("ALLOC_PAIR_PROBE release begin", PROBE)
        self.assertIn("aurora-allocpair-probe.exe", BUILD)
        self.assertIn("IMAGE_FILE_MACHINE_ARM64", BUILD)
        self.assertIn("run-in-session.sh", RUNNER)
        self.assertIn("ALLOC_PAIR_PROBE verdict=", RUNNER)
        self.assertIn("KMD_ATOMIC key=", RUNNER)
        self.assertIn("AURORA_ALLOC_PAIR_FULL_COUNTERS", RUNNER)
        self.assertIn("KMD_DELTA", RUNNER)


if __name__ == "__main__":
    unittest.main()
