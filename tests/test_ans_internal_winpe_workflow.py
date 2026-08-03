"""Host-only contract for the minimal appended ANS deployment WinPE lane."""

from pathlib import Path
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]
LAUNCHER = ROOT / "targets/j414s/launch-windows.sh"
BUILDER = ROOT / "tools/build-j414s-ans-internal-winpe.sh"
FAT_BUILDER = ROOT / "tools/build-winpe-fat-ramdisk.sh"
ACTION = ROOT / "integration/hardware/m2-pro/ans-nvme/internal-winpe.cmd"
SHELL = ROOT / "integration/hardware/m2-pro/ans-nvme/internal-winpeshl.ini"
PREPARE = ROOT / "integration/qemu/nvme/prepare-apple-nvme-internal-boot.cmd"


class AnsInternalWinpeWorkflowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.launcher = LAUNCHER.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")
        cls.action = ACTION.read_text(encoding="utf-8")
        cls.prepare = PREPARE.read_text(encoding="utf-8")

    def test_host_scripts_parse(self) -> None:
        subprocess.run(["bash", "-n", str(LAUNCHER)], check=True)
        subprocess.run(["zsh", "-n", str(BUILDER)], check=True)
        subprocess.run(["zsh", "-n", str(FAT_BUILDER)], check=True)

    def test_direct_ramdisk_launch_is_exact_hash_gated(self) -> None:
        self.assertIn("--winpe-image", self.launcher)
        self.assertIn("--winpe-image-sha256", self.launcher)
        self.assertIn("WINPE_IMAGE_ACTUAL_SHA256", self.launcher)
        self.assertIn("Direct WinPE image hash mismatch", self.launcher)
        self.assertIn("Choose either a sealed WinPE profile", self.launcher)

    def test_builder_embeds_only_a_public_internal_boot_stage(self) -> None:
        self.assertIn("mode=internal-boot", self.builder)
        self.assertIn("shasum -a 256 -c SHA256SUMS.txt", self.builder)
        self.assertIn("refusing to embed private key material", self.builder)
        self.assertIn("package/AppleNvme.inf", self.builder)
        self.assertIn("install-apple-nvme-offline.cmd", self.builder)
        self.assertIn("prepare-apple-nvme-internal-boot.cmd", self.builder)
        self.assertIn("set-qualified-ans-bcd.ps1", self.builder)
        self.assertIn("WindowsPowerShell/v1.0/powershell.exe", self.builder)
        self.assertIn("private_keys_embedded\": False", self.builder)
        self.assertIn("automatic_internal_storage_writes\": False", self.builder)

    def test_winpe_starts_ans_but_never_applies_storage_changes(self) -> None:
        self.assertIn('drvload.exe "%STAGE%package\\AppleNvme.inf"', self.action)
        self.assertIn("list disk", self.action)
        self.assertIn("list volume", self.action)
        self.assertNotIn("san policy=OfflineAll", self.action)
        self.assertNotIn("mountvol.exe /N", self.action)
        self.assertNotIn("wpeutil shutdown", self.action.lower())
        for line in self.action.splitlines():
            if "APPLY-CONFIRMED" in line:
                self.assertTrue(line.lstrip().lower().startswith("echo "))

    def test_existing_deployment_remains_explicit_and_rollback_bounded(self) -> None:
        self.assertIn('if /I not "%APPLY%"=="APPLY-CONFIRMED"', self.prepare)
        self.assertIn("BCD.AuroraPreAns", self.prepare)
        self.assertIn("call :restore_bcd", self.prepare)
        self.assertIn("install-apple-nvme-offline.cmd", self.prepare)
        self.assertIn("set-qualified-ans-bcd.ps1", self.prepare)
        self.assertIn('set "DISK_GUID=%~4"', self.prepare)
        self.assertIn('set "ESP_GUID=%~5"', self.prepare)
        self.assertIn('set "WINDOWS_GUID=%~6"', self.prepare)
        self.assertIn("-Mode Audit", self.prepare)
        self.assertIn("-Mode Apply", self.prepare)

    def test_winpeshl_only_enters_the_bounded_action(self) -> None:
        text = SHELL.read_text(encoding="utf-8")
        self.assertEqual(
            text.strip().splitlines(),
            [
                "[LaunchApps]",
                "%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMROOT%\\System32\\aurora-ans-internal.cmd",
            ],
        )


if __name__ == "__main__":
    unittest.main()
