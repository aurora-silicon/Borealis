#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Decode AppleNvme's `apple_nvme_start_telemetry_v1` REG_BINARY record.

The record is a fixed-width blob the driver writes to
`AppleNvmeStartTelemetryV1` under `PLUGPLAY_REGKEY_DRIVER` (or the
`AppleNvmeSart3` service key as a fallback). It is the only channel that says
what `HwFindAdapter`/`HwInitialize` actually saw, and in particular whether the
ANS coprocessor was already running when the driver arrived.

EVERY offset, width and enumeration here is READ FROM
`drivers/AppleNvme/AppleNvmeStartTelemetry.layout.json` at runtime. Nothing is
transcribed. `tests/test_apple_nvme_telemetry_layout.py` separately proves that
layout agrees with the C header's `APPLE_NVME_START_ASSERT_OFFSET` block field
for field, and re-derives the stage/substage tables from the C enums, so "the
layout is right" and "this decoder matches the layout" together give "this
decoder matches the driver" without a second hand-maintained copy of the
offsets that can drift.

(The handover brief named `tests/test_apple_nvme_telemetry.py` as already
providing that guarantee. No such file exists in this tree -- the only
telemetry test was `drivers/AppleNvme/tests/AppleNvmeStartTelemetryTests.c`,
which checks the C header against its own literals and never reads this JSON.
The JSON was unverified until the python test above was written.)

Input may be:
  * a `reg query ... /v AppleNvmeStartTelemetryV1` capture (file or stdin),
    including one captured over the vUART with other lines around it,
  * a bare hex string,
  * a raw binary file (--raw).
"""

from __future__ import annotations

import argparse
import json
import re
import struct
import sys
from pathlib import Path

DEFAULT_LAYOUT = (
    Path(__file__).resolve().parent.parent
    / "drivers" / "AppleNvme" / "AppleNvmeStartTelemetry.layout.json"
)

_TYPES = {
    "uint8": ("<B", 1),
    "uint16": ("<H", 2),
    "uint32": ("<I", 4),
    "uint64": ("<Q", 8),
    "int32": ("<i", 4),
    "int64": ("<q", 8),
}

# field name -> layout section holding its value table. Bitmask tables are
# listed in _BITMASK_TABLES; everything else is a scalar lookup.
_SCALAR_TABLES = {
    "ans2_derive_status": "ans2_derive_status",
    "rtkit_boot_path": "rtkit_boot_paths",
    "rtkit_boot_step": "rtkit_boot_steps",
    "rtkit_first_boot_step": "rtkit_boot_steps",
    "rtkit_boot_mode": "rtkit_boot_modes",
    "publish_target": "publish_targets",
    "pmgr_preflight_status": "pmgr_preflight_status",
    "pmgr_preflight_failed_domain": "pmgr_domain_names",
    "start_status": "start_status_values",
    "stage": "apple_nvme_start_stages",
    "last_substage": "ntasi_ans_controller_substages",
    "find_adapter_result": "find_adapter_result_values",
}
_BITMASK_TABLES = {
    "flags": "flags",
    "pmgr_derive_flags": "pmgr_derive_flags",
    "asc_release_flags": "asc_release_flags",
    "ans_reset_effect_mask": "ans_reset_effect_mask",
    "ans_reset_probe_flags": "ans_reset_probe_flags",
    "aperture_map_flags": "aperture_map_flags",
}

# The three fields the current investigation turns on, plus their neighbours.
# ASC CPU_CONTROL bit 4 (0x10) is START/RUN -- the same constant ABG's
# `windows debug ans` reader uses (`_ANS_ASC_CPU_CONTROL_START = 16`), so the
# driver's entry sample and a host-side liveness snapshot are directly
# comparable.
ASC_CPU_CONTROL_START = 0x10

_DECISIVE = (
    "flags",
    "stage",
    "last_substage",
    "start_status",
    "find_adapter_result",
    "success_marker",
    "asc_cpu_control_entry",
    "asc_cpu_status_entry",
    "asc_a2i_control_entry",
    "asc_i2a_control_entry",
    "sart_entry_counts_entry",
    "nvme_boot_status_entry",
    "nvme_cc_entry",
    "nvme_csts_entry",
    "rtkit_boot_mode",
    "rtkit_boot_path",
    "rtkit_boot_step",
    "rtkit_first_status",
    "pmgr_ans2_reset_status",
    "pmgr_ans2_word_before",
    "pmgr_ans2_word_after",
    "pmgr_preflight_status",
    "ans2_derive_status",
    "aperture_map_flags",
    "failure_operation",
    "failure_register",
    "failure_observed",
    "failure_expected",
    "publish_target",
    "publish_status",
    "publish_count",
)


def load_layout(path: Path) -> dict:
    layout = json.loads(path.read_text())
    size = int(layout["size"])
    seen: dict[int, str] = {}
    for field in layout["fields"]:
        fmt, width = _TYPES[field["type"]]
        count = int(field.get("count", 1))
        start = int(field["offset"])
        end = start + width * count
        if end > size:
            raise SystemExit(
                f"layout is self-inconsistent: {field['name']} ends at {end}, "
                f"record size is {size}"
            )
        for byte in range(start, end):
            if byte in seen:
                raise SystemExit(
                    f"layout is self-inconsistent: {field['name']} overlaps "
                    f"{seen[byte]} at byte {byte}"
                )
            seen[byte] = field["name"]
    return layout


def extract_hex(text: str, size: int) -> bytes:
    """Pull the record out of a `reg query` capture or a bare hex string."""
    want = size * 2
    marker = re.search(r"REG_BINARY\s+([0-9A-Fa-f]+)", text)
    if marker:
        blob = marker.group(1)
        if len(blob) >= want:
            return bytes.fromhex(blob[:want])
        # A capture that wrapped: keep appending pure-hex runs after the marker.
        tail = text[marker.end():]
        for run in re.findall(r"[0-9A-Fa-f]{8,}", tail):
            blob += run
            if len(blob) >= want:
                break
        if len(blob) >= want:
            return bytes.fromhex(blob[:want])
        raise SystemExit(
            f"found REG_BINARY but only {len(blob)} hex characters, need {want}"
        )
    runs = re.findall(r"[0-9A-Fa-f]{16,}", text)
    if not runs:
        raise SystemExit("no REG_BINARY value and no hex run found in the input")
    longest = max(runs, key=len)
    if len(longest) < want:
        raise SystemExit(
            f"longest hex run is {len(longest)} characters, need {want}"
        )
    return bytes.fromhex(longest[:want])


def read_values(layout: dict, blob: bytes) -> dict:
    values: dict[str, object] = {}
    for field in layout["fields"]:
        fmt, width = _TYPES[field["type"]]
        count = int(field.get("count", 1))
        offset = int(field["offset"])
        items = [
            struct.unpack_from(fmt, blob, offset + index * width)[0]
            for index in range(count)
        ]
        values[field["name"]] = items[0] if count == 1 else items
    return values


def describe(layout: dict, name: str, value) -> str:
    if isinstance(value, list):
        return ""
    table_key = _SCALAR_TABLES.get(name)
    if table_key and table_key in layout:
        table = layout[table_key]
        if isinstance(table, dict):
            hit = table.get(str(value))
            if hit:
                return str(hit)
    table_key = _BITMASK_TABLES.get(name)
    if table_key and table_key in layout:
        table = layout[table_key]
        pairs = (
            [(int(bit), text) for bit, text in table]
            if isinstance(table, list)
            else [
                (int(bit), text)
                for bit, text in table.items()
                if not bit.startswith("_")
            ]
        )
        names = [text for bit, text in pairs if value & bit]
        residue = value
        for bit, _text in pairs:
            residue &= ~bit
        if residue:
            names.append(f"unknown:{residue:#x}")
        return " | ".join(names) if names else "(none set)"
    if name == "success_marker":
        marker = layout.get("success_marker", {})
        if value == marker.get("value"):
            return f"{marker.get('text')} -- {marker.get('meaning')}"
        return "ABSENT -- StartHardware never reached namespace-ready"
    if name == "pmgr_gate_first_blocked" and value:
        block = layout.get("pmgr_mmio_blocks", {}).get(str(value >> 24))
        if block:
            return f"{block} + {value & 0xFFFFFF:#x}"
    if name.startswith("asc_cpu_control"):
        return (
            "START set (coprocessor released)"
            if value & ASC_CPU_CONTROL_START
            else "START clear (coprocessor halted)"
        )
    return ""


def as_text(name: str, value) -> str:
    if isinstance(value, list):
        return "[" + ", ".join(f"{item:#x}" for item in value) + "]"
    if isinstance(value, int) and value < 0:
        return f"{value} ({value & 0xFFFFFFFF:#010x})"
    return f"{value:#x}" if isinstance(value, int) else str(value)


def verdicts(layout: dict, values: dict) -> list[str]:
    """Only statements the record itself identifies. No inference beyond it."""
    lines: list[str] = []
    entry_control = values.get("asc_cpu_control_entry", 0)
    flags_table = {text: bit for bit, text in layout["flags"]}
    flags = values.get("flags", 0)
    sampled = bool(flags & flags_table.get("ENTRY_SAMPLED", 0))
    if not sampled:
        lines.append(
            "ENTRY_SAMPLED is CLEAR: the *_entry fields were never filled, so "
            "they say nothing about cold-vs-warm. Do not read them."
        )
    else:
        if entry_control & ASC_CPU_CONTROL_START:
            lines.append(
                f"WARM ON ENTRY: asc_cpu_control_entry={entry_control:#010x} has "
                "START set -- Mu left the ANS coprocessor RUNNING across "
                "ExitBootServices and AppleNvme must adopt it, not cold-start it."
            )
        else:
            lines.append(
                f"COLD ON ENTRY: asc_cpu_control_entry={entry_control:#010x} has "
                "START clear -- the coprocessor CPU was halted when AppleNvme "
                "arrived."
            )
        lines.append(
            "sart_entry_counts_entry="
            f"{values.get('sart_entry_counts_entry', 0):#x} "
            "(armed/used SART entries observed at entry)"
        )
    mode = values.get("rtkit_boot_mode")
    path = values.get("rtkit_boot_path")
    lines.append(
        "rtkit_boot_mode=%s -> %s"
        % (mode, layout["rtkit_boot_modes"].get(str(mode), "unknown"))
    )
    lines.append(
        "rtkit_boot_path=%s -> %s"
        % (path, layout["rtkit_boot_paths"].get(str(path), "unknown"))
    )
    reset = values.get("pmgr_ans2_reset_status")
    lines.append(
        "pmgr_ans2_reset_status=%s (before=%#x after=%#x)"
        % (
            reset,
            values.get("pmgr_ans2_word_before", 0),
            values.get("pmgr_ans2_word_after", 0),
        )
    )
    if flags & flags_table.get("ASC_WARM_PATH", 0):
        lines.append("ASC_WARM_PATH flag set: the driver chose the warm path.")
    if flags & flags_table.get("ANS2_RESET_PERFORMED", 0):
        lines.append("ANS2_RESET_PERFORMED flag set: a ps_ans2 reset was issued.")
    unwind = layout["asc_release_flags"].get("1024", "")
    if values.get("asc_release_flags", 0) & 1024:
        lines.append("UNWIND_STOPPED_CPU set -- " + unwind)
    return lines


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", nargs="?", default="-",
                        help="file containing the reg-query capture, hex, or "
                             "raw record; '-' reads stdin")
    parser.add_argument("--layout", type=Path, default=DEFAULT_LAYOUT)
    parser.add_argument("--raw", action="store_true",
                        help="input is the raw binary record, not text")
    parser.add_argument("--json", action="store_true",
                        help="emit the decoded record as JSON")
    parser.add_argument("--all", action="store_true",
                        help="print every field, not just the decisive ones")
    args = parser.parse_args()

    layout = load_layout(args.layout)
    size = int(layout["size"])

    if args.raw:
        blob = (
            sys.stdin.buffer.read() if args.input == "-"
            else Path(args.input).read_bytes()
        )
        blob = blob[:size]
    else:
        text = (
            sys.stdin.read() if args.input == "-"
            else Path(args.input).read_text(errors="replace")
        )
        blob = extract_hex(text, size)

    if len(blob) != size:
        raise SystemExit(f"record is {len(blob)} bytes, layout says {size}")

    values = read_values(layout, blob)
    if values["signature"] != layout["signature"]:
        raise SystemExit(
            f"signature {values['signature']:#x} is not "
            f"{layout['signature']:#x} ({layout['signature_text']}) -- this is "
            "not an apple_nvme_start_telemetry_v1 record"
        )
    if values["size"] != size:
        raise SystemExit(
            f"record self-reports size {values['size']}, layout says {size}"
        )
    if values["version"] > layout["version"]:
        raise SystemExit(
            f"record version {values['version']} is newer than the layout's "
            f"{layout['version']}; refusing to decode with stale offsets"
        )

    if args.json:
        print(json.dumps(
            {
                "record": layout["record"],
                "layout_version": layout["version"],
                "record_version": values["version"],
                "values": values,
                "verdicts": verdicts(layout, values),
            },
            indent=2, sort_keys=True,
        ))
        return 0

    print(f"{layout['record']} v{values['version']} "
          f"(layout v{layout['version']}, {size} bytes)")
    print()
    names = (
        [field["name"] for field in layout["fields"]] if args.all else _DECISIVE
    )
    for name in names:
        if name not in values:
            continue
        note = describe(layout, name, values[name])
        print(f"  {name:<36} {as_text(name, values[name]):>22}"
              + (f"   {note}" if note else ""))
    print()
    print("VERDICTS (from the record alone):")
    for line in verdicts(layout, values):
        print(f"  - {line}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
