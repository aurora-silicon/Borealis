#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Validate a sealed J414s app-local D3D11 (DXVK) bundle without executing PE files.

Sibling of gpu/vkd3d-port/validate-runtime-bundle.py, with one extra check that
is specific to this bundle and is the reason it exists: DXVK's d3d11.dll
*statically imports* dxgi.dll and then queries DXVK-private interfaces
(IDXGIVkInteropFactory, IDXGIVkMonitorInfo) on the DXGI objects it is handed.
Shipping d3d11.dll without DXVK's own dxgi.dll next to it produces a bundle
that loads Microsoft's DXGI and fails at device creation, so the pairing is
asserted here by reading d3d11.dll's real import table rather than trusted.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import sys


MACHINES = {"arm64": 0xAA64, "x64": 0x8664}


def digest(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def validate_checksum_manifest(root: pathlib.Path) -> None:
    manifest = root / "SHA256SUMS.txt"
    entries: dict[str, str] = {}
    for line_number, line in enumerate(manifest.read_text(encoding="utf-8").splitlines(), 1):
        parts = line.split("  ", 1)
        if len(parts) != 2 or len(parts[0]) != 64:
            raise ValueError(f"invalid SHA256SUMS line {line_number}")
        expected, relative = parts
        candidate = pathlib.PurePosixPath(relative.removeprefix("./"))
        if candidate.is_absolute() or ".." in candidate.parts:
            raise ValueError(f"unsafe checksum path: {relative}")
        key = candidate.as_posix()
        if key in entries:
            raise ValueError(f"duplicate checksum path: {key}")
        entries[key] = expected

    actual = {
        path.relative_to(root).as_posix()
        for path in root.rglob("*")
        if path.is_file() and path != manifest
    }
    if set(entries) != actual:
        missing = sorted(actual - set(entries))
        stale = sorted(set(entries) - actual)
        raise ValueError(f"checksum coverage mismatch: missing={missing}, stale={stale}")
    for relative, expected in entries.items():
        got = digest(root / relative)
        if got != expected:
            raise ValueError(f"checksum mismatch: {relative}: {got} != {expected}")


def _pe_offset(data: bytes, path: pathlib.Path) -> int:
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError(f"not a PE file: {path}")
    offset = struct.unpack_from("<I", data, 0x3C)[0]
    if offset + 24 > len(data) or data[offset : offset + 4] != b"PE\0\0":
        raise ValueError(f"invalid PE header: {path}")
    return offset


def validate_pe(path: pathlib.Path, expected_machine: int) -> None:
    data = path.read_bytes()
    machine = struct.unpack_from("<H", data, _pe_offset(data, path) + 4)[0]
    if machine != expected_machine:
        raise ValueError(f"wrong PE machine for {path}: 0x{machine:04x}")


def pe_imported_dlls(path: pathlib.Path) -> set[str]:
    """Return the lowercased DLL names in a PE's import directory."""
    data = path.read_bytes()
    pe = _pe_offset(data, path)
    section_count = struct.unpack_from("<H", data, pe + 6)[0]
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    magic = struct.unpack_from("<H", data, optional)[0]
    if magic != 0x20B:
        raise ValueError(f"not a PE32+ image: {path}")
    # PE32+ optional header: there is no BaseOfData, so NumberOfRvaAndSizes
    # sits at +108, the IMAGE_DATA_DIRECTORY array starts at +112, and the
    # import directory is entry 1 (entry 0 is the export directory).
    directory_count = struct.unpack_from("<I", data, optional + 108)[0]
    if directory_count < 2:
        return set()
    import_rva, import_size = struct.unpack_from("<II", data, optional + 112 + 8)
    if import_rva == 0 or import_size == 0:
        return set()

    sections = []
    section_table = optional + optional_size
    for index in range(section_count):
        base = section_table + index * 40
        virtual_size, virtual_address, raw_size, raw_pointer = struct.unpack_from(
            "<IIII", data, base + 8)
        sections.append((virtual_address, max(virtual_size, raw_size), raw_pointer))

    def to_offset(rva: int) -> int:
        for virtual_address, size, raw_pointer in sections:
            if virtual_address <= rva < virtual_address + size:
                return raw_pointer + (rva - virtual_address)
        raise ValueError(f"unmapped RVA 0x{rva:x} in {path}")

    names: set[str] = set()
    cursor = to_offset(import_rva)
    while True:
        descriptor = data[cursor : cursor + 20]
        if len(descriptor) < 20 or descriptor == bytes(20):
            break
        name_rva = struct.unpack_from("<I", descriptor, 12)[0]
        if name_rva == 0:
            break
        start = to_offset(name_rva)
        end = data.index(b"\0", start)
        names.add(data[start:end].decode("ascii", "replace").lower())
        cursor += 20
    return names


def validate_icd_manifest(path: pathlib.Path) -> None:
    """See gpu/vkd3d-port/validate-runtime-bundle.py for the measured failure.

    Short version: the Vulkan loader only joins a relative library_path with
    the manifest's directory when it contains the platform DIRECTORY_SYMBOL,
    which is '\\' on Windows.  A '/' path reaches LoadLibrary verbatim and
    fails with ERROR_INVALID_PARAMETER (87).
    """
    icd = json.loads(path.read_text(encoding="utf-8")).get("ICD", {})
    library_path = icd.get("library_path")
    if not isinstance(library_path, str) or not library_path:
        raise ValueError(f"missing ICD library_path: {library_path!r}")
    if "/" in library_path:
        raise ValueError(
            f"ICD library_path uses POSIX separators: {library_path!r}; the "
            "loader hands it to LoadLibrary unmodified and it fails with 87")
    if "\\" not in library_path:
        raise ValueError(
            f"ICD library_path is a bare filename: {library_path!r}; the "
            "loader would search the system library path, not this bundle")


def validate(root: pathlib.Path, arch: str) -> None:
    if not root.is_dir():
        raise ValueError(f"bundle directory does not exist: {root}")
    validate_checksum_manifest(root)

    required_pe = [
        "bin/d3d11.dll",
        "bin/dxgi.dll",
        "bin/vulkan-1.dll",
        "bin/vulkan_asahi.dll",
        f"bin/d3d11probe-{arch}.exe",
        f"bin/icdprobe-{arch}.exe",
        f"bin/vkprobe-{arch}.exe",
    ]
    for relative in required_pe:
        validate_pe(root / relative, MACHINES[arch])

    # The pairing check.  d3d11.dll must import dxgi.dll, and that dxgi.dll
    # must be the one in this bundle -- app-local DLL resolution finds the
    # sibling first, so shipping only d3d11.dll silently binds Microsoft's.
    d3d11_imports = pe_imported_dlls(root / "bin/d3d11.dll")
    if "dxgi.dll" not in d3d11_imports:
        raise ValueError(
            "d3d11.dll does not import dxgi.dll; this is not the DXVK "
            f"d3d11 this bundle is built around (imports: {sorted(d3d11_imports)})")
    if not (root / "bin/dxgi.dll").is_file():
        raise ValueError("d3d11.dll imports dxgi.dll but the bundle has none")
    for name in ("libwinpthread", "libgcc", "libstdc++"):
        for dll in sorted(d3d11_imports | pe_imported_dlls(root / "bin/dxgi.dll")):
            if dll.startswith(name):
                raise ValueError(f"non-system MinGW runtime dependency: {dll}")

    validate_icd_manifest(root / "icd/asahi_icd.json")

    cmd_runner = (root / "run-headless-d3d11.cmd").read_text(encoding="utf-8")
    for marker in ("run-d3d11-smoke.ps1", "%errorlevel%"):
        if marker not in cmd_runner:
            raise ValueError(f"CMD runner is missing delegation contract: {marker}")

    runner = (root / "run-d3d11-smoke.ps1").read_text(encoding="utf-8")
    for marker in (
        "J414S_D3D11_SMOKE_PASS",
        "J414S_D3D11_SMOKE_FAIL",
        "VK_DRIVER_FILES",
        "WaitForExit($TimeoutSeconds * 1000)",
        "$process.Refresh()",
        "[int]$exitCode = $process.ExitCode",
        "icdprobe-{0}.exe",
        "vkprobe-{0}.exe",
        "d3d11probe-{0}.exe",
        "IDXGIVkInteropDevice",
        "VERIFIED Out\\[i\\] == 3i for all 64 elements",
        "VERIFIED all 8 sampled texels exact",
        "dxvk-log-missing",
        "vulkan_asahi\\.dll",
    ):
        if marker not in runner:
            raise ValueError(f"runner is missing required stage/marker: {marker}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("bundle", type=pathlib.Path)
    parser.add_argument("--arch", required=True, choices=sorted(MACHINES))
    args = parser.parse_args()
    try:
        validate(args.bundle.resolve(), args.arch)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"d3d11-bundle: FAIL: {exc}", file=sys.stderr)
        return 1
    print(f"d3d11-bundle: PASS arch={args.arch} root={args.bundle.resolve()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
