#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""List the DLLs a PE imports, one per line.

WinPE ships no CRT redistributables. A gate binary that pulls in an absent DLL
does not report an error we would recognise -- it simply does not run, which
looks exactly like "the startup action never fired". Checking the import table
on the host turns that failure mode into a build-time refusal.
"""
import struct
import sys


def main(path: str) -> int:
    data = open(path, "rb").read()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        print("not a PE", file=sys.stderr)
        return 2
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt_size = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    dirs = opt + (112 if magic == 0x20B else 96)
    imp_rva = struct.unpack_from("<I", data, dirs + 8)[0]

    sections = []
    for i in range(nsec):
        o = opt + opt_size + i * 40
        vsize, va, rsize, raw = struct.unpack_from("<IIII", data, o + 8)
        sections.append((va, max(vsize, rsize), raw))

    def to_off(rva: int):
        for va, size, raw in sections:
            if va <= rva < va + size:
                return raw + (rva - va)
        return None

    off = to_off(imp_rva)
    if off is None:
        return 0
    i = 0
    while True:
        entry = data[off + i * 20: off + i * 20 + 20]
        if len(entry) < 20 or entry == b"\0" * 20:
            break
        name_rva = struct.unpack_from("<I", entry, 12)[0]
        if name_rva == 0:
            break
        n = to_off(name_rva)
        print(data[n:data.index(b"\0", n)].decode())
        i += 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1]))
