#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Scan a D3D runtime DLL for evidence that it still negotiates a given DDI.

Milestone 0, step 0b (see umd/README.md §1.6.5).  The question this answers is
whether Microsoft's *ARM64* d3d11.dll still contains the code and data for the
D3D10 DDI negotiation path, or whether that path was compiled out for
Windows-on-ARM -- which no header can tell us, because headers describe the
contract rather than which paths shipped.

Two independent signals are looked for:

  1. The 64-bit ``*_DDI_SUPPORTED`` acceptance tokens.  A UMD returns these from
     pfnGetSupportedVersions and the runtime matches them against a table of
     versions it understands.  That table is constant data, so the tokens the
     runtime is willing to accept are literals in its .rdata.  Their encoding is
     fixed by the WDK:

         IFACE     = (major << 16) | minor
         SUPPORTED = ((u64)IFACE << 32) | ((u64)BUILD << 16)

  2. The ANSI entry-point names the runtime passes to GetProcAddress.  A UMD is
     loaded by LoadLibrary and resolved by name, so "OpenAdapter10" appearing as
     a distinct string from "OpenAdapter10_2" is direct evidence that the legacy
     D3D10 entry point is still resolved.

Neither signal alone is proof -- constant data can survive a dead code path, and
strings can be orphaned.  Both together, plus the live negotiation test in
umd/probe/aurora_ddiprobe.c, are what settle it.

Pure stdlib: this must run on the build host with no new dependencies.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

# (label, major, minor, build) -- every version token defined by
# WDK 26100.6584 um/d3d10umddi.h:7685-7788.
VERSIONS = [
    ("D3D10_0",         10,  1, 4),
    ("D3D10_0_x_vista", 10,  3, 0),
    ("D3D10_1_x_vista", 10,  4, 0),
    ("D3D10_0_x",       10,  6, 0),
    ("D3D10_1_x",       10,  7, 0),
    ("D3D10_0_7",       10,  9, 0),
    ("D3D10_1",         10,  2, 1),
    ("D3D10_1_7",       10, 10, 0),
    ("D3D11_0_vista",   11,  9, 0),
    ("D3D11_0",         11, 10, 2),
    ("D3D11_0_7",       11, 11, 2),
    ("D3D11_1",         11, 15, 0),
]

ENTRY_POINTS = [
    b"OpenAdapter10_2",
    b"OpenAdapter10",
    b"OpenAdapter_D3D11On12",
    b"OpenAdapter12",
    b"QueryDesiredMode",
]


def iface(major: int, minor: int) -> int:
    return (major << 16) | minor


def supported(major: int, minor: int, build: int) -> int:
    return (iface(major, minor) << 32) | (build << 16)


class PE:
    """Minimal PE section reader -- enough to attribute an offset to a section."""

    def __init__(self, data: bytes):
        self.data = data
        if data[:2] != b"MZ":
            raise ValueError("not a PE file (no MZ)")
        pe_off = struct.unpack_from("<I", data, 0x3C)[0]
        if data[pe_off:pe_off + 4] != b"PE\0\0":
            raise ValueError("not a PE file (no PE signature)")

        coff = pe_off + 4
        (self.machine, self.num_sections, _, _, _,
         opt_size, _) = struct.unpack_from("<HHIIIHH", data, coff)

        opt = coff + 20
        magic = struct.unpack_from("<H", data, opt)[0]
        self.pe32plus = magic == 0x20B
        self.image_base = struct.unpack_from(
            "<Q" if self.pe32plus else "<I", data, opt + 24
        )[0]

        self.sections = []
        sec = opt + opt_size
        for i in range(self.num_sections):
            off = sec + i * 40
            name = data[off:off + 8].rstrip(b"\0").decode("ascii", "replace")
            vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, off + 8)
            chars = struct.unpack_from("<I", data, off + 36)[0]
            self.sections.append(
                {"name": name, "vaddr": vaddr, "vsize": vsize,
                 "rawptr": rawptr, "rawsize": rawsize, "chars": chars}
            )

    @property
    def machine_name(self) -> str:
        return {0x8664: "x86-64", 0xAA64: "ARM64",
                0x1C0: "ARM", 0x14C: "x86"}.get(self.machine, hex(self.machine))

    def section_of(self, file_off: int):
        for s in self.sections:
            if s["rawptr"] <= file_off < s["rawptr"] + s["rawsize"]:
                return s
        return None

    def describe(self, file_off: int) -> str:
        s = self.section_of(file_off)
        if s is None:
            return "(outside any section)"
        rva = s["vaddr"] + (file_off - s["rawptr"])
        # IMAGE_SCN_MEM_EXECUTE = 0x20000000, MEM_WRITE = 0x80000000
        kind = "code" if s["chars"] & 0x20000000 else (
            "data(rw)" if s["chars"] & 0x80000000 else "data(ro)")
        return "%-8s %-8s rva=0x%08x" % (s["name"], kind, rva)


def find_all(haystack: bytes, needle: bytes):
    out = []
    start = 0
    while True:
        i = haystack.find(needle, start)
        if i < 0:
            return out
        out.append(i)
        start = i + 1


def scan(path: Path, verbose: bool) -> int:
    data = path.read_bytes()
    pe = PE(data)

    print("=" * 74)
    print("file      : %s" % path.name)
    print("size      : %d bytes" % len(data))
    print("machine   : %s%s" % (pe.machine_name,
                                "" if pe.machine == 0xAA64 else "   <-- NOT ARM64"))
    print("sections  : %s" % ", ".join(s["name"] for s in pe.sections))
    print("=" * 74)

    print("\n--- 64-bit *_DDI_SUPPORTED acceptance tokens ---\n")
    print("%-16s %-20s %s" % ("version", "token", "found at"))
    print("-" * 74)

    found10 = 0
    found11 = 0
    for label, major, minor, build in VERSIONS:
        tok = supported(major, minor, build)
        raw = struct.pack("<Q", tok)
        hits = find_all(data, raw)
        if hits:
            if major == 10:
                found10 += 1
            else:
                found11 += 1
        where = pe.describe(hits[0]) if hits else "-"
        extra = "  (+%d more)" % (len(hits) - 1) if len(hits) > 1 else ""
        print("%-16s 0x%016x %s%s" % (label, tok, where, extra))
        if verbose and len(hits) > 1:
            for h in hits[1:]:
                print("%-16s %-20s %s" % ("", "", pe.describe(h)))

    print("\n--- 32-bit interface-version constants ---\n")
    print("%-16s %-12s %s" % ("version", "iface", "occurrences"))
    print("-" * 74)
    for label, major, minor, _ in VERSIONS:
        val = iface(major, minor)
        hits = find_all(data, struct.pack("<I", val))
        print("%-16s 0x%08x   %d" % (label, val, len(hits)))

    print("\n--- UMD entry-point names (GetProcAddress, ANSI) ---\n")
    for name in ENTRY_POINTS:
        # Match the NUL-terminated string so "OpenAdapter10" does not count
        # occurrences of "OpenAdapter10_2".
        hits = find_all(data, name + b"\0")
        mark = "PRESENT" if hits else "absent"
        where = pe.describe(hits[0]) if hits else ""
        print("  %-24s %-8s %s" % (name.decode(), mark, where))

    print("\n--- verdict ---\n")
    print("  D3D10-family tokens present : %d of %d"
          % (found10, sum(1 for v in VERSIONS if v[1] == 10)))
    print("  D3D11-family tokens present : %d of %d"
          % (found11, sum(1 for v in VERSIONS if v[1] == 11)))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("binaries", nargs="+", type=Path)
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    for path in args.binaries:
        if not path.is_file():
            print("missing: %s" % path, file=sys.stderr)
            return 2
        scan(path, args.verbose)
        print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
