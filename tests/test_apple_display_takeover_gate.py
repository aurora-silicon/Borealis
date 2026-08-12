#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin the DCP-takeover gate's registry location across INF, driver and docs.

WHY

The INF provisions this value, the driver reads it, and the README tells a
human how to set it. All three have to name the SAME location, and nothing in
the build checks that they do -- a mismatch compiles, installs, and starts
cleanly.

It had already gone wrong. The driver queried `EnableDcpTakeover` at the root
of the driver software key while the INF wrote it into the `Parameters`
subkey. The packaged default still came out correct, because a value that is
never found reads as "off" and off was the intent -- so the bug was invisible
in exactly the configuration that ships. What it broke was the documented way
to turn the path ON: setting `Parameters\\EnableDcpTakeover=1` could never have
had any effect, and the resulting boot would look indistinguishable from a
broken DCP path.

That is why this test asserts the location and not merely the default.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
INF = REPO / "drivers/AppleDisplay/AppleDisplay.inx"
DRIVER = REPO / "drivers/AppleDisplay/AppleDisplay.c"
README = REPO / "drivers/AppleDisplay/README.md"

VALUE = "EnableDcpTakeover"
SUBKEY = "Parameters"


class TakeoverGate(unittest.TestCase):
    def setUp(self) -> None:
        self.inf = INF.read_text()
        self.driver = DRIVER.read_text()

    def test_inf_writes_it_into_the_parameters_subkey(self) -> None:
        match = re.search(
            r"^\s*HKR,\s*(\w*)\s*,\s*" + VALUE + r"\s*,\s*(0x[0-9A-Fa-f]+)\s*,\s*(\d+)",
            self.inf,
            re.M,
        )
        self.assertIsNotNone(match, "the INF does not provision EnableDcpTakeover")
        self.assertEqual(
            match.group(1), SUBKEY, "the INF writes the gate to the wrong subkey"
        )
        # 0x00010001 is FLG_ADDREG_TYPE_DWORD.
        self.assertEqual(match.group(2).lower(), "0x00010001", "gate must be REG_DWORD")

    def test_packaged_default_is_off(self) -> None:
        match = re.search(
            r"^\s*HKR,\s*\w*\s*,\s*" + VALUE + r"\s*,\s*0x[0-9A-Fa-f]+\s*,\s*(\d+)",
            self.inf,
            re.M,
        )
        self.assertIsNotNone(match)
        self.assertEqual(
            match.group(1),
            "0",
            "the packaged default must not enable the unproven DCP takeover path",
        )

    def test_driver_reads_the_same_subkey_of_the_same_hive(self) -> None:
        # PLUGPLAY_REGKEY_DRIVER is the software key the INF's HKR targets.
        # PLUGPLAY_REGKEY_DEVICE would be the hardware key -- a different
        # place entirely, and the classic way to get this wrong.
        helper = re.search(
            r"static BOOLEAN AppleDisplayParameterEnabled\((.*?)\n}\n\n"
            r"static BOOLEAN AppleDisplayDcpTakeoverEnabled",
            self.driver,
            re.S,
        )
        self.assertIsNotNone(helper, "could not locate the parameter gate helper")
        body = helper.group(1)
        self.assertIn("PLUGPLAY_REGKEY_DRIVER", body)
        self.assertNotIn("PLUGPLAY_REGKEY_DEVICE", body)
        self.assertIn(
            f'L"{SUBKEY}"',
            body,
            "the driver does not open the Parameters subkey the INF writes to",
        )
        self.assertIn(
            'AppleDisplayParameterEnabled(Device, L"' + VALUE + '")',
            self.driver,
            "the takeover gate does not use the fail-closed Parameters reader",
        )

    def test_driver_requires_exactly_one_to_enable(self) -> None:
        self.assertIn("Enabled == 1u", self.driver)

    def test_readme_documents_the_location_the_driver_reads(self) -> None:
        text = README.read_text()
        self.assertIn(VALUE, text)
        # The README must name the subkey, so a human following it sets the
        # value where the driver will actually look.
        self.assertRegex(
            text,
            SUBKEY + r"\\+" + VALUE,
            "the README does not document the Parameters subkey",
        )


if __name__ == "__main__":
    unittest.main()
