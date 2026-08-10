# Apple lid-angle sensor

ARM64 KMDF driver that consumes the AOP EPIC service named `las` and exposes a
Windows HID hinge-angle sensor through VHF (`ACPI\NTAS0082`).

## Status

- Portable service matching, report decoding, scaling, HID descriptors,
  publication policy, and telemetry are host-tested.
- The driver cross-builds with KMDF and `vhfkm`.
- The ACPI device is not published by the normal firmware profile and the
  hardware path has not run.
- The raw sample is known to be the byte at offset 1 of a `FAKEHID_REPORT`.
  Treating that byte as degrees is still an assumption; scale and offset are
  registry-configurable.

## Ownership constraint

The lid sensor and `AppleAopAudio` currently contain separate runtime owners
for the same AOP mailbox and SRAM. They must not be published together. The
long-term architecture is `AppleAopBus`, which owns the coprocessor once and
enumerates services such as `las`, `als`, and `aop-audio` as children.

The service is discovered by its announcement name, never by a hardcoded AFK
endpoint. Existing reference tables disagree about endpoint numbering, while
the runtime announcement is authoritative.

## Architecture

- `AppleLidAngle.c`, `.h`, `.inx`: KMDF resources, policy, parameters, and
  telemetry integration.
- `AppleLidAngleHw.c`: RTKit/AFK/EPIC runtime and VHF publication.
- `AppleLidAngleCore.c`, `.h`: service matching, report decode, scaling, and
  publication policy.
- `AppleLidAngleHidCore.c`, `.h`: HID descriptor and report codecs.
- `AppleLidAngleTelemetry.h` and `.layout.json`: versioned telemetry ABI.
- `tests/`: portable core, HID, telemetry, and source-contract tests.

The driver does not stop the AOP or issue EPIC shutdown. It polls the AFK rings
with bounded waits, inspects rather than reprograms the inherited AOP DART, and
publishes no sensor until the named service and a valid sample are observed.

## First hardware validation

Publish the target-specific `LIDA.asl` without `AOPA`, begin with
`BootPolicy=PROBE_ONLY`, and inspect `AppleLidAngleStartTelemetryV1`. A normal
boot should then establish:

1. Whether the AOP was already running.
2. Which services, endpoint, and channel were announced.
3. Whether a `las` report arrived.
4. The observed raw minimum and maximum over a full lid movement.
5. Whether `Windows.Devices.Sensors.HingeAngleSensor.GetDefault()` binds it.

The telemetry layout is machine-readable; a zero success marker means that no
sample reached the driver.

## Build and test

```sh
tools/driver test lid-angle
tools/driver build lid-angle
```

No hardware is contacted by the host test suite.
