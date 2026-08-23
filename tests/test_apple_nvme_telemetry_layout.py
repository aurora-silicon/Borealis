# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""The telemetry layout description must agree with the driver's C sources.

`AppleNvmeStartTelemetry.layout.json` is what host-side decoders read -- it is
the FOURTH representation of this record, alongside the C struct, the header's
`_Static_assert(offsetof(...))` block, and the literal offsets in
`drivers/AppleNvme/tests/AppleNvmeStartTelemetryTests.c`. That C test says, in
its own header comment, that the literals are deliberate because "this
project's recurring failure is a single source of offsets that is quietly
wrong".

Nothing checked the JSON. A decoder driven by a layout nobody verifies reads
plausible numbers out of the wrong bytes and never announces it, which is worse
than no decoder: it produces confident, wrong answers about which stage failed.
So this checks the JSON against the header's asserts field for field, and
re-derives the stage/substage tables from the C enums they are generated from.
"""

from __future__ import annotations

import json
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DRIVER = ROOT / "drivers" / "AppleNvme"
LAYOUT = DRIVER / "AppleNvmeStartTelemetry.layout.json"
HEADER = DRIVER / "AppleNvmeTelemetry.h"
SOURCE = DRIVER / "AppleNvme.c"
CONTROLLER = DRIVER / "AppleNvmeControllerCore.h"

TYPE_WIDTHS = {
    "uint8": 1, "uint16": 2, "uint32": 4, "uint64": 8,
    "int32": 4, "int64": 8,
}


def parse_c_enum(text: str, name: str) -> dict[int, str]:
    """Values of a C enum, honouring explicit `= N` and implicit increments."""
    match = re.search(r"enum\s+" + name + r"\s*\{(.*?)\}\s*;", text, re.S)
    if match is None:
        raise AssertionError(f"enum {name} not found")
    body = re.sub(r"/\*.*?\*/", "", match.group(1), flags=re.S)
    body = re.sub(r"//.*", "", body)
    values: dict[int, str] = {}
    nxt = 0
    for item in body.split(","):
        item = item.strip()
        if not item:
            continue
        if "=" in item:
            ident, value = item.split("=", 1)
            nxt = int(value.strip(), 0)
            ident = ident.strip()
        else:
            ident = item
        values[nxt] = ident
        nxt += 1
    return values


class TelemetryLayoutContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.layout = json.loads(LAYOUT.read_text())
        cls.header = HEADER.read_text()
        cls.source = SOURCE.read_text()
        cls.controller = CONTROLLER.read_text()

    def test_every_header_assert_has_a_matching_layout_field(self):
        asserts = {
            m.group(1): int(m.group(2))
            for m in re.finditer(
                r"APPLE_NVME_START_ASSERT_OFFSET\(\s*(\w+)\s*,\s*(\d+)\s*\)",
                self.header,
            )
        }
        self.assertTrue(asserts, "header has no offset asserts to check against")
        fields = {f["name"]: f["offset"] for f in self.layout["fields"]}
        self.assertEqual(
            sorted(asserts), sorted(fields),
            "layout field set differs from the header's asserted field set",
        )
        for name, offset in sorted(asserts.items()):
            self.assertEqual(
                fields[name], offset,
                f"{name}: header asserts offset {offset}, layout says {fields[name]}",
            )

    def test_signature_version_and_size_match_the_header(self):
        signature = re.search(
            r"#define\s+APPLE_NVME_START_TELEMETRY_SIGNATURE\s+UINT32_C\((0x[0-9a-fA-F]+)\)",
            self.header,
        )
        version = re.search(
            r"#define\s+APPLE_NVME_START_TELEMETRY_VERSION\s+(\d+)u", self.header
        )
        live = re.search(
            r"#define\s+APPLE_NVME_START_TELEMETRY_LIVE\s+UINT32_C\((0x[0-9a-fA-F]+)\)",
            self.header,
        )
        self.assertIsNotNone(signature)
        self.assertIsNotNone(version)
        self.assertIsNotNone(live)
        self.assertEqual(self.layout["signature"], int(signature.group(1), 16))
        self.assertEqual(self.layout["version"], int(version.group(1)))
        self.assertEqual(
            self.layout["success_marker"]["value"], int(live.group(1), 16)
        )
        # "ANSR" little-endian, and "LIVE" little-endian.
        self.assertEqual(
            self.layout["signature"].to_bytes(4, "little"),
            self.layout["signature_text"].encode("ascii"),
        )
        self.assertEqual(
            self.layout["success_marker"]["value"].to_bytes(4, "little"),
            self.layout["success_marker"]["text"].encode("ascii"),
        )

    def test_fields_neither_overlap_nor_overrun_the_record(self):
        size = self.layout["size"]
        owner: dict[int, str] = {}
        for field in self.layout["fields"]:
            width = TYPE_WIDTHS[field["type"]] * int(field.get("count", 1))
            start = field["offset"]
            self.assertLessEqual(
                start + width, size,
                f"{field['name']} runs past the {size}-byte record",
            )
            for byte in range(start, start + width):
                self.assertNotIn(
                    byte, owner,
                    f"{field['name']} overlaps {owner.get(byte)} at byte {byte}",
                )
                owner[byte] = field["name"]

    def test_stage_table_is_the_c_enum(self):
        stages = parse_c_enum(self.source, "apple_nvme_start_stage")
        self.assertEqual(
            {str(k): v for k, v in sorted(stages.items())},
            self.layout["apple_nvme_start_stages"],
            "layout stage table drifted from enum apple_nvme_start_stage",
        )

    def test_substage_table_is_the_c_enum(self):
        substages = parse_c_enum(self.controller, "ntasi_ans_controller_substage")
        self.assertEqual(
            {str(k): v for k, v in sorted(substages.items())},
            self.layout["ntasi_ans_controller_substages"],
            "layout substage table drifted from enum ntasi_ans_controller_substage",
        )

    def test_decoder_round_trips_a_synthetic_record(self):
        """The decoder must read back exactly what the layout says was written."""
        import struct
        import subprocess
        import sys

        blob = bytearray(self.layout["size"])
        written = {}
        for name, value in (
            ("signature", self.layout["signature"]),
            ("version", self.layout["version"]),
            ("size", self.layout["size"]),
            ("stage", 12),
            ("last_substage", 3),
            ("asc_cpu_control_entry", 0x12),
            ("rtkit_boot_mode", 2),
            ("flags", 1 << 10),
        ):
            field = next(f for f in self.layout["fields"] if f["name"] == name)
            struct.pack_into(
                {"uint32": "<I", "int32": "<i"}[field["type"]],
                blob, field["offset"], value,
            )
            written[name] = value
        tool = ROOT / "tools" / "decode-apple-nvme-start-telemetry.py"
        result = subprocess.run(
            [sys.executable, str(tool), "--raw", "--json", "-"],
            input=bytes(blob), capture_output=True, check=True,
        )
        decoded = json.loads(result.stdout)["values"]
        for name, value in written.items():
            self.assertEqual(decoded[name], value, f"decoder misread {name}")


if __name__ == "__main__":
    unittest.main()
