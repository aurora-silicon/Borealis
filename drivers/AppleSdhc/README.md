# Apple SDHCI diagnostic filter

`AppleSdhc.sys` is a diagnostic upper filter for the PCIe GL9755 SD reader. It
is not the production fix and must not be installed with `AppleSdHost`, which
claims the same `PCI\VEN_17A0&DEV_9755` device as the replacement function
driver.

## Confirmed failure

The GL9755 returns valid values for aligned 32-bit MMIO reads but returns all
ones for 8- and 16-bit reads. Inbox `sdbus.sys` uses sub-word accesses for
SDHCI registers, beginning with the software-reset poll, and consequently
returns `STATUS_DEVICE_NOT_READY` even after hardware has cleared the reset.

The inbox compatibility path that converts sub-word reads to dword reads is
restricted to ACPI-enumerated controllers. This reader is PCI-enumerated, so an
INF value or filter cannot enable that path. Use `AppleSdHost` for the actual
width-safe implementation.

## Target prerequisites

On the current J414s target the reader is on PCIe port 1. m1n1 must enable the
port and assert the target's SD power rail before Windows enumeration. The rail
is target data (`gP16`/SMC GPIO pin 22 on the measured machine), not a generic
driver constant. Mu requires no custom SD ACPI device.

## Diagnostic role

The filter can record resource geometry, inbox-host state, and width probes
needed to confirm behavior from Windows. It must not patch inbox code or issue
unbounded accesses. Its telemetry is evidence; a successful filter start does
not make the SD stack operational.

## Build and test

```sh
drivers/AppleSdhc/tests/run-host-tests.sh
tools/driver build sdhc
tools/driver package sdhc
tools/driver verify sdhc
```

For the production driver and the required first Windows-side measurement, see
`../AppleSdHost/README.md`.
