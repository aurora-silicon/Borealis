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
    def test_native_timer_bridge_uses_the_t8142_gtdt_virtual_gsiv(self):
        self.assertIn("PcdArmArchTimerVirtIntrNum|18", T8142_DSC)
        self.assertIn("NTASI_GIC_GTDT_VIRTUAL_LINE UINT32_C(18)", HAL)


if __name__ == "__main__":
    unittest.main()
