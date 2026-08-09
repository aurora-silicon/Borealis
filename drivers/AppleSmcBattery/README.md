# Apple SMC battery driver

ARM64 `battc.sys` miniport for battery data read from the Apple SMC. The driver
binds `ACPI\NTAS0053` and consumes the SMC interface published by
`AppleSmcGpio`; it owns no mailbox or SRAM resources itself.

## Status

- Hardware-verified on J414s: Windows published charge and power state.
- SMC decoding, report publication, stale-report policy, and concurrent query
  planning are host-tested.
- The driver withdraws the battery when required keys are missing, the SMC
  link closes, or a report is no longer fresh.

The default queue must remain parallel. BatteryClass completes supported WDM
IRPs itself; a sequential WDF queue would never dispatch the second request
and can stall system-wide PnP notification processing.

## Data and safety policy

The driver reads SMC keys only. It exposes no SMC write route and does not
charge, discharge, or change platform power policy. Capacity, voltage,
current, temperature, AC, and charging state are published only after the
required values pass width, unit, and consistency checks.

## Layout

- `AppleSmcBattery.c`, `.h`, `.inx`: battc/KMDF integration and callbacks.
- `AppleSmcBatteryLink.c`, `.h`: interface discovery and bounded SMC requests.
- `AppleSmcBatteryCore.c`, `.h`: key decoding and report construction.
- `AppleSmcBatteryPlan.c`, `.h`: polling and publication policy.
- `AppleSmcBatteryTelemetry.h`, `.layout.json`: versioned diagnostics.
- `tests/`: decode, publication, concurrency, telemetry, and source contracts.

Telemetry distinguishes an unopened link, missing keys, a blocked poll, a
stopped scheduler, stale refusals, and notification failures. Read all matching
driver-class instances and compare their `DriverVersion`; old install keys are
not automatically removed.

## Build and test

```sh
drivers/AppleSmcBattery/tests/run-host-tests.sh
drivers/AppleSmcBattery/build-macos.sh
tools/driver package smc-battery
tools/driver verify smc-battery
```

Key meanings follow Asahi's `macsmc-power` implementation and the Windows
battery class contracts. Code is MIT.
