# Apple PMGR Driver

This ARM64 KMDF driver is the scaffold for Apple's SoC device power manager
(PMGR), enumerated as `ACPI\NTAS0030`. It follows the shape established by
`AppleSpi3Diag`/`AppleSpiHid`: a portable, host-tested core module
(`ApplePmgrCore.c/.h`) plus a thin KMDF integration layer (`ApplePmgr.c/.h`).

## What is modeled (portable, host-tested)

`ApplePmgrCore.c/.h` is copied essentially verbatim from the WindowsASi seam
`apple-pmgr-core` (`~/Developer/WindowsASi/src/apple-pmgr-core/apple_pmgr.c`,
`apple_pmgr.h`), itself ported from the MIT-licensed m1n1 driver
(`repos/m1n1/src/pmgr.c`, `pmgr.h`). Each PMGR-managed device block has a
32-bit power-state (PS) register; this module models:

- the field layout: `PS_TARGET` [3:0], `PS_ACTUAL` [7:4], `WAS_PWRGATED` (8),
  `WAS_CLKGATED` (9), `DEV_DISABLE` (10), `PARENT_OFF` (11), `PS_AUTO` [27:24],
  `AUTO_ENABLE` (28), `RESET` (31);
- the PS mode values `ACTIVE = 0xf`, `CLKGATE = 0x4`, `PWRGATE = 0x0`;
- `apple_pmgr_set_mode_value(old, target)` — the exact value m1n1's
  `pmgr_set_mode()` writes: `(old & ~(AUTO_ENABLE|WAS_CLKGATED|WAS_PWRGATED|
  PS_TARGET)) | target`, preserving every other bit (including `RESET` and
  the current `PS_ACTUAL` reading);
- `apple_pmgr_mode_reached(reg, target)` — the poll condition
  (`PS_ACTUAL == target`) m1n1 waits on after the write;
- status-bit decoders for `WAS_CLKGATED`, `WAS_PWRGATED`, `DEV_DISABLE`,
  `PARENT_OFF`.

This is pure C11 with no MMIO/WDK dependencies, so it is directly host-tested;
see `tests/`.

## What is NOT modeled (hardware-gated stubs)

The KMDF glue (`ApplePmgr.c/.h`) is a skeleton, not a working driver:

- `ApplePmgrEvtPrepareHardware` maps the first `CmResourceTypeMemory`
  resource ACPI hands the device and stops there. We do not know, without a
  real j-series machine, how many PMGR-related memory ranges ACPI will
  describe or whether "first resource" is even the right one.
- `ApplePmgrSetDevicePowerState()` — the function that would actually drive a
  device block's PS register through the ported `apple_pmgr_set_mode_value`/
  `apple_pmgr_mode_reached` contract — is marked `// NEEDS-HARDWARE:` and
  unconditionally returns `STATUS_NOT_IMPLEMENTED`. On m1n1/Linux, the ADT
  supplies each device's PS-register offset and parent topology; we have no
  hardware-verified equivalent (ACPI `_DSD` or otherwise) for this platform
  yet, and guessing an offset risks power-gating or resetting the wrong SoC
  block. The seam's fail-closed posture is preserved rather than papered
  over with an invented offset.

Both stubs are intentional per the project's scaffolding rules: never guess a
hardware constant, keep fail-closed what the seam left fail-closed.

## Running the host tests

```sh
sh tests/run-host-tests.sh
```

This builds and runs `ApplePmgrCoreTests.c` against `ApplePmgrCore.c` with
strict warnings (`-Wall -Wextra -Wpedantic -Wconversion -Werror`), and repeats
under Clang ASan/UBSan when `clang` is available. **This is the acceptance
gate for this driver** — the `.vcxproj` requires a Windows 11 WDK and cannot
be built on this macOS host, so it is unverified-on-host by design; only the
host tests above are runnable and required to pass here.

## Provenance and license

`ApplePmgrCore.c/.h` is ported from the MIT-licensed m1n1 driver
`repos/m1n1/src/pmgr.c`/`pmgr.h` via the WindowsASi `apple-pmgr-core` seam.
The WDF project shape follows this repo's `AppleSpi3Diag` template and
Microsoft's public Windows Driver Samples. All code in this driver directory
is `SPDX-License-Identifier: MIT`.
