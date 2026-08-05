#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate the D3D11DDI_DEVICEFUNCS binding table from the pinned WDK header.

The D3D11 device-function table is 150 function pointers wide (MEASURED on
ARM64 against WDK 26100.6584 with D3D11DDI_MINOR_HEADER_VERSION 3; see
umd/README.md).  Hand-writing that table is exactly the kind of work that
silently rots when the pinned WDK moves, so it is generated from the header
itself and the generated file is committed.  ``--check`` re-derives it and
fails if the committed copy is stale; ``build-macos.sh`` runs that check
before every compile.

Two facts are extracted from ``d3d10umddi.h`` and nothing else is inferred:

  1. the ordered ``(pfn-typedef, field-name)`` list of
     ``typedef struct D3D11DDI_DEVICEFUNCS { ... }``; and
  2. the *return type* of each of those pfn typedefs, which selects the
     typed trap used for entries this driver has not implemented yet.

Field *signatures* are deliberately not parsed.  Entries are emitted as a
cast of a typed trap to the header's own typedef, so the C compiler -- not
this script -- is what proves each entry's shape against the pinned header.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

STRUCT_START = re.compile(r"^typedef\s+struct\s+D3D11DDI_DEVICEFUNCS\b")
STRUCT_END = re.compile(r"^\}\s*D3D11DDI_DEVICEFUNCS\s*;")
FIELD = re.compile(r"^\s*(PFN[A-Z0-9_]+)\s+(pfn[A-Za-z0-9_]+)\s*;")
# `typedef VOID ( APIENTRY* PFND3D10DDI_DRAW )(` and the `)` -on-next-line
# spelling both appear in the header; only the return type is captured.
TYPEDEF = re.compile(
    r"^typedef\s+(?P<ret>[A-Za-z_][A-Za-z0-9_ ]*?)\s*\(\s*APIENTRY\s*\*\s*"
    r"(?P<name>PFN[A-Z0-9_]+)\s*\)"
)

# Return type -> (trap symbol, C return type).  The trap set is closed on
# purpose: an unrecognised return type is a hard error rather than a guess,
# because guessing would produce a table entry that returns garbage in x0.
TRAPS = {
    "VOID": ("AuroraUmdTrapVoid", "VOID"),
    "void": ("AuroraUmdTrapVoid", "VOID"),
    "HRESULT": ("AuroraUmdTrapHresult", "HRESULT"),
    "SIZE_T": ("AuroraUmdTrapSizeT", "SIZE_T"),
    "BOOL": ("AuroraUmdTrapBool", "BOOL"),
    "UINT": ("AuroraUmdTrapUint", "UINT"),
}

BANNER = """\
/* SPDX-License-Identifier: MIT
 *
 * GENERATED FILE -- DO NOT EDIT.
 *
 * Regenerate with:
 *     umd/tools/gen-devicefuncs.py --header <wdk>/um/d3d10umddi.h \\
 *         --output umd/ddi/aurora_devicefuncs_gen.inc
 *
 * Source header: Windows Driver Kit {wdk} um/d3d10umddi.h
 * Struct:        D3D11DDI_DEVICEFUNCS ({count} entries)
 * Header minor:  D3D11DDI_MINOR_HEADER_VERSION {minor}
 *
 * Every entry is a cast of a typed trap to the header's own pfn typedef, so
 * the compiler proves the *type* of this table against the pinned WDK.  Slots
 * this driver implements are overwritten afterwards by
 * AuroraUmdFillDeviceFuncs() in aurora_devicefuncs.c.
 *
 * -Wcast-function-type-mismatch is suppressed for exactly this function and
 * nowhere else.  The mismatch is the point: the traps take only the leading
 * D3D10DDI_HDEVICE, which under AAPCS64 arrives in x0 regardless of what
 * follows it, and AAPCS64 is caller-cleanup so the surplus arguments cost
 * nothing.  aurora_trap.c carries the full argument for why that is sound
 * here and why aurora_ddi.h refuses to build for any non-ARM64 target.
 */
"""


def parse_header(text: str) -> tuple[list[tuple[str, str]], dict[str, str]]:
    lines = text.splitlines()

    fields: list[tuple[str, str]] = []
    in_struct = False
    # The only conditional inside the struct is `#ifdef D3D10PSGP`, which this
    # driver does not define; skip it so the generated width matches sizeof().
    skipping = 0
    for line in lines:
        if not in_struct:
            if STRUCT_START.match(line):
                in_struct = True
            continue
        if STRUCT_END.match(line):
            in_struct = False
            continue
        stripped = line.strip()
        if stripped.startswith("#if"):
            skipping += 1
            continue
        if stripped.startswith("#endif"):
            if skipping:
                skipping -= 1
            continue
        if stripped.startswith("#el"):
            continue
        if skipping:
            continue
        match = FIELD.match(line)
        if match:
            fields.append((match.group(1), match.group(2)))

    returns: dict[str, str] = {}
    for line in lines:
        match = TYPEDEF.match(line)
        if match:
            returns.setdefault(match.group("name"), match.group("ret").strip())

    return fields, returns


def generate(header_path: Path, wdk_label: str, minor: int) -> str:
    fields, returns = parse_header(header_path.read_text(encoding="utf-8", errors="replace"))
    if not fields:
        raise SystemExit(f"{header_path}: D3D11DDI_DEVICEFUNCS not found or empty")

    out: list[str] = [BANNER.format(wdk=wdk_label, count=len(fields), minor=minor)]
    out.append("")
    out.append("/* clang-format off */")
    out.append("#define AURORA_UMD_DEVICEFUNCS_ENTRY_COUNT %du" % len(fields))
    out.append("")
    out.append("#if defined(__clang__)")
    out.append("#pragma clang diagnostic push")
    out.append('#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"')
    out.append("#endif")
    out.append("")
    out.append("static void")
    out.append("AuroraUmdFillDeviceFuncTraps(D3D11DDI_DEVICEFUNCS *pFuncs)")
    out.append("{")

    width = max(len(name) for _, name in fields)
    for pfn, name in fields:
        ret = returns.get(pfn)
        if ret is None:
            raise SystemExit(f"{pfn}: no `typedef <ret> ( APIENTRY* {pfn} )` found")
        trap = TRAPS.get(ret)
        if trap is None:
            raise SystemExit(
                f"{pfn}: unhandled return type {ret!r}; add it to TRAPS with a "
                "matching trap in aurora_trap.c rather than guessing"
            )
        out.append(
            "    pFuncs->%-*s = (%s)%s;" % (width, name, pfn, trap[0])
        )
    out.append("}")
    out.append("")
    out.append("#if defined(__clang__)")
    out.append("#pragma clang diagnostic pop")
    out.append("#endif")
    out.append("/* clang-format on */")
    out.append("")
    return "\n".join(out)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--header", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--wdk-label", default="26100.6584")
    parser.add_argument("--minor", type=int, default=3)
    parser.add_argument(
        "--check",
        action="store_true",
        help="fail if --output differs from the regenerated text",
    )
    args = parser.parse_args()

    text = generate(args.header, args.wdk_label, args.minor)

    if args.check:
        if not args.output.exists():
            print(f"{args.output}: missing generated file", file=sys.stderr)
            return 1
        if args.output.read_text(encoding="utf-8") != text:
            print(
                f"{args.output}: stale; regenerate with gen-devicefuncs.py",
                file=sys.stderr,
            )
            return 1
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
