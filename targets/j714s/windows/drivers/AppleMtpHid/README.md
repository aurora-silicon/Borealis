# Apple MTP/DockChannel HID

This directory contains a host-tested Apple MTP protocol core and an ARM64
KMDF/VHF driver for the J414s built-in keyboard and multitouch transport.
Unlike the M1 Pro `AppleSpi3Diag` path, J414s uses the MTP coprocessor and
DockChannel; it does not have the SPI trackpad topology expected by that
driver.

## Current hardware-readiness boundary

The J414s transport/bootstrap path is hardware-proven through STM-first
enable, firmware upload, rooted active-low GPIO reset, keyboard creation, and
actuator enable. The keyboard works and the built-in trackpad produces its
physical click haptics. The device's multitouch endpoint does not expose a
Windows Precision Touchpad descriptor, however, so forwarding its Apple
vendor frames unchanged cannot produce cursor or gesture input on Windows.

`AppleMtpHid` now replaces only that endpoint's Windows-visible descriptor
with a synthetic Precision Touchpad descriptor and translates the J414s
38-byte header plus 30-byte finger records into five-contact PTP reports.
After the multitouch firmware/reset sequence reaches READY, the driver first
issues Asahi's feature GET for report `0xD9` and uses the returned physical
dimensions and raw coordinate bounds in the descriptor and translator. A
bounded one-second timeout or malformed response falls back to Asahi's J314
geometry instead of preventing the VHF child from starting.
This translation is host-tested and cross-compiles for ARM64; its Windows
cursor/gesture behavior still needs the next clean hardware run. Keyboard and
actuator endpoints retain their device-provided descriptors and remain
independent if multitouch setup or translation fails.

No Apple firmware is committed or packaged. An operator-provided
`tpmtfw-j414s.bin` may be placed at
`\SystemRoot\System32\drivers\tpmtfw-j414s.bin`. The driver accepts only the
upstream `HIDF` version-1 container, caps the header at 4096 bytes and payload
at 1 MiB, copies only the declared payload into the staging resource, and
patches the declared per-interface byte exactly as the pinned Linux driver
does. Missing or malformed firmware disables only `multi-touch`.

## Windows-visible contract

`AppleMtpHid.inx` binds `ACPI\NTAS0050`. The device `_CRS` must publish the
three base memory resources in this order, plus one level-high interrupt:

1. DockChannel parent IRQ block (`0x2a9b14000`, `0x1000` bytes).
2. MTP remote DockChannel config block (`0x2a9b30000`, `0x1000` bytes).
3. MTP remote DockChannel data block (`0x2a9b34000`, `0x1000` bytes).
4. Physical AIC line / GSIV 677.

Multitouch bootstrap additionally consumes these optional resources:

- a fourth memory resource used only for firmware staging. Its translated
  address is the CPU mapping; its raw/bus address is sent to MTP in command
  `0x95`, so the platform must reserve and map that range in DART stream 1;
- GPIO I/O connection 0 for `apple,afe-reset-gpios` (INIT name `afe-reset`,
  live J414s INIT tuple `(unknown=1, ID=0xA7)`; physical SMC pin 25); and
- GPIO I/O connection 1 for `apple,stm-reset-gpios` (INIT name `stm-reset`,
  live J414s INIT tuple `(unknown=1, ID=0xA8)`; physical SMC pin 26).

The GPIO association is fail-closed. The live INIT name and ID must match the
pinned J414s binding exactly, only one request is accepted per interface, and
the corresponding Resource Hub connection must exist. The driver never
derives a pin from the interface name and never writes an MMIO GPIO address.
GPIO command `3` performs the same logical 10 ms assert/deassert pulse as
Linux, then returns a success ACK. Every other command, ID, name, duplicate,
or missing connection gets a failure ACK.

Those addresses and sizes are the live J414s ADT capture; the driver never
hardcodes them.

The COMM command lane is serialized one transaction at a time. STM is enabled
first and must report READY before keyboard, multitouch, or actuator bootstrap
begins, matching the upstream driver's global device-identity barrier.
It maps only the translated ACPI resources. GSIV 677 is already in the
architectural GIC SPI range, so it needs no CSRT alias. DockChannel FIFO
index 1 is used, whose parent TX/RX status bits are 2 and 3.

## Preboot ownership contract

The driver deliberately starts at the DockChannel protocol boundary. Before
Windows probes `NTAS0050`, firmware or m1n1 must:

- initialize MTP DAPF and the MTP DART stream used by ASC shared memory;
- boot the MTP ASC/helper and leave it running across ExitBootServices;
- leave the remote DockChannel FIFO and IRQ block accessible to the guest;
- stop consuming DockChannel packets before Windows takes ownership;
- preserve any INIT messages until the Windows RX threshold is armed; and
- retain the DART mapping for any firmware-staging resource published to the
  driver.

## Driver settings

The package creates DWORD values under
`HKLM\SYSTEM\CurrentControlSet\Services\AppleMtpHid\Parameters`:

- `TapToClickFallback` (default `1`) synthesizes a bounded left-button click
  after a single stationary finger is released. Set it to `0` when delegating
  tap recognition entirely to Windows.
- `TapMaxTimeMs` (default `220`, accepted range `50..1000`) and
  `TapMaxDistanceRaw` (default `250`, accepted range `1..4096`) control that
  fallback.
- `ButtonDisabled` (default `0`) suppresses both force-click and synthesized
  button reports without disabling motion or gestures.
- `OperationTimeoutMs` (default `10000`, accepted range `250..60000`) bounds
  bootstrap and device-backed VHF GET/SET/WRITE commands. A missing ACK fails
  the affected bootstrap endpoint or completes the individual HID operation
  with `STATUS_IO_TIMEOUT`; late ACKs cannot complete a replacement request.

Restart the device or reboot after changing these values. The synthesized
button-down report is immediately followed by a button-up report, so an input
stream that stops after a tap cannot leave Button 1 held.

The driver owns per-interface firmware command `0x95`, reset commands, and
runtime GPIO ACKs after handoff. It does not boot ASC, create DART mappings, or
implement an Apple SMC GPIO controller. A Windows GPIO provider plus ACPI GPIO
connection resources are therefore still required for physical pulses.

## Driver behavior

- The ISR reads and W1C-acknowledges only FIFO-index-1 RX status, then queues
  a DPC.
- A DPC drains at most one `0x800`-byte FIFO window. Every MMIO loop is bounded.
- `AppleMtpStream` reassembles at most an 8192-byte framed packet, validates
  its header and additive checksum, and fails closed on malformed/oversized
  input.
- INIT descriptors are copied into fixed 4096-byte endpoint stores. Only
  `keyboard`, `multi-touch`, and `actuator` become VHF children; `stm` is an
  internal bootstrap barrier, and every recognized INIT interface remains
  tracked for its data-driven GPIO requests.
- VHF devices are created at PASSIVE_LEVEL. Keyboard and actuator use the
  exact device-provided HID descriptors. Multitouch uses the driver's
  synthetic Windows Precision Touchpad and Configuration top-level
  collections.
- Keyboard and actuator input reports are forwarded unchanged. Multitouch
  report `0x75` (or the equivalent unnumbered payload) is validated and
  translated into a 50-byte, five-contact PTP report with stable 32-bit
  contact IDs, scaled/inverted coordinates, 100-us scan time, contact-up
  frames, selective surface/button reporting, and the firmware click bit.
- Before creating the multitouch VHF child, feature report `0xD9` obtains the
  sensor width, height, and signed X/Y bounds exactly as Asahi's MTP path does.
  The response is sequence/interface/report matched; a rejected, malformed,
  or missing response uses the pinned J314 fallback after one second.
- Multitouch PTP capability, PTPHQA certification, input-mode, and selective
  reporting features are completed locally. Other endpoint GET_FEATURE,
  SET_FEATURE, and WRITE_REPORT callbacks use the portable MTP packet
  builders. One async device operation per endpoint may be outstanding.
- TX never polls: if the whole bounded command does not fit the current FIFO
  free space, the operation completes with `STATUS_DEVICE_BUSY`.
- INIT GPIO requirements are recorded per interface and bound to exact J414s
  GPIO connection resources at PASSIVE_LEVEL.
- Keyboard bootstrap is `enable -> VHF`; it has no firmware dependency.
- Multitouch bootstrap is `enable -> firmware 0x95 -> reset 0 -> reset 2 ->
  READY -> VHF`. Each command ACK is matched by sequence and report ID.
- Actuator (Taptic Engine) bootstrap is `enable -> VHF`, like the keyboard:
  no firmware payload and no reset GPIO. Enabling the interface is what makes
  the MTP coprocessor configure and arm the haptic actuator; the synthetic
  force-click feedback itself is generated by MTP firmware, not by the host.
  The VHF child exposes the device-provided actuator HID descriptor so a
  future haptics service can issue SET_REPORT/WRITE_REPORT commands. See
  `drivers/AppleMtpHid/README.md`. Device-initiated click haptics are
  hardware-proven; host-initiated haptic reports still need the next clean
  hardware run and a captured built-in actuator contract.
- GPIO events are copied out of the RX buffer, pulsed at PASSIVE_LEVEL, and
  ACKed only after the deassert completes. A failed deassert is retried once
  and still fails the endpoint.
- Firmware and GPIO failure state is per endpoint; it does not poison the
  other VHF child.

The sensor-dimensions query has a bounded one-second timeout. A periodic,
lock-protected watchdog separately bounds bootstrap and VHF-originated
commands. D0 exit synchronously stops both timers, removes all pending
ownership under the transport lock, and completes outstanding VHF operations
with `STATUS_DEVICE_NOT_READY`.

## Build and tests

Portable parser, framing, HID extraction, and stream reassembly:

```sh
sh drivers/AppleMtpHid/tests/run-host-tests.sh
```

Cross-build the ARM64 KMDF/VHF package with the repository's macOS WDK
dependencies:

```sh
drivers/AppleMtpHid/build-macos.sh
```

The Visual Studio/WDK equivalent is `AppleMtpHid.vcxproj`. Both builds link
`vhfkm.lib`; the INF installs `vhf` as the lower filter and KMDF 1.33.

## Protocol provenance

- m1n1 `proxyclient/m1n1/fw/mtp.py` and
  `proxyclient/m1n1/hw/dockchannel.py` (MIT).
- Asahi Linux `drivers/soc/apple/dockchannel.c` and
  `drivers/hid/dockchannel-hid/dockchannel-hid.c`, plus the MTP parser and
  sensor-geometry handling in `drivers/hid/hid-magicmouse.c`, at pinned commit
  `e8efe09d4f378992c890d181d65e2ed8d8cb1194`
  (GPL-2.0-only OR MIT).
- `vitoplantamura/MagicTrackpad2ForWindows` commit
  `68b31c466f4e2ec8905cf7be44580b01705650f3` supplies the known-working
  Windows PTP report/feature behavior used as the compatibility reference.
  Its external Magic Trackpad Type-5 parser is not used for J414s; J414s keeps
  the Asahi MTP frame layout. The shared precision translation module and any
  binary linking it are GPL-2.0-only.
- Microsoft Windows Precision Touchpad collection, configuration, protocol,
  and sample-descriptor documentation defines the synthetic HID contract and
  the published default 256-byte PTPHQA blob.
- Pinned J414s device-tree data: `t6020-j414s.dts` assigns
  `apple/tpmtfw-j414s.bin` only to `multi-touch`;
  `t602x-j414-j416.dtsi` maps `afe-reset` to SMC GPIO 25 and `stm-reset` to
  SMC GPIO 26.

The two upstream references have deliberately separate roles. Asahi is the
authority for the built-in J414s transport, 38-byte MTP header, 30-byte finger
records, active-contact test, coordinate orientation, click bit, firmware
sequence, and `0xD9` geometry payload. `MagicTrackpad2ForWindows` is the
compatibility reference for the Windows-visible five-contact PTP ABI and its
mandatory feature reports. Its Type-5 USB/Bluetooth parser, battery plumbing,
control-panel heuristics, and external-device `0xF2` click/release payloads do
not describe the built-in MTP device and are not copied into this path.

Asahi also publishes touch/tool major/minor, orientation, and pressure to the
Linux input stack. Those fields are optional in Windows PTP and the linked
Windows driver does not include them in its PTP contact ABI. More importantly,
neither reference establishes a safe J414s conversion to Windows contact
geometry or a built-in palm classifier. The driver therefore keeps the
mandatory PTP contact contract for the first hardware validation instead of
inventing units or clearing Confidence on legitimate fingers. Host-initiated
haptics remain gated on the built-in actuator descriptor and wire payload.
