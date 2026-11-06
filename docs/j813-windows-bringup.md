# J813 Windows continuation

J813 / Mac17,3 / T8142 has recorded Windows installation and internal-SSD
boot, keyboard/trackpad input, and an inherited framebuffer. The root and
target READMEs' UEFI-only status predates those results (commits `c04f0ac`
and `0b36f7b`). Those results do not qualify every later source revision.

## Current work boundary (2026-11-06)

J813 is now available for this work. The authorized boot chain is public
Aura -> Mu -> Windows. Keep source changes in the isolated Windows, Mu and
Aura worktrees; preserve the Linux/audio task's checkouts. The last target
readback was the idle Linux session, not Windows. Host builds and endpoint
models are not hardware qualification. Firmware and driver revisions must
be pinned and target state verified before changing the live boot session.

## Order of integration

1. Build the existing N1 Windows consumers with the real ARM64 WDK and fix
   API/ABI errors. Produce independently verifiable build receipts.
2. Implement the N1 Control/PCI/DART provider against the measured Linux
   contract. Establish per-function DMA ownership, firmware provenance,
   clean shutdown, and reset recovery before enabling either consumer.
3. Qualify Wi-Fi association, DHCP, bidirectional traffic, cancellation and
   reconnect; then integrate WifiCx/Windows WLAN. Qualify Bluetooth HCI,
   ACL and reconnect separately.
4. Port the measured J813 display, power/battery, USB and audio interfaces.
   Keep GPU submission, audio protection, and suspend/resume as separate
   hardware acceptance gates. Do not copy M2 Pro addresses into J813.

Reference Linux tree: `j813/j813-linux/linux`, baseline `78828af3d927`.
N1 source: `drivers/net/wireless/apple/centauri/`; traffic evidence:
`tools/aurora/j813/N1-DATA-RINGS.md`. This is a pinned reference, not a claim
that it includes all subsequent Linux integration work.

## Host build failure model (written before implementation)

- Source may use nonexistent WDK APIs, wrong callback signatures, incompatible
  struct fields, or unresolved imports; compile every translation unit against
  the real pinned headers with warnings as errors and link real ARM64 images.
- A host or user-mode image may be mistaken for a kernel driver; inspect the
  PE machine, subsystem, entry point, flags and imports.
- The Wi-Fi image may omit its NetAdapterCx binding; verify its class-binding
  exports in addition to the KMDF loader imports.
- INF substitution may leave template tokens or the wrong architecture,
  hardware identity, binary or KMDF version; verify each generated INF.
- An old build or modified input may be presented as current; capture source,
  header, library and tool hashes and verify artifact hashes independently.
- A failed build may leave a success receipt or installable-looking stale
  result; only publish a receipt after every required build check passes.
- Build output may be nondeterministic; compare independently rebuilt driver,
  INF and platform-library hashes. Exclude runtime timestamps and output
  directory names from binary/archive content.
- A successful build may be mistaken for working wireless; every receipt
  distinguishes the built platform provider from absent hardware qualification.

## Hardware acceptance artifacts (pending validated Aura/Mu boot path)

Pin firmware, kernel/driver and boot-stack hashes; record device inventory,
boot trace, and per-test results. Wi-Fi must include a DHCP lease and traffic
in both directions, not just DMA completion. Record disconnect/reconnect and
power-cycle outcomes. Bluetooth requires actual HCI and ACL traffic, not just
a published child device. Preserve negative cases and failures in the same
artifact. Existing Linux audio ownership/protection gates remain mandatory.

## Completed offline baseline

Both kernel consumers build with warnings as errors against the real WDK.
The Wi-Fi link-state initializer now supplies the required pause-function and
autonegotiation arguments, explicitly advertising neither feature.
`tools/driver` exposes `build`, `verify` and `test` for `centauri-wireless`.

The current retained local result is
[`build/centauri-bus-audit-e2e/e2e-result.json`](../build/centauri-bus-audit-e2e/e2e-result.json):
12 command-level checks pass, including two independently built sets with
identical bus/radio-driver/INF/platform-library hashes, tamper refusals and failed-build
handling. Each build receipt fingerprints source files, consumed dependency
headers, imported libraries and tools. This validates compilation and artifact
integrity; it does not execute the Windows drivers.

## Completed offline Control/DART integration

The independent Windows implementation now provides:

- T8110 DART tables with 16-KiB pages and the working Linux DTS's shared SID 0
  for Control/Alpha/Beta RIDs 0x100/0x101/0x102. It refuses inherited/locked
  domains, invalid VA/PA alignment and overlapping allocations, and performs
  version-appropriate TLB invalidation before publishing/releasing mappings.
- The Control ROM descriptor, secondary FTAB expansion, IPC context,
  `mswc`/`mswb`/`msww` handoffs and CCHI startup, using retained DMA ownership.
- Exclusive per-radio leases and a KMDF adapter for the existing
  `CEN_PLATFORM_INTERFACE`, bound to actual radio PDOs after re-enumeration.
  Failed preparation now quiesces a lease before freeing any consumer buffers.
- An ARM64 static library and `AppleCentauriBus.sys`, built with the same real
  WDK and warnings-as-errors settings as both radio consumers. The bus now
  supplies the kernel allocator, MMIO/MSI, firmware hash verification and
  radio PDO/interface registration. It is not installed or hardware-qualified.

[`build/centauri-platform-final/platform-result.json`](../build/centauri-platform-final/platform-result.json)
records 26 passing ASan/UBSan scenarios. The offline endpoint model services
DMA by walking the generated DART tables and checks ordered firmware/CCHI
exchanges, mapping reuse, wrong/stale ownership, timeouts and retention after
failed drains/invalidations. The evidence includes source snapshots and JSONL
register transcripts. A separate
[`PCIe result`](../build/centauri-pcie-audit-green/pcie-result.json) records 13
passing reset/drain scenarios, including ignored programming, invalid BAR
masks and failure after PERST release. The WDF adapter and bus are compiled,
not executed, by these checks.

See [platform design and integration contract](../drivers/AppleCentauriCommon/PLATFORM.md).

## Next implementation boundary: Mu handoff and runtime qualification

The radio protocol consumers are not the whole Linux driver. The reference
Linux tree also supplies:

| Linux implementation | Current Windows implementation / remaining work |
| --- | --- |
| `centauri_pci.c`: PCI probe, 40-bit DMA admission, ROM firmware/descriptor ownership | Core and bus own firmware/descriptors, resource claims, MSI and firmware hash validation; Mu handoff and physical qualification remain |
| `centauri_port.c`: measured J813 preboot-to-boot bridge transition | Windows PCIe engine implements the transition with bounded waits and checked readbacks; physical qualification remains |
| `centauri_ipc.c`: CCHI startup and `mswc`/`mswb`/`msww` handoffs | Startup and retained handoffs implemented in the offline-tested core; ongoing Control event service remains |
| Kernel DMA/IOMMU subsystem | DART leases, kernel coherent allocation and MMIO backend exist; proven hardware quiescence and Windows PnP qualification remain |

The current Windows `AppleDart` integration admits a J414s-specific inherited
domain at `0x594000000`, SID 1, with the Broadcom two-function client ABI.
It is not an N1 provider. Do not connect it to `CEN_PLATFORM_INTERFACE`, pass
CPU physical addresses as IOVAs, or remove the consumers' provider check to
make a device appear started. The next deliverable is the Mu ACPI handoff for
the exclusive bus and runtime qualification of its hardware callbacks.
Reset recovery and power lifecycle
also remain: this core deliberately supports only one cold-boot epoch and
quarantines uncertain DMA. These are offline components, not Windows wireless
hardware qualification. See [bus backend details](../drivers/AppleCentauriCommon/BUS.md).
