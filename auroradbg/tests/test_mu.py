# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""MuBuilder: turning boot flags into a feature configuration, and building it.

There are no profiles. Every test here that used to name one
("internal-storage", "ans-gpu-wireless-no-xhc2", "*-gpu-noacpi") is now a
statement about which features end up on.
"""

from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from auroradbg.config import Config
from auroradbg.mu import MuBuilder, MuFeatureError, STORAGE_CHAIN, _find_tool


class ToolDiscoveryTests(unittest.TestCase):
    def test_tool_discovery_falls_back_to_homebrew_outside_path(self):
        with patch("auroradbg.mu.shutil.which", return_value=None):
            found = _find_tool("sh", Path("/nonexistent"))
        self.assertIsNotNone(found)
        self.assertTrue(found.is_file())


class ConfigurationTests(unittest.TestCase):
    def setUp(self):
        self.builder = MuBuilder(Config.defaults())

    def test_defaults_turn_on_storage_gpu_and_wireless(self):
        self.assertEqual(self.builder.configuration(), "j414s")
        with_, without = self.builder.toggles()
        self.assertEqual((with_, without), ([], []))

    def test_no_wireless_moves_exactly_one_feature(self):
        self.assertEqual(self.builder.toggles(wireless=False), ([], ["wireless"]))
        self.assertEqual(self.builder.configuration(wireless=False), "j414s-wireless")

    def test_no_ans_drops_the_whole_storage_chain(self):
        _, without = self.builder.toggles(ans=False)
        self.assertEqual(without, list(STORAGE_CHAIN))

    def test_left_usb3_hides_xhc2(self):
        _, without = self.builder.toggles(usb3_left=True)
        self.assertIn("xhc2", without)

    def test_left_usb4_does_not_hide_xhc2(self):
        """A USB4 tunnel is a different PIPE mux than direct left USB3.

        Mu has no USB4 role to enable, so a USB4-left run must not ask for the
        direct left switch that hiding XHC2 selects.
        """
        _, without = self.builder.toggles(usb4_left=True)
        self.assertNotIn("xhc2", without)

    def test_left_usb4_and_left_usb3_are_rejected_together(self):
        with self.assertRaisesRegex(MuFeatureError, "different PIPE mux"):
            self.builder.toggles(usb3_left=True, usb4_left=True)

    def test_gpu_is_mandatory(self):
        with patch.object(MuBuilder, "toggles", return_value=([], ["gpu"])):
            with self.assertRaisesRegex(MuFeatureError, "GPU is mandatory"):
                self.builder.configuration()

    def test_a_partial_storage_chain_is_refused(self):
        with patch.object(MuBuilder, "toggles", return_value=([], ["ans-block-io"])):
            with self.assertRaisesRegex(MuFeatureError, "whole ANS chain"):
                self.builder.configuration()


class BuildTests(unittest.TestCase):
    def test_build_invokes_mu_build_with_the_toggles(self):
        builder = MuBuilder(Config.defaults())
        with patch("auroradbg.mu.subprocess.Popen") as popen, \
                patch.object(MuBuilder, "doctor", return_value={"ready": True}):
            popen.return_value.stdout = iter(["READY_TO_TEST j414s-wireless\n"])
            popen.return_value.wait.return_value = 0
            result = builder.build(wireless=False)
        command = popen.call_args[0][0]
        self.assertEqual(Path(command[0]).name, "mu-build")
        self.assertEqual(command[1], "j414s")
        self.assertIn("--without", command)
        self.assertIn("wireless", command)
        self.assertEqual(result["configuration"], "j414s-wireless")


class ArtifactTests(unittest.TestCase):
    def test_artifact_requires_the_manifest_to_describe_this_build(self):
        builder = MuBuilder(Config.defaults())
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            artifacts = root / "j414s" / "abc" / "artifacts"
            artifacts.mkdir(parents=True)
            firmware = artifacts / "F.fd"
            firmware.write_bytes(b"firmware")
            import hashlib
            (artifacts / "manifest.json").write_text(json.dumps({
                "schema": "aurora.mu-firmware.v1",
                "device": "j414s",
                "configuration": "j414s",
                "source": {"commit": "abc", "clean": True},
                "firmware": {"name": "F.fd", "size": 8,
                             "sha256": hashlib.sha256(b"firmware").hexdigest()},
            }))
            with patch.object(MuBuilder, "output_root", root), \
                    patch.object(MuBuilder, "_commit", return_value="abc"):
                self.assertTrue(builder.artifact("j414s")["ready"])
                # A manifest for a different configuration is not this build.
                self.assertFalse(builder.artifact("j414s-wireless")["ready"])


if __name__ == "__main__":
    unittest.main()
