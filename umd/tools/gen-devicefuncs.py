#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Generate the device-function binding tables from the pinned WDK header.

Both the D3D10 table (101 slots) and the D3D11 table (150 slots) are emitted,
because the driver fills exactly one per device according to the DDI interface
version the runtime negotiated, and the roadmap ships D3D10 first and D3D11
after (MEASURED widths on ARM64 against WDK 26100.6584 with
D3D11DDI_MINOR_HEADER_VERSION 3; see umd/README.md).

Hand-writing those tables is exactly the kind of work that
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

# The driver fills exactly one of these per device, chosen by the negotiated
# DDI interface version.  Both are generated so that raising the advertised
# interface is a one-line change rather than a new body of code.
#   (struct name, emitted filler symbol, entry-count macro)
TABLES = (
    ("D3D10DDI_DEVICEFUNCS", "AuroraUmdFillDeviceFuncTraps10",
     "AURORA_UMD_DEVICEFUNCS10_ENTRY_COUNT"),
    ("D3D11DDI_DEVICEFUNCS", "AuroraUmdFillDeviceFuncTraps11",
     "AURORA_UMD_DEVICEFUNCS11_ENTRY_COUNT"),
)
FIELD = re.compile(r"^\s*(PFN[A-Z0-9_]+)\s+(pfn[A-Za-z0-9_]+)\s*;")
# `typedef VOID ( APIENTRY* PFND3D10DDI_DRAW )(` and the `)` -on-next-line
# spelling both appear in the header; only the return type is captured.
TYPEDEF = re.compile(
    r"^typedef\s+(?P<ret>[A-Za-z_][A-Za-z0-9_ ]*?)\s*\(\s*APIENTRY\s*\*\s*"
    r"(?P<name>PFN[A-Z0-9_]+)\s*\)"
)

# Entries whose name marks them a destructor.  These get a SILENT trap, not
# an error-reporting one, and the reason is a real failure class rather than
# tidiness -- see the AuroraUmdTrapDestroyVoid comment in aurora_trap.c.
DESTROY_PREFIXES = ("pfnDestroy",)


def is_destroy(field: str) -> bool:
    return field.startswith(DESTROY_PREFIXES)


# Create/destroy pairing.  A destructor may only be a silent no-op while its
# constructor is also a trap; the moment a constructor is implemented, leaving
# its destructor silent turns "nothing to free" into a leak.  The generator
# derives the pairs from the header so the rule cannot drift.
def destroy_partner(field: str) -> str:
    return "pfnDestroy" + field[len("pfnCreate"):]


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
 * Tables:        {counts}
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


def parse_header(
    text: str, struct: str
) -> tuple[list[tuple[str, str]], dict[str, str]]:
    struct_start = re.compile(r"^typedef\s+struct\s+" + struct + r"\b")
    struct_end = re.compile(r"^\}\s*" + struct + r"\s*;")
    lines = text.splitlines()

    fields: list[tuple[str, str]] = []
    in_struct = False
    # The only conditional inside the struct is `#ifdef D3D10PSGP`, which this
    # driver does not define; skip it so the generated width matches sizeof().
    skipping = 0
    for line in lines:
        if not in_struct:
            if struct_start.match(line):
                in_struct = True
            continue
        if struct_end.match(line):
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
    text = header_path.read_text(encoding="utf-8", errors="replace")

    parsed = []
    for struct, symbol, count_macro in TABLES:
        fields, returns = parse_header(text, struct)
        if not fields:
            raise SystemExit(f"{header_path}: {struct} not found or empty")
        parsed.append((struct, symbol, count_macro, fields, returns))

    counts = ", ".join("%s %d" % (s, len(f)) for s, _, _, f, _ in parsed)

    out: list[str] = [BANNER.format(wdk=wdk_label, counts=counts, minor=minor)]
    out.append("")
    out.append("/* clang-format off */")
    for _, _, count_macro, fields, _ in parsed:
        out.append("#define %s %du" % (count_macro, len(fields)))
    out.append("")
    out.append("#if defined(__clang__)")
    out.append("#pragma clang diagnostic push")
    out.append('#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"')
    out.append("#endif")

    for struct, symbol, _, fields, returns in parsed:
        out.append("")
        out.append("static void")
        out.append("%s(%s *pFuncs)" % (symbol, struct))
        out.append("{")

        width = max(len(name) for _, name in fields)
        for pfn, name in fields:
            ret = returns.get(pfn)
            if ret is None:
                raise SystemExit(
                    f"{pfn}: no `typedef <ret> ( APIENTRY* {pfn} )` found"
                )
            trap = TRAPS.get(ret)
            if trap is None:
                raise SystemExit(
                    f"{pfn}: unhandled return type {ret!r}; add it to TRAPS with "
                    "a matching trap in aurora_trap.c rather than guessing"
                )
            sym = trap[0]
            if is_destroy(name):
                if ret not in ("VOID", "void"):
                    raise SystemExit(
                        f"{name}: destructor with non-void return {ret!r}; "
                        "AuroraUmdTrapDestroyVoid cannot stand in for it"
                    )
                sym = "AuroraUmdTrapDestroyVoid"
            out.append("    pFuncs->%-*s = (%s)%s;" % (width, name, pfn, sym))
        out.append("}")

        # Create/destroy pairing check.  A silent destructor is correct only
        # while its constructor is also a trap; implementing the constructor
        # without the destructor turns "nothing to free" into a leak.  Emitted
        # from the header so the pair list cannot drift from the struct.
        names = {n for _, n in fields}
        pairs = sorted(
            (c, destroy_partner(c)) for c in names
            if c.startswith("pfnCreate") and destroy_partner(c) in names
        )
        out.append("")
        out.append("/* Pairs derived from %s: %d create/destroy pairs.  Entries"
                   % (struct, len(pairs)))
        out.append(" * with no exact partner are excluded deliberately:")
        out.append(" *   pfnDestroyShader   -- serves several pfnCreate*Shader")
        out.append(" *                         entries, so the rule needs the")
        out.append(" *                         shader path's own bookkeeping;")
        out.append(" *   pfnDestroyDevice   -- its constructor is on the ADAPTER")
        out.append(" *                         table, not this one. */")
        out.append("static bool")
        out.append("%s(const %s *pFuncs)" % (symbol.replace("FillDeviceFuncTraps",
                                                            "CheckDestroyPairing"),
                                             struct))
        out.append("{")
        out.append("    bool ok = true;")
        out.append("")
        for c, d in pairs:
            out.append("    if ((const void *)pFuncs->%s != (const void *)AuroraUmdTrapVoid &&" % c)
            out.append("        (const void *)pFuncs->%s != (const void *)AuroraUmdTrapHresult &&" % c)
            out.append("        (const void *)pFuncs->%s == (const void *)AuroraUmdTrapDestroyVoid)" % d)
            out.append("        ok = false; /* %s implemented, %s still a stub */" % (c, d))
        out.append("")
        out.append("    return ok;")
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
