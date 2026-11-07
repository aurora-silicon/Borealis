#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Gate actual ARM64 output headers and retain a hash-bound artifact receipt.

Failure model and physical loader A/B: docs/windows-arm64-console-loader.md.
This checks image compatibility; it does not replace execution on Windows.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct


def inspect(path, kind):
    if not 64 <= path.stat().st_size <= 128 * 1024 * 1024:
        raise ValueError("PE file length outside supported bounds")
    data = path.read_bytes()
    receipt = {"artifact": path.name, "length": len(data),
               "sha256": hashlib.sha256(data).hexdigest(), "kind": kind}

    def require(condition, message):
        if not condition:
            raise ValueError(message)

    def u16(offset):
        return struct.unpack_from("<H", data, offset)[0]

    def u32(offset):
        return struct.unpack_from("<I", data, offset)[0]

    require(data[:2] == b"MZ", "missing DOS signature")
    pe = u32(60)
    require(64 <= pe <= len(data) - 24, "PE header outside file")
    require(data[pe:pe + 4] == b"PE\0\0", "missing PE signature")
    require(u16(pe + 4) == 0xAA64, "expected ARM64 machine")
    require(u16(pe + 22) & 2, "image is not executable")
    opt, opt_size, sections = pe + 24, u16(pe + 20), u16(pe + 6)
    require(opt_size >= 160 and opt + opt_size <= len(data), "incomplete optional header")
    require(u16(opt) == 0x20B, "expected PE32+ optional header")
    table = opt + opt_size
    require(1 <= sections <= 96 and table + sections * 40 <= len(data), "invalid section table")
    os_version = [u16(opt + 40), u16(opt + 42)]
    subsystem_version = [u16(opt + 48), u16(opt + 50)]
    subsystem = u16(opt + 68)
    receipt.update(os_version=os_version, subsystem_version=subsystem_version,
                   subsystem=subsystem, machine="ARM64", entry_rva=u32(opt + 16))
    require(os_version == [10, 0], "expected OS version 10.0")
    expected = (3, [6, 2]) if kind == "console" else (1, [10, 0])
    require((subsystem, subsystem_version) == expected,
            f"expected {kind} subsystem {expected[1]}, got {subsystem}/{subsystem_version}")
    executable_entry = False
    for n in range(sections):
        section = table + n * 40
        virtual_size, rva = u32(section + 8), u32(section + 12)
        raw_size, raw_offset = u32(section + 16), u32(section + 20)
        require(raw_size == 0 or raw_offset + raw_size <= len(data), "section data outside file")
        if u32(section + 36) & 0x20000000:
            executable_entry |= rva <= receipt["entry_rva"] < rva + max(virtual_size, raw_size)
    require(executable_entry, "entry point outside executable sections")
    # Zero base relocations are valid for the physically tested PIC helpers.
    require(u32(opt + 108) >= 6, "missing relocation directory slot")
    receipt["base_relocation_directory"] = {"rva": u32(opt + 152), "size": u32(opt + 156)}
    return receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kind", choices=("console", "native"), required=True)
    parser.add_argument("--receipt", type=Path, required=True)
    parser.add_argument("artifact", type=Path)
    args = parser.parse_args()
    receipt = {"schema": 1, "passed": False, "windows_execution": False,
               "gate_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest()}
    try:
        receipt.update(inspect(args.artifact, args.kind), passed=True)
    except (OSError, ValueError, struct.error) as error:
        receipt["error"] = str(error)
        if args.artifact.is_file():
            receipt["artifact_sha256"] = hashlib.sha256(args.artifact.read_bytes()).hexdigest()
    args.receipt.write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps(receipt))
    return 0 if receipt["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
