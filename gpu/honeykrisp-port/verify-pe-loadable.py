#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""
Load-safety audit for a built PE image.

WHY THIS EXISTS. build-windows.sh already checks the things that make an ICD
*wrong* -- machine type, the exact three ICD exports, the import allowlist.
None of those catch an image that is structurally malformed, because every one
of them reads a directory the loader never gets far enough to use. On
2026-08-06 an ICD shipped that passed all of them and then failed
`LoadLibrary` with ERROR_NOACCESS (998), which is raised by ntdll while it is
mapping sections, applying base relocations, or running the DLL's init -- long
before any Vulkan symbol is resolved. The build reported success and the
failure only appeared on hardware.

So this checks the structures ntdll touches on the load path, in the order it
touches them, and fails the build instead of the guest:

  * every section's raw range lies inside the file (a truncated final section
    is the classic silent-copy failure) and its virtual range inside
    SizeOfImage;
  * every data directory the loader dereferences resolves into a section;
  * the entry point is inside an executable section;
  * the base relocation table is walkable: each block's header is sane, each
    block's page RVA and every relocated target resolve into a section, and
    every relocation type is one this architecture actually defines. A
    relocation pointing outside the image is precisely an ERROR_NOACCESS;
  * the TLS directory's raw data range and callback vector resolve into the
    image.

It is deliberately a *static* check. It cannot prove a DLL loads -- an
exception raised inside DllMain or a static-TLS allocation failure also
surface as 998 and are invisible here -- so a pass means "the image is not
malformed", not "the image will load". Both facts are worth having.

usage: verify-pe-loadable.py IMAGE [IMAGE...]
"""

import struct
import sys

# Relocation types that are legal in a PE base relocation block. ARM64 uses
# DIR64 (10) for pointer fixups and ABSOLUTE (0) as the block padding entry;
# the ARM64-specific branch/ADRP fixups appear in object files and in images
# built by some toolchains, so they are accepted rather than treated as
# corruption.
KNOWN_RELOC_TYPES = {
    0: "ABSOLUTE",
    1: "HIGH",
    2: "LOW",
    3: "HIGHLOW",
    4: "HIGHADJ",
    7: "ARM64_MOV32A/THUMB_MOV32",
    9: "ARM64_BRANCH26",
    10: "DIR64",
    11: "ARM64_PAGEBASE_REL21",
    12: "ARM64_REL21",
    13: "ARM64_PAGEOFFSET_12A",
}

DIRECTORY_NAMES = {
    0: "Export",
    1: "Import",
    2: "Resource",
    3: "Exception",
    5: "BaseReloc",
    9: "TLS",
    10: "LoadConfig",
    12: "IAT",
    13: "DelayImport",
}
# Directories that live in their own right at a file offset the loader does
# not resolve through the section table, or that are legitimately absent.
DIRECTORY_SKIP = {4, 6, 7, 8, 11, 14, 15}

IMAGE_SCN_MEM_EXECUTE = 0x20000000


def audit(path):
    data = open(path, "rb").read()
    errors = []

    def fail(msg):
        errors.append(msg)

    if len(data) < 0x40 or data[:2] != b"MZ":
        return [f"{path}: not a PE image (no MZ)"]
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if pe + 24 > len(data) or data[pe:pe + 4] != b"PE\0\0":
        return [f"{path}: not a PE image (no PE signature)"]

    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    optsz = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    if magic != 0x20B:
        return [f"{path}: not PE32+ (magic {magic:#x})"]

    entry = struct.unpack_from("<I", data, opt + 16)[0]
    size_of_image = struct.unpack_from("<I", data, opt + 56)[0]
    section_align = struct.unpack_from("<I", data, opt + 32)[0]
    ndirs = struct.unpack_from("<I", data, opt + 108)[0]
    dirs = [
        struct.unpack_from("<II", data, opt + 112 + i * 8) for i in range(ndirs)
    ]

    sec_off = opt + optsz
    sections = []
    for i in range(nsec):
        base = sec_off + i * 40
        if base + 40 > len(data):
            return [f"{path}: section header {i} past EOF"]
        name = data[base:base + 8].rstrip(b"\0").decode("latin1")
        vsz, va, rsz, praw = struct.unpack_from("<IIII", data, base + 8)
        chars = struct.unpack_from("<I", data, base + 36)[0]
        sections.append((name, va, vsz, praw, rsz, chars))

    for name, va, vsz, praw, rsz, _ch in sections:
        if rsz and praw + rsz > len(data):
            fail(f"{path}: section {name} raw {praw}+{rsz} runs past EOF {len(data)}"
                 " (truncated image)")
        if va + max(vsz, rsz) > size_of_image + section_align:
            fail(f"{path}: section {name} virtual range exceeds SizeOfImage")

    def resolve(rva):
        for name, va, vsz, _praw, rsz, _ch in sections:
            if va <= rva < va + max(vsz, rsz):
                return name
        return None

    def resolve_off(rva):
        for _name, va, vsz, praw, rsz, _ch in sections:
            if va <= rva < va + max(vsz, rsz):
                delta = rva - va
                return praw + delta if delta < rsz else None
        return None

    if resolve(entry) is None:
        fail(f"{path}: entry point {entry:#x} is not inside any section")
    else:
        for name, va, vsz, _praw, rsz, chars in sections:
            if va <= entry < va + max(vsz, rsz) and not (chars & IMAGE_SCN_MEM_EXECUTE):
                fail(f"{path}: entry point is in non-executable section {name}")

    for idx, (rva, size) in enumerate(dirs):
        if not rva or idx in DIRECTORY_SKIP:
            continue
        if resolve(rva) is None:
            label = DIRECTORY_NAMES.get(idx, f"directory {idx}")
            fail(f"{path}: {label} directory rva {rva:#x} does not resolve to a section")

    # Base relocations -- the structure most likely to produce ERROR_NOACCESS.
    blocks = entries = 0
    seen_types = {}
    if len(dirs) > 5 and dirs[5][0]:
        rva, size = dirs[5]
        off = resolve_off(rva)
        if off is None:
            fail(f"{path}: reloc directory rva {rva:#x} has no file backing")
        else:
            end = off + size
            if end > len(data):
                fail(f"{path}: reloc directory runs past EOF")
                end = len(data)
            p = off
            while p + 8 <= end:
                page, blksz = struct.unpack_from("<II", data, p)
                if blksz == 0:
                    fail(f"{path}: reloc block at {p:#x} has size 0 (loader would spin)")
                    break
                if blksz < 8 or p + blksz > end:
                    fail(f"{path}: reloc block at {p:#x} size {blksz} overruns the directory")
                    break
                if resolve(page) is None:
                    fail(f"{path}: reloc block page rva {page:#x} is not inside any section")
                for i in range((blksz - 8) // 2):
                    raw = struct.unpack_from("<H", data, p + 8 + i * 2)[0]
                    rtype, roff = raw >> 12, raw & 0xFFF
                    seen_types[rtype] = seen_types.get(rtype, 0) + 1
                    if rtype not in KNOWN_RELOC_TYPES:
                        fail(f"{path}: unknown relocation type {rtype} in block {page:#x}")
                    elif rtype != 0 and resolve(page + roff) is None:
                        fail(f"{path}: relocation target rva {page + roff:#x} is outside "
                             "every section")
                    entries += 1
                blocks += 1
                p += blksz

    # TLS: a static-TLS DLL is legal but its directory must be internally sound.
    tls_note = "absent"
    if len(dirs) > 9 and dirs[9][0]:
        off = resolve_off(dirs[9][0])
        if off is None or off + 40 > len(data):
            fail(f"{path}: TLS directory has no file backing")
        else:
            image_base = struct.unpack_from("<Q", data, opt + 24)[0]
            raw_start, raw_end, index_va, callbacks = struct.unpack_from("<QQQQ", data, off)
            for label, va in (("raw start", raw_start), ("raw end", raw_end),
                              ("index", index_va), ("callback vector", callbacks)):
                if va and resolve(va - image_base) is None:
                    fail(f"{path}: TLS {label} {va:#x} is outside the image")
            tls_note = f"static TLS {raw_end - raw_start} bytes"

    print(f"  {path}")
    print(f"    sections={nsec} SizeOfImage={size_of_image} file={len(data)}")
    print(f"    relocs: blocks={blocks} entries={entries} "
          f"types={{{', '.join(f'{KNOWN_RELOC_TYPES.get(t, t)}:{n}' for t, n in sorted(seen_types.items()))}}}")
    print(f"    tls: {tls_note}")
    print(f"    result: {'OK' if not errors else 'MALFORMED'}")
    return errors


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip())
        return 2
    print("PE load-safety audit")
    all_errors = []
    for path in argv[1:]:
        all_errors += audit(path)
    if all_errors:
        print("\nFAIL: image would be rejected by the Windows loader:")
        for e in all_errors:
            print(f"  {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
