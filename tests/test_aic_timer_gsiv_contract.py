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

    def test_controller_eoi_requests_generation_safe_timer_completion(self):
        start = HAL.index("\nstatic VOID AppleAicEndOfInterrupt(")
        end = HAL.index("\nstatic NTSTATUS\nAppleAicSetLineState(", start)
        eoi = HAL[start:end]

        self.assertIn("gNtasiAicTimerEoiCount", eoi)
        # The timer identities are matched BY VALUE against `Token`, not against
        # `RawEvent`.  `Token` is the published GSIV the HAL extension ABI hands
        # back through AcceptAndGetSource's `Line`; `RawEvent` is the real AIC
        # EVENT word and only exists once an active-stack entry has matched, so
        # an unmatched processor-local completion has no RawEvent to test.  This
        # assertion named RawEvent before that distinction was understood, which
        # is the same confusion that let every hardware completion be swallowed.
        self.assertIn("Token == NTASI_AIC_FIQ_GUEST_PHYS", eoi)
        self.assertIn("NtasiTimerReflectCall(UINT64_C(17))", eoi)
        self.assertIn("Token == NTASI_AIC_FIQ_GUEST_VIRT", eoi)
        self.assertIn("NtasiTimerReflectCall(UINT64_C(18))", eoi)
        self.assertIn("only for (pending && !unread)", eoi)
        self.assertNotIn("NTASI_GIC_GTDT_PHYSICAL_LINE", HAL)


if __name__ == "__main__":
    unittest.main()
