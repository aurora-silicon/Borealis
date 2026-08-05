#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host guards for the offline AppleBcmWifi route recovery lane."""

import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
ACTION = REPO / "integration/hardware/m2-pro/ans-nvme/apple-bcm-wifi-route-recovery.cmd"
SHELL = REPO / "integration/hardware/m2-pro/ans-nvme/apple-bcm-wifi-route-recovery-winpeshl.ini"
BUILDER = REPO / "tools/build-j414s-apple-bcm-wifi-route-recovery-winpe.sh"


class AppleBcmWifiRouteRecoveryWinpeContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.action = ACTION.read_text(encoding="utf-8")
        cls.shell = SHELL.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")

    def test_only_experimental_wifi_parameters_are_written(self):
        for name in (
            "TcmBackplaneRoute",
            "TcmApertureSizingQuirk",
            "TcmApertureSizingQuirkRan",
            "TcmApertureSizingQuirkStep",
        ):
            self.assertIn(name, self.action)
        self.assertIn("Services\\AppleBcmWifi\\Parameters", self.action)
        self.assertIn("/t REG_DWORD /d 0 /f", self.action)
        lowered = self.action.lower()
        self.assertNotIn("copy /y", lowered)
        self.assertNotIn("dism.exe", lowered)
        self.assertNotIn("bcdedit", lowered)
        self.assertNotIn("wpeutil", lowered)

    def test_every_selectable_control_set_is_recovered(self):
        self.assertIn("for %%S in (Current Default LastKnownGood)", self.action)
        self.assertIn("if !CSNUM! LSS 1", self.action)
        self.assertIn("if !CSNUM! GTR 999", self.action)
        self.assertIn("reg.exe query \"!PARAM_KEY!\" /v %%V", self.action)
        self.assertIn('find.exe /i "0x0"', self.action)

    def test_storage_identity_is_proven_before_hive_write(self):
        nvme = self.action.index('drvload.exe "%STAGE%package\\AppleNvme.inf"')
        gate = self.action.index('aurora-readgate.exe" --locate-windows')
        load = self.action.index("reg.exe load HKLM\\AURORA_WIFI_SYSTEM")
        write = self.action.index('reg.exe add "!PARAM_KEY!"')
        self.assertLess(nvme, gate)
        self.assertLess(gate, load)
        self.assertLess(load, write)
        self.assertIn('if not "!WINCOUNT!"=="1"', self.action)

    def test_external_commands_are_immediately_guarded(self):
        checkpoints = (
            ('certutil.exe -addstore -f Root', 'if errorlevel 1 goto abort_cert_root'),
            ('certutil.exe -addstore -f CA', 'if errorlevel 1 goto abort_cert_intermediate'),
            ('certutil.exe -addstore -f TrustedPublisher', 'if errorlevel 1 goto abort_cert_publisher'),
            ('drvload.exe ', 'if errorlevel 1 goto abort_nvme'),
            ('aurora-readgate.exe" --locate-windows', 'if errorlevel 1 goto abort_gate'),
        )
        for command, guard in checkpoints:
            start = self.action.index(command)
            end = self.action.index("\n", start) + 1
            self.assertEqual(guard, self.action[end:].splitlines()[0])

    def test_shell_holds_after_action(self):
        self.assertIn("apple-bcm-wifi-route-recovery.cmd", self.shell)
        self.assertIn("AURORA_BCM_WIFI_RECOVERY_HOLD", self.action)
        self.assertIn("AURORA_BCM_WIFI_RECOVERY_ABORT", self.action)

    def test_builder_is_pinned_and_removes_hal_recovery_payloads(self):
        for digest in (
            "b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792",
            "9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e",
            "dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7",
        ):
            self.assertIn(digest, self.builder)
        self.assertIn("delete '\\\\Windows\\\\System32\\\\aic-hal-recovery.cmd'", self.builder)
        self.assertIn("delete '\\\\recovery\\\\HalExtAppleInterruptController.dll'", self.builder)
        self.assertIn("HAL payload survived", self.builder)
        self.assertIn("completed-ramdisk-attach.plist", self.builder)
        self.assertIn('$completed_mount/sources/boot.wim', self.builder)


if __name__ == "__main__":
    unittest.main()
