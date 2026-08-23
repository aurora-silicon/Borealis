#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static safety gate for the KIF probe (compat/tritonKif.c).

The probe measures whether the D3D runtime's kernel callback table can serve
as Honeykrisp's kernel interface on the RUNTIME device -- the first increment
of collapsing the two-D3DKMT-device split. It runs INSIDE live processes
(including DWM through the standard entry point), so its safety invariants are
load-bearing and are pinned here rather than trusted to review:

  * gated on a writable ProgramData file, never a registry key or reboot;
  * once per process;
  * the EARLY entry point (inside CreateDevice, the adapter-reject hazard)
    must refuse an empty process filter, so it can never fire in DWM;
  * every kernel object it creates is torn down;
  * it can never fail CreateDevice or present.
"""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
KIF = (ROOT / "umd/compat/tritonKif.c").read_text(encoding="utf-8")
KIF_H = (ROOT / "umd/compat/tritonKif.h").read_text(encoding="utf-8")
DDI = (ROOT / "umd/vendor/triton/tritonDDI.c").read_text(encoding="utf-8")
PRESENT = (ROOT / "umd/compat/tritonPresent.c").read_text(encoding="utf-8")
BUILD = (ROOT / "umd/build-macos.sh").read_text(encoding="utf-8")


class KifProbeSafety(unittest.TestCase):
    def test_gated_on_file_not_registry(self) -> None:
        self.assertIn("kif-probe.on", KIF)
        self.assertIn("kif-probe-early.on", KIF)
        # No registry surface: the probe must be armable/disarmable over ssh
        # against a live guest without a reboot.
        for forbidden in ("RegOpenKey", "RegQueryValue", "RegGetValue"):
            self.assertNotIn(forbidden, KIF)

    def test_once_per_process(self) -> None:
        self.assertIn("InterlockedCompareExchange(&kifProbeState, 1, 0)", KIF)

    def test_early_probe_refuses_empty_filter(self) -> None:
        # tritonKifMaybeProbeEarly must pass empty_filter_matches_any = FALSE,
        # so an unfiltered early gate never arms DWM's CreateDevice.
        early = KIF[KIF.index("tritonKifMaybeProbeEarly"):]
        early = early[: early.index("tritonKifMaybeProbeStandard")]
        self.assertIn("kifGateOpen(KIF_GATE_EARLY, FALSE)", early)
        standard = KIF[KIF.index("tritonKifMaybeProbeStandard"):]
        self.assertIn("kifGateOpen(KIF_GATE_STANDARD, TRUE)", standard)

    def test_teardown_present_for_every_object(self) -> None:
        for token in (
            "pfnDestroyPagingQueueCb",
            "pfnDestroyContextCb",
            "pfnDestroySynchronizationObjectCb",
            "teardown DeallocateCb",
            "teardown FreeGpuVaCb",
        ):
            self.assertIn(token, KIF)

    def test_probe_uses_runtime_device_handle(self) -> None:
        # Every callback must target the runtime device handle, never a
        # honeykrisp-created device.
        self.assertIn("HANDLE hDev = pD->hRTDevice.handle;", KIF)
        self.assertIn("pfnCreatePagingQueueCb(hDev,", KIF)
        self.assertIn("pfnMakeResidentCb(hDev,", KIF)

    def test_umd_private_allocation_has_no_runtime_resource(self) -> None:
        # The load-bearing measurement: a Honeykrisp-shaped allocation carries
        # the pinned 32-byte AGXW blob and NO runtime resource.
        self.assertIn("allocate.hResource = NULL", KIF)
        self.assertIn("AGXW_ALLOC_PRIVATE_VERSION", KIF)
        self.assertIn("agxw_alloc_private_validate(&priv, sizeof(priv))", KIF)

    def test_pinned_reservation_measured(self) -> None:
        # CONTRACT.md SS4.3: the port depends on BaseAddress pinning, so the
        # probe must re-reserve the exact freed base and check it came back.
        self.assertIn("reserve.BaseAddress = va0;", KIF)
        self.assertIn("reserve.VirtualAddress == va0", KIF)

    def test_wired_into_both_call_sites(self) -> None:
        self.assertIn("tritonKifMaybeProbeEarly(p);", DDI)
        self.assertIn("tritonKifMaybeProbeStandard(pD);", PRESENT)
        self.assertIn('#include "tritonKif.h"', DDI)
        self.assertIn('#include "tritonKif.h"', PRESENT)

    def test_built_into_umd_and_harness(self) -> None:
        self.assertIn('"$port/compat/tritonKif.c"', BUILD)
        self.assertIn("aurora-kifprobe.exe", BUILD)


if __name__ == "__main__":
    unittest.main()
