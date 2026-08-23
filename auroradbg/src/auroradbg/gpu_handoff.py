# Copyright (c) 2026 Aurora Silicon

"""Generate, verify and publish the AGX preboot initdata handoff.

Runs inside ``run_guest`` after ``hv.load_raw()`` and before ``hv.start()``.
Both halves of that window are load-bearing:

* after ``load_raw`` because the guest ``boot_args`` are final by then, and the
  reservation is derived from them;
* before ``start`` because ``HV.start()`` is what rebuilds ``hv.adt`` and
  uploads it to the guest -- the only channel by which Mu can be told where the
  blobs are. Mu's ``NtasiResolveAndReserveGpuCarveouts()`` reads
  ``hw-data-a-base``/``-size`` and friends off ``/arm-io/sgx``; with those six
  properties present it resolves all six regions, sets
  ``PrebootHandoffPresent``, skips the zero-filled placeholder path and flips
  ``_DSD``'s ``ntasp,preboot-handoff-present`` to 1. Mu needs no change.

WHAT THIS MODULE REFUSES, AND WHY IT IS NOT OPTIONAL
---------------------------------------------------
AppleAgxGpu's gate is ``ntasi_agx_initdata_blob_has_data()`` -- "not all zero".
The moment m1n1 fills those pages, that gate passes on ANY content, including
initdata generated for another GPU variant or another firmware ABI, for which
the documented failure mode is an unrecoverable firmware crash requiring a full
system reboot. Non-zero is not correct.

So the ADT properties are published only after the stamp m1n1 wrote into each
aperture has been read back and judged: right generator arm, right silicon,
right firmware ABI, right payload sizes, right addresses, three stamps from ONE
run, and payload CRC32s that match what the stamp claims. If any of that fails,
nothing is published -- which leaves Mu's placeholder path and the driver's
existing, non-destructive stop exactly as they are today -- and the run aborts
loudly rather than booting a guest whose GPU state nobody has verified.
"""

from __future__ import annotations

import os
from dataclasses import dataclass
from typing import Mapping

#: Matches m1n1's HV: the guest ADT is uploaded into align_up(devtree_size,
#: 16 KiB) bytes reserved by load_raw(). Adding properties must not outgrow it.
ADT_ALIGNMENT = 0x4000


@dataclass(frozen=True, slots=True)
class GpuHandoffState:
    reservation_base: int
    reservation_size: int
    hwdata_a_base: int
    hwdata_b_base: int
    globals_base: int
    builder_arm: int
    chip_id: int
    gpu_rev_id: int
    num_cores: int
    firmware_compat: tuple[int, int]
    payload_crc32: tuple[int, int, int]


def _enabled(environment: Mapping[str, str]) -> bool:
    value = environment.get("AURORADBG_GPU_INITDATA", "0")
    if value not in ("0", "1"):
        raise RuntimeError("AURORADBG_GPU_INITDATA must be 0 or 1")
    return value == "1"


def _align_up(value: int, alignment: int = ADT_ALIGNMENT) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def _adt_budget(hv) -> int:
    """Bytes HV.load_raw() reserved for the uploaded guest ADT."""
    return _align_up(int(hv.u.ba.devtree_size))


def _publish_with_size_guard(hv, helper, agreed) -> dict:
    """Add the six properties, then prove the ADT still fits its window.

    HV.start() writes ``self.adt.build()`` to ``self.adt_base`` unconditionally,
    and ``load_raw()`` only advanced ``guest_base`` by
    ``align(devtree_size)``. An oversized ADT would silently run into the
    TrustCache region that follows it, so the growth is checked here rather
    than discovered as guest corruption.
    """
    budget = _adt_budget(hv)
    before = len(hv.adt.build())
    written = helper.publish_adt_regions(hv.adt, agreed)
    after = len(hv.adt.build())

    if after > budget:
        for name in written:
            try:
                delattr(hv.adt["arm-io"]["sgx"], name)
            except AttributeError:
                pass
            except KeyError:
                pass
        raise RuntimeError(
            "publishing the GPU preboot handoff would grow the guest ADT from "
            f"{before:#x} to {after:#x} bytes, past the {budget:#x} window "
            "HV.load_raw() reserved for it; the properties were removed and "
            "nothing was published"
        )
    return {"written": written, "adt_before": before, "adt_after": after, "adt_budget": budget}


def install(
    hv,
    *,
    environment: Mapping[str, str] | None = None,
    helper=None,
) -> GpuHandoffState | None:
    """Fill, verify and publish the AGX preboot initdata triple."""
    environment = os.environ if environment is None else environment
    if not _enabled(environment):
        return None

    if helper is None:
        from m1n1 import gpu_handoff as helper

    m1n1_view = helper.boot_args_view(hv.u.ba, "m1n1 boot_args")
    mu_view = helper.boot_args_view(hv.tba, "Mu guest boot_args")
    agreed = helper.derive_agreed_reservation(m1n1_view, mu_view)

    status = hv.p.gpu_initdata_fill(agreed["base"], agreed["size"])
    if status != 0:
        raise RuntimeError(
            "m1n1 AGX initdata generation failed for "
            f"{agreed['base']:#x}+{agreed['size']:#x}: status={status}"
        )

    raw = bytes(hv.iface.readmem(agreed["base"], agreed["size"]))
    stamp = helper.verify_reservation(raw, agreed)

    published = _publish_with_size_guard(hv, helper, agreed)

    print(
        "Windows GPU initdata handoff: PASS ("
        f"reservation {agreed['base']:#x}+{agreed['size']:#x}, "
        f"hw_data_a {agreed['hwdata_a_base']:#x}+{helper.HWDATA_A_MAP_SIZE:#x}, "
        f"hw_data_b {agreed['hwdata_b_base']:#x}+{helper.HWDATA_B_MAP_SIZE:#x}, "
        f"globals {agreed['globals_base']:#x}+{helper.GLOBALS_MAP_SIZE:#x})"
    )
    print(
        "Windows GPU initdata handoff: identified as "
        f"{helper.BUILDER_NAMES.get(stamp['builder_arm'], 'unknown')} "
        f"(arm {stamp['builder_arm']}, generator ABI {stamp['generator_abi']}), "
        f"chip {stamp['chip_id']:#x} rev {stamp['gpu_rev_id']} "
        f"{stamp['num_cores']} cores, firmware ABI "
        f"{stamp['firmware_compat_maj']}.{stamp['firmware_compat_min']}, "
        f"payload CRC32 {stamp['hwdata_a_crc32']:#010x}/"
        f"{stamp['hwdata_b_crc32']:#010x}/{stamp['globals_crc32']:#010x}"
    )
    print(
        "Windows GPU initdata handoff: guest ADT grew "
        f"{published['adt_before']:#x} -> {published['adt_after']:#x} of "
        f"{published['adt_budget']:#x}; Mu will report "
        "preboot-handoff-present=1"
    )

    return GpuHandoffState(
        reservation_base=agreed["base"],
        reservation_size=agreed["size"],
        hwdata_a_base=agreed["hwdata_a_base"],
        hwdata_b_base=agreed["hwdata_b_base"],
        globals_base=agreed["globals_base"],
        builder_arm=stamp["builder_arm"],
        chip_id=stamp["chip_id"],
        gpu_rev_id=stamp["gpu_rev_id"],
        num_cores=stamp["num_cores"],
        firmware_compat=(
            stamp["firmware_compat_maj"],
            stamp["firmware_compat_min"],
        ),
        payload_crc32=(
            stamp["hwdata_a_crc32"],
            stamp["hwdata_b_crc32"],
            stamp["globals_crc32"],
        ),
    )
