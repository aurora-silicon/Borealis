#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Validate a locally extracted, machine-matched J414s BCM4388 package."""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys


REQUIRED_ROLES = {
    "wifi_firmware",
    "wifi_nvram",
    "wifi_clm",
    "wifi_txcap",
    "wifi_calibration_msf",
    "bluetooth_firmware",
    "bluetooth_ptb",
    "bluetooth_taurus_bf_calibration",
    "bluetooth_taurus_calibration",
}
OPTIONAL_ROLES = {"wifi_signature"}
EXPECTED_MACHINE = {
    "target": "J414s",
    "compatible": "apple,j414s",
    "board_type": "apple,tokara",
}
EXPECTED_PCI = {
    "wifi": "14e4:4434",
    "bluetooth": "14e4:5f72",
    "chip": "BCM4388",
}
SHA256 = re.compile(r"[0-9a-fA-F]{64}\Z")
TOKEN = re.compile(r"[A-Za-z0-9]+\Z")
REVISION = re.compile(r"[A-Za-z][0-9]\Z")
VERSION = re.compile(r"[0-9]+\.[0-9]+\Z")
WIFI_NVRAM_SOURCE = re.compile(
    r"P-tokara(?:-(?P<antenna>[A-Za-z0-9]+))?_M-"
    r"(?P<module>[A-Za-z0-9]+)_V-(?P<vendor>[A-Za-z0-9]+)__m-"
    r"(?P<version>[0-9]+\.[0-9]+)\.txt\Z"
)
BLUETOOTH_SOURCE = re.compile(
    r"BCM4388(?P<stepping>[A-Za-z][0-9])_.*_Tokara_.*"
    r"\.(?P<suffix>bin|ptb)\Z",
    re.IGNORECASE,
)
FIXED_SOURCE_NAMES = {
    "wifi_firmware": "tokara.trx",
    "wifi_clm": "tokara.clmb",
    "wifi_txcap": "tokara.txcb",
    "wifi_signature": "tokara.sig",
    "wifi_calibration_msf": "wifi-calibration-msf.bin",
    "bluetooth_taurus_bf_calibration":
        "bluetooth-taurus-calibration-bf.bin",
    "bluetooth_taurus_calibration": "bluetooth-taurus-calibration.bin",
}
BLUETOOTH_VENDOR_NAMES = {"u": "USI"}


def fail(message: str) -> None:
    raise ValueError(message)


def load_manifest(path: pathlib.Path) -> dict:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read manifest: {exc}")
    if not isinstance(data, dict):
        fail("manifest root must be an object")
    return data


def validate_identity(data: dict) -> dict[str, str]:
    if data.get("schema_version") != 2:
        fail("schema_version must be 2")
    for section_name, expected in (
        ("machine", EXPECTED_MACHINE),
        ("pci", EXPECTED_PCI),
    ):
        section = data.get(section_name)
        if not isinstance(section, dict):
            fail(f"{section_name} must be an object")
        for key, value in expected.items():
            if section.get(key) != value:
                fail(f"{section_name}.{key} must be {value!r}")
    otp = data.get("otp")
    if not isinstance(otp, dict) or not otp:
        fail("otp must contain values captured from the target")
    required_otp = {
        "wifi_chip_revision": REVISION,
        "wifi_module": TOKEN,
        "wifi_vendor": TOKEN,
        "wifi_version": VERSION,
        "antenna_sku": TOKEN,
        "bluetooth_stepping": REVISION,
        "bluetooth_vendor": TOKEN,
    }
    missing = sorted(required_otp.keys() - otp.keys())
    extra = sorted(otp.keys() - required_otp.keys())
    if missing:
        fail("missing otp fields: " + ", ".join(missing))
    if extra:
        fail("unknown otp fields: " + ", ".join(extra))
    for key, pattern in required_otp.items():
        value = otp.get(key)
        if not isinstance(value, str) or not value or "REPLACE" in value:
            fail(f"otp.{key} is not populated from the target")
        if not pattern.fullmatch(value):
            fail(f"otp.{key} has an invalid format: {value!r}")

    source = data.get("firmware_source")
    if not isinstance(source, dict):
        fail("firmware_source must be an object")
    expected_family = "C-4388__s-" + otp["wifi_chip_revision"].upper()
    if source.get("wifi_family") != expected_family:
        fail(f"firmware_source.wifi_family must be {expected_family!r}")
    return otp


def asahi_wifi_board_candidates(otp: dict[str, str]) -> list[str]:
    board = EXPECTED_MACHINE["board_type"]
    module = otp["wifi_module"]
    vendor = otp["wifi_vendor"]
    version = otp["wifi_version"]
    antenna = otp["antenna_sku"]
    return [
        f"{board}-{module}-{vendor}-{version}-{antenna}",
        f"{board}-{module}-{vendor}-{version}",
        f"{board}-{module}-{vendor}",
        f"{board}-{module}",
        f"{board}-{antenna}",
        board,
    ]


def validate_source_selection(otp: dict[str, str], by_role: dict[str, dict]) -> None:
    for role, expected in FIXED_SOURCE_NAMES.items():
        entry = by_role.get(role)
        if entry is not None and entry.get("source_name") != expected:
            fail(f"{role}.source_name must be {expected!r}")

    nvram_name = by_role["wifi_nvram"].get("source_name")
    if not isinstance(nvram_name, str):
        fail("wifi_nvram.source_name must be populated")
    match = WIFI_NVRAM_SOURCE.fullmatch(nvram_name)
    if match is None:
        fail("wifi_nvram.source_name is not a Tokara Apple NVRAM name")
    for field, otp_key in (
        ("module", "wifi_module"),
        ("vendor", "wifi_vendor"),
        ("version", "wifi_version"),
    ):
        if match.group(field) != otp[otp_key]:
            fail(
                f"wifi_nvram {field} {match.group(field)!r} does not match "
                f"otp.{otp_key} {otp[otp_key]!r}"
            )
    if match.group("antenna") not in (None, otp["antenna_sku"]):
        fail("wifi_nvram antenna suffix does not match otp.antenna_sku")

    expected_bt_vendor = BLUETOOTH_VENDOR_NAMES.get(otp["bluetooth_vendor"])
    if expected_bt_vendor is None:
        fail(
            "bluetooth OTP vendor has no proven macOS-filename mapping: "
            f"{otp['bluetooth_vendor']!r}"
        )
    for role, suffix in (
        ("bluetooth_firmware", "bin"),
        ("bluetooth_ptb", "ptb"),
    ):
        source_name = by_role[role].get("source_name")
        if not isinstance(source_name, str):
            fail(f"{role}.source_name must be populated")
        match = BLUETOOTH_SOURCE.fullmatch(source_name)
        if match is None:
            fail(f"{role}.source_name is not a board-matched Tokara name")
        if match.group("suffix").lower() != suffix:
            fail(f"{role}.source_name must end in .{suffix}")
        if match.group("stepping").lower() != otp["bluetooth_stepping"].lower():
            fail(f"{role} stepping does not match otp.bluetooth_stepping")
        if f"_{expected_bt_vendor}_" not in source_name.upper():
            fail(f"{role} vendor does not match otp.bluetooth_vendor")


def validate_files(data: dict, root: pathlib.Path) -> list[tuple[str, str, int]]:
    entries = data.get("files")
    if not isinstance(entries, list):
        fail("files must be an array")
    by_role: dict[str, dict] = {}
    for entry in entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("role"), str):
            fail("each file entry must contain a string role")
        role = entry["role"]
        if role in by_role:
            fail(f"duplicate role: {role}")
        by_role[role] = entry
    missing = sorted(REQUIRED_ROLES - by_role.keys())
    allowed_roles = REQUIRED_ROLES | OPTIONAL_ROLES
    extra = sorted(by_role.keys() - allowed_roles)
    if missing:
        fail("missing roles: " + ", ".join(missing))
    if extra:
        fail("unknown roles: " + ", ".join(extra))

    otp = validate_identity(data)
    validate_source_selection(otp, by_role)

    verified = []
    root = root.resolve()
    for role in sorted(by_role):
        entry = by_role[role]
        relative = entry.get("path")
        source_name = entry.get("source_name")
        expected_hash = entry.get("sha256")
        if not isinstance(relative, str) or not relative or "REPLACE" in relative:
            fail(f"{role}.path is not populated")
        if not isinstance(expected_hash, str) or not SHA256.fullmatch(expected_hash):
            fail(f"{role}.sha256 must be a 64-digit SHA-256 digest")
        if not isinstance(source_name, str) or not source_name or "REPLACE" in source_name:
            fail(f"{role}.source_name is not populated")
        candidate = (root / relative).resolve()
        try:
            candidate.relative_to(root)
        except ValueError:
            fail(f"{role}.path escapes the package directory")
        if not candidate.is_file():
            fail(f"{role} file does not exist: {candidate}")
        digest = hashlib.sha256(candidate.read_bytes()).hexdigest()
        if digest.lower() != expected_hash.lower():
            fail(f"{role} SHA-256 mismatch: expected {expected_hash}, got {digest}")
        verified.append((role, relative, candidate.stat().st_size))
    return verified


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("manifest", type=pathlib.Path)
    parser.add_argument(
        "--root",
        type=pathlib.Path,
        help="package root; defaults to the manifest directory",
    )
    args = parser.parse_args()
    try:
        data = load_manifest(args.manifest)
        root = args.root if args.root is not None else args.manifest.parent
        verified = validate_files(data, root)
    except ValueError as exc:
        print(f"wireless firmware package invalid: {exc}", file=sys.stderr)
        return 2
    for role, relative, size in verified:
        print(f"verified {role}: {relative} ({size} bytes)")
    print("Asahi Wi-Fi board fallback order:")
    for candidate in asahi_wifi_board_candidates(data["otp"]):
        print(f"  {candidate}")
    print("J414s BCM4388 firmware package verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
