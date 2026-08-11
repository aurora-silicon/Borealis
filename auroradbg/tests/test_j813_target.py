import hashlib
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

from auroradbg.config import Config
from auroradbg.m1n1_build import M1N1Builder
from auroradbg.mu import MuBuilder
from auroradbg.target import TargetSpec


REPO = Path(__file__).resolve().parents[2]
LAUNCHER = REPO / "targets" / "j813" / "launch-uefi.sh"


class J813TargetTests(unittest.TestCase):
    def config(self) -> Config:
        config = Config.defaults()
        config.target = "j813"
        return config

    def test_target_selects_merged_m5_sources(self):
        target = TargetSpec.load(self.config())
        self.assertEqual(target.name, "j813")
        self.assertEqual(target.m1n1_source.name, "m1n1")
        self.assertFalse(target.default_usb3_right)
        self.assertEqual(
            target.m1n1_builder.name, "build-j414s-windows-unified.py"
        )
        self.assertEqual(
            target.m1n1_manifest_schema, "aurora.j813.m1n1-unified.v1"
        )
        self.assertEqual(target.mu_manifest_schema, "aurora.j813.mu-profile.v1")
        self.assertEqual(target.mu_firmware_name, "J813MACBOOKAIR2026_EFI.fd")
        self.assertEqual(M1N1Builder(self.config()).target.m1n1_source, target.m1n1_source)

    def test_visible_shell_and_internal_storage_profiles_are_enabled(self):
        builder = MuBuilder(self.config())
        self.assertEqual(
            builder.profiles(), ["internal-storage", "uefi-shell-aic"]
        )
        self.assertEqual(builder.resolve_profile(), "uefi-shell-aic")
        self.assertEqual(
            builder.require_safe_profile("uefi-shell-aic"), "uefi-shell-aic"
        )
        self.assertEqual(
            builder.require_safe_profile("internal-storage"), "internal-storage"
        )

        storage = builder.profile_policy("internal-storage")
        self.assertTrue(storage["bootable"])
        self.assertTrue(storage["aic"])
        self.assertTrue(storage["ans"])
        self.assertTrue(storage["ans_dxe"])
        self.assertTrue(storage["ans_block_io"])
        self.assertTrue(storage["ans_preserve"])
        self.assertFalse(storage["ans_acpi"])

    def _artifacts(self, root: Path) -> tuple[Path, Path]:
        m1n1 = root / "m1n1" / "artifacts"
        mu = root / "mu" / "artifacts"
        m1n1.mkdir(parents=True)
        mu.mkdir(parents=True)

        macho = m1n1 / "m1n1.macho"
        macho.write_bytes(b"m1n1-j813")
        macho_sha = hashlib.sha256(macho.read_bytes()).hexdigest()
        (m1n1 / "manifest.json").write_text(
            json.dumps(
                {
                    "schema": "aurora.j813.m1n1-unified.v1",
                    "target_profile": "j813",
                    "profile": {
                        "target": {"board": "J813", "soc": "T8142"},
                    },
                    "files": {"m1n1.macho": {"sha256": macho_sha}},
                }
            ),
            encoding="utf-8",
        )

        firmware = mu / "J813MACBOOKAIR2026_EFI.fd"
        firmware.write_bytes(b"j813-uefi")
        firmware_sha = hashlib.sha256(firmware.read_bytes()).hexdigest()
        (mu / "manifest.json").write_text(
            json.dumps(
                {
                    "schema": "aurora.j813.mu-profile.v1",
                    "artifact_status": "READY_FOR_SUPERVISED_HARDWARE_TEST",
                    "hardware_touched": False,
                    "profile": {"name": "uefi-shell-aic", "aic": True},
                    "firmware": {
                        "path": "artifacts/J813MACBOOKAIR2026_EFI.fd",
                        "size": firmware.stat().st_size,
                        "sha256": firmware_sha,
                    },
                }
            ),
            encoding="utf-8",
        )
        return m1n1, mu

    def test_launcher_validates_sealed_j813_artifacts(self):
        with tempfile.TemporaryDirectory() as temporary:
            m1n1, mu = self._artifacts(Path(temporary))
            completed = subprocess.run(
                [
                    str(LAUNCHER),
                    "--validate-only",
                    "--no-uart-log",
                    "--m1n1-artifacts",
                    str(m1n1),
                    "--mu-artifacts",
                    str(mu),
                ],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(completed.returncode, 0, completed.stderr)
            self.assertIn("J813 UEFI artifact validation: PASS", completed.stdout)

    def test_launcher_rejects_tampered_firmware(self):
        with tempfile.TemporaryDirectory() as temporary:
            m1n1, mu = self._artifacts(Path(temporary))
            (mu / "J813MACBOOKAIR2026_EFI.fd").write_bytes(b"tampered")
            completed = subprocess.run(
                [
                    str(LAUNCHER),
                    "--validate-only",
                    "--m1n1-artifacts",
                    str(m1n1),
                    "--mu-artifacts",
                    str(mu),
                ],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(completed.returncode, 0)
            self.assertIn("does not match its manifest", completed.stderr)

    def test_winpe_launcher_defaults_to_no_preload(self):
        launcher = LAUNCHER.read_text(encoding="utf-8")
        self.assertNotIn(
            'M1N1_PRELOAD_SCRIPT="$REPO_DIR/auroradbg/src/auroradbg/m1n1_control_plugin.py"',
            launcher,
        )
        self.assertIn("--no-m1n1-script", launcher)
        self.assertIn("--m1n1-script", launcher)
        self.assertIn('args+=(-m "$M1N1_PRELOAD_SCRIPT")', launcher)


if __name__ == "__main__":
    unittest.main()
