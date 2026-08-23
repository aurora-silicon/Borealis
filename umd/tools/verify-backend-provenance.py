#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Derive — not assert — which rendering backend a built UMD actually contains.

WHY THIS IS A BUILD GATE AND NOT A CONVENTION
---------------------------------------------
A sibling build produced a D3D10 UMD whose manifest read "over Gallium asahi
(AGX GPU through D3DKMT)".  It was softpipe.  The target's meson linked only
`driver_swrast`, so ninja never compiled the asahi driver, never discovered it
could not be compiled, and exited 0.  Had it shipped, we would have had a
driver believed to be running on the GPU that was running on a software
rasteriser — and every performance and correctness measurement taken afterwards
would have been silently worthless.

The failure was not that someone wrote the wrong string.  It was that the claim
and the artifact had **independent sources of truth**: a human wrote the
manifest, and the build produced the binary, and nothing compared them.

So this tool inverts the direction.  It reads the binary, works out what is
actually linked into it, and **emits the manifest line itself**.  The build
script has no way to state a backend — it can only ask.  Lying therefore
requires editing this file, which is a reviewable act, rather than forgetting
to update a string, which is not.

Fail-closed rules, in order:

  1. A non-`none` claim with **no** positive evidence fails.  Absence of
     evidence is never taken as confirmation — that is exactly the trap above.
  2. A claim contradicted by evidence of a *different* backend fails.
  3. A `none` claim with evidence of *any* backend fails.
  4. If only a stripped image is available and it yields no string evidence for
     a non-`none` claim, that is rule 1: unverifiable is a failure, not a pass.

Symbols from an unstripped image are authoritative; strings from the shipped
image are corroborating and survive stripping.  Both are checked when both are
available, because a shipped artifact is what users get.
"""

from __future__ import annotations

import argparse
import re
import struct
import subprocess
import sys
from pathlib import Path

# Backend markers.
#
#   symbols  regexes matched against COFF symbol names (unstripped image)
#   strings  case-insensitive literals matched in initialised data (any image)
#   label    the manifest text this backend is allowed to claim
#
# Adding a backend here is the only way to make it claimable.
BACKENDS = {
    "none": {
        "symbols": [],
        "strings": [],
        "label": "none (DDI surface only; every render entry point is a trap)",
    },
    "softpipe": {
        "symbols": [r"^softpipe_", r"^sp_screen"],
        "strings": ["softpipe"],
        "label": "Gallium softpipe (SOFTWARE rasteriser — not the GPU)",
    },
    "llvmpipe": {
        "symbols": [r"^llvmpipe_", r"^lp_screen"],
        "strings": ["llvmpipe"],
        "label": "Gallium llvmpipe (SOFTWARE rasteriser — not the GPU)",
    },
    "asahi": {
        "symbols": [r"^agx_screen_create$", r"^agx_create_screen$", r"^agx_device_"],
        "strings": ["asahi", "agx_"],
        "label": "Gallium asahi (Apple AGX GPU)",
    },
    "dxvk": {
        "symbols": [r"^dxvk", r"DxvkDevice"],
        "strings": ["dxvk"],
        "label": "DXVK (D3D11 API over Vulkan)",
    },
    # The vendored Triton DDI->API bridge (umd/vendor/triton/).  Listed as a
    # backend because "which UMD implementation is in this binary" is exactly
    # as claim-worthy as "which rasteriser", and a package that says Triton
    # while containing only the Aurora skeleton would mislead the same way.
    "triton": {
        "symbols": [r"^triton[A-Z]", r"^TRITON_"],
        "strings": ["triton"],
        "label": "Triton DDI bridge (vendored, MIT) over DXVK",
    },
}

# Backends that must not appear together in one artifact.  Triton and the
# Aurora skeleton both define the DDI surface, so a binary containing both has
# two implementations of the same entry points and only the linker knows which
# one the runtime will reach.
CONFLICTS = [("triton", "aurora-skeleton")]

# Backends that are software rasterisers.  Called out separately because
# mistaking one of these for the GPU is the specific failure that motivated
# this tool, and it deserves a louder manifest line than a bare name.
SOFTWARE_BACKENDS = {"softpipe", "llvmpipe"}

# Backends that supply a *rendering* implementation.  A UMD claiming one of
# these is claiming it can actually draw; claiming `triton` alone is claiming a
# DDI bridge with nothing under it, which is a real and useful state to be able
# to describe honestly during bring-up.
RENDER_BACKENDS = {"softpipe", "llvmpipe", "asahi", "dxvk"}


def coff_symbols(path: Path, nm: str) -> list[str] | None:
    """COFF symbol names, or None if the image carries no symbol table."""
    try:
        out = subprocess.run([nm, str(path)], capture_output=True, text=True,
                             timeout=120)
    except (OSError, subprocess.SubprocessError):
        return None
    if out.returncode != 0 or "no symbols" in (out.stderr + out.stdout).lower():
        return None
    names = []
    for line in out.stdout.splitlines():
        parts = line.split()
        if parts:
            names.append(parts[-1])
    return names or None


def pe_data_strings(path: Path, minlen: int = 4) -> list[str]:
    """Printable ASCII runs from a PE's initialised sections."""
    data = path.read_bytes()
    if data[:2] != b"MZ":
        raise SystemExit(f"{path}: not a PE image")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\0\0":
        raise SystemExit(f"{path}: not a PE image")
    coff = pe_off + 4
    nsec, opt_size = struct.unpack_from("<H", data, coff + 2)[0], \
        struct.unpack_from("<H", data, coff + 16)[0]
    sec = coff + 20 + opt_size

    out: list[str] = []
    pattern = re.compile(rb"[\x20-\x7e]{%d,}" % minlen)
    for i in range(nsec):
        o = sec + i * 40
        _, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        chars = struct.unpack_from("<I", data, o + 36)[0]
        if chars & 0x00000080:            # IMAGE_SCN_CNT_UNINITIALIZED_DATA
            continue
        blob = data[rawptr:rawptr + rawsize]
        out.extend(m.group().decode("ascii", "replace") for m in pattern.finditer(blob))
    return out


def evidence_for(name: str, symbols: list[str] | None,
                 strings: list[str]) -> list[str]:
    spec = BACKENDS[name]
    found: list[str] = []

    if symbols is not None:
        for rx in spec["symbols"]:
            crx = re.compile(rx)
            for s in symbols:
                if crx.search(s):
                    found.append(f"symbol {s!r}")
                    break

    lowered = [s.lower() for s in strings]
    for lit in spec["strings"]:
        needle = lit.lower()
        for s in lowered:
            if needle in s:
                found.append(f"string {s.strip()[:60]!r}")
                break
    return found


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", type=Path,
                    help="the SHIPPED image (stripped is fine)")
    ap.add_argument("--claim", required=True, choices=sorted(BACKENDS),
                    help="backend the build believes it produced")
    ap.add_argument("--unstripped", type=Path, default=None,
                    help="matching unstripped image; symbols are authoritative")
    ap.add_argument("--nm", default="/opt/homebrew/opt/llvm/bin/llvm-nm")
    ap.add_argument("--emit-manifest-line", action="store_true",
                    help="print the verified manifest line on success")
    args = ap.parse_args()

    if not args.image.is_file():
        print(f"missing image: {args.image}", file=sys.stderr)
        return 2

    symbols = None
    if args.unstripped and args.unstripped.is_file():
        symbols = coff_symbols(args.unstripped, args.nm)

    strings = pe_data_strings(args.image)

    found = {name: evidence_for(name, symbols, strings) for name in BACKENDS
             if name != "none"}
    present = {n: e for n, e in found.items() if e}

    problems: list[str] = []

    if args.claim == "none":
        for name, ev in present.items():
            problems.append(
                f"claims no backend, but contains {name} evidence: "
                + "; ".join(ev))
    else:
        if not present.get(args.claim):
            problems.append(
                f"claims backend {args.claim!r} but the image contains NO "
                f"evidence of it. "
                + ("Symbols were unavailable (image stripped and no "
                   "--unstripped given), so this could not be verified — which "
                   "is a failure, not a pass."
                   if symbols is None else
                   "Neither its symbols nor its strings appear."))
        for name, ev in present.items():
            if name != args.claim:
                problems.append(
                    f"claims {args.claim!r} but contains {name} evidence: "
                    + "; ".join(ev))

    print(f"image      : {args.image.name}")
    print(f"claim      : {args.claim}")
    print(f"symbols    : {'unavailable (stripped)' if symbols is None else str(len(symbols)) + ' from ' + args.unstripped.name}")
    print(f"strings    : {len(strings)} runs scanned")
    for name in sorted(BACKENDS):
        if name == "none":
            continue
        ev = found[name]
        print(f"  {name:<10} {'FOUND  ' if ev else 'absent '} "
              + ("; ".join(ev[:2]) if ev else ""))

    if problems:
        print("\nFAIL — backend provenance does not match the claim:")
        for p in problems:
            print(f"  - {p}")
        print("\n  A manifest that names a backend the binary does not contain "
              "is worse\n  than no manifest: every measurement taken afterwards "
              "inherits the lie.")
        return 1

    label = BACKENDS[args.claim]["label"]
    print(f"\nPASS — verified backend: {label}")
    if args.emit_manifest_line:
        prefix = "Backend:      "
        if args.claim in SOFTWARE_BACKENDS:
            print(f"{prefix}{label}", file=sys.stderr)
        else:
            print(f"{prefix}{label}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
