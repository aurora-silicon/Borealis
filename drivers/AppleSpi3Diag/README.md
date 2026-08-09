# Apple SPI3 internal-input driver

ARM64 KMDF/VHF bring-up driver for the J316s SPI keyboard and trackpad. It
implements controller/GPIO interrupt delivery, Apple HID discovery, keyboard
validation, and a synthetic Windows Precision Touchpad collection.

## Status

- Keyboard input and trackpad click/motion were hardware-verified during the
  staged bring-up.
- The current design uses the nub-GPIO interrupt for peripheral readiness and
  a separate SPI-controller completion interrupt for steady-state transfers.
- Discovery during early D0 entry retains bounded polling until KMDF enables
  the interrupt objects; runtime transfers then switch to interrupt completion.
- Precision Touchpad reports, geometry query, feature reports, malformed-input
  isolation, resume teardown/recreation, and passive VHF work are implemented.

The driver services one complete HID report per one-shot ready interrupt,
acknowledges/rearms the level source, and keeps keyboard and trackpad failures
independent. Production builds remove driver diagnostic logging; development
builds retain bounded startup/error evidence without changing SPI traffic.

## Release requirement

Production and development packages must be built from the same controller,
transport, HID, and VHF code. Verify that the production image contains no
driver diagnostic strings and audit every SPI transfer call site before
release. Framework logging imports are not evidence of an active driver log
path.

## Build

From a Windows 11 WDK developer shell:

```powershell
powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
```

The helper builds the ARM64 package, runs available INF verification, and
collects the package and hashes under `artifacts`. Do not deploy an x64 build
to the J316s target.

Register behavior follows Asahi's Apple SPI and GPIO drivers; the Precision
Touchpad collection follows Microsoft's public contract. This directory is
GPL-2.0-only because of the Asahi-derived implementation boundary.
