#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prove the AOP telemetry record cannot report an unmeasured field as a measurement.

Three separate failures are pinned here, all of which the v2 record actually had:

1.  OFFSET DRIFT.  The v2 decoder carried a hand-written offset table under a
    comment claiming it had been "verified against the compiler".  It had not
    been generated, and when the struct changed every offset past the insertion
    point was silently wrong while the output still looked plausible.  The
    decoder now generates its table with offsetof(); this asserts that the
    generation actually happens and agrees with the header.

2.  A FIELD WITH NO SETTER.  `RtkitCrashed` was declared, decoded and printed
    as "RTKit did not crash" while no line of the driver ever assigned it.  Any
    sampled group the header declares must have at least one real setter in the
    driver, or the bit can never be set and every field it vouches for is dead.

3.  ZERO MEANING TWO THINGS.  With no sampled bit, `LastError == 0` printed
    "(STATUS_SUCCESS)" and `BootMode == 0` printed "ATTACH" whether or not
    anything had been measured.  The decoder must print NOT PRESENT for a field
    whose group bit is clear, and the real value once it is set.
"""

from __future__ import annotations

import importlib.util
import io
import re
import subprocess
import unittest
from contextlib import redirect_stdout
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
HEADER = REPO / "drivers/AppleAopAudio/AppleAopIoctl.h"
DECODER = REPO / "tools/decode-apple-aop-audio-start-telemetry.py"
DRIVER_DIR = REPO / "drivers/AppleAopAudio"

_spec = importlib.util.spec_from_file_location("aurora_aop_telemetry", DECODER)
assert _spec is not None and _spec.loader is not None
decoder = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(decoder)


def build_record(sampled: int, **values) -> bytes:
    """Assemble a record from the compiled layout, exactly as the driver would."""
    header_text = decoder.read_header()
    fields = decoder.parse_struct_fields(header_text)
    layout, total = decoder.compile_layout(fields)
    blob = bytearray(total)
    packed = dict(values)
    packed.setdefault("Version", 3)
    packed.setdefault("Size", total)
    packed.setdefault("Signature", decoder.SIGNATURE)
    packed["Sampled"] = sampled
    for name, kind, offset, size in layout:
        if name not in packed:
            continue
        value = packed[name] & ((1 << (size * 8)) - 1)
        blob[offset:offset + size] = value.to_bytes(size, "little")
    return bytes(blob)


def run_decoder(blob: bytes, *extra: str) -> str:
    out = subprocess.run(
        ["python3", str(DECODER), blob.hex(), *extra],
        capture_output=True, text=True, check=True)
    return out.stdout


class Layout(unittest.TestCase):
    def test_offsets_are_generated_not_transcribed(self):
        """The decoder must have no hand-written offset table left in it."""
        text = DECODER.read_text()
        self.assertIn("offsetof(struct", text,
                      "decoder no longer generates offsets with offsetof()")
        # The v2 table looked like ("Version", 0, "I"), ("Size", 4, "I"), ...
        self.assertIsNone(
            re.search(r'\(\s*"[A-Za-z]\w*"\s*,\s*\d+\s*,\s*"[IiBQ]"\s*\)', text),
            "a hand-written (name, offset, fmt) table is back in the decoder")

    def test_layout_agrees_with_the_header(self):
        header_text = decoder.read_header()
        fields = decoder.parse_struct_fields(header_text)
        layout, total = decoder.compile_layout(fields)
        names = [n for n, _, _, _ in layout]
        self.assertEqual(names, [n for _, n in fields],
                         "compiled layout does not match the parsed field order")
        self.assertEqual(len(set(names)), len(names))
        self.assertGreater(total, 0)
        # Signature must NOT be at offset 0, or "locate the base" is meaningless.
        offsets = {n: o for n, _, o, _ in layout}
        self.assertGreater(offsets["Signature"], 0,
                           "Signature at offset 0 defeats base location")


class SetterCoverage(unittest.TestCase):
    """Every declared sampled group must be set somewhere in the driver."""

    def setUp(self):
        self.sources = "\n".join(
            p.read_text() for p in DRIVER_DIR.glob("*.c"))

    def test_every_sampled_group_has_a_real_setter(self):
        bits = decoder.parse_sampled_bits(decoder.read_header())
        self.assertTrue(bits)
        missing = [name for name in bits
                   if not re.search(r"Sampled\s*\|=\s*%s\b" % re.escape(name),
                                    self.sources)]
        self.assertEqual(missing, [],
                         "sampled groups declared but never set: %s" % missing)

    def test_rtkit_crashed_has_a_setter(self):
        """The specific field that was declared, decoded, and never written."""
        self.assertRegex(
            self.sources, r"Telemetry\.RtkitCrashed\s*=",
            "RtkitCrashed still has no setter; it can only ever read 0")

    def test_hardware_ready_reaches_the_persisted_record(self):
        """It was fixed up only on the IOCTL path, so the registry always said 0."""
        self.assertRegex(
            self.sources, r"Telemetry\.HardwareReady\s*=",
            "HardwareReady is still never written into the telemetry block")

    def test_configuration_echoes_have_no_sampled_group(self):
        """ADMAC cannot report which channel carries the mic; nothing may vouch."""
        for name in decoder.CONFIGURED_NOT_MEASURED:
            self.assertNotIn(
                name, decoder.FIELD_GROUP,
                "%s is a compile-time constant echoed back; no sampled bit may "
                "claim hardware confirmed it" % name)

    def test_field_group_table_names_real_fields_and_real_bits(self):
        header_text = decoder.read_header()
        fields = {n for _, n in decoder.parse_struct_fields(header_text)}
        bits = decoder.parse_sampled_bits(header_text)
        for field, group in decoder.FIELD_GROUP.items():
            self.assertIn(field, fields, "%s is not a struct field" % field)
            self.assertIn(group, bits, "%s is not a declared sampled group" % group)


class NotPresent(unittest.TestCase):
    def test_unmeasured_fields_print_not_present(self):
        """Sampled == 0: nothing was measured, so nothing may read as a value."""
        blob = build_record(0, BootMode=0, LastError=0, RtkitCrashed=0, Stage=4)
        text = run_decoder(blob)
        self.assertIn("NOT PRESENT", text)
        self.assertNotIn("ATTACH (adopted a running core)", text)
        self.assertNotIn("(STATUS_SUCCESS)", text)
        self.assertIn("0 here is NOT 'ATTACH'", text)
        self.assertIn("NOT 'did not crash'", text)

    def test_measured_zero_is_reported_as_a_value(self):
        """The same zeros, now vouched for, must decode as real measurements."""
        bits = decoder.parse_sampled_bits(decoder.read_header())
        sampled = ((1 << bits["NTASI_AOP_SAMPLED_BOOT_PLAN"]) |
                   (1 << bits["NTASI_AOP_SAMPLED_LAST_ERROR"]) |
                   (1 << bits["NTASI_AOP_SAMPLED_RTKIT_CRASH"]))
        blob = build_record(sampled, BootMode=0, LastError=0, RtkitCrashed=0, Stage=7)
        text = run_decoder(blob)
        self.assertIn("ATTACH (adopted a running core)", text)
        self.assertIn("(STATUS_SUCCESS)", text)

    def test_truncated_record_reports_truncation(self):
        blob = build_record(0xFFFFFF, Stage=4)[:120]
        text = run_decoder(blob)
        self.assertIn("TRUNCATED", text)


class BaseLocation(unittest.TestCase):
    def test_base_is_located_not_assumed(self):
        blob = build_record(0, Stage=1)
        text = run_decoder(b"\xde\xad\xbe\xef" * 4 + blob)
        self.assertIn("base 16", text)

    def test_record_without_signature_is_refused(self):
        """A v2 blob has no signature and must be rejected, never mis-read."""
        blob = bytearray(build_record(0, Stage=1))
        offsets = {n: o for n, _, o, _ in
                   decoder.compile_layout(
                       decoder.parse_struct_fields(decoder.read_header()))[0]}
        sig = offsets["Signature"]
        blob[sig:sig + 4] = b"\x00\x00\x00\x00"
        result = subprocess.run(
            ["python3", str(DECODER), bytes(blob).hex()],
            capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("AOST", result.stderr)


if __name__ == "__main__":
    unittest.main()
