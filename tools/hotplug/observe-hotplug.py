#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Watch the right-hand xHCI controller across a physical USB3 replug.

    AURORA_SLOT_GRANTED=1 python3 tools/hotplug/observe-hotplug.py [--seconds 180]

Prerequisites, none of which this script can create for you: Windows running
on the target, the right-hand port armed (i.e. NOT booted with
`--no-usb3-right`), and the Ethernet adapter plugged in to start with.

PROCEDURE the script prompts for, and why it is in this order:

    1. baseline                      -- what a working link looks like
    2. unplug                        -- proves the disconnect is even visible
    3. replug SAME orientation       -- expected to recover; plain root-hub
                                        port events handled by inbox USBXHCI
    4. unplug
    5. replug FLIPPED orientation    -- the open question

Step 2 matters more than it looks. If the unplug produces no observable change,
then step 3 "working" would prove nothing -- we would be looking at a port that
never noticed anything, not at a successful re-enumeration. A test whose
negative control is skipped cannot distinguish success from a dead instrument.

The script asserts NOTHING about what should happen. It records what did. The
expectation on record is that same-orientation recovers and flipped does not,
because ATCPHY lane routing and MUX_CTRL are programmed pre-boot from the
measured orientation and nothing in Windows re-muxes them -- but that is a
prediction to be confirmed or killed, and writing it into a pass/fail rule
would let it confirm itself.
"""
import argparse
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import portsc  # noqa: E402

ABG = "/Users/dj/Developer/AuroraSilicon/auroradbg/.venv/bin/abg"


def sample():
    """One read-only snapshot of the right controller's ports."""
    proc = subprocess.run([ABG, "--compact", "windows", "debug", "xhc2"],
                          capture_output=True, text=True)
    if proc.returncode != 0:
        return None, proc.stderr.strip()[:200]
    try:
        data = json.loads(proc.stdout)
    except ValueError:
        return None, proc.stdout.strip()[:200]
    ports = data.get("ports") or []
    return [p.get("portsc") for p in ports], None


def state_of(raws):
    return tuple(
        None if r is None else
        (portsc.transport(r), tuple(portsc.decode(r)["changes"]))
        for r in raws)


def report(baseline, current):
    for line in portsc.summarise(baseline, current):
        print("    %s" % line)
    for index, raw in enumerate(current, start=1):
        if raw is None:
            continue
        decoded = portsc.decode(raw)
        print("    port %d portsc=0x%08x %-24s %-16s %s changes=%s"
              % (index, raw, decoded["transport"], decoded["speed_name"],
                 decoded["link_state_name"],
                 ",".join(decoded["changes"]) or "-"))


def watch(label, seconds, baseline):
    """Poll until the ports change AND SETTLE, or the budget runs out.

    Polling is the only option here: a physical replug produces no ABG event
    to follow. The interval is deliberately unhurried -- each read breaks into
    the hypervisor, reads guest memory and resumes, so hammering it would
    perturb the guest we are measuring.

    Settling and change-bit accumulation both live in StepObserver; see its
    docstring for why returning on the first change, or reading the sticky
    bits from the last sample, would each produce a confident wrong answer.
    """
    print("\n--- %s ---" % label)
    print("    watching for up to %ds ..." % seconds)
    observer = portsc.StepObserver(baseline)
    deadline = time.time() + seconds
    while time.time() < deadline:
        raws, error = sample()
        if error:
            print("    read failed: %s" % error)
            time.sleep(2.0)
            continue
        if observer.feed(raws):
            break
        time.sleep(1.5)
    outcome = observer.result()
    if not outcome["observed_change"]:
        print("    NO CHANGE observed in %d samples -- this is a result, "
              "not a missing one" % outcome["samples"])
    else:
        if not outcome["settled"]:
            print("    WARNING: the port never settled within the budget; the "
                  "state below is mid-transition, not a final answer")
        report(baseline, outcome["final"])
        for index, seen in enumerate(outcome["changes_union"], start=1):
            if seen:
                print("    port %d change bits seen across the window: %s"
                      % (index, ",".join(seen)))
    return outcome


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seconds", type=int, default=120,
                        help="budget per step")
    args = parser.parse_args()

    if os.environ.get("AURORA_SLOT_GRANTED") != "1":
        print("REFUSING: the hardware slot has not been granted.\n"
              "Run with AURORA_SLOT_GRANTED=1 only after the orchestrator "
              "grants it.", file=sys.stderr)
        return 2

    raws, error = sample()
    if error:
        print("cannot read the right controller: %s" % error, file=sys.stderr)
        print("Is Windows running, and was the target booted WITHOUT "
              "--no-usb3-right?", file=sys.stderr)
        return 3

    print("=== baseline ===")
    for index, raw in enumerate(raws, start=1):
        if raw is None:
            continue
        decoded = portsc.decode(raw)
        print("    port %d portsc=0x%08x %-24s %-16s %s"
              % (index, raw, decoded["transport"], decoded["speed_name"],
                 decoded["link_state_name"]))
    steps = [
        ("unplug (negative control)",
         "STEP 1 of 4 -- UNPLUG the adapter now (negative control)"),
        ("replug SAME orientation",
         "STEP 2 of 4 -- REPLUG it in the SAME orientation"),
        ("unplug",
         "STEP 3 of 4 -- UNPLUG it again"),
        ("replug FLIPPED",
         "STEP 4 of 4 -- REPLUG it FLIPPED (rotate 180 degrees)"),
    ]
    # Every step runs, unconditionally. If the same-orientation replug fails
    # that is MORE interesting than the flipped case and changes the diagnosis
    # entirely -- so the run must not stop there and leave the flipped
    # orientation unmeasured.
    records = []
    for name, label in steps:
        print("\n>>> %s, then wait." % label)
        outcome = watch(label, args.seconds, raws)
        records.append((name, outcome))
        raws = outcome["final"]

    print("\n=== RECORD -- all four steps ===")
    for name, outcome in records:
        ports = ", ".join(
            "p%d=%s" % (i, o) for i, o in
            enumerate(outcome["outcomes"], start=1) if o is not None)
        changes = ";".join(
            "p%d:%s" % (i, ",".join(c)) for i, c in
            enumerate(outcome["changes_union"], start=1) if c) or "-"
        print("  %-28s change=%-5s settled=%-5s samples=%-3d %s"
              % (name, outcome["observed_change"], outcome["settled"],
                 outcome["samples"], ports))
        print("  %-28s sticky bits seen: %s" % ("", changes))

    control = records[0][1]
    if not control["observed_change"]:
        print("\n  NOTE: the negative control saw no change. Nothing later in "
              "this run distinguishes a working port from an instrument that "
              "is not observing the port at all.")
    if records[1][1]["observed_change"] and not records[3][1]["observed_change"]:
        print("\n  NOTE: same-orientation replug produced a change and the "
              "flipped one did not. That is the predicted shape -- record it "
              "as an observation, not as a confirmation.")

    print("\nAll four rows above are the result, including any that show "
          "change=False. Report them verbatim; do not summarise a step away.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
