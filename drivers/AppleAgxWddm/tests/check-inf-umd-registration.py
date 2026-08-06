#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Gate the UMD registration in AppleAgxWddm.inx.

WHY THIS EXISTS
---------------
Two real bugs have shipped in this one INF stanza. Both were silent, and both
were found by review rather than by any tool. This file is the tool.

BUG 1 -- REG_MULTI_SZ truncation.
`UserModeDriverName` is a REG_MULTI_SZ whose *position* encodes the
KMTUMDVERSION index (DX9=0, DX10=1, DX11=2, DX12=3). REG_MULTI_SZ is
**terminated by an empty string**, so an entry written as

    HKR,, UserModeDriverName, %REG_MULTI_SZ%, "", "Aurora.dll", "Aurora.dll"

intending "skip index 0" does not skip anything -- it terminates the value and
registers NOTHING. No tool raises an error and it looks correct in regedit.

BUG 2 -- native and WOW naming the same binary.
`UserModeDriverName` is loaded by native ARM64 apps; `UserModeDriverNameWow` is
loaded by 32-bit x86 emulated apps. An ARM64X image is PE32+ and has no 32-bit
view, so a native DLL can NEVER satisfy an emulated app. Naming the same file in
both leaves every emulated app without a UMD -- and again, silently.

Both are structurally invalid data that is syntactically fine, which is exactly
the class of defect the _Static_assert discipline in core/ catches for C. This
is the INF-side equivalent.
"""

import re
import sys
from pathlib import Path

NATIVE_DLL = "AuroraD3D11.dll"
WOW_DLL = "AuroraD3D11_x86.dll"

# Both values must carry the same number of entries: they are parallel index
# spaces, and a mismatch means one runtime version silently has no WOW driver.
# Three = DX9, DX10, DX11. There is no D3D12 UMD.
EXPECTED_ENTRY_COUNT = 3

KEYS = {
    "UserModeDriverName": NATIVE_DLL,
    "UserModeDriverNameWow": WOW_DLL,
}


def fail(msg: str) -> None:
    print(f"inf-umd-registration: FAIL: {msg}")
    sys.exit(1)


def parse_entries(text: str, key: str) -> list:
    pattern = re.compile(
        r"^\s*HKR\s*,\s*,\s*" + key + r"\s*,\s*%REG_MULTI_SZ%\s*,(.*)$",
        re.MULTILINE,
    )
    matches = list(pattern.finditer(text))
    if not matches:
        fail(f"no {key} REG_MULTI_SZ directive found")
    if len(matches) > 1:
        fail(f"{key} declared {len(matches)} times; exactly one is required")

    raw = matches[0].group(1).strip()
    # Accept both the quoted form and the bare %13%\Name.dll form.
    return [e.strip().strip('"') for e in raw.split(",")]


def main() -> None:
    # Default target is the source .inx. `--inf PATH` re-runs the same gate
    # against a generated .inf, so a stamp substitution cannot quietly break
    # the UMD registration or re-enable the start mode.
    if "--inf" in sys.argv:
        inf = Path(sys.argv[sys.argv.index("--inf") + 1])
    else:
        inf = Path(__file__).resolve().parent.parent / "AppleAgxWddm.inx"
    if not inf.is_file():
        fail(f"{inf} not found")
    text = inf.read_text(encoding="utf-8")

    checks = 0
    parsed = {}

    for key, expected_dll in KEYS.items():
        entries = parse_entries(text, key)
        parsed[key] = entries

        # BUG 1.
        for index, entry in enumerate(entries):
            if entry == "":
                fail(
                    f"{key} entry at index {index} is an empty string. "
                    "REG_MULTI_SZ is terminated by an empty string, so this "
                    "silently truncates the value and registers nothing from "
                    "this point on. Name a real file at every index."
                )
        checks += 1

        if len(entries) != EXPECTED_ENTRY_COUNT:
            fail(
                f"{key} has {len(entries)} entries, expected "
                f"{EXPECTED_ENTRY_COUNT} (DX9, DX10, DX11)"
            )
        checks += 1

        for index, entry in enumerate(entries):
            # The prior art uses a full dirid path rather than a bare filename;
            # a bare name resolves against a directory we do not control.
            if not entry.startswith("%13%\\"):
                fail(
                    f"{key} index {index} is {entry!r}; it must be a full "
                    "%13%\\ DriverStore path, not a bare filename"
                )
            if entry != f"%13%\\{expected_dll}":
                fail(
                    f"{key} index {index} is {entry!r}, expected "
                    f"'%13%\\{expected_dll}'"
                )
            checks += 1

    # Both values must describe the same number of runtime indices, or one
    # runtime version silently has no WOW driver.
    if len(parsed["UserModeDriverName"]) != len(parsed["UserModeDriverNameWow"]):
        fail("UserModeDriverName and UserModeDriverNameWow have different lengths")
    checks += 1

    # BUG 2 -- the check that matters most, stated as its own rule so it cannot
    # be satisfied by accident.
    overlap = set(parsed["UserModeDriverName"]) & set(parsed["UserModeDriverNameWow"])
    if overlap:
        fail(
            "UserModeDriverName and UserModeDriverNameWow both name "
            f"{sorted(overlap)!r}. They must be DIFFERENT binaries: an ARM64X "
            "image is PE32+ with no 32-bit view, so a native DLL can never be "
            "loaded by an emulated x86 application. Naming the same file leaves "
            "every emulated app without a UMD, silently."
        )
    checks += 1

    # Every named binary must be a catalogued package member, or
    # UserModeDriverName points outside the driver store and INF validation
    # fails at install time.
    for dll in (NATIVE_DLL, WOW_DLL):
        if not re.search(r"^\s*" + re.escape(dll) + r"\s*,,,0\s*$", text, re.MULTILINE):
            fail(f"{dll} is named in the registry but never CopyFiles'd")
        checks += 1
        if not re.search(
            r"^\s*" + re.escape(dll) + r"\s*=\s*1\s*,", text, re.MULTILINE
        ):
            fail(f"{dll} is not listed in [SourceDisksFiles]")
        checks += 1

    # The start mode must ship disabled. An adapter that starts but cannot
    # render is still an adapter the OS can try to use, so caps-probe mode is a
    # per-boot manual action and never a packaged default.
    m = re.search(
        r"^\s*HKR\s*,\s*,\s*AgxwStartMode\s*,\s*%REG_DWORD%\s*,\s*(\S+)\s*$",
        text,
        re.MULTILINE,
    )
    if not m:
        fail("AgxwStartMode is not declared; it must be present and 0")
    if m.group(1).strip() not in ("0", "0x0", "0x00000000"):
        fail(
            f"AgxwStartMode ships as {m.group(1)!r}; it MUST ship as 0. "
            "Caps-probe mode is set by hand per boot, never packaged on."
        )
    checks += 1

    print(f"inf-umd-registration: OK ({checks} checks)")


if __name__ == "__main__":
    main()
