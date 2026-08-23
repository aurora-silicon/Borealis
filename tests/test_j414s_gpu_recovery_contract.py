#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Execute the portable AGX recovery, carveout, and cmdstream suites."""

import shutil
import subprocess
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
CORES = REPO / "drivers" / "AppleAgxGpu" / "cores"


class HostTestExecutionTests(unittest.TestCase):
    """Run the C suites when a host compiler is available."""

    def _run(self, core):
        compiler = shutil.which("cc") or shutil.which("clang")
        if compiler is None:
            self.skipTest("no C compiler available")
        result = subprocess.run(
            ["make", "test"],
            cwd=str(CORES / core),
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            result.returncode,
            0,
            f"{core} host tests failed:\n{result.stdout}\n{result.stderr}",
        )
        return result.stdout

    def test_recovery_core_host_tests_pass(self):
        self.assertIn("passed", self._run("agx-recovery-core"))

    def test_carveout_core_host_tests_pass(self):
        self.assertIn("passed", self._run("agx-carveout-core"))

    def test_cmdstream_core_host_tests_pass(self):
        self.assertIn("passed", self._run("agx-cmdstream-core"))


if __name__ == "__main__":
    unittest.main()
