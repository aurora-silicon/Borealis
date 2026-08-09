# Apple debug UART serial driver

ARM64 KMDF driver for the Apple/Samsung S5L8900-lineage debug UART published
as `ACPI\APPL8900`. It exposes the device as a standard Windows COM port
(`\\.\COM1`) through `GUID_DEVINTERFACE_COMPORT` and the normal `SERIAL_*`
IOCTL contract.

This driver does not provide early kernel debugging or EMS/SAC. Those paths
use ACPI DBG2 and kernel transports before this PnP driver loads.

## Status

- Standard COM-port publication, baud configuration, synchronous TX, FIFO RX,
  timeouts, cancellation, statistics, and software flow control are built.
- RX uses the interrupt when available and a bounded periodic poll fallback.
  The published high physical AIC line has not been proven deliverable as a
  Windows GSIV, so correctness does not depend on it.
- The portable register, queue, pending-read, and `hv_xfer` logic is
  host-tested.
- Hardware line control remains fixed to 8-N-1. Hardware handshaking, parity,
  break control, `WAIT_ON_MASK`, and TX interrupts are not implemented.

## Architecture

- `AppleSerial.c`, `.h`, `.inx`: KMDF device, COM-port publication, I/O, power,
  ISR, and polling integration.
- `AppleSerialCore.c`, `.h`: portable UART register and request-state logic.
- `AppleHvXfer.c`, `.h`: optional Windows endpoint for m1n1's bulk transfer
  channel.
- `AppleHvXferCore.c`, `.h`, `AppleHvXferIoctl.h`: portable transfer protocol
  and public IOCTL definitions.
- `tests/`: UART core tests, transfer simulation, and m1n1 ABI parity checks.

The UART base and interrupt are always taken from ACPI resources. Target
addresses do not appear in the driver. The register behavior follows m1n1,
Project Mu, and Asahi Linux's `apple,s5l-uart` implementation.

The `hv_xfer` feature is inert until explicitly attached to a doorbell supplied
for the current boot. Its protocol and bring-up procedure are documented in
`../m1n1/docs/hv-bulk-xfer.md` in the workspace.

## Build and test

```sh
tools/driver build serial
drivers/AppleSerial/tests/run-host-tests.sh
```

The host suite includes strict-warning and sanitizer builds plus an ABI parity
check when the sibling m1n1 checkout is available.
