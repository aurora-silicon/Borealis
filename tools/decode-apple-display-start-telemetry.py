#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleDisplay's `apple_display_start_telemetry_v1` REG_BINARY record.

The driver writes this fixed-width blob to `AppleDisplayStartTelemetryV1` under
`PLUGPLAY_REGKEY_DEVICE` -- i.e. the `Device Parameters` subkey of the PnP
hardware key:

    HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0070\\<instance>\\Device Parameters

It is the ONLY readback channel that survives a failed start and a reboot,
which matters because a failing display driver is exactly the case where
nothing interactive is available. The live `JDSP` snapshot carries more (the
DCP takeover and present-completion counters) but is reachable only through a
D3DKMT escape or a kernel debugger.

Every offset and width below is derived from the field order in
`drivers/AppleDisplay/AppleDisplayStartTelemetry.h`, and
`tests/test_apple_display_telemetry_decoder.py` re-derives that order from the
header at test time -- so a field added to the C struct without updating this
decoder fails the suite rather than silently shifting every field after it.

Input may be:
  * a `reg query ... /v AppleDisplayStartTelemetryV1` capture (file or stdin),
    including one captured over a serial console with other lines around it,
  * a bare hex string,
  * a raw binary file (--raw).
"""

from __future__ import annotations

import argparse
import binascii
import re
import struct
import sys
from pathlib import Path

SIGNATURE = 0x54534441  # 'ADST'
VERSION = 1
SIZE = 112

# (name, struct code). Order is the C struct's declaration order.
FIELDS = (
    ("signature", "I"),
    ("version", "I"),
    ("size", "I"),
    ("stage", "I"),
    ("source", "I"),
    ("flags", "I"),
    ("terminal_status", "i"),
    ("device_info_status", "i"),
    ("dcp_prepare_status", "i"),
    ("acquire_post_status", "i"),
    ("retained_discovery_status", "i"),
    ("framebuffer_map_status", "i"),
    ("initial_black_status", "i"),
    ("dart_adopt_status", "i"),
    ("physical_address", "Q"),
    ("retained_device_address", "Q"),
    ("retained_mapped_length", "Q"),
    ("width", "I"),
    ("height", "I"),
    ("pitch", "I"),
    ("color_format", "I"),
    ("target_id", "I"),
    ("acpi_id", "I"),
    ("reserved0", "I"),
    ("reserved1", "I"),
)

LAYOUT = "<" + "".join(code for _name, code in FIELDS)

STAGES = {
    0: "NONE (the driver never reached StartDevice)",
    1: "ENTERED",
    2: "DEVICE_INFO",
    3: "DCP_PREPARE",
    4: "POST_ACQUIRE",
    5: "RETAINED_DISCOVERY",
    6: "FRAMEBUFFER_MAP",
    7: "INITIAL_BLACK",
    8: "DART_ADOPT",
    9: "EDID",
    10: "TIMING",
    11: "COMPLETE",
}

SOURCES = {
    0: "NONE",
    1: "POST (DxgkCbAcquirePostDisplayOwnership granted the framebuffer)",
    2: "RETAINED_DART (no POST record; the unique shared low-IOVA run was used)",
}

FLAGS = (
    (0x1, "POST_OWNED"),
    (0x2, "FALLBACK_ACTIVE"),
    (0x4, "START_WROTE_PIXELS"),
)

# The NTSTATUS values this path actually produces, named rather than left hex.
STATUS_NAMES = {
    0x00000000: "STATUS_SUCCESS",
    0xC000000D: "STATUS_INVALID_PARAMETER",
    0xC0000001: "STATUS_UNSUCCESSFUL",
    0xC0000002: "STATUS_NOT_IMPLEMENTED",
    0xC0000010: "STATUS_INVALID_DEVICE_REQUEST",
    0xC000009A: "STATUS_INSUFFICIENT_RESOURCES",
    0xC0000225: "STATUS_NOT_FOUND",
    0xC0000184: "STATUS_INVALID_DEVICE_STATE",
    0xC0000388: "STATUS_DEVICE_CONFIGURATION_ERROR",
    0xC0000185: "STATUS_IO_DEVICE_ERROR",
    0xC00000B5: "STATUS_IO_TIMEOUT",
    0xC0000186: "STATUS_DEVICE_PROTOCOL_ERROR",
    0xC0000469: "STATUS_DEVICE_HARDWARE_ERROR",
}


def status_text(value: int) -> str:
    unsigned = value & 0xFFFFFFFF
    name = STATUS_NAMES.get(unsigned)
    if name is not None:
        return f"0x{unsigned:08X} {name}"
    if unsigned == 0:
        return "0x00000000 STATUS_SUCCESS"
    return f"0x{unsigned:08X}"


def extract_hex(text: str) -> bytes:
    """Pull the blob out of a reg query capture, or a bare hex string."""
    # `reg query` prints: <name>    REG_BINARY    414453540100...
    match = re.search(
        r"AppleDisplayStartTelemetryV1\s+REG_BINARY\s+([0-9A-Fa-f]+)", text
    )
    if match:
        return binascii.unhexlify(match.group(1))
    # PowerShell / other captures may wrap or space the bytes.
    cleaned = re.sub(r"(?i)AppleDisplayStartTelemetryV1|REG_BINARY", " ", text)
    cleaned = re.sub(r"0x", " ", cleaned)
    digits = re.sub(r"[^0-9A-Fa-f]", "", cleaned)
    if len(digits) < SIZE * 2:
        raise SystemExit(
            f"found {len(digits)//2} bytes of hex; need at least {SIZE}"
        )
    return binascii.unhexlify(digits[: SIZE * 2])


def decode(blob: bytes) -> dict[str, int]:
    if len(blob) < SIZE:
        raise SystemExit(f"record is {len(blob)} bytes; expected {SIZE}")
    values = struct.unpack_from(LAYOUT, blob, 0)
    return {name: value for (name, _code), value in zip(FIELDS, values)}


def report(record: dict[str, int]) -> int:
    problems = []
    if record["signature"] != SIGNATURE:
        problems.append(
            f"signature 0x{record['signature']:08X} is not 'ADST' "
            f"(0x{SIGNATURE:08X}) -- this is not an AppleDisplay record"
        )
    if record["version"] != VERSION:
        problems.append(
            f"version {record['version']} != {VERSION}; this decoder may be "
            "misreading every field"
        )
    if record["size"] != SIZE:
        problems.append(f"size {record['size']} != {SIZE}")
    for problem in problems:
        print(f"WARNING: {problem}", file=sys.stderr)

    stage = record["stage"]
    print(f"stage                : {stage} {STAGES.get(stage, 'UNKNOWN')}")
    print(
        f"source               : {record['source']} "
        f"{SOURCES.get(record['source'], 'UNKNOWN')}"
    )
    names = [name for bit, name in FLAGS if record["flags"] & bit]
    print(f"flags                : 0x{record['flags']:08X} {' '.join(names) or '-'}")
    print()
    print("per-stage status:")
    for key in (
        "terminal_status",
        "device_info_status",
        "dcp_prepare_status",
        "acquire_post_status",
        "retained_discovery_status",
        "framebuffer_map_status",
        "initial_black_status",
        "dart_adopt_status",
    ):
        print(f"  {key:<26}: {status_text(record[key])}")
    print()
    print("scanout:")
    print(f"  physical_address          : 0x{record['physical_address']:016X}")
    print(f"  retained_device_address   : 0x{record['retained_device_address']:016X}")
    print(f"  retained_mapped_length    : 0x{record['retained_mapped_length']:X}")
    print(
        f"  geometry                  : {record['width']}x{record['height']} "
        f"pitch {record['pitch']} format {record['color_format']}"
    )
    print(f"  target_id / acpi_id       : {record['target_id']} / {record['acpi_id']}")
    print()

    # The one-line verdict, because that is what a run is actually asking.
    if stage == 11 and record["terminal_status"] == 0:
        expected = 3024 * 4
        note = ""
        if record["width"] and record["pitch"] not in (expected, 12096):
            note = f"  (unexpected pitch for a 3024-wide surface)"
        print(f"VERDICT: start COMPLETE, driver owns the Windows-side scanout{note}")
        if record["source"] == 2:
            print(
                "         via the RETAINED-DART fallback, not a POST record -- the "
                "ownership edge was the first visibility commit"
            )
        return 0
    print(
        f"VERDICT: start stopped at stage {stage} "
        f"({STAGES.get(stage, 'UNKNOWN')}); terminal "
        f"{status_text(record['terminal_status'])}"
    )
    print(
        "         BasicDisplay should still own the panel -- every StartDevice "
        "failure path in this driver fails closed."
    )
    return 1


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Decode an AppleDisplay start-telemetry REG_BINARY record."
    )
    parser.add_argument("source", nargs="?", help="capture file, or '-' for stdin")
    parser.add_argument(
        "--raw", action="store_true", help="treat the input file as a raw binary blob"
    )
    args = parser.parse_args()

    if args.source is None or args.source == "-":
        text = sys.stdin.read()
        blob = extract_hex(text)
    elif args.raw:
        blob = Path(args.source).read_bytes()
    else:
        data = Path(args.source).read_bytes()
        try:
            blob = extract_hex(data.decode("utf-8", errors="replace"))
        except SystemExit:
            if len(data) >= SIZE:
                blob = data
            else:
                raise
    return report(decode(blob))


if __name__ == "__main__":
    raise SystemExit(main())
