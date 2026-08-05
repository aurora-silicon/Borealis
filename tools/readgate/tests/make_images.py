#!/usr/bin/env python3
"""Build synthetic disk images for the read-verification gate test suite.

The "good" image reproduces the exact measured layout of the target's internal
Apple NAND SSD: 4096-byte logical sectors, eight partitions at the byte offsets
read back through AppleNvme.sys on 2026-08-03 and corroborated to four
significant figures by the user's macOS `diskutil` output.

Every other image is that image with ONE thing wrong. The point of the suite is
not to watch the gate pass -- it is to prove that each specific defect actually
makes it fail, and fail for the right reason. A gate whose negative cases have
never been executed is a gate that has only ever been inspected.

Images are sparse; the apparent size is 465 GiB but only a few hundred KiB of
blocks are ever written.
"""
import binascii
import os
import struct
import sys

SECTOR = 4096
DISK_BYTES = 500277792768
DISK_LBAS = DISK_BYTES // SECTOR              # 122138133
BACKUP_HDR_LBA = DISK_LBAS - 1                # 122138132
BACKUP_ENT_LBA = BACKUP_HDR_LBA - 4           # 4 sectors hold 128*128 bytes
FIRST_USABLE = 6
LAST_USABLE = BACKUP_ENT_LBA - 1

DISK_GUID = "F6C7D874-116F-4156-AD0B-CF6D313330FB"

APFS = "7C3457EF-0000-11AA-AA11-00306543ECAC"
PREBOOT = "69646961-6700-11AA-AA11-00306543ECAC"
ESP = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
MSR = "E3C9E316-0B5C-4DB8-817D-F92DF00215AE"
MSBD = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
WINRE = "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC"
RECOVERY_OS = "52637672-7900-11AA-AA11-00306543ECAC"

# (type, start_lba, blocks, name, filesystem)
LAYOUT = [
    (PREBOOT,     6,         128000,   "iBootSystemContainer", "apfs"),
    (APFS,        128006,    70997760, "Container",            "apfs"),
    (APFS,        71125766,  610304,   "",                     "apfs"),
    (ESP,         71736070,  66560,    "",                     "fat32"),
    (MSR,         71802630,  4096,     "",                     "none"),
    (MSBD,        71806976,  48827648, "",                     "ntfs"),
    (WINRE,       120634624, 192512,   "",                     "ntfs"),
    (RECOVERY_OS, 120827419, 1310709,  "RecoveryOSContainer",  "apfs"),
]


def guid_bytes(s: str) -> bytes:
    """GPT stores a GUID with the first three fields little-endian."""
    p = s.split("-")
    return (
        struct.pack("<I", int(p[0], 16))
        + struct.pack("<H", int(p[1], 16))
        + struct.pack("<H", int(p[2], 16))
        + bytes.fromhex(p[3])
        + bytes.fromhex(p[4])
    )


def uniq_guid(i: int) -> bytes:
    return guid_bytes("00000000-0000-4000-8000-%012X" % (0xA0000 + i))


def fs_block(kind: str, bps: int) -> bytes:
    """One 4096-byte sector carrying the filesystem's identifying header."""
    b = bytearray(SECTOR)
    if kind == "apfs":
        b[32:36] = b"NXSB"
        struct.pack_into("<I", b, 36, SECTOR)
    elif kind == "fat32":
        b[0:3] = b"\xeb\x58\x90"
        b[3:11] = b"MSWIN4.1"
        struct.pack_into("<H", b, 11, bps)
        b[13] = 8
        struct.pack_into("<H", b, 14, 32)
        b[16] = 2
        b[82:90] = b"FAT32   "
        b[510:512] = b"\x55\xaa"
    elif kind == "ntfs":
        b[0:3] = b"\xeb\x52\x90"
        b[3:11] = b"NTFS    "
        struct.pack_into("<H", b, 11, bps)
        b[13] = 8
        b[510:512] = b"\x55\xaa"
    elif kind == "none":
        pass
    else:
        raise ValueError(kind)
    return bytes(b)


def build_entries(layout, entry_size=128, count=128) -> bytes:
    buf = bytearray(entry_size * count)
    for i, (typ, start, blocks, name, _fs) in enumerate(layout):
        o = i * entry_size
        buf[o:o + 16] = guid_bytes(typ)
        buf[o + 16:o + 32] = uniq_guid(i)
        struct.pack_into("<Q", buf, o + 32, start)
        struct.pack_into("<Q", buf, o + 40, start + blocks - 1)
        struct.pack_into("<Q", buf, o + 48, 0)
        enc = name.encode("utf-16-le")[:70]
        buf[o + 56:o + 56 + len(enc)] = enc
    return bytes(buf)


def build_header(my_lba, alt_lba, ent_lba, entries, disk_guid, count=128,
                 entry_size=128, first_usable=FIRST_USABLE,
                 last_usable=LAST_USABLE) -> bytes:
    h = bytearray(SECTOR)
    h[0:8] = b"EFI PART"
    struct.pack_into("<I", h, 8, 0x00010000)
    struct.pack_into("<I", h, 12, 92)
    struct.pack_into("<Q", h, 24, my_lba)
    struct.pack_into("<Q", h, 32, alt_lba)
    struct.pack_into("<Q", h, 40, first_usable)
    struct.pack_into("<Q", h, 48, last_usable)
    h[56:72] = guid_bytes(disk_guid)
    struct.pack_into("<Q", h, 72, ent_lba)
    struct.pack_into("<I", h, 80, count)
    struct.pack_into("<I", h, 84, entry_size)
    struct.pack_into("<I", h, 88, binascii.crc32(entries) & 0xFFFFFFFF)
    struct.pack_into("<I", h, 16, binascii.crc32(bytes(h[0:92])) & 0xFFFFFFFF)
    return bytes(h)


def write_image(path, *, layout=None, fs_offsets_512=False, bpb=None,
                corrupt_entries_crc=False, parts_shift=None, parts_drop=None,
                msr_fs=None):
    layout = layout or LAYOUT
    bpb = bpb or {}
    if os.path.exists(path):
        os.unlink(path)
    with open(path, "wb") as f:
        f.truncate(DISK_BYTES)

        # Filesystem headers go down FIRST and the GPT structures second.
        # In the off8x image a 512-byte-scaled offset for partition 1 lands at
        # byte 3072, overlapping the GPT header sector. Writing the GPT last
        # keeps that mutation confined to the thing it is meant to test --
        # otherwise the image would fail on a corrupt GPT and the test would
        # "pass" while proving nothing about the magic check.
        parts = []
        for i, (typ, start, blocks, name, fs) in enumerate(layout, start=1):
            kind = fs
            if typ == MSR and msr_fs:
                kind = msr_fs
            sector_bytes = fs_block(kind, bpb.get(i, SECTOR))
            # The whole point of the off8x image: the filesystem header sits
            # where a 512-byte-sector reader would have put it, so a correct
            # 4096-byte-sector read finds nothing.
            off = start * (512 if fs_offsets_512 else SECTOR)
            f.seek(off)
            f.write(sector_bytes)
            parts.append((i, start * SECTOR))

        entries = build_entries(layout)
        primary = build_header(1, BACKUP_HDR_LBA, 2, entries, DISK_GUID)
        backup = build_header(BACKUP_HDR_LBA, 1, BACKUP_ENT_LBA, entries,
                              DISK_GUID)

        # protective MBR
        mbr = bytearray(SECTOR)
        mbr[446 + 4] = 0xEE
        mbr[510:512] = b"\x55\xaa"
        f.seek(0)
        f.write(bytes(mbr))

        f.seek(1 * SECTOR)
        f.write(primary)
        f.seek(2 * SECTOR)
        f.write(entries)
        if corrupt_entries_crc:
            # Flip a byte AFTER the header CRC was computed over the clean
            # array, so what is on the disk no longer matches the stored CRC.
            f.seek(2 * SECTOR + 200)
            f.write(b"\xAA")
        f.seek(BACKUP_ENT_LBA * SECTOR)
        f.write(entries)
        f.seek(BACKUP_HDR_LBA * SECTOR)
        f.write(backup)

    with open(path + ".parts", "w") as f:
        for idx, base in parts:
            if parts_drop and idx in parts_drop:
                continue
            if parts_shift and idx in parts_shift:
                base += parts_shift[idx]
            f.write(f"{idx} {base}\n")


def main(outdir: str) -> int:
    os.makedirs(outdir, exist_ok=True)
    j = lambda n: os.path.join(outdir, n)

    # 1. the real thing
    write_image(j("good.img"))

    # 2. reads correct, but three filesystems declare 512-byte sectors --
    #    the live hypothesis for why SYSTEM/Windows/Recovery read RAW while
    #    EFI - ASAHI mounts.
    write_image(j("bpb512.img"), bpb={4: 512, 6: 512, 7: 512})

    # 3. every filesystem header sits 8x closer to LBA 0 than it should --
    #    the "reads land at the wrong offset" hypothesis.
    write_image(j("off8x.img"), fs_offsets_512=True)

    # 4. GPT entry array no longer matches its stored CRC
    write_image(j("badgpt.img"), corrupt_entries_crc=True)

    # 5. a plausible but WRONG layout: Windows partition moved one block
    moved = list(LAYOUT)
    moved[5] = (MSBD, 71806977, 48827647, "", "ntfs")
    write_image(j("wrongstart.img"), layout=moved)

    # 6. a ninth partition appears
    extra = list(LAYOUT) + [(APFS, 121900000, 100000, "extra", "apfs")]
    write_image(j("extrapart.img"), layout=extra)

    # 7. the Microsoft Reserved partition suddenly has a filesystem. This is
    #    the case that proves "expect none" is a real check rather than a skip.
    write_image(j("msrfs.img"), msr_fs="fat32")

    # 8. a partition type GUID nobody recognises
    unk = list(LAYOUT)
    unk[6] = ("11112222-3333-4444-5555-666677778888", 120634624, 192512, "",
              "ntfs")
    write_image(j("unknowntype.img"), layout=unk)

    # 9. the second read path disagrees with the first by one sector
    write_image(j("pathshift.img"), parts_shift={6: SECTOR})

    # 10. the second read path is missing for one partition
    write_image(j("pathmissing.img"), parts_drop={7})

    # 11. THE DISK AFTER THE USER REPARTITIONS IT. Different disk GUID,
    #     different partition count, different types. The pinned table cannot
    #     describe it, and the gate must say THAT rather than emit a pile of
    #     per-partition mismatches that read like disk damage.
    global DISK_GUID
    old = DISK_GUID
    DISK_GUID = "0A1B2C3D-4E5F-4061-8273-8495A6B7C8D9"
    repart = [
        (PREBOOT, 6,        128000,   "iSCPreboot",   "apfs"),
        (APFS,    128006,   58940963, "Macintosh HD", "apfs"),
        (ESP,     59068969, 66560,    "NEWSYS",       "fat32"),
        (MSBD,    59135529, 48832215, "NewWindows",   "ntfs"),
        (APFS,    108288262, 610304,  "Windows m1n1", "apfs"),
    ]
    write_image(j("repartitioned.img"), layout=repart)
    DISK_GUID = old

    # 12. More partitions than the gate has per-partition source slots (16).
    #     Index 16+ used to have its two-path check silently skipped -- no
    #     [FAIL], no [skip], no line at all.
    many = list(LAYOUT)
    base = 118000000
    for n in range(8):
        many.append((APFS, base + n * 20000, 10000, "extra%d" % n, "apfs"))
    write_image(j("manypart.img"), layout=many)

    print("images written to", outdir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1] if len(sys.argv) > 1 else "images"))
