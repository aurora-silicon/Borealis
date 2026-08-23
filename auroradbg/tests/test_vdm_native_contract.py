# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / "native" / "vdm"


class VdmNativeRecoveryContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.helper = (NATIVE / "helper.cpp").read_text()
        cls.protocol = (NATIVE / "protocol.h").read_text()
        cls.recovery = (NATIVE / "hpm_recover_reboot.cpp").read_text()
        cls.makefile = (NATIVE / "Makefile").read_text()

    def test_helper_exposes_only_fixed_recovery_executable(self) -> None:
        self.assertIn('request == "recover-reboot"', self.helper)
        self.assertIn("tool_path = auroradbg::vdm::kRecoveryToolPath", self.helper)
        self.assertIn(
            'kRecoveryToolPath = "/usr/local/libexec/auroradbg/hpm-recover-reboot"',
            self.protocol,
        )

    def test_recovery_has_one_reset_and_only_normal_reboot_vdm(self) -> None:
        self.assertEqual(self.recovery.count("device.command(kCommandGaid)"), 1)
        self.assertIn("0x05ac8012, 0x00000105, 0x80000000", self.recovery)
        self.assertNotIn("0x01840306", self.recovery)
        self.assertNotIn("0x01824606", self.recovery)
        self.assertNotIn("0x80010000", self.recovery)

    def test_recovery_and_child_waits_are_bounded_below_five_seconds(self) -> None:
        self.assertIn("milliseconds(4000)", self.helper)
        self.assertIn("poll < 40", self.recovery)
        self.assertIn("usleep(50000)", self.recovery)
        self.assertIsNone(re.search(r"(?<!u)sleep\s*\(", self.recovery))

    def test_install_includes_recovery_and_apache_notice(self) -> None:
        self.assertIn("all: auroradbg-vdm-helper hpm-recover-reboot", self.makefile)
        self.assertIn('"$(LIBEXEC_DIR)/hpm-recover-reboot"', self.makefile)
        self.assertIn('"$(LIBEXEC_DIR)/LICENSE.Apache-2.0"', self.makefile)
        self.assertTrue((NATIVE / "LICENSE.Apache-2.0").is_file())
        self.assertTrue((NATIVE / "NOTICE").is_file())


if __name__ == "__main__":
    unittest.main()
