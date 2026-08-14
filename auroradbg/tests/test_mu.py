import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from auroradbg.config import Config
from auroradbg.mu import MuBuilder, _find_tool
from auroradbg.source_state import SourceState


class MuTests(unittest.TestCase):
    def test_ensure_reuses_valid_clean_artifact(self):
        builder = MuBuilder(Config.defaults())
        artifact = {
            "ready": True,
            "profile": "ans-gpu-wireless",
            "commit": "a" * 40,
            "source_clean": True,
        }
        with patch("auroradbg.mu.git_source_state", return_value=SourceState(
            "fingerprint", True, 0
        )), patch.object(builder, "artifact", return_value=artifact), patch.object(
            builder, "build"
        ) as build:
            result = builder.ensure("ans-gpu-wireless")
        self.assertTrue(result["reused"])
        build.assert_not_called()

    def test_tool_discovery_falls_back_to_homebrew_outside_path(self):
        with tempfile.TemporaryDirectory() as directory:
            expected = Path(directory) / "nasm"
            expected.touch()
            with patch("auroradbg.mu.shutil.which", return_value=None), patch(
                "auroradbg.mu.COMMON_TOOL_DIRS", (Path(directory),)
            ):
                self.assertEqual(_find_tool("nasm"), expected)

    def test_profiles_come_from_manifest(self):
        profiles = MuBuilder(Config.defaults()).profiles()
        self.assertIn("ans-gpu-wireless", profiles)
        self.assertIn("internal-storage", profiles)
        self.assertNotIn("ans-live", profiles)

    def test_internal_storage_profile_is_explicitly_safe(self):
        builder = MuBuilder(Config.defaults())
        self.assertEqual(
            builder.require_safe_profile("internal-storage"),
            "internal-storage",
        )
        self.assertEqual(
            builder._profile_table()["internal-storage"]["gpu_acpi_hid"],
            "NTAS0024",
        )

    def test_launcher_accepts_only_the_two_sealed_gpu_hids(self):
        launcher = (
            Path(__file__).resolve().parents[2]
            / "targets" / "j414s" / "launch-windows.sh"
        ).read_text(encoding="utf-8")
        self.assertIn('gpu_hid not in ("NTAS0023", "NTAS0024")', launcher)
        self.assertIn("unified Mu GPU ACPI HID/build-define mismatch", launcher)
        self.assertIn("Selected Mu GPU ACPI HID", launcher)

    def test_ntas0024_launcher_mandates_backing_pool(self):
        launcher = (
            Path(__file__).resolve().parents[2]
            / "targets" / "j414s" / "launch-windows.sh"
        ).read_text(encoding="utf-8")
        gate = launcher.index('if [[ "$MU_GPU_ACPI_HID" == "NTAS0024" ]]')
        enable = launcher.index("export AURORADBG_GPU_BACKING_POOL=1", gate)
        disable = launcher.index("unset AURORADBG_GPU_BACKING_POOL", enable)
        launch = launcher.index('proxyclient/tools/run_guest.py', disable)
        self.assertLess(gate, enable)
        self.assertLess(enable, disable)
        self.assertLess(disable, launch)

    def test_gpu_noacpi_profile_keeps_gpu_reservation_but_hides_devnode(self):
        builder = MuBuilder(Config.defaults())
        self.assertEqual(builder.require_safe_profile("gpu-noacpi"), "gpu-noacpi")
        policy = builder._profile_table()["gpu-noacpi"]
        self.assertTrue(policy["gpu"])
        self.assertFalse(policy["gpu_acpi"])

    def test_internal_storage_gpu_noacpi_is_the_quarantined_internal_profile(self):
        builder = MuBuilder(Config.defaults())
        profile = "internal-storage-gpu-noacpi"
        self.assertEqual(builder.require_safe_profile(profile), profile)
        policy = builder._profile_table()[profile]
        self.assertTrue(policy["gpu"])
        self.assertFalse(policy["gpu_acpi"])
        for key in ("ans", "ans_acpi", "ans_dxe", "ans_block_io", "ans_preserve", "wireless"):
            self.assertTrue(policy[key], key)

    def test_safe_feature_combinations_never_disable_gpu(self):
        builder = MuBuilder(Config.defaults())
        expected = {
            (True, True, True): "internal-storage",
            (True, False, True): "ans-gpu",
            (False, True, True): "gpu-wireless",
            (False, False, True): "gpu",
            (True, True, False): "ans-gpu-wireless-no-xhc2",
            (True, False, False): "ans-gpu-no-xhc2",
            (False, True, False): "gpu-wireless-no-xhc2",
            (False, False, False): "gpu-no-xhc2",
        }
        for features, profile in expected.items():
            self.assertEqual(
                builder.resolve_profile(ans=features[0], wireless=features[1], xhc2=features[2]), profile
            )

    def test_visible_xhc2_plus_left_usb3_selects_sealed_dual_profiles(self):
        builder = MuBuilder(Config.defaults())
        expected = {
            (True, True): "ans-gpu-wireless-usb3-dual",
            (True, False): "ans-gpu-usb3-dual",
            (False, True): "gpu-wireless-usb3-dual",
            (False, False): "gpu-usb3-dual",
        }
        for features, profile in expected.items():
            self.assertEqual(
                builder.resolve_profile(
                    ans=features[0], wireless=features[1], xhc2=True,
                    usb3_left=True,
                ),
                profile,
            )

    def test_left_usb4_never_selects_a_left_direct_usb3_profile(self):
        """A USB4 tunnel and direct USB3 are different transports on the same
        PHY (mux 0x11 vs 0x08).  The `*-usb3-dual` profiles exist so Mu
        performs its deferred *direct* left switch; a USB4-left run must get
        the plain profile instead."""
        builder = MuBuilder(Config.defaults())

        self.assertEqual(
            builder.resolve_profile(usb4_left=True), "internal-storage"
        )
        self.assertEqual(
            builder.resolve_profile(usb4_left=True, xhc2=False),
            "ans-gpu-wireless-no-xhc2",
        )

    def test_left_usb4_and_left_usb3_are_rejected_together(self):
        with self.assertRaisesRegex(ValueError, "different PIPE mux values"):
            MuBuilder(Config.defaults()).resolve_profile(
                usb3_left=True, usb4_left=True
            )

    def test_gpu_off_profile_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "GPU is mandatory"):
            MuBuilder(Config.defaults()).require_safe_profile("ans-wireless")

    def test_build_always_uses_native_frontend(self):
        builder = MuBuilder(Config.defaults())
        process = Mock(stdout=["Building firmware\n"])
        process.wait.return_value = 0
        progress = Mock()
        with patch.object(builder, "doctor", return_value={
            "ready": True, "missing_tools": [], "uninitialized_submodules": []
        }), patch("auroradbg.mu.subprocess.Popen", return_value=process) as popen:
            result = builder.build(progress=progress)
        self.assertEqual(result["profile"], "internal-storage")
        self.assertNotIn("backend", result)
        self.assertTrue(str(popen.call_args.args[0][0]).endswith("build-windows-native.sh"))
        self.assertEqual(popen.call_args.args[0][1:3], ["j414s", "internal-storage"])
        progress.assert_called_once_with("Building firmware")


if __name__ == "__main__":
    unittest.main()
