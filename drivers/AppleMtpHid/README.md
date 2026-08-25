# Apple MTP/DockChannel HID driver

ARM64 KMDF/VHF driver for built-in input devices transported by Apple's MTP
coprocessor over DockChannel (`ACPI\NTAS0050`). The current target exposes the
keyboard, multitouch surface, and actuator through this path rather than SPI.

## Status

- MTP/DockChannel handoff, STM-first enable, keyboard creation, and actuator
  enable are hardware-verified on J414s.
- The trackpad path translates Apple contact frames into a synthetic Windows
  Precision Touchpad collection. Version 0.2.4 restores J414s' Asahi-compatible
  four-byte power-method-1 reset while retaining M5's nine-byte method 2. It
  also preserves the board installer's firmware path across driver upgrades;
  this is hardware-verified with `MTP-01-2` and its Precision Touchpad child
  started on J414s.
- Keyboard and actuator children remain independent when multitouch firmware,
  dimensions, or translation fails.

No Apple firmware is committed. The installer or user must extract the
machine-specific Multitouch CBOR container, place it on the Windows volume,
and set the driver's `Parameters\\FirmwarePath` value when the generic
`\\SystemRoot\\System32\\drivers\\tpmtfw.bin` name is not used. Package
upgrades do not overwrite an existing machine-specific value. The driver parses
the container as a bounded `HIDF` v1 image, stages it only in the resource
supplied for that boot, and uses it only by the multitouch endpoint.

## Platform contract

ACPI supplies DockChannel IRQ/config/data resources, the platform interrupt,
optional firmware staging memory, and ordered GPIO connections for AFE/STM
reset. The driver uses translated resources and resolves the exact firmware
names `afe-reset` and `stm-reset` the same way Asahi does; opaque INIT token
values are echoed to firmware but are not treated as stable board IDs. It does
not contain target MMIO addresses or derive physical pins from names.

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
