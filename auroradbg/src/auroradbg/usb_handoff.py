"""Minimal J414s Windows MMIO aliases and deferred USB3 handoff."""
from __future__ import annotations

import os
from dataclasses import dataclass


P_ATCPHY_APPLY_MODE = 0x1500
P_ATCPHY_GET_REG_BASE = 0x1503
P_ATCPHY_ARM_GUEST_MODE = 0x1504
P_ATCPHY_READ_ORIENTATION = 0x1505
P_ATCPHY_READ_LINK_STATE = 0x1506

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

XHCI_ALIASES = (
    ("left / boot", 0x60000000, 0xB02280000, 0x10000),
    ("right", 0x61000000, 0xF02280000, 0x10000),
)

# NTAS0050 publishes the MTP firmware staging DVA as a translated resource,
# but Windows maps the raw resource base for this leaf device.  The MTP driver
# then copies exactly 1 MiB through 0x1800000.  Map that CPU-visible alias onto
# the physical staging window prepared by m1n1/DART.  Do not include the next
# megabyte: it belongs to the live RTKit buffer pool.
MTP_STAGING_ALIAS = (0x1800000, 0x10020000000, 0x100000)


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
        environment,
        "AURORADBG_USB3_RIGHT",
        environment.get("NTASI_ATCPHY_ARM_GUEST_USB3", "0"),
    )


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


def install(hv, *, environment=None) -> dict[int, UsbHandoffState]:
    """Install fixed xHCI aliases and prepare a measured, deferred USB3 link.

    This runs in run_guest's post-hv.init/pre-hv.start window. m1n1 powers and
    configures the PHY but leaves the PIPE mux on DUMMY; Mu switches it only
    after DWC3 core init. No sleeps, retries, or live-guest reconfiguration.
    """
    environment = os.environ if environment is None else environment
    for label, guest, physical, size in XHCI_ALIASES:
        hv.map_hw(guest, physical, size)
        print(
            f"Windows xHCI MMIO alias ({label}): {guest:#x} -> "
            f"{physical:#x} ({size:#x} bytes)"
        )
    guest, physical, size = MTP_STAGING_ALIAS
    hv.map_hw(guest, physical, size)
    print(
        f"Windows MTP firmware staging alias: {guest:#x} -> "
        f"{physical:#x} ({size:#x} bytes)"
    )

    right_port = int(environment.get("AURORADBG_USB3_RIGHT_PORT", "2"), 0)
    enabled_ports = []
    if _flag(environment, "AURORADBG_USB3_LEFT"):
        enabled_ports.append(1)
    if _right_enabled(environment) and right_port not in enabled_ports:
        enabled_ports.append(right_port)
    if not enabled_ports:
        return {}

    return {port: _prepare_port(hv.p, port) for port in enabled_ports}
