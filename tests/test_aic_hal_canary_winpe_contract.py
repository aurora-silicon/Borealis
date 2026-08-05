#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host guards for the RAM-only native-AIC HAL WinPE canary."""

import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
ACTION = REPO / "integration/hardware/m2-pro/ans-nvme/aic-hal-canary.cmd"
SHELL = REPO / "integration/hardware/m2-pro/ans-nvme/aic-hal-canary-winpeshl.ini"
BUILDER = REPO / "tools/build-j414s-aic-hal-canary-winpe.sh"
FAT_BUILDER = REPO / "tools/build-winpe-fat-ramdisk.sh"


class AicHalCanaryWinpeContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.action = ACTION.read_text(encoding="utf-8")
        cls.shell = SHELL.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")
        cls.fat_builder = FAT_BUILDER.read_text(encoding="utf-8")

    def test_canary_loads_the_candidate_as_winpes_live_hal(self):
        self.assertIn(
            "\\\\Windows\\\\System32\\\\HalExtAppleInterruptController.dll",
            self.builder,
        )
        self.assertIn(
            "\\\\ControlSet001\\\\Control\\\\OSExtensionDatabase\\\\VEN_APPL&DEV_0008",
            self.builder,
        )
        self.assertIn(
            "string:HalExtAppleInterruptController.dll",
            self.builder,
        )
        self.assertNotIn(
            "string:\\\\SystemRoot\\\\System32\\\\HalExtAppleInterruptController.dll",
            self.builder,
        )
        self.assertIn("AURORA_AIC_CANARY_HAL_PAYLOAD_PRESENT", self.action)
        self.assertNotIn("AURORA_AIC_CANARY_HAL_LIVE", self.action)

    def test_canary_never_writes_internal_windows(self):
        lowered = self.action.lower()
        for forbidden in (
            "reg.exe", "reg add", "reg load", "bcdedit", "diskpart",
            "dism.exe", "format.com", "shutdown.exe", "wpeutil",
            "\\windows\\system32\\config\\system",
        ):
            self.assertNotIn(forbidden, lowered)
        self.assertNotIn("AURORA_WINDOWS_VOLUME=", self.action)
        self.assertNotIn("copy /y", lowered)
        self.assertIn("--locate-windows", self.action)
        self.assertIn("internal_storage_write_policy=forbidden", self.builder)

    def test_only_ram_paths_receive_command_output(self):
        self.assertIn('set "OUT=X:\\results"', self.action)
        for line in self.action.splitlines():
            if ">" in line and not line.lstrip().startswith("rem"):
                self.assertIn("%OUT%", line)

    def test_nvme_interrupt_path_is_exercised_before_pass(self):
        load = self.action.index("drvload.exe")
        gate = self.action.index('aurora-readgate.exe" --locate-windows', load)
        passed = self.action.index("AURORA_AIC_CANARY_GUEST_PASS candidate=")
        self.assertLess(load, gate)
        self.assertLess(gate, passed)
        self.assertIn("if errorlevel 1 goto abort_nvme", self.action)
        self.assertIn("if errorlevel 1 goto abort_gate", self.action)

    def test_builder_is_based_on_the_hardware_proven_winpe(self):
        for digest in (
            "b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792",
            "9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e",
        ):
            self.assertIn(digest, self.builder)
        self.assertIn('export "$base_wim" 2 "$boot_wim"', self.builder)
        self.assertIn("--compress=LZX --boot --check", self.builder)
        self.assertIn("Image Count:", self.builder)
        self.assertIn("Boot Index:", self.builder)

    def test_builder_authenticates_and_tests_the_candidate(self):
        self.assertIn(
            "Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)",
            self.builder,
        )
        self.assertIn("current_digest == $calculated_digest", self.builder)
        self.assertIn("tests.test_aic_hal_hardware_contract", self.builder)
        self.assertIn("tests.test_native_aic_contract", self.builder)
        self.assertIn("run-host-tests.sh", self.builder)

    def test_live_dll_hive_and_fat_are_read_back(self):
        self.assertGreaterEqual(self.builder.count("cmp -s"), 9)
        self.assertIn("readback_binding", self.builder)
        self.assertIn("hdiutil attach -readonly", self.builder)
        self.assertIn('$ramdisk_mount/sources/boot.wim', self.builder)
        self.assertIn('$ramdisk_mount/efi/microsoft/boot/bcd', self.builder)

    def test_canary_uses_bounded_fat_slack(self):
        self.assertIn("WINPE_FAT_SLACK_MIB=32", self.builder)
        self.assertIn("slack_mib=${WINPE_FAT_SLACK_MIB:-128}", self.fat_builder)
        self.assertIn("content_bytes + slack_mib * 1024 * 1024", self.fat_builder)

    def test_outer_shell_holds_success_and_failure(self):
        self.assertIn("aic-hal-canary.cmd", self.shell)
        self.assertIn("cmd.exe, /k ", self.shell)
        self.assertNotIn("cmd.exe, /c ", self.shell)

    def test_runbook_keeps_gpu_node_unpublished_during_aic_canary(self):
        runbook = (REPO / "docs/native-aic-hal-deployment.md").read_text(
            encoding="utf-8"
        )
        self.assertNotIn("--profile internal-storage \\", runbook)
        self.assertGreaterEqual(
            runbook.count("--profile internal-storage-gpu-noacpi"), 2
        )

    def test_guest_script_cannot_self_certify_hal_loading(self):
        self.assertIn("host must", self.action.lower())
        self.assertNotIn("AURORA_AIC_CANARY_PASS", self.action)
        self.assertIn("AURORA_AIC_CANARY_GUEST_PASS", self.action)


if __name__ == "__main__":
    unittest.main()
