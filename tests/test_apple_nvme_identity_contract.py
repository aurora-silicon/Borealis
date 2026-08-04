#!/usr/bin/env python3
"""Source-level contract for the Windows Apple NVMe inquiry identity."""

from __future__ import annotations

import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
SOURCE = REPO / "drivers" / "AppleNvme" / "AppleNvme.c"


def _function_body(source: str, name: str) -> str:
    start = source.index(name)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start : index + 1]
    raise AssertionError(f"unterminated {name}")


class AppleNvmeInquiryIdentity(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.source = SOURCE.read_text(encoding="utf-8")
        cls.inquiry = _function_body(cls.source, "ProcessInquiry(")

    def test_standard_inquiry_has_no_repeated_vendor_name(self) -> None:
        self.assertIn('RtlCopyMemory(response + 8, "APPLE   ", 8);', self.inquiry)
        self.assertIn('RtlCopyMemory(response + 16, "ANS NVME SSD    ", 16);', self.inquiry)
        self.assertNotIn('"APPLE ANS NVME  "', self.inquiry)

    def test_supported_vpd_pages_include_block_characteristics(self) -> None:
        self.assertIn("#define SCSI_VPD_BLOCK_CHARACTERISTICS 0xB1u", self.source)
        self.assertIn("response[7] = SCSI_VPD_BLOCK_CHARACTERISTICS;", self.inquiry)
        self.assertIn("CompleteData(Srb, response, 8);", self.inquiry)

    def test_block_characteristics_identifies_non_rotating_media(self) -> None:
        self.assertIn("case SCSI_VPD_BLOCK_CHARACTERISTICS:", self.inquiry)
        self.assertIn("response[3] = 0x3C;", self.inquiry)
        self.assertIn("response[4] = 0x00;", self.inquiry)
        self.assertIn("response[5] = 0x01;", self.inquiry)
        self.assertIn("CompleteData(Srb, response, 64);", self.inquiry)


if __name__ == "__main__":
    unittest.main()
