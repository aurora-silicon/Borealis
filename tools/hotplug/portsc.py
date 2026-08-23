#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Decode xHCI PORTSC and classify a USB3 hot-plug replug outcome.

Prepared for the Ethernet acceptance item: once internal-SSD boot lands and the
right-hand port is armed, unplug and replug the adapter in BOTH orientations
while Windows is running and record what actually happens.

WHY THIS EXISTS RATHER THAN READING `abg windows debug xhc2` BY EYE
-------------------------------------------------------------------
Two things that reader gives us are worth more than they first appear, and both
are easy to miss when skimming JSON:

1.  It reports `speed`/`transport` per port, so the experiment has FOUR
    possible outcomes, not two. "Flipped replug works / doesn't work" is the
    wrong shape. A Type-C receptacle can come up USB2-only when the SuperSpeed
    lanes are mis-muxed but the USB2 pair still reaches the controller, so the
    outcomes are:

        absent                   no connect at all       -- nothing reaches the port
        connected-speed-unknown  connected, speed 0      -- present, nothing negotiated
        usb2-only                connected, speed 1..3   -- USB2 survives, SuperSpeed does not
        usb3                     connected, speed >= 4   -- fully re-enumerated

    `usb2-only` is the outcome that would distinguish "ATCPHY lane routing and
    MUX_CTRL are fixed pre-boot" from "nothing reaches the port at all", and
    reporting it as a plain failure would throw that distinction away.

2.  The raw `portsc` carries the STICKY change bits (CSC, PRC, PLC, ...). A
    physical replug is an event we cannot time precisely against a polled
    reader, so a poll that happens to land after everything settled would show
    a steady connected port and look exactly like "nothing happened". CSC being
    set proves a connect/disconnect occurred even when the transition itself
    was never sampled. Decoding it costs nothing and removes a whole class of
    false negative.

No ABG change is needed for any of this -- the reader already returns the raw
register, and everything here is host-side decoding of it.

Field layout is xHCI 1.2 section 5.4.8.
"""

# (name, shift, width)
FIELDS = (
    ("ccs", 0, 1),    # current connect status
    ("ped", 1, 1),    # port enabled/disabled
    ("oca", 3, 1),    # over-current active
    ("pr", 4, 1),     # port reset
    ("pls", 5, 4),    # port link state
    ("pp", 9, 1),     # port power
    ("speed", 10, 4),  # protocol speed id
    ("pic", 14, 2),   # port indicator control
    ("lws", 16, 1),   # link state write strobe
    ("csc", 17, 1),   # connect status CHANGE (sticky)
    ("pec", 18, 1),   # port enabled/disabled change (sticky)
    ("wrc", 19, 1),   # warm port reset change (sticky)
    ("occ", 20, 1),   # over-current change (sticky)
    ("prc", 21, 1),   # port reset change (sticky)
    ("plc", 22, 1),   # port link state change (sticky)
    ("cec", 23, 1),   # port config error change (sticky)
    ("cas", 24, 1),   # cold attach status
    ("wce", 25, 1),   # wake on connect enable
    ("wde", 26, 1),   # wake on disconnect enable
    ("woe", 27, 1),   # wake on over-current enable
    ("dr", 30, 1),    # device removable
    ("wpr", 31, 1),   # warm port reset
)

STICKY_CHANGE_BITS = ("csc", "pec", "wrc", "occ", "prc", "plc", "cec")

# Must stay identical to auroradbg's XHCI_SPEED_NAMES; the test asserts that.
SPEED_NAMES = {
    0: "undefined",
    1: "full-speed",
    2: "low-speed",
    3: "high-speed-usb2",
    4: "superspeed-usb3",
    5: "superspeed-plus",
}

LINK_STATES = {
    0: "U0", 1: "U1", 2: "U2", 3: "U3-suspended", 4: "disabled",
    5: "RxDetect", 6: "inactive", 7: "polling", 8: "recovery",
    9: "hot-reset", 10: "compliance", 11: "test-mode", 15: "resume",
}

ABSENT = "absent"
USB2_ONLY = "usb2-only"
USB3 = "usb3"
# Connected, but speed negotiation has not produced a usable answer.
CONNECTED_UNKNOWN = "connected-speed-unknown"


def decode(portsc):
    """Decode one PORTSC value into named fields plus derived views."""
    if portsc is None:
        return None
    out = {name: (portsc >> shift) & ((1 << width) - 1)
           for name, shift, width in FIELDS}
    out["raw"] = portsc
    out["connected"] = bool(out["ccs"])
    out["enabled"] = bool(out["ped"])
    out["speed_name"] = SPEED_NAMES.get(out["speed"],
                                        "protocol-speed-id-%d" % out["speed"])
    out["link_state_name"] = LINK_STATES.get(out["pls"], "reserved-%d" % out["pls"])
    out["transport"] = transport(portsc)
    out["changes"] = [b for b in STICKY_CHANGE_BITS if out[b]]
    return out


def transport(portsc):
    """Outcome for one port. See the module docstring.

    FOUR states, not three. The first draft of this function ended with
    `return USB2_ONLY if speed == 0 else USB2_ONLY` -- an unconditional result
    wearing the costume of a decision, which is the exact bug this project
    keeps finding. A port that is connected but reports speed 0 has not
    finished (or has failed) speed negotiation; calling that "usb2-only" would
    invent a measurement. It gets its own state and the experiment can then say
    so out loud.
    """
    if portsc is None:
        return None
    if not portsc & 1:
        return ABSENT
    speed = (portsc >> 10) & 0xF
    if speed >= 4:
        return USB3
    if speed in (1, 2, 3):
        return USB2_ONLY
    return CONNECTED_UNKNOWN


def classify_replug(before, after):
    """Compare one port across a physical unplug/replug.

    `before` and `after` are raw PORTSC values. Returns a verdict dict; the
    caller decides pass/fail, because what counts as success differs between
    the same-orientation and flipped cases and hard-coding one of them here
    would prejudge the very question the experiment asks.
    """
    b, a = decode(before), decode(after)
    verdict = {
        "before": b,
        "after": a,
        "outcome": a["transport"] if a else None,
        "regressed": None,
        "event_observed": None,
    }
    if b is None or a is None:
        return verdict
    # Did a connect/disconnect demonstrably occur? Either we caught the
    # transition, or the sticky change bit tells us we missed it.
    verdict["event_observed"] = bool(
        a["csc"] or a["prc"] or (b["connected"] != a["connected"]))
    # Ordered by how much of the link came back. connected-speed-unknown
    # sits above "absent" (something is electrically there) and below
    # usb2-only (nothing usable negotiated).
    order = {ABSENT: 0, CONNECTED_UNKNOWN: 1, USB2_ONLY: 2, USB3: 3}
    verdict["regressed"] = order[a["transport"]] < order[b["transport"]]
    return verdict


def stable_state(raws):
    """The part of a port's state that must SETTLE before it is recorded.

    Deliberately excludes the sticky change bits: those flip constantly while
    a port is being serviced, so including them here would mean the state
    never looks stable and the observer would always time out.
    """
    return tuple(
        None if r is None else (transport(r), (r >> 10) & 0xF)
        for r in raws)


class StepObserver:
    """Accumulates one unplug-or-replug step until the ports settle.

    Fixes two measurement flaws that a naive "poll until something changes"
    loop has, both of which would have produced confident wrong answers:

    1.  RETURNING ON THE FIRST CHANGE RECORDS A TRANSIENT. A replug runs
        connect -> reset -> speed negotiation -> U0. Sampling the instant CCS
        goes high, before negotiation finishes, records
        `connected-speed-unknown` -- and we would have read that as "the
        flipped orientation never negotiated" when it simply had not finished
        yet. The state must be unchanged for several consecutive samples
        before it counts as the result.

    2.  THE STICKY BITS ARE READ-WRITE-ONE-TO-CLEAR, AND WINDOWS CLEARS THEM.
        `USBXHCI.sys` services the port event and writes 1 to CSC to
        acknowledge it. A sample taken after that shows `changes=[]` even
        though a connect/disconnect demonstrably happened -- destroying the
        exact evidence the change bits were decoded for. So they are
        accumulated as a UNION across every sample in the window, never taken
        from the final one.

    We only ever read, so nothing here clears anything itself.
    """

    def __init__(self, baseline, settle_samples=3):
        self.baseline = list(baseline)
        self.settle_samples = settle_samples
        self.base_stable = stable_state(baseline)
        self.changes = [set() for _ in baseline]
        self.latest = list(baseline)
        self.saw_change = False
        self.samples = 0
        self._last_stable = self.base_stable
        self._stable_for = 0

    def feed(self, raws):
        """Absorb one sample. Returns True when the step has settled."""
        self.samples += 1
        for index, raw in enumerate(raws):
            if raw is None or index >= len(self.changes):
                continue
            self.changes[index] |= set(decode(raw)["changes"])
        now = stable_state(raws)
        if now != self.base_stable or any(self.changes):
            self.saw_change = True
        if now == self._last_stable:
            self._stable_for += 1
        else:
            self._stable_for = 0
        self._last_stable = now
        self.latest = list(raws)
        return self.saw_change and self._stable_for >= self.settle_samples

    def result(self):
        """What this step observed. Never a pass or a fail -- see the module
        docstring; the prediction under test must not be able to grade its own
        experiment."""
        return {
            "observed_change": self.saw_change,
            "settled": self._stable_for >= self.settle_samples,
            "samples": self.samples,
            "baseline": list(self.baseline),
            "final": list(self.latest),
            "changes_union": [sorted(c) for c in self.changes],
            "outcomes": [None if r is None else transport(r)
                         for r in self.latest],
        }


def summarise(ports_before, ports_after):
    """Human-readable timeline for a whole controller across a replug."""
    lines = []
    for port, (b, a) in enumerate(zip(ports_before, ports_after), start=1):
        v = classify_replug(b, a)
        if v["before"] is None or v["after"] is None:
            continue
        if not v["event_observed"] and v["before"]["transport"] == v["after"]["transport"]:
            continue  # nothing happened on this port
        lines.append(
            "port %d: %s -> %s  event=%s regressed=%s changes=%s"
            % (port, v["before"]["transport"], v["after"]["transport"],
               v["event_observed"], v["regressed"],
               ",".join(v["after"]["changes"]) or "-"))
    return lines or ["no port showed a connect/disconnect event"]
