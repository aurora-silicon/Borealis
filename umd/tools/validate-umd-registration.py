#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate a driver INF's UserModeDriverName registration.

UMD loading is two independent steps (umd/README.md §1.6.1). Step 1 resolves
the *file* from a REG_MULTI_SZ whose entry *position* is the KMTUMDVERSION
index (d3dkmthk.h:1830-1839: DX9=0, DX10=1, DX11=2, DX12=3). Getting step 1
wrong means the driver is never loaded, and **nothing reports an error** --
from the runtime's point of view the adapter simply has no UMD.

The failure this checker exists for
----------------------------------
REG_MULTI_SZ is a run of NUL-terminated strings ended by an *empty* string. So
an empty entry used to "skip" an index does not skip it -- it terminates the
whole value there. An INF line like

    HKR,, UserModeDriverName, %REG_MULTI_SZ%, "", "Foo.dll", "Foo.dll"

registers **nothing at all**: the leading "" ends the value before index 1 is
reached. It looks entirely reasonable in the INF and in regedit, and the only
symptom is an adapter that never binds a UMD.

Every index up to and including the highest one you register must therefore
hold a non-empty name.

Usage:
    validate-umd-registration.py INF [--driver NAME] [--indices dx10,dx11]
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

INDEX_NAMES = {"dx9": 0, "dx10": 1, "dx11": 2, "dx12": 3}
INDEX_LABELS = {v: k.upper() for k, v in INDEX_NAMES.items()}

# HKR,, ValueName, %REG_MULTI_SZ%, "a", "b", ...
ADDREG = re.compile(
    r"""^\s*HKR\s*,[^,]*,\s*(?P<value>UserModeDriverName(?:Wow)?)\s*,\s*
        (?P<flags>[^,]*)\s*,\s*(?P<data>.*?)\s*$""",
    re.IGNORECASE | re.VERBOSE,
)


def split_entries(data: str) -> list[str] | None:
    """Split an INF value list into its quoted strings."""
    out: list[str] = []
    i = 0
    while i < len(data):
        c = data[i]
        if c in " \t,":
            i += 1
            continue
        if c == ";":
            break                      # trailing comment
        if c != '"':
            return None                # unquoted token: not a form we check
        j = data.find('"', i + 1)
        if j < 0:
            return None
        out.append(data[i + 1:j])
        i = j + 1
    return out


def check_value(label: str, entries: list[str], driver: str,
                indices: list[int]) -> list[str]:
    problems: list[str] = []
    highest = max(indices)

    # The truncation rule, checked first because every other finding is
    # meaningless if the value ends early.
    for i, entry in enumerate(entries):
        if entry == "":
            if i <= highest:
                problems.append(
                    f"{label}: entry {i} is empty, which TERMINATES the "
                    f"REG_MULTI_SZ. Indices {i}..{highest} are not registered "
                    f"at all -- including "
                    + ", ".join(
                        INDEX_LABELS.get(x, str(x)) for x in indices if x >= i
                    )
                    + ". Every slot up to the highest registered index must "
                    "hold a non-empty name."
                )
            break

    effective = []
    for entry in entries:
        if entry == "":
            break
        effective.append(entry)

    if len(effective) <= highest:
        problems.append(
            f"{label}: only {len(effective)} effective entr"
            f"{'y' if len(effective) == 1 else 'ies'}, but index {highest} "
            f"({INDEX_LABELS.get(highest, highest)}) must be present."
        )

    for idx in indices:
        if idx < len(effective):
            if effective[idx].lower() != driver.lower():
                problems.append(
                    f"{label}: index {idx} ({INDEX_LABELS.get(idx, idx)}) is "
                    f"{effective[idx]!r}, expected {driver!r}."
                )

    return problems


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("inf", type=Path)
    ap.add_argument("--driver", default="AuroraD3D11.dll",
                    help="UMD file name expected in UserModeDriverName "
                         "(the ARM64X image)")
    ap.add_argument("--driver-wow", default=None,
                    help="UMD file name expected in UserModeDriverNameWow "
                         "(the x86 PE32 image). Defaults to --driver, which is "
                         "correct only on x86/x64 hosts; on ARM64 the two must "
                         "differ because a native ARM64 image cannot load into "
                         "an emulated 32-bit process.")
    ap.add_argument("--indices", default="dx10,dx11",
                    help="comma-separated KMTUMDVERSION names (default dx10,dx11)")
    args = ap.parse_args()

    try:
        indices = sorted(INDEX_NAMES[n.strip().lower()]
                         for n in args.indices.split(","))
    except KeyError as exc:
        print(f"unknown index {exc}", file=sys.stderr)
        return 2
    if not indices:
        print("no indices requested", file=sys.stderr)
        return 2

    if not args.inf.is_file():
        print(f"missing INF: {args.inf}", file=sys.stderr)
        return 2

    text = args.inf.read_text(encoding="utf-8", errors="replace")

    found = 0
    problems: list[str] = []
    seen_values: dict[str, list[str]] = {}
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith(";"):
            continue
        m = ADDREG.match(line)
        if not m:
            continue
        found += 1
        label = m.group("value")
        entries = split_entries(m.group("data"))
        if entries is None:
            problems.append(f"{label}: value list is not a plain quoted list; "
                            "not checked")
            continue
        expected = (args.driver_wow or args.driver) \
            if label.lower().endswith("wow") else args.driver
        shown = ", ".join(repr(e) for e in entries)
        print(f"  {label}: {len(entries)} listed entr"
              f"{'y' if len(entries) == 1 else 'ies'}: [{shown}]")
        problems.extend(check_value(label, entries, expected, indices))
        seen_values[label.lower()] = [e for e in entries if e != ""][:1]

    print()
    if found == 0:
        print(f"FAIL {args.inf.name}: no UserModeDriverName AddReg line found. "
              "Without one the adapter registers no UMD at any index.")
        return 1

    # An ARM64 package cannot serve x86 clients from the native image.
    native = seen_values.get("usermodedrivername")
    wow = seen_values.get("usermodedrivernamewow")
    if args.driver_wow is not None and native and wow and native == wow:
        problems.append(
            "UserModeDriverName and UserModeDriverNameWow name the same file "
            f"({native[0]!r}). A native ARM64 image cannot be loaded into an "
            "emulated 32-bit process, so the Wow value needs a separate x86 "
            "PE32 UMD."
        )

    if problems:
        print(f"FAIL {args.inf.name}:")
        for p in problems:
            print(f"  - {p}")
        print()
        print("  Correct form for DX10+DX11 (index 0 occupied, not empty):")
        print(f'    HKR,, UserModeDriverName,    %REG_MULTI_SZ%, '
              f'"{args.driver}", "{args.driver}", "{args.driver}"')
        return 1

    print(f"PASS {args.inf.name}: UMD registered at "
          + ", ".join(INDEX_LABELS.get(i, str(i)) for i in indices)
          + f" as {args.driver}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
