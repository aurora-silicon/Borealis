#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Prove, against the built image, that AppleSdHost.sys reads its aperture
32 bits at a time.

The whole driver exists because the GL9755 answers sub-word MMIO reads with
all-ones.  "Only ever read 32 bits wide" is therefore not a style rule, it is
the fix, and a source-level convention is not enough to guarantee it survives
future edits.  This checks the shipped binary.

It works by resolving each imported sdport register accessor to its slot in the
import address table and then counting the `adrp`/`ldr` pairs in .text that
load from that slot -- which is how every call to an imported function is
expressed on ARM64.  A grep for symbol names does NOT work here and must not be
used: a linked driver has no symbol table, so such a grep silently reports zero
for everything and passes no matter what the driver does.

Expected result: exactly one call site each for SdPortReadRegisterUshort and
SdPortReadRegisterUchar -- the two reads in AppleSdHostProbeWidth, which exist
to MEASURE the defect -- and none anywhere else.
"""

from __future__ import annotations

import struct
import sys


ALLOWED_SUBWORD_READ_SITES = {
    # AppleSdHostProbeWidth reads CAPABILITIES once at each width so the
    # verdict is a measurement of the device rather than of our own arithmetic.
    "SdPortReadRegisterUshort": 1,
    "SdPortReadRegisterUchar": 1,
}


def parse_pe(data: bytes):
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe : pe + 4] != b"PE\0\0":
        raise SystemExit("not a PE image")
    sections = struct.unpack_from("<H", data, pe + 6)[0]
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    magic = struct.unpack_from("<H", data, optional)[0]
    if magic != 0x20B:
        raise SystemExit("expected a PE32+ image")
    image_base = struct.unpack_from("<Q", data, optional + 24)[0]
    directories = optional + 112
    import_rva, _ = struct.unpack_from("<II", data, directories + 8)

    table = []
    for index in range(sections):
        offset = pe + 24 + optional_size + index * 40
        name = data[offset : offset + 8].rstrip(b"\0").decode()
        virtual_size, virtual_address, raw_size, raw_pointer = struct.unpack_from(
            "<IIII", data, offset + 8
        )
        table.append((name, virtual_address, virtual_size, raw_pointer, raw_size))

    return image_base, import_rva, table


def rva_to_offset(sections, rva: int):
    for _, virtual_address, virtual_size, raw_pointer, raw_size in sections:
        if virtual_address <= rva < virtual_address + max(virtual_size, raw_size):
            return raw_pointer + (rva - virtual_address)
    return None


def read_cstring(data: bytes, offset: int) -> str:
    end = data.index(b"\0", offset)
    return data[offset:end].decode()


def import_address_table(data: bytes, sections, import_rva: int) -> dict[int, str]:
    """Map each import address table RVA to the symbol it resolves."""
    slots: dict[int, str] = {}
    descriptor = rva_to_offset(sections, import_rva)
    if descriptor is None:
        raise SystemExit("no import directory")

    while True:
        lookup_rva, _, _, name_rva, iat_rva = struct.unpack_from(
            "<IIIII", data, descriptor
        )
        if lookup_rva == 0 and iat_rva == 0 and name_rva == 0:
            break

        module = read_cstring(data, rva_to_offset(sections, name_rva)).lower()
        lookup = rva_to_offset(sections, lookup_rva or iat_rva)
        entry_rva = iat_rva
        while True:
            entry = struct.unpack_from("<Q", data, lookup)[0]
            if entry == 0:
                break
            if entry & (1 << 63):
                symbol = f"{module}#{entry & 0xFFFF}"
            else:
                hint = rva_to_offset(sections, entry & 0x7FFFFFFF)
                symbol = read_cstring(data, hint + 2)
            slots[entry_rva] = symbol
            lookup += 8
            entry_rva += 8

        descriptor += 20

    return slots


def sign_extend(value: int, bits: int) -> int:
    if value & (1 << (bits - 1)):
        return value - (1 << bits)
    return value


def count_iat_loads(data: bytes, sections, image_base: int) -> dict[str, int]:
    """Count the CALL SITES of each imported function.

    On ARM64 the linker emits one import stub per symbol -- `adrp x16, IAT` /
    `ldr x16, [x16, #off]` / `br x16` -- and every caller reaches it with a
    direct `bl`.  So counting the adrp/ldr pairs counts STUBS, not call sites,
    and would report 1 for every import no matter how often it is used.  The
    call sites are the `bl`s that target each stub.

    A compiler that inlined the IAT load at the call site instead of using a
    stub would produce an adrp/ldr pair with no `bl` pointing at it; such a
    site is counted as one call site of its own, so neither code shape can
    under-report.
    """
    text = next((s for s in sections if s[0] == ".text"), None)
    if text is None:
        raise SystemExit("no .text section")

    _, virtual_address, virtual_size, raw_pointer, raw_size = text
    size = min(virtual_size, raw_size) & ~3
    code = data[raw_pointer : raw_pointer + size]

    slots = import_address_table(data, sections, IMPORT_RVA)

    pages: dict[int, int] = {}
    # stub entry address -> symbol
    stubs: dict[int, str] = {}
    # every bl target -> how many times it is called
    calls: dict[int, int] = {}
    pending_adrp: dict[int, int] = {}

    for index in range(0, size, 4):
        insn = struct.unpack_from("<I", code, index)[0]
        pc = virtual_address + index

        # BL #imm26
        if (insn & 0xFC000000) == 0x94000000:
            target = pc + (sign_extend(insn & 0x03FFFFFF, 26) * 4)
            calls[target] = calls.get(target, 0) + 1
            continue

        # ADRP Xd, #imm
        if (insn & 0x9F000000) == 0x90000000:
            rd = insn & 0x1F
            immlo = (insn >> 29) & 0x3
            immhi = (insn >> 5) & 0x7FFFF
            imm = sign_extend((immhi << 2) | immlo, 21) << 12
            pages[rd] = ((pc & ~0xFFF) + imm) & 0xFFFFFFFF
            pending_adrp[rd] = pc
            continue

        # LDR Xt, [Xn, #imm12]  (64-bit, unsigned offset)
        if (insn & 0xFFC00000) == 0xF9400000:
            rn = (insn >> 5) & 0x1F
            rt = insn & 0x1F
            if rn in pages:
                target = pages[rn] + (((insn >> 10) & 0xFFF) * 8)
                if target in slots:
                    # The stub starts at the adrp that formed the page.
                    stubs[pending_adrp.get(rn, pc)] = slots[target]
            pages.pop(rt, None)
            pending_adrp.pop(rt, None)
            continue

        rd = insn & 0x1F
        if (insn & 0x7F000000) in (0x11000000, 0x51000000):  # ADD/SUB immediate
            pages.pop(rd, None)
            pending_adrp.pop(rd, None)

    counts: dict[str, int] = {}
    for entry, symbol in stubs.items():
        # A stub nobody calls is an inlined use at that very address.
        counts[symbol] = counts.get(symbol, 0) + max(calls.get(entry, 0), 1)

    _ = image_base
    return counts


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: check-access-width.py <AppleSdHost.sys>", file=sys.stderr)
        return 2

    data = open(sys.argv[1], "rb").read()
    global IMPORT_RVA
    image_base, IMPORT_RVA, sections = parse_pe(data)
    counts = count_iat_loads(data, sections, image_base)

    ulong_reads = counts.get("SdPortReadRegisterUlong", 0)
    buffer_reads = counts.get("SdPortReadRegisterBufferUlong", 0)

    print("register accessor call sites in AppleSdHost.sys:")
    for symbol in sorted(counts):
        if symbol.startswith("SdPortRead") or symbol.startswith("SdPortWrite"):
            print(f"  {symbol:34} {counts[symbol]}")

    failures = []

    # The dword reader must actually be used; a driver that reads nothing would
    # otherwise pass the sub-word check trivially.  The count is deliberately
    # SMALL -- every read in the driver funnels through the single accessor
    # AppleSdHostRead32 -- so this is a liveness check, not a volume check.
    if ulong_reads < 1:
        failures.append(
            "SdPortReadRegisterUlong has no call sites; "
            "the dword read path is gone"
        )

    for symbol, allowed in ALLOWED_SUBWORD_READ_SITES.items():
        found = counts.get(symbol, 0)
        if found > allowed:
            failures.append(
                f"{symbol} has {found} call sites, expected at most {allowed} "
                "(the width probe)"
            )
        if found < allowed:
            failures.append(
                f"{symbol} has {found} call sites, expected {allowed}; "
                "the width probe appears to have been removed"
            )

    if buffer_reads == 0:
        failures.append("SdPortReadRegisterBufferUlong is unused; PIO reads are gone")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1

    print(
        f"PASS: {ulong_reads} dword read sites, "
        f"{sum(counts.get(s, 0) for s in ALLOWED_SUBWORD_READ_SITES)} sub-word read "
        "sites (all in the width probe)"
    )
    return 0


IMPORT_RVA = 0

if __name__ == "__main__":
    raise SystemExit(main())
