# Apple GPIO / Pin-Controller Driver

ARM64 KMDF placeholder for Apple Silicon's SoC GPIO/pin-controller block,
enumerated as `ACPI\NTAS0066`. The portable register model is host-tested,
but the binding stays inert until ACPI supplies a verified pin count and
interrupt-group contract.

## Provenance -- clean-room reimplementation

**Clean-room reimplementation from documented Apple GPIO/efuse register
behavior; the GPL Linux driver was read as behavioral reference only, no
code copied.**

`AppleGpioCore.c/.h` was written from scratch for this repository. There is
no MIT-licensed m1n1 source to port: `repos/m1n1/src` has no general
GPIO/pinctrl driver (checked 2026-07-24; `dcp.c`'s SMC-GPIO power-enable
helper is a narrow, different mechanism that never touches this register).
The register model was derived by reading the GPL-2.0-only Asahi Linux
driver `drivers/pinctrl/pinctrl-apple-gpio.c` *only* to understand what the
hardware does -- no source text, identifiers, comments, or structure from
that file were copied. The bit positions themselves are a fact about the
physical chip, not the GPL driver's copyrightable expression of them; every
constant, function name, and comment in `AppleGpioCore.c/.h` is original.

As independent corroboration (not a source), this repo's own
GPL-2.0-only `AppleSpiHid/AppleGpio.c` used the same DATA/MODE/PERIPH/
INPUT_ENABLE/GROUP field positions to drive real j316s hardware in
`AppleSpi3Diag` (pin 194 output-enable, nub pin 6 level-low interrupt) --
see `drivers/AppleSpi3Diag/README.md`. That is hardware-level behavioral
confirmation, not a license for this driver: `AppleSpiHid/AppleGpio.c`
remains GPL-2.0-only, untouched, and unused by this driver.

### Register model summary

Each pin owns one 32-bit register at byte offset `4*pin` from the block's
MMIO base -- a single combined configuration+status register (no separate
direction/data/pull registers), so every change is a read-modify-write.

| Field | Bits | Meaning |
|---|---|---|
| `DATA` | `[0]` | Output drive level / live input sample |
| `MODE` | `[3:1]` | 1=output, 2..6=input with a trigger armed, 7=input/IRQ off |
| `PERIPH` | `[6:5]` | Alternate peripheral function select (0=GPIO) |
| `PULL` | `[8:7]` | Pull resistor: off/down/strong-up/up |
| `INPUT_EN` | `[9]` | Input buffer enable |
| `DRIVE_LO`/`DRIVE_HI` | `[11:10]`/`[23:22]` | Split 4-bit drive strength |
| `SCHMITT` | `[15]` | Schmitt-trigger hysteresis enable |
| `GROUP` | `[18:16]` | Interrupt-group routing (3-bit field, 0..7) |
| `LOCK` | `[21]` | Pin configuration lock (read-only status) |

A second MMIO region holds write-1-to-clear interrupt pending/ack status
words: one 32-bit word per 32 pins per group, at
`0x800 + 0x40*group + 4*(pin/32)`.

**Field-position note:** `DATA`, `MODE`, `PERIPH`, `INPUT_EN`, and `GROUP`
are fields a real driver actively read-modify-writes (corroborated by the
hardware-accepted bring-up cited above). `PULL`, `DRIVE_LO/HI`, `SCHMITT`,
and `LOCK` are modeled at the field-position level only -- the reference
material gives no evidence any software ever writes those bits on real
Apple Silicon (left however firmware/bootloader programmed them). Treat
`apple_gpio_build_set_pull()` as "correct field placement, unverified
effective behavior," and see the full discussion in `AppleGpioCore.h`.

The new glue code (`AppleGpio.c/.h`, `.inx`, `.vcxproj`, `Build-Arm64.ps1`)
is original and MIT licensed.

## Retires `AppleSpiHid/AppleGpio.c`

This driver supersedes the GPL-quarantined `drivers/AppleSpiHid/AppleGpio.c`
helper that `AppleSpi3Diag` currently links against directly. `AppleSpiHid`
is **not** modified by this change -- it keeps using its own GPL-2.0-only
`AppleGpio.c` until a follow-up change repoints it (or `AppleSpi3Diag`) at
this driver's clean-room implementation. This directory exists so future
Apple Silicon Windows drivers needing GPIO/pinctrl access have an MIT
alternative to build on instead of the quarantined GPL helper.

## What's tested vs. what's stubbed

- **Tested (portable, no MMIO/WDK):** `AppleGpioCore.c/.h` -- register
  field offsets/masks/shifts (pinned with `_Static_assert`), decode, every
  read-modify-write pin-operation builder (configure output/input, set
  value/peripheral/pull, configure/mask/re-arm interrupt), interrupt
  status-word addressing, and pin/group/peripheral/pull bounds validation.
  Run with:

  ```sh
  sh tests/run-host-tests.sh
  ```

- **Hardware-gated:** `AppleGpio.c` binds the devnode but does not map MMIO or
  expose pin operations. The portable model can be wired in once firmware
  provides the instance pin count and interrupt routing.

## Building

The `.vcxproj` builds the ARM64 KMDF driver with the Windows 11 WDK. The
portable acceptance test runs on macOS, Linux, or Windows:

```sh
sh tests/run-host-tests.sh
```

On a Windows WDK host, build with:

```text
powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
```

## License

MIT throughout: the clean-room core and the new KMDF glue. See
`LICENSES.md` for the repository-wide provenance policy.
