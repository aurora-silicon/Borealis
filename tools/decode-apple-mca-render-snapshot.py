#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode and verify an AppleMcaAudio render snapshot.

WHAT IT READS.  `NTASI_MCA_RENDER_SNAPSHOT`, the reply to
`IOCTL_NTASI_MCA_GET_RENDER_SNAPSHOT`: one DMA period of the six-channel data
the driver mapped onto the amplifier slots, exactly as it was written into the
DMA ring.

WHY IT EXISTS.  This is the instrument for speaker bring-up phase 1.  In that
phase the transmit SERDES runs and consumes the ring, but PORT_ENABLES_TX_DATA
is never set and the amplifiers stay muted -- so the data can be checked
against a known input on a machine that cannot make a sound.  Phase 2, where
the pin path is connected, is gated on that check having passed.

On the guest, arm and read:

    IOCTL_NTASI_MCA_ARM_RENDER_SNAPSHOT   (0x8A11, function 0x804)
    IOCTL_NTASI_MCA_GET_RENDER_SNAPSHOT   (0x8A11, function 0x805)

Arm, play the stimulus, then read until Valid is 1.

WHAT IT CHECKS.  The slot order the live ADT pins is

    0 left woofer 1    1 right woofer 1
    2 left tweeter     3 right tweeter
    4 left woofer 2    5 right woofer 2

so `--expect left` requires every even slot to carry signal and every odd slot
to be exactly zero, and `--expect right` the reverse.  That one reading settles
the channel order, the stereo mapping and the container packing together.  It
also refuses a snapshot whose Phase says the pin path was connected, because
verification is meant to happen before that is true.

WHY IT GENERATES ITS OWN FIELD TABLE.  Same reason as the AOP start-telemetry
decoder next to it: a transcribed offset table cannot help but drift the moment
the struct gains a field.  This script parses the struct out of AppleMcaIoctl.h,
emits a throwaway C program of offsetof()/sizeof() calls, compiles it against
that same header, and decodes with the result.  The Windows scalar types are
pinned to the widths the ARM64 (LLP64) ABI fixes them at; nothing else about
the layout is assumed.

USAGE.
    decode-apple-mca-render-snapshot.py <file>            # raw binary blob
    decode-apple-mca-render-snapshot.py <file> --expect left
    decode-apple-mca-render-snapshot.py - --hex           # hex on stdin

    --expect {any,left,right,silence}   what the stimulus was
    --samples N                         print the first N frames
    --json                              machine-readable output

Exit status is 0 only when the snapshot is valid AND the expectation holds.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HEADER = os.path.join(
    os.path.dirname(os.path.abspath(__file__)),
    "..",
    "drivers",
    "AppleMcaAudio",
    "AppleMcaIoctl.h",
)

STRUCT = "_NTASI_MCA_RENDER_SNAPSHOT"

# The Windows kernel scalar types, pinned to the widths the ARM64 (LLP64) ABI
# fixes them at.  This is the ONLY thing the generated program asserts about the
# header; field names, order, types and padding all come from the compiler.
WINDOWS_PRELUDE = """\
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
typedef uint32_t ULONG;
typedef uint8_t  UCHAR;
typedef int32_t  LONG;
typedef uint64_t ULONG64;
typedef uint64_t ULONGLONG;
/* Defined so the header does not reach for <devioctl.h>, which we do not have. */
#define CTL_CODE(DeviceType, Function, Method, Access) 0
"""

# Declarations are matched after the struct body has been flattened to a single
# line, because an array bound long enough to wrap -- Samples[] is -- would
# otherwise be invisible to a line-anchored pattern and the field would silently
# vanish from the decode.
FIELD_RE = re.compile(
    r"(ULONG64|ULONGLONG|ULONG|LONG|UCHAR)\s+(\w+)\s*(\[[^\]]*\])?\s*$"
)

SCALAR = {
    "ULONG": ("<I", 4),
    "LONG": ("<i", 4),
    "UCHAR": ("<B", 1),
    "ULONG64": ("<Q", 8),
    "ULONGLONG": ("<Q", 8),
}

# The amplifier order the live ADT pins.  Decoration for the report; the
# left/right verdict below is computed from the slot index's parity, which is
# what ntasi_mca_render_map_stereo_to_amps() actually implements.
SLOT_NAMES = (
    "left woofer 1",
    "right woofer 1",
    "left tweeter",
    "right tweeter",
    "left woofer 2",
    "right woofer 2",
)

PHASES = {1: "DRY_RUN (pins not connected)", 2: "AUDIBLE (pins connected)"}


def read_header() -> str:
    try:
        with open(HEADER) as handle:
            return handle.read()
    except OSError as exc:
        raise SystemExit("cannot read %s: %s" % (HEADER, exc))


def parse_struct_fields(header_text: str):
    marker = "typedef struct %s {" % STRUCT
    try:
        start = header_text.index(marker)
        end = header_text.index("\n}", start)
    except ValueError:
        raise SystemExit("could not find %s in %s" % (STRUCT, HEADER))
    body = header_text[start:end]
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    body = re.sub(r"//[^\n]*", "", body)
    body = body[body.index("{") + 1:]

    fields = []
    for declaration in body.split(";"):
        flat = " ".join(declaration.split())
        match = FIELD_RE.search(flat)
        if match is None:
            continue
        fields.append((match.group(1), match.group(2),
                       match.group(3) is not None))
    if not fields:
        raise SystemExit("could not parse any field out of %s" % STRUCT)
    return fields


def compile_layout(fields):
    """Ask the compiler where every field is.  No transcribed offsets."""
    compiler = os.environ.get("CC", "cc")
    if shutil.which(compiler) is None:
        raise SystemExit(
            "no C compiler (%s) available; this decoder derives its field "
            "offsets from the header rather than transcribing them, so it "
            "needs one. Set CC." % compiler
        )
    lines = [
        WINDOWS_PRELUDE,
        '#include "%s"' % os.path.abspath(HEADER),
        '#define F(n) printf("%s|%zu|%zu\\n", #n, '
        "offsetof(struct " + STRUCT + ", n), "
        "sizeof(((struct " + STRUCT + " *)0)->n));",
        "int main(void) {",
    ]
    for _, name, _ in fields:
        lines.append("  F(%s)" % name)
    lines.append('  printf("__sizeof__|%zu|0\\n", sizeof(struct ' + STRUCT + "));")
    lines.append("  return 0;\n}")

    with tempfile.TemporaryDirectory() as tmp:
        source = os.path.join(tmp, "layout.c")
        binary = os.path.join(tmp, "layout")
        with open(source, "w") as handle:
            handle.write("\n".join(lines) + "\n")
        try:
            subprocess.run([compiler, "-std=c11", "-O0", source, "-o", binary],
                           check=True, stdout=subprocess.DEVNULL)
        except subprocess.CalledProcessError:
            raise SystemExit("could not compile the generated layout program")
        output = subprocess.run([binary], check=True, capture_output=True,
                                text=True).stdout

    kinds = {name: (kind, is_array) for kind, name, is_array in fields}
    layout, total = {}, None
    for line in output.splitlines():
        name, offset, size = line.split("|")
        if name == "__sizeof__":
            total = int(offset)
            continue
        kind, is_array = kinds[name]
        layout[name] = (kind, int(offset), int(size), is_array)
    if total is None:
        raise SystemExit("the generated layout program printed no size")
    return layout, total


def read_blob(argument: str, as_hex: bool) -> bytes:
    if argument in (None, "-"):
        data = sys.stdin.buffer.read()
        if not as_hex:
            return data
        text = data.decode("utf-8", errors="replace")
    elif not as_hex:
        with open(argument, "rb") as handle:
            return handle.read()
    else:
        with open(argument, errors="replace") as handle:
            text = handle.read()
    candidates = re.findall(r"[0-9A-Fa-f]{32,}", text)
    if candidates:
        text = max(candidates, key=len)
    text = re.sub(r"[^0-9A-Fa-f]", "", text)
    if len(text) % 2:
        raise SystemExit("odd number of hex digits (%d)" % len(text))
    return bytes.fromhex(text)


def unpack(blob: bytes, layout, name: str):
    kind, offset, size, is_array = layout[name]
    fmt, width = SCALAR[kind]
    if offset + size > len(blob):
        raise SystemExit("blob is %d bytes; %s needs %d"
                         % (len(blob), name, offset + size))
    if not is_array:
        return struct.unpack_from(fmt, blob, offset)[0]
    return [struct.unpack_from(fmt, blob, offset + i * width)[0]
            for i in range(size // width)]


def verify(record, expect: str):
    """Return (ok, [reason, ...])."""
    problems = []

    if record["Valid"] != 1:
        problems.append(
            "Valid is 0: no period has been captured since the snapshot was "
            "armed.  Arm, start the stimulus, then read again."
        )
        return False, problems

    if record["Phase"] != 1:
        problems.append(
            "Phase is %d (%s).  Verification is meant to happen while the pin "
            "path is NOT connected; this snapshot came from a machine that can "
            "drive its speakers."
            % (record["Phase"], PHASES.get(record["Phase"], "unknown"))
        )
    if record["PortConnected"]:
        problems.append("PortConnected is 1: PORT_ENABLES_TX_DATA is set.")
    if record["AmpsOutputActive"]:
        problems.append("AmpsOutputActive is 1: the amplifiers are unmuted.")

    if record["AuthDenied"]:
        problems.append(
            "AuthDenied is %d: the thermal supervisor refused at least one "
            "period, so some of what the ring carried is silence the mixer did "
            "not produce." % record["AuthDenied"]
        )

    peak = record["ChannelPeak"]
    if expect == "any":
        if not any(peak):
            problems.append("every slot is silent; expected some signal")
        return not problems, problems
    if expect == "silence":
        loud = [i for i, value in enumerate(peak) if value]
        if loud:
            problems.append("expected silence; slots %s carry signal"
                            % ", ".join(str(i) for i in loud))
        return not problems, problems

    # left -> even slots, right -> odd slots.
    driven = range(0, len(peak), 2) if expect == "left" else range(1, len(peak), 2)
    silent = range(1, len(peak), 2) if expect == "left" else range(0, len(peak), 2)
    for i in driven:
        if not peak[i]:
            problems.append("slot %d (%s) is silent; a %s-only stimulus must "
                            "drive it" % (i, SLOT_NAMES[i], expect))
    for i in silent:
        if peak[i]:
            problems.append("slot %d (%s) has peak %d; a %s-only stimulus must "
                            "leave it at exactly zero"
                            % (i, SLOT_NAMES[i], peak[i], expect))
    return not problems, problems


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Decode and verify an AppleMcaAudio render snapshot.")
    parser.add_argument("source", nargs="?", default="-",
                        help="file holding the IOCTL reply, or - for stdin")
    parser.add_argument("--hex", action="store_true",
                        help="source is hex text rather than a raw blob")
    parser.add_argument("--expect", default="any",
                        choices=("any", "left", "right", "silence"),
                        help="what the stimulus was (default: any)")
    parser.add_argument("--samples", type=int, default=0, metavar="N",
                        help="print the first N frames of every slot")
    parser.add_argument("--json", action="store_true",
                        help="machine-readable output")
    args = parser.parse_args()

    layout, total = compile_layout(parse_struct_fields(read_header()))
    blob = read_blob(args.source, args.hex)
    if len(blob) < total:
        raise SystemExit("blob is %d bytes; %s is %d"
                         % (len(blob), STRUCT, total))

    record = {name: unpack(blob, layout, name) for name in layout}
    if record["Size"] != total:
        raise SystemExit(
            "the record says Size = %d but this header compiles to %d; the "
            "driver and this checkout disagree about the layout"
            % (record["Size"], total))

    ok, problems = verify(record, args.expect)

    if args.json:
        print(json.dumps({"record": record, "ok": ok, "problems": problems},
                         indent=2))
        return 0 if ok else 1

    print("AppleMcaAudio render snapshot v%d" % record["Version"])
    print("  phase             %d (%s)"
          % (record["Phase"], PHASES.get(record["Phase"], "unknown")))
    print("  pin path          %s"
          % ("CONNECTED" if record["PortConnected"] else "not connected"))
    print("  amplifiers        %s"
          % ("ACTIVE" if record["AmpsOutputActive"] else "muted"))
    print("  valid             %d" % record["Valid"])
    print("  period            %d frames x %d slots @ %d Hz, %d valid bits"
          % (record["FrameCount"], record["Channels"], record["SampleRate"],
             record["ValidBitsPerSample"]))
    print("  sequence          %d" % record["SequenceNumber"])
    print("  frames written    %d" % record["FramesWritten"])
    print("  underruns         %d" % record["Underruns"])
    print("  auth denied       %d" % record["AuthDenied"])
    print()
    print("  slot  %-16s %12s %16s" % ("amplifier", "peak", "sum |sample|"))
    for i, name in enumerate(SLOT_NAMES[:record["Channels"]]):
        print("  %4d  %-16s %12d %16d"
              % (i, name, record["ChannelPeak"][i], record["ChannelEnergy"][i]))

    if args.samples > 0:
        channels = record["Channels"]
        count = min(args.samples, record["FrameCount"])
        print()
        print("  first %d frames:" % count)
        for frame in range(count):
            row = record["Samples"][frame * channels:(frame + 1) * channels]
            print("   %5d  %s" % (frame, " ".join("%11d" % v for v in row)))

    print()
    if ok:
        print("VERIFIED: the snapshot matches --expect %s" % args.expect)
    else:
        print("NOT VERIFIED (--expect %s):" % args.expect)
        for problem in problems:
            print("  - %s" % problem)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
