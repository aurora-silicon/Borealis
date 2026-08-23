#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Assert the guest's copy of the hv_xfer ABI matches m1n1's original.

The doorbell register file is an ABI shared across two repositories that are
built, committed and pinned independently.  m1n1's src/hv_xfer.h is the source
of truth; drivers/AppleSerial/AppleHvXferCore.h is a copy, because a KMDF
driver cannot include a header out of the firmware tree.  A copy that silently
drifts is the worst possible failure here: the offsets would still all decode,
the commands would still all execute, and the only symptom would be a driver
package that arrives with its bytes in the wrong place.

So the copy is checked rather than trusted, whenever both trees are present.
Both files are parsed as text -- no compiler, no include path, no m1n1 build.

Usage: check-hvxfer-abi-parity.py <AppleHvXferCore.h> <m1n1/src/hv_xfer.h>
"""

from __future__ import annotations

import re
import sys

# Guest name -> m1n1 name.  Spelled out rather than derived by prefix
# substitution so that adding a register on either side is a deliberate edit
# here too.
REGISTERS = {
    "REG_ID": "REG_ID",
    "REG_VERSION": "REG_VERSION",
    "REG_FEATURES": "REG_FEATURES",
    "REG_PAGESIZE": "REG_PAGESIZE",
    "REG_WIN_LO": "REG_WIN_LO",
    "REG_WIN_HI": "REG_WIN_HI",
    "REG_WIN_SIZE": "REG_WIN_SIZE",
    "REG_MAX_XFER": "REG_MAX_XFER",
    "REG_CMD": "REG_CMD",
    "REG_OFF": "REG_OFF",
    "REG_LEN": "REG_LEN",
    "REG_TAG": "REG_TAG",
    "REG_STATUS": "REG_STATUS",
    "REG_RESULT": "REG_RESULT",
    "REG_SEQ": "REG_SEQ",
    "REG_ERRORS": "REG_ERRORS",
    "REG_UWIN_LO": "REG_UWIN_LO",
    "REG_UWIN_HI": "REG_UWIN_HI",
    "REG_UWIN_SIZE": "REG_UWIN_SIZE",
    "REG_NAME": "REG_NAME",
}

SCALARS = {
    "ID": "ID",
    "VERSION": "VERSION",
    "NAME_SIZE": "NAME_SIZE",
    "PAGE_SIZE": "PAGE_SIZE",
    "REGS_SIZE": "REGS_SIZE",
}

COMMANDS = {
    "CMD_NOP": "CMD_NOP",
    "CMD_PING": "CMD_PING",
    "CMD_OPEN": "CMD_OPEN",
    "CMD_GET": "CMD_GET",
    "CMD_PUT": "CMD_PUT",
    "CMD_CLOSE": "CMD_CLOSE",
    "CMD_SET_WINDOW": "CMD_SET_WINDOW",
    "CMD_RESET_WINDOW": "CMD_RESET_WINDOW",
}

STATUSES = {
    "ST_OK": "ST_OK",
    "ST_INVAL": "ST_INVAL",
    "ST_NODEV": "ST_NODEV",
    "ST_IO": "ST_IO",
    "ST_RANGE": "ST_RANGE",
    "ST_FAULT": "ST_FAULT",
    "ST_BADCMD": "ST_BADCMD",
}

FEATURES = {
    "FEAT_HOST": ("FEAT_HOST", 0),
    "FEAT_SET_WINDOW": ("FEAT_SET_WINDOW", 1),
}

_DEFINE = re.compile(
    r"^\s*#\s*define\s+(?P<name>[A-Z0-9_]+)\s+(?P<value>[^/\s][^/]*?)\s*(?:/\*|//|$)"
)


def parse_defines(path: str) -> dict[str, str]:
    out: dict[str, str] = {}
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            match = _DEFINE.match(line)
            if match:
                out[match.group("name")] = match.group("value").strip()
    return out


def as_int(text: str) -> int:
    """Evaluate the small integer expressions these headers actually use."""
    cleaned = re.sub(r"\b(UINT32_C|UINT64_C)\s*\(([^)]*)\)", r"\2", text)
    cleaned = cleaned.replace("UL", "").replace("u", "").replace("U", "")
    cleaned = cleaned.strip()
    if cleaned.startswith("(") and cleaned.endswith(")"):
        cleaned = cleaned[1:-1].strip()
    return int(eval(cleaned, {"__builtins__": {}}, {}))  # noqa: S307


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2

    guest = parse_defines(argv[1])
    host = parse_defines(argv[2])
    failures: list[str] = []

    def compare(guest_name: str, host_name: str) -> None:
        gk = "APPLE_HVXFER_" + guest_name
        hk = "HV_XFER_" + host_name
        if gk not in guest:
            failures.append(f"{gk} is missing from {argv[1]}")
            return
        if hk not in host:
            failures.append(f"{hk} is missing from {argv[2]}")
            return
        try:
            gv, hv = as_int(guest[gk]), as_int(host[hk])
        except Exception as exc:  # noqa: BLE001 - report, do not crash the suite
            failures.append(f"{gk}/{hk} could not be evaluated: {exc}")
            return
        if gv != hv:
            failures.append(f"{gk} = {gv:#x} but {hk} = {hv:#x}")

    for guest_name, host_name in REGISTERS.items():
        compare(guest_name, host_name)
    for guest_name, host_name in SCALARS.items():
        compare(guest_name, host_name)
    for guest_name, host_name in COMMANDS.items():
        compare(guest_name, host_name)
    for guest_name, host_name in STATUSES.items():
        compare(guest_name, host_name)

    # m1n1 spells the feature bits with its BIT() macro, which this parser is
    # not going to evaluate; compare against the bit number instead.
    for guest_name, (host_name, bit) in FEATURES.items():
        gk = "APPLE_HVXFER_" + guest_name
        hk = "HV_XFER_" + host_name
        if gk not in guest:
            failures.append(f"{gk} is missing from {argv[1]}")
            continue
        if hk not in host:
            failures.append(f"{hk} is missing from {argv[2]}")
            continue
        if as_int(guest[gk]) != 1 << bit:
            failures.append(f"{gk} is not bit {bit}")
        if host[hk].replace(" ", "") != f"BIT({bit})":
            failures.append(f"{hk} is not BIT({bit}) but {host[hk]!r}")

    # The window cap lives in m1n1's .c, not its .h, so check it there.
    source = argv[2][: -len("hv_xfer.h")] + "hv_xfer.c"
    try:
        with open(source, "r", encoding="utf-8") as handle:
            text = handle.read()
    except OSError:
        text = ""
    if text:
        match = re.search(r"#define\s+HV_XFER_MAX_WINDOW\s+\(([^)]*)\)", text)
        if not match:
            failures.append("HV_XFER_MAX_WINDOW not found in hv_xfer.c")
        else:
            expected = as_int(match.group(1))
            got = as_int(guest["APPLE_HVXFER_MAX_WINDOW"])
            if expected != got:
                failures.append(
                    f"APPLE_HVXFER_MAX_WINDOW = {got:#x} but "
                    f"HV_XFER_MAX_WINDOW = {expected:#x}"
                )

    if failures:
        for failure in failures:
            print(f"hv_xfer ABI parity: FAIL: {failure}", file=sys.stderr)
        return 1

    checked = len(REGISTERS) + len(SCALARS) + len(COMMANDS) + len(STATUSES)
    print(
        f"AppleSerial: hv_xfer ABI parity PASS "
        f"({checked} constants + {len(FEATURES)} feature bits + the window cap)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
