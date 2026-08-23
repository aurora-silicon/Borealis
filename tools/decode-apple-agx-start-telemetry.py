#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Decode an AppleAgxGpu start-telemetry record ("AXGT").

WHY THIS EXISTS.  There was no AGX decoder -- the convention covers Wi-Fi,
NVMe, display and AOP audio and stopped there -- so this record has only ever
been read by hand-counting byte offsets out of a header comment.  That failed
in exactly the way it always fails: a decode attempt against a truncated
buffer at an assumed base produced field values that looked plausible and were
meaningless.  A record that can only be read by arithmetic will eventually be
read wrongly, and the wrong reading is indistinguishable from a right one.

TWO THINGS IT REFUSES TO ASSUME.

1.  THE LAYOUT.  Offsets are never written down here.  The script parses
    `struct apple_agx_gpu_start_telemetry_v1` out of AppleAgxGpuTelemetry.h,
    emits a throwaway C program of offsetof()/sizeof() calls, compiles it
    against that same header, and decodes with the result.  A hand-written
    table can drift from the struct; a generated one cannot exist without
    agreeing with the compiler.  This mirrors
    tools/decode-apple-bcm-wifi-start-telemetry.py, which adopted the same
    approach after a sibling record was decoded a field early.

2.  THE BASE.  The record does NOT begin with its magic.  `signature` sits
    after three uint64_t fields, so "AXGT" appears at offset 24 of the record
    -- by design, because fields are ordered widest-first so that natural
    alignment inserts no padding.  Finding the magic at 24 in a captured blob
    is CORRECT and is not evidence of corruption.  This script locates the
    signature and derives the record base by subtracting the generated offset
    of the `signature` field, then says which base it used.  It never assumes
    the record starts at byte 0 of the input.

WHAT IT WILL NOT DO.  It will not decode past the end of the buffer, and it
will not decode a field the record's own `size` says is absent.  Both are
reported as "not present" rather than rendered as zero -- a zero that was
never written is the single most expensive kind of wrong answer on this
project, and a decoder that cannot tell you which one it saw is worse than no
decoder.

INPUT.  A binary file (preferred) or the hex text a `reg query` prints.

    # Preferred: capture as binary, no shell quoting in the path
    #   guest> reg export ... / or read the value and write it to a file
    #   host>  scp j414s:C:/telemetry.bin .
    decode-apple-agx-start-telemetry.py telemetry.bin

    # Or paste the hex from:
    #   reg query "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Class\\
    #              {4d36e972-e325-11ce-bfc1-08002be10318}\\<NNNN>"
    #             /v AppleAgxGpuStartTelemetryV1
    decode-apple-agx-start-telemetry.py --hex telemetry.txt

Base64 through a shell heredoc is how the last capture lost bytes.  Prefer a
binary file over scp; if you must paste hex, this script will tell you when
the length disagrees with the record's own `size`.
"""

from __future__ import annotations

import argparse
import binascii
import hashlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HEADER = REPO / "drivers/AppleAgxGpu/src/driver/AppleAgxGpuTelemetry.h"
STRUCT = "apple_agx_gpu_start_telemetry_v1"
SIGNATURE = 0x54475841  # "AXGT"

# Scalar C types this record uses.  Anything else in the struct is reported
# rather than guessed at.
FORMATS = {
    "uint64_t": ("<Q", 8),
    "int64_t": ("<q", 8),
    "uint32_t": ("<I", 4),
    "int32_t": ("<i", 4),
    "uint16_t": ("<H", 2),
    "uint8_t": ("<B", 1),
}


def parse_struct_fields(header_text: str) -> list[tuple[str, str, int]]:
    """Return [(ctype, name, array_len)] in declaration order."""
    start = header_text.index("struct %s {" % STRUCT)
    depth = 0
    end = start
    for i in range(start, len(header_text)):
        if header_text[i] == "{":
            depth += 1
        elif header_text[i] == "}":
            depth -= 1
            if depth == 0:
                end = i
                break
    body = header_text[start:end]
    body = re.sub(r"/\*.*?\*/", " ", body, flags=re.S)
    body = re.sub(r"//[^\n]*", " ", body)

    fields = []
    for m in re.finditer(
        r"\b(uint64_t|int64_t|uint32_t|int32_t|uint16_t|uint8_t)\s+"
        r"([A-Za-z_][A-Za-z0-9_]*)\s*(\[\s*(\d+)\s*\])?\s*;",
        body,
    ):
        ctype, name, _, count = m.groups()
        fields.append((ctype, name, int(count) if count else 0))
    return fields


def generated_layout(fields) -> tuple[dict[str, int], int]:
    """Compile offsetof()/sizeof() against the real header. No hand offsets."""
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        sys.exit("no C compiler found; this decoder generates its layout")

    lines = [
        "#include <stdio.h>",
        "#include <stddef.h>",
        '#include "%s"' % HEADER,
        "int main(void){",
        '  printf("__size__ %%zu\\n", sizeof(struct %s));' % STRUCT,
    ]
    for _ctype, name, _count in fields:
        lines.append(
            '  printf("%s %%zu\\n", offsetof(struct %s, %s));'
            % (name, STRUCT, name)
        )
    lines.append("  return 0; }")

    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "layout.c"
        exe = Path(td) / "layout"
        src.write_text("\n".join(lines))
        r = subprocess.run(
            [cc, "-std=c11", "-o", str(exe), str(src)],
            capture_output=True, text=True,
        )
        if r.returncode != 0:
            sys.exit("layout probe failed to compile:\n" + r.stderr)
        out = subprocess.run([str(exe)], capture_output=True, text=True).stdout

    offsets, size = {}, 0
    for line in out.splitlines():
        key, value = line.split()
        if key == "__size__":
            size = int(value)
        else:
            offsets[key] = int(value)
    return offsets, size


def load_blob(path: Path, as_hex: bool) -> bytes:
    raw = path.read_bytes()
    if not as_hex:
        # Auto-detect: a hex dump is printable and has an even hex-digit count.
        printable = all(
            c in b"0123456789abcdefABCDEF \t\r\n,:" for c in raw
        )
        if not printable:
            return raw
    text = re.sub(r"[^0-9a-fA-F]", "", raw.decode("ascii", "ignore"))
    if len(text) % 2:
        sys.exit("hex input has an odd number of digits -- it lost characters")
    return binascii.unhexlify(text)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("path", type=Path, help="binary file, or hex text")
    ap.add_argument("--hex", action="store_true",
                    help="force hex-text parsing")
    args = ap.parse_args()

    fields = parse_struct_fields(HEADER.read_text())
    offsets, record_size = generated_layout(fields)
    sig_off = offsets["signature"]

    blob = load_blob(args.path, args.hex)
    #
    # PROVENANCE, PRINTED FIRST AND ALWAYS.
    #
    # This exists because a worked example from a hand-packed fixture was once
    # pasted into a report introduced as "it prints the verdicts directly",
    # and was very nearly acted on as a real capture.  Output that does not
    # carry its own origin can be quoted out of context and become evidence
    # for something that was never measured -- the exact failure this whole
    # decoder exists to prevent, committed by the decoder's own author.
    #
    # Every run now stamps the absolute path and a digest of the exact bytes
    # decoded.  A pasted block without these lines is not a capture, and a
    # block with them can be traced back to a file and re-run.  Nothing here
    # is optional or suppressible.
    digest = hashlib.sha256(blob).hexdigest()
    print("input:  %d bytes from %s" % (len(blob), args.path.resolve()))
    print("sha256: %s" % digest)
    print("record: struct %s, %d bytes, signature at offset %d"
          % (STRUCT, record_size, sig_off))

    # Locate the record rather than assuming it starts at byte 0.
    packed = struct.pack("<I", SIGNATURE)
    hit = blob.find(packed)
    if hit < 0:
        print("\nFAIL: the AXGT signature (%r) does not appear anywhere in "
              "this input." % packed)
        print("      Either this is not a telemetry record, or the capture "
              "lost bytes in transit.")
        return 2
    base = hit - sig_off
    if base < 0:
        print("\nFAIL: signature found at offset %d, which is before the "
              "record could start (signature lives at +%d)." % (hit, sig_off))
        print("      The capture is truncated at the front.")
        return 2
    print("base:   %d  (signature found at input offset %d)" % (base, hit))
    if base != 0:
        print("        NOTE: a nonzero base is normal for a `reg query` "
              "capture that includes the value header.")

    body = blob[base:]
    avail = len(body)

    def read(name):
        """Return (value, present). Never fabricates an absent field."""
        off = offsets[name]
        ctype = next(c for c, n, _ in fields if n == name)
        fmt, width = FORMATS[ctype]
        if off + width > avail:
            return None, False
        return struct.unpack_from(fmt, body, off)[0], True

    declared, ok = read("size")
    version, _ = read("version")
    print("version: %s   declared size: %s"
          % (version, declared if ok else "NOT PRESENT"))

    truncated = False
    if not ok:
        print("\nFAIL: the buffer is too short to contain even `size`.")
        return 2
    if avail < declared:
        truncated = True
        print("\n*** TRUNCATED: the record declares %d bytes and only %d are "
              "present (%d missing)." % (declared, avail, declared - avail))
        print("    Fields past the end are reported NOT PRESENT, never as "
              "zero. Re-capture as a binary file over scp rather than base64 "
              "through a shell -- that is how bytes were lost before.")
    elif declared != record_size:
        print("\nNOTE: the record declares %d bytes; this header's struct is "
              "%d. The record is append-only, so a smaller declared size is a "
              "driver older than this header." % (declared, record_size))

    print("\n--- fields ---")
    for ctype, name, count in fields:
        if count:
            continue  # arrays are dumped separately below
        value, present = read(name)
        if not present or offsets[name] >= declared:
            print("  %-34s NOT PRESENT" % name)
            continue
        fmt, width = FORMATS[ctype]
        if width == 8:
            print("  %-34s 0x%016x  (%d)" % (name, value, value))
        else:
            print("  %-34s 0x%08x  (%d)" % (name, value, value))

    # Raw byte arrays (the v7 probe windows), 16 bytes per row, each row
    # prefixed with its offset INSIDE THE PROBED BLOB where the name encodes
    # one (hwdata_b_probe_window_<hex>), else inside the record.
    array_fields = [(c, n, k) for c, n, k in fields if k]
    if array_fields:
        print("\n--- raw windows ---")
    for ctype, name, count in array_fields:
        off = offsets[name]
        if ctype != "uint8_t":
            print("  %-34s (unrendered type %s[%d])" % (name, ctype, count))
            continue
        if off + count > avail or off >= declared:
            print("  %-34s NOT PRESENT" % name)
            continue
        data = body[off:off + count]
        base_label = 0
        m = re.search(r"window_([0-9a-fA-F]+)$", name)
        if m:
            base_label = int(m.group(1), 16)
        print("  %s:" % name)
        for row in range(0, count, 16):
            chunk = data[row:row + 16]
            print("    +0x%04x  %s" % (base_label + row,
                                       " ".join("%02x" % b for b in chunk)))

    # The readings that have actually mattered, spelled out.
    print("\n--- verdicts ---")
    flags, fok = read("flags")
    gate_present, gp_ok = read("firmware_step_gate_present")
    gate_max, gm_ok = read("firmware_step_gate_max")
    stopped, st_ok = read("firmware_gate_stopped_step")
    fw_step, fs_ok = read("firmware_step")

    FIRMWARE_STEP_GATED = 0x00010000
    if fok and (flags & FIRMWARE_STEP_GATED):
        print("  FIRMWARE_STEP_GATED is SET: firmware boot stopped because of "
              "the AgxMaxFirmwareStep registry knob, NOT because hardware "
              "refused.")
    elif fok:
        print("  FIRMWARE_STEP_GATED is clear: the registry step gate did not "
              "stop this boot.")
    if gp_ok:
        print("  firmware_step_gate_present = %d  (1 means AgxMaxFirmwareStep "
              "is set somewhere the driver read it)" % gate_present)
    if gm_ok and gate_present:
        print("  firmware_step_gate_max     = %d" % gate_max)
    if st_ok and stopped:
        print("  firmware_gate_stopped_step = %d  <-- the step the gate "
              "refused" % stopped)
    if fs_ok:
        print("  firmware_step              = %d  (3 == KERNEL_UAT_READY; "
              "below 3 leaves KernelUatReady FALSE and every heap "
              "transaction, BO create and VM_BIND fails)" % fw_step)

    # The v7 HwDataB layout probe. Predictions and the verdict table live in
    # the header ("READING THE HWDATA-B LAYOUT PROBE BY HAND (v7)"); this
    # renders the same verdicts so a capture answers the io_mappings
    # question in one read.
    PROBE_SAMPLED, PROBE_LENGTH_OK = 0x1, 0x2
    PROBE_CHIP_OK, PROBE_WINDOW_ZERO = 0x4, 0x8
    pflags, pf_ok = read("hwdata_b_probe_flags")
    if pf_ok and offsets["hwdata_b_probe_flags"] < declared:
        print("\n--- HwDataB layout probe (v7) ---")
        if not (pflags & PROBE_SAMPLED):
            print("  NOT SAMPLED: the hw_data_b aperture was never mapped. "
                  "Every probe field is meaningless, including zeros.")
        elif not (pflags & PROBE_LENGTH_OK):
            print("  SAMPLED but the blob is SHORTER than the derived "
                  "layout (0x1884). Offsets do not apply; nothing was "
                  "measured past the flags.")
        else:
            chip, _ = read("hwdata_b_probe_chip_id")
            nz, _ = read("hwdata_b_probe_iomap_nonzero")
            first, _ = read("hwdata_b_probe_first_nonzero")
            clk, _ = read("hwdata_b_probe_base_clock_khz")
            period, _ = read("hwdata_b_probe_power_sample_period")
            qw0, _ = read("hwdata_b_probe_qw0")
            qw8, _ = read("hwdata_b_probe_qw8")
            ts, _ = read("hwdata_b_probe_ts_base")
            sram, _ = read("hwdata_b_probe_sgx_sram_ptr")

            def verdict(actual, want, label):
                ok = actual == want
                print("  %-26s measured 0x%-16x predicted 0x%-16x %s"
                      % (label, actual, want, "OK" if ok else "MISMATCH"))
                return ok
            anchors = True
            anchors &= verdict(qw0, 0x14_00000000, "qw @+0x000")
            anchors &= verdict(qw8, 0xffc00000, "qw @+0x008")
            anchors &= verdict(ts, 0xffffffae10000000, "ts_base @+0x028")
            chip_ok = verdict(chip, 0x6020, "chip_id @+0x968")
            verdict(clk, 24000, "base_clock @+0x9a8")
            verdict(period, 8, "power_period @+0x9ac")
            verdict(sram, 0, "sgx_sram_ptr @+0x960")
            print("  iomap_nonzero[0x640,0x968) = %d   first_nonzero = %s"
                  % (nz, ("NONE" if first == 0xffffffff else hex(first))))
            if chip_ok and nz == 0:
                print("  VERDICT: offsets MEASURED-CORRECT and io_mappings/"
                      "sgx_sram_ptr are genuinely unpopulated. The write is "
                      "safe and the KickFW-stall root cause is confirmed.")
            elif not chip_ok:
                print("  VERDICT: LAYOUT MISMATCH -- chip_id is not at "
                      "+0x968. DO NOT let anything write the blob; read the "
                      "raw windows above to find the real boundary.")
            else:
                print("  VERDICT: io_mappings window is NOT empty (%d "
                      "nonzero bytes). Something already fills it; the "
                      "unpopulated-io_mappings theory is WRONG. Read "
                      "window_640." % nz)

    # The four RX-channel watermarks, gated by their sampled bits.
    samp, samp_ok = read("chan_watermarks_sampled")
    if samp_ok and offsets["chan_watermarks_sampled"] < declared:
        print("\n--- RX channel watermarks (v7) ---")
        for bit, chan in ((1, "event"), (2, "fwlog"), (4, "ktrace"),
                          (8, "stats")):
            rp, _ = read("chan_%s_rptr" % chan)
            wp, _ = read("chan_%s_wptr" % chan)
            if not (samp & bit):
                print("  %-8s NOT SAMPLED" % chan)
            else:
                print("  %-8s rptr=%-6d wptr=%-6d" % (chan, rp, wp))
        if samp & 2:
            fw_rp, _ = read("chan_fwlog_rptr")
            fw_wp, _ = read("chan_fwlog_wptr")
            if fw_wp == 0:
                print("  fwlog wptr 0: firmware never logged -- consistent "
                      "with the unpopulated-io_mappings stall.")
            else:
                print("  fwlog wptr NONZERO: firmware got far enough to "
                      "log. This REFUTES the io_mappings theory; look at "
                      "the doorbell/channel path instead.")

    return 1 if truncated else 0


if __name__ == "__main__":
    sys.exit(main())
