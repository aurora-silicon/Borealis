#!/usr/bin/env python3
"""Patch architectural PMU accesses in an ARM64 Windows PE/COFF image.

T8142 does not expose the architectural PMU register bank to an EL1 guest.
Windows boot applications probe that bank directly and branch to their fatal
exception vector when an access is undefined.  Mu patches EFI LoadedImage
objects at runtime; this companion tool handles images such as winload.efi
that bootmgfw maps directly from boot.wim.
"""

from __future__ import annotations

import argparse
import pathlib
import shutil
import struct
import sys


DOS_SIGNATURE = b"MZ"
PE_SIGNATURE = b"PE\0\0"
PE32_PLUS_MAGIC = 0x20B
IMAGE_FILE_MACHINE_ARM64 = 0xAA64
IMAGE_SCN_MEM_EXECUTE = 0x20000000

AARCH64_REGISTER_MASK = 0x0000001F
AARCH64_SYSTEM_REG_MASK = 0xFFFFFFE0
AARCH64_MRS_PMCCNTR_EL0 = 0xD53B9D00
AARCH64_MRS_PMCR_EL0 = 0xD53B9C00
AARCH64_MSR_PMCNTENCLR_EL0 = 0xD51B9C40
AARCH64_MSR_PMOVSCLR_EL0 = 0xD51B9C60
AARCH64_MSR_PMINTENCLR_EL1 = 0xD5189E40
AARCH64_MSR_PMCR_EL0 = 0xD51B9C00
AARCH64_MSR_PMCCFILTR_EL0 = 0xD51BEFE0
AARCH64_MSR_PMCNTENSET_EL0 = 0xD51B9C20
AARCH64_MSR_PMUSERENR_EL0 = 0xD51B9E00
AARCH64_MRS_CNTPCT_EL0 = 0xD53BE020
AARCH64_MOV_XD_ZERO = 0xD2800000
AARCH64_NOP = 0xD503201F

NOOP_WRITES = {
    AARCH64_MSR_PMCNTENCLR_EL0,
    AARCH64_MSR_PMOVSCLR_EL0,
    AARCH64_MSR_PMINTENCLR_EL1,
    AARCH64_MSR_PMCR_EL0,
    AARCH64_MSR_PMCCFILTR_EL0,
    AARCH64_MSR_PMCNTENSET_EL0,
    AARCH64_MSR_PMUSERENR_EL0,
}


class PeFormatError(ValueError):
    pass


def calculate_pe_checksum(data: bytes | bytearray, checksum_offset: int) -> int:
    """Return the Windows PE checksum with the CheckSum field treated as zero."""
    if checksum_offset < 0 or checksum_offset > len(data) - 4:
        raise PeFormatError("PE checksum field extends past end of file")

    checksum = 0
    for offset in range(0, len(data), 2):
        if checksum_offset <= offset < checksum_offset + 4:
            word = 0
        elif offset + 1 < len(data):
            word = data[offset] | (data[offset + 1] << 8)
        else:
            word = data[offset]
        checksum += word
        checksum = (checksum & 0xFFFF) + (checksum >> 16)

    checksum = (checksum & 0xFFFF) + (checksum >> 16)
    return (checksum + len(data)) & 0xFFFFFFFF


def patch_instruction(instruction: int) -> int | None:
    opcode = instruction & AARCH64_SYSTEM_REG_MASK
    register = instruction & AARCH64_REGISTER_MASK

    if opcode == AARCH64_MRS_PMCCNTR_EL0:
        return AARCH64_MRS_CNTPCT_EL0 | register
    if opcode == AARCH64_MRS_PMCR_EL0:
        return AARCH64_MOV_XD_ZERO | register
    if opcode in NOOP_WRITES:
        return AARCH64_NOP
    return None


def patch_pe(data: bytearray) -> tuple[int, list[tuple[str, int]], int]:
    if len(data) < 0x40 or data[:2] != DOS_SIGNATURE:
        raise PeFormatError("missing DOS MZ header")

    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_offset > len(data) - 24 or data[pe_offset : pe_offset + 4] != PE_SIGNATURE:
        raise PeFormatError("missing PE signature")

    machine, section_count = struct.unpack_from("<HH", data, pe_offset + 4)
    optional_size = struct.unpack_from("<H", data, pe_offset + 20)[0]
    optional_offset = pe_offset + 24
    section_offset = optional_offset + optional_size

    if machine != IMAGE_FILE_MACHINE_ARM64:
        raise PeFormatError(f"expected ARM64 machine 0xAA64, found 0x{machine:04x}")
    if optional_offset > len(data) - 2:
        raise PeFormatError("truncated optional header")
    if struct.unpack_from("<H", data, optional_offset)[0] != PE32_PLUS_MAGIC:
        raise PeFormatError("expected PE32+ optional header")
    if optional_size < 68:
        raise PeFormatError("optional header omits PE checksum field")
    if section_count == 0 or section_count > 128:
        raise PeFormatError(f"invalid section count {section_count}")
    if section_offset + section_count * 40 > len(data):
        raise PeFormatError("truncated section table")

    total = 0
    patched_sections: list[tuple[str, int]] = []
    for index in range(section_count):
        header = section_offset + index * 40
        name = bytes(data[header : header + 8]).split(b"\0", 1)[0].decode(
            "ascii", errors="replace"
        )
        raw_size, raw_offset = struct.unpack_from("<II", data, header + 16)
        characteristics = struct.unpack_from("<I", data, header + 36)[0]

        if (characteristics & IMAGE_SCN_MEM_EXECUTE) == 0 or raw_size < 4:
            continue
        if raw_offset > len(data) or raw_size > len(data) - raw_offset:
            raise PeFormatError(f"section {name!r} extends past end of file")

        section_patches = 0
        for offset in range(raw_offset, raw_offset + raw_size - 3, 4):
            instruction = struct.unpack_from("<I", data, offset)[0]
            replacement = patch_instruction(instruction)
            if replacement is None or replacement == instruction:
                continue
            struct.pack_into("<I", data, offset, replacement)
            section_patches += 1

        if section_patches:
            patched_sections.append((name, section_patches))
            total += section_patches

    checksum_offset = optional_offset + 64
    checksum = calculate_pe_checksum(data, checksum_offset)
    struct.pack_into("<I", data, checksum_offset, checksum)

    return total, patched_sections, checksum


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=pathlib.Path, help="ARM64 PE/COFF input")
    parser.add_argument("output", nargs="?", type=pathlib.Path, help="patched output")
    parser.add_argument(
        "--in-place",
        action="store_true",
        help="replace INPUT atomically instead of writing OUTPUT",
    )
    parser.add_argument(
        "--require-patches",
        action="store_true",
        help="fail if the image contains no patchable PMU instructions",
    )
    args = parser.parse_args()

    if args.in_place and args.output is not None:
        parser.error("OUTPUT cannot be used with --in-place")
    if not args.in_place and args.output is None:
        parser.error("provide OUTPUT or use --in-place")

    source = args.input.resolve()
    destination = source if args.in_place else args.output.resolve()
    data = bytearray(source.read_bytes())

    try:
        count, sections, checksum = patch_pe(data)
    except PeFormatError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    if args.require_patches and count == 0:
        print("error: no patchable PMU instructions found", file=sys.stderr)
        return 3

    temporary = destination.with_name(destination.name + ".tmp")
    temporary.parent.mkdir(parents=True, exist_ok=True)
    temporary.write_bytes(data)
    shutil.copymode(source, temporary)
    temporary.replace(destination)

    detail = ", ".join(f"{name}:{patched}" for name, patched in sections) or "none"
    print(
        f"patched={count} sections={detail} pe-checksum=0x{checksum:08x} "
        f"output={destination}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
