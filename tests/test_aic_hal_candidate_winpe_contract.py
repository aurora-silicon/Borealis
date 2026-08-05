#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host guards for the offline native-AIC HAL candidate deployment lane."""

import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
ACTION = REPO / "integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-install.cmd"
SHELL = REPO / "integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-winpeshl.ini"
BUILDER = REPO / "tools/build-j414s-aic-hal-candidate-winpe.sh"

CANDIDATE_SHA = (
    "22ad39d4a65dbd0b233aeb94a3f9f246e71aa2ca04972ec5acd2ab30f837dad4"
)
BASELINE_SHA = (
    "1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35"
)
READGATE_SHA = (
    "0d8d978010c6d66260c1b464975e902781082c15146468a30bf3736ba620f73f"
)


class AicHalCandidateWinpeContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.action = ACTION.read_text(encoding="utf-8")
        cls.shell = SHELL.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")

    def test_payloads_and_target_state_are_hash_pinned_before_copy(self):
        self.assertIn(CANDIDATE_SHA, self.action)
        self.assertIn(BASELINE_SHA, self.action)
        payload = self.action.index("AURORA_AIC_CANDIDATE_PAYLOADS")
        target = self.action.index("AURORA_AIC_CANDIDATE_BASELINE_CONFIRMED")
        copy = self.action.index('copy /y "!CANDIDATE!" "!TARGET!"')
        self.assertLess(payload, target)
        self.assertLess(target, copy)
        self.assertIn(
            'call :hash_file "!TARGET!" "!BASELINE_SHA!"',
            self.action[:copy],
        )
        self.assertIn(
            'call :hash_file "!TARGET!" "!CANDIDATE_SHA!"',
            self.action[copy:],
        )

    def test_all_selectable_control_sets_are_bound_before_copy(self):
        binding = self.action.index("for %%S in (Current Default LastKnownGood)")
        copy = self.action.index('copy /y "!CANDIDATE!" "!TARGET!"')
        self.assertLess(binding, copy)
        self.assertIn(
            "Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008",
            self.action,
        )
        self.assertIn(
            "/d HalExtAppleInterruptController.dll /f", self.action
        )

    def test_failed_candidate_copy_restores_and_verifies_baseline(self):
        rollback = self.action[self.action.index(":rollback") :]
        rollback_copy = rollback.index('copy /y "!BASELINE!" "!TARGET!"')
        rollback_hash = rollback.index(
            'call :hash_file "!TARGET!" "!BASELINE_SHA!"'
        )
        self.assertLess(rollback_copy, rollback_hash)
        self.assertIn("use the separate v17 baseline recovery image", rollback)

    def test_action_never_reboots_or_changes_bcd(self):
        lowered = self.action.lower()
        self.assertNotIn("wpeutil", lowered)
        self.assertNotIn("shutdown.exe", lowered)
        self.assertNotIn("bcdedit", lowered)
        self.assertGreaterEqual(lowered.count("cmd.exe /k"), 2)
        self.assertIn("AURORA_AIC_CANDIDATE_NO_BCD_CHANGES", self.action)

    def test_winpe_loads_only_nvme_for_offline_access(self):
        self.assertIn('drvload.exe "%STAGE%package\\AppleNvme.inf"', self.action)
        self.assertNotIn("AppleSerial", self.action)
        self.assertIn("aurora-readgate.exe\" --locate-windows", self.action)

    def test_builder_pins_every_hardware_proven_input(self):
        for digest in (
            CANDIDATE_SHA,
            BASELINE_SHA,
            READGATE_SHA,
            "b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792",
            "9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e",
            "dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7",
        ):
            self.assertIn(digest, self.builder)
        self.assertIn("current_digest == $calculated_digest", self.builder)
        self.assertIn(
            "Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)",
            self.builder,
        )

    def test_builder_reads_every_critical_file_back_from_the_wim(self):
        for path in (
            "aic-hal-candidate-install.cmd",
            "NTASI-AIC-CANDIDATE.TAG",
            "candidate/HalExtAppleInterruptController.dll",
            "recovery/HalExtAppleInterruptController.dll",
            "recovery/HOLD",
            "readgate/aurora-readgate.exe",
        ):
            self.assertIn(path, self.builder)
        self.assertGreaterEqual(self.builder.count("cmp -s"), 10)

    def test_builder_reads_the_completed_gpt_fat_image_back(self):
        self.assertIn('hdiutil attach -readonly -nobrowse -plist "$ramdisk"', self.builder)
        self.assertIn('$ramdisk_mount/sources/boot.wim', self.builder)
        self.assertIn('$ramdisk_mount/efi/microsoft/boot/bcd', self.builder)
        self.assertIn('$ramdisk_mount/efi/microsoft/boot/bootmgfw.efi', self.builder)

    def test_shell_launches_the_guarded_action(self):
        self.assertIn("aic-hal-candidate-install.cmd", self.shell)
        self.assertNotIn("aic-hal-recovery.cmd", self.shell)


if __name__ == "__main__":
    unittest.main()
