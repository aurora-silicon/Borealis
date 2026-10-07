# Apple SMC GPIO (GpioClx miniport)

ARM64 KMDF **GpioClx client miniport** for the SMC-attached GPIO block on
J414s, `ACPI\NTAS0052` (`\_SB.SMCG`, published by
`integration/hardware/m2-pro/project-mu/SMCG.asl`). This is the Windows
half of the trackpad reset-GPIO chain from
`drivers/AppleSmcGpio/README.md`:

```
AppleMtpHid (existing, unchanged)
    | GpioIo() connections 0 and 1 in NTAS0050 _CRS
    v
GpioClx (Microsoft class extension, msgpioclx.sys)
    | miniport callbacks (CLIENT_ConnectIoPins / WriteGpioPinsUsingMask / ...)
    v
AppleSmcGpio (this driver)
    | smc_write_u32("gP%02x", CMD_OUTPUT | level)
    v
AppleSmc transport (../AppleSmc: host-tested session core + KMDF binding)
    | RTKit endpoint 0x20 over the SMC ASC mailbox
    v
SMC coprocessor (already running; booted by iBoot)
```

Status: host-tested cores, cross-compiled, signed and packaged; **not
hardware-proven**. Every hardware-facing behavior below is labelled.

## Controller shape (designed; host-tested where marked)

- One bank of **64** output-only pins, no interrupts
  (`MAX_GPIO`, `gpio-macsmc.c:17`, `gc.ngpio = MAX_GPIO`, `:279` at
  linux-asahi `030248d39b401c94695c9f7df2fed630d35120cd`).
- `MemoryMappedController = 0`: the "registers" are a mailbox protocol, so
  GpioClx dispatches every operation at PASSIVE_LEVEL — exactly where the
  bounded, polled SMC transport must run. `FormatIoRequestsAsMasks = 1`.
- Pin `n` maps to SMC key `gP%02x` with lowercase hex
  (`macsmc_gpio_key()`, `gpio-macsmc.c:92-95`; base `_SMC_KEY("gP\0\0")`,
  `:254/:287`): pin 25 = `gP19`, pin 26 = `gP1a`. **Host-tested**
  (`AppleSmcGpioCore`, `tests/`).
- An output write is `smc_write_u32(key, CMD_OUTPUT | level)` with
  `CMD_OUTPUT = 1 << 24` (`macsmc_gpio_set()`, `gpio-macsmc.c:187-198`,
  `CMD_OUTPUT` at `:30`). **Host-tested.**
- **Allow-list**: only pins 25 (`afe-reset`) and 26 (`stm-reset`) are
  servable (`t602x-j414-j416.dtsi:125-126`). Everything else on this SMC
  drives unrelated power rails — pin 22 is a PCIe port `pwren`
  (`t602x-j414-j416.dtsi:101`) — so a request naming any other pin is
  refused before *any* pin in that request is driven. **Host-tested.**
- The algorithmic key map can be cross-checked against an independently
  sourced key (`ntasi_smcgpio_key_crosscheck`); a disagreement refuses the
  pin. The live-ADT `function-afe_reset`/`function-stm_reset` capture that
  feeds this check is still blocked on a hardware session (design doc
  Stage 0); the hook and its refusal semantics are **host-tested** now.

## Fail-closed scoping (designed, deliberate)

`CLIENT_StartController` attempts the SMC session boot but **succeeds even
if the transport fails**, leaving every pin operation refused with
`STATUS_DEVICE_NOT_READY` (with one bounded boot retry per
connect/write). Rationale: a dead SMCG controller would poison
`NTAS0050`'s resource binding and take the MTP *keyboard* down with the
multitouch; refused pin I/O instead lands in AppleMtpHid's existing
per-interface handling, which disables only the multitouch endpoint. This
is the invariant from `drivers/AppleSmcGpio/README.md` and it must
not be weakened.

The miniport never stops or sleeps the SMC (it is the system PMU), and it
never connects the mailbox interrupt: the transport is strictly polled
with bounded budgets (`../AppleSmc/AppleSmcHw.h`).

## Read-only diagnostics, and the battery's transport

`CLIENT_ControllerSpecificFunction` (reachable via
`IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION` on the controller device)
implements `GET_STATUS`, `READ_KEY` and `GET_KEY_INFO`
(`AppleSmcGpioIoctl.h`, surface version 2) so Stage 1's "prove reads
before any write" exit criterion can be met against the one published
ACPI device. There is no diagnostic write path, and none will be added.

The device interface `GUID_DEVINTERFACE_APPLE_SMC` is published in
`EvtDeviceAdd` so drivers on **other** devnodes can reach that surface.
`AppleSmcBattery.sys` (`\_SB.BAT0`, `ACPI\NTAS0053`) is the consumer: it
owns no SMC resources by design — this miniport claims the ASC and SRAM
windows exclusively, and a second claimant would be a Code 12 — so an
interface handle is the only way for it to read a battery key. KMDF
`QueryInterface` travels down a stack, not across, so it cannot be used
here.

Publishing the interface is **non-fatal**, exactly like `StartController`:
the MTP reset lines are this miniport's job and must keep working even if
nothing else does. Losing the interface costs the battery icon.
`GET_KEY_INFO` was added at version 2 because the battery decoder refuses
any payload whose width is not the one that key has always had, so the
caller must learn widths from the firmware rather than assume them; a
caller built against version 1 gets `STATUS_REVISION_MISMATCH` and
publishes no battery, which is the intended fail-closed outcome.

## Resource contract (must match SMCG.asl)

1. memory[0]: ASC CPU block + mailbox at +0x8000, length 0xC000
   (`t602x-die0.dtsi:330-335` `smc@2a2400000`; `:317-319`
   `mbox@2a2408000` = smc + 0x8000);
2. memory[1]: coprocessor SRAM, length 0x100000 (`t602x-die0.dtsi:332-334`
   "sram");
3. at most one interrupt (GSIV 865), which is tolerated but **never
   connected**;
4. Windows may omit private companions or provide exactly one standard
   `CmResourceTypeDevicePrivate` companion for each translated QWordMemory
   descriptor. Each must repeat `CmResourceTypeMemory` and the exact 64-bit
   physical start of its window. Partial, mismatched, extra, or any other
   resources fail device start.

## Build and tests

```sh
sh drivers/AppleSmcGpio/tests/run-host-tests.sh   # policy core + sanitizers
drivers/AppleSmcGpio/build-macos.sh               # ARM64 cross-build
tools/driver package smc-gpio                     # build + sign + catalog
tools/driver verify smc-gpio                      # immutable package gate
ABG deployment install diskN
```

The macOS cross-build links `msgpioclxstub.lib`; GpioClx binds through the
KMDF class-extension mechanism (a `.kmdfclassbind$b` `WDF_CLASS_BIND_INFO`
naming the `L"GPIOClx"` class), **not** a PE import, and the build verifies
both class-bind markers in the image. `AppleSmcGpio.vcxproj` is the
WDK/MSBuild equivalent. Repo-level contract tests:
`tests/test_apple_smc_gpio_chain.py`.

## Hardware-session checklist (nothing below is provable offline)

1. `SMCG` starts; `AppleSmcGpio` logs `SMC session up, shmem <addr>` with
   `<addr>` inside `0x2A3E00000..0x2A3F00000`.
2. 100 stable `READ_KEY("#KEY")` iterations through the diagnostic
   function (design doc Stage 1 exit criterion) before any write.
3. Capture `/arm-io/dockchannel-mtp/mtp-transport/*/function-*` from the
   live ADT and wire the values into the cross-check.
4. End-to-end (design doc Stage 3): MTP INIT binds (`afe-reset`,0xA7) /
   (`stm-reset`,0xA8) to SMC pins 25/26, one pulse each through this miniport, ACK after
   deassert, interface READY.

## Reading the answer without a kernel debugger

`StartController` returns `STATUS_SUCCESS` whether or not `AppleSmcHwStart()`
worked — deliberately, so a dead transport scopes to refused pin operations
instead of a dead controller (see above). The consequence is that from Windows,
a miniport whose RTKit handshake failed and one whose handshake worked are the
same started devnode, and `state=Started` on `NTAS0052` has never proven
anything about the SMC.

This miniport therefore writes a fixed-width `REG_BINARY` record to its
**driver** software key (`PLUGPLAY_REGKEY_DRIVER`, never the device key —
device-key telemetry has been silently lost in this project before):

    HKLM\SYSTEM\CurrentControlSet\Control\Class
        \{4D36E97D-E325-11CE-BFC1-08002BE10318}\<NNNN>
        \AppleSmcGpioStartTelemetryV1           (REG_BINARY, 152 bytes)

    ABG diagnostics --driver AppleSmcGpio <export>

The layout is `AppleSmcGpioTelemetry.h` plus the machine-readable
`AppleSmcGpioTelemetry.layout.json` beside it; the header `_Static_assert`s the
size **and every field offset**, and `tests/test_ntasi_driver_telemetry.py`
proves the JSON and the header agree field for field.

Two fields exist nowhere else:

- `session_boot_status` — `AppleSmcHwStart()`'s real result, kept before
  `StartController` discards it.
- `shmem_address` — the `SMC_INITIALIZE` reply. Non-zero is the strongest
  available proof that the handshake completed: only the coprocessor can
  produce that value, and it must land inside the published SRAM window.

And, for checklist item 2 above: `key_reads_attempted` / `key_reads_succeeded`,
with `first_key_read` and `first_key_bytes` recording the 4CC and first four
payload bytes of the **first** key ever read successfully. No SMC key has ever
been read from Windows on this machine; a non-zero `key_reads_succeeded` is what
changes that. `success_marker` is written once, when the session first boots
with a validated shared-memory window — **its absence is the evidence**.

## Provenance

- Pin/key map, command encoding, pin namespace:
  `drivers/gpio/gpio-macsmc.c` (GPL-2.0 OR MIT) at linux-asahi
  `030248d39b401c94695c9f7df2fed630d35120cd`; reimplemented here under
  MIT via the documented constants, cited per line above.
- Transport: `../AppleSmc` (m1n1-derived, MIT) — see its README.
- GpioClx client shape: Microsoft `gpioclx.h` (WDK 10.0.26100).
All new code in this directory is MIT.
