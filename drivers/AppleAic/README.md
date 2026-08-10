# Apple Interrupt Controller contract cores

Portable AIC and vGIC contract code consumed by the real Windows HAL extension
under `drivers/AicHal`. This directory is not a KMDF driver and intentionally
contains no PnP project.

## Supported models

- AIC1: T8103 register, target, event, Fast-IPI, and EOI model.
- AIC2: T6000-family layout, CSRT, event, and Fast-IPI model.
- AIC3: multi-die layout, CSRT, event, mask, and EOI model.
- Native normalization: one validated interface over the three CSRT payloads.
- vGIC: m1n1 EL2 list-register, distributor/redistributor, SGI, MADT, and GTDT
  models for the emulated-GIC boot path.

Platform files are fixtures for named machines, not generic defaults. Real
firmware must derive controller bases, geometry, CPU topology, and board data
from the active target and publish a matching versioned CSRT payload.

## Status

The layouts, runtime state machines, table codecs, and emitters are host-tested
without WDK or MMIO. The loadable HAL-extension adapter and its private Windows
ABI gates live in `drivers/AicHal`; that package is the authority for native
Windows deployment status.

## Layout

- `aic{1,2,3}_*.c`, `.h`: generation-specific CSRT, layout, platform fixture,
  and runtime components.
- `aic_native*.c`, `.h`: shared validation, target, transport, and doorbell
  contracts.
- `vgic_*.c`, `.h`: m1n1 emulated-GIC models and ACPI tables.
- `emit_*.c`: offline CSRT/MADT/GTDT emitters.
- `tests/`: strict-warning and sanitizer acceptance suites.

## Test

```sh
drivers/AppleAic/tests/run-host-tests.sh
```

Source files carry detailed provenance and MIT SPDX headers.
