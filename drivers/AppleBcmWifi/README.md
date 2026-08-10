# Apple Broadcom Wi-Fi transport

ARM64 KMDF/WiFiCx driver for Apple PCIe Broadcom Wi-Fi functions
`14e4:4433` and `14e4:4434`. The portable core implements the Broadcom
`msgbuf` transport, backplane discovery, firmware-package validation, and the
WiFiCx/WDI control surface.

## Status

| Area | State |
| --- | --- |
| Synthetic QEMU transport | Implemented and retained as the test transport. |
| Physical resource and PCI configuration discovery | Hardware-verified on J414s/BCM4388. |
| EROM walk and `sys_mem` bring-up | Hardware-verified. |
| Firmware package validation and download | Hardware-verified through `FIRMWARE_DOWNLOADED`. |
| Backplane/TCM handoff after download | Blocked at the fail-closed backplane probe gate. |
| WiFiCx scan and open-network association | Implemented and host-tested; not hardware-verified. |
| WPA2/WPA3 association | Not implemented at the WDI key-management boundary. |

The physical service ships disabled while bring-up remains destructive. A
disabled devnode is not evidence about the driver's current physical path.

## Safety and ownership

An unsupported PCIe MMIO access can stop the entire guest. All BAR and
backplane accesses therefore pass through bounded planners in
`AppleBcmWifiHardware.c` and `AppleBcmWifiCore.c`; callers fail closed when the
translated resource, core state, or RAM geometry is not proven.

The driver consumes resources from Windows and the AppleDart client contract.
It does not embed target BAR addresses, firmware, calibration data, or another
machine's OTP identity. Firmware packages must match the live device and pass
the shared manifest/SHA-256 validation contract.

## Layout

- `AppleBcmWifi.c`, `.h`, `.inx`: KMDF/WiFiCx device and package integration.
- `AppleBcmWifiHardware.c`, `.h`: physical resource and MMIO path.
- `AppleBcmWifiCore.c`, `.h`: portable transport, EROM, ring, and IOVAR logic.
- `AppleBcmWifiSignedBoot.c`, `.h`: firmware image validation.
- `AppleBcmWifiScanCore.c`, `.h`: scan result handling.
- `AppleBcmWifiWdi.c`, `.h`: WiFiCx/WDI command surface.
- `AppleBcmWifiTelemetry.h`: versioned start telemetry (`ABWT`, currently v18).
- `tests/`: portable contract, parser, planner, ring, telemetry, and scan tests.

Decode start telemetry with:

```sh
tools/decode-apple-bcm-wifi-start-telemetry.py <telemetry.bin>
```

## Build and test

```sh
OUT_DIR=/path/to/scratch tools/driver build bcm-wifi
drivers/AppleBcmWifi/tests/run-host-tests.sh
```

No Apple firmware is stored in this repository. Target-specific packaging and
calibration requirements live under `integration/hardware/`.
