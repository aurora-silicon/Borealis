#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Verify the signed ARM64 AppleMtpHid DriverStore package."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys


class PackageError(ValueError):
    pass


def default_llvm_readobj() -> str:
    """Find Homebrew LLVM without requiring a caller to modify PATH."""
    located = shutil.which("llvm-readobj")
    if located:
        return located
    for candidate in (
        Path("/opt/homebrew/opt/llvm/bin/llvm-readobj"),
        Path("/usr/local/opt/llvm/bin/llvm-readobj"),
    ):
        if candidate.is_file() and candidate.stat().st_mode & 0o111:
            return str(candidate)
    return "llvm-readobj"


def read_text(path: Path) -> str:
    return path.read_bytes().decode("utf-8-sig")


def verify(package: Path, readobj: str) -> dict[str, object]:
    paths = {
        "inf": package / "AppleMtpHid.inf",
        "sys": package / "AppleMtpHid.sys",
        "catalog": package / "AppleMtpHid.cat",
        "cdf": package / "AppleMtpHid.cdf",
    }
    missing = [name for name, path in paths.items() if not path.is_file()]
    if missing:
        raise PackageError("missing package members: " + ", ".join(missing))
    if list(package.glob("*.pfx")) or list(package.glob("*.pvk")):
        raise PackageError("package must never contain a signing private key")

    inf = read_text(paths["inf"])
    required_inf = (
        "CatalogFile = AppleMtpHid.cat",
        "ACPI\\NTAS0050",
        '"LowerFilters",0x00010000,"vhf"',
        '"DevicePolicy",0x00010001,3',
        "KmdfLibraryVersion = 1.33",
    )
    absent = [marker for marker in required_inf if marker not in inf]
    if absent:
        raise PackageError("INF lacks required MTP markers: " + ", ".join(absent))

    cdf = read_text(paths["cdf"])
    for marker in ("AppleMtpHid.cat", "AppleMtpHid.inf", "AppleMtpHid.sys", "SHA256"):
        if marker not in cdf:
            raise PackageError(f"CDF lacks required marker: {marker}")

    result = subprocess.run(
        [readobj, "--file-headers", "--coff-imports", str(paths["sys"])],
        check=False,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if result.returncode:
        raise PackageError(f"llvm-readobj failed: {result.stderr.strip()}")
    if "IMAGE_FILE_MACHINE_ARM64" not in result.stdout:
        raise PackageError("AppleMtpHid.sys is not ARM64")
    if "Name: WDFLDR.SYS" not in result.stdout:
        raise PackageError("AppleMtpHid.sys lacks its KMDF loader import")

    return {
        "schema_version": 1,
        "driver": "AppleMtpHid",
        "hardware_id": "ACPI\\NTAS0050",
        "interrupt_device_policy": 3,
        "lower_filter": "vhf",
        "architecture": "ARM64",
        "members": {
            name: {"file": path.name, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
            for name, path in paths.items()
        },
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("--llvm-readobj", default=default_llvm_readobj())
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    try:
        result = verify(args.package.resolve(), args.llvm_readobj)
    except (OSError, UnicodeError, PackageError) as error:
        print(f"AppleMtpHid package: FAIL: {error}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        print("AppleMtpHid package: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
