#!/usr/bin/env python3
"""Silence high-volume m1n1 USB RX diagnostic format strings in RAM."""

from m1n1.proxy import M1N1Proxy, UartInterface
from m1n1.proxyutils import bootstrap_port


NEEDLES = (
    b"USB RXDIAG: event",
    b"USB RXDIAG: OUT complete",
)
KNOWN_OFFSETS = {
    b"USB RXDIAG: event": (0x569B4,),
    b"USB RXDIAG: OUT complete": (0x58AF1,),
}
SCAN_SIZE = 0x80000
SCAN_CHUNK_SIZE = 0x4000


def main():
    iface = UartInterface()
    proxy = M1N1Proxy(iface, debug=False)
    bootstrap_port(iface, proxy)

    base = proxy.get_base()
    matches = []
    seen_addresses = set()

    # The installed J813 proxy relocates on every boot, but these format-string
    # offsets are stable.  Verify them with tiny reads before falling back to a
    # scan; a multi-megabyte scan over the noisy RX endpoint can itself make the
    # T8142 controller disappear.
    for needle, offsets in KNOWN_OFFSETS.items():
        for offset in offsets:
            address = base + offset
            if iface.readmem(address, len(needle)) == needle:
                matches.append((needle, address))
                seen_addresses.add(address)

    if len({needle for needle, _ in matches}) == len(NEEDLES):
        scan_required = False
    else:
        scan_required = True

    overlap = max(map(len, NEEDLES)) - 1
    previous = b""
    for offset in range(0, SCAN_SIZE if scan_required else 0, SCAN_CHUNK_SIZE):
        chunk = iface.readmem(base + offset, min(SCAN_CHUNK_SIZE, SCAN_SIZE - offset))
        window = previous + chunk
        window_base = base + offset - len(previous)
        for needle in NEEDLES:
            cursor = 0
            while True:
                found = window.find(needle, cursor)
                if found < 0:
                    break
                address = window_base + found
                if address not in seen_addresses:
                    matches.append((needle, address))
                    seen_addresses.add(address)
                cursor = found + len(needle)
        previous = chunk[-overlap:]

    if not matches:
        print("m1n1 RXDIAG is already quiet or its format strings moved")
        return

    mmu_state = proxy.mmu_disable()
    try:
        for needle, address in matches:
            iface.writemem(address, b"\0")
            print(f"silenced {needle.decode()} at {address:#x}")
    finally:
        proxy.mmu_restore(mmu_state)


if __name__ == "__main__":
    main()
