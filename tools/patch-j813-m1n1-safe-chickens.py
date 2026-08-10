#!/usr/bin/env python3
"""Derive a conservative single-core J813 m1n1 UEFI bring-up artifact."""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
from pathlib import Path


KNOWN_GOOD_SHA256 = "9e9b378fb954ba18be8a50bb6e3bf2fbaffbdf013c3c310e433fa632a4b23176"
RET = bytes.fromhex("c0 03 5f d6")
MOV_W0_1 = bytes.fromhex("20 00 80 52")
PATCHES = (
    (
        "init_t6021_avalanche",
        0x15514,
        bytes.fromhex("08 f1 38 d5 49 80 a0 52 08 f5 54 92 08 01 56 b2"),
        RET,
    ),
    (
        "init_t6021_blizzard",
        0x15668,
        bytes.fromhex("28 f0 38 d5 08 01 60 b2 28 f0 18 d5 28 f9 38 d5"),
        RET,
    ),
    (
        "hv_vgicv3_init.t8142_smp_cpu_count",
        0x2CCD4,
        bytes.fromhex("7e 5e 00 94"),
        MOV_W0_1,
    ),
)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def derive(source: Path, output: Path) -> Path:
    source = source.resolve()
    output = output.resolve()
    source_macho = source / "m1n1.macho"
    source_manifest = source / "manifest.json"
    if not source_macho.is_file() or not source_manifest.is_file():
        raise ValueError("source must contain m1n1.macho and manifest.json")
    actual_sha = sha256(source_macho)
    if actual_sha != KNOWN_GOOD_SHA256:
        raise ValueError(
            f"source m1n1 SHA-256 {actual_sha} is not the pinned J813 image"
        )
    if output.exists():
        raise ValueError(f"refusing to overwrite existing output: {output}")

    image = bytearray(source_macho.read_bytes())
    patch_records = []
    for symbol, offset, expected, replacement in PATCHES:
        actual = bytes(image[offset : offset + len(expected)])
        if actual != expected:
            raise ValueError(
                f"{symbol} bytes at {offset:#x} do not match the pinned build"
            )
        image[offset : offset + len(replacement)] = replacement
        patch_records.append(
            {
                "symbol": symbol,
                "file_offset": offset,
                "original": expected[:4].hex(),
                "replacement": replacement.hex(),
            }
        )

    shutil.copytree(source, output)
    output_macho = output / "m1n1.macho"
    output_macho.write_bytes(image)
    manifest = json.loads((output / "manifest.json").read_text(encoding="utf-8"))
    manifest["files"]["m1n1.macho"] = {
        "sha256": sha256(output_macho),
        "size": output_macho.stat().st_size,
    }
    manifest.setdefault("profile", {})["t8142_safe_chickens"] = True
    manifest["profile"]["t8142_single_redist_carrier"] = True
    manifest["derivation"] = {
        "purpose": (
            "skip M2 Max chicken routines mis-dispatched on T8142 and expose "
            "one startup-carrier GIC redistributor until offline ADT CPU "
            "enumeration is implemented"
        ),
        "source_m1n1_sha256": KNOWN_GOOD_SHA256,
        "patches": patch_records,
    }
    (output / "manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return output_macho


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        output = derive(args.source, args.output)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as error:
        parser.error(str(error))
    print(f"Derived J813 m1n1: {output}")
    print(f"SHA-256: {sha256(output)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
