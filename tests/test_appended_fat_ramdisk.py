#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Offline tests for the Mu/m1n1 appended FAT-ramdisk contract."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest
import uuid
import zlib


REPO = Path(__file__).resolve().parents[1]


def load_tool(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ramdisk = load_tool("aurora_appended_ramdisk", REPO / "tools/prepare-appended-fat-ramdisk.py")


def fat_image(size: int = 1024 * 1024) -> bytes:
    data = bytearray(size)
    sectors = size // 512
    data[0:3] = b"\xeb\x58\x90"
    data[11:13] = (512).to_bytes(2, "little")
    data[13] = 1
    data[14:16] = (32).to_bytes(2, "little")
    data[16] = 2
    data[32:36] = sectors.to_bytes(4, "little")
    data[510:512] = b"\x55\xaa"
    return bytes(data)


def gpt_fat_image() -> bytes:
    partition = fat_image()
    partition_lba = 2048
    partition_sectors = len(partition) // 512
    total_lbas = partition_lba + partition_sectors + 2048
    data = bytearray(total_lbas * 512)
    data[510:512] = b"\x55\xaa"
    data[446 + 4] = 0xEE
    data[446 + 8 : 446 + 12] = (1).to_bytes(4, "little")
    data[446 + 12 : 446 + 16] = min(total_lbas - 1, 0xFFFFFFFF).to_bytes(4, "little")
    entries = bytearray(128 * 128)
    entries[:16] = uuid.UUID("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7").bytes_le
    entries[16:32] = uuid.UUID("11111111-2222-3333-4444-555555555555").bytes_le
    struct.pack_into(
        "<QQQ", entries, 32, partition_lba, partition_lba + partition_sectors - 1, 0
    )
    data[2 * 512 : 2 * 512 + len(entries)] = entries
    header = bytearray(512)
    header[:8] = b"EFI PART"
    struct.pack_into("<IIII", header, 8, 0x00010000, 92, 0, 0)
    struct.pack_into(
        "<QQQQ", header, 24, 1, total_lbas - 1, 34, total_lbas - 34
    )
    header[56:72] = uuid.UUID("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee").bytes_le
    struct.pack_into("<QIII", header, 72, 2, 128, 128, zlib.crc32(entries) & 0xFFFFFFFF)
    struct.pack_into("<I", header, 16, zlib.crc32(header[:92]) & 0xFFFFFFFF)
    data[512:1024] = header
    start = partition_lba * 512
    data[start : start + len(partition)] = partition
    return bytes(data)


class AppendedFatRamdiskTests(unittest.TestCase):
    def test_header_matches_the_firmware_abi_and_covers_payload(self) -> None:
        with tempfile.TemporaryDirectory() as raw:
            image = Path(raw) / "winpe.img"
            image.write_bytes(fat_image())
            header, record = ramdisk.build_header(image)
        self.assertEqual(len(header), 4096)
        magic, version, header_size, image_size, image_crc, header_crc = struct.unpack(
            "<8sIIQII", header[:32]
        )
        self.assertEqual((magic, version, header_size), (b"NTASIRDK", 2, 4096))
        self.assertEqual(header[32:], bytes(4096 - 32))
        self.assertEqual(image_size, 1024 * 1024)
        self.assertEqual(image_crc, zlib.crc32(fat_image()) & 0xFFFFFFFF)
        self.assertEqual(header_crc, zlib.crc32(header[:28]) & 0xFFFFFFFF)
        self.assertEqual(record["fat"]["total_sectors"], 2048)

    def test_raw_wim_and_mismatched_bpb_are_rejected(self) -> None:
        with self.assertRaises(ramdisk.RamdiskError):
            ramdisk.validate_fat_boot_sector(b"MSWIM\0\0\0" + bytes(504), 512)
        malformed = bytearray(fat_image())
        malformed[32:36] = (1).to_bytes(4, "little")
        with self.assertRaises(ramdisk.RamdiskError):
            ramdisk.validate_fat_boot_sector(bytes(malformed[:512]), len(malformed))

    def test_gpt_wrapped_fat_is_validated_and_recorded(self) -> None:
        with tempfile.TemporaryDirectory() as raw:
            image = Path(raw) / "winpe-gpt.img"
            image.write_bytes(gpt_fat_image())
            header, record = ramdisk.build_header(image)
            damaged = bytearray(image.read_bytes())
            damaged[512 + 16] ^= 1
            image.write_bytes(damaged)
            with self.assertRaises(ramdisk.RamdiskError):
                ramdisk.build_header(image)
        self.assertEqual(len(header), 4096)
        self.assertEqual(record["disk"]["layout"], "gpt-fat")
        self.assertEqual(record["disk"]["partition_type"], "microsoft-basic-data")
        self.assertEqual(record["disk"]["partition_offset"], 2048 * 512)
        self.assertEqual(record["disk"]["partition_size"], 1024 * 1024)
        self.assertEqual(record["fat"]["total_sectors"], 2048)

if __name__ == "__main__":
    unittest.main()
