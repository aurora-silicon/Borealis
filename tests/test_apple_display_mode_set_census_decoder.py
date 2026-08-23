#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

from __future__ import annotations

import contextlib
import importlib.util
import io
import struct
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DECODER = REPO / "tools/decode-apple-display-mode-set-census.py"

spec = importlib.util.spec_from_file_location("apple_display_census", DECODER)
assert spec is not None and spec.loader is not None
decoder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(decoder)


def packed(kind: str, **overrides: int) -> bytes:
    info = decoder.KINDS[kind]
    fields = info["fields"]
    values = {name: 0 for name in fields}
    values["signature"] = info["signature"]
    values["version"] = decoder.VERSION
    values["size"] = info["size"]
    values.update(overrides)
    return struct.pack("<" + "I" * len(fields),
                       *[values[name] for name in fields])


def rendered(kind: str, record: dict[str, int]) -> tuple[int, str]:
    output = io.StringIO()
    with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
        result = decoder.report(kind, record)
    return result, output.getvalue()


class ModeSetCensusDecoderTests(unittest.TestCase):
    def test_header_drives_padding_free_layouts(self) -> None:
        self.assertEqual(decoder.KINDS["source"]["size"], 72)
        self.assertEqual(decoder.KINDS["target"]["size"], 108)
        for info in decoder.KINDS.values():
            self.assertEqual(info["size"], 4 * len(info["fields"]))

    def test_source_mask_names_exact_fields(self) -> None:
        masks = decoder.KINDS["source"]["masks"]
        mask = sum(masks)
        blob = packed(
            "source", total_modes=3, matched_modes=1, rejected_modes=2,
            rejected_mismatch_mask_or=mask,
            first_rejected_mismatch_mask=mask,
            first_rejected_primary_cx=1920,
            first_rejected_pixel_format=87,
        )
        kind, record = decoder.decode(blob)
        code, text = rendered(kind, record)
        self.assertEqual(code, 1)
        self.assertIn("PRIMARY_CX", text)
        self.assertIn("PIXEL_FORMAT", text)
        self.assertIn("ACCESS_MODE", text)
        self.assertIn("1 matched, 2 rejected", text)

    def test_target_splits_additional_signal_info_and_pixel_rate(self) -> None:
        masks = decoder.KINDS["target"]["masks"]
        exact = next(bit for bit, name in masks.items()
                     if name == "SCANLINE_ORDERING")
        exact |= next(bit for bit, name in masks.items()
                      if name == "VSYNC_DIVIDER")
        exact |= next(bit for bit, name in masks.items()
                      if name == "SIGNAL_RESERVED")
        legacy = next(bit for bit, name in masks.items()
                      if name == "PIXEL_RATE")
        blob = packed(
            "target", total_modes=1, rejected_modes=1,
            rejected_exact_mismatch_mask_or=exact,
            rejected_legacy_mismatch_mask_or=legacy,
            first_rejected_exact_mismatch_mask=exact,
            first_rejected_legacy_mismatch_mask=legacy,
            first_rejected_pixel_rate_low=0x89ABCDEF,
            first_rejected_pixel_rate_high=0x01234567,
            first_rejected_additional_signal_info_value=0xFFFFFE29,
            first_rejected_scanline_ordering=1,
            first_rejected_vsync_divider=5,
            first_rejected_signal_reserved=0x7FFFFF,
        )
        kind, record = decoder.decode(b"prefix" + blob)
        code, text = rendered(kind, record)
        self.assertEqual(code, 1)
        self.assertIn("SCANLINE_ORDERING|VSYNC_DIVIDER|SIGNAL_RESERVED", text)
        self.assertIn("PIXEL_RATE", text)
        self.assertIn(str(0x0123456789ABCDEF), text)
        self.assertIn("0xFFFFFE29", text)

    def test_empty_epoch_is_not_a_rejection(self) -> None:
        kind, record = decoder.decode(packed("source"))
        code, text = rendered(kind, record)
        self.assertEqual(code, 0)
        self.assertIn("no rejected mode captured", text)

    def test_inconsistent_counts_fail_closed(self) -> None:
        kind, record = decoder.decode(
            packed("source", total_modes=2, matched_modes=1, rejected_modes=0)
        )
        code, text = rendered(kind, record)
        self.assertEqual(code, 2)
        self.assertIn("CORRUPT", text)

    def test_foreign_version_gets_no_interpretation(self) -> None:
        kind, record = decoder.decode(packed("target", version=9))
        code, text = rendered(kind, record)
        self.assertEqual(code, 3)
        self.assertIn("FOREIGN TARGET RECORD", text)

    def test_reg_query_capture_is_parsed(self) -> None:
        blob = packed("target", total_modes=1, matched_modes=1)
        capture = (
            "HKEY_LOCAL_MACHINE\\SYSTEM\\...\\Device Parameters\r\n"
            "    AppleDisplayTargetModeCensusV1    REG_BINARY    "
            + blob.hex().upper()
            + "\r\n"
        )
        kind, record = decoder.decode(decoder.extract_hex(capture))
        self.assertEqual(kind, "target")
        self.assertEqual(record["matched_modes"], 1)


if __name__ == "__main__":
    unittest.main()
