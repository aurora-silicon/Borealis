# Apple SMC driver and transport library

## J873 preparation (2026-09-27)

Build002 also preserves the READ_KEY input key and size before zeroing the
METHOD_BUFFERED output. WDF supplies the same system buffer for both, so the
earlier handler erased its own request. Attempt021 now proves the J873
five-sample Windows PE temperature/fan gate. Mu011 publishes
the exact resource tuple below. PE SMC isolation media004 seeds the standalone
service and reader006, with NVMe disabled; no SMC GPIO driver is bound concurrently.

The J873 branch adds the standalone `ACPI\NTAS2032` profile with three exact
resources: ASC `0x30c600000/0x74000`, SRAM `0x30de00000/0x120000`, and
mailbox page `0x30c710000/0x4000`, postoffice offset `0x80`. The layout comes
from the J873 Linux hardware port. The Windows binding uses ASCWrap-v8 paired
mailbox accesses and retains the existing SRAM bounds and read-only IOCTLs.
Empty receive polls pause for 1 us on v8. Detaching does not stop the SMC.

ARM64 build `j873/windows/build-smc-j873-004` passes the existing `/W4 /WX`
cross-build. Windows attempt017 proves the firmware boot handshake: result0,
booted1/crashed0, endpoint bitmap0x117, IOP/AP power0x20 and shared memory
0x30de70000. It then lost CDC before any sensor read was captured. The reset
cause is unproven. Attempt021 then completed 170 successful reads on all twelve
cores: 31 temperature keys measured 33.09375–36.125 C; fan actual 999–1001 RPM,
reported minimum 1000 RPM and maximum 4900 RPM. The framebuffer shows reader
exit 0 and SMC Started. The guest exited cleanly; frozen receipt is
`j873/windows/evidence/winpe-021-smc-qualification.json`. This test disabled
NVMe. Integrated NVMe operation, Windows throttling, fan control and
sustained load remain unqualified. Existing legacy profiles
retain the combined ASC/mailbox window; do not publish both SMC and SMC GPIO
devices for the same hardware.

Set `NTASI_SMC_HV_PROGRESS=1` only for a diagnostic build under the J873
Windows HV. The default is off. The exact three-window profile emits tag
0x534d through the existing driver-progress call: boot state (kind1), raw
temperature/fan reads (kind2) and their key metadata (kind3). No identity keys
or write operations are exposed. Decode with `windows/decode-smc-progress.py`.

Build005 adds bounded startup mailbox diagnostics under the same opt-in flag.
The exact J873 profile buffers up to 128 paired FIFO reads/writes during boot,
then emits direction, offset, processor index and the original 128-bit data
after the handshake returns (kinds4/5). Kind6 records count and overflow.
It never rereads a FIFO or logs key transactions after boot. Normal builds
compile out the buffer and CPU-index import. Both diagnostic and default
ARM64 `/W4 /WX` builds pass. This is instrumentation for the combined SMC/NVMe
startup failure in attempt022, not a protocol fix or new runtime qualification.

Attempt023 captured 51 first-boot mailbox messages without overflow: SMC
INITIALIZE was sent before AP power ON was acknowledged, with no SMC reply.
The entire first exchange used one Windows processor index. Build006 waits
for AP ON within the existing bounded service loop before starting the SMC
endpoint on v8, matching Linux apple_rtkit_boot_common. Legacy ASC ordering
is preserved. Attempt025 validates this ordering on hardware with NVMe
enabled: AP ON acknowledgement precedes endpoint start and INITIALIZE, then
the shared-memory reply arrives. All 170 reads succeeded (31 temperature
keys and three fan keys, five samples), with reader exit0 and the SMC devnode
Started on twelve-core Windows PE. Frozen paused evidence is recorded in
`../../../windows/evidence/winpe-025-smc-qualification.json`. This qualifies
read-only telemetry; thermal throttling, fan writes and sustained load remain
untested. Repeated-boot stability is not established by this single pass.

ARM64 KMDF driver plus the shared, host-tested SMC-over-RTKit transport
for Apple silicon's System Management Controller. This directory serves
two consumers:

- **`AppleSmc.sys`** (`ACPI\NTAS0032`): a standalone diagnostic driver
  exposing a strictly **read-only** IOCTL surface (`AppleSmcIoctl.h`) so
  key reads can be proven stable on hardware before any write path is
  exercised (`drivers/AppleSmcGpio/README.md`, Stage 1).
- **`../AppleSmcGpio`** (`ACPI\NTAS0052`): the GpioClx miniport serving
  the J414s MTP reset lines builds the same transport modules by relative
  path, the way `AppleDcp` consumes `../AppleRtkit`.

The two ACPI devices describe the same mailbox hardware and are **mutually
exclusive**: exactly one may be published per firmware build. The current
Mu build publishes only `\_SB.SMCG` (`NTAS0052`).

Status: host-tested cores, cross-compiled, signed and packaged; **not
hardware-proven**. The former `NEEDS-HARDWARE` stubs are replaced by a
real client whose every protocol behavior is pinned to a working
reference; what still genuinely needs hardware is listed at the end.

## Layered modules

- **`AppleSmcCore.c/.h`** — message/key codec, ported from m1n1
  `src/smc.c` (MIT). Field masks, the seven message types, id sequencing,
  INITIALIZE/WRITE_KEY builders, result parsing, 4CC key codec, plus the
  read-side builders (READ_KEY / GET_KEY_BY_INDEX / GET_KEY_INFO) pinned
  against m1n1's own Python reference (`proxyclient/m1n1/fw/smc.py`) and
  cross-checked against Linux `drivers/mfd/macsmc.c` (linux-asahi
  `030248d39b401c94695c9f7df2fed630d35120cd`, `:146-148`, `:202`, `:214`).
  **Host-tested** (`tests/AppleSmcCoreTests.c`).

- **`AppleSmcSessionCore.c/.h`** — the SMC-flavoured RTKit session:
  m1n1's boot shape (IOP INIT, HELLO [11,12], multi-message EPMAP with
  acknowledgements, system-endpoint starts, IOP/AP power-on), the **SRAM
  buffer policy** (every coprocessor buffer must be IOP-provided and lie
  inside the SRAM aperture — m1n1 `rtkit.c:371-379`, Linux
  `macsmc.c:307-332`; a zero or out-of-window address fails closed, and
  no reply is sent for accepted grants), endpoint 0x20 start,
  SMC_INITIALIZE with shared-memory capture *validated against the SRAM
  window* (`macsmc.c:346-348`, assumed usable size 0x1000 = `macsmc.c:27`),
  and the bounded command engine (`smc_cmd`, `smc.c:93-113`, with Linux's
  result-id match and timeout, `macsmc.c:86-95`). Composes
  `../AppleRtkit/AppleAscCore` + `AppleRtkitCore` read-only; neither
  shared library is modified. **Host-tested**
  (`tests/AppleSmcSessionCoreTests.c`: full boot against a scripted
  mailbox + SRAM model, exact outgoing-message literals, and the
  fail-closed paths: out-of-window shmem, zero-address grants, missing
  endpoint 0x20, version mismatch, crash-on-crashlog-regrant, command
  timeout, stray completion ids).

- **`AppleSmcHw.c/.h`** — the KMDF binding shared by both drivers:
  `_CRS` parsing (window 0 = ASC block with the mailbox at +0x8000,
  `t602x-die0.dtsi:317/:330`; window 1 = SRAM, `:332-334`; either no
  translated private companions or one exact type/address companion per
  memory window; at most one interrupt, tolerated but never connected — the transport is strictly
  polled with bounded budgets in the same order as Linux's 500 ms SMC
  timeout), `READ/WRITE_REGISTER_*` MMIO ops in `AppleNvme.c`'s proven
  shape, defensively re-bounded SRAM byte access, and session-result to
  NTSTATUS mapping. Never stops or sleeps the coprocessor: **the SMC is
  the system PMU** and must keep running after the driver detaches.
  Compiles under the ARM64 KMDF toolchain; not unit-tested on the host
  (it is MMIO glue over the host-tested session core).

- **`AppleSmc.c/.h` + `AppleSmcIoctl.h`** — the NTAS0032 KMDF driver:
  PrepareHardware = fail-closed resource contract; D0Entry boots the
  session (and fails D0 visibly if the SMC does not answer — this driver
  *is* the diagnostic surface); a power-managed sequential queue serves
  `GET_STATUS` / `READ_KEY` / `GET_KEY_INFO` / `GET_KEY_BY_INDEX` on
  `GUID_DEVINTERFACE_APPLE_SMC`. **There is no write IOCTL.**

## Run the host tests

```sh
sh tests/run-host-tests.sh
```

Builds and runs both suites (codec + session) with
`-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`, repeating under
Clang ASan/UBSan. This is the acceptance gate for this directory.

## Build and packaging

```sh
drivers/AppleSmc/build-macos.sh        # ARM64 cross-build (this driver)
tools/driver package smc-gpio          # builds/signs BOTH drivers' packages
```

`AppleSmc.vcxproj` / `Build-Arm64.ps1` are the WDK/MSBuild equivalents.

## What still needs hardware (nothing here is provable offline)

- Whether the RTKit management handshake proceeds exactly as pinned when
  Windows attaches to the SMC in whatever state m1n1 + Mu leave it
  (m1n1's own comment: the INIT wakeup "can be sent unconditionally").
- The shared-memory address the real SMC returns, and its containment in
  the published SRAM window.
- Stability of reads: 100 iterations of `#KEY`/battery keys (Stage 1 exit
  criterion) before any write is attempted.
- The live-ADT `function-*` key values for the reset pins (Stage 0
  capture) feeding `../AppleSmcGpio`'s cross-check.

## Provenance and license

`AppleSmcCore` and the session protocol are ported from the MIT-licensed
m1n1 (`src/smc.c`, `src/rtkit.c`, `proxyclient/m1n1/fw/smc.py`), with
Linux `drivers/mfd/macsmc.c` (linux-asahi
`030248d39b401c94695c9f7df2fed630d35120cd`) as the cross-check for the
read-side shapes and the SRAM policy. All code in this directory is MIT.
