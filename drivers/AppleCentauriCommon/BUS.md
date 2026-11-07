# N1 exclusive bus backend

The Windows backend uses a dedicated ACPI-enumerated bus owner. Mu must grant
it the N1 host-controller resources instead of exposing that controller through
the generic PCI root. The driver must not rewrite bus numbers, BARs or MSI
capabilities belonging to `pci.sys`. Radio PDOs remain normal PnP devices and
receive the existing platform interface and a read-only PCI identity interface.

## Failure model written before implementation

- A missing, duplicate, overlapping, translated-to-another-address or wrong-size
  ACPI resource must fail before mapping or changing hardware. The ACPI ID is
  specific to J813 and this ownership contract. A registry switch cannot grant
  ownership. Mu must exclude the same controller from PCI/MCFG enumeration.
- Firmware must be read from the fixed system-driver path, bounded to 64 MiB,
  checked against the provisioned SHA-256, and held immutable through boot.
  Missing or mismatched provenance must fail before hardware startup.
- Allocation must preserve the original kernel allocation token, ensure both
  CPU VA and physical address are 16-KiB aligned and below the DART PA limit,
  and free only through the core's confirmed-drain path.
- A cyclic/invalid capability list, incorrect root/endpoint identity, disabled
  bridge window or BAR outside the granted aperture must prevent startup.
  Both halves of a 64-bit BAR's sizing mask must be validated, and assigned
  BARs, bridge windows, MSI addresses and bus-master enable require readback.
  A failed cycle after releasing PERST must not leave software claiming that
  reset is still asserted; a subsequent global drain must assert it again.
- The measured Linux port sequence must cease endpoint configuration accesses
  while the link is down, retain DMA allocations, restore bridge windows before
  endpoint configuration and check link/PHY waits. Any timeout must stop the
  sequence and retain affected memory.
- Clearing BME or seeing Transactions Pending clear alone is not a DMA-drain
  certificate. A per-radio drain requires advertised PCIe FLR completion; if
  unavailable, fail closed without resetting the sibling. Global drain uses
  asserted PERST and confirmed link-down. No silent fallback or sleep-only
  reclamation is permitted.
- Child PDOs must be bound before publishing the platform interface. Removal
  must stop new queries, retain outstanding interface users, and keep MMIO and
  DMA resources pinned when the provider cannot stop safely.
  Each configuration-interface reference must retain its child context as
  well as the parent bus. Identity reads must not race a bridge reset or touch
  a removed MMIO aperture; the radio consumers need only a cached PCI header.
- A build is not a boot. Offline register traces and actual WDK compile/link
  evidence are required before any Aura -> Mu -> Windows hardware attempt.

Linux reference: `centauri_port.c`, `centauri_pci.c` and `centauri_ipc.c` at
`78828af3d92757f15a2fae3eeac3ed1e31d17970`. The port register sequence is a
behavioral reference; Windows resource and PnP ownership are implemented here.

## Implementation and evidence

`AppleCentauriBus.sys` supplies the concrete KMDF bus and host operations.
It binds to `ACPI\AURA8130` and requires exactly six exclusive, untranslated
memory grants: ECAM `0x1cb0000000/0x200000`, DART `0x488000000/0x20000`, port
`0x488028000/0x4000`, PHY `0x48f010000/0x1000`, GPIO `0x39a000300/4`, and the
BAR window `0xb80000000/0x600000`. It publishes `AURORA\N1ALPHA` and
`AURORA\N1BETA` children after Control boot. Each child supplies the platform
lease interface and a cached read-only PCI identity header. Both the parent
and child are referenced while a configuration interface is held.

Raw and translated lists may include opaque device-private metadata, with a
maximum of 24 total descriptors. The six memory grants must still be unique,
exclusive, read/write, and identical on both sides. Unknown descriptor types and
missing/duplicate ranges fail before firmware or MMIO access. The production
`BusPrepare` admission boundary is replayed by
`tests/e2e/centauri-bus-resources.py`; see the
[failure model and evidence](../../docs/j813-n1-resource-admission.md).

The fixed firmware path is `\SystemRoot\System32\drivers\AppleN1-25G76.ftab`.
The device key must provide `FirmwareSha256` as a 32-byte REG_BINARY matching
the authorized image. No firmware, hash default or identity is bundled.

The PCIe engine validates complete 64-bit BAR sizing, capability-list bounds,
bridge windows, and readback of BAR/MSI/BME programming. It does not use BME
clear alone to authorize frees. Per-radio drain requires advertised FLR;
global drain asserts PERST and waits for the link and port indicators. These
are implemented protocols, not hardware-proven quiescence claims.

`tests/e2e/centauri-pcie.py` retains an ASan/UBSan executable, source snapshot
and JSONL writes for 13 scenarios. A failure after PERST release verifies that
a subsequent global drain reasserts reset without reading a down endpoint.
Negative cases include an invalid 64-bit BAR mask and ignored bridge, BAR or
MSI programming. The Control/DART model separately covers 26 scenarios.
`tests/e2e/centauri-build.py` performs real-WDK compilation, link, receipt
and deterministic-artifact checks for all three `.sys` images, the library,
the Wi-Fi control utility, and their mandatory PE validation receipts.

The WDF bus and PnP lifecycle remain unexecuted. Mu must publish the exclusive
ownership handoff before this driver can bind. General suspend/resume, reusable
radio epochs and recovery of quarantined allocations are not implemented.
Do not install this source build on a generic PCI N1 root or describe the model
as evidence of Windows wireless operation.
