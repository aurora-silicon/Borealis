# Apple BCM4387/BCM4388 Wi-Fi transport

This ARM64 KMDF/WiFiCx driver binds the Apple PCIe Wi-Fi functions
(`14e4:4433` and `14e4:4434`). The portable protocol core implements the
Broadcom `msgbuf` shared-memory and IOCTL request/completion layouts used by
Asahi Linux's `brcmfmac` PCIe transport.

> ## READ THIS FIRST — much of the prose below is STALE (2026-08-05)
>
> This document was written before the driver had ever run, and its
> introduction and "honest status summary" have not been reconciled with the
> hardware since. The authority for what this driver actually does is, in
> order: `AppleBcmWifi.inx`'s per-version changelog, then
> `AppleBcmWifiTelemetry.h`, then the code. Specifically:
>
> * **"Nothing physical is hardware-proven" is false.** It has run many times.
> * **"The DART client is the hard stop" is false.** MEASURED 2026-08-05,
>   driver 0.31.0.0, `start_generation` 514: `dart_status` is 0, the DART
>   client is acquired, and the record reaches `stage 10`
>   (`FIRMWARE_DOWNLOADED`). The real stop is `tcm_gate 12`
>   (`BACKPLANE_PROBE_FAILED`) — no working route exists yet to write firmware
>   into the chip's RAM.
> * **"The firmware manifest is not staged" is false.** `manifest_status` 0,
>   `MANIFEST_PRESENT` set, and all three Wi-Fi blob lengths match the files in
>   `C:\NTASI\wireless` exactly.
> * **The telemetry record is v18 / 1048 bytes**, not the "v3 / 256 bytes" this
>   document describes. Decode it with
>   `tools/decode-apple-bcm-wifi-start-telemetry.py`, which generates its field
>   table from the header rather than transcribing offsets.
> * **`brcmf_chip_tcm_rambase()` DOES have a 4388 entry** (`chip.c:715`,
>   returning `0x200000`) and **`brcmf_pcie_read_otp()` DOES read Wi-Fi OTP on
>   4388** (`pcie.c:2429`: GCI core, base `0x115c`, `0x150` words). Both
>   "mainline has no entry" claims below are stale against the current
>   reference tree.
> * As shipped on the guest today the service is `Start=4` (DISABLED), so
>   `EvtDeviceAdd` never runs and the devnode reports
>   `CM_PROB_DISABLED_SERVICE`. Nothing about the *current* live device state
>   is evidence about this driver.

Everything below is built and host-tested offline, on this Mac, against the
real ARM64 WDK/KMDF/NetAdapterCx/WifiCx cross-compiler. Where a claim is not
marked MEASURED with a date, treat it as "compiles and is logically grounded,"
not "works."

## Two transports, one gate

`AppleBcmWifiEvtDeviceAdd` reads the `SyntheticTransport` registry value
under the device's hardware key to decide which path `EvtDevicePrepareHardware`
takes:

- **Synthetic (QEMU)**, selected only by the unique
  `PCI\VEN_14E4&DEV_4434&SUBSYS_00011B36` test identity. It creates a WiFiCx
  `NETADAPTER` and validates a complete guest-DMA `msgbuf` IOCTL exchange
  before the adapter is exposed. Unchanged behavior from before this work,
  now logged at every stage.
- **Physical**, selected by the real `14e4:4433`/`14e4:4434` IDs. This used to
  return `STATUS_NOT_SUPPORTED` before touching any resource. It no longer
  does — see "What the physical path actually does" below — but it still
  never reaches `FirmwareReady = TRUE`, and WDI command dispatch still refuses
  every packet-affecting task, so no physical adapter is ever exposed to
  Windows today.

## Logging and telemetry

Every bring-up stage and failure path now logs via `KdPrintEx`-equivalent
`DbgPrintEx(DPFLTR_IHVDRIVER_ID, level, ...)` calls (component id 77,
readable from `nt!KdPrintCircularBuffer` without a kernel debugger). One real
bug was found and fixed while wiring this up: `KdPrintEx` itself compiles to
nothing unless `DBG` is defined at build time, and this driver's macOS
cross-build script did not define it (unlike the sibling
`build-apple-bcm-bluetooth-macos.sh`, which passes `/DDBG=1`) — so a literal
`KdPrintEx(...)` call here would have silently done nothing. `WIFI_LOG` in
`AppleBcmWifi.c` calls `DbgPrintEx` directly instead, so it is never
compiled away regardless of how a given build defines `DBG`.

A structured start-telemetry record (`AppleBcmWifiTelemetry.h`,
`struct apple_bcm_wifi_start_telemetry_v1`, magic `"ABWT"`, **v3 / 256 bytes**)
is written as `REG_BINARY` after every stage transition. Growth is
**append-only** — v1 was 168 bytes, v2 184, v3 256, and every earlier offset is
frozen and `_Static_assert`ed, so an older decoder still reads what it knows
and `size` (never the value name) says how much is present. Unlike
`drivers/AppleDisplay/AppleDisplay.c`'s equivalent, it is written under
`PLUGPLAY_REGKEY_DRIVER` (not `PLUGPLAY_REGKEY_DEVICE`), and a failure to
open the key or set the value is logged rather than swallowed by a bare
`return;` — that AppleDisplay defect (device-key open failure silently
losing all telemetry) was identified during this work and deliberately not
reproduced here.

## What the physical path actually does

`AppleBcmWifiEvtPrepareHardwarePhysical` in `AppleBcmWifi.c` runs, in order,
logging and recording telemetry at each stage:

1. **Resource parsing + BAR mapping.** BAR0 is validated as a range (measured
   0x10000 on J414s), and BAR2 -- the TCM/RAM aperture -- is taken *verbatim
   from the translated resource list*, base and length both. Neither is ever a
   constant: **MEASURED on 2026-07-31, PnP granted this function BAR0 at bus
   0xC20F0000/64 KiB and BAR2 at bus 0xC1000000/16 MiB, while giving the
   sibling Bluetooth function (fn1) BAR2 at 0xC0000000/16 MiB.** A driver that
   assumed either base would have been wrong about one of them, and an early
   reading of the freeze below did exactly that.
2. **PCI config-space access**, via `WdfFdoQueryForInterface` +
   `GUID_BUS_INTERFACE_STANDARD` (declared locally, same provenance note as
   the sibling `AppleBcmBluetooth.c`, which independently arrived at the
   identical pattern).
3. **Backplane/EROM discovery.** Windows the dynamic 4 KiB backplane page
   (config offset 0x80) across BAR0's own first 4 KiB, reads ChipCommon's
   `chipid` at `SI_ENUM_BASE + 0` and `EROMPTR` at `SI_ENUM_BASE + 0xfc`
   (cited from `linux/include/linux/bcma/bcma_driver_chipcommon.h`), and
   cross-checks `chipid` against the fixed `BAR0+0x3000` ChipCommon aperture
   that m1n1's tracer observed on this part (`trace_wlan.py:553`). It then
   walks the EROM with a faithful port of **brcmfmac's**
   `brcmf_chip_dmp_erom_scan()` / `brcmf_chip_dmp_get_regaddr()`
   (`chip.c:833-967`), not `bcma/scan.c`'s port-indexed walk -- see the note
   at the top of the EROM section in `AppleBcmWifiCore.h` for why that
   distinction is what fixed the measured `0xC0000182` at stage 5. Logs every
   core it can find (ChipCommon, PCIe2, ARM CA7, D11, sys_mem, GCI, PMU) with
   base/wrapper addresses, and refuses to continue unless the EROM places
   ChipCommon at `SI_ENUM_BASE` -- which is the real proof that the backplane
   window is selecting what was asked for. **Read-only**: no core is reset,
   no clock requested.
4. **Wi-Fi OTP read — chip-dispatched, and on BCM4388 deliberately skipped.**
   `AppleBcmWifiOtpPlanForChip()` is a port of `brcmf_pcie_read_otp()`'s
   per-chip table (`pcie.c:2053-2078`): 4355/4364 read from ChipCommon+0x8c0,
   4377/4378 from GCI+0x1120, 4387 from GCI+0x113c, each a bounded count of
   16-bit words. **BCM4388 has no entry**, so the reference driver reads no
   Wi-Fi OTP at all on this part and neither does this one; the identity is
   left empty, telemetry records
   `APPLE_BCM_WIFI_BACKPLANE_OTP_CHIP_UNSUPPORTED`, and bring-up continues,
   exactly as brcmfmac continues with `otp.valid == false`. The selectors are
   already carried by the **Bluetooth** OTP's `SYS_VENDOR` section.

   This replaces a read of a hard-coded 4 KiB page at GCI+0x1000
   (`0x18011000`). That address was a "documented hypothesis, not settled
   fact" in `the m1n1 OTP capture path`'s own words, and on
   2026-07-31 it reached backplane `0x18011800`, which the endpoint does not
   decode: the Unsupported Request arrived as a synchronous external abort
   (`ESR 0x92000010`), m1n1 trapped it, and the whole guest froze. When a
   supported chip *is* seen, the region is resolved against the
   **EROM-enumerated** core base, never a constant, and must fit inside a
   single 4 KiB window.

   The TLV parse itself is unchanged: the same two-phase
   (documented-offset-then-bounded-scan, fail-closed-on-ambiguity) algorithm
   as the Python tool, ported to C so the driver and the offline capture tool
   share one implementation.
5. **Firmware manifest consumption** (optional — its absence is not a
   failure). If the device's `ManifestPath` registry value (an NT-form path)
   is set, reads that manifest JSON, validates it against the full schema-2
   contract from `tools/validate-apple-bcm-wireless-firmware.py` (identity
   fields, OTP field patterns, `firmware_source.wifi_family` derivation,
   per-role `source_name` conventions, the 9-required/1-optional role set),
   cross-checks its captured OTP identity against *this unit's own live OTP
   read* (refuses a manifest captured from a different unit), then reads and
   SHA-256-verifies every Wi-Fi-role blob file it references. The blob bytes
   are verified but never written anywhere further — see "What is
   deliberately not implemented" below.
6. **DART client acquisition — the hard stop.** `AppleDart.sys` does not yet
   publish a client device interface (see
   `drivers/AppleDart/DART_HANDOFF.md`). This always fails, is logged
   clearly, and physical bring-up stops here: BAR/bus-interface state is torn
   down and `AppleBcmWifiEvtPrepareHardwarePhysical` returns
   `STATUS_DEVICE_NOT_READY`. `FirmwareReady` is never set.

Everything in steps 1-5 is either a host-CPU-initiated MMIO/config-space
*read* or a local file/registry read; nothing here makes the *device*
originate a memory transaction, and bus mastering is never written by this
driver (Windows' PCI bus driver already sets it before
`EvtDevicePrepareHardware` ever runs, per
`drivers/AppleBcmWifi/README.md` — this driver's job is to
never depend on or extend that, not to prevent it).

### The BAR2/TCM aperture, and the 2026-07-31 freeze

Two BAR2 accesses have now frozen the guest, and the second one falsified the
lesson drawn from the first.

The first was **out of aperture**: a hard-coded GCI page at backplane
`0x18011800` that the endpoint does not decode. The fix was
`AppleBcmWifiPlanWindowedAccess()` — bound every windowed access, refuse
rather than issue.

The second, on 2026-07-31, was **inside** the aperture and froze the guest
anyway (`build/m2-pro-readiness/logs/boot-boot-agw-batt.log:959-971`):

```
HV: stage 1 translation failed at VA 0x5c14dfffc
ELR = 0xfffff8038e6dde04   AppleBcmWifi.sys + 0xde04, the READ_REGISTER_ULONG in HwRead32()
ESR = 0x92000010           EC=0x24 DABORT_LOWER, ISS=0x10 -> synchronous EXTERNAL abort
x0  = 0xffffdff159e00000   the mapped BAR2 base
x1  = 0x00000000004dfffc   the offset
x2  = 0x0000000000000004   the length
x30 = 0xfffff8038e6dfddc   AppleBcmWifi.sys + 0xfddc, i.e. inside TcmRead32()
```

`x1` is `0x4dfffc` — `RamBase + RamSize - 4`, the top-of-RAM shared-address
word (`pcie.c:1716,1748-1750`) — and the aperture PnP granted is 16 MiB, so
the access was **4.87 MiB inside its own BAR**. The old `TcmInRange()` bound
it against `Bar2Length` and correctly let it through.

*(The `0xC0000000` BAR2 that made this look 5.9 MiB out-of-aperture belongs to
fn1, the Bluetooth controller, in the same resource dump. The arithmetic is
seductive — `0xC0000000 + 0x14dfffc` is the same address as
`0xC1000000 + 0x4dfffc` — which is why `TestGrantedGeometryIsTheWifiOne()`
pins it down.)*

**A PCIe endpoint claims every address inside a BAR it decodes.** An offset
the aperture covers but the silicon does not back comes back as an Unsupported
Request, which on this platform is a trapped external abort and a physical
reboot. Fitting inside the BAR is necessary and *not sufficient*.

So the size is no longer assumed. `AppleBcmWifiDeriveSysMemRamSize()` is a
port of `brcmf_chip_sysmem_ramsize()` (`chip.c:657-676`) — read the sys_mem
core's `coreinfo`, walk its bank registers, sum them — which is what
`brcmf_chip_get_raminfo()` does for an ARM CA7 part (`chip.c:775-783`). Only
the *base* stays an observation, because mainline's `brcmf_chip_tcm_rambase()`
has no 4388 entry at all (`chip.c:710-753`).

Critically, `brcmf_chip_sysmem_ramsize()` **brings the memory core up first**
(`chip.c:661-662`) before anything reads RAM. This driver did not, and read
the TCM with the core in whatever state iBoot left it. It now checks — a port
of `brcmf_chip_ai_iscoreup()` (`chip.c:264-279`), reading the core's *wrapper*,
which answers even when the core does not — and **refuses** rather than
resetting, because fn1 of this same device is the Bluetooth controller running
firmware out of the same die under a driver this one does not own.

Every BAR2 access now goes through one choke point,
`AppleBcmWifiPlanTcmAccess()`, which requires all of:

| gate | telemetry code |
| --- | --- |
| BAR2 mapped | `TCM_UNMAPPED` |
| length non-zero and ≤ aperture | `TCM_BAD_LENGTH` |
| `offset + length` ≤ **granted** BAR2 length | `TCM_OUT_OF_APERTURE` |
| RAM geometry derived **and** memory core up | `TCM_WINDOW_UNPROVEN` |
| inside `[RamBase, RamBase+RamSize)`, or the reset vector at TCM+0 | `TCM_OUT_OF_RAM_WINDOW` |

`brcmf_pcie_adjust_ramsize()` (`pcie.c:1595-1614`) is now implemented too: an
image carrying a `SMAR` record at `+0x6c` overrides the derived size, but
unlike mainline the new size is **re-validated before it is adopted**, because
here an over-large ramsize is not a failed download but a frozen guest.

Every bound is written as a **subtraction**, never `offset + length > end`:
the addition wraps, and `0xfffffffc + 4 == 0` passes any bound. The same shape
was found latent in the latched-window BAR0 accessors and fixed there too
(`AppleBcmWifiPlanLatchedAccess()`), and those accessors now return `BOOLEAN`
instead of `0` — a refusal that returns `0` is indistinguishable from
"no interrupt pending" in `MAILBOXINT`.

### The sys_mem bring-up gate, and the Bluetooth hazard that is not one

On 2026-08-01 the driver reached **stage 5 with `backplane_status ==
STATUS_DEVICE_NOT_READY` and every other status field success** — real
progress (the previous boot died at `0xC0000182` in the EROM walk), and the
refusal was working exactly as designed. `backplane_detail` was `22`,
`SYS_MEM_NOT_UP`: the memory core was not up, and this driver declined to
bring it up the way `brcmf_chip_sysmem_ramsize()` does (`chip.c:661-662`).

The recorded reason was that fn1 of the same PCI device is the Bluetooth
controller (`PCI\VEN_14E4&DEV_5F72` at `1:0.1`), so resetting the memory core
would take Bluetooth down underneath a driver this one does not own. **That
hazard does not exist in the state where the refusal fired**, for two
independent reasons.

**Bluetooth does not live in this core.** Its firmware is never written into
any chip SRAM: `bcm4377_boot()` allocates a *host* DMA buffer, copies the
image into it and hands the chip the host address in `FW_LO`/`FW_HI`/`FW_SIZE`
(`hci_bcm4377.c:1856-1875`) before ringing `BAR0+0x140`; the chip fetches it
itself. Its register block is not in this backplane either: fn1's BAR2 is a
**window** programmed through PCI config `0x84`
(`BCM4377_PCIECFG_BAR2_WINDOW`, `hci_bcm4377.c:54`) and pointed at backplane
`0x19000000` (`:57`), written unconditionally for every variant including
BCM4388 by `bcm4377_init_cfg()` (`:2180-2181`). The Wi-Fi `sys_mem` core is at
backplane `0x18024000`, wrapper `0x18124000` (m1n1 `trace_wlan.py:470`), and
**not one of the nineteen cores m1n1 observed on this backplane lies at or
above `0x19000000`** — the highest address in the whole table is `0x18132000`
(`trace_wlan.py:463-481`). By contrast fn0's BAR2 is not windowed at all;
brcmfmac `ioremap()`s it whole (`pcie.c:1806-1812`) and defines no config
`0x84` anywhere.

BCM4388's `.bar2_offset = 0x200000` (`hci_bcm4377.c:2515`), absent on BCM4387
(`:2497-2510`), is an offset applied *inside that `0x19000000` window* — every
Bluetooth BAR2 access is `bar2 + hw->bar2_offset + BCM4377_BAR2_*`, and the
`BCM4377_BAR2_*` constants already carry a `0x200000` of their own (`:78-90`).
Its equality with the Wi-Fi `SRAM_BASE` of `0x200000` (`trace_wlan.py:459`) is
a **coincidence between two independent per-chip constants**, in two different
apertures, on two different functions. It was the main thing that looked like
evidence of sharing, and it is not evidence of sharing.

**And it would not matter even if that were wrong.** The gate authorises a
bring-up in exactly one state: the core **held in reset**. A core in AI reset
executes nothing and serves nothing, so no firmware — Bluetooth's or anyone's
— can be running out of it, whatever the die layout turns out to be. And
`brcmf_chip_ai_coredisable()` *skips* its assert-reset half in precisely that
case (`chip.c:358-361`, "if core is already in reset, skip reset" → `goto
in_reset_configure`), so `brcmf_chip_resetcore(sysmem, 0, 0, 0)` against an
already-in-reset core is a pure bring-up with no take-down phase at all.

This second argument is the load-bearing one: it does not depend on the first
being right, and it is the only available proof that **cannot be stale** — a
read of the reset bit of the exact core about to be touched, taken at the
moment of the decision. The alternatives were considered and rejected:
fn1's config space is not reachable (`BUS_INTERFACE_STANDARD`'s `GetBusData`
is scoped to the PDO it was queried from, which is fn0) and Bus Master Enable
would not mean "firmware is live" anyway; Bluetooth's cores are not in this
function's EROM, so a core-is-up check on its wrapper would mean pointing the
window outside the enumerated backplane — the unbacked-access case that costs
a physical reboot; a flag published by `AppleBcmBluetooth` is stale by
construction after a bugcheck or a start that never ran (on 2026-08-01 that
driver published *no record at all*, which such a flag could not distinguish
from "not started yet"), and function start order is undefined on Windows; an
m1n1 handoff value is fixed at boot and cannot see a driver that starts later.

The decision is the pure function `AppleBcmWifiPlanSysMemBringUp()`
(`AppleBcmWifiCore.c`), so it is host-tested rather than only reasoned about,
including an exhaustive sweep asserting the safety property directly: **`BRING_UP`
is returned if and only if `RESET_CTL.RESET` is set.** The bring-up itself is
`AppleBcmWifiCoreBringUpFromReset()`, a deliberately *separate*, smaller
function from the faithful full port `AppleBcmWifiCoreReset()` — it contains
the `in_reset_configure` write (`chip.c:377-381`), the ≤51-attempt
clear-reset loop (`chip.c:459-467`) and the `postreset|CLK` write
(`chip.c:484-486`), and **no assert-reset branch at all**, so the dangerous
half is not one wrong argument away. It re-verifies the in-reset precondition
against the silicon on entry, and re-reads the wrapper afterwards rather than
assuming the writes took.

The refusal survives, narrowed, for the one genuinely unproven state:

| memory-core state | action | `backplane_detail` |
| --- | --- | --- |
| `RESET` clear, `(IOCTL & (FGC\|CLK)) == CLK` — up | read the bank registers, issue nothing | `0` (`OK`) |
| `RESET` **set** — held in reset, provably idle | bring up, then derive the RAM size | `26` `SYS_MEM_BROUGHT_UP` |
| `RESET` clear but clock bits not the up pattern | **refuse** — may be live, and mainline would assert reset on it | `27` `SYS_MEM_NOT_IN_RESET` |
| bring-up authorised but did not take | fail | `28` `SYS_MEM_BRING_UP_FAILED` |

Code `22` is **retired and must never be reused**: a record carrying it dates
the driver that wrote it to 0.8.0.0 or earlier. Code `26` is *not* a failure —
it is stamped on success so a later boot can tell "the core came up because we
brought it up" apart from "the core was already up". If stage 5 still fails
with `26` present, the failure is downstream of the bring-up, not in it.
Code `27` has never been observed on this part and would be new information
worth a register dump.

### What happened next: the RAM size the core reports (0.10.0.0)

The gate ran on hardware on 2026-08-01 and **worked**. The core *was* held in
reset, the bring-up was authorised, the reset sequence ran, and the core came
up — `backplane_detail` moved from `22` to `23`, `RAM_SIZE_IMPLAUSIBLE`, with
`otp_status` and `dart_status` still success and 19 EROM cores found.

`23` turned out to be four different failures wearing one number. It was
stamped by the *caller* for any callee failure that had not already named
itself, so "the bank walk read zeros", "the coreinfo register would not read"
and "the total was above `BRCMF_CHIP_MAX_MEMSIZE`" were indistinguishable —
and they have different fixes. Two changes:

* Every exit from `AppleBcmWifiDeriveSysMemRamSize()` now names itself:
  `29` `SYS_MEM_WRAPPER_UNREADABLE`, `30` `SYS_MEM_COREINFO_UNREADABLE`,
  `31` `SYS_MEM_BANK_COUNT_INVALID`, `32` `SYS_MEM_BANK_READ_FAILED`. `23`
  now means only what it says: the walk completed and the bound rejected the
  total. The caller's blacklist became a **whitelist**, so a code added later
  keeps its own name instead of inheriting `23`.
* The telemetry record grew to **v3, 256 bytes**, appending every input and
  intermediate of the derivation — the derived size, the bound it was compared
  against, the sys_mem base and wrapper actually used, the pre- and
  post-bring-up wrapper words, the raw `coreinfo`, both decoded bank counts,
  the first four raw `bankinfo` words, the running total and how many banks
  were read. Every v1 (168-byte) and v2 (184-byte) offset is frozen;
  `ram_size_derived` starts at exactly 184, which a `_Static_assert` pins.

**Is the bank walk right for a `sys_mem` core?** The *offsets* and the *bank
size* are: `brcmf_chip_sysmem_ramsize()` (`chip.c:657-676`) calls
`brcmf_chip_socram_banksize()` (`chip.c:579-591`) itself, and
`SYSMEMREGOFFS`/`SOCRAMREGOFFS` are the same macro over the same
`struct sbsocramregs` (`chip.c:203-204`). `BRCMF_CHIP_MAX_MEMSIZE` is 4 MiB
(`chip.c:94`) and m1n1 observed `SRAM_SIZE = 0x2e0000` (2.875 MiB) on this
part, so the bound is not wrong for a 4388 either.

**The bank COUNT is not.** That took a second boot to establish, and a wrong
guess in between.

### The coreinfo field decode (0.11.0.0) — what the live read settled

v3 answered in one read. From the J414s at 0.10.0.0:

```
backplane_detail   31  SYS_MEM_BANK_COUNT_INVALID
sys_mem_base       0x18024000   wrapper 0x18124000   <- m1n1's values exactly
ioctl_pre  0x1   ioctl_post  0x1
reset_ctl_pre 0x0   reset_ctl_post 0x0               <- core up, and staying up
coreinfo           0x08171800                        <- a REAL value
bank_count 0   bank_count_mainline 0   banks_read 0
```

So the bring-up gate works, the core is the right core, and the register block
was answering all along. Both the four-bit decode *and* the five-bit widening
of it that 0.10.0.0 introduced pull **zero** out of `0x08171800`. The
register-not-answering theory and the bank-width theory were both falsified by
the same record.

**The sys_mem coreinfo is not a SOCRAM SRCI.** Sharing a register *offset* is
not sharing a register *layout*, and mainline reads the count with
`SRCI_SRNB_MASK` (`0xf0`) — a SOCRAM field — on a `sys_mem` core. Broadcom's own
`sbsysmem.h` (BCM4389 vendor tree, `include/sbsysmem.h:115-123`, same core
generation as 4388) puts it elsewhere entirely:

| field | pre-rev-12 | rev 12+ | value in `0x08171800` |
| --- | --- | --- | --- |
| SRAM banks (`SRNB`) | bits `[4:0]` | bits `[23:16]` | `0x17` = **23** |
| ROM banks (`ROMNB`) | bits `[9:5]` | bits `[31:24]` | `0x08` = **8** |
| SOCRAM's `SRNB` (what mainline reads) | — | — | bits `[7:4]` = **0** |

The header's own comment is *"Above bits are obsolete and replaced with below
in rev 12"*, and the selection is by the **sys_mem core's** revision
(`si_sysmem_size()`, `siutils.c:7045-7051`). m1n1 read this core as
`(0x849, rev 12, 0x18024000, 0x18124000)` (`trace_wlan.py:470`) — exactly the
revision the comment names. 23 banks × 128 KiB is `0x2e0000`, m1n1's
independently observed `SRAM_SIZE`, to the byte. Two unrelated sources agree on
23.

**Pattern-matching would have picked the wrong field.** `0x08171800` also has
`0x18` = 24 sitting at bits `[12:8]` — one more than the answer, and in the
dangerous direction: 24 banks derives `0x300000`, *over* the real RAM, and an
over-large window is the frozen-guest failure. The layout above is read out of
Broadcom's header, not fitted to the number. The host test pins both facts.

Two further consequences, each of which would have been a silent wrong answer
rather than a failure:

* **ROM banks come first in the index space.** The walk starts at `nrb`, not 0
  (*"SW need to skip the ROM banks"*, `siutils.c:7043-7057`). Starting at 0
  would have summed 8 ROM banks and only 15 of the 23 SRAM banks — and because
  the banks are uniform, the total would have looked plausible.
* **A 10 µs delay is required between writing `bankidx` and reading
  `bankinfo`** (`SI_BANKINFO_DELAY_USEC`, `siutils.c:6969`, `:6979`). The
  vendor driver does not explain it and does not treat it as optional; a read
  that races the index write returns the *previous* bank's size.

`AppleBcmWifiDecodeSysMemGeometry()` is host-tested against the live
`0x08171800`, both layouts, the revision gate in both directions, and the
bank-index bound (index ≥ `0x80` sets `SYSMEM_BANKIDX_ROM_MASK` and stops being
an index, so it is refused as `33` rather than walked). Every competing reading
of the word — new, legacy and SOCRAM — is recorded in the v4 record alongside
the core revision that chose between them.

**Why the size is still derived, not taken from m1n1.** Inverting the authority
— using `0x2e0000` as the value and the bank walk as a cross-check — was
considered and rejected. It is defensible only as a *last-resort fallback*, and
its trigger condition is precisely the moment it is least safe: if the driver
cannot read this core's own geometry, its model of the core is wrong, and that
is the worst possible time to grant TCM access on the strength of a constant.
The constant's real job is what it already does — an independent check that the
derived number is the right number.

### What is deliberately not implemented

Everything past the DART client gate requires a DART-owned IOVA and is not
wired into the automatic bring-up path, regardless of whether the DART
client stub is ever made real:

- The RAM/host-DMA window is never programmed.
- Firmware/NVRAM/CLM/TXCAP bytes are verified (hashed) but never copied
  anywhere.
- CA7/D11 are never released from reset (their base/wrapper addresses *are*
  discovered and logged in step 3, since that is a read-only EROM-walk
  result, not a register write).
- The shared-memory pointer wait, common-ring setup, and `GET_VERSION`
  handshake never run against live hardware.

The interrupt object (`WdfInterruptCreate`, one MSI message, affinity policy
3) *is* created in `AppleBcmWifiEvtDeviceAdd` for physical devices — matching
`drivers/AppleBcmWifi/README.md`'s "each endpoint must receive
exactly one translated message-signaled interrupt resource" — but its ISR
(`AppleBcmWifiEvtInterruptIsr`) always returns `FALSE` and only logs, per
that same document's explicit mandate: "Unknown semantics mean the ISR must
return `FALSE`; copying an offset from a related chip is forbidden." No
BCM4388 status/mask/ack register has been measured on this hardware.

## The Broadcom-side protocol core (host-tested, not hardware-driven)

`AppleBcmWifiCore.c`/`.h` implement, as portable pure logic with zero WDF
dependency, cited from `linux/drivers/net/wireless/broadcom/brcm80211/brcmfmac/`
(`msgbuf.c`, `pcie.c`, `commonring.c`, `fwil.c`, `fwil_types.h`, `fweh.h`,
`brcmu_wifi.h`) and `linux/drivers/bcma/scan.{c,h}`:

- The five common-ring message structs (`TX_POST`, `RX_BUFFER_POST`,
  `TX_STATUS`, `RX_COMPLETE`, flow-ring create/delete request/response,
  response/event buffer post), each with a `_Static_assert` pinning its wire
  size, alongside the pre-existing IOCTL request/completion structs.
- `apple_bcm_wifi_ring_state` / `AppleBcmWifiRing*`: a faithful port of
  `brcmf_commonring`'s reserve/observe/complete index arithmetic, generic
  over depth and item length.
- `AppleBcmWifiEromWalk`/`AppleBcmWifiEromFindCore`: an AI-DMP (PL-368 DMP)
  EROM table walker ported from **brcmfmac** `chip.c:833-967`. It scans
  forward for the first 4K/8K slave and wrapper descriptors of a component
  rather than matching descriptors against expected port indices, and never
  fails on an unexpected descriptor. The earlier `bcma/scan.c` port did match
  on port indices, omitted that file's `hack = (ports[1] == 1) ? 0 : 1`
  compensation (`scan.c:404`), and consequently declared any component with
  more than one slave port malformed -- which is the measured stage-5
  `0xC0000182` on J414s. `AppleBcmWifiBackplaneTests.c` carries that exact
  shape as a regression test.
- `AppleBcmWifiParseWifiOtpPage`/`AppleBcmWifiParseBluetoothOtp`: the OTP
  TLV/SYS_VENDOR parser ported from
  `the m1n1 OTP capture path`.
- `AppleBcmWifiPlanWindowedAccess`/`AppleBcmWifiOtpPlanForChip`/
  `AppleBcmWifiOtpResolveRegion`: the two decisions that decide whether a BAR0
  address may be formed at all -- the 4 KiB sliding-window split
  (`brcmf_pcie_buscore_prep_addr`, `pcie.c:1844-1846`) and which OTP region, if
  any, the chip has (`brcmf_pcie_read_otp`, `pcie.c:2053-2078`). Kept pure
  precisely so they can be tested off the hardware:
  `AppleBcmWifiWindowTests.c` exercises every offset in a window and asserts
  that no planned OTP read can ever cover backplane `0x18011800`, the address
  that froze the guest on 2026-07-31.
- A from-scratch SHA-256 (FIPS 180-4) implementation, used only to verify
  manifest blob hashes; no kernel CNG dependency.
- A bounded, allocation-free JSON-subset parser and validator
  (`AppleBcmWifiManifestParse`) implementing the full
  `tools/validate-apple-bcm-wireless-firmware.py` schema-2 contract in C.
- `AppleBcmWifiBuildConnectSequence`/`AppleBcmWifiBuildDisconnectOp`: FIL/
  IOVAR command builders reproducing the real `brcmf_cfg80211_connect` order
  (`SET_INFRA` → `SET_AUTH` (always open-system) → `SET_WSEC` →
  `wpa_auth` iovar → `sup_wpa`+`SET_WSEC_PMK` for WPA2-PSK or
  `sae_password` for WPA3-SAE → `join` iovar with a hand-serialized
  `brcmf_ext_join_params_le`).
- `AppleBcmWifiParseEvent`: parses the big-endian `brcmf_event_msg_be` wire
  framing (Ethernet header + Broadcom OUI sub-header + event body) that
  arrives via a posted event buffer.

All of this is exercised by `tests/*.c` (7 suites, run via
`tests/run-host-tests.sh` under `-std=c11 -Wall -Wextra -Wpedantic
-Wconversion -Werror`, plus ASan/UBSan when `clang` is available) — 100%
pass, including negative-path coverage (ambiguous OTP scans, malformed EROM
tables, every manifest-schema violation the Python validator rejects, an
excessively-nested-JSON stack-safety check, oversized SSID/PSK inputs). None
of this is a substitute for hardware proof; it proves the *logic* is
internally consistent and matches the cited reference implementations
byte-for-byte where the struct sizes are asserted, not that it is correct
against a real BCM4388.

## The NetAdapterCx/WifiCx datapath (wired, never exercised)

TX/RX queue advance callbacks are now split (`AppleBcmWifiEvtAdvanceTxQueue`
/ `AppleBcmWifiEvtAdvanceRxQueue`) since `NETTXQUEUE`/`NETRXQUEUE` are not
distinct handle types in this WDK — both `NetTxQueueCreate` and
`NetRxQueueCreate` hand back a plain `NETPACKETQUEUE`, so a single shared
callback could not safely call the TX- or RX-specific ring-collection
accessor. They walk the real `NET_RING_COLLECTION`/`NET_RING` protocol, but
since no flow ring is ever created (blocked by the same DART gate), TX
packets are marked `Ignore` and released, and the RX ring is never
populated. This is compiled and structurally correct, not run.

### WDI command surface

`AppleBcmWifiEvtSendCommand` hands every command to `AppleBcmWifiWdi.c`,
which parses and generates WDI parameter blobs using **Microsoft's own TLV
generator/parser**, linked from the pinned WDK:

```
Lib/10.0.26100.0/km/ARM64/wlan/2.0/WificxTLVGenParse.lib
```

This supersedes an earlier note here that said the marshalling format could
not be verified "because `km/wlan/2.0/TlvGenerated_.hpp` is not on
`<wificx.h>`'s include chain and its `WDI_TLV::PARSER` functions have no
visible implementation or library". The first half is true and irrelevant —
the header is included directly. The second half was simply wrong: the
library is in the WDK, it is a real ARM64 kernel-mode COFF archive, and it
defines `WDI_TLV::GENERATOR::GenerateMessage`,
`WDI_TLV::PARSER::ParseMessage` and every per-message wrapper. Linking it
means the wire encoding is Microsoft's, not a transcription of it, so there
is no encoding to get subtly wrong.

The only things the library needs from its host are two C++ allocator
operators (`operator new(size_t, ULONG_PTR)` and `operator delete(void*)`),
supplied by `AppleBcmWifiWdiAlloc.cpp` — the driver's single C++
translation unit. Everything else is plain C, because `TlvGenerated_.hpp`
provides a C-visible `struct ArrayOfElementsOf...` twin for each C++
`ArrayOfElements<>` member (with `C_ASSERT`s pinning the layouts together)
and declares the per-message entry points `extern "C"`.

**Version pairing.** `km/wlan/1.0` tracks `dot11wdi.h`
(`WDI_VERSION_LATEST` = 1.1.12, the legacy NDIS WDI miniport model);
`km/wlan/2.0` tracks `dot11wificxintf.h` (`WDI_VERSION_LATEST` = 2.0.13,
WiFiCx). This driver binds WifiCx 1.2, so wlan/2.0 is the correct pairing.
The peer version handed to every encode/decode comes from
`WifiDeviceGetOsWdiVersion`, never from a constant, because it selects
between version-gated container layouts and a mismatch fails silently.

**Implemented:** `WDI_TASK_SCAN` (escan request, per-BSS
`WDI_INDICATION_BSS_ENTRY_LIST`, `WDI_INDICATION_SCAN_COMPLETE`),
`WDI_TASK_DISCONNECT`, `WDI_TASK_DOT11_RESET`, `WDI_TASK_SET_RADIO_STATE`,
`WDI_SET_ADAPTER_CONFIGURATION`, and `WDI_TASK_CONNECT` **for open
networks**. Capabilities are published through `WifiDeviceSetDeviceCapabilities`
/ `WifiDeviceSetStationCapabilities`, which in WiFiCx replace the
`WDI_GET_ADAPTER_CAPABILITIES` message the framework never sends.

**Not implemented, and refused by name:** `WDI_TASK_CONNECT` for WPA2-PSK
and WPA3-SAE. WDI carries no key material in the connect command — Windows
runs the supplicant itself and pushes derived keys down with
`WDI_SET_ADD_CIPHER_KEYS`, while `AppleBcmWifiBuildConnectSequence` uses the
opposite model (`sup_wpa=1`, PSK handed to the firmware's offloaded
supplicant, as brcmfmac does). Choosing between them needs a live bring-up.
Band and PHY capabilities are also not published, because a fabricated
channel or rate table is worse than an absent one.

Every refusal carries an attributable reason from
`enum apple_bcm_wifi_wdi_refusal` and is logged by name, so an unhandled
message id is a concrete gap rather than a bare `STATUS_NOT_SUPPORTED`.

## Build

```sh
OUT_DIR=/path/to/scratch tools/driver build bcm-wifi
```

Host-test the portable core with:

```sh
drivers/AppleBcmWifi/tests/run-host-tests.sh
```

## Honest status summary

| Layer | State |
| --- | --- |
| Synthetic (QEMU) transport | Unchanged, now logged. Same behavior as before this work. |
| Logging | New. Every failure path and bring-up stage logs; the DBG-gating bug that would have silenced it is fixed. |
| Start telemetry | New. Written under the driver key every stage, failures logged, not silently dropped. |
| BAR mapping, PCI config access, EROM walk, OTP read | **Run on hardware 2026-08-01 and reached stage 5.** The resource parse, the config-`0x80` sliding window, the EROM walk and the DART client all succeeded; the driver stopped at the `sys_mem` gate with `backplane_detail 22` and nothing else failing. |
| `sys_mem` bring-up gate | New at 0.9.0.0. **Run on hardware 2026-08-01 and it worked**: the core was held in reset, the bring-up was authorised, and stage 5 got past the gate (`22` -> `23`). Brings the memory core up **iff it is held in reset**; keeps a narrowed refusal (`27`) for the out-of-reset-but-not-up state. Decision is host-tested including an exhaustive bit sweep. |
| RAM-size derivation | Run on hardware twice. 0.9.0.0 rejected its derived size with the undifferentiated code `23`; 0.10.0.0 split that into `29`-`32` and appended the v3 evidence block, which came back `31` with `coreinfo 0x08171800` and settled it in one read. 0.11.0.0 decodes the count from the **sys_mem** core's own coreinfo fields (rev-gated), skips the ROM banks, and adds the vendor driver's 10 µs bankidx settle. **Predicts 23 SRAM banks after 8 ROM banks = `0x2e0000`, matching m1n1 exactly; not yet run on hardware.** |
| Firmware manifest consumption | New. Full schema-2 validation + OTP cross-check + SHA-256 blob verification, host-tested against the Python validator's exact contract. Never threads bytes further (no DART, no DMA target). |
| DART client | Not implemented. `AppleDart.sys` publishes no client interface yet; this is the documented, deliberate stopping point. |
| WDFINTERRUPT / ISR | Created for physical devices; ISR always returns `FALSE` per the documented "unmeasured status/mask/ack" rule. |
| Common-ring math, msgbuf structs, IOVAR builders, event parser | New pure logic, host-tested against cited brcmfmac sources. Not wired to live MMIO (nothing downstream of the DART gate runs). |
| NetAdapterCx TX/RX queues | Real ring-walking logic, split TX/RX handlers (fixing a latent type-ambiguity bug in the old shared handler). Never exercised: `FirmwareReady` never becomes true. |
| WDI command dispatch | OPEN/CLOSE fully correct. SCAN/CONNECT/DISCONNECT/etc. recognized and logged, refused rather than guessed at (see "WDI command surface"). |
| Scanning / open-network association | Implemented end to end over Microsoft's linked TLV codec; not yet run on hardware. |
| WPA2-PSK / WPA3-SAE association | Broadcom-side sequence implemented and host-tested; refused at the WDI layer pending the host-supplicant key path — see above. |

**Nothing here is "working" until hardware proves it.** The most it can
honestly claim is: compiles clean under `/W4 /WX` against the real ARM64
KMDF/NetAdapterCx/WifiCx toolchain, and every piece of portable logic is
host-tested (including negative paths) against reference implementations
this project has read source for tonight, not invented.

The hardware package contract and hash validator live in
`integration/hardware/wireless`. For J414s they additionally require the
target ADT `wifi-calibration-msf` blob; using another machine's calibration
is rejected by policy even when the chip ID matches. Capturing this unit's
actual OTP and firmware blobs requires hardware access and is explicitly out
of scope for this work.
