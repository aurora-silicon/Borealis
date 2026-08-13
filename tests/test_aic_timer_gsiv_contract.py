#!/usr/bin/env python3
"""Keep the native-AIC timer bridge aligned with the T8142 Mu GTDT."""

from pathlib import Path
import unittest


REPO = Path(__file__).resolve().parents[1]
HAL = (
    REPO / "drivers" / "AicHal" / "HalExtAppleInterruptController.c"
).read_text(encoding="utf-8")
T8142_DSC = (
    REPO.parent
    / "mu"
    / "Silicon"
    / "Apple"
    / "T8142FamilyPkg"
    / "T8142FamilyPkg.dsc.inc"
).read_text(encoding="utf-8")


class AicTimerGsivContractTests(unittest.TestCase):
    def test_native_timer_repost_uses_the_t8142_gtdt_virtual_gsiv(self):
        self.assertIn("PcdArmArchTimerIntrNum|17", T8142_DSC)
        self.assertIn("PcdArmArchTimerVirtIntrNum|18", T8142_DSC)
        self.assertIn("NTASI_GIC_GTDT_VIRTUAL_LINE UINT32_C(18)", HAL)

    def test_controller_eoi_does_not_rearm_the_timer_reflector(self):
        start = HAL.index("\nstatic VOID AppleAicEndOfInterrupt(")
        end = HAL.index("\nstatic NTSTATUS\nAppleAicSetLineState(", start)
        eoi = HAL[start:end]

        self.assertIn("gNtasiAicTimerEoiCount", eoi)
        self.assertNotIn("NtasiTimerReflectCall", eoi)
        self.assertNotIn("NTASI_GIC_GTDT_PHYSICAL_LINE", HAL)
        self.assertIn("timer-write/repost path owns reflection completion", eoi)


if __name__ == "__main__":
    unittest.main()
