# Apple MTP/DockChannel HID driver

ARM64 KMDF/VHF driver for built-in input devices transported by Apple's MTP
coprocessor over DockChannel (`ACPI\NTAS0050`). The current target exposes the
keyboard, multitouch surface, and actuator through this path rather than SPI.

## Status

- MTP/DockChannel bootstrap, STM-first enable, firmware upload, GPIO reset,
  keyboard creation, and actuator enable are hardware-verified on J414s.
- The trackpad path translates Apple contact frames into a synthetic Windows
  Precision Touchpad collection. Translation is host-tested and awaits a clean
  hardware acceptance run.
- Keyboard and actuator children remain independent when multitouch firmware,
  dimensions, or translation fails.

No Apple firmware is committed. The installer or user must extract the
machine-specific Multitouch CBOR container, place it on the Windows volume,
and set the driver's `Parameters\\FirmwarePath` value when the generic
`\\SystemRoot\\System32\\drivers\\tpmtfw.bin` name is not used. The driver
parses it as a bounded `HIDF` v1 image, stages it only in the resource supplied
for that boot, and uses it only by the multitouch endpoint.

## Platform contract

ACPI supplies DockChannel IRQ/config/data resources, interrupt 677, optional
firmware staging memory, and named GPIO connections for AFE/STM reset. The
driver uses translated resources and validates target-provided GPIO identities;
it does not contain target MMIO addresses or derive physical pins from names.

Before Windows starts the device, firmware or m1n1 must leave MTP/DART and the
ASC running, release DockChannel ownership, preserve pending INIT messages, and
retain the firmware-staging mapping.

The package depends on Windows' inbox VHF/HID components (`vhf.sys` and
`mshidkmdf.sys`). A full Windows installation binds the VHF children through
`hidvhf.inf`. Setup's WinPE does not perform that child install, so the driver
detects an otherwise unconfigured child, writes the same minimal service/class
binding, and re-reports it once; an already bound child is never changed.

## Architecture

- `AppleMtpHidDriver.c`, `.h`, `.inx`: KMDF resources, VHF children, power,
  timers, and settings.
- `AppleMtpProtocol.c`, `.h`: MTP framing, command lanes, endpoints, and
  bootstrap.
- Portable cores cover stream reassembly, HID extraction, trackpad geometry,
  contact translation, and bounded request ownership.
- `tests/`: protocol, parser, HID, PTP, and source-contract tests.

## Build and test

```sh
drivers/AppleMtpHid/tests/run-host-tests.sh
drivers/AppleMtpHid/build-macos.sh
tools/driver package mtp-hid
tools/driver verify mtp-hid
```

Transport formats follow m1n1 and Asahi; the Windows-visible collection follows
Microsoft's Precision Touchpad contract.
