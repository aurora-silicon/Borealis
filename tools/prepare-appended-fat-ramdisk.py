#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Validate a FAT image and emit the NTASI Mu appended-ramdisk header."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import struct
import sys
import uuid
import zlib


MAGIC = b"NTASIRDK"
VERSION = 2
HEADER = struct.Struct("<8sIIQII")
HEADER_SIZE = 4096
MAX_IMAGE_SIZE = 0x40000000
GPT_HEADER_SIGNATURE = b"EFI PART"
GPT_REVISION_1_0 = 0x00010000
GPT_BASIC_DATA_TYPE = uuid.UUID("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7").bytes_le


class RamdiskError(RuntimeError):
    pass


def validate_fat_boot_sector(boot_sector: bytes, image_size: int) -> dict[str, int]:
    if len(boot_sector) < 512 or image_size < 512:
        raise RamdiskError("FAT image is shorter than one 512-byte boot sector")
    if boot_sector[0] not in (0xE9, 0xEB):
        raise RamdiskError("FAT boot sector has no x86 jump opcode")
    if boot_sector[510:512] != b"\x55\xaa":
        raise RamdiskError("FAT boot sector has no 0x55AA signature")

    bytes_per_sector = int.from_bytes(boot_sector[11:13], "little")
    sectors_per_cluster = boot_sector[13]
    reserved_sectors = int.from_bytes(boot_sector[14:16], "little")
    fat_count = boot_sector[16]
    total_sectors = int.from_bytes(boot_sector[19:21], "little")
    if total_sectors == 0:
        total_sectors = int.from_bytes(boot_sector[32:36], "little")

    if not 512 <= bytes_per_sector <= 4096 or bytes_per_sector & (bytes_per_sector - 1):
        raise RamdiskError("FAT bytes-per-sector is not a power of two from 512 through 4096")
    if sectors_per_cluster == 0 or sectors_per_cluster & (sectors_per_cluster - 1):
        raise RamdiskError("FAT sectors-per-cluster is not a nonzero power of two")
    if reserved_sectors == 0:
        raise RamdiskError("FAT reserved-sector count is zero")
    if not 1 <= fat_count <= 4:
        raise RamdiskError("FAT table count is outside the supported range 1 through 4")
    if total_sectors == 0 or total_sectors * bytes_per_sector != image_size:
        raise RamdiskError("FAT BPB size does not exactly match the image file")

    return {
        "bytes_per_sector": bytes_per_sector,
        "sectors_per_cluster": sectors_per_cluster,
        "reserved_sectors": reserved_sectors,
        "fat_count": fat_count,
        "total_sectors": total_sectors,
    }


def validate_gpt_fat_disk(image: Path, image_size: int) -> dict[str, object]:
    if image_size < 34 * 512 or image_size % 512:
        raise RamdiskError("GPT disk size is not a whole number of 512-byte sectors")
    total_lbas = image_size // 512
    with image.open("rb") as stream:
        protective_mbr = stream.read(512)
        header_sector = stream.read(512)
    if protective_mbr[510:512] != b"\x55\xaa":
        raise RamdiskError("GPT disk has no protective-MBR signature")
    protective_entries = [
        protective_mbr[446 + index * 16 : 462 + index * 16]
        for index in range(4)
    ]
    if sum(entry[4] == 0xEE for entry in protective_entries) != 1:
        raise RamdiskError("GPT disk must have exactly one protective 0xEE MBR entry")
    if header_sector[:8] != GPT_HEADER_SIGNATURE:
        raise RamdiskError("disk is neither a flat FAT filesystem nor GPT")

    revision, header_size, header_crc, reserved = struct.unpack_from(
        "<IIII", header_sector, 8
    )
    current_lba, backup_lba, first_usable, last_usable = struct.unpack_from(
        "<QQQQ", header_sector, 24
    )
    entry_lba, entry_count, entry_size, entry_crc = struct.unpack_from(
        "<QIII", header_sector, 72
    )
    if revision != GPT_REVISION_1_0 or not 92 <= header_size <= 512 or reserved:
        raise RamdiskError("unsupported GPT header revision/size/reserved field")
    if current_lba != 1 or backup_lba != total_lbas - 1:
        raise RamdiskError("GPT primary/backup header LBAs do not match the disk")
    if not (2 <= first_usable <= last_usable < backup_lba):
        raise RamdiskError("GPT usable-LBA range is invalid")
    if not (2 <= entry_lba < first_usable):
        raise RamdiskError("GPT partition-entry array is outside its metadata range")
    if not (1 <= entry_count <= 4096 and 128 <= entry_size <= 1024 and entry_size % 8 == 0):
        raise RamdiskError("GPT partition-entry geometry is outside bounded limits")
    checked_header = bytearray(header_sector[:header_size])
    checked_header[16:20] = b"\0" * 4
    if zlib.crc32(checked_header) & 0xFFFFFFFF != header_crc:
        raise RamdiskError("GPT primary-header CRC does not match")

    entries_size = entry_count * entry_size
    entries_offset = entry_lba * 512
    if entries_offset + entries_size > first_usable * 512:
        raise RamdiskError("GPT partition-entry array overlaps usable space")
    with image.open("rb") as stream:
        stream.seek(entries_offset)
        entries = stream.read(entries_size)
    if len(entries) != entries_size or zlib.crc32(entries) & 0xFFFFFFFF != entry_crc:
        raise RamdiskError("GPT partition-entry array is short or has a bad CRC")

    data_partitions: list[tuple[int, int, int]] = []
    for index in range(entry_count):
        entry = entries[index * entry_size : (index + 1) * entry_size]
        if entry[:16] == bytes(16):
            continue
        if entry[:16] == GPT_BASIC_DATA_TYPE:
            first_lba, last_lba = struct.unpack_from("<QQ", entry, 32)
            data_partitions.append((index, first_lba, last_lba))
    if len(data_partitions) != 1:
        raise RamdiskError(
            "expected exactly one GPT Microsoft Basic Data partition, "
            f"found {len(data_partitions)}"
        )
    partition_index, partition_lba, partition_last_lba = data_partitions[0]
    if not first_usable <= partition_lba <= partition_last_lba <= last_usable:
        raise RamdiskError("GPT Basic Data partition lies outside usable LBAs")
    partition_size = (partition_last_lba - partition_lba + 1) * 512
    partition_offset = partition_lba * 512
    with image.open("rb") as stream:
        stream.seek(partition_offset)
        fat = validate_fat_boot_sector(stream.read(512), partition_size)
    return {
        "layout": "gpt-fat",
        "sector_size": 512,
        "total_lbas": total_lbas,
        "partition_index": partition_index + 1,
        "partition_type": "microsoft-basic-data",
        "partition_offset": partition_offset,
        "partition_size": partition_size,
        "fat": fat,
    }


def validate_ramdisk_image(image: Path, image_size: int) -> dict[str, object]:
    with image.open("rb") as stream:
        first_sector = stream.read(512)
    try:
        fat = validate_fat_boot_sector(first_sector, image_size)
    except RamdiskError:
        return validate_gpt_fat_disk(image, image_size)
    return {
        "layout": "flat-fat",
        "partition_offset": 0,
        "partition_size": image_size,
        "fat": fat,
    }


def crc32_file(path: Path) -> int:
    checksum = 0
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            checksum = zlib.crc32(block, checksum)
    return checksum & 0xFFFFFFFF


def build_header(image: Path) -> tuple[bytes, dict[str, object]]:
    image_size = image.stat().st_size
    if image_size > MAX_IMAGE_SIZE:
        raise RamdiskError(
            f"FAT image is {image_size} bytes; maximum is {MAX_IMAGE_SIZE}"
        )
    disk = validate_ramdisk_image(image, image_size)
    image_crc32 = crc32_file(image)
    prefix = struct.pack(
        "<8sIIQI", MAGIC, VERSION, HEADER_SIZE, image_size, image_crc32
    )
    header_crc32 = zlib.crc32(prefix) & 0xFFFFFFFF
    header = HEADER.pack(
        MAGIC, VERSION, HEADER_SIZE, image_size, image_crc32, header_crc32
    ) + bytes(HEADER_SIZE - HEADER.size)
    return header, {
        "schema_version": 1,
        "magic": MAGIC.decode("ascii"),
        "version": VERSION,
        "header_size": len(header),
        "image": str(image),
        "image_size": image_size,
        "image_crc32": f"0x{image_crc32:08x}",
        "header_crc32": f"0x{header_crc32:08x}",
        "disk": disk,
        "fat": disk["fat"],
    }


def parser() -> argparse.ArgumentParser:
    result = argparse.ArgumentParser(description=__doc__)
    result.add_argument("--input", type=Path, required=True, help="in-place FAT filesystem image")
    result.add_argument(
        "--header-output",
        type=Path,
        required=True,
        help="new page-sized aligned-payload header path",
    )
    return result


def main() -> int:
    args = parser().parse_args()
    try:
        image = args.input.expanduser().resolve(strict=True)
        output = args.header_output.expanduser().resolve()
        if output.exists():
            raise RamdiskError(f"refusing to overwrite header output: {output}")
        header, record = build_header(image)
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_bytes(header)
        print(json.dumps(record, indent=2, sort_keys=True))
        return 0
    except (OSError, RamdiskError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
