# J813 Linux Wi-Fi checkpoint, September 9, 2026

This source-only workbench preserves the hardware-qualified N1 Wi-Fi driver,
native Linux RAM boot workflow and macOS hypervisor tracing tools used to find
the DHCP blocker. It is an experimental lab checkpoint, not an installed OS
image or an automatically managed network stack.

## Proven result

The native TX trace identified packet preparation value 4 in bits 17:15.
A same-association Linux 0/4/0 crossover returned 0/3, 3/3 and 0/3 DHCP
offers. With the fix enabled by default, a fresh RAM boot using normal TR25
completed Discover, Offer, Request and ACK. Router and incoming host pings,
DNS resolution and an HTTP download passed. A subsequent ping explicitly
bound to wlan0 reached Google DNS with 5/5 replies, zero loss and 28.298 ms
average round-trip latency. The W=1 module build passed.

The qualified setup uses `station_link_addresses=1`. Long-term reliability,
throughput, roaming, suspend/resume and automatic connection management remain
unqualified. Resident Stage 1 and installed boot files were preserved.

## Source layout

- `n1/`: GPL-2.0 experimental out-of-tree PCIe/firmware/Wi-Fi module.
- Top-level scripts: RAM chainload, build, serial transport, credential-safe
  WPA setup and bounded packet tests.
- `hv/`: exact-build macOS tracing and host regressions. Native guest inputs
  are private and are not part of this repository.
- `README.md`, `N1-PROGRESS.md`, `N1-DATA-RINGS.md`: working setup, chronology
  and evidence summaries. Paths to private evidence are references only.

The tracked source retains the tested lab layout: scripts expect the
workbench at `/Users/mcruz/Developer/aurora-silicon/j813-linux`, sibling
`AuroraSilicon/auroradbg` and the dedicated `j813-builder` Lima VM. To reproduce
on this lab host, copy these source files into that workbench and place the
matching source checkouts in `linux/`, `m1n1/`, `u-boot/` and `hv/m1n1/`.
Other hosts must adapt paths and provision their own target-specific inputs;
do not blindly reuse controller IDs or captured boot policy from another Mac.

The companion source revisions are recorded in `SOURCE-REVISIONS.md`.
No firmware, calibration, kernelcache, signed boot object, private packet
capture, generated RAM image, credential or webhook value is included.
