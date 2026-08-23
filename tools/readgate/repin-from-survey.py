#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Rewrite the gate's pinned layout from a survey capture.

    repin-from-survey.py <survey-capture.txt> [--apply]

Reads the `=== PASTE-READY PIN ===` block the gate's survey mode emits and
rewrites EXPECT_DISK_GUID / EXPECT_PART_COUNT / EXPECT in aurora_readgate.zig.

Why a script and not a copy-paste: the previous table was transcribed by hand
from diskpart output. An 11-digit LBA typed by hand is a defect waiting to
happen, and it would present as "the disk changed" rather than as "I typed it
wrong" -- the two are indistinguishable from the gate's output. This takes the
bytes the gate itself read and puts them straight into the source.

It refuses rather than guesses:
  * no pin block in the capture            -> refuse
  * more than one pin block (survey of several drives) -> refuse unless the
    caller names which disk GUID to take, because picking one silently is
    exactly the "keeps the last match" bug
  * a row that does not parse              -> refuse
  * the resulting table would be empty     -> refuse
Nothing is written without --apply.
"""
import argparse
import pathlib
import re
import sys

ZIG = pathlib.Path(__file__).resolve().parent / "aurora_readgate.zig"

ROW = re.compile(
    r'\.\{\s*\.type_guid\s*=\s*"([0-9A-Fa-f-]{36})"\s*,\s*'
    r'\.start_lba\s*=\s*(\d+)\s*,\s*\.blocks\s*=\s*(\d+)\s*,\s*'
    r'\.exact\s*=\s*(true|false)\s*,\s*\.note\s*=\s*"([^"]*)"\s*\}\,')


def parse_blocks(text):
    """Return [(disk_guid, count, [rows])] for every pin block in the capture."""
    out = []
    for chunk in text.split("=== PASTE-READY PIN")[1:]:
        guid = re.search(r'EXPECT_DISK_GUID\s*=\s*"([0-9A-Fa-f-]{36})"', chunk)
        count = re.search(r'EXPECT_PART_COUNT:\s*u32\s*=\s*(\d+)', chunk)
        body = chunk.split("EXPECT = [_]Expect{", 1)
        if not (guid and count and len(body) == 2):
            continue
        rows = ROW.findall(body[1].split("};", 1)[0])
        out.append((guid.group(1), int(count.group(1)), rows))
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("capture")
    ap.add_argument("--disk-guid", help="which pin block to take when the "
                                        "capture surveyed several drives")
    ap.add_argument("--apply", action="store_true")
    args = ap.parse_args()

    text = pathlib.Path(args.capture).read_text(errors="replace")
    blocks = parse_blocks(text)
    if not blocks:
        print("REFUSING: no PASTE-READY PIN block in that capture", file=sys.stderr)
        return 2
    # The capture legitimately contains the pin twice: the gate writes each
    # line straight to the serial port AND the action copies the whole file
    # afterwards, deliberately, so a mid-run reset cannot lose the verdict.
    # Identical duplicates are not ambiguity -- collapsing them is correct.
    # Blocks that DIFFER still stop the script.
    deduped = []
    for b in blocks:
        if b not in deduped:
            deduped.append(b)
    if len(deduped) < len(blocks):
        print("note: %d identical duplicate pin block(s) collapsed (the action "
              "emits the survey twice on purpose)" % (len(blocks) - len(deduped)))
    blocks = deduped

    if len(blocks) > 1 and not args.disk_guid:
        print("REFUSING: the capture contains %d pin blocks (several drives "
              "were surveyed). Name one with --disk-guid; choosing silently is "
              "the bug that keeps the LAST match." % len(blocks), file=sys.stderr)
        for guid, count, rows in blocks:
            print("  %s  %d partitions" % (guid, count), file=sys.stderr)
        return 3
    if args.disk_guid:
        blocks = [b for b in blocks if b[0].upper() == args.disk_guid.upper()]
        if not blocks:
            print("REFUSING: no pin block for disk %s" % args.disk_guid, file=sys.stderr)
            return 3

    guid, count, rows = blocks[0]
    if not rows or len(rows) != count:
        print("REFUSING: pin block claims %d partitions but %d rows parsed"
              % (count, len(rows)), file=sys.stderr)
        return 4

    src = ZIG.read_text()
    new_rows = "\n".join(
        '    .{ .type_guid = "%s", .start_lba = %s, .blocks = %s, '
        '.exact = %s, .note = "%s" },' % r for r in rows)
    out = re.sub(r'pub const EXPECT_DISK_GUID = "[^"]*";',
                 'pub const EXPECT_DISK_GUID = "%s";' % guid, src, count=1)
    out = re.sub(r'pub const EXPECT_PART_COUNT: u32 = \d+;',
                 'pub const EXPECT_PART_COUNT: u32 = %d;' % count, out, count=1)
    out = re.sub(r'(pub const EXPECT = \[_\]Expect\{\n).*?(\n\};)',
                 lambda m: m.group(1) + new_rows + m.group(2), out,
                 count=1, flags=re.S)
    if out == src:
        print("REFUSING: the substitution changed nothing -- the source layout "
              "does not look the way this script expects", file=sys.stderr)
        return 5

    print("disk %s, %d partitions" % (guid, count))
    for r in rows:
        print("  lba %-12s blocks %-12s %s  %s" % (r[1], r[2], r[0], r[4]))
    if args.apply:
        ZIG.write_text(out)
        print("APPLIED to %s -- rebuild and re-run the tests" % ZIG.name)
    else:
        print("(dry run; pass --apply to write)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
