#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Prove that every published GSIV on this machine is safe to publish.
#
# WHY THIS EXISTS
# ---------------
# A published GSIV that collides with something else does not fail loudly. It
# hands one device's interrupt to another, and on this machine one of the three
# aliases is the boot USB controller (published 37 -> AIC 1274). The failure
# mode is a machine that will not boot and a physical power cycle. One boot was
# already lost on 2026-07-30 to a publication-related bugcheck.
#
# ntasi_aic2_t6020_aliases_are_wellformed() checks everything that is knowable
# from inside the HAL: duplicate published GSIVs, duplicate physical lines, a
# number that means both, the carrier window, and the MSI bank. It cannot check
# the one rule that needs the device tree:
#
#   A published GSIV must not be a real AIC line that some ADT node owns.
#
# Such a line could later be published directly as itself -- lines below 1019
# are legal GSIVs with no alias -- and would then mean two different things.
# That is the project's own criterion; aic2_platform.h justifies its unused
# APCIE candidates with exactly the words "AIC 40 and 41 are unclaimed by any
# ADT node".
#
# This script is what enforces it. It caught a proposed alias on GSIV 44, which
# is owned by /arm-io/i2c0/hpmBusManager.
#
# No hardware is touched: it parses an already-captured ADT with m1n1's ADT
# module, exactly like tools/verify-j414s-av-adt.py.
#
# Usage: tools/verify-j414s-gsiv-allocation.py path/to/adt.bin

from __future__ import annotations

import os
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]

WORKSPACE = REPO.parent

# From drivers/AppleAic/aic2_platform.h. Re-declared rather than parsed so this
# script is an independent second opinion, with a cross-check below.
CARRIER_MIN = 32
CARRIER_MAX = 1024
NR_IRQ = 1961
MSI_FIRST = 1672
MSI_LAST = 1704

# The aliases actually emitted today, for the m2-pro profile.
SHIPPED_ALIASES = [
    (37, 1274, "XHC1 left / boot USB"),
    (38, 1832, "ANS / NVMe"),
    (39, 1292, "XHC2 right"),
    (47, 1198, "COM0 debug UART"),
]

# Emitted into the "m2-pro-media" CSRT, which the Mu media profile selects.
# The ordinary "m2-pro" CSRT keeps only the four entries above. COM0 is fixed
# because the debug UART is published by every J414s profile. These are live
# allocations, not reservations.
MEDIA_ALIASES = [
    (40, 1218, "admac-sio (IRQ output index 1)"),
    (41, 1211, "mca0 - I/V sense cluster"),
    (42, 1213, "mca2 - jack cluster"),
    (43, 1221, "i2c2 - CS42L84"),
    (45, 1231, "dart-sio"),
]

# Emitted into the "m2-pro-gpu" and "m2-pro-media-gpu" CSRTs, which the Mu GPU
# profiles select. Exactly one entry: the AGX ASC mailbox "recv not empty"
# doorbell, physical AIC line 1146 (/arm-io/gfx-asc interrupts[2]).
#
# PUBLISHED 46, NOT 40. Until 2026-07-31 this was 40, which is also the media
# profile's admac-sio (40 -> 1218), and CSRT.aslc carried a compile-time #error
# making the two features mutually exclusive rather than fixing the clash. The
# GPU alias moved because media's 40..45 block is a shipped, documented
# allocation with pinned CSRT bytes, while the GPU alias had never been booted
# and is not read by AppleAgxGpu at all. Listing it here is what makes the
# duplicate detection in main() see both sets at once.
GPU_ALIASES = [
    (46, 1146, "AGX ASC mailbox (gfx-asc interrupts[2])"),
]

# Real AIC lines below 1019 that the media drivers publish directly, identity
# mapped, with no alias entry and therefore no CSRT change.
IDENTITY_MEDIA_LINES = [
    (569, "isp0 - camera"),
    (631, "admac-aop-audio - internal mic array"),
]


class Failure(Exception):
    pass


def load_claimed_lines(adt_path: Path) -> dict[int, list[str]]:
    """Every AIC line claimed by any node, with the nodes that claim it.

    m1n1's ADTNode.walk_tree() silently yields only part of the tree
    (the source-level contract), so the recursion is hand-rolled over ._children.
    """
    proxyclient = Path(os.environ.get(
        "AURORA_M1N1_PROXYCLIENT", WORKSPACE / "m1n1" / "proxyclient"
    )).expanduser()
    sys.path.insert(0, str(proxyclient))
    from m1n1.adt import load_adt  # noqa: E402

    adt = load_adt(adt_path.read_bytes())
    claimed: dict[int, list[str]] = {}

    def walk(node, path: str) -> None:
        props = node._properties
        if "interrupts" in props:
            value = props["interrupts"]
            try:
                lines = list(value)
            except TypeError:
                lines = [value]
            for line in lines:
                if isinstance(line, int) and 0 <= line < 4096:
                    claimed.setdefault(line, []).append(path)
        for child in node._children:
            walk(child, f"{path}/{child.name}")

    walk(adt, "")
    return claimed


def check_alias(gsiv: int, phys: int, owner: str,
                claimed: dict[int, list[str]], problems: list[str]) -> None:
    if not (CARRIER_MIN <= gsiv < CARRIER_MAX):
        problems.append(
            f"{owner}: published GSIV {gsiv} is outside the carrier window "
            f"[{CARRIER_MIN},{CARRIER_MAX})"
        )
    if phys >= NR_IRQ:
        problems.append(f"{owner}: physical line {phys} exceeds NR_IRQ {NR_IRQ}")
    for name, value in (("published GSIV", gsiv), ("physical line", phys)):
        if MSI_FIRST <= value < MSI_LAST:
            problems.append(
                f"{owner}: {name} {value} falls inside the MSI bank "
                f"[{MSI_FIRST},{MSI_LAST})"
            )
    # THE rule this script exists for.
    if gsiv in claimed:
        problems.append(
            f"{owner}: published GSIV {gsiv} is a real AIC line owned by "
            f"{claimed[gsiv]} -- pick a number no ADT node claims"
        )
    # The physical line should be claimed; if it is not, the alias points at
    # nothing, which is a different bug but still a bug.
    if phys not in claimed:
        problems.append(
            f"{owner}: physical line {phys} is claimed by no ADT node; the "
            f"alias points at an interrupt nothing generates"
        )


def main() -> int:
    configured = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("AURORA_ADT_PATH")
    if not configured:
        print("apple-gsiv: SKIP (set AURORA_ADT_PATH to validate captured hardware)")
        return 0
    adt_path = Path(configured).expanduser()
    if not adt_path.is_file():
        print(f"apple-gsiv: SKIP (no ADT capture at {adt_path})")
        return 0

    claimed = load_claimed_lines(adt_path)
    problems: list[str] = []
    checks = 0

    # Cross-check the constants against the header, so this file cannot drift
    # into being an independent second opinion about the wrong numbers.
    header = (REPO / "drivers/AppleAic/aic2_platform.h").read_text()
    for macro, expected in (
        ("NTASI_AIC2_T6020_CARRIER_MIN", CARRIER_MIN),
        ("NTASI_AIC2_T6020_CARRIER_MAX", CARRIER_MAX),
        ("NTASI_AIC2_T6020_NR_IRQ", NR_IRQ),
    ):
        match = re.search(rf"#define\s+{macro}\s+UINT32_C\((\d+)\)", header)
        if not match:
            problems.append(f"{macro} not found in aic2_platform.h")
        elif int(match.group(1)) != expected:
            problems.append(
                f"{macro} is {match.group(1)} in the header, {expected} here"
            )
        checks += 1

    # Duplicate detection across the union of everything that could ever be
    # published at the same time.
    # The union of everything that could ever be published at the same time.
    # GPU_ALIASES joined this set on 2026-07-31: the media-gpu profile emits
    # the media and GPU aliases in ONE table, so a collision between them is
    # now reachable at runtime and must be caught here, not assumed away by a
    # #error that made the combination unbuildable.
    everything = SHIPPED_ALIASES + MEDIA_ALIASES + GPU_ALIASES
    seen_gsiv: dict[int, str] = {}
    seen_phys: dict[int, str] = {}
    for gsiv, phys, owner in everything:
        if gsiv in seen_gsiv:
            problems.append(
                f"published GSIV {gsiv} claimed by both {seen_gsiv[gsiv]} and {owner}"
            )
        if phys in seen_phys:
            problems.append(
                f"physical line {phys} claimed by both {seen_phys[phys]} and {owner}"
            )
        seen_gsiv[gsiv] = owner
        seen_phys[phys] = owner
        check_alias(gsiv, phys, owner, claimed, problems)
        checks += 1

    # A published GSIV must not equal any physical line in the set.
    for gsiv in seen_gsiv:
        if gsiv in seen_phys:
            problems.append(
                f"{gsiv} is both a published GSIV ({seen_gsiv[gsiv]}) and a "
                f"physical line ({seen_phys[gsiv]})"
            )
        checks += 1

    # Identity-published lines: legal only if genuinely below the carrier max,
    # and they must be owned by the node we think owns them.
    for line, owner in IDENTITY_MEDIA_LINES:
        if not (CARRIER_MIN <= line < CARRIER_MAX):
            problems.append(
                f"{owner}: line {line} is outside [{CARRIER_MIN},{CARRIER_MAX}) "
                f"and cannot be published identity-mapped; it needs an alias"
            )
        if line not in claimed:
            problems.append(f"{owner}: line {line} is claimed by no ADT node")
        if line in seen_gsiv:
            problems.append(
                f"{owner}: line {line} is also an alias published GSIV "
                f"({seen_gsiv[line]})"
            )
        checks += 1

    total_claimed = len(claimed)
    in_window = sum(1 for line in claimed if CARRIER_MIN <= line < CARRIER_MAX)

    if problems:
        print(f"apple-gsiv: FAIL -- {len(problems)} problem(s)")
        for problem in problems:
            print(f"   FAIL: {problem}")
        return 1

    print(
        f"apple-gsiv: {checks} checks passed against live ADT "
        f"({total_claimed} lines claimed, {in_window} inside the GSIV window)"
    )
    print(
        f"apple-gsiv: media profile adds {len(MEDIA_ALIASES)} ALI2 alias(es) "
        f"and {len(IDENTITY_MEDIA_LINES)} identity-published line(s); "
        "the non-media CSRT is unchanged"
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Failure as exc:  # pragma: no cover
        print(f"apple-gsiv: FAIL -- {exc}")
        raise SystemExit(1) from exc
