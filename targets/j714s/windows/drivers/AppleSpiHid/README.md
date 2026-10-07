# Apple SPI HID Transport

This directory holds the clean-source Apple SPI-HID transport work for the
j316s internal keyboard and trackpad. It is intentionally separate from the
read-only `AppleSpi3Diag` hardware probe.

`AppleSpiProtocol.c` is portable so packet construction and validation can be
tested on the Linux bench before it is integrated into an ARM64 KMDF driver.
`AppleSpiController.c` similarly isolates the Asahi-derived polled FIFO state
machine behind MMIO/time callbacks so it can be exercised with a fake
controller. `AppleGpio.c` provides the Asahi-derived pin read/modify/write and
SPI-HID reset sequence behind the same kind of testable callbacks. Run the
current host tests with:

```text
tests/run-host-tests.sh
```

The runner uses strict warnings for every suite and repeats them with Clang
ASan/UBSan when Clang is available.

`AppleSpiTransport.c` composes the packet layer into the complete discovery
handshake: boot indication, CS timing, write status, device information,
interface information, and keyboard/trackpad report descriptors. Its test uses
a fake Apple device and verifies the six-request exchange end to end.

`AppleHidReport.c` walks short and long HID descriptor items to determine
whether each hardware descriptor declares Report IDs. This lets the VHF
adapter supply the separate `HID_XFER_PACKET.reportId` field without assuming
that every Apple report begins with an ID.

The j316s hardware now accepts reset, polled SPI, complete discovery, and both
hardware report descriptors. `AppleSpi3Diag` version 0.7 proved keyboard input
through two VHF children and a bounded passive one-shot polling timer. Version
0.8 adds passive deferred VHF feature/output operations and sends the exact
`02 01` trackpad multitouch-enable feature report used by public Asahi Linux
for SPI product `05ac:0343`. Version 0.9 treats a bounded input-read timeout
after non-input control traffic as an empty polling tick instead of disabling
input. `AppleTrackpadMouse.c` provides the first Windows pointer proof by
translating the Asahi-documented 46-byte prefix and 30-byte finger records into
a conventional relative mouse report. Version 0.10 proved simultaneous
built-in keyboard and one-finger trackpad motion in WinPE. Precision Touchpad
semantics and the nub GPIO interrupt remain separate follow-on stages.
Version 0.11 changes only the relative-pointer divisor from 8 to 3 after the
first hardware test found the conservative scale too slow. The follow-up
hardware test found divisor 3 too aggressive; retain it only as a calibration
checkpoint, not the final pointer curve.
Version 0.13 keeps the hardware-accepted high-resolution polling timer and
uses divisor 5 as the next isolated sensitivity calibration.

The implementation is GPL-2.0-only. Packet layout and CRC behavior are derived
from Asahi Linux's public `spi-hid-apple-core.c` and `lib/crc/crc16.c`.
