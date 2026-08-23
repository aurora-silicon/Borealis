#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Stage the complete J414s (tokara) BCM4388 firmware superset offline.

The previous pipeline was blocked at build time: the pinned schema-2 package
validated by tools/validate-apple-bcm-wireless-firmware.py requires the seven
OTP-derived selectors (Wi-Fi chip revision/module/vendor/version, antenna SKU,
Bluetooth stepping/vendor), and no OTP has been captured from the target.

This tool removes the build-time OTP requirement without weakening the pinned
package contract:

  stage    Copy every Tokara-board BCM4388 artifact from a macOS firmware
           store (default /usr/share/firmware) into a gitignored superset
           directory with a hash manifest.  The superset is complete for every
           OTP outcome the store can satisfy, so it can be staged today and
           carried to the hardware session unchanged.

  resolve  Given the superset plus the OTP selectors (read from the target at
           the m1n1 proxy prompt by the m1n1 OTP capture path, or by
           the Windows drivers at runtime) and the ADT calibration capture,
           emit exactly the pinned schema-2 package that
           tools/validate-apple-bcm-wireless-firmware.py accepts.

Selection therefore happens at runtime, from the device's own OTP, never from
a guessed build-time constant.  Apple firmware bytes stay under build/ (which
is gitignored); only hashes and source names are ever printed.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import shutil
import sys


TARGET = "J414s"
COMPATIBLE = "apple,j414s"
BOARD_TYPE = "apple,tokara"
BOARD_STORE_NAME = "tokara"
BOARD_BLUETOOTH_NAME = "Tokara"
PCI = {"wifi": "14e4:4434", "bluetooth": "14e4:5f72", "chip": "BCM4388"}
SUPERSET_SCHEMA_VERSION = 1
PINNED_SCHEMA_VERSION = 2
CAPTURE_SCHEMA_VERSION = 1
LIVE_MACHINE = {
    "target": "J414s",
    "chip_id": "0x6020",
    "board_id": 4,
    "model": "Mac14,9",
    "compatible": ["J414sAP", "Mac14,9", "AppleARM"],
    "board_type": "apple,tokara",
}

# Wi-Fi family directories are named C-4388__s-<chip revision>.  The chip
# revision is OTP/silicon identity, read at runtime; every family present in
# the store is staged.
WIFI_FAMILY_DIR = re.compile(r"C-4388__s-(?P<revision>[A-Z][0-9])\Z")

# Board core files: tokara[-<antenna>].<kind>.  The pinned package uses the
# base (antenna-less) trx/clmb/txcb/sig set; antenna variants are staged too
# so a later decision to prefer them requires no new store access.
WIFI_CORE = re.compile(
    r"tokara(?:-(?P<antenna>[A-Za-z0-9]+))?\."
    r"(?P<kind>trx|clmb|txcb|sig|man|pcfb)\Z"
)

# Apple NVRAM: P-tokara[-<antenna>]_M-<module>_V-<vendor>__m-<version>.txt
WIFI_NVRAM = re.compile(
    r"P-tokara(?:-(?P<antenna>[A-Za-z0-9]+))?_M-(?P<module>[A-Za-z0-9]+)"
    r"_V-(?P<vendor>[A-Za-z0-9]+)__m-(?P<version>[0-9]+\.[0-9]+)\.txt\Z"
)

# Bluetooth: BCM4388<stepping>_..._Tokara_..._<vendor>_....{bin,ptb}
BLUETOOTH_FILE = re.compile(
    r"BCM4388(?P<stepping>[A-Z][0-9])_.*_Tokara_.*\."
    r"(?P<kind>bin|ptb|msf)\Z"
)
# The vendor token appears as its own underscore-delimited component.  The
# token -> OTP-selector map mirrors the Asahi installer's proven VENDORMAP
# (asahi_firmware/bluetooth.py lines 20-24: USI -> "u", MUR -> "m"); unknown
# tokens (for example AMKOR, GEN) are recorded with a None selector so
# resolution fails closed instead of guessing.
BLUETOOTH_VENDOR_TOKENS = {"USI": "u", "MUR": "m"}
BLUETOOTH_UNPROVEN_VENDOR_TOKENS = {"AMKOR", "GEN"}
# OTP selector -> macOS filename token, mirroring
# tools/validate-apple-bcm-wireless-firmware.py BLUETOOTH_VENDOR_NAMES.
BLUETOOTH_OTP_VENDOR_NAMES = {"u": "USI"}

PINNED_WIFI_CORE_ROLES = {
    "trx": "wifi_firmware",
    "clmb": "wifi_clm",
    "txcb": "wifi_txcap",
    "sig": "wifi_signature",
}

# Calibration blobs come from the target's ADT capture
# (the m1n1 ADT capture path), never from the firmware store.
CAPTURE_ROLES = {
    "wifi_calibration_msf": "wifi-calibration-msf.bin",
    "bluetooth_taurus_bf_calibration": "bluetooth-taurus-calibration-bf.bin",
    "bluetooth_taurus_calibration": "bluetooth-taurus-calibration.bin",
}


class StageError(ValueError):
    pass


def fail(message: str) -> None:
    raise StageError(message)


def _sha256(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _entry(path: pathlib.Path, relative: str, **extra: object) -> dict:
    stat = path.stat()
    entry = {
        "path": relative,
        "source_name": path.name,
        "size": stat.st_size,
        "sha256": _sha256(path),
    }
    entry.update(extra)
    return entry


def parse_bluetooth_vendor(name: str) -> str | None:
    """Return the OTP vendor selector for a Bluetooth firmware filename."""
    components = name.rsplit(".", 1)[0].split("_")
    proven = sorted(
        {
            BLUETOOTH_VENDOR_TOKENS[component]
            for component in components
            if component in BLUETOOTH_VENDOR_TOKENS
        }
    )
    unproven = {
        component
        for component in components
        if component in BLUETOOTH_UNPROVEN_VENDOR_TOKENS
    }
    if len(proven) != 1 or unproven:
        return None
    return proven[0]


def scan_store(store_root: pathlib.Path) -> dict:
    """Collect every Tokara BCM4388 artifact in a macOS firmware store."""
    wifi_root = store_root / "wifi"
    bluetooth_root = store_root / "bluetooth"
    if not wifi_root.is_dir() or not bluetooth_root.is_dir():
        fail(f"{store_root} is not a macOS firmware store (wifi/ bluetooth/)")

    families: dict[str, dict] = {}
    for family_dir in sorted(wifi_root.iterdir()):
        match = WIFI_FAMILY_DIR.fullmatch(family_dir.name)
        if match is None or not family_dir.is_dir():
            continue
        core: list[dict] = []
        nvram: list[dict] = []
        for path in sorted(family_dir.iterdir()):
            if not path.is_file():
                continue
            core_match = WIFI_CORE.fullmatch(path.name)
            if core_match is not None:
                core.append(
                    _entry(
                        path,
                        f"wifi/{family_dir.name}/{path.name}",
                        kind=core_match.group("kind"),
                        antenna=core_match.group("antenna"),
                    )
                )
                continue
            nvram_match = WIFI_NVRAM.fullmatch(path.name)
            if nvram_match is not None:
                nvram.append(
                    _entry(
                        path,
                        f"wifi/{family_dir.name}/{path.name}",
                        antenna=nvram_match.group("antenna"),
                        module=nvram_match.group("module"),
                        vendor=nvram_match.group("vendor"),
                        version=nvram_match.group("version"),
                    )
                )
        if core or nvram:
            families[family_dir.name] = {"core": core, "nvram": nvram}
    if not families:
        fail(f"no C-4388__s-* Tokara families under {wifi_root}")

    bluetooth: list[dict] = []
    for path in sorted(bluetooth_root.iterdir()):
        if not path.is_file():
            continue
        match = BLUETOOTH_FILE.fullmatch(path.name)
        if match is None:
            continue
        bluetooth.append(
            _entry(
                path,
                f"bluetooth/{path.name}",
                stepping=match.group("stepping"),
                kind=match.group("kind"),
                vendor=parse_bluetooth_vendor(path.name),
            )
        )
    if not bluetooth:
        fail(f"no BCM4388 Tokara Bluetooth firmware under {bluetooth_root}")

    platform_config = wifi_root / "tokara-PlatformConfig.plist"
    config_entry = (
        _entry(platform_config, "wifi/tokara-PlatformConfig.plist")
        if platform_config.is_file()
        else None
    )
    return {
        "families": families,
        "bluetooth": bluetooth,
        "platform_config": config_entry,
    }


def audit_superset(scan: dict) -> list[str]:
    """Return the fail-closed gap list: OTP outcomes the superset cannot serve.

    A gap does not invalidate the superset; it means that if the target's OTP
    reports that selector combination, resolution will fail closed and the
    store (or another macOS build) must supply the missing artifact.
    """
    gaps: list[str] = []
    for family_name, family in sorted(scan["families"].items()):
        base = {
            item["kind"]
            for item in family["core"]
            if item["antenna"] is None
        }
        for kind in ("trx", "clmb", "txcb", "sig"):
            if kind not in base:
                gaps.append(f"{family_name}: missing base tokara.{kind}")
        if not family["nvram"]:
            gaps.append(f"{family_name}: no Apple NVRAM files")
    steppings = {item["stepping"] for item in scan["bluetooth"]}
    for stepping in sorted(steppings):
        for kind in ("bin", "ptb"):
            vendors = {
                item["vendor"]
                for item in scan["bluetooth"]
                if item["stepping"] == stepping
                and item["kind"] == kind
                and item["vendor"] is not None
            }
            if not vendors:
                gaps.append(
                    f"bluetooth {stepping}: no Tokara .{kind} in the store"
                )
    return gaps


def _superset_files(scan: dict) -> list[dict]:
    files: list[dict] = []
    for family in scan["families"].values():
        files.extend(family["core"])
        files.extend(family["nvram"])
    files.extend(scan["bluetooth"])
    if scan["platform_config"] is not None:
        files.append(scan["platform_config"])
    return files


def stage_superset(store_root: pathlib.Path, output: pathlib.Path) -> dict:
    """Copy the Tokara superset out of the store and write its manifest."""
    if output.exists():
        fail(f"refusing to overwrite existing superset: {output}")
    scan = scan_store(store_root)
    gaps = audit_superset(scan)
    output.mkdir(parents=True)
    for item in _superset_files(scan):
        source = store_root / item["path"]
        destination = output / item["path"]
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
        if _sha256(destination) != item["sha256"]:
            fail(f"copy verification failed for {item['path']}")
    manifest = {
        "superset_schema_version": SUPERSET_SCHEMA_VERSION,
        "machine": {
            "target": TARGET,
            "compatible": COMPATIBLE,
            "board_type": BOARD_TYPE,
        },
        "pci": dict(PCI),
        "source_store": str(store_root),
        "wifi": {
            "families": scan["families"],
        },
        "bluetooth": scan["bluetooth"],
        "platform_config": scan["platform_config"],
        "runtime_selection_inputs": {
            "wifi_chip_revision": "silicon revision (OTP/ChipCommon ID)",
            "wifi_module": "Wi-Fi OTP CIS selector M",
            "wifi_vendor": "Wi-Fi OTP CIS selector V",
            "wifi_version": "Wi-Fi OTP CIS selector m",
            "antenna_sku": "ADT /arm-io/wlan wifi-antenna-sku-info[8:16]",
            "bluetooth_stepping": "Bluetooth OTP selector s=",
            "bluetooth_vendor": "Bluetooth OTP selector V=",
        },
        "known_gaps": gaps,
    }
    manifest_path = output / "superset.json"
    manifest_path.write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )
    return manifest


def load_superset(superset_root: pathlib.Path) -> dict:
    manifest_path = superset_root / "superset.json"
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read superset manifest: {exc}")
    if manifest.get("superset_schema_version") != SUPERSET_SCHEMA_VERSION:
        fail("superset manifest schema mismatch")
    return manifest


def load_otp(otp_path: pathlib.Path) -> dict[str, str]:
    """Load the OTP selector file produced by the OTP capture (or runtime)."""
    try:
        data = json.loads(otp_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read OTP selectors: {exc}")
    otp = data.get("otp") if isinstance(data, dict) else None
    if not isinstance(otp, dict):
        fail("OTP file must contain an 'otp' object")
    if data.get("schema_version") != CAPTURE_SCHEMA_VERSION:
        fail("OTP capture schema mismatch")
    if data.get("machine") != LIVE_MACHINE:
        fail("OTP capture is not from the exact measured J414s machine")
    required = (
        "wifi_chip_revision",
        "wifi_module",
        "wifi_vendor",
        "wifi_version",
        "antenna_sku",
        "bluetooth_stepping",
        "bluetooth_vendor",
    )
    missing = [key for key in required if not isinstance(otp.get(key), str)]
    if missing:
        fail("OTP selectors missing: " + ", ".join(missing))
    return {key: otp[key] for key in required}


def validate_capture(capture_root: pathlib.Path) -> dict:
    """Validate the exact-machine ADT manifest and every consumed blob."""
    manifest_path = capture_root / "capture.json"
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read ADT capture manifest: {exc}")
    if manifest.get("schema_version") != CAPTURE_SCHEMA_VERSION:
        fail("ADT capture schema mismatch")
    if manifest.get("machine") != LIVE_MACHINE:
        fail("ADT capture is not from the exact measured J414s machine")
    entries = manifest.get("files")
    if not isinstance(entries, list):
        fail("ADT capture manifest has no files list")
    by_role = {}
    for entry in entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("role"), str):
            fail("ADT capture manifest contains a malformed file entry")
        role = entry["role"]
        if role in by_role:
            fail(f"ADT capture manifest duplicates role {role}")
        by_role[role] = entry
    for role, filename in CAPTURE_ROLES.items():
        entry = by_role.get(role)
        if entry is None or entry.get("path") != filename:
            fail(f"ADT capture manifest does not pin {role} to {filename}")
        source = capture_root / filename
        if not source.is_file():
            fail(f"ADT capture is missing {filename}; run the ADT capture")
        if entry.get("size") != source.stat().st_size:
            fail(f"ADT capture size drifted since capture: {filename}")
        if entry.get("sha256") != _sha256(source):
            fail(f"ADT capture hash drifted since capture: {filename}")
    return manifest


def select_pinned_files(manifest: dict, otp: dict[str, str]) -> dict[str, dict]:
    """Pick exactly the pinned-package files the OTP selectors demand."""
    family_name = "C-4388__s-" + otp["wifi_chip_revision"].upper()
    family = manifest["wifi"]["families"].get(family_name)
    if family is None:
        fail(
            f"superset has no Wi-Fi family {family_name}; staged families: "
            + ", ".join(sorted(manifest["wifi"]["families"]))
        )

    selected: dict[str, dict] = {}
    for item in family["core"]:
        role = PINNED_WIFI_CORE_ROLES.get(item["kind"])
        if role is not None and item["antenna"] is None:
            selected[role] = item
    for role in ("wifi_firmware", "wifi_clm", "wifi_txcap"):
        if role not in selected:
            fail(f"{family_name} is missing the base file for {role}")

    def nvram_key(item: dict) -> tuple:
        return (item["antenna"] is None, item["source_name"])

    candidates = [
        item
        for item in family["nvram"]
        if item["module"] == otp["wifi_module"]
        and item["vendor"] == otp["wifi_vendor"]
        and item["version"] == otp["wifi_version"]
        and item["antenna"] in (None, otp["antenna_sku"])
    ]
    if not candidates:
        fail(
            f"{family_name} has no NVRAM for M-{otp['wifi_module']} "
            f"V-{otp['wifi_vendor']} m-{otp['wifi_version']} "
            f"antenna {otp['antenna_sku']}"
        )
    # Prefer the antenna-matched NVRAM; the antenna-less board file is the
    # documented fallback, exactly like the Asahi candidate order.
    selected["wifi_nvram"] = sorted(candidates, key=nvram_key)[0]

    vendor_token = BLUETOOTH_OTP_VENDOR_NAMES.get(otp["bluetooth_vendor"])
    if vendor_token is None:
        fail(
            "bluetooth OTP vendor has no proven macOS-filename mapping: "
            f"{otp['bluetooth_vendor']!r}"
        )
    for role, kind in (("bluetooth_firmware", "bin"), ("bluetooth_ptb", "ptb")):
        matches = [
            item
            for item in manifest["bluetooth"]
            if item["kind"] == kind
            and item["stepping"].lower() == otp["bluetooth_stepping"].lower()
            and item["vendor"] == otp["bluetooth_vendor"]
        ]
        if len(matches) != 1:
            fail(
                f"superset holds {len(matches)} Tokara .{kind} candidates for "
                f"stepping {otp['bluetooth_stepping']} vendor "
                f"{vendor_token}; exactly one is required"
            )
        selected[role] = matches[0]
    return selected


def resolve_package(
    superset_root: pathlib.Path,
    otp_path: pathlib.Path,
    capture_root: pathlib.Path,
    output: pathlib.Path,
) -> pathlib.Path:
    """Emit the pinned schema-2 package for one machine's OTP selectors."""
    if output.exists():
        fail(f"refusing to overwrite existing package: {output}")
    manifest = load_superset(superset_root)
    otp = load_otp(otp_path)
    capture_manifest = validate_capture(capture_root)
    selected = select_pinned_files(manifest, otp)

    files = []
    output.mkdir(parents=True)
    for role, item in sorted(selected.items()):
        source = superset_root / item["path"]
        if not source.is_file():
            fail(f"superset file missing on disk: {item['path']}")
        if _sha256(source) != item["sha256"]:
            fail(f"superset file drifted since staging: {item['path']}")
        destination = output / pathlib.Path(item["path"]).name
        shutil.copyfile(source, destination)
        files.append(
            {
                "role": role,
                "path": destination.name,
                "source_name": item["source_name"],
                "sha256": item["sha256"],
            }
        )
    for role, filename in sorted(CAPTURE_ROLES.items()):
        source = capture_root / filename
        if not source.is_file():
            fail(f"ADT capture is missing {filename}; run the ADT capture")
        destination = output / filename
        shutil.copyfile(source, destination)
        files.append(
            {
                "role": role,
                "path": filename,
                "source_name": filename,
                "sha256": _sha256(destination),
            }
        )

    package_manifest = {
        "schema_version": PINNED_SCHEMA_VERSION,
        "machine": {
            "target": TARGET,
            "compatible": COMPATIBLE,
            "board_type": BOARD_TYPE,
        },
        "pci": dict(PCI),
        "otp": dict(otp),
        "firmware_source": {
            "wifi_family": "C-4388__s-" + otp["wifi_chip_revision"].upper(),
            "superset_store": manifest["source_store"],
        },
        "capture_provenance": {
            "machine": dict(LIVE_MACHINE),
            "otp_manifest_sha256": _sha256(otp_path),
            "adt_manifest_sha256": _sha256(capture_root / "capture.json"),
            "adt_captured_at": capture_manifest.get("captured_at"),
        },
        "files": files,
    }
    manifest_path = output / "manifest.json"
    manifest_path.write_text(
        json.dumps(package_manifest, indent=2) + "\n", encoding="utf-8"
    )
    return manifest_path


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)

    stage = commands.add_parser(
        "stage", help="stage the Tokara superset from a macOS firmware store"
    )
    stage.add_argument(
        "--store-root",
        type=pathlib.Path,
        default=pathlib.Path("/usr/share/firmware"),
    )
    stage.add_argument("--output", type=pathlib.Path, required=True)

    resolve = commands.add_parser(
        "resolve",
        help="emit the pinned schema-2 package for captured OTP selectors",
    )
    resolve.add_argument("--superset", type=pathlib.Path, required=True)
    resolve.add_argument("--otp", type=pathlib.Path, required=True)
    resolve.add_argument("--capture", type=pathlib.Path, required=True)
    resolve.add_argument("--output", type=pathlib.Path, required=True)

    args = parser.parse_args(argv)
    try:
        if args.command == "stage":
            manifest = stage_superset(args.store_root, args.output)
            file_count = sum(
                len(family["core"]) + len(family["nvram"])
                for family in manifest["wifi"]["families"].values()
            ) + len(manifest["bluetooth"])
            print(
                f"J414s wireless superset staged: families="
                f"{sorted(manifest['wifi']['families'])} files={file_count} "
                f"gaps={len(manifest['known_gaps'])}"
            )
            for gap in manifest["known_gaps"]:
                print(f"  known gap: {gap}")
        else:
            manifest_path = resolve_package(
                args.superset, args.otp, args.capture, args.output
            )
            print(f"J414s pinned wireless package resolved: {manifest_path}")
            print(
                "validate with: tools/validate-apple-bcm-wireless-firmware.py "
                f"{manifest_path}"
            )
    except StageError as exc:
        print(f"wireless firmware staging failed: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
