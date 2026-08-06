#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Gate the UMD registration in AppleAgxWddm.inx.

WHY THIS EXISTS
---------------
`UserModeDriverName` is a REG_MULTI_SZ whose *position* encodes the
KMTUMDVERSION index (DX9=0, DX10=1, DX11=2, DX12=3). REG_MULTI_SZ is
**terminated by an empty string**, so an entry written as

    HKR,, UserModeDriverName, %REG_MULTI_SZ%, "", "Aurora.dll", "Aurora.dll"

intending "skip index 0" does not skip anything -- it terminates the value and
registers NOTHING. No tool raises an error, it looks correct in regedit, and the
only symptom is a UMD that is never loaded. That bug shipped in this INF and was
caught by review, not by a machine.

This check is the machine. It is the INF-side equivalent of the _Static_assert
discipline used throughout core/: structurally invalid data that is
syntactically fine should fail the build, not the driver.

It also pins the DLL name, which must match three independent things: this
INF's CopyFiles, `UserModeDriverName`, and Mesa's
`-Dgallium-d3d10-dll-name=AuroraD3D11`.
"""

import re
import sys
from pathlib import Path

UMD_DLL = "AuroraD3D11.dll"
# Must equal popcount-relevant content of AGXW_UMD_REGISTERED_INDEX_MASK's span
# in core/agxw_contract.h: indices 0..2 are populated, index 3 (DX12) is absent.
EXPECTED_ENTRY_COUNT = 3

KEYS = ("UserModeDriverName", "UserModeDriverNameWow")


def fail(msg: str) -> None:
    print(f"inf-umd-registration: FAIL: {msg}")
    sys.exit(1)


def main() -> None:
    inf = Path(__file__).resolve().parent.parent / "AppleAgxWddm.inx"
    if not inf.is_file():
        fail(f"{inf} not found")
    text = inf.read_text(encoding="utf-8")

    checks = 0
    for key in KEYS:
        # Match the directive line, ignoring commented-out examples.
        pattern = re.compile(
            r"^\s*HKR\s*,\s*,\s*" + key + r"\s*,\s*%REG_MULTI_SZ%\s*,(.*)$",
            re.MULTILINE,
        )
        matches = [m for m in pattern.finditer(text)]
        if not matches:
            fail(f"no {key} REG_MULTI_SZ directive found")
        if len(matches) > 1:
            fail(f"{key} declared {len(matches)} times; exactly one is required")

        raw = matches[0].group(1)
        entries = re.findall(r'"([^"]*)"', raw)
        if not entries:
            fail(f"{key} has no quoted entries")

        # The bug this file exists to catch.
        for index, entry in enumerate(entries):
            if entry == "":
                fail(
                    f"{key} entry at index {index} is an empty string. "
                    "REG_MULTI_SZ is terminated by an empty string, so this "
                    "silently truncates the value and registers nothing from "
                    "this point on. Name a real DLL at every index."
                )
        checks += 1

        if len(entries) != EXPECTED_ENTRY_COUNT:
            fail(
                f"{key} has {len(entries)} entries, expected "
                f"{EXPECTED_ENTRY_COUNT} (DX9, DX10, DX11)"
            )
        checks += 1

        for index, entry in enumerate(entries):
            if entry != UMD_DLL:
                fail(
                    f"{key} index {index} is {entry!r}, expected {UMD_DLL!r}. "
                    "This name must match Mesa's -Dgallium-d3d10-dll-name "
                    "and the CopyFiles entry exactly."
                )
            checks += 1

    # The DLL must actually be copied, or UserModeDriverName points at a file
    # that is not in the driver store and the package fails INF validation.
    if not re.search(r"^\s*" + re.escape(UMD_DLL) + r"\s*$", text, re.MULTILINE):
        fail(f"{UMD_DLL} is named in UserModeDriverName but never CopyFiles'd")
    checks += 1

    if not re.search(r"^\s*" + re.escape(UMD_DLL) + r"\s*=\s*1\s*,", text, re.MULTILINE):
        fail(f"{UMD_DLL} is not listed in [SourceDisksFiles]")
    checks += 1

    print(f"inf-umd-registration: OK ({checks} checks)")


if __name__ == "__main__":
    main()
