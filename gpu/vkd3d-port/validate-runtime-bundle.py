#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Validate a sealed J414s Vulkan/vkd3d runtime bundle without executing PE files."""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import sys


MACHINES = {"arm64": 0xAA64, "x64": 0x8664}
DXIL_HASHES = {
    "01_cs_buffer_add.dxil": "6d261cdab5ee44ad1b1c2f7aac9dce88b97d2eb9e11d78f2881eb2ca5c8384e4",
    "02_cs_groupshared.dxil": "86ba10adaf99227dd2d654c4352245869effc04d01b4e2529beb5f57779e5128",
    "03_cs_wave.dxil": "7d020c4d3c5f9435e4875ed826139b7d846efb7f657985ddb35e05ac2485c149",
    "04_cs_atomics.dxil": "4b4d7ae03309c9753fa50e0a3d9a062ed81c518b37f862cb121fbfd396b892e7",
    "05_vs_passthrough.dxil": "1e5878e4705759fadf6a10821ac1b4af364b78cc6173faa9625077ed5ad50840",
    "06_ps_solid.dxil": "ddebbfe4503e230e84cb5aaae44ff025058d40a646621a290dd1ebcb74b55a5a",
    "07_ps_texture.dxil": "9c4dbc5cf7d4556da4e8f83344acb83864a8db198bfa0821ff096b526f67c706",
    "08_cs_alu_mix.dxil": "8f19c72e1f2ae142f5de790051b828ec309c4521eb36405929184501bf548268",
}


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


def validate_pe(path: pathlib.Path, expected_machine: int) -> None:
    data = path.read_bytes()
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError(f"not a PE file: {path}")
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_offset + 6 > len(data) or data[pe_offset : pe_offset + 4] != b"PE\0\0":
        raise ValueError(f"invalid PE header: {path}")
    machine = struct.unpack_from("<H", data, pe_offset + 4)[0]
    if machine != expected_machine:
        raise ValueError(f"wrong PE machine for {path}: 0x{machine:04x}")


def validate_dxbc(path: pathlib.Path, expected_hash: str) -> None:
    data = path.read_bytes()
    if digest(path) != expected_hash:
        raise ValueError(f"unapproved DXIL bytes: {path.name}")
    if len(data) < 32 or data[:4] != b"DXBC" or data[4:20] == bytes(16):
        raise ValueError(f"invalid or unsigned DXBC container: {path.name}")
    total_size, chunk_count = struct.unpack_from("<II", data, 24)
    if total_size != len(data) or not 1 <= chunk_count <= 64:
        raise ValueError(f"invalid DXBC size/table: {path.name}")
    table_end = 32 + 4 * chunk_count
    if table_end > len(data):
        raise ValueError(f"truncated DXBC chunk table: {path.name}")
    for (offset,) in struct.iter_unpack("<I", data[32:table_end]):
        if offset < table_end or offset + 8 > len(data):
            raise ValueError(f"invalid DXBC chunk offset: {path.name}")
        chunk_size = struct.unpack_from("<I", data, offset + 4)[0]
        if offset + 8 + chunk_size > len(data):
            raise ValueError(f"truncated DXBC chunk: {path.name}")


def validate_icd_manifest(path: pathlib.Path) -> None:
    """Check the ICD manifest the Vulkan loader will actually read.

    The interesting failure this exists for was MEASURED on J414s on
    2026-08-05: a manifest saying "../bin/vulkan_asahi.dll" made every
    vkCreateInstance fail with LoadLibrary error 87 (ERROR_INVALID_PARAMETER).
    The cause is in the loader, not in Windows: Vulkan-Loader's
    combine_manifest_directory_and_library_path() only prepends the manifest's
    own directory when library_path contains the *platform* DIRECTORY_SYMBOL,
    which is '\\' on Windows.  A path written with '/' therefore looks like a
    bare filename to that function, is passed through untouched, and reaches
    LoadLibrary as a relative POSIX path.

    So: reject POSIX separators outright, and reject a bare filename (which
    would load whatever vulkan_asahi.dll happens to be on the system library
    search path, not this bundle's).
    """
    icd = json.loads(path.read_text(encoding="utf-8")).get("ICD", {})
    library_path = icd.get("library_path")
    if not isinstance(library_path, str) or not library_path:
        raise ValueError(f"missing ICD library_path: {library_path!r}")
    if "/" in library_path:
        raise ValueError(
            f"ICD library_path uses POSIX separators: {library_path!r}; the "
            "Vulkan loader will not join it with the manifest directory and "
            "LoadLibrary rejects it with ERROR_INVALID_PARAMETER (87)")
    if "\\" not in library_path:
        raise ValueError(
            f"ICD library_path is a bare filename: {library_path!r}; the "
            "loader would search the system library path, not this bundle")
    if library_path not in (
        "..\\bin\\vulkan_asahi.dll",
    ) and not library_path[1:3] == ":\\":
        raise ValueError(
            f"unexpected ICD library_path: {library_path!r}; expected this "
            "bundle's relative layout or an absolute Windows path")
    arch_field = icd.get("library_arch")
    if arch_field not in (None, "64"):
        raise ValueError(f"ICD library_arch is not 64-bit: {arch_field!r}")


def validate(root: pathlib.Path, arch: str) -> None:
    if not root.is_dir():
        raise ValueError(f"bundle directory does not exist: {root}")
    validate_checksum_manifest(root)

    suffix = arch
    required_pe = [
        "bin/vulkan_asahi.dll",
        "bin/vulkan-1.dll",
        "bin/dxgi.dll",
        "bin/d3d12.dll",
        "bin/d3d12core.dll",
        f"bin/icdprobe-{suffix}.exe",
        f"bin/vkprobe-{suffix}.exe",
        f"bin/d3dprobe-{suffix}.exe",
        f"bin/d3dcompute-{suffix}.exe",
        f"bin/d3dgolden-{suffix}.exe",
    ]
    for relative in required_pe:
        validate_pe(root / relative, MACHINES[arch])

    validate_icd_manifest(root / "icd/asahi_icd.json")

    for name, expected in DXIL_HASHES.items():
        validate_dxbc(root / "shaders" / name, expected)

    runner = (root / "run-headless-d3d12.cmd").read_text(encoding="utf-8")
    for marker in (
        "J414S_D3D12_SMOKE_PASS",
        "icdprobe-%ARCH%.exe",
        "vkprobe-%ARCH%.exe",
        "d3dprobe-%ARCH%.exe",
        "d3dcompute-%ARCH%.exe",
        "01_cs_buffer_add.dxil",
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
        print(f"runtime-bundle: FAIL: {exc}", file=sys.stderr)
        return 1
    print(f"runtime-bundle: PASS arch={args.arch} root={args.bundle.resolve()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
