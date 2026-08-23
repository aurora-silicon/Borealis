#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Emit the DEVICE-facing J414s BCM4388 firmware manifest and its staging tree.

WHY THIS EXISTS (measured, not assumed)
---------------------------------------
tools/stage-j414s-wireless-firmware.py `resolve` emits a schema-2 manifest whose
per-role "path" is a BARE FILENAME relative to the package directory, because
that is what tools/validate-apple-bcm-wireless-firmware.py checks offline: it
resolves each path under the package root and rejects anything that escapes it.

AppleBcmWifi.sys does something completely different with the same field.
AppleBcmWifiLoadManifest() hands each entry's "path" to
AppleBcmWifiOpenBlobPath(), which does nothing but RtlAnsiStringToUnicodeString
and then ZwCreateFile with OBJ_KERNEL_HANDLE. There is no base directory, no
DOS-to-NT translation, and -- confirmed by reading ParseManifestFilesArray in
AppleBcmWifiCore.c -- no format validation of "path" whatsoever. A bare
"tokara.trx" is therefore not openable by the driver at all.

So the offline-validatable package manifest and the manifest the driver loads
CANNOT be the same file. This tool derives the second from the first:

  * every blob is re-hashed from disk and checked against the package manifest,
    so a drifted or truncated file is caught here rather than at bring-up;
  * every "path" is rewritten to an NT-form object-manager path under the
    directory the package will occupy on the Windows volume;
  * the emitted manifest carries EXACTLY the keys AppleBcmWifiManifestParse
    consumes and nothing else -- provenance is preserved in a sidecar instead of
    being embedded, so the driver's bounded JSON-subset parser never has to walk
    a structure it was not written for;
  * the result is re-validated against a Python mirror of the C parser's rules
    before it is written, so "the driver will accept this" is checked here and
    not discovered on hardware.

The OTP identity in the package manifest is NOT invented by this tool and is not
editable through it: AppleBcmWifi.sys cross-checks otp_wifi_module/vendor/version
against the unit's own live OTP read and otp_wifi_chip_revision against the live
ChipCommon revision, and refuses a package captured from a different unit. This
tool only ever copies those fields through.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import shutil
import sys


# The driver's own contract, mirrored from drivers/AppleBcmWifi/AppleBcmWifiCore.c
# (AppleBcmWifiManifestParse) and AppleBcmWifiCore.h. Kept in this order so the
# emitted "files" array reads in role order.
ROLE_ORDER = (
    "wifi_firmware",
    "wifi_nvram",
    "wifi_clm",
    "wifi_txcap",
    "wifi_calibration_msf",
    "wifi_signature",
    "bluetooth_firmware",
    "bluetooth_ptb",
    "bluetooth_taurus_bf_calibration",
    "bluetooth_taurus_calibration",
)
OPTIONAL_ROLES = {"wifi_signature"}
REQUIRED_ROLES = set(ROLE_ORDER) - OPTIONAL_ROLES

# The five roles AppleBcmWifiLoadManifest() actually opens and hash-verifies at
# bring-up (kWifiRoles in AppleBcmWifi.c). A missing file for any of these is a
# hard stop on hardware, so it is a hard stop here.
WIFI_LOADED_ROLES = (
    "wifi_firmware",
    "wifi_nvram",
    "wifi_clm",
    "wifi_txcap",
    "wifi_calibration_msf",
)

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
OTP_KEYS = (
    "wifi_chip_revision",
    "wifi_module",
    "wifi_vendor",
    "wifi_version",
    "antenna_sku",
    "bluetooth_stepping",
    "bluetooth_vendor",
)
FIXED_SOURCE_NAMES = {
    "wifi_firmware": "tokara.trx",
    "wifi_clm": "tokara.clmb",
    "wifi_txcap": "tokara.txcb",
    "wifi_signature": "tokara.sig",
    "wifi_calibration_msf": "wifi-calibration-msf.bin",
    "bluetooth_taurus_bf_calibration": "bluetooth-taurus-calibration-bf.bin",
    "bluetooth_taurus_calibration": "bluetooth-taurus-calibration.bin",
}
BLUETOOTH_VENDOR_NAMES = {"u": "USI"}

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
    r"BCM4388(?P<stepping>[A-Za-z][0-9])_.*_Tokara_.*\.(?P<suffix>bin|ptb)\Z",
    re.IGNORECASE,
)

# APPLE_BCM_WIFI_MANIFEST_MAX_PATH / _MAX_NAME, AppleBcmWifiCore.h. The parser
# copies with memcpy after JsonParseString bounds the read, so an over-long path
# is a silent truncation risk on the device; refuse it here instead.
MAX_PATH = 260
MAX_NAME = 96
# APPLE_BCM_WIFI_MANIFEST_MAX_FILE_SIZE / _BLOB_MAX_FILE_SIZE, AppleBcmWifi.h.
MAX_MANIFEST_BYTES = 1 * 1024 * 1024
MAX_BLOB_BYTES = 16 * 1024 * 1024

DEFAULT_DEVICE_ROOT = r"\??\C:\NTASI\wireless"
# Must agree with [Device_FirmwarePolicy] in drivers/AppleBcmWifi/AppleBcmWifi.inx.
INF_MANIFEST_PATH = r"\??\C:\NTASI\wireless\manifest.json"


class ManifestError(ValueError):
    pass


def fail(message: str) -> None:
    raise ManifestError(message)


def _sha256(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load_package_manifest(package: pathlib.Path) -> dict:
    manifest_path = package / "manifest.json"
    try:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read package manifest {manifest_path}: {exc}")
    if not isinstance(data, dict):
        fail("package manifest root must be an object")
    if data.get("schema_version") != 2:
        fail("package manifest schema_version must be 2")
    return data


def collect_entries(package: pathlib.Path, data: dict) -> dict[str, dict]:
    entries = data.get("files")
    if not isinstance(entries, list):
        fail("package manifest 'files' must be an array")
    by_role: dict[str, dict] = {}
    for entry in entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("role"), str):
            fail("every package file entry needs a string role")
        role = entry["role"]
        if role in by_role:
            fail(f"package manifest duplicates role {role}")
        if role not in ROLE_ORDER:
            fail(f"package manifest has unknown role {role}")
        by_role[role] = entry
    missing = sorted(REQUIRED_ROLES - by_role.keys())
    if missing:
        fail("package manifest is missing roles: " + ", ".join(missing))

    for role, entry in sorted(by_role.items()):
        relative = entry.get("path")
        recorded = entry.get("sha256")
        if not isinstance(relative, str) or not relative or "REPLACE" in relative:
            fail(f"{role}.path is not populated")
        if not isinstance(recorded, str) or not SHA256.fullmatch(recorded):
            fail(f"{role}.sha256 must be a 64-digit SHA-256 digest")
        source = (package / relative).resolve()
        try:
            source.relative_to(package.resolve())
        except ValueError:
            fail(f"{role}.path escapes the package directory")
        if not source.is_file():
            fail(f"{role} file does not exist in the package: {source}")
        size = source.stat().st_size
        if size == 0:
            fail(f"{role} file is empty: {source}")
        if size > MAX_BLOB_BYTES:
            fail(
                f"{role} is {size} bytes, over the driver's "
                f"{MAX_BLOB_BYTES}-byte blob ceiling; AppleBcmWifiReadFile "
                "would return STATUS_FILE_TOO_LARGE"
            )
        digest = _sha256(source)
        if digest.lower() != recorded.lower():
            fail(
                f"{role} SHA-256 drifted since the package was resolved: "
                f"manifest {recorded}, disk {digest}"
            )
        entry["_source"] = source
        entry["_size"] = size
    for role in WIFI_LOADED_ROLES:
        if role not in by_role:
            fail(f"the driver loads {role} at bring-up but it is absent")
    return by_role


def nt_join(device_root: str, name: str) -> str:
    return device_root.rstrip("\\") + "\\" + name


def build_device_manifest(
    data: dict, by_role: dict[str, dict], device_root: str
) -> dict:
    otp = data.get("otp")
    if not isinstance(otp, dict):
        fail("package manifest has no otp object")
    missing = sorted(set(OTP_KEYS) - otp.keys())
    if missing:
        fail("package manifest otp is missing: " + ", ".join(missing))

    files = []
    for role in ROLE_ORDER:
        entry = by_role.get(role)
        if entry is None:
            continue
        name = entry["_source"].name
        device_path = nt_join(device_root, name)
        if len(device_path) >= MAX_PATH:
            fail(
                f"{role} device path is {len(device_path)} chars, at or over "
                f"the driver's {MAX_PATH}-byte path field"
            )
        source_name = entry.get("source_name")
        if not isinstance(source_name, str) or len(source_name) >= MAX_NAME:
            fail(f"{role}.source_name is missing or too long for the driver")
        files.append(
            {
                "role": role,
                "path": device_path,
                "source_name": source_name,
                "sha256": entry["sha256"].lower(),
            }
        )

    return {
        "schema_version": 2,
        "machine": dict(EXPECTED_MACHINE),
        "pci": dict(EXPECTED_PCI),
        "otp": {key: otp[key] for key in OTP_KEYS},
        "firmware_source": {
            "wifi_family": "C-4388__s-" + str(otp["wifi_chip_revision"]).upper()
        },
        "files": files,
    }


def validate_device_manifest(manifest: dict) -> None:
    """Mirror of AppleBcmWifiManifestParse, run before anything is written.

    Every rule below is transcribed from drivers/AppleBcmWifi/AppleBcmWifiCore.c;
    if this passes, the in-kernel parser accepts the same bytes.
    """
    if manifest.get("schema_version") != 2:
        fail("schema_version must be 2")
    for section, expected in (("machine", EXPECTED_MACHINE), ("pci", EXPECTED_PCI)):
        got = manifest.get(section)
        if not isinstance(got, dict) or got != expected:
            fail(f"{section} identity mismatch")

    otp = manifest["otp"]
    if set(otp.keys()) != set(OTP_KEYS):
        fail("otp must contain exactly the 7 required selector fields")
    patterns = {
        "wifi_chip_revision": REVISION,
        "wifi_module": TOKEN,
        "wifi_vendor": TOKEN,
        "wifi_version": VERSION,
        "antenna_sku": TOKEN,
        "bluetooth_stepping": REVISION,
        "bluetooth_vendor": TOKEN,
    }
    for key, pattern in patterns.items():
        value = otp[key]
        if not isinstance(value, str) or "REPLACE" in value:
            fail(f"otp.{key} is not populated from the target")
        if not pattern.fullmatch(value):
            fail(f"otp.{key} has an invalid format: {value!r}")

    expected_family = "C-4388__s-" + otp["wifi_chip_revision"].upper()
    if manifest["firmware_source"].get("wifi_family") != expected_family:
        fail(f"firmware_source.wifi_family must be {expected_family!r}")

    by_role = {entry["role"]: entry for entry in manifest["files"]}
    if len(by_role) != len(manifest["files"]):
        fail("duplicate role in the device manifest")
    missing = sorted(REQUIRED_ROLES - by_role.keys())
    if missing:
        fail("missing a required role: " + ", ".join(missing))

    for role, expected in FIXED_SOURCE_NAMES.items():
        entry = by_role.get(role)
        if entry is not None and entry["source_name"] != expected:
            fail(f"{role}.source_name must be {expected!r}")

    match = WIFI_NVRAM_SOURCE.fullmatch(by_role["wifi_nvram"]["source_name"])
    if match is None:
        fail("wifi_nvram.source_name is not a Tokara Apple NVRAM name")
    for field, otp_key in (
        ("module", "wifi_module"),
        ("vendor", "wifi_vendor"),
        ("version", "wifi_version"),
    ):
        if match.group(field) != otp[otp_key]:
            fail(f"wifi_nvram {field} does not match otp.{otp_key}")
    if match.group("antenna") not in (None, otp["antenna_sku"]):
        fail("wifi_nvram antenna suffix does not match otp.antenna_sku")

    vendor_token = BLUETOOTH_VENDOR_NAMES.get(otp["bluetooth_vendor"])
    if vendor_token is None:
        fail(
            "bluetooth OTP vendor has no proven macOS-filename mapping: "
            f"{otp['bluetooth_vendor']!r}"
        )
    for role, suffix in (("bluetooth_firmware", "bin"), ("bluetooth_ptb", "ptb")):
        source_name = by_role[role]["source_name"]
        match = BLUETOOTH_SOURCE.fullmatch(source_name)
        if match is None:
            fail(f"{role}.source_name is not a board-matched Tokara name")
        if match.group("suffix").lower() != suffix:
            fail(f"{role}.source_name must end in .{suffix}")
        if match.group("stepping").lower() != otp["bluetooth_stepping"].lower():
            fail(f"{role} stepping does not match otp.bluetooth_stepping")
        if f"_{vendor_token}_" not in source_name.upper():
            fail(f"{role} vendor does not match otp.bluetooth_vendor")

    for entry in manifest["files"]:
        if not SHA256.fullmatch(entry["sha256"]):
            fail(f"{entry['role']}.sha256 must be a 64-digit hex digest")
        path = entry["path"]
        # The driver calls ZwCreateFile with no base directory, so anything
        # that is not an absolute object-manager path cannot open.
        if not path.startswith("\\??\\") and not path.startswith("\\Device\\"):
            fail(
                f"{entry['role']}.path {path!r} is not an NT object-manager "
                "path; AppleBcmWifiOpenBlobPath does no DOS-to-NT translation"
            )
        if "/" in path:
            fail(f"{entry['role']}.path uses '/' where NT needs '\\'")
        if len(path) >= MAX_PATH:
            fail(f"{entry['role']}.path exceeds the driver's path field")


INSTALL_CMD_TEMPLATE = r"""@echo off
setlocal enabledelayedexpansion
rem SPDX-License-Identifier: MIT
rem
rem Stage the J414s BCM4388 firmware package where AppleBcmWifi.sys expects it,
rem and make sure the device key carries the ManifestPath the INF sets.
rem
rem WHY THE REGISTRY HALF EXISTS: an offline `dism /Add-Driver` does not run
rem class installers, and this project has already been burned by a Net-class
rem driver arriving without the pieces a class installer would have added (the
rem absent Ndi key). The INF's [Device_FirmwarePolicy] AddReg is processed by
rem PnP at device-install time rather than by the class installer, so it SHOULD
rem apply on its own -- but this script re-asserts it so a firmware bring-up is
rem never blocked on that assumption being right.
rem
rem Run from an elevated command prompt in full Windows (not WinPE).

set "TARGET=__WIN32_ROOT__"
set "SOURCE=%~dp0blobs"
set "MANIFESTPATH=__INF_MANIFEST_PATH__"

echo [ntasi] staging wireless firmware into "%TARGET%"
if not exist "%SOURCE%" (
    echo [ntasi] FATAL: payload directory not found: "%SOURCE%"
    exit /b 2
)
if not exist "%TARGET%" mkdir "%TARGET%" || exit /b 2
copy /y "%SOURCE%\*" "%TARGET%\" >nul || exit /b 2

for %%F in (__FILE_LIST__) do (
    if not exist "%TARGET%\%%F" (
        echo [ntasi] FATAL: %%F did not land in "%TARGET%"
        exit /b 3
    )
)
echo [ntasi] payload staged

rem Walk the PCI enum key for the BCM4388 Wi-Fi function and set ManifestPath on
rem every instance's Device Parameters key.
rem
rem Filtering is done by reg.exe's own /f /k and by find.exe. The regex-capable
rem string search that ships with full Windows is deliberately avoided: it is
rem absent from WinPE, where its silent failure has already turned four checks
rem in this project into constants and produced false diagnoses. find.exe is
rem present in both environments, so this script behaves the same in either.
set "FOUND=0"
for /f "delims=" %%K in ('reg query "HKLM\SYSTEM\CurrentControlSet\Enum\PCI" /f "VEN_14E4&DEV_4434" /k 2^>nul ^| find "VEN_14E4"') do (
    for /f "delims=" %%I in ('reg query "%%K" 2^>nul ^| find "\PCI\"') do (
        reg add "%%I\Device Parameters" /v ManifestPath /t REG_SZ /d "%MANIFESTPATH%" /f >nul 2>&1
        if not errorlevel 1 (
            set "FOUND=1"
            echo [ntasi] ManifestPath set on %%I
        )
    )
)
if "%FOUND%"=="0" (
    echo [ntasi] WARNING: no PCI\VEN_14E4^&DEV_4434 devnode found.
    echo [ntasi] The INF AddReg still applies at device install; re-run this
    echo [ntasi] script after the endpoint enumerates if Wi-Fi stays at 0xC0000182.
)

echo [ntasi] done. Reboot, then read the bring-up stage from:
echo [ntasi]   HKLM\SYSTEM\CurrentControlSet\Services\AppleBcmWifi ... AppleBcmWifiStartTelemetryV1
exit /b 0
"""


def win32_root(device_root: str) -> str:
    """Turn the NT path the driver uses into the Win32 path a .cmd can copy to."""
    if not device_root.startswith("\\??\\"):
        fail(
            f"device root {device_root!r} is not an NT \\??\\ path, so no Win32 "
            "equivalent can be derived for the staging script"
        )
    return device_root[len("\\??\\") :]


def emit(
    package: pathlib.Path,
    output: pathlib.Path,
    device_root: str,
    package_manifest: dict,
    by_role: dict[str, dict],
) -> pathlib.Path:
    device_manifest = build_device_manifest(package_manifest, by_role, device_root)
    validate_device_manifest(device_manifest)

    blobs = output / "blobs"
    blobs.mkdir(parents=True)
    names = []
    for role in ROLE_ORDER:
        entry = by_role.get(role)
        if entry is None:
            continue
        destination = blobs / entry["_source"].name
        shutil.copyfile(entry["_source"], destination)
        if _sha256(destination) != entry["sha256"].lower():
            fail(f"copy verification failed for {role}")
        names.append(destination.name)

    manifest_path = blobs / "manifest.json"
    serialized = json.dumps(device_manifest, indent=2) + "\n"
    if len(serialized.encode("utf-8")) > MAX_MANIFEST_BYTES:
        fail("device manifest exceeds the driver's 1 MiB manifest ceiling")
    manifest_path.write_text(serialized, encoding="utf-8")
    names.append("manifest.json")

    script = (
        INSTALL_CMD_TEMPLATE.replace("__WIN32_ROOT__", win32_root(device_root))
        .replace("__INF_MANIFEST_PATH__", nt_join(device_root, "manifest.json"))
        .replace("__FILE_LIST__", " ".join(f'"{name}"' for name in names))
    )
    script_path = output / "ntasi-wireless-firmware-install.cmd"
    script_path.write_text(script.replace("\n", "\r\n"), encoding="ascii")

    provenance = {
        "generator": "tools/make-j414s-wireless-device-manifest.py",
        "device_root": device_root,
        "inf_manifest_path_expected": INF_MANIFEST_PATH,
        "source_package": str(package.resolve()),
        "source_package_manifest_sha256": _sha256(package / "manifest.json"),
        "package_otp": package_manifest.get("otp"),
        "package_capture_provenance": package_manifest.get("capture_provenance"),
        "package_firmware_source": package_manifest.get("firmware_source"),
        "staged_files": [
            {
                "role": role,
                "name": by_role[role]["_source"].name,
                "size": by_role[role]["_size"],
                "sha256": by_role[role]["sha256"].lower(),
            }
            for role in ROLE_ORDER
            if role in by_role
        ],
    }
    (output / "provenance.json").write_text(
        json.dumps(provenance, indent=2) + "\n", encoding="utf-8"
    )
    return manifest_path


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--package",
        type=pathlib.Path,
        required=True,
        help="package directory emitted by stage-j414s-wireless-firmware.py resolve",
    )
    parser.add_argument(
        "--output",
        type=pathlib.Path,
        required=True,
        help="staging directory to create (must not already exist)",
    )
    parser.add_argument(
        "--device-root",
        default=DEFAULT_DEVICE_ROOT,
        help=f"NT path the package will occupy on the target (default {DEFAULT_DEVICE_ROOT})",
    )
    args = parser.parse_args(argv)

    try:
        if args.output.exists():
            fail(f"refusing to overwrite existing staging tree: {args.output}")
        if args.device_root != DEFAULT_DEVICE_ROOT:
            print(
                "NOTE: --device-root differs from the INF's ManifestPath "
                f"({INF_MANIFEST_PATH}); update [Device_FirmwarePolicy] in "
                "drivers/AppleBcmWifi/AppleBcmWifi.inx to match, or the driver "
                "will look in the wrong place.",
                file=sys.stderr,
            )
        package_manifest = load_package_manifest(args.package)
        by_role = collect_entries(args.package, package_manifest)
        manifest_path = emit(
            args.package, args.output, args.device_root, package_manifest, by_role
        )
    except ManifestError as exc:
        print(f"device manifest generation failed: {exc}", file=sys.stderr)
        return 2

    print(f"J414s wireless device manifest: {manifest_path}")
    print(f"  device root : {args.device_root}")
    print(f"  roles       : {len(by_role)}")
    print(f"  install     : {args.output / 'ntasi-wireless-firmware-install.cmd'}")
    print(
        "Copy the staging tree to the target and run the .cmd from an elevated "
        "prompt in full Windows."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
