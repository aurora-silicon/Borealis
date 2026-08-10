# Apple GL9755 SD host driver

SD host miniport for the PCIe Genesys GL9755 reader. It replaces inbox
`sdbus.sys` for `PCI\VEN_17A0&DEV_9755` and must not be installed with the
`AppleSdhc` diagnostic filter.

## Why it exists

The GL9755 does not reliably answer 8- or 16-bit MMIO reads. Linux and the
relevant inbox compatibility path both handle this controller by performing
aligned 32-bit reads and extracting the requested field. The inbox path is
gated to ACPI-enumerated controllers and cannot be enabled for this PCI device,
so a replacement function driver is required.

`AppleSdHost` represents register width in the access API: sub-word reads are
implemented only as dword read/shift/mask operations, and writes use bounded
read-modify-write handling where necessary. No caller can accidentally issue a
native sub-word read.

## Status and limits

- The ARM64 driver builds and its portable SDHCI/access-width logic is
  host-tested with sanitizers.
- Hardware execution has not yet been accepted.
- The first revision uses bounded polling because MSI delivery for this device
  has not been demonstrated.
- Initial scope is controller reset, capabilities, card detect, command/PIO
  transfer, and child enumeration. Advanced DMA, tuning, voltage switching, and
  power-management qualification remain later work.

## Layout

- `AppleSdHost.c`, `.h`, `.inx`: Windows SDPORT integration, resources,
  telemetry, and package.
- `AppleSdHostCore.c`, `.h`: width-safe register access, reset, capability,
  command, and bounded-poll planning.
- `check-access-width.py`: linked-image access-width audit.
- `tests/`: portable core and source/binary contract tests.

## Hardware acceptance

1. Use `AppleSdhc` to re-measure 32/16/8-bit reads from Windows. Continue only
   when 32-bit reads are valid and sub-word reads return all ones.
2. Remove `AppleSdhc`, install `AppleSdHost`, and verify the devnode service is
   `AppleSdHost` rather than `sdbus`.
3. Confirm reset and capability telemetry match the measured aperture.
4. Insert a card and verify the storage child, PIO transfer, and volume.

All polls are bounded. A hang is a defect, not an expected failure mode.

## Build and test

```sh
drivers/AppleSdHost/tests/run-host-tests.sh
drivers/AppleSdHost/build-macos.sh
tools/driver package sdhost
```
