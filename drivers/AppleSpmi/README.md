# Apple SPMI Driver

ARM64 KMDF driver for the Apple SPMI (System Power Management Interface) bus
controller, enumerated as `ACPI\NTAS0033`. SPMI is the bus the PMU and the
TPS6598x USB-PD/Type-C controller sit on, so it gates both power sequencing
and USB-C bring-up (driver #8 in the WindowsASi porting map).

This directory follows the shape established by `AppleSpiHid`/`AppleSpi3Diag`:
a portable, host-tested "core" module holding the Asahi/m1n1-derived protocol
logic, plus a thin KMDF skeleton that is expected to wire that core up to real
hardware later.

## What's portable and tested — `AppleSpmiCore.c` / `.h`

Ported essentially verbatim (same function names, same logic, same constants)
from the WindowsASi seam `apple-spmi-core`, which is itself ported from the
MIT-licensed m1n1 driver (`repos/m1n1/src/spmi.c`, `spmi.h`). Pure C11, no
MMIO/UEFI/WDK dependencies.

m1n1's `spmi.c` drives the peripheral through three MMIO registers per
instance (status, 32-bit command/TX-FIFO word, 32-bit reply/RX-FIFO word).
Every transfer is `raw_command()`: write one command word, optionally stream
payload bytes, then read and validate one reply word. This seam models:

- the command-word and reply-word field layouts (`cmd_extra_mask`,
  `cmd_active_mask`, `cmd_addr_mask`, `cmd_opcode_mask`, and the four
  `reply_*_mask` fields), which are identical across both SPMI generations
  m1n1 supports, pinned with `_Static_assert`s against their literal hex
  values;
- all twelve wire opcode constants (`SPMI_OPC_RESET`, `_SLEEP`, `_SHUTDOWN`,
  `_WAKEUP`, `_SLAVE_DESC`, `_EXT_WRITE`, `_EXT_READ`, `_EXT_WRITEL`,
  `_EXT_READL`, `_WRITE`, `_READ`, `_ZERO_WRITE`);
- the per-generation register map (`ntasi_spmi_regs_gen1` /
  `ntasi_spmi_regs_gen4`): register offsets and status-word empty/count masks,
  which *do* differ between generations — selecting between them is left to
  the caller (the ADT `gen` property in m1n1; the runtime driver here), not
  hard-coded;
- command-word encoders for every shape `spmi.c` itself builds (reset/sleep/
  shutdown/wakeup, `reg0_write`, `ext_read`/`ext_write`, `ext_read_long`/
  `ext_write_long`), each rejecting an out-of-range SID/value/length rather
  than silently truncating it (e.g. a SID of 100 fits the 7-bit `cmd_addr_mask`
  field but is still rejected, because `raw_command()` itself only accepts
  SIDs 0..15);
- reply-word decode, the SID+opcode match check, and the frame-parity /
  zero-length-ack check `raw_command()` performs after every transfer;
- status-word `rx_empty`/`tx_empty`/`rx_count`/`tx_count` decode, generic over
  the per-generation register map.

**Not modeled** (left to the runtime, because `spmi.c` either doesn't do it in
a way this seam can generalize, or it's genuinely hardware/transport work):
the actual MMIO reads/writes; the ADT `reg`/`gen`-property lookup that picks
gen1 vs. gen4 in the first place; the TX-FIFO drain/leftover-RX-data handling
and `wait_rx_fifo()` timeout loop; payload byte streaming into/out of the
command/reply FIFO words; and field layouts for `SPMI_OPC_SLAVE_DESC`/
`_WRITE`/`_READ`, which `spmi.c` defines but never itself constructs a command
for (only m1n1's Python reference does) — so no `extra`-field packing
convention is guessed for them here.

Run the host tests:

```sh
tests/run-host-tests.sh
```

`tests/AppleSpmiCoreTests.c` pins the field masks/shifts against literal
expected hex values (both as runtime checks and `_Static_assert`s), all twelve
opcode constants, the per-generation register/offset/mask table, command-word
encode round-trips across every builder, SID/length-range rejection (including
a SID that fits the raw field width but is still protocol-invalid), the
`reg0_write` 7-bit value boundary, reply-word decode plus its validation
checks, and status-word decode showing the same raw bits mean different things
under gen1 vs. gen4 masks. The runner builds with `cc -std=c11 -Wall -Wextra
-Wpedantic -Wconversion -Werror` and repeats under Clang
`-fsanitize=address,undefined` when `clang` is available.

## What's a stub — `AppleSpmi.c` / `.h`

The KMDF skeleton (`DriverEntry`, `AppleSpmiEvtDeviceAdd`,
`AppleSpmiEvtPrepareHardware`, and `AppleSpmiEvtReleaseHardware`) creates the
WDF device and maps the first memory resource. It does not access the bus.

- **`AppleSpmiEvtPrepareHardware`** generically maps the first memory
  resource it sees. It does **not** know whether that resource is really the
  SPMI status/cmd/reply block, or resolve which of `ntasi_spmi_regs_gen1` /
  `_gen4` applies. Both require a real `ACPI\NTAS0033` device's `_CRS`/`_DSD`.
  Command transport stays absent until that contract exists.

This matches the repo's "not production ready" framing: nothing here invents
a hardware constant the seam itself left unresolved.

## Build status

- `tests/run-host-tests.sh` is the acceptance gate for this driver and
  **passes** on this macOS host (plain `cc`, no WDK).
- The KMDF source cross-builds as an ARM64 PE driver with the repository's
  clang-cl/WDK toolchain.
- `AppleSpmi.vcxproj` is a KMDF ARM64 Debug/Release project with Level 4
  warnings treated as errors. Build it from a Visual Studio Developer Command
  Prompt with the Windows 11 WDK:

  ```text
  powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
  ```

## Provenance and license

`AppleSpmiCore.c`/`.h` are ported from the WindowsASi seam `apple-spmi-core`,
itself ported from the MIT-licensed m1n1 driver `repos/m1n1/src/spmi.c`,
`spmi.h`. All new glue code in `AppleSpmi.c`/`.h`/`.inx`/`.vcxproj` is
original and MIT-licensed.
