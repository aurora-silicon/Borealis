# Copyright (c) 2026 Aurora Silicon

"""The ladder's expected-phase table, verified against m1n1's actual source.

`firmware_start` returning 0 answers "did this call fail?".  It does not
answer "did it stop where I asked?" -- an image that ignores `diagnostic_stop`,
a renumbered ABI, or a stop that silently ran further all return 0.  `run_id`
cannot separate them either, because it advances on every entry.  The landing
phase can, but only if the expected value is right, so this file derives the
expectation from `src/acio_runtime.c` rather than trusting the table.

Two entries are counter-intuitive and were wrong in the handover notes:
`resources` ends at OFF, and only `state5` -- not `phy` or `state7` -- returns
while `phase` is still the FAILED sentinel set on entry.
"""

import re
import unittest
from pathlib import Path

from auroradbg.config import Config
from auroradbg.usb4_ladder import (
    ERROR_GROUPS,
    ERRORS,
    LADDER,
    PHASE_CONTROL_READY,
    PHASE_FAILED,
    PHASE_OFF,
    PHASE_PHY_PREPARED,
    PHASE_POWERED,
    PHASE_ROUTER_READY,
    PHASE_TUNNEL_READY,
    PHASES,
    STOP_NAMES,
    Usb4Ladder,
)

M1N1 = Config.defaults().m1n1
ACIO_RUNTIME = M1N1 / "src" / "acio_runtime.c"
ACIO_HEADER = M1N1 / "src" / "acio.h"
ACIO_TYPE5 = M1N1 / "src" / "acio_type5.c"

_PHASE_ASSIGNMENT = re.compile(r"runtime->phase\s*=\s*ACIO_TYPE5_RUNTIME_(\w+)\s*;")
_DIAGNOSTIC_STOP = re.compile(r"diagnostic_stop\s*==\s*(\d+)")
_BARE_RETURN_ZERO = re.compile(r"^\s*return\s+0\s*;\s*$")


def function_body(source: str, signature: str) -> list[str]:
    """Lines of one C function, bounded by its own closing brace.

    Slicing to end-of-file is how "teardown contains no delay" ended up
    asserting over every function after it.  The end here is the first
    column-zero `}`, which is that function's real syntactic limit.
    """
    start = source.index(signature)
    end = source.index("\n}\n", start)
    return source[start:end].splitlines()


def firmware_start_landing_phases() -> dict[int, str]:
    """Map each `diagnostic_stop` to the phase in effect at its `return 0`.

    Read forwards, recording the most recent phase assignment, and attribute
    it at the `return 0` rather than at the `if` -- stop 6 assigns its phase
    *inside* the guarded block, so attributing at the `if` would report the
    previous stop's phase for it.
    """
    lines = function_body(
        ACIO_RUNTIME.read_text(encoding="utf-8"), "int acio_type5_firmware_start("
    )
    landings: dict[int, str] = {}
    fallthrough: list[str] = []
    phase: str | None = None
    pending: list[int] = []
    for line in lines:
        assignment = _PHASE_ASSIGNMENT.search(line)
        if assignment:
            phase = assignment.group(1)
        stops = _DIAGNOSTIC_STOP.findall(line)
        if stops:
            pending = [int(value) for value in stops]
            continue
        if _BARE_RETURN_ZERO.match(line):
            if pending:
                for stop in pending:
                    landings[stop] = phase
                pending = []
            else:
                fallthrough.append(phase)
    if len(fallthrough) != 1:
        raise AssertionError(
            f"expected exactly one unguarded `return 0` (the full run); "
            f"found {len(fallthrough)}: {fallthrough}"
        )
    landings[0] = fallthrough[0]
    return landings


def phases_assigned_in(signature: str) -> set[str]:
    lines = function_body(ACIO_RUNTIME.read_text(encoding="utf-8"), signature)
    return {
        match.group(1) for match in
        (_PHASE_ASSIGNMENT.search(line) for line in lines) if match
    }


def m1n1_error_names() -> dict[int, str]:
    """Pair every `case ACIO_TYPE5_E_x:` with the string it returns.

    Derived from `acio_type5_error_name()` plus the enum values in `acio.h`, so
    the ABG table is checked against m1n1's real decoder rather than against
    someone's memory of it.
    """
    header = ACIO_HEADER.read_text(encoding="utf-8")
    start = header.index("enum acio_type5_error {")
    values = {
        name: int(value, 0) for name, value in
        re.findall(r"(ACIO_TYPE5_E_\w+)\s*=\s*(0x[0-9a-fA-F]+)",
                   header[start:header.index("};", start)])
    }
    body = "\n".join(function_body(
        ACIO_TYPE5.read_text(encoding="utf-8"),
        "const char *acio_type5_error_name(",
    ))
    pairs = re.findall(
        r"case\s+(ACIO_TYPE5_E_\w+)\s*:\s*\n\s*return\s+\"([^\"]+)\"\s*;", body
    )
    if not pairs:
        raise AssertionError("no case/return pairs found in acio_type5_error_name")
    return {values[name]: text for name, text in pairs}


class DeviceTargetedTunnelTests(unittest.TestCase):
    """The tunnel stop must target a DISCOVERED device, not a host loopback.

    The old step passed `up_route=0, up_adapter=1` -- both ends on the host
    router, and adapter 1 is a LANE adapter. It reached TUNNEL_READY anyway,
    because the phase is set once two config writes are ACKed. That is the
    project's recurring defect in its purest form, so it is pinned by tests.
    """

    def ladder(self, **kwargs):
        m1n1 = FakeM1n1(PHASE_CONTROL_READY, status_byte0=0xEF,
                        data_status=0x96800011, **kwargs)
        return m1n1, Usb4Ladder(m1n1)

    def test_the_tunnel_stop_never_uses_the_host_loopback_selector(self):
        m1n1, ladder = self.ladder()
        ladder.run(1, "tunnel", None, None)
        selectors = {request[0] for request in m1n1.requests}
        self.assertIn(0x1511, selectors)   # device-targeted
        self.assertNotIn(0x150E, selectors)  # the old loopback pairing

    def test_it_passes_a_lane_adapter_and_the_usb3_down_adapter(self):
        m1n1, ladder = self.ladder()
        ladder.run(1, "tunnel", None, None)
        calls = [r for r in m1n1.requests if r[0] == 0x1511]
        self.assertTrue(calls)
        # (selector, port, lane adapter, host USB3-Down adapter)
        self.assertEqual(calls[0][1], 1)
        self.assertIn(calls[0][2], (1, 2))
        self.assertEqual(calls[0][3], 4)

    def test_it_tries_the_second_lane_when_the_first_has_no_device(self):
        """The SSD's lane is unconfirmed -- the only plug event seen so far was
        port 5, a DP adapter. The scan fails closed on the wrong lane, so the
        ladder must try the other rather than assert one."""
        m1n1, ladder = self.ladder(tunnel_lane_ok=2)
        result = ladder.run(1, "tunnel", None, None)
        self.assertTrue(result["ok"])
        step = next(s for s in result["steps"] if s["kind"] == "usb3_tunnel_up")
        self.assertEqual(step["lane_adapters_tried"], [1, 2])
        self.assertEqual(step["lane_adapter"], 2)

    def test_a_device_on_neither_lane_fails_rather_than_claiming_a_tunnel(self):
        m1n1, ladder = self.ladder(tunnel_lane_ok=9)
        result = ladder.run(1, "tunnel", None, None)
        self.assertFalse(result["ok"])
        self.assertFalse(result["pipe_committed"])

    def test_the_tunnel_step_disclaims_being_evidence_of_a_disk(self):
        _, ladder = self.ladder()
        result = ladder.run(1, "tunnel", None, None)
        step = next(s for s in result["steps"] if s["kind"] == "usb3_tunnel_up")
        self.assertIn("NOT evidence", step["note"])


class ErrorTableTests(unittest.TestCase):
    def test_the_abg_error_table_matches_m1n1s_decoder_exactly(self):
        """Drift here is silent and lands exactly where it hurts.

        The scan group (0x0a) and `fw-absent`/`fw-bus-error` were missing, so a
        device-router scan failure -- the one path a cabled run exists to
        exercise -- decoded as a bare `unknown-0x0a01` with no group name.
        """
        self.assertEqual(ERRORS, m1n1_error_names())

    def test_every_error_group_has_a_name(self):
        groups = {(code >> 8) & 0xFF for code in ERRORS if code}

        self.assertEqual(groups - set(ERROR_GROUPS), set())

    def test_an_undecodable_code_still_names_its_group(self):
        from auroradbg.usb4_ladder import error_name

        self.assertEqual(error_name(0x0A05), "scan-no-usb3-up")
        self.assertEqual(error_name(0x0A99), "unknown-device-scan-0x0a99")
        self.assertEqual(error_name(0x4242), "unknown-0x4242")


class PhaseEnumTests(unittest.TestCase):
    def test_the_phase_names_match_the_m1n1_enum(self):
        source = ACIO_HEADER.read_text(encoding="utf-8")
        start = source.index("ACIO_TYPE5_RUNTIME_OFF = 0,")
        block = source[start:source.index("}", start)]
        names = re.findall(r"ACIO_TYPE5_RUNTIME_(\w+)", block)

        self.assertEqual(
            {index: name for index, name in enumerate(names)}, PHASES
        )


class ExpectedPhaseTableTests(unittest.TestCase):
    def setUp(self):
        self.landings = firmware_start_landing_phases()

    def test_every_ladder_stop_expects_the_phase_m1n1_actually_leaves(self):
        checked = 0
        for stop in LADDER:
            if stop.arg is None:
                self.assertIsNone(stop.start_phase, stop.name)
                continue
            self.assertIn(
                stop.arg, self.landings,
                f"{stop.name} passes diagnostic_stop={stop.arg}, which "
                f"acio_type5_firmware_start does not implement",
            )
            self.assertEqual(
                self.landings[stop.arg], PHASES[stop.start_phase],
                f"{stop.name} (diagnostic_stop={stop.arg})",
            )
            checked += 1
        self.assertEqual(checked, len(LADDER) - 1)

    def test_resources_deliberately_ends_at_off(self):
        """Not a "discovered" phase: it is ADT parsing only and leaves the
        machine exactly as found, so OFF is the honest resting state."""
        self.assertEqual(self.landings[6], "OFF")
        self.assertEqual(
            next(s for s in LADDER if s.name == "resources").start_phase,
            PHASE_OFF,
        )

    def test_only_state5_lands_on_the_failed_sentinel(self):
        """state5 returns before either assignment that overwrites the entry
        sentinel; phy and state7 return after their own assignments.  The
        handover note claimed all three -- it is wrong for two of them."""
        expected = {
            stop.name: PHASES[stop.start_phase] for stop in LADDER
            if stop.arg is not None
        }

        self.assertEqual(expected["state5"], "FAILED")
        self.assertEqual(expected["phy"], "PHY_PREPARED")
        self.assertEqual(expected["state7"], "POWERED")
        self.assertEqual(
            [name for name, phase in expected.items() if phase == "FAILED"],
            ["state5"],
        )

    def test_a_full_run_lands_on_control_ready(self):
        self.assertEqual(self.landings[0], "CONTROL_READY")
        for name in ("control", "router", "tunnel"):
            self.assertEqual(
                next(s for s in LADDER if s.name == name).start_phase,
                PHASE_CONTROL_READY,
            )

    def test_fw_ready_is_never_a_resting_phase(self):
        self.assertNotIn(
            "FW_READY",
            {PHASES[stop.start_phase] for stop in LADDER if stop.arg is not None},
        )

    def test_router_and_tunnel_final_phases_match_their_selectors(self):
        self.assertEqual(
            phases_assigned_in("int acio_type5_router_configure("),
            {"ROUTER_READY"},
        )
        self.assertEqual(
            phases_assigned_in("int acio_type5_usb3_tunnel_up("),
            {"TUNNEL_READY"},
        )
        finals = {stop.name: stop.final_phase for stop in LADDER}
        self.assertEqual(finals["router"], PHASE_ROUTER_READY)
        self.assertEqual(finals["tunnel"], PHASE_TUNNEL_READY)

    def test_stops_that_issue_no_further_selector_end_where_they_started(self):
        for stop in LADDER:
            if stop.name in ("router", "tunnel"):
                continue
            self.assertEqual(stop.start_phase, stop.final_phase, stop.name)

    def test_the_ladder_still_cannot_reach_the_pipe_commit(self):
        self.assertNotIn("pipe", STOP_NAMES)
        self.assertEqual(STOP_NAMES[-1], "tunnel")


class FakeM1n1:
    """Minimal Type5 proxy stand-in: a phase, a run id, and honest replies."""

    def __init__(self, phase_after_start, *, available=True, start_result=0,
                 status_byte0=None, data_status=0x96800013,
                 tunnel_lane_ok=None):
        self.phase = 0
        self.run_id = 7
        self.phase_after_start = phase_after_start
        self.available = available
        self.start_result = start_result
        # The real hpm1 sample the user's SSD produced: plug present, flipped,
        # Source, DFP, vconn -> STATUS 0x100280ff, byte 0 == 0xff.
        self.status_byte0 = status_byte0
        self.data_status = data_status
        # None = any lane adapter succeeds; an int = only that lane does.
        self.tunnel_lane_ok = tunnel_lane_ok
        self.requests = []

    def evaluate(self, _source):
        return {"ok": True}

    def call(self, _scope, _method, args, _kwargs):
        selector = args[0]
        self.requests.append(tuple(args))
        if selector == 0x1506:
            if self.status_byte0 is None:
                return {"value": 0xFFFFFFFFFFFFFFFF}
            return {"value": (1 << 40) | (self.status_byte0 << 32)
                             | self.data_status}
        if selector == 0x150D:
            if not self.available:
                return {"value": 0xFFFFFFFFFFFFFFFF}
            return {"value": {
                0: (self.phase << 32),
                1: 0, 2: 0, 3: 0, 4: self.run_id,
            }[args[2]]}
        if selector == 0x1507:
            self.run_id += 1
            self.phase = self.phase_after_start
            return {"value": self.start_result}
        if selector == 0x1508:
            self.phase = 0
            return {"value": 0}
        if selector == 0x150C:
            self.phase = PHASE_ROUTER_READY
            return {"value": 0}
        if selector == 0x150E:
            self.phase = PHASE_TUNNEL_READY
            return {"value": 0}
        if selector == 0x1511:
            # Device-targeted tunnel: (selector, port, lane_adapter,
            # host_usb3_down). `tunnel_lane_ok` names which lane the fake
            # device is behind, so a test can exercise the "lane 1 fails, lane
            # 2 succeeds" retry the real hardware may need.
            if self.tunnel_lane_ok is not None and args[2] != self.tunnel_lane_ok:
                return {"value": (1 << 64) - 1}
            self.phase = PHASE_TUNNEL_READY
            return {"value": 0}
        raise AssertionError(f"unexpected selector {selector:#x}")


class OrientationTests(unittest.TestCase):
    """Orientation must come from the CD3217, never from a flag default.

    The user's SSD measured `STATUS = 0x100280ff` on hpm1 -- plug present,
    Source, DFP, vconn, and **flipped**. A `store_true --flipped` defaulting to
    False would have programmed the opposite lanes on every run that did not
    remember to pass it, which is the exact failure this port was burned by.
    """

    LIVE_USB4_FLIPPED = 0xFF        # STATUS byte 0 of 0x100280ff
    LIVE_USB4_NORMAL = 0xEF         # same contract, bit 4 clear

    def measurement(self, byte0):
        return Usb4Ladder(FakeM1n1(0, status_byte0=byte0)).link_state(1)

    def test_a_live_flipped_contract_decodes_every_field(self):
        state = self.measurement(self.LIVE_USB4_FLIPPED)

        self.assertTrue(state["available"])
        self.assertTrue(state["plug_present"])
        self.assertTrue(state["flipped"])
        self.assertTrue(state["source"])
        self.assertTrue(state["dfp"])
        self.assertTrue(state["usb4"])
        self.assertTrue(state["usb2"])
        self.assertFalse(state["usb3"])

    def test_an_unasserted_run_uses_the_measured_orientation(self):
        resolved = Usb4Ladder.resolve_orientation(
            self.measurement(self.LIVE_USB4_FLIPPED), None
        )

        self.assertTrue(resolved["flipped"])
        self.assertEqual(resolved["source"], "measured")

    def test_a_measurement_overrides_nothing_when_it_agrees(self):
        resolved = Usb4Ladder.resolve_orientation(
            self.measurement(self.LIVE_USB4_NORMAL), False
        )

        self.assertFalse(resolved["flipped"])
        self.assertEqual(resolved["source"], "measured")

    def test_a_contradicted_assertion_is_refused_not_resolved(self):
        resolved = Usb4Ladder.resolve_orientation(
            self.measurement(self.LIVE_USB4_FLIPPED), False
        )

        self.assertIsNone(resolved["flipped"])
        self.assertEqual(resolved["source"], "contradiction")

    def test_an_unmeasurable_port_never_claims_a_measured_orientation(self):
        resolved = Usb4Ladder.resolve_orientation(
            self.measurement(None), True
        )

        self.assertTrue(resolved["flipped"])
        self.assertEqual(resolved["source"], "unmeasured-operator-value")

    def test_the_ladder_refuses_to_power_anything_on_a_contradiction(self):
        m1n1 = FakeM1n1(PHASE_POWERED, status_byte0=self.LIVE_USB4_FLIPPED)

        result = Usb4Ladder(m1n1).run(1, "state7", False, None)

        self.assertFalse(result["ok"])
        self.assertEqual(result["failed_error"], "orientation-contradiction")
        self.assertNotIn(
            0x1507, [request[0] for request in m1n1.requests],
            "firmware_start must not run on an unresolved orientation",
        )

    def test_the_ladder_programs_the_measured_orientation(self):
        m1n1 = FakeM1n1(PHASE_POWERED, status_byte0=self.LIVE_USB4_FLIPPED)

        result = Usb4Ladder(m1n1).run(1, "state7", None, None)

        self.assertTrue(result["ok"], result)
        self.assertTrue(result["flipped"])
        self.assertEqual(result["orientation_source"], "measured")
        start = next(r for r in m1n1.requests if r[0] == 0x1507)
        # (selector, port, bundle, size, flipped, thunderbolt, diagnostic_stop)
        self.assertEqual(len(start), 7, "firmware_start proxy ABI changed")
        self.assertEqual(start[4], 1, "measured flip did not reach the proxy")

    def test_all_three_complexes_are_sampled_not_just_the_one_under_test(self):
        """One port cannot tell "this port lost its contract" from "HPM init
        never ran at all"; all four failed identically last time."""
        m1n1 = FakeM1n1(PHASE_POWERED, status_byte0=self.LIVE_USB4_FLIPPED)

        result = Usb4Ladder(m1n1).run(1, "state7", None, None)

        sample = next(s for s in result["steps"] if s["kind"] == "link_state")
        self.assertEqual(sorted(sample["ports"]), ["0", "1", "2"])


class TransportTests(unittest.TestCase):
    """TBT vs native USB4 is measured, not defaulted.

    `--thunderbolt` was the second instance of the `--flipped` defect: a bare
    `store_true` whose absence asserted "this link is not Thunderbolt", fed
    straight into `ATCPHY_MODE_TBT` vs `ATCPHY_MODE_USB4`.
    """

    LIVE_USB4 = 0x96800013      # the real hpm1 sample: usb4=1, tbt=0
    LIVE_TBT = 0x00010013       # tbt=1, usb4=0
    BOTH = 0x00810013
    NEITHER = 0x00000013

    def measurement(self, data_status):
        return Usb4Ladder(
            FakeM1n1(0, status_byte0=0xEF, data_status=data_status)
        ).link_state(1)

    def test_the_real_sample_measures_native_usb4_not_thunderbolt(self):
        state = self.measurement(self.LIVE_USB4)

        self.assertTrue(state["usb4"])
        self.assertFalse(state["tbt"])

    def test_an_unasserted_run_uses_the_measured_transport(self):
        resolved = Usb4Ladder.resolve_transport(
            self.measurement(self.LIVE_TBT), None
        )

        self.assertTrue(resolved["thunderbolt"])
        self.assertEqual(resolved["source"], "measured")

    def test_a_contradicted_assertion_is_refused(self):
        resolved = Usb4Ladder.resolve_transport(
            self.measurement(self.LIVE_USB4), True
        )

        self.assertIsNone(resolved["thunderbolt"])
        self.assertEqual(resolved["source"], "contradiction")

    def test_a_link_claiming_both_transports_is_refused(self):
        resolved = Usb4Ladder.resolve_transport(self.measurement(self.BOTH), None)

        self.assertIsNone(resolved["thunderbolt"])
        self.assertEqual(resolved["source"], "contradiction")

    def test_a_link_with_neither_transport_is_refused_not_defaulted(self):
        """`not TBT` must not be read as `therefore USB4`."""
        resolved = Usb4Ladder.resolve_transport(
            self.measurement(self.NEITHER), None
        )

        self.assertIsNone(resolved["thunderbolt"])
        self.assertEqual(resolved["source"], "no-contract")

    def test_an_unmeasurable_port_never_claims_a_measured_transport(self):
        resolved = Usb4Ladder.resolve_transport(
            Usb4Ladder(FakeM1n1(0)).link_state(1), False
        )

        self.assertFalse(resolved["thunderbolt"])
        self.assertEqual(resolved["source"], "unmeasured-operator-value")

    def test_the_ladder_programs_the_measured_transport(self):
        m1n1 = FakeM1n1(PHASE_POWERED, status_byte0=0xEF,
                        data_status=self.LIVE_TBT)

        result = Usb4Ladder(m1n1).run(1, "state7", None, None)

        self.assertTrue(result["ok"], result)
        self.assertTrue(result["thunderbolt"])
        self.assertEqual(result["transport_source"], "measured")
        start = next(r for r in m1n1.requests if r[0] == 0x1507)
        self.assertEqual(start[5], 1, "measured TBT did not reach the proxy")

    def test_the_ladder_powers_nothing_on_a_transport_contradiction(self):
        m1n1 = FakeM1n1(PHASE_POWERED, status_byte0=0xEF,
                        data_status=self.LIVE_USB4)

        result = Usb4Ladder(m1n1).run(1, "state7", None, True)

        self.assertFalse(result["ok"])
        self.assertEqual(result["failed_error"], "transport-contradiction")
        self.assertNotIn(0x1507, [r[0] for r in m1n1.requests])


class LadderPhaseVerificationTests(unittest.TestCase):
    def run_stop(self, stop, phase_after_start, **kwargs):
        m1n1 = FakeM1n1(phase_after_start, **kwargs)
        kwargs.setdefault("status_byte0", 0xEF)
        return m1n1, Usb4Ladder(m1n1).run(1, stop, None, None)

    def test_landing_on_the_expected_phase_is_a_success(self):
        _, result = self.run_stop("state7", PHASE_POWERED)

        self.assertTrue(result["ok"])
        self.assertTrue(result["phase_verified"])
        self.assertEqual(result["expected_phase_name"], "POWERED")

    def test_state5_landing_on_the_failed_sentinel_is_a_success(self):
        """The sentinel is this stop's landing site, not a fault."""
        _, result = self.run_stop("state5", PHASE_FAILED)

        self.assertTrue(result["ok"], result)
        self.assertEqual(result["expected_phase_name"], "FAILED")

    def test_a_zero_return_that_lands_elsewhere_is_not_a_success(self):
        """The whole point: `ok` used to be `firmware_start returned 0`."""
        m1n1, result = self.run_stop("state7", PHASE_PHY_PREPARED)

        self.assertFalse(result["ok"])
        self.assertEqual(result["failed_error"], "phase-mismatch")
        self.assertIn("PHY_PREPARED", result["failed_detail"])
        self.assertIn("POWERED", result["failed_detail"])
        self.assertIn(
            0x1508, [request[0] for request in m1n1.requests],
            "a mismatch must still take the fixed-order teardown",
        )

    def test_a_stop_that_ran_further_than_asked_is_not_a_success(self):
        _, result = self.run_stop("state5", PHASE_CONTROL_READY)

        self.assertFalse(result["ok"])
        self.assertEqual(result["failed_error"], "phase-mismatch")

    def test_an_image_without_the_status_abi_reports_unverified_not_verified(self):
        _, result = self.run_stop("state7", PHASE_POWERED, available=False)

        self.assertTrue(result["ok"])
        self.assertFalse(result["phase_verified"])

    def test_the_router_stop_requires_router_ready(self):
        _, result = self.run_stop("router", PHASE_CONTROL_READY)

        self.assertTrue(result["ok"], result)
        self.assertEqual(result["expected_phase_name"], "ROUTER_READY")

    def test_the_tunnel_stop_requires_tunnel_ready(self):
        _, result = self.run_stop("tunnel", PHASE_CONTROL_READY)

        self.assertTrue(result["ok"], result)
        self.assertEqual(result["expected_phase_name"], "TUNNEL_READY")

    def test_preflight_claims_no_phase_at_all(self):
        _, result = self.run_stop("preflight", PHASE_OFF)

        self.assertTrue(result["ok"])
        self.assertIsNone(result["phase_verified"])
        self.assertIsNone(result["expected_phase"])


if __name__ == "__main__":
    unittest.main()
