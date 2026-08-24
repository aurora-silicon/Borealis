#!/usr/bin/env python3
"""Diff two agx-probe --paging-diagnostics captures and print rates.

The probe prints one record per line as `SECTION key=value key=a/b ...`.
Two captures taken N seconds apart therefore describe the whole display and
submit pipeline over exactly that window.  Reading the absolute counters is
almost always misleading -- they accumulate from boot, so a healthy 60 Hz
minute and a wedged hour look similar.  The delta is the measurement.

Usage: diag-delta.py BEFORE AFTER [--seconds N] [--all]

Without --all only the sections that describe frame throughput are printed,
because those are the ones an iteration is judged on.
"""
import os
import re
import sys

# Sections that answer "how many frames reached the panel, and what stopped
# the rest".  Everything else is available behind --all.
FOCUS = (
    "DISPLAY_SCANOUT", "DISPLAY_OCCLUDED", "DISPLAY_FLIP",
    "DISPLAY_CALLBACK", "DISPLAY_COMPLETION", "DISPLAY_COMPLETION_FIRST",
    "DISPLAY_PENDING", "DISPLAY_FLIP_SLOTS", "DISPLAY_WORKER_BREAK",
    "DISPLAY_DCP_DIAGNOSTICS", "DISPLAY_DCP_TX",
    "DISPLAY_DCP_FIRST_OVERLAP", "DISPLAY_DCP_FIRST_TOKEN_OVERWRITE",
    "DISPLAY_DCP_A407", "DISPLAY_DCP_A408", "DISPLAY_DCP_D589",
    "DISPLAY_DCP_TOKEN", "DISPLAY_DCP_EVENT",
    "DISPLAY_REFRESH", "FLIP_PRESENT",
    "SET_ADDRESS_LIFECYCLE", "VIDPN_VISIBILITY_ORDER",
    "CDD_PRESENT", "MPO", "MPO_POLICY", "FLIP_GATE21", "BLT_FLIP",
    "SUBMIT_PERF", "SUBMIT_PERF_READ", "SUBMIT_PERF_WRITE",
    "SUBMIT_PERF_WRITE_BATCH", "SUBMIT_PERF_WRITE_AUTHORITY",
    "SUBMIT_READSET_REUSE", "SUBMIT_BACKING_REUSE",
    "PAGING_DIAG", "SCHEDULER_DPC", "COMPLETION_POLL_WORK",
    "BACKING_POOL", "RECLAIM", "DESTROY_ALLOCATION", "FLIP_POISON",
    "CREATE_SCANOUT", "ADOPT_CHAIN", "DISPLAY_COMPAT_COPY",
    "CREATE_ALLOCATION_FAILURE", "SCANOUT_BACKING",
)

# A counter can be printed as 12, 0x1f, 0:0000045a, or 1113/1110/0x0.  Split
# the compound forms so each component gets its own delta; a stuck sub-field
# is exactly the kind of thing a whole-token compare would hide.
def parse(path):
    out = {}
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.rstrip("\n")
        if not line or " " not in line:
            continue
        section, _, rest = line.partition(" ")
        if not re.fullmatch(r"[A-Z0-9_]+", section):
            continue
        # Event records are ring samples, not counters. Their fields cannot be
        # subtracted across captures because the modulo slot may hold another
        # logical event.
        if section in ("SCANOUT_EVENT", "VIDPN_VISIBILITY_EVENT"):
            continue
        # A single record can print the same key twice with different
        # meanings -- SUBMIT_PERF_READ carries one `ticks=` for the read-set
        # sync and a second for reference retention.  Keying on the name alone
        # silently drops the first, so the most expensive stage in the driver
        # reads as the cheapest.  Disambiguate by occurrence.
        seen = {}
        for key, raw in re.findall(r"([a-z0-9_]+)=(\S+)", rest):
            seen[key] = seen.get(key, -1) + 1
            label = key if seen[key] == 0 else f"{key}#{seen[key]}"
            parts = re.split(r"[/:]", raw)
            for i, part in enumerate(parts):
                name = f"{section}.{label}" + (f"[{i}]" if len(parts) > 1 else "")
                try:
                    out[name] = int(part, 16) if part.lower().startswith("0x") \
                        else int(part)
                except ValueError:
                    pass  # non-numeric field, nothing to subtract
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    show_all = "--all" in sys.argv
    seconds = None
    for i, a in enumerate(sys.argv):
        if a == "--seconds" and i + 1 < len(sys.argv):
            seconds = float(sys.argv[i + 1])
    if len(args) < 2:
        sys.exit(__doc__)

    before, after = parse(args[0]), parse(args[1])
    rows = []
    for key in sorted(set(before) | set(after)):
        b, a = before.get(key), after.get(key)
        if b is None or a is None or a == b:
            continue
        section = key.split(".", 1)[0]
        if not show_all and section not in FOCUS:
            continue
        rows.append((key, b, a, a - b))

    if not rows:
        print("no counter changed between the two captures")
        return

    width = max(len(r[0]) for r in rows)
    if seconds:
        print(f"window: {seconds:g}s\n")
        print(f"{'counter'.ljust(width)}  {'before':>14}  {'after':>14}  "
              f"{'delta':>14}  {'per sec':>10}")
    else:
        print(f"{'counter'.ljust(width)}  {'before':>14}  {'after':>14}  "
              f"{'delta':>14}")
    for key, b, a, d in rows:
        line = f"{key.ljust(width)}  {b:>14}  {a:>14}  {d:>+14}"
        if seconds:
            line += f"  {d / seconds:>10.2f}"
        print(line)

    # The one number the whole exercise exists to produce.
    if seconds:
        flips = after.get("DISPLAY_SCANOUT.presents[0]", 0) - \
            before.get("DISPLAY_SCANOUT.presents[0]", 0)
        done = after.get("DISPLAY_SCANOUT.completions", 0) - \
            before.get("DISPLAY_SCANOUT.completions", 0)
        # The target is the panel's ACTUAL mode, not a constant. This printed
        # "target 60.00" while the panel was running at 120 Hz, which quietly
        # halved the apparent size of the gap every time anyone read it.
        # AURORA_PANEL_HZ lets the caller state the measured mode; the default
        # says "unknown" rather than inventing a number.
        target = os.environ.get("AURORA_PANEL_HZ", "").strip()
        suffix = f"(target {float(target):.2f})" if target else "(target: set AURORA_PANEL_HZ)"
        print(f"\nPANEL {flips / seconds:.2f} presents/s, "
              f"{done / seconds:.2f} completions/s  {suffix}")


main()
