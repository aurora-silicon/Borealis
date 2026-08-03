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

# Proxy selectors; keep in sync with m1n1 src/proxy.h.
P_ACIO_TYPE5_FW_START = 0x1507
P_ACIO_TYPE5_ABORT = 0x1508
P_ACIO_TYPE5_PHASE = 0x1509
P_ACIO_TYPE5_ROUTER_CONFIGURE = 0x150C
P_ACIO_TYPE5_STATUS = 0x150D
P_ACIO_TYPE5_USB3_TUNNEL = 0x150E

# Keep in sync with enum acio_type5_runtime_phase (m1n1 src/acio.h).
PHASES = {
    0: "OFF", 1: "PHY_PREPARED", 2: "POWERED", 3: "FW_READY",
    4: "CONTROL_READY", 5: "ROUTER_READY", 6: "TUNNEL_READY",
    7: "PIPE_COMMITTED", 8: "FAILED",
}

# Keep in sync with enum acio_type5_error / acio_type5_error_name().
ERRORS = {
    0x0000: "none",
    0x0101: "bad-index", 0x0102: "bad-phase", 0x0103: "resource-discovery",
    0x0201: "power-state5", 0x0202: "power-state7", 0x0203: "cio-reconfig",
    0x0301: "phy-prepare",
    0x0401: "fw-bundle", 0x0402: "fw-copy", 0x0403: "fw-release",
    0x0404: "fw-ready-timeout",
    0x0501: "tunables",
    0x0601: "ctrl-sid-layout", 0x0602: "ctrl-path-count",
    0x0603: "ctrl-dart-init", 0x0604: "ctrl-dart-force-active",
    0x0605: "ctrl-alloc", 0x0606: "ctrl-iova", 0x0607: "ctrl-map",
    0x0608: "ctrl-enable", 0x0609: "ctrl-disable-done",
    0x0701: "cfg-busy", 0x0702: "cfg-pack", 0x0703: "cfg-descriptor",
    0x0704: "cfg-tx-timeout", 0x0705: "cfg-rx-timeout",
    0x0706: "cfg-rx-length", 0x0707: "cfg-rx-pdf", 0x0708: "cfg-rx-reject",
    0x0709: "cfg-ring-advance",
    0x0801: "router-poll-ready", 0x0802: "router-read",
    0x0803: "router-write", 0x0804: "router-poll-ack", 0x0805: "router-state",
    0x0901: "tunnel-state",
}
ERROR_GROUPS = {
    0x01: "resources", 0x02: "power", 0x03: "phy", 0x04: "firmware",
    0x05: "tunables", 0x06: "control-ring", 0x07: "config", 0x08: "router",
    0x09: "tunnel",
}


def error_name(code: int) -> str:
    """Decode an error code; never raises, never returns None."""
    if code in ERRORS:
        return ERRORS[code]
    group = ERROR_GROUPS.get((code >> 8) & 0xFF)
    if group is not None:
        return f"unknown-{group}-{code:#06x}"
    return f"unknown-{code:#06x}"


# Ordered ladder. ``arg`` is m1n1's diagnostic_stop value; None means the
# stop is not a firmware_start call at all.
#
# NOTE the diagnostic_stop numbers are NOT in ladder order -- they are a
# pre-existing m1n1 ABI (2=state5, 1=PHY, 3=state7, 0=full, 6=discovery).
# The ladder order below is the real depth order and is what callers use.
LADDER = [
    ("preflight", None, "read-only sample; touches nothing"),
    ("resources", 6, "ADT discovery and validation only; no PMGR, MMIO, DART or PHY"),
    ("state5", 2, "ACIO power state 5 (PWRGATE) on gates 1,2,0"),
    ("phy", 1, "routed USB4/TBT PHY prepared; PIPE mux still DUMMY"),
    ("state7", 3, "ACIO power state 7 (ACTIVE) on gates 0,1,2 plus CIO reconfig pulse"),
    ("control", 0, "firmware adopted, tunables applied, DART and control ring live"),
    ("router", 0, "root router configured (ROUTER_CS_6 bit 24) and topology written"),
    ("tunnel", 0, "bidirectional USB3 tunnel active; PIPE still DUMMY"),
]
# The ladder deliberately ENDS here. There is no stop that commits the PIPE
# mux to 0x11, so `--stop pipe` is rejected by argparse rather than by a
# runtime check -- unreachable by construction, not by convention.
STOP_NAMES = [name for name, _, _ in LADDER]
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

    def __init__(self, m1n1, down_adapter: int = 4, up_route: int = 0,
                 up_adapter: int = 1):
        self.m1n1 = m1n1
        # J414s host router: adapter 4 is USB3 Down, measured from the ADT
        # portmap (0x00200101). The up side needs an attached device router,
        # so these are overridable rather than baked in.
        self.down_adapter = down_adapter
        self.up_route = up_route
        self.up_adapter = up_adapter

    # ---------------------------------------------------------------- proxy
    def _request(self, *args) -> int:
        """One proxy request, unwrapped to the raw integer reply.

        `M1n1Controller.call` returns {"value": ..., "output": ...} so that
        captured m1n1 console output survives alongside the result; the
        selectors here are all scalar, so unwrap and fail loudly rather than
        silently arithmetic-ing on a dict.
        """
        reply = self.m1n1.call("p", "request", list(args), {})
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
            "phase_name": PHASES.get(phase, f"UNKNOWN_{phase}"),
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
    def run(self, port: int, stop: str, flipped: bool, thunderbolt: bool) -> dict:
        depth = stop_depth(stop)
        steps = []

        if depth == 0:
            steps.append(self.preflight())
            return {"port": port, "stop": stop, "ok": True, "steps": steps}

        # Always take the read-only sample first: it is free, it cannot
        # perturb anything, and it captures the adopt-vs-power-cycle datum
        # (rc+0xa8 readiness) BEFORE we touch power on every single run.
        steps.append(self.preflight())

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

        name, arg, description = LADDER[depth]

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

        if stop in ("router", "tunnel"):
            router = self._request(P_ACIO_TYPE5_ROUTER_CONFIGURE, port, 0, 1)
            rsigned = router - (1 << 64) if router >= (1 << 63) else router
            status = self.status(port)
            steps.append({
                "kind": "router_configure",
                "route": 0,
                "returned": rsigned,
                "ok": rsigned == 0,
                "status": status,
                "note": "host router only: ROUTER_CS_6 bit 24 readiness poll. The "
                        "CS_5 write and Configuration Valid commit are the "
                        "device-router path and are not issued against route 0.",
            })
            if rsigned != 0:
                return self._failed(port, stop, steps)

        if stop == "tunnel":
            # Host router's USB3 Down adapter is 4 on J414s (measured from the
            # ADT portmap, not discovered at runtime). The device-side adapter
            # requires a real link partner.
            tunnel = self._request(P_ACIO_TYPE5_USB3_TUNNEL, port, 1,
                                   0, self.down_adapter,
                                   self.up_route, self.up_adapter)
            tsigned = tunnel - (1 << 64) if tunnel >= (1 << 63) else tunnel
            status = self.status(port)
            steps.append({
                "kind": "usb3_tunnel_up",
                "down_adapter": self.down_adapter,
                "up_adapter": self.up_adapter,
                "returned": tsigned,
                "ok": tsigned == 0,
                "status": status,
            })
            if tsigned != 0:
                return self._failed(port, stop, steps)

        return {
            "port": port,
            "stop": stop,
            "ok": True,
            "pipe_committed": False,
            "note": "PIPE mux remains on DUMMY; this ladder cannot reach 0x11.",
            "steps": steps,
            "status": status,
        }

    def _failed(self, port: int, stop: str, steps: list) -> dict:
        last = steps[-1].get("status", {}) if steps else {}
        steps.append(self.abort(port))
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
