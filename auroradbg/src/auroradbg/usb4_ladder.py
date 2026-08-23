# Copyright (c) 2026 Aurora Silicon

"""Bounded USB4 / Apple Type5 ACIO phase ladder.

One agent-safe command that walks the left boot port's USB4 bring-up in
named, bounded stops and stops well short of anything irreversible.

Design rules this module exists to enforce:

* Stop ``preflight`` performs **no** writes, no power-state change, no PHY
  arming and no mux write.  It reads only always-on PMGR registers, and it
  reaches ACIO MMIO exclusively when that ACIO's real clock gates already
  read ACTUAL=ACTIVE.  "It is gated" is a valid, useful answer.
* The ladder **never** commits the PIPE mux.  There is deliberately no stop
  that reaches ``0x11``; that remains unreachable from here by construction.
* Every stop can be followed by ``abort``, whose ordering is fixed:
  rings stopped -> DART unmapped -> ``Fact(0)`` -> ACIO powered down -> PHY
  parked on DUMMY.  That order is a DMA-quiescence requirement, not a
  stylistic choice: releasing the DART clock vote while mappings are live is
  a use-after-gate, and Apple's own force-inactive flag skips the
  "is any mapper still enabled?" scan.
* Failures are reported with m1n1's bounded phase telemetry rather than a
  generic error, so a stop that fails names the hardware condition.
"""

from __future__ import annotations

from typing import NamedTuple

# Proxy selectors; keep in sync with m1n1 src/proxy.h.
P_ATCPHY_READ_LINK_STATE = 0x1506
P_ACIO_TYPE5_FW_START = 0x1507
P_ACIO_TYPE5_ABORT = 0x1508
P_ACIO_TYPE5_PHASE = 0x1509
P_ACIO_TYPE5_ROUTER_CONFIGURE = 0x150C
P_ACIO_TYPE5_STATUS = 0x150D
P_ACIO_TYPE5_USB3_TUNNEL = 0x150E
P_ACIO_TYPE5_SCAN_DEVICE = 0x150F
P_ACIO_TYPE5_PIPE_COMMIT = 0x1510
P_ACIO_TYPE5_USB3_TUNNEL_DEVICE = 0x1511

# Keep in sync with enum acio_type5_runtime_phase (m1n1 src/acio.h).
PHASE_OFF = 0
PHASE_PHY_PREPARED = 1
PHASE_POWERED = 2
PHASE_FW_READY = 3
PHASE_CONTROL_READY = 4
PHASE_ROUTER_READY = 5
PHASE_TUNNEL_READY = 6
PHASE_PIPE_COMMITTED = 7
PHASE_FAILED = 8

PHASES = {
    PHASE_OFF: "OFF", PHASE_PHY_PREPARED: "PHY_PREPARED",
    PHASE_POWERED: "POWERED", PHASE_FW_READY: "FW_READY",
    PHASE_CONTROL_READY: "CONTROL_READY", PHASE_ROUTER_READY: "ROUTER_READY",
    PHASE_TUNNEL_READY: "TUNNEL_READY", PHASE_PIPE_COMMITTED: "PIPE_COMMITTED",
    PHASE_FAILED: "FAILED",
}


def phase_name(phase) -> str:
    if phase is None:
        return "UNKNOWN"
    return PHASES.get(phase, f"UNKNOWN_{phase}")


# CD3217 STATUS byte 0 and DATA_STATUS fields (m1n1 src/tps6598x.h).  Every
# role/orientation field the boot gate needs lives in STATUS byte 0, which is
# exactly what the P_ATCPHY_READ_LINK_STATE selector-0 reply carries.
STATUS_PLUG_PRESENT = 1 << 0
STATUS_PLUG_UPSIDE_DOWN = 1 << 4
STATUS_PORTROLE = 1 << 5          # 1 = Source
STATUS_DATAROLE = 1 << 6          # 1 = DFP / host
STATUS_VCONN = 1 << 7

DATA_CONNECTION = 1 << 0
DATA_USB2_CONNECTION = 1 << 4
DATA_USB3_CONNECTION = 1 << 5
DATA_DP_CONNECTION = 1 << 8
DATA_TBT_CONNECTION = 1 << 16
DATA_USB4_CONNECTION = 1 << 23

# Mirror of m1n1's `acio_type5_error_name()` (src/acio_type5.c).  A test parses
# that function and requires exact equality, because a decoder that silently
# says `unknown-0x0a01` for a real error turns a diagnosed failure into a
# mystery -- and it does so precisely on the paths we exercise least, which are
# the ones a scarce cabled run is spent on.
ERRORS = {
    0x0000: "none",
    0x0101: "bad-index", 0x0102: "bad-phase", 0x0103: "resource-discovery",
    0x0201: "power-state5", 0x0202: "power-state7", 0x0203: "cio-reconfig",
    0x0301: "phy-prepare",
    0x0401: "fw-bundle", 0x0402: "fw-copy", 0x0403: "fw-release",
    0x0404: "fw-ready-timeout", 0x0405: "fw-absent", 0x0406: "fw-bus-error",
    0x0501: "tunables",
    0x0601: "ctrl-sid-layout", 0x0602: "ctrl-path-count",
    0x0603: "ctrl-dart-init", 0x0604: "ctrl-dart-force-active",
    0x0605: "ctrl-alloc", 0x0606: "ctrl-iova", 0x0607: "ctrl-map",
    0x0608: "ctrl-enable", 0x0609: "ctrl-disable-done",
    0x0701: "cfg-busy", 0x0702: "cfg-pack", 0x0703: "cfg-descriptor",
    0x0704: "cfg-tx-timeout", 0x0705: "cfg-rx-timeout",
    0x0706: "cfg-rx-length", 0x0707: "cfg-rx-pdf", 0x0708: "cfg-rx-reject",
    0x0709: "cfg-ring-advance", 0x070a: "cfg-rx-router-error",
    0x0801: "router-poll-ready", 0x0802: "router-read",
    0x0803: "router-write", 0x0804: "router-poll-ack", 0x0805: "router-state",
    0x0901: "tunnel-state", 0x0902: "pipe-commit", 0x0903: "pipe-readback",
    0x0904: "tunnel-adapter-capability",
    0x0a01: "scan-route", 0x0a02: "scan-router-header",
    0x0a03: "scan-maxport", 0x0a04: "scan-adapter",
    0x0a05: "scan-no-usb3-up", 0x0a06: "scan-not-lane-adapter",
    0x0a07: "scan-lane-capability", 0x0a08: "scan-link-not-ready",
}
ERROR_GROUPS = {
    0x01: "resources", 0x02: "power", 0x03: "phy", 0x04: "firmware",
    0x05: "tunables", 0x06: "control-ring", 0x07: "config", 0x08: "router",
    0x09: "tunnel", 0x0a: "device-scan",
}


def error_name(code: int) -> str:
    """Decode an error code; never raises, never returns None."""
    if code in ERRORS:
        return ERRORS[code]
    group = ERROR_GROUPS.get((code >> 8) & 0xFF)
    if group is not None:
        return f"unknown-{group}-{code:#06x}"
    return f"unknown-{code:#06x}"


class Stop(NamedTuple):
    """One ladder stop and the phase it is DEFINED to land on.

    ``arg`` is m1n1's ``diagnostic_stop`` value; None means the stop is not a
    ``firmware_start`` call at all.

    ``start_phase`` is the phase immediately after ``firmware_start`` returns
    for this stop, and ``final_phase`` the phase after the stop's remaining
    steps.  They differ only where the stop issues further selectors: the
    router and tunnel stops both run a full ``firmware_start`` (arg 0) and
    then advance the runtime themselves.

    Both were read off ``acio_type5_firmware_start`` line by line rather than
    inferred from the stop's name, because two of them are counter-intuitive:

    * ``resources`` deliberately ends at **OFF**, not at some "discovered"
      phase.  It is the deepest stop that leaves the machine exactly as it was
      found -- ADT parsing only, no PMGR/MMIO/DART/PHY -- so OFF is the honest
      answer and the function sets it explicitly before returning.
    * ``state5`` returns while ``phase`` is still the **FAILED** sentinel that
      ``firmware_start`` writes on entry to the mutating section.  The
      assignments that overwrite it (PHY_PREPARED, POWERED) come *after* the
      ``diagnostic_stop == 2`` return.  FAILED here is therefore a landing
      site, not a fault -- which is exactly why the phase alone cannot be
      trusted: it is checked together with a zero return, ``error == none``
      and an advanced ``run_id``, and that combination does identify the stop.

    ``phy`` and ``state7`` are ordinary: their phase assignment precedes their
    return, so they land on PHY_PREPARED and POWERED respectively.  FW_READY
    is never a resting phase for any stop; it exists only between the tunable
    apply and ``acio_control_start`` inside a full run.
    """

    name: str
    arg: int | None
    start_phase: int | None
    final_phase: int | None
    description: str


# Ordered ladder.
#
# NOTE the diagnostic_stop numbers are NOT in ladder order -- they are a
# pre-existing m1n1 ABI (2=state5, 1=PHY, 3=state7, 0=full, 6=discovery).
# The ladder order below is the real depth order and is what callers use.
LADDER = [
    Stop("preflight", None, None, None,
         "read-only sample; touches nothing"),
    Stop("resources", 6, PHASE_OFF, PHASE_OFF,
         "ADT discovery and validation only; no PMGR, MMIO, DART or PHY"),
    Stop("state5", 2, PHASE_FAILED, PHASE_FAILED,
         "ACIO power state 5 (PWRGATE) on gates 1,2,0"),
    Stop("phy", 1, PHASE_PHY_PREPARED, PHASE_PHY_PREPARED,
         "routed USB4/TBT PHY prepared; PIPE mux still DUMMY"),
    Stop("state7", 3, PHASE_POWERED, PHASE_POWERED,
         "ACIO power state 7 (ACTIVE) on gates 0,1,2 plus CIO reconfig pulse"),
    Stop("control", 0, PHASE_CONTROL_READY, PHASE_CONTROL_READY,
         "firmware adopted, tunables applied, DART and control ring live"),
    Stop("router", 0, PHASE_CONTROL_READY, PHASE_ROUTER_READY,
         "root router configured (ROUTER_CS_6 bit 24) and topology written"),
    Stop("tunnel", 0, PHASE_CONTROL_READY, PHASE_TUNNEL_READY,
         "bidirectional USB3 tunnel active; PIPE still DUMMY"),
]
# The ladder deliberately ENDS here. There is no stop that commits the PIPE
# mux to 0x11, so `--stop pipe` is rejected by argparse rather than by a
# runtime check -- unreachable by construction, not by convention.
STOP_NAMES = [stop.name for stop in LADDER]
if PHASE_PIPE_COMMITTED in {stop.final_phase for stop in LADDER}:
    # Not an `assert`: `python -O` strips those, and a guarantee that can be
    # optimised away is not a guarantee.
    raise RuntimeError(
        "a USB4 ladder stop declares PIPE_COMMITTED as its landing phase; the "
        "ladder must not be able to commit the PIPE mux to 0x11"
    )
_STOP_INDEX = {name: i for i, name in enumerate(STOP_NAMES)}


def stop_depth(name: str) -> int:
    if name not in _STOP_INDEX:
        raise ValueError(
            f"unknown USB4 ladder stop {name!r}; valid stops are {', '.join(STOP_NAMES)}"
        )
    return _STOP_INDEX[name]


class Usb4Ladder:
    """Drives the bounded ladder over an existing m1n1 proxy session.

    ``m1n1`` is the service's m1n1 controller; only ``call`` is used, so this
    class performs no transport work of its own and cannot bypass the
    service's single-owner discipline.
    """

    def __init__(self, m1n1, down_adapter: int | None = None, up_route: int = 0,
                 up_adapter: int = 1, lane_adapters=None):
        self.m1n1 = m1n1
        if down_adapter is None or lane_adapters is None:
            from .config import Config
            from .target import TargetSpec

            target = TargetSpec.load(Config.defaults())
            down_adapter = (
                target.usb4_down_adapter if down_adapter is None else down_adapter
            )
            lane_adapters = (
                target.usb4_lane_adapters if lane_adapters is None else lane_adapters
            )
        # The target profile owns router adapter topology. The up side needs
        # an attached device router, so explicit overrides remain supported.
        self.down_adapter = down_adapter
        self.up_route = up_route
        self.up_adapter = up_adapter
        # Adapters 1 and 2 are the host router's LANE adapters (portmap
        # 0x00000001). Which one carries the SSD is NOT known: the only plug
        # event observed so far was port 5, a DP adapter. The device scan fails
        # closed on a wrong argument, so both are tried in order rather than
        # one being guessed and asserted.
        self.lane_adapters = tuple(lane_adapters)
        # Every m1n1 console block emitted during this run, in order. Attached
        # to the run result so a failure is diagnosable from the JSON alone.
        self.console: list[str] = []

    # ---------------------------------------------------------------- proxy
    def _request(self, *args) -> int:
        """One proxy request, unwrapped to the raw integer reply.

        `M1n1Controller.call` returns {"value": ..., "output": ...} so that
        captured m1n1 console output survives alongside the result; the
        selectors here are all scalar, so unwrap and fail loudly rather than
        silently arithmetic-ing on a dict.
        """
        reply = self.m1n1.call("p", "request", list(args), {})
        if isinstance(reply, dict):
            # MEASURED 2026-08-06: every USB4 diagnosis so far has lived in the
            # m1n1 console block and been thrown away here, three rounds running
            # -- the ACIO forensics, the decoded router error, and the link-poll
            # first/last observation were all invisible in the ladder's own JSON.
            # A selector's integer reply is the *least* informative part of a
            # step that prints its reasoning to the TTY.
            console = reply.get("output")
            if console:
                self.console.append(console)
        value = reply["value"] if isinstance(reply, dict) else reply
        if isinstance(value, bool) or not isinstance(value, int):
            raise RuntimeError(
                f"m1n1 proxy request{tuple(args)} returned {value!r} "
                f"({type(value).__name__}), expected an integer reply"
            )
        return value

    def status(self, port: int) -> dict:
        raw = [self._request(P_ACIO_TYPE5_STATUS, port, sel) for sel in range(5)]
        if any(v == 0xFFFFFFFFFFFFFFFF for v in raw):
            return {
                "port": port,
                "available": False,
                "detail": "m1n1 rejected the Type5 status selector; the resident "
                          "image predates the telemetry ABI",
            }
        phase = (raw[0] >> 32) & 0xFFFFFFFF
        error = raw[0] & 0xFFFFFFFF
        return {
            "port": port,
            "available": True,
            "phase": phase,
            "phase_name": phase_name(phase),
            "error": error,
            "error_name": error_name(error),
            "error_detail": (raw[1] >> 32) & 0xFFFFFFFF,
            "error_count": raw[1] & 0xFFFFFFFF,
            "config_requests": (raw[2] >> 32) & 0xFFFFFFFF,
            "config_failures": raw[2] & 0xFFFFFFFF,
            "router_state": raw[3] & 0xFFFFFFFF,
            # Monotonic per-port counter, bumped on every firmware_start entry.
            # Phase and error names recur across runs, so they cannot identify
            # WHICH run produced a result; this can.
            "run_id": raw[4] & 0xFFFFFFFF,
        }

    def abort(self, port: int) -> dict:
        """Fixed-order teardown. Safe to call from any stop, including a
        failed one, and safe to call twice."""
        result = self._request(P_ACIO_TYPE5_ABORT, port)
        signed = result - (1 << 64) if result >= (1 << 63) else result
        after = self.status(port)
        return {
            "port": port,
            "aborted": signed == 0,
            "returned": signed,
            "status": after,
            "order": "rings stopped -> DART unmapped -> Fact(0) -> ACIO powered "
                     "down -> PHY parked on DUMMY",
        }

    # ------------------------------------------------------- CD3217 contract
    def link_state(self, port: int) -> dict:
        """One bounded read-only CD3217 STATUS + DATA_STATUS sample.

        No HPM command, no write.  Kept out of `preflight()` on purpose:
        that probe's contract is "not one write, not even the i2c0 clock
        gate", and this read needs the I2C bus.  Weakening a fail-closed
        contract to reuse it is how those contracts stop meaning anything.
        """
        raw = self._request(P_ATCPHY_READ_LINK_STATE, port, 0)
        if raw == 0xFFFFFFFFFFFFFFFF or not raw & (1 << 40):
            return {
                "port": port,
                "available": False,
                "detail": "CD3217 STATUS/DATA_STATUS read failed. If m1n1's "
                          "boot log also shows `tps6598x_powerup failed`, the "
                          "controller was never told the host is in S0 and may "
                          "have dropped its contract -- that is the defect, not "
                          "an absent device.",
            }
        status = (raw >> 32) & 0xFF
        data = raw & 0xFFFFFFFF
        return {
            "port": port,
            "available": True,
            "status_byte0": status,
            "data_status": data,
            "plug_present": bool(status & STATUS_PLUG_PRESENT),
            "flipped": bool(status & STATUS_PLUG_UPSIDE_DOWN),
            "source": bool(status & STATUS_PORTROLE),
            "dfp": bool(status & STATUS_DATAROLE),
            "vconn": bool(status & STATUS_VCONN),
            "data_connection": bool(data & DATA_CONNECTION),
            "usb2": bool(data & DATA_USB2_CONNECTION),
            "usb3": bool(data & DATA_USB3_CONNECTION),
            "dp": bool(data & DATA_DP_CONNECTION),
            "tbt": bool(data & DATA_TBT_CONNECTION),
            "usb4": bool(data & DATA_USB4_CONNECTION),
        }

    def link_states(self, ports=(0, 1, 2)) -> dict:
        """Sample every Type-C complex, not just the one under test.

        All three CD3217s failed identically last time, so one port's reading
        cannot distinguish "this port lost its contract" from "the whole HPM
        init never ran".  Three readings can.
        """
        return {
            "kind": "link_state",
            "mutating": False,
            "ports": {str(port): self.link_state(port) for port in ports},
        }

    @staticmethod
    def resolve_transport(measurement: dict, requested: bool | None) -> dict:
        """Decide TBT vs native USB4, and say where the answer came from.

        Same defect shape as orientation, and it was live: `--thunderbolt` was
        a bare `store_true`, so *omitting* it asserted "this link is not
        Thunderbolt" -- a claim about a negotiated contract that nothing had
        verified. m1n1 turns the value straight into
        `ATCPHY_MODE_TBT` vs `ATCPHY_MODE_USB4`, so the false default programs
        a PHY mode on an unchecked premise.

        It is measurable and we already sample it: DATA_STATUS bit 16 is
        TBT_CONNECTION and bit 23 is USB4_CONNECTION.
        """
        if not measurement.get("available"):
            return {
                "thunderbolt": bool(requested),
                "source": "unmeasured-operator-value",
                "detail": (
                    "transport could NOT be measured; using the operator value "
                    f"({bool(requested)}). The PHY mode this run programs rests "
                    "on an unverified premise."
                ),
            }
        tbt = bool(measurement["tbt"])
        usb4 = bool(measurement["usb4"])
        if tbt and usb4:
            return {
                "thunderbolt": None,
                "source": "contradiction",
                "detail": (
                    f"DATA_STATUS {measurement['data_status']:#010x} asserts BOTH "
                    "TBT_CONNECTION (bit 16) and USB4_CONNECTION (bit 23). A "
                    "link is one or the other; refusing to pick."
                ),
            }
        if not tbt and not usb4:
            return {
                "thunderbolt": None,
                "source": "no-contract",
                "detail": (
                    f"DATA_STATUS {measurement['data_status']:#010x} reports "
                    "neither TBT_CONNECTION nor USB4_CONNECTION. There is no "
                    "tunnelled transport on this port to bring up."
                ),
            }
        if requested is not None and requested != tbt:
            return {
                "thunderbolt": None,
                "source": "contradiction",
                "detail": (
                    f"operator asserted thunderbolt={requested} but the CD3217 "
                    f"measured TBT={tbt}, USB4={usb4} "
                    f"(DATA_STATUS {measurement['data_status']:#010x}). "
                    "Refusing: one of these is wrong and either choice programs "
                    "a PHY mode on an unverified premise."
                ),
            }
        return {
            "thunderbolt": tbt,
            "source": "measured",
            "detail": (
                f"DATA_STATUS {measurement['data_status']:#010x} "
                f"(TBT={tbt}, USB4={usb4})"
            ),
        }

    @staticmethod
    def resolve_orientation(measurement: dict, requested: bool | None) -> dict:
        """Decide the orientation to program, and say where it came from.

        Measured orientation wins. `requested` is an operator ASSERTION, not
        the source of truth: guessed orientation is on this project's
        do-not-revive list, and defaulting a `store_true` flag to False is a
        guess wearing a default's clothing.

        A measurement that contradicts an explicit assertion is refused rather
        than silently resolved either way -- one of the two is wrong, and
        programming the wrong lanes is the exact failure this port was burned
        by before.
        """
        if measurement.get("available"):
            measured = bool(measurement["flipped"])
            if requested is not None and requested != measured:
                return {
                    "flipped": None,
                    "source": "contradiction",
                    "detail": (
                        f"operator asserted flipped={requested} but the CD3217 "
                        f"measured flipped={measured} "
                        f"(STATUS byte0 {measurement['status_byte0']:#04x}). "
                        f"Refusing: one of these is wrong and either choice "
                        f"programs lanes on an unverified premise."
                    ),
                }
            return {
                "flipped": measured,
                "source": "measured",
                "detail": f"CD3217 STATUS byte0 {measurement['status_byte0']:#04x}",
            }
        return {
            "flipped": bool(requested),
            "source": "unmeasured-operator-value",
            "detail": (
                "orientation could NOT be measured; using the operator value "
                f"({bool(requested)}). This run's lane routing rests on an "
                "unverified premise and must not be reported as a measured "
                "orientation."
            ),
        }

    # ------------------------------------------------------------- preflight
    def preflight(self) -> dict:
        """Strictly read-only. No writes, no power-state change, no PHY
        arming, no mux write, and no clock gate is enabled."""
        from .usb4_preflight import PREFLIGHT_SOURCE

        return {
            "kind": "preflight",
            "mutating": False,
            "result": self.m1n1.evaluate(PREFLIGHT_SOURCE),
        }

    # ------------------------------------------------------------------ run
    def run(self, port: int, stop: str, flipped: bool | None,
            thunderbolt: bool) -> dict:
        """Run the ladder and attach the m1n1 console to whatever it returns.

        `_run` has a dozen early returns, one per rung that can fail closed.
        Attaching the console at each of them is how it would get forgotten on
        the next one added, so it is attached here instead -- including on the
        exception path, where the console is the only evidence that exists.
        """
        self.console = []
        try:
            result = self._run(port, stop, flipped, thunderbolt)
        except Exception as exc:
            raise RuntimeError(
                "".join(self.console) + f"\nusb4 ladder raised: {exc!r}"
            ) from exc
        if isinstance(result, dict):
            result["console"] = "".join(self.console)
        return result

    def _run(self, port: int, stop: str, flipped: bool | None,
             thunderbolt: bool) -> dict:
        depth = stop_depth(stop)
        steps = []

        if depth == 0:
            # No firmware_start, so there is no landing phase to verify and
            # none is claimed.  The CD3217 sample is still taken: it is the
            # cheapest way to answer "is the contract there right now?".
            return {
                "port": port, "stop": stop, "ok": True,
                "expected_phase": None, "phase_verified": None,
                "steps": [self.preflight(), self.link_states()],
            }

        # Always take the read-only sample first: it is free, it cannot
        # perturb anything, and it captures the adopt-vs-power-cycle datum
        # (rc+0xa8 readiness) BEFORE we touch power on every single run.
        steps.append(self.preflight())

        # Re-measure every Type-C complex BEFORE anything is powered or
        # routed.  The orientation programmed into the PHY comes from here,
        # never from a flag default.
        measurements = self.link_states()
        steps.append(measurements)
        measurement = measurements["ports"][str(port)]
        orientation = self.resolve_orientation(measurement, flipped)
        steps.append({
            "kind": "orientation",
            "flipped": orientation["flipped"],
            "orientation_source": orientation["source"],
            "detail": orientation["detail"],
        })
        if orientation["source"] == "contradiction":
            return {
                "port": port, "stop": stop, "ok": False,
                "failed_error": "orientation-contradiction",
                "failed_detail": orientation["detail"],
                "pipe_committed": False, "steps": steps,
            }
        flipped = orientation["flipped"]

        transport = self.resolve_transport(measurement, thunderbolt)
        steps.append({
            "kind": "transport",
            "thunderbolt": transport["thunderbolt"],
            "transport_source": transport["source"],
            "detail": transport["detail"],
        })
        if transport["source"] in ("contradiction", "no-contract"):
            return {
                "port": port, "stop": stop, "ok": False,
                "failed_error": f"transport-{transport['source']}",
                "failed_detail": transport["detail"],
                "pipe_committed": False, "steps": steps,
            }
        thunderbolt = transport["thunderbolt"]

        # Each ladder invocation must start from a known state.  m1n1's
        # firmware_start deliberately refuses re-entry from a live phase
        # (returning bad-phase), so walking the ladder stop-by-stop would
        # otherwise fail on the second invocation with the previous run's
        # power still applied.  Quiesce first; the abort path is the same
        # fixed-order teardown used on failure.
        current = self.status(port)
        if current.get("available") and current.get("phase", 0) != 0:
            steps.append({
                "kind": "pre_abort",
                "reason": f"previous run left phase {current.get('phase_name')}; "
                          "quiescing so this stop starts from OFF",
                "result": self.abort(port),
            })

        target = LADDER[depth]
        name, arg, description = target.name, target.arg, target.description

        # Latch the run id BEFORE launching. A result is only this run's if the
        # counter strictly advanced; otherwise we are reading residue from a
        # previous run and a stale success would be indistinguishable from a
        # real one.
        before = self.status(port)
        latched = before.get("run_id") if before.get("available") else None

        result = self._request(
            P_ACIO_TYPE5_FW_START, port, 0, 0,
            1 if flipped else 0, 1 if thunderbolt else 0, arg,
        )
        signed = result - (1 << 64) if result >= (1 << 63) else result
        status = self.status(port)

        stale = None
        if latched is not None and status.get("available"):
            observed = status.get("run_id")
            if observed is None or observed <= latched:
                stale = (f"run_id did not advance ({latched} -> {observed}); this "
                         "telemetry is residue from an earlier run, not this one")
        steps.append({
            "kind": "firmware_start",
            "run_id_before": latched,
            "run_id_after": status.get("run_id"),
            "stale": stale,
            "stop": name,
            "description": description,
            "diagnostic_stop": arg,
            "returned": signed,
            "ok": signed == 0,
            "expected_phase": target.start_phase,
            "expected_phase_name": phase_name(target.start_phase),
            "status": status,
        })
        if stale is not None:
            # Refuse to report success on unverifiable telemetry.
            return {
                "port": port, "stop": stop, "ok": False,
                "failed_error": "stale-telemetry", "failed_detail": stale,
                "pipe_committed": False, "steps": steps,
            }
        if signed != 0:
            return self._failed(port, stop, steps)
        mismatch = self._phase_mismatch(
            "firmware_start", target.start_phase, status
        )
        if mismatch is not None:
            return self._failed(port, stop, steps, override=mismatch)

        if stop in ("router", "tunnel"):
            router = self._request(P_ACIO_TYPE5_ROUTER_CONFIGURE, port, 0, 1)
            rsigned = router - (1 << 64) if router >= (1 << 63) else router
            status = self.status(port)
            steps.append({
                "kind": "router_configure",
                "route": 0,
                "returned": rsigned,
                "ok": rsigned == 0,
                "expected_phase": PHASE_ROUTER_READY,
                "expected_phase_name": phase_name(PHASE_ROUTER_READY),
                "status": status,
                "note": "host router only: ROUTER_CS_6 bit 24 readiness poll. The "
                        "CS_5 write and Configuration Valid commit are the "
                        "device-router path and are not issued against route 0.",
            })
            if rsigned != 0:
                return self._failed(port, stop, steps)
            mismatch = self._phase_mismatch(
                "router_configure", PHASE_ROUTER_READY, status
            )
            if mismatch is not None:
                return self._failed(port, stop, steps, override=mismatch)

        if stop == "tunnel":
            # The target profile supplies the host router's USB3 Down adapter.
            # The far end is DISCOVERED, never assumed.
            #
            # This used to pass `up_route=0, up_adapter=1` -- both endpoints on
            # the host router, and adapter 1 is a LANE adapter, not a USB3-Up
            # one. That programmed a host-internal loopback and still reported
            # TUNNEL_READY, because the phase is set after two config writes are
            # ACKed. It is the exact "a signal that correlates is not one that
            # identifies" defect, and it cost a lot of trust in this ladder.
            #
            # m1n1 now scans through the host LANE adapter for the real device
            # router, programs four hops and enables both protocol adapters at
            # their discovered capability-0x04 offsets. The only unknown left is
            # which lane the SSD is on: the scan fails closed on the wrong one,
            # so try each in turn and report which succeeded.
            tsigned = None
            attempts = []
            for lane in self.lane_adapters:
                tunnel = self._request(P_ACIO_TYPE5_USB3_TUNNEL_DEVICE, port,
                                       lane, self.down_adapter)
                tsigned = tunnel - (1 << 64) if tunnel >= (1 << 63) else tunnel
                attempts.append({
                    "lane_adapter": lane,
                    "returned": tsigned,
                    "ok": tsigned == 0,
                    "status": self.status(port),
                })
                if tsigned == 0:
                    break
            status = self.status(port)
            steps.append({
                "kind": "usb3_tunnel_up",
                "down_adapter": self.down_adapter,
                "lane_adapters_tried": [a["lane_adapter"] for a in attempts],
                "lane_adapter": (
                    attempts[-1]["lane_adapter"] if attempts and attempts[-1]["ok"]
                    else None
                ),
                "attempts": attempts,
                "returned": tsigned,
                "ok": tsigned == 0,
                "expected_phase": PHASE_TUNNEL_READY,
                "expected_phase_name": phase_name(PHASE_TUNNEL_READY),
                "status": status,
                "note": "TUNNEL_READY means every step completed against a "
                        "router that answered. It is NOT evidence that a disk "
                        "appeared; only the OS seeing the disk is that.",
            })
            if tsigned != 0:
                return self._failed(port, stop, steps)
            mismatch = self._phase_mismatch(
                "usb3_tunnel_up", PHASE_TUNNEL_READY, status
            )
            if mismatch is not None:
                return self._failed(port, stop, steps, override=mismatch)

        return {
            "port": port,
            "stop": stop,
            "ok": True,
            "pipe_committed": False,
            "expected_phase": target.final_phase,
            "expected_phase_name": phase_name(target.final_phase),
            "flipped": flipped,
            "orientation_source": orientation["source"],
            "thunderbolt": thunderbolt,
            "transport_source": transport["source"],
            # False means "could not check", never "checked and disagreed":
            # a disagreement returns ok=False above.  Old resident images with
            # no Type5 status ABI land here.
            "phase_verified": bool(status.get("available")),
            "note": "PIPE mux remains on DUMMY; this ladder cannot reach 0x11.",
            "steps": steps,
            "status": status,
        }

    @staticmethod
    def _phase_mismatch(step: str, expected: int, status: dict) -> dict | None:
        """Did the runtime land on the phase this stop was asked for?

        A zero return says the call did not fail.  It does not say the runtime
        stopped where the request asked -- an ABI drift, a renumbered
        diagnostic_stop, or an image that ignores the argument all return 0
        while landing somewhere else entirely, and `run_id` cannot tell the
        difference because it advances on every entry.

        Nothing is claimed when the resident image has no status ABI: an
        unreadable phase is reported as unverified, never as agreement.
        """
        if not status.get("available"):
            return None
        observed = status.get("phase")
        if observed == expected:
            return None
        return {
            "failed_error": "phase-mismatch",
            "failed_detail": (
                f"{step} returned 0 but the runtime is in phase "
                f"{phase_name(observed)} ({observed}); this stop is defined to "
                f"land on {phase_name(expected)} ({expected}). The call "
                f"succeeded somewhere other than where it was asked to stop, "
                f"so neither the reached state nor the skipped steps can be "
                f"trusted."
            ),
        }

    def _failed(self, port: int, stop: str, steps: list, override: dict | None = None) -> dict:
        last = steps[-1].get("status", {}) if steps else {}
        steps.append(self.abort(port))
        if override is not None:
            return {
                "port": port,
                "stop": stop,
                "ok": False,
                "failed_phase": last.get("phase_name"),
                "pipe_committed": False,
                "steps": steps,
                **override,
            }
        return {
            "port": port,
            "stop": stop,
            "ok": False,
            "failed_phase": last.get("phase_name"),
            "failed_error": last.get("error_name"),
            "failed_detail": last.get("error_detail"),
            "pipe_committed": False,
            "steps": steps,
        }
