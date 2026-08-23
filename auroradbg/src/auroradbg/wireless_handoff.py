# Copyright (c) 2026 Aurora Silicon

"""Install the pre-Mu BCM wireless PCIe and DART handoff."""

from __future__ import annotations

import os
import struct
import zlib
from dataclasses import dataclass
from typing import Mapping


@dataclass(frozen=True, slots=True)
class WirelessHandoffState:
    reservation_base: int
    reservation_size: int
    physical_memory_top: int
    guest_memory_top: int


def _enabled(environment: Mapping[str, str]) -> bool:
    value = environment.get("AURORADBG_WIRELESS", "0")
    if value not in ("0", "1"):
        raise RuntimeError("AURORADBG_WIRELESS must be 0 or 1")
    return value == "1"


def _verify_descriptor(proxy, helper, agreed: dict) -> None:
    """Verify the exact bytes Mu will authenticate before publishing DRT0."""
    base = agreed["base"]
    raw = bytes(proxy.iface.readmem(base, helper.RESERVATION_SIZE))
    if len(raw) != helper.RESERVATION_SIZE:
        raise RuntimeError(
            f"wireless handoff reservation read was short: {len(raw)} bytes"
        )

    fields = struct.unpack_from(
        helper.DESCRIPTOR_FORMAT, raw, helper.DESCRIPTOR_OFFSET
    )
    (
        signature,
        version,
        structure_size,
        flags,
        sid,
        page_shift,
        reservation_base,
        reservation_size,
        guest_memory_top,
        physical_memory_top,
        dart_base,
        l1_physical,
        msi_l2_physical,
        descriptor_physical,
        l1_crc32,
        msi_l2_crc32,
        descriptor_crc32,
        reserved,
    ) = fields
    expected = {
        "signature": (signature, helper.SIGNATURE),
        "version": (version, helper.VERSION),
        "structure_size": (structure_size, helper.DESCRIPTOR_SIZE),
        "flags": (flags, helper.FLAG_INSTALLED),
        "sid": (sid, helper.SID),
        "page_shift": (page_shift, helper.PAGE_SHIFT),
        "reservation_base": (reservation_base, base),
        "reservation_size": (reservation_size, agreed["size"]),
        "guest_memory_top": (guest_memory_top, agreed["guest_memory_top"]),
        "physical_memory_top": (
            physical_memory_top,
            agreed["physical_memory_top"],
        ),
        "dart_base": (dart_base, helper.DART_BASE),
        "l1_physical": (l1_physical, agreed["l1_physical"]),
        "msi_l2_physical": (msi_l2_physical, agreed["msi_l2_physical"]),
        "descriptor_physical": (
            descriptor_physical,
            agreed["descriptor_physical"],
        ),
        "reserved": (reserved, 0),
    }
    mismatches = [
        f"{name}={got:#x}, expected {wanted:#x}"
        for name, (got, wanted) in expected.items()
        if got != wanted
    ]
    if mismatches:
        raise RuntimeError(
            "wireless handoff descriptor mismatch; Mu would withhold DRT0: "
            + ", ".join(mismatches)
        )

    descriptor = bytearray(
        raw[
            helper.DESCRIPTOR_OFFSET :
            helper.DESCRIPTOR_OFFSET + helper.DESCRIPTOR_SIZE
        ]
    )
    # descriptor_crc32 is the penultimate UINT32 in the ABI.
    struct.pack_into("<I", descriptor, helper.DESCRIPTOR_SIZE - 8, 0)
    crc_checks = {
        "l1": (l1_crc32, zlib.crc32(raw[:0x4000]) & 0xFFFFFFFF),
        "msi_l2": (
            msi_l2_crc32,
            zlib.crc32(raw[0x4000:0x8000]) & 0xFFFFFFFF,
        ),
        "descriptor": (
            descriptor_crc32,
            zlib.crc32(descriptor) & 0xFFFFFFFF,
        ),
    }
    bad_crc = [
        f"{name}={got:#010x}, recomputed {wanted:#010x}"
        for name, (got, wanted) in crc_checks.items()
        if got == 0 or got != wanted
    ]
    if bad_crc:
        raise RuntimeError(
            "wireless handoff CRC mismatch; Mu would withhold DRT0: "
            + ", ".join(bad_crc)
        )
    if raw[0x8000:0xC000] != bytes(0x4000):
        raise RuntimeError(
            "wireless handoff client L2 page is not empty; refusing to start Mu"
        )


def install(
    hv,
    *,
    environment: Mapping[str, str] | None = None,
    helper=None,
) -> WirelessHandoffState | None:
    """Train wireless PCIe and publish the deny-all SID-1 domain.

    ``run_guest`` imports this after ``hv.init()`` and before ``hv.start()``.
    That ordering is required: ``hv.init()`` relinquishes m1n1-owned PCIe,
    while Mu has no production-safe T602x link-training driver of its own.
    """
    environment = os.environ if environment is None else environment
    if not _enabled(environment):
        return None

    if helper is None:
        from m1n1 import wireless_handoff as helper

    status = hv.p.pcie_wireless_init()
    if status != 0:
        raise RuntimeError(
            "m1n1 wireless PCIe bring-up failed after hv.init(): "
            f"status={status}"
        )

    m1n1_view = helper.boot_args_view(hv.u.ba, "m1n1 boot_args")
    mu_view = helper.boot_args_view(hv.tba, "Mu guest boot_args")
    agreed = helper.derive_agreed_reservation(m1n1_view, mu_view)
    status = hv.p.wireless_handoff_init(agreed["base"], agreed["size"])
    if status != 0:
        raise RuntimeError(
            "m1n1 wireless SID-1 handoff failed for "
            f"{agreed['base']:#x}+{agreed['size']:#x}: status={status}"
        )

    _verify_descriptor(hv.p, helper, agreed)
    print(
        "Windows wireless handoff: PASS "
        f"(PCIe trained, SID-1 deny-all at {agreed['base']:#x}+"
        f"{agreed['size']:#x}, descriptor verified)"
    )
    return WirelessHandoffState(
        reservation_base=agreed["base"],
        reservation_size=agreed["size"],
        physical_memory_top=agreed["physical_memory_top"],
        guest_memory_top=agreed["guest_memory_top"],
    )
