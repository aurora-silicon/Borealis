# Apple ISP camera driver

ARM64 AVStream capture minidriver for the Apple ISP coprocessor
(`ACPI\NTAS0090`). It implements measured bring-up and publishes NV12 capture
formats, but it does not yet deliver frames to applications.

## Status

| Area | State |
| --- | --- |
| ARM64 AVStream binary | Built and linked against `ks.sys`. |
| DART adoption, power, firmware handshake, IPC, sensor and capture configuration | Implemented and host-tested where portable. |
| Target topology | Checked against the J414s ADT fixture when available. |
| Hardware execution | Not yet verified. |
| Frame-buffer exchange and KS `Process` handler | Not implemented. |

The driver stays loaded after a staged bring-up failure so its telemetry can be
read. Reaching the `streaming` phase means `CH_START` was accepted; it does not
mean an application received frames.

## Required safety contract

`CISP_CMD_CH_CAMERA_CONFIG_SELECT` must remain `0` for the current IMX558
target. Other presets enable an ML noise-reduction path that requires an Apple
Neural Engine driver. This restriction is enforced by the core, command
builder, target ACPI, and host tests.

The live target describes one ISP DART node containing three translation
instances plus SMMU/DAPF windows. The driver adopts the inherited SID-0 page
tables, shares one IOVA space, and broadcasts invalidations to all three DART
instances. It does not replace a live inherited domain.

## Architecture

- `AppleIsp.c`, `.h`, `.inx`: AVStream filter/pin descriptors, formats,
  configuration, and telemetry property.
- `AppleIspHw.c`: power, coprocessor, IPC, and CISP runtime.
- `AppleIspDart.c`: inherited-domain validation, mapping, and TLB broadcast.
- `AppleIspCore.c`, `AppleIspBootCore.c`: topology and boot planning.
- `AppleIspCmdCore.c`, `AppleIspIpcCore.c`: command and ring codecs.
- `AppleIspIovaCore.c`: T8110 table/leaf descriptor handling.
- `tests/`: portable suites and optional target-ADT verification.

The telemetry property reports fourteen ordered phases from resource mapping
through `CH_START`, plus the failure status, observed firmware mapping, sensor
identity, and preset count. Interrupt 569 is optional; all first-light waits
have bounded polling fallbacks.

## Remaining work

First run one hardware boot and read the last completed phase. Only after phase
14 should the frame pool, `BUF_H2T`/`BUF_T2H` exchange, KS stream-pointer copy,
and interrupt-driven completion be implemented.

## Build and test

```sh
drivers/AppleIsp/tests/run-host-tests.sh
tools/driver build isp
tools/driver package isp
```

The private ADT fixture is optional and no host test contacts hardware.
