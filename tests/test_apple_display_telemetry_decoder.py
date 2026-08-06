#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prove the telemetry decoder still matches the driver's C struct.

A decoder with a hand-maintained copy of the field order drifts the moment
someone adds a field to the header, and it drifts SILENTLY: every field after
the insertion point shifts, the signature still matches, and the output looks
plausible. So the field order is re-derived from
`drivers/AppleDisplay/AppleDisplayStartTelemetry.h` here and compared against
the decoder's table, rather than trusted.
"""

from __future__ import annotations

import importlib.util
import re
import struct
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
HEADER = REPO / "drivers/AppleDisplay/AppleDisplayStartTelemetry.h"
DECODER = REPO / "tools/decode-apple-display-start-telemetry.py"

_spec = importlib.util.spec_from_file_location("aurora_display_telemetry", DECODER)
assert _spec is not None and _spec.loader is not None
decoder = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(decoder)

C_TO_STRUCT = {"uint32_t": "I", "int32_t": "i", "uint64_t": "Q"}


def header_fields() -> list[tuple[str, str]]:
    text = HEADER.read_text()
    body = re.search(
        r"struct apple_display_start_telemetry_v1\s*\{(.*?)\};", text, re.S
    )
    assert body is not None, "telemetry struct not found in the header"
    fields = []
    for ctype, name in re.findall(
        r"\b(uint32_t|int32_t|uint64_t)\s+(\w+)\s*;", body.group(1)
    ):
        fields.append((name, C_TO_STRUCT[ctype]))
    return fields


class TelemetryDecoder(unittest.TestCase):
    def test_field_order_matches_the_header(self) -> None:
        self.assertEqual(list(decoder.FIELDS), header_fields())

    def test_declared_size_matches_the_header_assert(self) -> None:
        text = HEADER.read_text()
        match = re.search(
            r"sizeof\(struct apple_display_start_telemetry_v1\)\s*==\s*(\d+)u", text
        )
        self.assertIsNotNone(match)
        self.assertEqual(decoder.SIZE, int(match.group(1)))
        # And the layout string must actually pack to that size, which catches
        # an alignment assumption the field list alone would not.
        self.assertEqual(struct.calcsize(decoder.LAYOUT), decoder.SIZE)

    def test_signature_and_stage_names_match_the_header(self) -> None:
        text = HEADER.read_text()
        signature = re.search(r"SIGNATURE\s+UINT32_C\(0x([0-9A-Fa-f]+)\)", text)
        self.assertIsNotNone(signature)
        self.assertEqual(decoder.SIGNATURE, int(signature.group(1), 16))
        # Every stage enumerator in the header must be named by the decoder,
        # or a run will report a stage number with no meaning attached.
        for value, name in re.findall(
            r"APPLE_DISPLAY_START_STAGE_(\w+)\s*=\s*(\d+)", text
        ):
            self.assertIn(int(name), decoder.STAGES, f"stage {value} unnamed")

    def _record(self, **overrides) -> bytes:
        values = {name: 0 for name, _code in decoder.FIELDS}
        values["signature"] = decoder.SIGNATURE
        values["version"] = decoder.VERSION
        values["size"] = decoder.SIZE
        values.update(overrides)
        return struct.pack(
            decoder.LAYOUT, *[values[name] for name, _code in decoder.FIELDS]
        )

    def test_round_trip_of_a_successful_start(self) -> None:
        blob = self._record(
            stage=11,
            source=1,
            flags=0x1,
            physical_address=0x8000_0000,
            width=3024,
            height=1964,
            pitch=12096,
        )
        record = decoder.decode(blob)
        self.assertEqual(record["stage"], 11)
        self.assertEqual(record["width"], 3024)
        self.assertEqual(record["pitch"], 12096)
        self.assertEqual(record["physical_address"], 0x8000_0000)

    def test_negative_ntstatus_survives_as_a_status(self) -> None:
        # The status fields are int32_t; a failure like 0xC0000225 is negative
        # when read as signed, and must still print as the right NTSTATUS.
        blob = self._record(stage=4, terminal_status=-1073741275)
        record = decoder.decode(blob)
        self.assertEqual(record["terminal_status"] & 0xFFFFFFFF, 0xC0000225)
        self.assertIn("STATUS_NOT_FOUND", decoder.status_text(record["terminal_status"]))

    def test_reg_query_capture_is_parsed(self) -> None:
        blob = self._record(stage=11, source=2, width=3024)
        capture = (
            "\r\nHKEY_LOCAL_MACHINE\\SYSTEM\\...\\Device Parameters\r\n"
            "    AppleDisplayStartTelemetryV1    REG_BINARY    "
            + blob.hex().upper()
            + "\r\n\r\n"
        )
        record = decoder.decode(decoder.extract_hex(capture))
        self.assertEqual(record["stage"], 11)
        self.assertEqual(record["source"], 2)

    def test_short_record_is_rejected(self) -> None:
        with self.assertRaises(SystemExit):
            decoder.decode(b"\x00" * 8)


if __name__ == "__main__":
    unittest.main()
