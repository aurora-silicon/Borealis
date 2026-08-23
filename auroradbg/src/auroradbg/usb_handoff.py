# Copyright (c) 2026 Aurora Silicon

"""Target-selected Windows MMIO aliases and deferred USB3 handoff."""
from __future__ import annotations

import os
from dataclasses import dataclass


P_ATCPHY_APPLY_MODE = 0x1500
P_ATCPHY_GET_REG_BASE = 0x1503
P_ATCPHY_ARM_GUEST_MODE = 0x1504
P_ATCPHY_READ_ORIENTATION = 0x1505
P_ATCPHY_READ_LINK_STATE = 0x1506
# Keep in sync with m1n1 src/proxy.h. This is the ONLY selector that moves the
# routed PIPE mux off DUMMY; m1n1 verifies it by MUX_CTRL readback.
P_ACIO_TYPE5_PIPE_COMMIT = 0x1510

ATCPHY_MODE_USB3 = 2
ATCPHY_BLOCK_CORE = 1
ATCPHY_BLOCK_PIPEHANDLER = 2
ATCPHY_PIPE_POLICY_DEFER = 2

ORIENTATION_READ_FAILED = 0xFFFFFFFFFFFFFFFF
ORIENTATION_VALID = 1 << 32
ORIENTATION_PLUG_PRESENT = 1 << 33
ORIENTATION_FLIPPED = 1 << 34

LINK_STATE_READ_FAILED = 0xFFFFFFFFFFFFFFFF
LINK_STATE_VALID = 1 << 40
STATUS_PLUG_PRESENT = 1 << 0
STATUS_UPSIDE_DOWN = 1 << 4
STATUS_SOURCE = 1 << 5
STATUS_DFP = 1 << 6
DATA_CONNECTION = 1 << 0
DATA_USB3 = 1 << 5
DATA_DP = 1 << 8
DATA_TBT = 1 << 16
DATA_USB4 = 1 << 23

@dataclass(frozen=True, slots=True)
class UsbHandoffState:
    enabled: bool
    port: int
    status: int | None = None
    data_status: int | None = None
    flipped: bool | None = None
    core: int | None = None
    pipehandler: int | None = None
    power_ctrl: int | None = None
    mux_ctrl: int | None = None


def _flag(environment, name: str, default: str = "0") -> bool:
    value = environment.get(name, default)
    if value not in ("0", "1"):
        raise RuntimeError(f"{name} must be 0 or 1")
    return value == "1"


def _right_enabled(environment) -> bool:
    return _flag(
        environment, "AURORADBG_USB3_RIGHT",
        environment.get("NTASI_ATCPHY_ARM_GUEST_USB3", "0"),
    )


def _target_port(value, name: str, expected: int) -> int:
    """Validate the child environment against the selected target manifest."""
    if value is None:
        return expected
    try:
        port = int(value, 0)
    except (TypeError, ValueError) as error:
        raise RuntimeError(f"{name} must be an integer") from error
    if port != expected:
        raise RuntimeError(
            f"{name}={port} disagrees with selected target port {expected}"
        )
    return port


def _require_link_state_selector(proxy) -> None:
    """Fail with a NAMED error when the resident m1n1 predates the selector.

    A stale m1n1 answers `Bad Command`, which names neither the opcode nor the
    capability, so a real version skew reads as a transport fault. This skew
    stayed invisible for a long time because every run passed
    `--no-usb3-right`, so no port was ever prepared and this code never
    executed -- the first run without that flag hit it immediately.

    Deliberately NOT a compatibility fallback. A degraded path that tolerates a
    missing measurement is how "unmeasurable orientation" becomes "assume not
    flipped", which is the exact defect this module was changed to remove. If
    m1n1 cannot answer, the correct outcome is a boot that stops with a clear
    reason, not one that arms a PHY on a guess.
    """
    try:
        proxy.request(P_ATCPHY_READ_LINK_STATE, 0, 0)
    except Exception as exc:
        if "Bad Command" not in str(exc):
            raise
        raise RuntimeError(
            "the resident m1n1 does not implement P_ATCPHY_READ_LINK_STATE "
            f"({P_ATCPHY_READ_LINK_STATE:#x}), so CD3217 orientation and "
            "transport cannot be measured. This m1n1 predates the measured "
            "USB3 handoff; direct USB3 will not be armed on an unmeasured "
            "port. Rebuild/pin an m1n1 that carries the selector (m1n1 "
            "src/proxy.h) instead of downgrading ABG to guess."
        ) from exc


def _read_direct_usb3_link(proxy, port: int) -> tuple[int, int, bool]:
    raw = proxy.request(P_ATCPHY_READ_LINK_STATE, port)
    if raw == LINK_STATE_READ_FAILED or not (raw & LINK_STATE_VALID):
        raise RuntimeError(
            f"USB3 port {port}: CD3217 link state is unreadable; refusing to guess"
        )
    status = (raw >> 32) & 0xFF
    data_status = raw & 0xFFFFFFFF
    if not (status & STATUS_PLUG_PRESENT):
        raise RuntimeError(
            f"USB3 port {port}: CD3217 reports no plug (STATUS={status:#010x}); "
            "refusing to arm SuperSpeed before attachment"
        )
    required_status = STATUS_PLUG_PRESENT | STATUS_SOURCE | STATUS_DFP
    if status & required_status != required_status:
        raise RuntimeError(
            f"USB3 port {port}: CD3217 is not in the required Source/DFP role "
            f"(STATUS={status:#04x}); refusing direct USB3"
        )
    modal = data_status & (DATA_DP | DATA_TBT | DATA_USB4)
    if modal:
        modes = ", ".join(
            name for bit, name in (
                (DATA_USB4, "USB4"), (DATA_TBT, "Thunderbolt"),
                (DATA_DP, "DisplayPort"),
            ) if modal & bit
        )
        raise RuntimeError(
            f"USB3 port {port}: cable negotiated {modes} "
            f"(DATA_STATUS={data_status:#010x}); direct DWC3 USB3 cannot carry "
            "this link and ACIO/NHI router bring-up is not implemented"
        )
    if not (data_status & DATA_CONNECTION) or not (data_status & DATA_USB3):
        raise RuntimeError(
            f"USB3 port {port}: cable did not negotiate direct USB3 "
            f"(DATA_STATUS={data_status:#010x}); refusing a USB2-only boot claim"
        )
    return status, data_status, bool(status & STATUS_UPSIDE_DOWN)


def _prepare_port(proxy, port: int) -> UsbHandoffState:
    status, data_status, flipped = _read_direct_usb3_link(proxy, port)
    core = proxy.request(P_ATCPHY_GET_REG_BASE, port, ATCPHY_BLOCK_CORE)
    pipehandler = proxy.request(
        P_ATCPHY_GET_REG_BASE, port, ATCPHY_BLOCK_PIPEHANDLER
    )
    if not core or not pipehandler:
        raise RuntimeError(
            f"USB3 port {port}: m1n1 could not resolve ATC PHY registers; "
            "refusing to launch"
        )

    arm = proxy.request(
        P_ATCPHY_ARM_GUEST_MODE,
        port,
        ATCPHY_MODE_USB3,
        int(flipped),
        1,
        ATCPHY_PIPE_POLICY_DEFER,
        signed=True,
    )
    if arm != 0:
        raise RuntimeError(
            f"USB3 port {port}: measured guest arm failed ({arm}); refusing to launch"
        )
    applied = proxy.request(
        P_ATCPHY_APPLY_MODE,
        port,
        ATCPHY_MODE_USB3,
        int(flipped),
        ATCPHY_PIPE_POLICY_DEFER,
        0,
        0,
        signed=True,
    )
    if applied != 0:
        raise RuntimeError(
            f"USB3 port {port}: deferred PHY apply failed ({applied}); refusing to launch"
        )

    power_ctrl = proxy.read32(core + 0x20000)
    mux_ctrl = proxy.read32(pipehandler + 0x0C)
    if power_ctrl & 0x18 != 0x18:
        raise RuntimeError(
            f"USB3 port {port}: PHY apply returned success but POWER_CTRL="
            f"{power_ctrl:#x} lacks APB_RESET_N/PHY_RESET_N"
        )
    if mux_ctrl != 0x22:
        raise RuntimeError(
            f"USB3 port {port}: deferred handoff expected DUMMY mux 0x22, got "
            f"{mux_ctrl:#x}; refusing an ambiguous pre-Mu PIPE state"
        )

    print(
        f"USB3 handoff: port {port} measured "
        f"{'flipped' if flipped else 'normal'} (STATUS={status:#010x}); "
        f"PHY ready (POWER_CTRL={power_ctrl:#x}), PIPE deferred to Mu "
        f"(MUX_CTRL={mux_ctrl:#x})"
    )
    return UsbHandoffState(
        enabled=True,
        port=port,
        status=status,
        data_status=data_status,
        flipped=flipped,
        core=core,
        pipehandler=pipehandler,
        power_ctrl=power_ctrl,
        mux_ctrl=mux_ctrl,
    )


def verify_usb4_claim(proxy, port: int) -> dict:
    """Prove a port claimed for the USB4 tunnel actually negotiated USB4/TBT.

    The mirror image of `_read_direct_usb3_link`, and it exists for the same
    reason: `--usb4-left` is a claim about the world, so something has to check
    it. Without this the flag is a knob that reaches the child environment and
    is read by nobody -- which is exactly what it was.

    Read-only: one bounded STATUS + DATA_STATUS sample, no HPM command, no
    write, no PHY programming. It cannot bring a tunnel up and does not try;
    it refuses a boot whose premise is already false.
    """
    raw = proxy.request(P_ATCPHY_READ_LINK_STATE, port, 0)
    if raw == LINK_STATE_READ_FAILED or not raw & LINK_STATE_VALID:
        raise RuntimeError(
            f"USB4 port {port}: CD3217 link state is unreadable; refusing to "
            "claim a USB4 tunnel on an unverified port. If m1n1's log also "
            "shows `tps6598x_powerup failed`, the controller was never told "
            "the host is in S0 and may have dropped its contract"
        )
    status = (raw >> 32) & 0xFF
    data_status = raw & 0xFFFFFFFF
    if not (status & STATUS_PLUG_PRESENT):
        raise RuntimeError(
            f"USB4 port {port}: CD3217 reports no plug "
            f"(STATUS={status:#04x}); there is nothing to tunnel to"
        )
    usb4 = bool(data_status & DATA_USB4)
    thunderbolt = bool(data_status & DATA_TBT)
    if usb4 and thunderbolt:
        raise RuntimeError(
            f"USB4 port {port}: DATA_STATUS={data_status:#010x} asserts BOTH "
            "USB4_CONNECTION and TBT_CONNECTION; a link is one or the other, "
            "refusing to pick"
        )
    if not (usb4 or thunderbolt):
        raise RuntimeError(
            f"USB4 port {port}: cable negotiated neither USB4 nor Thunderbolt "
            f"(DATA_STATUS={data_status:#010x}); a USB4 tunnel was requested "
            "for a port that is not carrying one. `not USB3` is not `therefore "
            "USB4`"
        )
    return {
        "port": port,
        "transport": "thunderbolt" if thunderbolt else "usb4",
        "status": status,
        "data_status": data_status,
        # Measured, never defaulted -- the PHY lane routing depends on it.
        "flipped": bool(status & STATUS_UPSIDE_DOWN),
        "armed": False,
        "note": (
            "contract verified only. m1n1 owns the ACIO/NHI tunnel and it is "
            "driven by `abg usb4 ladder`, not from this preload, so no routed "
            "prepare happens in-boot yet"
        ),
    }


class _LadderProxyShim:
    """Adapt an in-boot m1n1 proxy (`hv.p`) to the tiny slice of the daemon's
    `M1n1Controller` interface `Usb4Ladder` consumes.

    The point is to run the EXACT proven ladder code paths in-boot -- the same
    `firmware_start` -> `router_configure` -> `usb3_tunnel_up` sequence, the same
    measured-orientation and measured-transport gates -- rather than
    reimplementing them here and letting the two drift. The ladder only ever
    reaches m1n1 through `call("p","request", args, {})`; `evaluate` is used by
    its read-only preflight decoration, which has no in-boot equivalent and is
    intentionally stubbed (the ladder stores the result and does not branch on
    it).
    """

    def __init__(self, proxy):
        self._p = proxy

    def call(self, scope: str, method: str, args, kwargs) -> dict:
        if scope != "p" or method != "request":
            raise RuntimeError(
                f"_LadderProxyShim only proxies p.request, not {scope}.{method}"
            )
        return {"value": int(self._p.request(*args))}

    def evaluate(self, code: str) -> dict:
        # The ladder's preflight PMGR probe runs in the proxyclient REPL globals
        # (it references `u`/`adt`), which are not bound here. Returning a stub
        # keeps run() intact -- it only appends the result to `steps`.
        return {"skipped": "ACIO pre-power probe is not run in-boot"}


def commit_usb4_tunnel(hv, port: int, target) -> dict:
    """Bring the USB3 tunnel up in-boot and commit the routed PIPE mux.

    Reuses `Usb4Ladder.run(stop="tunnel")` verbatim -- firmware_start, router
    configure and the bidirectional USB3 tunnel, with the ladder's own
    no-commit guarantee intact -- then issues the one selector the ladder is
    forbidden to touch, `P_ACIO_TYPE5_PIPE_COMMIT`. m1n1 verifies that commit by
    reading MUX_CTRL back and only advances to PIPE_COMMITTED when it reads
    0x11, so a returned success here is a measured mux state, not an assumption.

    HONEST LIMITS, stated so a caller cannot mistake a committed mux for a
    working device (see this driver's README and the analysis that landed it):
      * The tunnel the ladder proves is HOST-SIDE-ONLY: it pairs host USB3-Down
        adapter 4 with host adapter 1 (a LANE adapter), never scanning the
        device router for its real USB3-Up adapter (P_ACIO_TYPE5_SCAN_DEVICE is
        never called). TUNNEL_READY is a phase our code sets after two config
        WRITES ACK; it does not identify an end-to-end path to the SSD.
      * Committing 0x11 here (pre-hv.start) is the SAFE window w.r.t. a guest
        xHCI, but Mu's later DWC3 core init soft-resets the PIPE, so the mux may
        not survive to Windows without a Mu deferred-finish step that does not
        exist for the routed case.
    It is therefore gated OFF by default and must be opted into explicitly.
    """
    from .usb4_ladder import (
        Usb4Ladder, PHASE_PIPE_COMMITTED, phase_name,
    )

    ladder = Usb4Ladder(
        _LadderProxyShim(hv.p),
        down_adapter=target.usb4_down_adapter,
        lane_adapters=target.usb4_lane_adapters,
    )
    bringup = ladder.run(port=port, stop="tunnel", flipped=None, thunderbolt=None)
    if not bringup.get("ok"):
        raise RuntimeError(
            f"USB4 port {port}: in-boot USB3-tunnel bring-up did not reach "
            f"TUNNEL_READY ({bringup.get('failed_error')}: "
            f"{bringup.get('failed_detail')}); refusing to commit the PIPE mux "
            "onto a route that is not up"
        )

    committed = hv.p.request(P_ACIO_TYPE5_PIPE_COMMIT, port)
    signed = committed - (1 << 64) if committed >= (1 << 63) else committed
    status = ladder.status(port)
    phase = status.get("phase") if status.get("available") else None
    if signed != 0 or phase != PHASE_PIPE_COMMITTED:
        raise RuntimeError(
            f"USB4 port {port}: PIPE commit returned {signed} and left phase "
            f"{phase_name(phase)}; expected 0 and PIPE_COMMITTED. m1n1 verifies "
            "the commit by MUX_CTRL readback, so this is a real refusal rather "
            f"than a race (error {status.get('error_name')}, detail "
            f"{status.get('error_detail')})"
        )
    print(
        f"USB4 handoff: port {port} routed PIPE COMMITTED (phase "
        f"{phase_name(phase)}). This is a measured MUX_CTRL=0x11 only -- the "
        "tunnel is host-side-only and the mux may not survive Mu's DWC3 reset; "
        "the SSD is NOT expected to enumerate from this alone."
    )
    return {"port": port, "committed": True, "bringup": bringup, "status": status}


def install(hv, *, environment=None) -> dict[int, UsbHandoffState]:
    """Install target xHCI aliases and prepare a measured, deferred USB3 link.

    This runs in run_guest's post-hv.init/pre-hv.start window. m1n1 powers and
    configures the PHY but leaves the PIPE mux on DUMMY; Mu switches it only
    after DWC3 core init. No sleeps, retries, or live-guest reconfiguration.
    """
    environment = os.environ if environment is None else environment
    from .config import Config
    from .target import TargetSpec

    target = TargetSpec.load(Config.defaults(target=environment.get("AURORADBG_TARGET")))
    left_port = _target_port(
        environment.get("AURORADBG_USB_LEFT_PORT"),
        "AURORADBG_USB_LEFT_PORT",
        target.usb_left_port,
    )
    right_port = _target_port(
        environment.get("AURORADBG_USB_RIGHT_PORT"),
        "AURORADBG_USB_RIGHT_PORT",
        target.usb_right_port,
    )
    for label, guest, physical, size in target.usb_xhci_aliases:
        hv.map_hw(guest, physical, size)
        print(
            f"Windows xHCI MMIO alias ({label}): {guest:#x} -> "
            f"{physical:#x} ({size:#x} bytes)"
        )
    guest, physical, size = target.mtp_staging_alias
    hv.map_hw(guest, physical, size)
    print(
        f"Windows MTP firmware staging alias: {guest:#x} -> "
        f"{physical:#x} ({size:#x} bytes)"
    )

    enabled_ports = []
    if _flag(environment, "AURORADBG_USB3_LEFT"):
        enabled_ports.append(left_port)
    if _right_enabled(environment) and right_port not in enabled_ports:
        enabled_ports.append(right_port)

    # A port claimed for the USB4 tunnel is NOT a direct-USB3 port. The two
    # are different PIPE mux values on the same PHY, so the claim is checked
    # here -- at the code that actually touches the PHY -- and not only where
    # the environment is built.
    usb4_ports = [left_port] if _flag(environment, "AURORADBG_USB4_LEFT") else []
    contested = sorted(set(usb4_ports) & set(enabled_ports))
    if contested:
        raise RuntimeError(
            f"port(s) {contested} are claimed for BOTH a USB4 tunnel and "
            "direct USB3; they are different PIPE mux values on one PHY and "
            "cannot both be armed"
        )
    # One probe, before any port is touched, so a version skew reports itself
    # by name rather than as a `Bad Command` from whichever port happened to
    # be prepared first.
    if enabled_ports or usb4_ports:
        _require_link_state_selector(hv.p)

    usb4 = {port: verify_usb4_claim(hv.p, port) for port in usb4_ports}
    # The in-boot tunnel bring-up + PIPE commit is OFF by default. It is a
    # mutating hardware sequence whose end-to-end path to the SSD is NOT proven
    # (host-side-only tunnel; the routed mux is not carried across Mu's DWC3
    # reset), so an operator must ask for it explicitly rather than have every
    # `--usb4-left` boot silently drive the mux off DUMMY.
    commit = _flag(environment, "AURORADBG_USB4_LEFT_COMMIT")
    for state in usb4.values():
        if commit:
            print(
                f"USB4 handoff: port {state['port']} contract verified "
                f"({state['transport']}, "
                f"{'flipped' if state['flipped'] else 'normal'}); "
                "AURORADBG_USB4_LEFT_COMMIT=1 -> driving the full in-boot "
                "sequence (fw_start -> router -> USB3 tunnel -> PIPE commit)"
            )
            state["tunnel"] = commit_usb4_tunnel(hv, state["port"], target)
            state["armed"] = True
        else:
            print(
                f"USB4 handoff: port {state['port']} contract verified "
                f"({state['transport']}, "
                f"{'flipped' if state['flipped'] else 'normal'}, "
                f"STATUS={state['status']:#04x} "
                f"DATA_STATUS={state['data_status']:#010x}); "
                "tunnel bring-up not performed in-boot "
                "(set AURORADBG_USB4_LEFT_COMMIT=1 to enable)"
            )

    if not enabled_ports:
        return {"usb4": usb4} if usb4 else {}

    prepared = {port: _prepare_port(hv.p, port) for port in enabled_ports}
    if usb4:
        prepared["usb4"] = usb4
    return prepared
