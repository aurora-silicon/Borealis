#!/usr/bin/env python3
"""Hot-patch the installed pre-T8142 m1n1 timer-FIQ path in RAM.

The m1n1 proxy installed on the J813 predates the T8142 fallback in the
current source tree.  Reads of VM_TMR_FIQ_ENA_EL2 still work, but writes trap
at EL2 once Mu enables the AIC.  Translate that old routine to the same
architectural CNTP/CNTV IMASK operations used by the current source.

This script runs inside ``run_guest.py`` and deliberately patches only the
exact verified instruction signature of the installed resident image.
"""

import struct

from m1n1.proxy import M1N1Proxy, UartInterface
from m1n1.proxyutils import bootstrap_port


# offset: (verified resident instruction, T8142-safe replacement)
PATCHES = {
    0x1429C: (0xD53DF16A, 0xD53DE22A),  # mrs x10, VM... -> CNTP_CTL_EL02
    0x142A4: (0x927EF949, 0xB27F0149),  # clear ENA_P -> set CNTP IMASK
    0x142A8: (0xD51DF169, 0xD51DE229),  # msr VM... -> CNTP_CTL_EL02
    0x14434: (0xB27F014A, 0x927EF94A),  # set ENA_P -> clear CNTP IMASK
    0x14438: (0xD51DF16A, 0xD51DE22A),  # msr VM... -> CNTP_CTL_EL02
    0x14444: (0xD53DF16A, 0xD503201F),  # keep CNTV_CTL_EL02 already in x10
    0x1444C: (0x927FF949, 0xB27F0149),  # clear ENA_V -> set CNTV IMASK
    0x14450: (0xD51DF169, 0xD51DE329),  # msr VM... -> CNTV_CTL_EL02
    0x1445C: (0xB240014A, 0x927EF94A),  # set ENA_V -> clear CNTV IMASK
    0x14460: (0xD51DF16A, 0xD51DE32A),  # msr VM... -> CNTV_CTL_EL02
}


def main():
    iface = UartInterface()
    proxy = M1N1Proxy(iface, debug=False)
    bootstrap_port(iface, proxy)
    base = proxy.get_base()

    def read_word(offset):
        return struct.unpack("<I", iface.readmem(base + offset, 4))[0]

    observed = {offset: read_word(offset) for offset in PATCHES}
    old_first, _ = PATCHES[min(PATCHES)]

    if all(observed[offset] == replacement for offset, (_, replacement) in PATCHES.items()):
        print("T8142 resident timer-FIQ hot-patch is already active")
        return
    if observed[min(PATCHES)] != old_first:
        print("Resident timer-FIQ signature is not present; no hot-patch needed")
        return

    mismatches = [
        (offset, observed[offset], expected)
        for offset, (expected, _) in PATCHES.items()
        if observed[offset] != expected
    ]
    if mismatches:
        details = ", ".join(
            f"{offset:#x}={actual:#010x} (expected {expected:#010x})"
            for offset, actual, expected in mismatches
        )
        raise RuntimeError(f"refusing partial resident timer-FIQ patch: {details}")

    patch_start = base + min(PATCHES)
    patch_size = max(PATCHES) - min(PATCHES) + 4
    mmu_state = proxy.mmu_disable()
    try:
        for offset, (_, replacement) in PATCHES.items():
            iface.writemem(base + offset, struct.pack("<I", replacement))
        proxy.dc_cvau(patch_start, patch_size)
        proxy.ic_ivau(patch_start, patch_size)
    finally:
        proxy.mmu_restore(mmu_state)

    failed = [
        offset
        for offset, (_, replacement) in PATCHES.items()
        if read_word(offset) != replacement
    ]
    if failed:
        raise RuntimeError(
            "resident timer-FIQ hot-patch verification failed at "
            + ", ".join(f"{offset:#x}" for offset in failed)
        )

    print("Applied T8142 resident timer-FIQ hot-patch (10 instructions)")


if __name__ == "__main__":
    main()
