#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host guards for the offline AppleBcmWifi candidate deployment lane."""

import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ACTION = ROOT / "integration/hardware/m2-pro/ans-nvme/apple-bcm-wifi-candidate-install.cmd"
BUILDER = ROOT / "tools/build-j414s-apple-bcm-wifi-candidate-winpe.sh"


class AppleBcmWifiCandidateWinpeContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.action = ACTION.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")

    def test_offline_target_is_read_gated_before_any_write(self):
        nvme = self.action.index('drvload.exe "%STAGE%package\\AppleNvme.inf"')
        gate = self.action.index('aurora-readgate.exe" --locate-windows')
        dism = self.action.index("/Add-Driver")
        copy = self.action.index('copy /y "!CANDIDATE!" "!TARGET!"')
        self.assertLess(nvme, gate)
        self.assertLess(gate, dism)
        self.assertLess(dism, copy)

    def test_exact_candidate_is_in_driverstore_before_direct_copy(self):
        scan = self.action.index("call :find_staged_candidate")
        remove = self.action.index("call :remove_superseded_packages")
        copy = self.action.index('copy /y "!CANDIDATE!" "!TARGET!"')
        self.assertLess(scan, copy)
        self.assertLess(scan, remove)
        self.assertLess(remove, copy)
        self.assertIn('call :hash_file "%%F" "!CANDIDATE_SYS_SHA!"', self.action)
        self.assertIn('call :hash_file "!TARGET!" "!CANDIDATE_SYS_SHA!"', self.action)

    def test_superseded_bound_oem_packages_are_removed_fail_closed(self):
        removal = self.action[self.action.index(":remove_superseded_packages") :]
        self.assertIn("__CANDIDATE_DRIVER_VER__", self.action)
        self.assertIn('find.exe /i "VEN_14E4&DEV_4433"', removal)
        self.assertIn('find.exe /i "VEN_14E4&DEV_4434"', removal)
        self.assertIn('find.exe /i "DriverVer = !CANDIDATE_DRIVER_VER!"', removal)
        self.assertIn("/Remove-Driver /Driver:%%~nxF", removal)
        self.assertIn("if !CANDIDATE_OEM_COUNT! LSS 1 exit /b 1", removal)
        # The final sweep must fail closed on ANY surviving Wi-Fi INF whose
        # DriverVer is not the candidate's, so PnP cannot rebind the old
        # package on the next boot.
        sweep = removal[removal.rindex('call :is_candidate_inf "%%F"') :]
        self.assertIn("if errorlevel 1 exit /b 1", sweep)

    def test_candidate_driverver_is_derived_from_the_packaged_inf(self):
        # Runs 0.64-v1 and 0.65-v1 failed because the builder hardcoded the
        # DriverVer DATE (08/05/2026) while the packaged INF said 08/06/2026;
        # :is_candidate_inf then matched nothing and every install aborted at
        # superseded-package removal with the old driver still bound.
        self.assertNotIn("08/05/2026", self.builder)
        self.assertNotRegex(self.builder, r'"\d{2}/\d{2}/\d{4},\$version"')
        self.assertIn("driver_ver=$(awk -F= '/^DriverVer", self.builder)
        self.assertIn('grep -Fq "DriverVer = $driver_ver"', self.builder)
        self.assertIn('"$driver_ver"', self.builder)
        # The installer must also verify the embedded value against the very
        # INF it is about to install, before writing anything.
        selfcheck = self.action.index(
            'find.exe /i "DriverVer = %CANDIDATE_DRIVER_VER%" '
            '"%STAGE%candidate-wifi\\AppleBcmWifi.inf"'
        )
        self.assertLess(selfcheck, self.action.index("certutil.exe -addstore"))
        self.assertIn("abort_selfcheck", self.action)
        self.assertIn("embedded-driverver-mismatch", self.action)

    def test_staging_is_idempotent_over_a_previous_partial_run(self):
        # Both failed runs left the exact candidate already staged in the
        # DriverStore, so a rerun must not depend on duplicate DISM adds.
        skip = self.action.index("AURORA_BCM_WIFI_CANDIDATE_DISM_SKIPPED")
        dism = self.action.index("/Add-Driver")
        self.assertLess(skip, dism)
        self.assertIn("call :count_candidate_oem", self.action)
        self.assertIn("if not defined CANDIDATE_OEM set \"CANDIDATE_OEM=%%~nxF\"", self.action)

    def test_prior_verdicts_are_replayed_onto_the_framebuffer(self):
        self.assertIn("AURORA_BCM_WIFI_CANDIDATE_PRIOR_RESULT", self.action)
        self.assertIn('type "!WINVOL!\\AuroraWifiDeployment\\%%P\\LAST-RESULT.txt"', self.action)

    def test_failed_install_disables_wifi_so_windows_still_boots(self):
        failsafe = self.action[self.action.index(":failsafe_disable") :]
        self.assertIn('if /i "!VERDICT!"=="installed" exit /b 0', failsafe)
        self.assertIn('if not "!WINCOUNT!"=="1" exit /b 0', failsafe)
        self.assertIn("Services\\AppleBcmWifi", failsafe)
        self.assertIn("/v Start /t REG_DWORD /d 4 /f", failsafe)
        self.assertIn("AURORA_BCM_WIFI_CANDIDATE_FAILSAFE_DISABLED", failsafe)
        done = self.action[self.action.index(":done") :]
        self.assertIn("call :failsafe_disable", done)
        self.assertIn("call :persist_verdict", done)
        self.assertLess(done.index("call :failsafe_disable"), done.index("call :persist_verdict"))
        self.assertIn("failsafe_disabled=!FAILSAFE_DISABLED_COUNT!", self.action)

    def test_final_console_line_always_names_the_verdict(self):
        self.assertIn(
            'AURORA_BCM_WIFI_CANDIDATE_VERDICT verdict=!VERDICT! failsafe=!FAILSAFE_DISABLED_COUNT!',
            self.action,
        )
        self.assertIn("AURORA_BCM_WIFI_CANDIDATE_VERDICT verdict=installed failsafe=0", self.action)

    def test_stale_offline_devnode_binding_is_removed(self):
        unbind = self.action[self.action.index(":unbind_wifi_devnodes") :]
        self.assertIn("Enum\\PCI", unbind)
        self.assertIn("VEN_14E4&DEV_4434", unbind)
        self.assertIn('call :delete_value_if_present "%%I" Driver', unbind)
        self.assertIn('call :delete_value_if_present "%%I" Service', unbind)
        self.assertIn("Services\\AppleBcmWifi\\Enum", unbind)
        self.assertIn("WIFI_DEVNODE_NORMALIZED_COUNT", unbind)
        self.assertIn("AURORA_BCM_WIFI_CANDIDATE_DEVNODE_UNBOUND", self.action)

    def test_every_selectable_control_set_disables_legacy_routes(self):
        self.assertIn("for %%S in (Current Default LastKnownGood)", self.action)
        for value in (
            "TcmBackplaneRoute",
            "TcmAperturePostedProbe",
            "TcmApertureSizingQuirk",
            "TcmApertureSizingQuirkRan",
            "TcmApertureSizingQuirkStep",
        ):
            self.assertIn(value, self.action)

    def test_bluetooth_is_disabled_for_the_cross_function_ordering_experiment(self):
        self.assertIn("Services\\AppleBcmBluetooth", self.action)
        self.assertIn('/v Start /t REG_DWORD /d 4 /f', self.action)
        self.assertIn('if not "!BLUETOOTH_DISABLED_COUNT!"=="3"', self.action)
        self.assertIn("AURORA_BCM_WIFI_CANDIDATE_BLUETOOTH_DISABLED", self.action)

    def test_action_never_touches_hal_or_bcd_or_reboots(self):
        lowered = self.action.lower()
        self.assertNotIn("halextappleinterruptcontroller", lowered)
        self.assertNotIn("bcdedit", lowered)
        self.assertNotIn("wpeutil", lowered)
        self.assertNotIn("shutdown.exe", lowered)

    def test_builder_reads_payload_and_completed_image_back(self):
        for path in (
            "candidate-wifi/AppleBcmWifi.inf",
            "candidate-wifi/AppleBcmWifi.sys",
            "candidate-wifi/AppleBcmWifi.cat",
            "package/AppleNvme.inf",
            "readgate/aurora-readgate.exe",
        ):
            self.assertIn(path, self.builder)
        self.assertIn('$completed_mount/sources/boot.wim', self.builder)
        self.assertIn('$completed_mount/efi/microsoft/boot/bcd', self.builder)
        self.assertIn("b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792", self.builder)
        self.assertIn("9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e", self.builder)


if __name__ == "__main__":
    unittest.main()
