# Apple SMC battery driver

ARM64 `battc.sys` miniport for battery data read from the Apple SMC. The driver
binds `ACPI\NTAS0053` and consumes the SMC interface published by
`AppleSmcGpio`; it owns no mailbox or SRAM resources itself.

## Status

- NOT working on hardware, and cannot work as currently wired.  Both
  telemetry records on the J414s carry `success_marker == 0`: no build of
  this driver has ever published a battery.  Root cause (measured live,
  0.5.0.0 changelog has the full evidence): GpioClx routes
  `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION` to the miniport only for
  resource-hub connection handles, and completes it with
  `STATUS_INVALID_DEVICE_REQUEST` on the device-interface handle this driver
  opens -- AppleSmcGpio never sees the call.  Windows therefore shows the
  no-battery X; the flyout's "100%, plugged in" is the shell's no-battery
  placeholder, not a value from this driver.
- Unblocking requires a change OUTSIDE this driver: AppleSmcGpio must serve
  the diagnostic surface before GpioClx's queues (WDM IRP preprocess on its
  devnode), or firmware must publish an SMC-diag devnode GpioClx does not
  own.  This driver's side of the contract is unchanged and works against
  either the moment one exists.
- SMC decoding, report publication, stale-report policy, link-failure
  classification, and concurrent query planning are host-tested.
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
