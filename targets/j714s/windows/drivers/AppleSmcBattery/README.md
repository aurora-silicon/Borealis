# Apple SMC battery reporting

Windows battery reporting for the J414s: SMC key payloads in, a battery on the
taskbar out. Design, key map and the ordered bring-up plan live in
`drivers/AppleSmcBattery/README.md`.

```
  Mu AcpiPlatformDxe  ──publishes──▶  \_SB.BAT0  (ACPI\NTAS0053, EMPTY _CRS)
                                          │
                                    AppleSmcBattery.sys   ← this directory
                                     (battc.sys miniport)
                                          │  IOCTL over GUID_DEVINTERFACE_APPLE_SMC
                                          ▼
                                    AppleSmcGpio.sys  (ACPI\NTAS0052, \_SB.SMCG)
                                          │  RTKit endpoint 0x20
                                          ▼
                                    SMC coprocessor
```

**Status: running on hardware. 0.3.0.0 published a battery on J414s and Windows
showed a charge level — the first SMC key ever read from Windows on this
machine. 0.2.0.0 hung the boot before that (root-caused and fixed in 0.3.0.0,
below), and 0.4.0.0 fixes the defect that followed: the report could stop being
refreshed while staying published.**

## Why a battery could stop updating (fixed in 0.4.0.0)

Every poll pass through 0.3.0.0 ended by committing a fresh report — *except*
the pass where the SMC link was not open, which committed nothing and left the
previous report in place. Nothing else in the driver ever aged it out. So a
transport that went away (`AppleSmcGpio` restarted, its devnode stopped, or its
IOCTL simply never returned) left the last charge level, the last AC state and
the last charging state published, correct-looking and frozen, for as long as
the machine ran. Unplugging the charger changed nothing on screen.

That is the same defect the publication gate exists to prevent — presenting a
number nobody has verified — arrived at by a delay instead of by an incomplete
decode. 0.4.0.0 closes it from both ends:

* a pass that cannot sample commits an **empty** report, so it fails the gate
  and the battery is withdrawn honestly (`AppleSmcBatteryPollMissed`);
* every class callback goes through `AppleSmcBatteryReportIsLive()`, which
  refuses a report that no pass has refreshed inside
  `NTASI_SMC_BATTERY_STALE_LIMIT_MS` (three idle poll intervals). That covers
  the case the first half cannot: a poll thread blocked inside the owning
  devnode's IOCTL never reaches a commit at all.

Both are one line each and both are silently reversible by a plausible
simplification, so `tests/run-host-tests.sh` guards them at source level — the
same treatment as the queue dispatch mode below, and for the same reason:
`AppleSmcBattery.c` cannot be host-compiled.

## Why the first hardware boot hung (fixed in 0.3.0.0)

At 0.2.0.0 the default I/O queue was `WdfIoQueueDispatchSequential`. That is
incompatible with `battc`: `BatteryClassIoctl()` completes the underlying WDM
IRP **itself** for every control code it handles, returning
`STATUS_NOT_SUPPORTED` (IRP untouched) only for the codes it does not. So on
the normal path the `WDFREQUEST` is never completed, forwarded or requeued
through a KMDF API — and those three are the only things that let a sequential
queue present its next request. The queue therefore stopped dispatching
permanently after the *first* battery IOCTL, and every battery client sends at
least `IOCTL_BATTERY_QUERY_TAG` and then `QUERY_INFORMATION`/`QUERY_STATUS`.

The blast radius was the whole machine, not the battery. Windows delivers
"existing device interface" callbacks for `IoRegisterPlugPlayNotification`
synchronously **while holding the PnP notification `ERESOURCE` exclusive**. An
inbox driver (`CAD.sys`) registered for `GUID_DEVICE_BATTERY`, issued a
synchronous request to this driver from that callback, never got a completion,
and so never released the lock — stopping all PnP enumeration. Observed on
J414s: boot never finished, all ten CPUs in `HalProcessorIdle`, no bugcheck,
`CAD` stuck at `DeviceNodeInitialized`, and Wi-Fi/Bluetooth/display never
enumerated because PnP had stopped before reaching them. The only functional
difference between that firmware and the last good one was
`NTASI_ENABLE_BATTERY_PUBLICATION` 0 → 1.

The fix is `WdfIoQueueDispatchParallel` plus `PowerManaged = WdfFalse` (battery
state has to be answerable outside D0, and a power-managed queue is drained on
every `D0Exit` — a drain that would wait on requests `battc` completed behind
KMDF's back). Parallel dispatch is safe here because **the IOCTL path never
touches the SMC**: see the serialisation note below. `tests/run-host-tests.sh`
now fails the build if either setting is reverted.

### Why parallel IOCTLs are safe: the SMC has one user

The SMC session (`context->Link`) is reachable from exactly one thread — the
polling thread. `AppleSmcBatteryLinkGetKeyInfo`/`ReadKey`/`QueryStatus`/`Open`
are called only from `AppleSmcBatteryPollOnce` and `AppleSmcBatteryPollThread`;
the two places that close it (`EvtD0Exit`, `EvtSelfManagedIoCleanup`) call
`AppleSmcBatteryStopPolling` first, which joins that thread. None of the six
`battc` class callbacks touch the link at all: they read only
`Report`/`Publishable`/`Tag`/`Notify`, every one of them under `context->Lock`,
and `AppleSmcBatteryCore.c`/`AppleSmcBatteryPlan.c` are pure functions over
caller-supplied storage with no file-scope mutable state
(`tests/AppleSmcBatteryConcurrencyTests.c` pins that differentially, under
ThreadSanitizer where it is available). So the old "sequential serialises SMC
access" comment was describing a hazard that does not exist.

One consequence is worth knowing before anyone adds a teardown path: because
`battc` completes those IRPs outside KMDF, the framework still counts them as
driver-owned forever. Nothing in this driver may wait on a queue drain or a
synchronous purge — it would wait forever. The current teardown
(`StopPolling` → `LinkClose` → `BatteryClassUnload`) does not, on purpose.

## Why a `battc` miniport and not an ACPI control-method battery

Argued in full in `drivers/AppleSmcBattery/README.md` §2 and restated in the firmware
generator's own block comment. Four independent reasons, any one sufficient:

1. **The SMC is not a register file.** One key read is an RTKit
   HELLO/EPMAP/power-state handshake, an endpoint-0x20 command with a 4-bit
   rotating id, a bounded mailbox poll with a result-id match, and a
   shared-memory window the coprocessor supplies at run time. AML has
   `OperationRegion`/`Field` for flat MMIO and nothing for the rest — and no
   `.asl` in this firmware contains a single `OperationRegion`.
2. **Mu's AmlLib cannot generate a method with a body**, only
   `MethodRetInteger`/`RetNameString`. `_BIF`/`_BIX`/`_BST` return Packages, so
   a control-method battery could only be a *static* `.asl`, which lands in
   every profile's firmware volume including the baseline that boots. "Default
   off" would stop meaning byte-identical firmware.
3. **The SMC mailbox has exactly one owner and it is taken.** `\_SB.SMCG` is
   published unconditionally and `AppleSmcGpio.sys` drives the same ASC block
   for the MTP trackpad reset lines.
4. **A control-method battery could never announce a change here.** CmBatt
   refreshes on `Notify(BAT0, 0x80)` from a GPE; this platform has no GPE block
   and no SCI.

Both routes end at the same place — `CmBatt.sys` is itself a battc miniport —
so this is one architecture with a different backend, not a different one.

## The firmware half is real, and it claims nothing

The miniport still needs a devnode, and this project's convention is an
ACPI-published vendor `_HID` rather than a root-enumerated INF. Mu publishes
`\_SB.BAT0` / `NTAS0053` behind `NTASI_ENABLE_BATTERY_PUBLICATION` (the
`battery` profile). What makes it safe is what it does *not* have:

- **No memory window.** SMCG claims `[0x2A2400000, +0xC000]` and
  `[0x2A3E00000, +0x100000]` as exclusive `ResourceConsumer` ranges. A second
  claimant would be `CM_PROB_NORMAL_CONFLICT` (Code 12) on one of the two
  devnodes — the same defect class as the NTAS2003-vs-KBL0 and MCA0/ISP0-vs-KBL0
  collisions. `AppleSmcBatteryEvtPrepareHardware` **fails device start** if the
  translated resource list is non-empty, so a future edit that gave BAT0 the SMC
  windows cannot silently take them from SMCG.
- **No interrupt, so no GSIV.** There is no battery interrupt on this platform;
  status changes are polled and announced with `BatteryClassStatusNotify`. The
  CSRT is byte-for-byte unchanged and
  `tools/verify-j414s-gsiv-allocation.py` has nothing new to arbitrate.

`_DSD` carries data only: the poll cadence, the energy scale, the RTKit
endpoint and `0x52` (naming NTAS0052 as the transport owner), so a driver built
against different constants is detectable rather than merely wrong. A host test
compares each one against the driver's `#define`.

## What is here

| File | What it is | Tested by |
| --- | --- | --- |
| `AppleSmcBatteryCore.{c,h}` | raw SMC payloads → `BATTERY_INFORMATION` / `BATTERY_STATUS` / `BatteryEstimatedTime`, with fail-closed publishability. Port of `macsmc-power.c`. | `tests/AppleSmcBatteryCoreTests.c` |
| `AppleSmcBatteryPlan.{c,h}` | *which* keys, at what width, how often, and when a reading is worth waking Windows for | `tests/AppleSmcBatteryPlanTests.c` |
| `AppleSmcBatteryLink.{c,h}` | the transport: opens `GUID_DEVINTERFACE_APPLE_SMC` and sends the read-only diagnostic functions | compile + `tests/test_apple_smc_battery_chain.py` |
| `AppleSmcBattery.{c,h}` | KMDF/battc binding: registration, the six class callbacks, the polling thread | compile + chain tests |
| `AppleSmcBattery.inx` | binds `ACPI\NTAS0053`, `Class = Battery`, demand start | chain tests |
| `tests/AppleSmcBatteryAbiCheck.c` + `verify-windows-abi.sh` | ARM64 kernel cross-build that `C_ASSERT`s every duplicated constant against the real `poclass.h`/`batclass.h` | itself |
| `tests/AppleSmcBatteryConcurrencyTests.c` | the reentrancy the parallel queue depends on: the decode surface holds no shared mutable state | itself, plus ThreadSanitizer |

## Fail-closed by construction

Three encodings are taken from Asahi and have **not** been observed on T6020
firmware. Each degrades visibly instead of guessing:

| Assumption | Behaviour until measured |
| --- | --- |
| `B0RM` is stored byte-swapped (`macsmc-power.c:563`, `smc.md:79`) | both readings are checked against `B0FC × 1.1`; the physically possible one wins, and a non-reference or undecidable result is flagged |
| `B0AP`/`B0AC` are positive while charging | cross-checked against each other and against the derived charge state; any contradiction yields `BATTERY_UNKNOWN_RATE`, never a wrong "time remaining" |
| 3800 mV/cell is the right energy scale (`macsmc-power.c:30`) | a cell count outside 1..8 refuses the scale entirely, and with no scale nothing is publishable |

While `ntasi_smc_battery_report_is_publishable()` is false, `QueryTag` returns
`STATUS_NO_SUCH_DEVICE` and **Windows is told there is no battery**. Reporting a
fabricated charge level is worse than reporting no battery, and "no battery" is
also the honest rendering of "the SMC transport has not come up yet".

For the same reason `BatterySerialNumber` and `BatteryManufactureDate` are not
reported at all: their sources (`BMSN`, `BMDT`) are `ch8*` keys nobody has read
on this machine, and `BMDT` additionally needs a year fixup that works around a
firmware bug nobody here has observed.

## Nothing here writes

`READ_KEY` and `GET_KEY_INFO` are the only SMC commands in the path. No
charge-control key (`CH0I`/`CH0C`/`CHTE`/`CH0B`/`CH0K`), no charge limit
(`CHWA`/`CHLS`), no `NTAP`, and not `BCF0` (whose *read* arms critical-shutdown
notifications). `SetInformation` always returns `STATUS_NOT_SUPPORTED` and
`BATTERY_SET_CHARGE_SUPPORTED` is deliberately absent from `Capabilities`. Host
tests assert those 4CCs never appear in any source file here.

## Build and test

```sh
sh tests/run-host-tests.sh                    # decode + plan + concurrency, plain, ASan/UBSan, TSan; also guards the queue dispatch mode
zsh verify-windows-abi.sh                     # ARM64 kernel ABI check against the real SDK
zsh build-macos.sh                            # ARM64 cross-build of AppleSmcBattery.sys
python3 -m unittest tests.test_apple_smc_battery_chain   # from the repo root
```

`build-macos.sh` fails unless the linked image imports `BATTC.SYS` — without
that this is not a battery miniport, it is a driver that happens to compile.

## The one thing that would prove this works

Everything above is checkable offline. The feature is proven by exactly one
hardware observable, and nothing weaker counts:

> **A `BAT0` devnode appears under the Battery class and
> `IOCTL_BATTERY_QUERY_STATUS` returns a non-zero `Capacity` with a
> `PowerState` that flips between `BATTERY_DISCHARGING` and
> `BATTERY_POWER_ON_LINE|BATTERY_CHARGING` when the charger is plugged in.**

Its necessary precondition — and the first thing to check if the devnode
appears with no battery — is that **one SMC key read succeeds from Windows**.
`AppleSmcGpioStartController()` deliberately swallows transport failures so the
MTP keyboard keeps working, so `state=Started` on NTAS0052 has never proven the
SMC session booted. `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION` /
`APPLE_SMCGPIO_DIAG_GET_STATUS` reporting `SessionUp=1` with a shared-memory
address inside the published SRAM window is that proof.

## Reading the answer without a kernel debugger

From the desktop, all four of these look identical — Windows shows no battery:

1. the package never installed,
2. the devnode never started,
3. the SMC transport never came up,
4. every key decoded and one required value was still missing.

And a fifth, which looks like the opposite of a problem: Windows shows a
battery, with a plausible charge, that never changes. Every field in a version
1 record is a *level*, and a level cannot tell a driver that is answering
correctly from one that stopped — both look like the last thing they said.

`AppleSmcBattery.sys` writes a fixed-width `REG_BINARY` record to its **driver**
software key (`PLUGPLAY_REGKEY_DRIVER`, never the device key — device-key
telemetry has been silently lost in this project before):

    HKLM\SYSTEM\CurrentControlSet\Control\Class
        \{72631E54-78A4-11D0-BCF7-00AA00B7B32A}\<NNNN>
        \AppleSmcBatteryStartTelemetryV1     (REG_BINARY, 280 bytes at v2)

    ABG diagnostics --driver AppleSmcBattery <export>

**`<NNNN>` is not one key.** Each install allocates a new instance subkey and
leaves the previous build's behind, with its last record frozen inside it —
reading the wrong one has already cost a diagnosis here. Decode *all* of them
and compare `driver_version` against the `DriverVersion` value in the same key;
the decoder reads version 1 records too and reports the version 2 tail as
absent rather than refusing them.

The layout is `AppleSmcBatteryTelemetry.h` plus the machine-readable
`AppleSmcBatteryTelemetry.layout.json` beside it, so the decoder is generated
from one description rather than carrying a second copy of the offsets; the
header `_Static_assert`s the size **and every field offset**, and
`tests/test_ntasi_driver_telemetry.py` proves the JSON and the header agree
field for field in both directions.

The valuable part is the publication gate's own inputs. While
`ntasi_smc_battery_report_is_publishable()` is false, `QueryTag` returns
`STATUS_NO_SUCH_DEVICE` and Windows shows nothing — so the record carries
exactly the three values that predicate reads (`gate_warnings` /
`gate_fatal_warnings`, `gate_capacity_mwh`, `gate_full_charged_capacity_mwh`),
plus `poll_required_missing` and the 4CC of the last required key that failed
with both widths. `link_open_status == STATUS_DEVICE_DOES_NOT_EXIST` is case 3
above and nothing else.

`success_marker` is written once, when the report first passes the gate. **Its
absence is the evidence**: a zero there is a positive statement that Windows was
never told a battery exists.

Version 2 (0.4.0.0) answers the fifth case above from a single read, using only
differences *within* the record — no second sample, and no agreement between
the target's clock and the reader's:

| what you see | what it means |
| --- | --- |
| `last_poll_start_time` > `last_poll_complete_time` | a pass went into `AppleSmcGpio`'s IOCTL and never came back |
| `last_poll_complete_time` far behind the reader's clock | the poll loop stopped being scheduled |
| `last_power_state_change_time` > `last_notify_time` | the driver saw the AC/charging transition and did not tell `battc` — a defect here, not above |
| `stale_refusal_count` > 0 | a callback refused a publishable report nothing had refreshed |
| `set_status_notify_count` == 0 | nothing above this driver is waiting to be told anything |
| `missed_pass_count` climbing | passes are finding the SMC link closed |

## Provenance and license

Key meanings and unit conversions are ported from Asahi Linux
`drivers/power/supply/macsmc-power.c` (dual MIT/GPL-2.0) at linux-asahi
`030248d39b401c94695c9f7df2fed630d35120cd`, cross-checked against
`AsahiLinux/docs` `docs/hw/soc/smc.md`. Windows structure layouts and constants
are transcribed from the Windows SDK headers this tree cross-builds against
(`shared/poclass.h`, `shared/batclass.h`) and verified by compilation. All code
here is MIT.
