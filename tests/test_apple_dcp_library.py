#!/usr/bin/env python3
"""AppleDcp is a portable AppleDisplay library, never a second driver."""

from __future__ import annotations

import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
DCP = REPO / "drivers" / "AppleDcp"
DISPLAY = REPO / "drivers" / "AppleDisplay"

RETIRED_DRIVER_FILES = {
    "AppleDcp.c",
    "AppleDcp.h",
    "AppleDcp.inx",
    "AppleDcp.vcxproj",
    "Build-Arm64.ps1",
}

DISPLAY_DCP_CORES = {
    "AppleDcpRtkitTransportCore",
    "AppleDcpAfkTransportCore",
    "AppleDcpIbootCore",
    "AppleDcpIbootPolicyCore",
    "AppleDcpIbootRuntimeCore",
    "AppleDcpServiceCore",
    "AppleDcpDcpepCore",
    "AppleDcpDcpepRuntimeCore",
}


class AppleDcpLibraryTests(unittest.TestCase):
    def test_standalone_driver_surface_is_retired(self) -> None:
        present = {path.name for path in DCP.iterdir()}
        self.assertFalse(RETIRED_DRIVER_FILES & present)

        driver_tool = (REPO / "tools" / "driver").read_text(encoding="utf-8")
        self.assertNotIn('"dcp": "AppleDcp"', driver_tool)

    def test_apple_display_links_every_runtime_core(self) -> None:
        project = (DISPLAY / "AppleDisplay.vcxproj").read_text(encoding="utf-8")
        build = (DISPLAY / "build-macos.sh").read_text(encoding="utf-8")

        for core in sorted(DISPLAY_DCP_CORES):
            with self.subTest(core=core):
                self.assertTrue((DCP / f"{core}.c").is_file())
                self.assertTrue((DCP / f"{core}.h").is_file())
                self.assertIn(f"{core}.c", project)
                self.assertIn(f"{core}.h", project)
                self.assertIn(f"{core}.c", build)

    def test_display_package_runs_portable_dcp_tests(self) -> None:
        package = (
            REPO / "tools" / "internal" / "driver" /
            "build-apple-display-package.sh"
        ).read_text(encoding="utf-8")
        self.assertIn(
            'drivers/AppleDcp/tests/run-host-tests.sh',
            package,
        )


if __name__ == "__main__":
    unittest.main()
