#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Pure fail-closed evaluation of a J414s BCM4388 handoff capture."""

from __future__ import annotations

from typing import Any


EXPECTED_FUNCTIONS = {
    "01:00.0": (0x14E4, 0x4434, 0x100),
    "01:00.1": (0x14E4, 0x5F72, 0x101),
}
EXPECTED_ADDRESSES = {
    "ecam": 0x580000000,
    "port0": 0x594008000,
    "dart0": 0x594000000,
}
EXPECTED_COMPATIBLE = ["J414sAP", "Mac14,9", "AppleARM"]

#
# There is deliberately NO expected-carveout constant here.
#
# This module used to hold EXPECTED_CARVEOUT = 0x10022000000 and compare the
# live SID-1 TTBR against it.  That fixed address is the original root cause of
# wireless never coming up (see drivers/AppleDart/DART_HANDOFF.md,
# which names that exact constant): the unified m1n1 derives the 64 KiB
# reservation from boot_args at the top of memory and never lands there.
# AppleDart.sys was fixed, m1n1 was fixed, Mu derives it -- and this evaluator
# was the last surviving copy of the bug, which is why a fully correct handoff
# at 0x103FFFF0000 was reported as dart_sid1_ttbr_carveout_mismatch.
#
# The check is kept, because proving the live TTBR points at the exact
# reservation that was derived and CRC-verified is worth having.  It now
# compares against the DERIVED base carried in the inventory, and fails closed
# when the inventory does not carry one.  Do not reintroduce a constant.
#

#: T8110 TTBR: bit 0 is VALID, bits 29:2 hold the L1 address >> 14.
TTBR_VALID = 0x1
TTBR_ADDRESS_MASK = 0x3FFFFFFC
TTBR_ADDRESS_SHIFT = 14
#: T8110 TCR: bit 0 is translate-enable; no other bit may be set by this handoff.
TCR_TRANSLATE_ENABLE = 0x1
#: T8110 ERROR: bit 31 is the validity FLAG; the SID/address fields below it are
#: stale residue and meaningless while it is clear.  Mirrors m1n1 commit
#: 8c5e4409 ("gate pre-existing DART fault on ERROR.FLAG only"): measured on
#: J414s, ERROR reads 0x10700000 with FLAG clear and no fault present.
DART_ERROR_FLAG = 0x80000000
#: APCIE port MSICFG (port register 0x124): bit 0 is the decoder enable.  The
#: rest of the word is NOT ours -- m1n1's pcie_init_controller() writes 0x100
#: during port bring-up, so the register reads 0x100 before the handoff and
#: 0x101 after it, and pcie_t602x_bcm4388_setup_port0() is documented to
#: preserve every other MSICFG field.  Only the enable bit may be tested.
PORT_MSI_ENABLE = 0x1
#: The doorbell m1n1's own port bring-up programs, from /arm-io/apcie
#: `msi-address = 0xfffff000` (m1n1 src/pcie.h PCIE_T602X_MSI_DOORBELL_ADDRESS).
#: Measured 0xfffff000 / 0x0 in every capture under
#: build/m2-pro-readiness/debug-snapshots/.
PORT_MSI_DOORBELL_ADDRESS_LOW = 0xFFFFF000
PORT_MSI_DOORBELL_ADDRESS_HIGH = 0x0
#: m1n1's pcie_init_controller() fills all 32 port MSI map slots with
#: PCIE_T602X_MSIMAP_VALID | index at the end of T602X port bring-up.
PORT_MSI_IDENTITY_MAP = [0x80000000 | index for index in range(32)]


def _decode_ttbr_physical(ttbr: int) -> int:
    return ((ttbr & TTBR_ADDRESS_MASK) >> 2) << TTBR_ADDRESS_SHIFT


def _reservation_base(inventory: dict[str, Any]) -> Any:
    """The base m1n1 and Mu independently derived, as recorded by the capture."""
    reservation = inventory.get("reservation")
    if not isinstance(reservation, dict):
        return None
    base = reservation.get("base")
    return base if isinstance(base, int) else None


def _platform_identity_blockers(inventory: dict[str, Any]) -> list[str]:
    platform = inventory.get("platform", {})
    checks = (
        (platform.get("chosen_target_type") in (None, ""),
         "chosen_target_type_present"),
        (platform.get("root_target_type") == "J414s",
         "root_target_not_j414s"),
        (platform.get("chip_id") == 0x6020, "chip_not_t6020"),
        (platform.get("board_id") == 4, "board_not_j414s"),
        (platform.get("model") == "Mac14,9", "model_not_j414s"),
        (platform.get("compatible") == EXPECTED_COMPATIBLE,
         "compatible_not_j414s"),
    )
    return [blocker for condition, blocker in checks if not condition]


def evaluate_wireless_handoff(inventory: dict[str, Any]) -> dict[str, Any]:
    """Return completeness blockers without ever authorizing DMA or launch."""

    blockers: list[str] = []

    def require(condition: bool, blocker: str) -> None:
        if not condition:
            blockers.append(blocker)

    require(inventory.get("schema") == 3, "schema_not_v3")
    blockers.extend(_platform_identity_blockers(inventory))

    addresses = inventory.get("addresses", {})
    for name, expected in EXPECTED_ADDRESSES.items():
        require(addresses.get(name) == expected, f"{name}_address_mismatch")

    function_items = inventory.get("functions", [])
    if not isinstance(function_items, list):
        function_items = []
    functions = {
        item.get("bdf"): item
        for item in function_items
        if isinstance(item, dict)
    }
    require(len(function_items) == len(EXPECTED_FUNCTIONS) and
            len(functions) == len(EXPECTED_FUNCTIONS),
            "endpoint_function_count_mismatch")
    require(set(functions) == set(EXPECTED_FUNCTIONS),
            "endpoint_function_set_mismatch")
    for bdf, (vendor, device, _rid) in EXPECTED_FUNCTIONS.items():
        item = functions.get(bdf, {})
        samples = item.get("samples", [])
        require(len(samples) == 2, f"{bdf}_sample_count")
        for index, sample in enumerate(samples[:2]):
            identity = sample.get("identity")
            require(identity not in (0, 0xFFFFFFFF),
                    f"{bdf}_sample{index}_invisible")
            require(sample.get("vendor_id") == vendor and
                    sample.get("device_id") == device,
                    f"{bdf}_sample{index}_identity_mismatch")
            require((sample.get("command", 0xFFFF) & 0x4) == 0,
                    f"{bdf}_sample{index}_bme_set")
            require(sample.get("capability_walk_complete") is True,
                    f"{bdf}_sample{index}_capability_walk_incomplete")
            require(sample.get("msi_capability_present") is True,
                    f"{bdf}_sample{index}_msi_capability_missing")
            require(sample.get("msi_enabled") is False,
                    f"{bdf}_sample{index}_msi_enabled")
            require(sample.get("msix_enabled") is False,
                    f"{bdf}_sample{index}_msix_enabled")
        if len(samples) == 2:
            require(samples[0].get("identity") == samples[1].get("identity") and
                    samples[0].get("command") == samples[1].get("command"),
                    f"{bdf}_unstable_samples")

    #
    # RID -> SID routing is established BY the handoff
    # (pcie_t602x_bcm4388_setup_port0), so requiring it here asserted a
    # post-handoff invariant in a pre-handoff evaluator and reported
    # *_rid_not_unique on every clean boot.  The real pre-handoff invariant is
    # that neither RID is already routed somewhere FOREIGN: absent is expected,
    # already-ours is acceptable (a re-run), and anything else is a genuine
    # blocker because setup_port0() refuses an occupied slot.
    #
    rid_entries = inventory.get("rid_to_sid", [])
    for bdf, (_vendor, _device, rid) in EXPECTED_FUNCTIONS.items():
        matches = [
            entry for entry in rid_entries
            if entry.get("rid") == rid
        ]
        require(len(matches) <= 1, f"{bdf}_rid_not_unique")
        for match in matches:
            require(match.get("sid") == 1, f"{bdf}_sid_not_one")
            require(match.get("raw") == (0x80010000 | rid),
                    f"{bdf}_rid_raw_mismatch")

    dart = inventory.get("dart", {})
    require(dart.get("log2_page_size") == 14, "dart_page_size_mismatch")
    require(isinstance(dart.get("pa_width"), int) and
            14 <= dart.get("pa_width", 0) <= 63,
            "dart_pa_width_invalid")
    require(isinstance(dart.get("sid_count"), int) and
            dart.get("sid_count", 0) > 1,
            "dart_sid_count_invalid")
    require((dart.get("protect", 1) & 1) == 0 and
            dart.get("protect_lock", 1) == 0,
            "dart_protected_or_locked")
    require((dart.get("tlb_command", 0x80000000) & 0x80000000) == 0,
            "dart_tlb_busy")
    #
    # "Already active" means the stream can actually TRANSLATE, which needs a
    # VALID TTBR -- not merely a non-zero TCR.  Mirrors m1n1 commit 9f880705
    # ("judge SID liveness by TTBR validity and stream enable"): measured on
    # J414s every SID reads TCR = translate-enable with TTBR = 0, which is the
    # DART's reset default, and with no valid TTBR the endpoint cannot DMA at
    # all.  Requiring TCR == 0 reported dart_sid1_already_active on every boot.
    # ENABLE_STREAMS (0xc00) is deliberately not consulted: m1n1 and Linux both
    # treat it as a write-only set/clear alias with no readable-state contract.
    #
    pre_tcr = dart.get("sid1_tcr")
    pre_ttbr = dart.get("sid1_ttbr")
    require(isinstance(pre_ttbr, int) and (pre_ttbr & TTBR_VALID) == 0 and
            isinstance(pre_tcr, int) and (pre_tcr & ~TCR_TRANSLATE_ENABLE) == 0,
            "dart_sid1_already_active")
    #
    # A latched fault is ERROR bit 31 and nothing else; the address fields are
    # only meaningful while it is set.  Same fix as m1n1 commit 8c5e4409, and
    # the same rule evaluate_installed_wireless_handoff() below already used --
    # this evaluator simply never received it, so it reported three
    # dart_fault_*_nonzero blockers over stale residue with no fault present.
    #
    faults = dart.get("faults", {})
    require((faults.get("error", DART_ERROR_FLAG) & DART_ERROR_FLAG) == 0,
            "dart_fault_pending")
    require(faults.get("streams") == 0, "dart_fault_streams_nonzero")

    #
    # The APCIE port MSI decoder.
    #
    # This used to require the decoder to be OFF here.  That premise was
    # falsified by m1n1 0bffd646 ("program every T602x port's MSI decoder, not
    # just port 0"), which moved the enable into pcie_init_controller() -- i.e.
    # BEFORE the handoff.  Measured on this machine, the pre-handoff capture
    # now reads MSICFG 0x101 with doorbell 0xfffff000 and the full identity
    # map, byte-identical to the post-handoff capture
    # (build/m2-pro-readiness/debug-snapshots/wireless-handoff-*-20260731-*.json).
    #
    # Nothing is weakened by dropping it, because "no SID-1 DMA can land yet"
    # was never this rule's job: it is enforced by dart_sid1_already_active
    # above, which requires TCR translate-disabled and TTBR invalid for SID 1.
    # With SID 1 not translating, the DART blocks every transaction from the
    # radios, MSI writes included, no matter what the root port's decoder does.
    #
    # What IS worth proving here is that the decoder m1n1 left enabled is
    # m1n1's own and not a foreign one, so the doorbell address is checked
    # instead -- the same treatment the map slots below already get.
    #
    msi = inventory.get("port_msi", {})
    config = msi.get("config")
    require(isinstance(config, int), "port_msi_config_unreadable")
    if isinstance(config, int) and (config & PORT_MSI_ENABLE) != 0:
        require(msi.get("address_low") == PORT_MSI_DOORBELL_ADDRESS_LOW and
                msi.get("address_high") == PORT_MSI_DOORBELL_ADDRESS_HIGH,
                "port_msi_doorbell_foreign")
    maps = msi.get("maps", [])
    require(len(maps) == 32, "port_msi_map_count")
    #
    # The map slots are not blank at this point either: pcie_init_controller()
    # writes the full VALID | index identity map at the end of T602X port
    # bring-up.  Accept never-initialised (all invalid) or exactly m1n1's own
    # identity map; anything else is a foreign mapping and a real blocker.
    #
    require(len(maps) == 32 and
            (all((value & 0x80000000) == 0 for value in maps) or
             maps == PORT_MSI_IDENTITY_MAP),
            "port_msi_map_foreign")

    adt = inventory.get("adt_handoff_inputs", {})
    for name in ("apcie_compatible", "dart_compatible", "dart_vm_base",
                 "chosen_memory_map_properties"):
        require(name in adt, f"adt_input_{name}_missing")

    return {
        "schema": 3,
        "evidence_complete": not blockers,
        # A capture is only enough to design the persistent installer. It can
        # never prove table reservation or transfer ownership across Mu/NT.
        "launch_authorized": False,
        "blockers": blockers,
    }


def evaluate_installed_wireless_handoff(
    inventory: dict[str, Any],
) -> dict[str, Any]:
    """Prove the deny-all SID-1 handoff without enabling endpoint DMA."""

    blockers: list[str] = []

    def require(condition: bool, blocker: str) -> None:
        if not condition:
            blockers.append(blocker)

    require(inventory.get("schema") == 3, "schema_not_v3")
    blockers.extend(_platform_identity_blockers(inventory))

    functions = {
        item.get("bdf"): item
        for item in inventory.get("functions", [])
        if isinstance(item, dict)
    }
    require(set(functions) == set(EXPECTED_FUNCTIONS),
            "endpoint_function_set_mismatch")
    for bdf, (vendor, device, _rid) in EXPECTED_FUNCTIONS.items():
        samples = functions.get(bdf, {}).get("samples", [])
        require(len(samples) == 2, f"{bdf}_sample_count")
        for index, sample in enumerate(samples[:2]):
            require(sample.get("vendor_id") == vendor and
                    sample.get("device_id") == device,
                    f"{bdf}_sample{index}_identity_mismatch")
            require((sample.get("command", 0xFFFF) & 0x4) == 0,
                    f"{bdf}_sample{index}_bme_set")
            require(sample.get("msi_enabled") is False,
                    f"{bdf}_sample{index}_msi_enabled")
            require(sample.get("msix_enabled") is False,
                    f"{bdf}_sample{index}_msix_enabled")

    rid_entries = inventory.get("rid_to_sid", [])
    for bdf, (_vendor, _device, rid) in EXPECTED_FUNCTIONS.items():
        matches = [item for item in rid_entries if item.get("rid") == rid]
        require(len(matches) == 1, f"{bdf}_rid_not_unique")
        if len(matches) == 1:
            require(matches[0].get("raw") == (0x80010000 | rid),
                    f"{bdf}_rid_raw_mismatch")

    dart = inventory.get("dart", {})
    tcr = dart.get("sid1_tcr")
    ttbr = dart.get("sid1_ttbr")
    require(tcr == TCR_TRANSLATE_ENABLE, "dart_sid1_tcr_not_translate_enabled")
    require(isinstance(ttbr, int) and (ttbr & TTBR_VALID) == TTBR_VALID,
            "dart_sid1_ttbr_not_valid")
    #
    # The live TTBR must point at the reservation this boot actually derived --
    # not at any constant.  Fail closed when the capture carries no derived
    # base: without one there is nothing to compare against, and silently
    # skipping the strongest check in this evaluator would be worse than
    # blocking.
    #
    expected_base = _reservation_base(inventory)
    require(expected_base is not None, "dart_sid1_ttbr_reservation_unknown")
    if isinstance(ttbr, int) and expected_base is not None:
        require(_decode_ttbr_physical(ttbr) == expected_base,
                "dart_sid1_ttbr_carveout_mismatch")
    require((dart.get("tlb_command", 0x80000000) & 0x80000000) == 0,
            "dart_tlb_busy")
    faults = dart.get("faults", {})
    # T8110 retains implementation-defined error metadata even when no fault
    # is pending. ERROR bit 31 is the validity flag; address fields are only
    # meaningful while it is set. The per-stream fault bitmap must be empty.
    require((faults.get("error", 0x80000000) & 0x80000000) == 0,
            "dart_fault_pending")
    require(faults.get("streams") == 0, "dart_fault_streams_nonzero")

    #
    # The APCIE ROOT-PORT MSI decoder, which is a different thing from
    # Windows-side MSI delivery.  This bit is programmed by m1n1's
    # pcie_t602x_bcm4388_setup_port0() as part of the handoff, so requiring it
    # is correct and stays a hard gate -- the unsolved NT interrupt-affinity
    # work is unrelated and does not make this precondition unreachable.
    #
    # Only the enable BIT may be tested.  Comparing the whole word against 1
    # (as this did) fails on the real register: m1n1's own port bring-up writes
    # 0x100 to MSICFG, so it reads 0x100 before the handoff and 0x101 after,
    # and setup_port0() deliberately preserves the other fields.
    #
    msi = inventory.get("port_msi", {})
    config = msi.get("config")
    require(isinstance(config, int) and (config & PORT_MSI_ENABLE) != 0,
            "port_msi_decoder_not_enabled")
    maps = msi.get("maps", [])
    require(len(maps) == 32 and maps == PORT_MSI_IDENTITY_MAP,
            "port_msi_map_mismatch")

    return {
        "schema": 3,
        "evidence_complete": not blockers,
        "launch_authorized": not blockers,
        "blockers": blockers,
    }
