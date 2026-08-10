#!/usr/bin/env python3
"""Inspect a 4 KiB-sector GPT image and emit a target-safe J813 copy plan."""

from __future__ import annotations

import argparse
import binascii
import json
import struct
import uuid
from pathlib import Path


SECTOR_SIZE = 4096
TARGET_START_LBA = 61_460_992
TARGET_END_EXCLUSIVE_LBA = 120_827_392
GPT_SIGNATURE = b"EFI PART"


def guid_le(raw: bytes) -> str:
    return str(uuid.UUID(bytes_le=raw))


def read_exact(handle, offset: int, size: int) -> bytes:
    handle.seek(offset)
    data = handle.read(size)
    if len(data) != size:
        raise ValueError(f"short read at offset {offset}: wanted {size}, got {len(data)}")
    return data


def inspect(image: Path) -> dict:
    with image.open("rb") as handle:
        header = read_exact(handle, SECTOR_SIZE, SECTOR_SIZE)
        if header[:8] != GPT_SIGNATURE:
            raise ValueError("image does not contain a 4 KiB-sector GPT header at LBA 1")
        revision, header_size, stored_crc = struct.unpack_from("<III", header, 8)
        if revision != 0x00010000 or not 92 <= header_size <= SECTOR_SIZE:
            raise ValueError("unsupported GPT revision or header size")
        checked = bytearray(header[:header_size])
        struct.pack_into("<I", checked, 16, 0)
        actual_crc = binascii.crc32(checked) & 0xFFFFFFFF
        if actual_crc != stored_crc:
            raise ValueError("primary GPT header CRC mismatch")

        current_lba, backup_lba, first_usable, last_usable = struct.unpack_from(
            "<QQQQ", header, 24
        )
        disk_guid = guid_le(header[56:72])
        entries_lba = struct.unpack_from("<Q", header, 72)[0]
        entry_count, entry_size, entries_crc = struct.unpack_from("<III", header, 80)
        if entry_size < 128 or entry_size > SECTOR_SIZE:
            raise ValueError("unsupported GPT entry size")
        entries_bytes = entry_count * entry_size
        entries = read_exact(handle, entries_lba * SECTOR_SIZE, entries_bytes)
        if (binascii.crc32(entries) & 0xFFFFFFFF) != entries_crc:
            raise ValueError("primary GPT entry-array CRC mismatch")

    target_capacity = TARGET_END_EXCLUSIVE_LBA - TARGET_START_LBA
    image_capacity = backup_lba + 1
    if image_capacity != target_capacity:
        raise ValueError(
            f"image capacity {image_capacity} blocks does not match safe target span "
            f"{target_capacity} blocks"
        )

    partitions = []
    for index in range(entry_count):
        entry = entries[index * entry_size : (index + 1) * entry_size]
        if entry[:16] == bytes(16):
            continue
        first_lba, last_lba, attributes = struct.unpack_from("<QQQ", entry, 32)
        if first_lba < first_usable or last_lba > last_usable or first_lba > last_lba:
            raise ValueError(f"partition {index + 1} falls outside the image usable range")
        name = entry[56:128].decode("utf-16-le", errors="replace").rstrip("\x00")
        target_first = TARGET_START_LBA + first_lba
        target_last = TARGET_START_LBA + last_lba
        if target_last >= TARGET_END_EXCLUSIVE_LBA:
            raise ValueError(f"partition {index + 1} exceeds the safe J813 gap")
        partitions.append(
            {
                "index": index + 1,
                "name": name,
                "type_guid": guid_le(entry[:16]),
                "unique_guid": guid_le(entry[16:32]),
                "attributes": attributes,
                "image_first_lba": first_lba,
                "image_last_lba": last_lba,
                "target_first_lba": target_first,
                "target_last_lba": target_last,
                "blocks": last_lba - first_lba + 1,
                "bytes": (last_lba - first_lba + 1) * SECTOR_SIZE,
            }
        )

    return {
        "schema": "aurora.j813.windows-copy-plan.v1",
        "read_only_plan": True,
        "sector_size": SECTOR_SIZE,
        "source_image": str(image.resolve()),
        "source_disk_guid": disk_guid,
        "source_current_lba": current_lba,
        "source_backup_lba": backup_lba,
        "target_safe_start_lba": TARGET_START_LBA,
        "target_safe_end_exclusive_lba": TARGET_END_EXCLUSIVE_LBA,
        "target_safe_blocks": target_capacity,
        "partitions": partitions,
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("image", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    manifest = inspect(args.image)
    rendered = json.dumps(manifest, indent=2, sort_keys=True) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(rendered, encoding="utf-8")
    else:
        print(rendered, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
