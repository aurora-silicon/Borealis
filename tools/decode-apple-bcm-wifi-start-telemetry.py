#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Decode an AppleBcmWifi start-telemetry record ("ABWT").

WHY THIS EXISTS.  Until 2026-08-05 there was no decoder for this record at
all -- tools/decode-apple-nvme-start-telemetry.py covers AppleNvme and nothing
covered Wi-Fi -- so `struct apple_bcm_wifi_start_telemetry_v1` had never been
read on this project.  The record from start_generation 514 turned out to name
the exact bring-up stop in one field and to retire three standing beliefs about
where the driver was failing, all of which had been inferred from devnode
problem codes instead.

WHY IT GENERATES ITS OWN FIELD TABLE.  The sibling Bluetooth record was once
decoded a field early, which cost real time and produced a confidently wrong
diagnosis; that was fixed by checking in a generated layout sidecar.  This
script goes one step further and takes the layout from the header at run time:
it parses the struct out of AppleBcmWifiTelemetry.h, emits a throwaway C
program of offsetof()/sizeof() calls, compiles it against that same header, and
decodes with the result.  A hand-written offset table cannot drift; a generated
one cannot exist without agreeing with the compiler.  The record is append-only
and `size` says how much is present, so this handles every past and future
version with no edit.

INPUT.  Either the raw hex string from a Windows `reg query`, or a file
containing it.  Whitespace and newlines are ignored.  On the guest:

    reg query "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e972-e325-11ce-bfc1-08002be10318}\\<NNNN>" /v AppleBcmWifiStartTelemetryV1

where <NNNN> is the four-digit subkey whose MatchingDeviceId is
PCI\\VEN_14E4&DEV_4434.  The value lives under PLUGPLAY_REGKEY_DRIVER -- the
DRIVER SOFTWARE key -- and NOT under the device hardware key or the service
Parameters key.  (The two plain DWORDs AppleBcmWifiAddDeviceStep and
AppleBcmWifiAddDeviceStatus DO live under
HKLM\\SYSTEM\\CurrentControlSet\\Services\\AppleBcmWifi\\Parameters, because
they are written before a WDFDEVICE exists.  An absent pair there means the
image never loaded; this record's absence means EvtDeviceAdd never got far
enough to open the driver key.)

USAGE.
    decode-apple-bcm-wifi-start-telemetry.py <file-or-hex>
    reg query ... | decode-apple-bcm-wifi-start-telemetry.py -

    --raw       print every field, including zeros (default: annotate the
                fields that decide a diagnosis and print the rest plainly)
    --json      machine-readable output
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HEADER = os.path.join(
    os.path.dirname(os.path.abspath(__file__)),
    "..",
    "drivers",
    "AppleBcmWifi",
    "AppleBcmWifiTelemetry.h",
)

STRUCT = "apple_bcm_wifi_start_telemetry_v1"
SIGNATURE = 0x54574241  # "ABWT"

# The enums a reader needs in order to turn the record into a sentence.  These
# are transcribed from AppleBcmWifiTelemetry.h and are DECORATION ONLY: an
# unknown value is printed as a bare number rather than guessed at, so a stale
# table here can never invent a diagnosis.  The offsets, sizes and values all
# come from the compiler.
STAGE = {
    0: "NONE",
    1: "DEVICE_ADD",
    2: "TRANSPORT_GATE",
    3: "RESOURCES_PARSED",
    4: "BAR_MAPPED",
    5: "BACKPLANE_IDENTIFIED",
    6: "OTP_READ",
    7: "MANIFEST_LOADED",
    8: "DART_CLIENT_ACQUIRED",
    9: "INTERRUPT_CREATED",
    10: "FIRMWARE_DOWNLOADED",
    11: "SHARED_MEMORY_READY",
    12: "COMMON_RINGS_READY",
    13: "GET_VERSION_COMPLETE",
    14: "ADAPTER_CREATED",
    15: "COMPLETE",
}

TCM_GATE = {
    0: "NOT_REACHED",
    1: "PLAN_RECORDED",
    2: "WINDOW_UNPROVEN",
    3: "OUTSIDE_GRANT",
    4: "PROBE_DISABLED",
    5: "PROBE_FAILED",
    6: "DECODE_PROVEN",
    7: "PROBE_UNREADABLE",
    8: "PROBE_REFUTED",
    9: "BACKPLANE_PLANNED",
    10: "BACKPLANE_DISABLED",
    11: "BACKPLANE_UNPLANNABLE",
    12: "BACKPLANE_PROBE_FAILED",
    # Renamed from BACKPLANE_PROVEN in 0.66: this value is arithmetic route
    # SELECTION, not a probe result.  Records carrying 13 keep their meaning;
    # what is proven lives in tcm_backplane_gate_state.
    13: "BACKPLANE_SELECTED",
    14: "BACKPLANE_SWEEP_FAILED",
}

BACKPLANE_PROBE_STAGE = {
    0: "NOT_RUN",
    1: "ARMED",
    2: "SAVED_LOW",
    3: "SAVED_HIGH",
    4: "PATTERN1_WRITTEN",
    5: "PATTERN1_READ",
    6: "PATTERN2_WRITTEN",
    7: "PATTERN2_READ",
    8: "RESTORED",
    9: "PROVEN",
    10: "WINDOW_FAILED",
    11: "MISMATCH",
    12: "SWEEPING",
    13: "SWEEP_FAILED",
    14: "SWEPT",
}

# The v43 download-entry ladder (0.66): the rungs through
# AppleBcmWifiHwDownloadFirmware() between the DOWNLOAD_ENTRY flush and the
# first DOWNLOAD_STEP publish.  0 with a v43 record means the function was
# never entered; the *_ARMED rungs mean "the very next device access was the
# gate read-back at the recorded end"; COPY_PROGRESS recurs by design (one per
# 256 KiB milestone -- read tcm_backplane_bytes_written next).
DOWNLOAD_ENTRY_STEP = {
    0: "NOT_ENTERED",
    1: "ENTERED",
    2: "PLAN_RECORDED",
    3: "RAMBASE_PROBE_DONE",
    4: "CFG_SNAPSHOT_DONE",
    5: "APERTURE_PROBED",
    6: "STATE_ENTERED",
    7: "REEDGE_DONE",
    8: "ARMED_PUBLISHED",
    9: "GATE_ENTERED",
    10: "GATE_LOW_WINDOWED",
    11: "GATE_LOW_ARMED",
    12: "GATE_LOW_DONE",
    13: "GATE_HIGH_WINDOWED",
    14: "GATE_HIGH_ARMED",
    15: "GATE_HIGH_DONE",
    16: "COPY_ENTERED",
    17: "COPY_PROGRESS",
    18: "COPY_RETURNED",
}

TEARDOWN_STAGE = {
    0: "NONE",
    1: "PREPARE_UNWIND",
    2: "PREPARE_DART_RELEASED",
    3: "PREPARE_BUS_RELEASED",
    4: "PREPARE_UNMAPPED",
    5: "RELEASE_ENTERED",
    6: "RELEASE_HW_STOPPED",
    7: "RELEASE_DART_RELEASED",
    8: "RELEASE_BUS_RELEASED",
    9: "RELEASE_UNMAPPED",
    10: "RELEASE_COMPLETE",
}

# Only the statuses this driver actually produces.  Anything else prints as a
# bare hex value.
NTSTATUS = {
    0x00000000: "STATUS_SUCCESS",
    0xC0000001: "STATUS_UNSUCCESSFUL",
    0xC0000010: "STATUS_INVALID_DEVICE_REQUEST",
    0xC000009A: "STATUS_INSUFFICIENT_RESOURCES",
    0xC000009C: "STATUS_DEVICE_DATA_ERROR",
    0xC000009E: "STATUS_DEVICE_POWER_FAILURE",
    0xC00000A3: "STATUS_DEVICE_NOT_READY",
    0xC00000B5: "STATUS_IO_TIMEOUT",
    0xC00000BB: "STATUS_NOT_SUPPORTED",
    0xC0000182: "STATUS_DEVICE_CONFIGURATION_ERROR",
    0xC0000185: "STATUS_IO_DEVICE_ERROR",
    0x00000103: "STATUS_PENDING",
}

ENUM_FIELDS = {
    "stage": STAGE,
    "tcm_gate": TCM_GATE,
    "tcm_backplane_probe_stage": BACKPLANE_PROBE_STAGE,
    "teardown_stage": TEARDOWN_STAGE,
    "download_entry_step": DOWNLOAD_ENTRY_STEP,
}

FLAGS = [
    (0x00000001, "SYNTHETIC"),
    (0x00000002, "FIRMWARE_READY"),
    (0x00000004, "MANIFEST_PRESENT"),
    (0x00000008, "DART_CLIENT_ACTIVE"),
    (0x00000010, "INTERRUPT_CONNECTED"),
]

FIELD_RE = re.compile(
    r"^\s*(u?int(?:8|16|32|64)_t|char)\s+([A-Za-z_][A-Za-z0-9_]*)"
    r"((?:\s*\[\s*[0-9]+\s*\])*)\s*;",
    re.M,
)


def parse_struct_fields(header_text):
    start = header_text.index("struct %s {" % STRUCT)
    end = header_text.index("\n};", start)
    body = header_text[start:end]
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    body = re.sub(r"//[^\n]*", "", body)
    fields = []
    for match in FIELD_RE.finditer(body):
        fields.append((match.group(1), match.group(2)))
    if not fields:
        raise SystemExit("could not parse any field out of struct %s" % STRUCT)
    return fields


def compile_layout(header_path, fields):
    """Ask the compiler where every field is. No transcribed offsets."""
    compiler = os.environ.get("CC", "cc")
    if shutil.which(compiler) is None:
        raise SystemExit(
            "no C compiler (%s) available; this decoder derives its field "
            "offsets from the header rather than transcribing them, so it "
            "needs one. Set CC." % compiler
        )
    lines = [
        "#include <stdio.h>",
        "#include <stddef.h>",
        '#include "%s"' % os.path.abspath(header_path),
        "#define F(n) printf(\"%s|%zu|%zu\\n\", #n, "
        "offsetof(struct " + STRUCT + ", n), "
        "sizeof(((struct " + STRUCT + " *)0)->n));",
        "int main(void) {",
    ]
    for _, name in fields:
        lines.append("  F(%s)" % name)
    lines.append(
        '  printf("__sizeof__|%zu|0\\n", sizeof(struct ' + STRUCT + "));"
    )
    lines.append("  return 0;")
    lines.append("}")
    with tempfile.TemporaryDirectory() as tmp:
        source = os.path.join(tmp, "layout.c")
        binary = os.path.join(tmp, "layout")
        with open(source, "w") as handle:
            handle.write("\n".join(lines) + "\n")
        subprocess.run(
            [compiler, "-std=c11", "-O0", source, "-o", binary],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        output = subprocess.run(
            [binary], check=True, capture_output=True, text=True
        ).stdout
    layout = []
    total = None
    for line in output.splitlines():
        name, offset, size = line.split("|")
        if name == "__sizeof__":
            total = int(offset)
            continue
        layout.append((name, int(offset), int(size)))
    return layout, total


def read_hex(argument):
    if argument == "-":
        text = sys.stdin.read()
    elif os.path.exists(argument):
        with open(argument) as handle:
            text = handle.read()
    else:
        text = argument
    # Tolerate a full `reg query` transcript: take the longest hex run.
    candidates = re.findall(r"[0-9A-Fa-f]{32,}", text)
    if candidates:
        text = max(candidates, key=len)
    text = re.sub(r"[^0-9A-Fa-f]", "", text)
    if len(text) % 2:
        raise SystemExit("odd number of hex digits (%d)" % len(text))
    return bytes.fromhex(text)


def decode_value(kind, name, blob, offset, size):
    raw = blob[offset:offset + size]
    if kind == "char":
        return raw.rstrip(b"\x00").decode("latin-1", "replace")
    element = {"uint8_t": 1, "uint16_t": 2, "uint32_t": 4,
               "int32_t": 4, "uint64_t": 8, "int64_t": 8}.get(kind, size)
    if size > element:
        return [
            int.from_bytes(raw[i:i + element], "little")
            for i in range(0, size, element)
        ]
    value = int.from_bytes(raw, "little")
    if kind.startswith("int") and value >= (1 << (8 * size - 1)):
        value -= 1 << (8 * size)
    return value


def annotate(name, value):
    if name in ENUM_FIELDS and isinstance(value, int):
        return ENUM_FIELDS[name].get(value)
    if name == "flags" and isinstance(value, int):
        names = [text for bit, text in FLAGS if value & bit]
        return "|".join(names) if names else "none"
    if name.endswith("_status") or name == "terminal_status":
        if isinstance(value, int):
            return NTSTATUS.get(value & 0xFFFFFFFF)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="file, hex string, or - for stdin")
    parser.add_argument("--raw", action="store_true",
                        help="print every field including zeros")
    parser.add_argument("--json", action="store_true",
                        help="machine-readable output")
    parser.add_argument("--header", default=HEADER,
                        help="path to AppleBcmWifiTelemetry.h")
    args = parser.parse_args()

    with open(args.header) as handle:
        header_text = handle.read()
    fields = parse_struct_fields(header_text)
    kinds = dict((name, kind) for kind, name in fields)
    layout, header_size = compile_layout(args.header, fields)

    blob = read_hex(args.input)
    if len(blob) < 32:
        raise SystemExit("record is only %d bytes; too short to be an ABWT "
                         "record" % len(blob))

    decoded = {}
    for name, offset, size in layout:
        if offset + size > len(blob):
            continue
        decoded[name] = decode_value(kinds[name], name, blob, offset, size)

    signature = decoded.get("signature")
    if signature != SIGNATURE:
        raise SystemExit(
            "bad signature 0x%08x (want 0x%08x, \"ABWT\"). This is not an "
            "AppleBcmWifi start-telemetry record." % (signature or 0, SIGNATURE)
        )
    stated = decoded.get("size", 0)
    if stated != len(blob):
        print(
            "WARNING: the record's own size field says %d bytes but %d were "
            "supplied. Fields past %d are NOT present and are omitted."
            % (stated, len(blob), min(stated, len(blob))),
            file=sys.stderr,
        )
    if header_size is not None and stated != header_size:
        print(
            "NOTE: this record is version %s (%d bytes); the header in this "
            "tree describes %d bytes. The record is append-only, so shared "
            "fields still decode correctly."
            % (decoded.get("version"), stated, header_size),
            file=sys.stderr,
        )

    if args.json:
        json.dump(decoded, sys.stdout, indent=2, default=str)
        sys.stdout.write("\n")
        return

    print("AppleBcmWifi start telemetry: version %s, %d bytes, %d decoded "
          "fields" % (decoded.get("version"), stated, len(decoded)))
    print()
    for name, offset, size in layout:
        if name not in decoded:
            continue
        value = decoded[name]
        if not args.raw and not value and name not in ENUM_FIELDS:
            continue
        if isinstance(value, list):
            shown = "[" + " ".join("0x%x" % v for v in value) + "]"
        elif isinstance(value, str):
            shown = repr(value)
        elif kinds[name].startswith("int") and value < 0:
            shown = "%d (0x%08x)" % (value, value & 0xFFFFFFFF)
        else:
            shown = "%d (0x%x)" % (value, value)
        note = annotate(name, value)
        print("%5d  %-44s %s%s"
              % (offset, name, shown, "  <- %s" % note if note else ""))


if __name__ == "__main__":
    main()
