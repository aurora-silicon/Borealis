#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Wrap a flat FAT ramdisk image in a GPT disk so Mu can boot it.

`BootRamdiskHelperDxe` registers the appended image with `RamDiskDxe` and then
looks for the exact ``VirtualDisk/HD(1,GPT)`` data child before it will set
`BootNext`.  EDK2's PartitionDxe only produces that child for a disk carrying a
protective MBR plus a valid GPT, so a bare FAT volume registers fine and then
fails `ConnectController` with `EFI_NOT_FOUND` -- the firmware falls through to
the internal ESP and the RAM disk never boots.

This wraps an existing flat FAT volume, byte for byte unmodified, as partition 1
of a GPT disk typed Microsoft Basic Data, which is exactly what
`prepare-appended-fat-ramdisk.py::validate_gpt_fat_disk` accepts.
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import sys
import uuid
import zlib
from pathlib import Path

SECTOR = 512
ENTRY_SIZE = 128
ENTRY_COUNT = 128
ENTRY_LBAS = (ENTRY_SIZE * ENTRY_COUNT) // SECTOR  # 32
PARTITION_LBA = 2048  # 1 MiB alignment
GPT_SIGNATURE = b"EFI PART"
GPT_REVISION_1_0 = 0x00010000
GPT_HEADER_SIZE = 92
BASIC_DATA_TYPE = uuid.UUID("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7").bytes_le

# `BootRamdiskHelperDxe::FindRamdiskPartitionDevicePath` will only accept a
# child whose HARDDRIVE_DEVICE_PATH.Signature equals this sentinel, which for
# SIGNATURE_TYPE_GUID is the partition's *UniquePartitionGUID* (partition-entry
# offset 16) -- not the PartitionTypeGUID at offset 0, which must stay
# Microsoft Basic Data. The value spells "NTAS"/"I-"/"GB"; see
# mu/Silicon/Apple/AppleSiliconPkg/Drivers/BootRamdiskHelperDxe/BootRamdiskHelperDxe.c
# (mNtasiEvidencePartitionGuid). Exactly one partition may carry it: a second
# match makes the helper fail with EFI_COMPROMISED_DATA.
NTASI_EVIDENCE_PARTITION_GUID = "4E544153-492D-4742-9414-000000000002"


def build_protective_mbr(total_lbas: int) -> bytes:
    mbr = bytearray(SECTOR)
    # One and only one 0xEE entry, as the validator requires.
    entry = bytearray(16)
    entry[0] = 0x00                      # not bootable
    entry[1:4] = b"\x00\x02\x00"         # CHS start (legacy, ignored)
    entry[4] = 0xEE                      # GPT protective
    entry[5:8] = b"\xff\xff\xff"         # CHS end (legacy, ignored)
    entry[8:12] = (1).to_bytes(4, "little")
    span = min(total_lbas - 1, 0xFFFFFFFF)
    entry[12:16] = span.to_bytes(4, "little")
    mbr[446:462] = entry
    mbr[510:512] = b"\x55\xaa"
    return bytes(mbr)


def build_entries(partition_lba: int, partition_last_lba: int,
                  partition_guid: uuid.UUID, name: str) -> bytes:
    entries = bytearray(ENTRY_SIZE * ENTRY_COUNT)
    entry = bytearray(ENTRY_SIZE)
    entry[0:16] = BASIC_DATA_TYPE
    entry[16:32] = partition_guid.bytes_le
    entry[32:40] = partition_lba.to_bytes(8, "little")
    entry[40:48] = partition_last_lba.to_bytes(8, "little")
    entry[48:56] = (0).to_bytes(8, "little")  # attributes
    label = name.encode("utf-16-le")[: 72 - 2]
    entry[56:56 + len(label)] = label
    entries[0:ENTRY_SIZE] = entry
    return bytes(entries)


def build_header(*, current_lba: int, backup_lba: int, first_usable: int,
                 last_usable: int, disk_guid: uuid.UUID, entry_lba: int,
                 entries_crc: int) -> bytes:
    header = bytearray(SECTOR)
    header[0:8] = GPT_SIGNATURE
    struct.pack_into("<III", header, 8, GPT_REVISION_1_0, GPT_HEADER_SIZE, 0)
    struct.pack_into("<I", header, 20, 0)  # reserved
    struct.pack_into("<QQQQ", header, 24, current_lba, backup_lba,
                     first_usable, last_usable)
    header[56:72] = disk_guid.bytes_le
    struct.pack_into("<QIII", header, 72, entry_lba, ENTRY_COUNT, ENTRY_SIZE,
                     entries_crc)
    # CRC is computed over exactly GPT_HEADER_SIZE bytes with the CRC field zero.
    crc = zlib.crc32(bytes(header[:GPT_HEADER_SIZE])) & 0xFFFFFFFF
    struct.pack_into("<I", header, 16, crc)
    return bytes(header)


def wrap(source: Path, destination: Path, *, disk_guid: uuid.UUID,
         partition_guid: uuid.UUID, label: str) -> dict:
    fat_size = source.stat().st_size
    if fat_size % SECTOR:
        raise SystemExit(
            f"FAT image {fat_size} bytes is not a whole number of {SECTOR}-byte sectors"
        )
    fat_lbas = fat_size // SECTOR

    partition_lba = PARTITION_LBA
    partition_last_lba = partition_lba + fat_lbas - 1
    last_usable = partition_last_lba
    backup_entries_lba = last_usable + 1
    backup_lba = backup_entries_lba + ENTRY_LBAS
    total_lbas = backup_lba + 1
    first_usable = 2 + ENTRY_LBAS
    if partition_lba < first_usable:
        raise SystemExit("partition start precedes the GPT metadata")

    entries = build_entries(partition_lba, partition_last_lba, partition_guid,
                            label)
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    primary = build_header(current_lba=1, backup_lba=backup_lba,
                           first_usable=first_usable, last_usable=last_usable,
                           disk_guid=disk_guid, entry_lba=2,
                           entries_crc=entries_crc)
    backup = build_header(current_lba=backup_lba, backup_lba=1,
                          first_usable=first_usable, last_usable=last_usable,
                          disk_guid=disk_guid, entry_lba=backup_entries_lba,
                          entries_crc=entries_crc)

    with destination.open("wb") as out:
        out.write(build_protective_mbr(total_lbas))
        out.write(primary)
        out.write(entries)
        pad = partition_lba * SECTOR - out.tell()
        if pad < 0:
            raise SystemExit("GPT metadata overran the partition start")
        out.write(b"\0" * pad)
        with source.open("rb") as stream:
            while block := stream.read(8 * 1024 * 1024):
                out.write(block)
        assert out.tell() == (partition_last_lba + 1) * SECTOR
        out.write(entries)
        out.write(backup)
        assert out.tell() == total_lbas * SECTOR

    return {
        "total_lbas": total_lbas,
        "size": total_lbas * SECTOR,
        "partition_lba": partition_lba,
        "partition_last_lba": partition_last_lba,
        "partition_size": fat_lbas * SECTOR,
        "first_usable": first_usable,
        "last_usable": last_usable,
        "backup_lba": backup_lba,
        "disk_guid": str(disk_guid).upper(),
        "partition_guid": str(partition_guid).upper(),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--label", default="AURORAPE")
    parser.add_argument("--disk-guid", default=None)
    parser.add_argument(
        "--partition-guid", default=NTASI_EVIDENCE_PARTITION_GUID,
        help="UniquePartitionGUID for partition 1; defaults to the sentinel "
             "BootRamdiskHelperDxe matches on",
    )
    args = parser.parse_args()

    disk_guid = uuid.UUID(args.disk_guid) if args.disk_guid else uuid.uuid4()
    partition_guid = (
        uuid.UUID(args.partition_guid) if args.partition_guid else uuid.uuid4()
    )
    if args.output.exists():
        raise SystemExit(
            f"refusing to overwrite existing artifact {args.output}"
        )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    info = wrap(args.input, args.output, disk_guid=disk_guid,
                partition_guid=partition_guid, label=args.label)

    digest = hashlib.sha256()
    with args.output.open("rb") as stream:
        while block := stream.read(8 * 1024 * 1024):
            digest.update(block)
    info["sha256"] = digest.hexdigest()
    for key, value in info.items():
        print(f"{key}: {value}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
