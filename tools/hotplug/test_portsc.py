#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Tests for the PORTSC decoder used by the USB3 hot-plug experiment.

Two independent kinds of check, because either alone would be weak:

  * ROUND-TRIP. Every field is built from its name and read back, across the
    whole 32-bit register. This catches a wrong shift or width in any field,
    including the sticky change bits that auroradbg does not decode.

  * DIFFERENTIAL against auroradbg. The fields BOTH implementations decode
    (connected, enabled, speed, link state) must be extracted with the same
    expressions. auroradbg's are asserted to still be present in its source,
    so if either side changes the mismatch surfaces here instead of at the
    target with a physical replug in progress and a one-shot event lost.

There is deliberately no test vector claimed to be "a real captured PORTSC".
`XHC2 PORTSC=0x0e001203` circulated in the handover notes and was found to be
sourced nowhere in the repos; building a test on it would encode a rumour.
Vectors here are constructed from the xHCI 1.2 field layout and say so.
"""
import pathlib
import random
import re
import unittest

import portsc

ABG_STORAGE = pathlib.Path(
    "/Users/dj/Developer/AuroraSilicon/auroradbg/src/auroradbg/"
    "windows_storage.py")


def build(**fields):
    """Assemble a PORTSC from named fields -- the inverse of decode()."""
    widths = {name: (shift, width) for name, shift, width in portsc.FIELDS}
    value = 0
    for name, raw in fields.items():
        shift, width = widths[name]
        assert raw < (1 << width), "%s does not fit in %d bits" % (name, width)
        value |= raw << shift
    return value


class RoundTripTests(unittest.TestCase):
    def test_every_field_round_trips_at_its_maximum(self):
        for name, shift, width in portsc.FIELDS:
            with self.subTest(name):
                value = build(**{name: (1 << width) - 1})
                self.assertEqual((1 << width) - 1, portsc.decode(value)[name])
                # and no other field may pick the bits up
                for other, _, _ in portsc.FIELDS:
                    if other != name:
                        self.assertEqual(
                            0, portsc.decode(value)[other],
                            "%s bled into %s" % (name, other))

    def test_fields_do_not_overlap_and_stay_in_range(self):
        seen = {}
        for name, shift, width in portsc.FIELDS:
            for bit in range(shift, shift + width):
                self.assertLess(bit, 32, "%s runs past bit 31" % name)
                self.assertNotIn(bit, seen,
                                 "bit %d claimed by %s and %s"
                                 % (bit, seen.get(bit), name))
                seen[bit] = name

    def test_decode_is_total_over_random_values(self):
        rng = random.Random(20260803)
        for _ in range(2000):
            value = rng.getrandbits(32)
            decoded = portsc.decode(value)
            self.assertEqual(value, decoded["raw"])
            self.assertIn(decoded["transport"],
                          (portsc.ABSENT, portsc.USB2_ONLY, portsc.USB3,
                           portsc.CONNECTED_UNKNOWN))


class DifferentialAgainstAuroradbgTests(unittest.TestCase):
    """auroradbg decodes four of these fields inline in `controller()`. If its
    expressions and ours ever disagree, one of the two is misreading the
    register, and finding that out during a live replug -- an event that cannot
    be repeated identically -- is the expensive way."""

    @classmethod
    def setUpClass(cls):
        cls.abg = ABG_STORAGE.read_text(encoding="utf-8")

    def test_auroradbg_still_extracts_the_fields_the_same_way(self):
        for expression in (
            "connected = None if value is None else bool(value & 1)",
            '"enabled": None if value is None else bool(value & 2)',
            "speed = None if value is None else (value >> 10) & 0xF",
            '"link_state": None if value is None else (value >> 5) & 0xF',
        ):
            with self.subTest(expression):
                self.assertIn(
                    expression, self.abg,
                    "auroradbg changed how it decodes PORTSC; reconcile "
                    "tools/hotplug/portsc.py with it before trusting either")

    def test_speed_names_match_auroradbg(self):
        block = re.search(r"XHCI_SPEED_NAMES\s*=\s*\{(.*?)\}", self.abg, re.S)
        self.assertIsNotNone(block, "XHCI_SPEED_NAMES not found in auroradbg")
        theirs = dict(
            (int(k), v) for k, v in
            re.findall(r"(\d+):\s*\"([^\"]+)\"", block.group(1)))
        self.assertEqual(theirs, portsc.SPEED_NAMES)

    def test_our_derived_fields_agree_with_auroradbgs_expressions(self):
        rng = random.Random(4155)
        for _ in range(5000):
            value = rng.getrandbits(32)
            ours = portsc.decode(value)
            self.assertEqual(bool(value & 1), ours["connected"])
            self.assertEqual(bool(value & 2), ours["enabled"])
            self.assertEqual((value >> 10) & 0xF, ours["speed"])
            self.assertEqual((value >> 5) & 0xF, ours["pls"])


class ExperimentOutcomeTests(unittest.TestCase):
    def test_the_four_outcomes(self):
        self.assertEqual(portsc.ABSENT, portsc.transport(build()))
        self.assertEqual(portsc.CONNECTED_UNKNOWN,
                         portsc.transport(build(ccs=1, speed=0)))
        for speed in (1, 2, 3):
            self.assertEqual(portsc.USB2_ONLY,
                             portsc.transport(build(ccs=1, speed=speed)))
        for speed in (4, 5, 6, 15):
            self.assertEqual(portsc.USB3,
                             portsc.transport(build(ccs=1, speed=speed)))

    def test_a_disconnected_port_is_absent_whatever_the_speed_field_says(self):
        # Speed is stale when nothing is attached; CCS is the authority.
        self.assertEqual(portsc.ABSENT, portsc.transport(build(speed=5)))

    def test_same_orientation_replug_that_fully_recovers(self):
        before = build(ccs=1, ped=1, speed=4, pls=0)
        after = build(ccs=1, ped=1, speed=4, pls=0, csc=1)
        v = portsc.classify_replug(before, after)
        self.assertEqual(portsc.USB3, v["outcome"])
        self.assertFalse(v["regressed"])
        self.assertTrue(v["event_observed"],
                        "CSC must prove the replug happened even though the "
                        "port looks identical before and after")

    def test_flipped_replug_that_comes_back_usb2_only_is_not_reported_as_absent(self):
        before = build(ccs=1, ped=1, speed=4)
        after = build(ccs=1, ped=1, speed=3, csc=1)
        v = portsc.classify_replug(before, after)
        self.assertEqual(portsc.USB2_ONLY, v["outcome"])
        self.assertTrue(v["regressed"])

    def test_flipped_replug_that_never_connects(self):
        before = build(ccs=1, ped=1, speed=4)
        after = build(csc=1)
        v = portsc.classify_replug(before, after)
        self.assertEqual(portsc.ABSENT, v["outcome"])
        self.assertTrue(v["regressed"])
        self.assertTrue(v["event_observed"])

    def test_a_missed_transition_is_still_detected_by_the_sticky_bit(self):
        """The whole reason the change bits are decoded: a poll that lands
        after everything settled sees an identical register."""
        steady = build(ccs=1, ped=1, speed=4)
        settled = build(ccs=1, ped=1, speed=4, csc=1, prc=1)
        self.assertTrue(
            portsc.classify_replug(steady, settled)["event_observed"])
        self.assertFalse(
            portsc.classify_replug(steady, steady)["event_observed"],
            "with no change bit and no state change there is no evidence an "
            "event occurred, and claiming one would be inventing it")

    def test_summarise_reports_nothing_when_nothing_happened(self):
        steady = [build(ccs=1, ped=1, speed=4), build()]
        self.assertEqual(["no port showed a connect/disconnect event"],
                         portsc.summarise(steady, steady))

    def test_summarise_names_the_port_that_changed(self):
        before = [build(ccs=1, ped=1, speed=4), build()]
        after = [build(ccs=1, ped=1, speed=3, csc=1), build()]
        lines = portsc.summarise(before, after)
        self.assertEqual(1, len(lines))
        self.assertIn("port 1: usb3 -> usb2-only", lines[0])
        self.assertIn("csc", lines[0])


class StepObserverTests(unittest.TestCase):
    """The two flaws StepObserver exists to fix, each reproduced as a sample
    sequence that the naive loop would have got wrong."""

    def feed_all(self, observer, sequence):
        for raws in sequence:
            if observer.feed(raws):
                break
        return observer.result()

    def test_a_mid_transition_sample_is_not_taken_as_the_answer(self):
        """Replug: connect, then reset, then negotiate SuperSpeed. Stopping at
        the first change would record connected-speed-unknown and we would
        conclude the link never negotiated."""
        baseline = [build()]
        sequence = [
            [build(ccs=1, csc=1)],                      # connected, no speed yet
            [build(ccs=1, pr=1, csc=1)],                # in reset
            [build(ccs=1, ped=1, speed=4, csc=1, prc=1)],  # negotiated
            [build(ccs=1, ped=1, speed=4)],             # settled, Windows cleared CSC
            [build(ccs=1, ped=1, speed=4)],
            [build(ccs=1, ped=1, speed=4)],
            [build(ccs=1, ped=1, speed=4)],
        ]
        result = self.feed_all(portsc.StepObserver(baseline), sequence)
        self.assertTrue(result["observed_change"])
        self.assertTrue(result["settled"])
        self.assertEqual([portsc.USB3], result["outcomes"],
                         "the SETTLED state must be recorded, not the first "
                         "transient")

    def test_sticky_bits_survive_windows_clearing_them(self):
        """CSC is RW1C and USBXHCI writes 1 to acknowledge the port event. A
        run whose final sample has changes=[] must still record that a
        connect happened."""
        baseline = [build(ccs=1, ped=1, speed=4)]
        sequence = [
            [build(ccs=1, ped=1, speed=4, csc=1)],   # event flagged
            [build(ccs=1, ped=1, speed=4)],          # Windows cleared it
            [build(ccs=1, ped=1, speed=4)],
            [build(ccs=1, ped=1, speed=4)],
            [build(ccs=1, ped=1, speed=4)],
        ]
        result = self.feed_all(portsc.StepObserver(baseline), sequence)
        self.assertEqual([["csc"]], result["changes_union"],
                         "the union across the window must retain CSC even "
                         "though the final sample no longer shows it")
        self.assertTrue(result["observed_change"],
                        "a replug that returns to an identical steady state "
                        "is still an event, and only the sticky bit proves it")
        self.assertEqual([], sorted(portsc.decode(result["final"][0])["changes"]),
                         "guard: the final sample really has no change bits, "
                         "so this test would fail if the union were dropped")

    def test_a_truly_idle_port_reports_no_change(self):
        """The negative control must be able to come back empty; otherwise
        'something happened' is unfalsifiable."""
        steady = [build(ccs=1, ped=1, speed=4)]
        result = self.feed_all(portsc.StepObserver(steady), [steady] * 6)
        self.assertFalse(result["observed_change"])

    def test_an_unsettled_port_is_flagged_rather_than_reported_as_final(self):
        """If the budget expires mid-transition we must know the recorded
        state is not an answer."""
        baseline = [build()]
        flapping = [[build(ccs=1, speed=s)] for s in (0, 3, 0, 4, 0, 3)]
        result = self.feed_all(portsc.StepObserver(baseline), flapping)
        self.assertTrue(result["observed_change"])
        self.assertFalse(result["settled"])

    def test_disconnect_settles_to_absent(self):
        baseline = [build(ccs=1, ped=1, speed=4)]
        sequence = [[build(csc=1)]] + [[build()]] * 5
        result = self.feed_all(portsc.StepObserver(baseline), sequence)
        self.assertEqual([portsc.ABSENT], result["outcomes"])
        self.assertIn("csc", result["changes_union"][0])

    def test_settling_requires_CONSECUTIVE_stability(self):
        """The stability counter must RESET when a sample differs.

        Without a reset it becomes a plain sample counter, and a port that is
        still moving gets declared settled at whatever value it happened to be
        showing. Found by mutation: every earlier sequence here flapped on
        every sample, so the counter never incremented and a non-resetting
        counter behaved identically -- the tests could not tell the difference.
        This sequence settles briefly, blips, then settles for real.
        """
        baseline = [build()]
        # Three plateaus. A non-resetting counter carries 2 equalities out of
        # the first plateau, needs only 1 more, and therefore STOPS on the
        # second plateau reporting usb2-only. A resetting counter requires 3
        # consecutive equalities on one plateau and reaches the third.
        sequence = (
            [[build(ccs=1, speed=0, csc=1)]] * 3 +   # plateau 1: speed 0
            [[build(ccs=1, speed=3)]] * 2 +          # plateau 2: high-speed
            [[build(ccs=1, ped=1, speed=4)]] * 4     # plateau 3: the real answer
        )
        result = self.feed_all(portsc.StepObserver(baseline), sequence)
        self.assertTrue(result["settled"])
        self.assertEqual(
            [portsc.USB3], result["outcomes"],
            "a non-resetting counter carries equalities across plateaus and "
            "stops on the second one, recording usb2-only")

    def test_settling_is_not_blocked_by_the_change_bits_flapping(self):
        """`stable_state` must EXCLUDE the sticky change bits.

        They flip constantly while Windows services the port, so including
        them means the state never looks stable and every step would time out
        as 'never settled' -- which reads as a broken port rather than a
        broken observer. Also found by mutation.
        """
        baseline = [build()]
        sequence = [
            [build(ccs=1, ped=1, speed=4, csc=1)],
            [build(ccs=1, ped=1, speed=4, prc=1)],
            [build(ccs=1, ped=1, speed=4, plc=1)],
            [build(ccs=1, ped=1, speed=4)],
            [build(ccs=1, ped=1, speed=4)],
        ]
        result = self.feed_all(portsc.StepObserver(baseline), sequence)
        self.assertTrue(
            result["settled"],
            "the link was steady at SuperSpeed throughout; only the change "
            "bits moved, and those must not prevent settling")
        self.assertEqual([portsc.USB3], result["outcomes"])
        self.assertEqual([["csc", "plc", "prc"]], result["changes_union"])

    def test_result_carries_no_pass_or_fail(self):
        """The prediction under test must not be able to grade its own
        experiment."""
        result = portsc.StepObserver([build()]).result()
        for key in result:
            self.assertNotIn(key.lower(),
                             ("passed", "failed", "ok", "success", "expected"))


if __name__ == "__main__":
    unittest.main()
