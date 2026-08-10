# Apple Broadcom Bluetooth transport

ARM64 KMDF transport for Apple PCIe Broadcom Bluetooth functions
`14e4:5f71` and `14e4:5f72`. It exposes an `MS_BTHX_BTHMINI` child to the
Windows Bluetooth stack and implements the five `IOCTL_BTHX_*` transport
operations over Broadcom converged-IPC rings.

The protocol, ring topology, OTP selection, calibration/PTB commands, and
firmware boot sequence are clean-room adaptations of Asahi Linux's
`hci_bcm4377` driver.

## Status

| Area | State |
| --- | --- |
| Synthetic QEMU transport | Implemented and used for transport testing. |
| Physical BCM4388 boot and DART mapping | Hardware-verified through a live HCI transport. |
| BTHX child and control routing | Implemented for normal and internal device-control routing. |
| HCI command, event, and ACL paths | Implemented; portable portions are host-tested. |
| SCO | Advertised as unsupported; firmware rings are created best-effort. |
| BCM4387 physical constants | Fail closed until a complete variant entry is available. |

Physical bring-up requires an OTP-matched firmware, PTB, and calibration
package. No Apple firmware or per-machine calibration is stored here.

## Safety and shared-device rules

Bluetooth is function 1 of the same PCIe device as Wi-Fi. The driver never
issues a secondary-bus, chip-wide, or shared-link reset. Function reset is
scoped to fn1 and configuration space is restored before memory decoding is
used again.

Every MMIO access is range-planned against translated BAR resources before it
is issued. Unknown variants, line-based interrupts, unproven apertures, and
invalid manifest data are rejected. The physical path requires MSI because no
safe line-interrupt status/acknowledge register is known for this family.

## Layout

- `AppleBcmBluetooth.c`, `.h`, `.inx`: KMDF device, physical bring-up, child
  PDO, BTHX queues, and interrupt integration.
- `AppleBcmBluetoothCore.c`, `.h`: converged-IPC, HCI, ring, and access-planner
  logic.
- `AppleBcmBluetoothOtp.c`, `.h`: OTP parsing and firmware selection.
- `AppleBcmBluetoothManifest.c`, `.h`: package parsing and SHA-256 validation.
- `AppleBcmBluetoothTelemetry.c`, `.h`: versioned start and BTHX telemetry.
- `AppleBcmBluetoothDart.h`: shared AppleDart client integration.
- `tests/`: portable transport, BTHX, manifest, OTP, MMIO, and telemetry tests.

## Build and test

```sh
tools/driver build bcm-bluetooth
drivers/AppleBcmBluetooth/tests/run-host-tests.sh
```

Target-specific wireless packaging lives under `integration/hardware/` and is
validated by `tools/validate-apple-bcm-wireless-firmware.py`.
