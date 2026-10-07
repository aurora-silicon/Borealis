# Apple Silicon Debug UART Serial Driver (ACPI\APPL8900)

ARM64 KMDF driver for the Apple/Samsung S5L8900-lineage debug UART that
every Apple Silicon Mac firmware publishes as `\_SB.COM0`. Presents as a
standard Windows serial port (`Class=Ports`), so `\\.\COM1` opens and
behaves like any other COM port for inbox and third-party consumers.

## Design decision: standard serial class, not a custom device

This driver implements the full `SERIAL_*` IOCTL contract
(`IOCTL_SERIAL_SET_BAUD_RATE`, `GET_LINE_CONTROL`, `GET_PROPERTIES`, etc.),
registers `GUID_DEVINTERFACE_COMPORT`, and publishes a `\DosDevices\COM1`
symbolic link plus a `HKLM\HARDWARE\DEVICEMAP\SERIALCOMM` entry, rather than
a minimal private IOCTL surface. The entire value of this driver is that
existing, unmodified Win32 serial consumers work against it: a terminal
emulator, `PowerShell`'s `System.IO.Ports.SerialPort`, a custom user-mode
logging/telemetry shim, or (if ever pointed at this port) the kernel's own
EMS/SAC console model. A bespoke IOCTL contract would not buy anything here
-- nothing needs a different shape than what every Win32 program already
expects from a COM port.

## What this driver does and does not unlock

**Does not unlock:** kernel debugging (KD) over serial and EMS/SAC's
headless console redirection are both driven directly by ACPI's `DBG2`
table plus `kdcom.dll`/the kernel's own headless support, entirely below
the PnP/WDF driver stack. Both bit-bang the UART themselves, using their
own copy of driver logic, long before any third-party miniport driver
(including this one) would ever load. This driver cannot bind to, help, or
interfere with either path -- if `bcdedit /dbgsettings serial debugport:1`
is not working, the fix is in `kdcom.dll`'s own SAM5250 codec or the DBG2
description, not here.

**Does unlock:** once Windows has booted far enough to start third-party
drivers, `\\.\COM1` becomes a real Win32 serial device. That is useful
directly (a live serial log/telemetry channel, replacing the current
EL2-memory-read `nt!KdPrintCircularBuffer` workflow with something a
user-mode or kernel-mode component can stream in real time) and indirectly:
it is the first implementation to exercise this UART's register semantics
against real hardware *from Windows*, using semantics now cross-checked
against a shipping Linux driver on the same silicon (see below) rather than
just the hypervisor's guest model.

## Register map and provenance

Every register/bit below is cross-checked against Asahi Linux's shipping
`apple,s5l-uart` driver (`drivers/tty/serial/samsung_tty.c` +
`include/linux/serial_s3c.h`, `TYPE_APPLE_S5L`) -- a driver that runs on
real Apple Silicon Macs today. That source settled every question the
original m1n1-only version of this driver left open; see "Settled by Asahi
Linux" below for exactly what changed and why.

| Register | Offset | Source |
|---|---|---|
| ULCON | 0x000 | m1n1 `uart_regs.h`; not programmed by this driver (see note below) |
| UCON | 0x004 | m1n1 `uart_regs.h`; RX-interrupt bits settled against Linux `apple_s5l_serial_startup()` |
| UFCON | 0x008 | m1n1 `uart_regs.h`; not programmed by this driver (see note below) |
| UTRSTAT | 0x010 | m1n1 `uart_regs.h`; polled every boot by m1n1's own console; ack grouping settled against Linux |
| UERSTAT | 0x014 | m1n1 `uart_regs.h`; **now read** -- settled against Linux `s3c24xx_serial_rx_drain_fifo()` |
| UFSTAT | 0x018 | m1n1 `uart_regs.h`; field layout confirmed byte-for-byte against Linux `s5l_serial_drv_data` |
| UTXH | 0x020 | m1n1 `uart_regs.h`; written every boot by m1n1's own console |
| URXH | 0x024 | m1n1 `uart_regs.h` |
| UBRDIV | 0x028 | m1n1 `uart_regs.h`; written by `uart_setbaud()` every boot |
| UFRACVAL | 0x02c | m1n1 `uart_regs.h`; unused by every implementation, Linux included |

MMIO base (T602x / M2 Pro, `/arm-io/uart0`): **0x39b200000**, length
0x1000, confirmed FOUR independent ways (no literal address lives in the
driver -- it always comes from ACPI `_CRS` at runtime):

1. Mu `Platform/MacBookProEarly2023Pkg/AcpiTables/DSDT.asl`, `\_SB.COM0`
   `_CRS`: `QWordMemory 0x39b200000..0x39b200fff`,
   `Interrupt(...) { 1198 }` (Level, ActiveHigh, Exclusive).
2. Mu `Platform/MacBookProEarly2023Pkg/AcpiTables/DBG2.aslc`:
   `FixedPcdGet64(PcdAppleUartBase)`, port subtype `0xA` (SAM5250).
3. The live j414s ADT (`20260729-142731-j414s-ans-v5/j414s-adt.bin`,
   sha256 `93d96b4a...`): `arm-io/uart0` node, `reg` property translated
   through `/arm-io`'s parent `ranges` (`node.get_reg(0)`, since raw
   child `reg` values under `/arm-io` are parent-relative) -> base
   `0x39b200000`, length `0x4000` (ACPI maps only the first `0x1000` of
   that, which comfortably covers every register above).
4. Asahi Linux `arch/arm64/boot/dts/apple/t602x-die0.dtsi`:
   `serial0: serial@39b200000 { reg = <0x3 0x9b200000 0x0 0x4000>;
   interrupts = <AIC_IRQ 0 1198 IRQ_TYPE_LEVEL_HIGH>; }` -- same base,
   same length, same raw AIC interrupt number as every other source.

Baud divider (`UBRDIV = ((clock/baud + 7) / 16) - 1`, 24 MHz reference):
identical in m1n1's `uart_setbaud()`, Mu's independent
`AppleUartSerialPortLib.c` (`AppleSerialPortCalculateBaudRateConfig`), and
Linux's generic S3C baud-clock path.

## Settled by Asahi Linux: SAM5250-vs-8900

m1n1's `src/hv_vuart.c` -- the hypervisor's emulation of this exact
register block for a Windows guest -- carries an explicit, unresolved
comment at the `UFSTAT` read path:

> HACK HACK: the below code needs to account for whether we require
> SAM5250 semantics for the Windows UART driver or if we can get away
> with using the 8900 UART raw (they're basically compatible but not
> fully.)

**Answer: no SAM5250 semantics are needed.** Asahi Linux's
`s5l_serial_drv_data` (samsung_tty.c) uses the plain `S3C2410_UFSTAT_*`
field layout -- `RXCNT`/`TXCNT`/`RXFULL`/`TXFULL`, exactly what this driver
already modeled -- for the Apple S5L variant, with no SAM5250-specific
quirk anywhere in that driver. That is a shipping implementation reading
this exact hardware correctly on real Macs. This driver's raw-8900 UFSTAT
reading was therefore correct from the start; the hypervisor's extra bit on
a TXBE-false UFSTAT read (`ufstat | BIT(24)`) remains unmodeled -- Linux's
real driver never reads or needs it either, so there is nothing to model.

## Settled by Asahi Linux: UCON RX-interrupt semantics (a real bug fixed)

The original version of this driver, corroborated only by `hv_vuart.c`'s
guest model, enabled RX interrupts with two bits: `RXTHRESH_ENA` (12) and
`RXTO_ENA` (9). Asahi Linux's real, hardware-validated
`apple_s5l_serial_startup()` sets **three**:

```c
s3c24xx_set_bit(port, APPLE_S5L_UCON_RXTHRESH_ENA, S3C2410_UCON);
s3c24xx_set_bit(port, APPLE_S5L_UCON_RXTO_ENA, S3C2410_UCON);
s3c24xx_set_bit(port, APPLE_S5L_UCON_RXTO_LEGACY_ENA, S3C2410_UCON);
```

`RXTO_LEGACY_ENA` (bit 11, acking to `UTRSTAT` bit 3) does not exist
anywhere in m1n1's header and was missing from this driver entirely. Linux
enables both RX-timeout mechanisms defensively because it does not know
which one a given chip revision actually implements. `apple_serial_build_
ucon()` now sets all three, matching Linux exactly, and the write-1-to-clear
ack (`apple_serial_irq_clear_value()`) now groups `RXTHRESH|RXTO|
RXTO_LEGACY` together whenever any one of them is pending -- also matching
Linux's `apple_serial_handle_irq()` exactly, rather than the previous
"echo back only the observed bits" behavior. `AppleSerialCoreTests.c`
`test_ucon`/`test_irq_ack` pin both.

Linux also demonstrates TX-interrupt mode works on real hardware (Apple's
TX IRQ is edge-triggered; Linux "kicks" it by writing the first bytes
directly, then lets `TXTHRESH` interrupts drive the rest). This driver
deliberately keeps TX synchronous/polled anyway: `UTRSTAT.TXBE` is real,
correctly-used status in all four implementations (m1n1,
`AppleUartSerialPortLib`, Linux, this driver), so polling it remains
correct -- just less efficient under sustained heavy write load than
Linux's interrupt-driven TX. That is a deliberate simplicity tradeoff, not
an unverified assumption.

## Settled: UERSTAT (line-status errors) is now wired up

Asahi Linux's `s3c24xx_serial_rx_drain_fifo()` reads `UERSTAT` once per
received byte, unconditionally, for the Apple S5L variant, using the plain
`S3C2410_UERSTAT_*` bit layout with no Apple-specific override:
`OVERRUN`=bit0, `FRAME`=bit2, `BREAK`=bit3. `AppleSerialDrainRxLocked()`
now reads `UERSTAT` alongside `URXH` for every byte (same ordering as
Linux) and feeds `RxHardwareOverruns`/`FramingErrors`/`BreakCount`
(`IOCTL_SERIAL_GET_STATS`). Parity remains unmodeled: `samsung_tty.c`
itself defines two conflicting candidate parity-bit positions (a local
`#define S3C2410_UERSTAT_PARITY (0x1000)` shadows the generic
`S3C2443_UERSTAT_PARITY (1<<1)`), and since this driver never enables
parity (`apple_serial_line_control_supported` fails closed to
`NO_PARITY`), which position is authoritative is moot in practice.

`ULCON`/`UFCON`, corrected understanding: Linux's `s3c24xx_serial_set_
termios()` DOES program `ULCON` (word length/parity/stop bits) and `UFCON`
(FIFO reset/trigger) for the Apple S5L UART unconditionally -- so these
registers are real and working on this silicon; Mu's UEFI comment ("it
seems like LCON and FCON are not used on Apple platforms?") reflected only
that UEFI's console never needs anything but 8-N-1, not that the hardware
ignores the registers. This driver still deliberately does **not** program
`ULCON`/`UFCON` and still fails closed on any non-8-N-1 request -- not
because the registers are unverified anymore, but because implementing
full line-control programming was out of scope for this pass, and a fixed
divider-only `UBRDIV` program already produces exactly the 8-N-1 every
implementation (Linux included, by default) actually runs at.

## Settled: GSIV 1198 is NOT proven deliverable -- and the driver no longer depends on it

`\_SB.COM0`'s DSDT publishes its interrupt as the **raw physical AIC line,
1198, unaliased**. Asahi Linux's device tree uses that same raw number
directly (`interrupts = <AIC_IRQ 0 1198 IRQ_TYPE_LEVEL_HIGH>`) -- but that
does *not* mean 1198 is usable as a Windows GSIV: Linux's
`drivers/irqchip/irq-apple-aic.c` is a **native** AIC driver with its own
IRQ domain, so it never has to satisfy a GICv3-shaped ACPI/PnP interrupt
contract the way this project's Windows stack does.

This project's own `HalExtAppleInterruptController.c` documents that the
GICv3 carrier's registered SPI range is `[32, 1024)`, and architecturally
GICv3 SPI numbering caps at 1019 -- 1198 is outside both. The one place in
this repository that hit the identical problem, xHCI (physical AIC lines
1274/1292), was fixed by publishing **low GSIV aliases in the DSDT** (`37`,
`39` for XHC1/XHC2) translated to the real physical line by a CSRT ALI2
table, plus re-applying the native AIC mask after the AIC2/AIC3 handoff --
not by using the raw high line number:

```
// XHC1: "GSIV 37 is translated to physical AIC line 1274 by the AIC2 CSRT ALI2 table."
Interrupt(ResourceConsumer, Level, ActiveHigh, Exclusive) { 37 }
// XHC2: "GSIV 39 is translated to physical AIC line 1292 by the AIC2 CSRT ALI2 table."
Interrupt(ResourceConsumer, Level, ActiveHigh, Exclusive) { 39 }
```

Mu's own `DISP.asl` reached the identical conclusion independently for the
display driver, in its own words:

> Interrupts are deliberately absent for the first DCP bring-up: physical
> AIC lines 932-935/911 have not yet been proven as usable Windows GSIVs.
> The driver therefore selects bounded polling.

`\_SB.COM0`'s DSDT does **neither** of those two proven mitigations -- it
publishes the raw physical line 1198 directly, unlike xHCI's alias and
unlike DISP's deliberate omission. **Conclusion: GSIV 1198 should be
treated as presumptively undeliverable to a Windows driver until proven
otherwise on real hardware.**

**Recommendation for Mu (not applied here -- Mu's DSDT belongs to another
agent's tree):** give `\_SB.COM0` the same treatment as XHC1/XHC2 -- publish
a low GSIV alias (e.g. the next free low number after 39) translated to
physical AIC line 1198 via the same CSRT ALI2 mechanism, and confirm
`HalExtAppleInterruptController.c`'s native-mask-reapplication path (the
fix that made xHCI's alias actually work, not just accepted at enumeration
time) covers it. Until that lands, this driver does not depend on it.

**What this driver does about it:** `EvtDeviceD0Entry` always also arms a
periodic poll timer (`AppleSerialEvtRxPollTimer`, default every 20 ms,
`Parameters\RxPollIntervalMs`, 0 to disable) that runs the *exact same*
`AppleSerialDrainRxLocked()` drain path the ISR uses -- not a second
implementation to keep in sync. This is deliberately a hybrid, not a
switch: if GSIV 1198 does fire, the ISR services it at lower latency; if it
never fires, RX still works via polling. `IOCTL_SERIAL_GET_STATS`-adjacent
counters `PollTimerFires`/`PollTimerBytesReceived` vs.
`InterruptsHandled`/`BytesReceived` are the on-hardware signal for which
path is actually doing the work -- check them on the first real boot.

## What is implemented

- ACPI resource parsing (`EvtDevicePrepareHardware`): exactly one
  `CmResourceTypeMemory` descriptor (>= `0x1000` bytes) and one
  `CmResourceTypeInterrupt` descriptor, matching `\_SB.COM0`'s `_CRS`.
- UART bring-up (`EvtDeviceD0Entry`): programs `UBRDIV` for the current
  baud (default 115200), clears all sticky `UTRSTAT` bits (Linux
  `ALL_FLAGS`/`GENMASK(9,3)`), enables RX-interrupt mode via `UCON`
  (all three RX bits, see above), and arms the RX poll-fallback timer.
- TX: synchronous, polled (`UTRSTAT.TXBE`) -- a deliberate simplicity
  choice; see "Settled: UCON RX-interrupt semantics" above for why Linux's
  additional TX-interrupt path is not replicated here. Bounded per-byte
  poll budget (250 ms) is a driver-side safety cap, not a verified
  hardware timing constant.
- RX: **both** interrupt-driven and polled. `AppleSerialDrainRxLocked()`
  drains the hardware FIFO into a 4 KiB software ring buffer (reading
  `UERSTAT` per byte), and acknowledges (write-1-to-clear, Linux's exact
  group-ack behavior) the sticky `UTRSTAT` bits. The ISR calls this at
  DIRQL, *before returning* -- not deferred to the DPC -- so a
  level-triggered line is deasserted before HAL EOI whenever it does fire
  (see the source-level contract, "A level interrupt cannot wait for a passive
  poller"). The poll timer calls the identical function under an explicit
  `WdfInterruptAcquireLock`, every `RxPollIntervalMs`, regardless of
  whether the interrupt has ever fired -- see "GSIV 1198" above.
- The full `SERIAL_*` IOCTL surface: baud, line control (fails closed to
  anything but 8-N-1 -- a scope choice now, not an unverified-register
  concern; see above), timeouts, queue size, DTR/RTS (software-shadowed
  only -- **there are no modem lines on this UART**, stated honestly
  rather than faked), modem status (always reports no signals asserted),
  comm status, properties, chars, handshake/flow control (fails closed on
  any request for CTS/DSR/DCD/RTS hardware handshaking, accepts XON/XOFF
  software flow control), purge, immediate-char, stats (now including real
  `UERSTAT`-sourced framing/overrun/break counts), and device reset.
- A cancel-safe, single-outstanding pended blocking read. Ownership of
  "who may complete this request" among {data arrival via ISR/DPC/poll
  timer, total-timeout, cancel, D0-exit power-down} is arbitrated by a
  small pure state machine (`apple_serial_pending_read_arm`/`_take` in
  AppleSerialCore.c) that is host-tested directly -- see "Host tests"
  below for why this matters given WDF itself cannot run on macOS.
- COM-port publication: `GUID_DEVINTERFACE_COMPORT` device interface,
  `\DosDevices\COM1` symbolic link, `HKLM\HARDWARE\DEVICEMAP\SERIALCOMM`
  registration (removed on device-context cleanup). Port number comes
  from the INF's `PortName` AddReg value, with `COM1` as a documented
  fallback -- `\_SB.COM0` is the only UART this platform's ACPI publishes.

## What is unverified / incomplete (stated honestly)

- **GSIV 1198 deliverability is still not proven either way** -- this pass
  settled that it is *presumptively undeliverable* by analogy to xHCI's
  pre-fix failure mode and Mu's own DISP.asl precedent, and made the
  driver not depend on the answer (see above), but nobody has actually
  booted this driver on hardware yet to observe `PollTimerFires` vs.
  `InterruptsHandled`. That observation, not more source-reading, is what
  would finally settle it.
- **No per-character `ReadIntervalTimeout` gap timer.** A pending read
  completes as soon as *any* data arrives (up to the caller's buffer
  length) or the total-timeout/cancel fires -- not byte-for-byte
  serial.sys fidelity. Documented in `AppleSerial.h`/`AppleSerial.c`.
- **`IOCTL_SERIAL_WAIT_ON_MASK`, `SET_BREAK_ON/OFF`, `XOFF_COUNTER`** all
  fail closed with `STATUS_NOT_SUPPORTED`: no register evidence for break
  control in any source including Linux, and event-driven waiting needs
  its own pended-request machinery this driver does not implement.
- **Parity error detection.** Deliberately unmodeled -- see the UERSTAT
  section above; parity is never enabled, so this is inert rather than
  wrong, but it is a real gap if a future change enables parity.
- **The WDF plumbing around power-transition cancellation** (actual
  `WdfRequestUnmarkCancelable`/`WdfRequestComplete` calls in
  `EvtDeviceD0Exit`, the DPC, the poll timer, and the cancel routine) has
  no WDF runtime on macOS to exercise. What *is* verified by host tests is
  the pure ownership-arbitration logic those calls depend on
  (`apple_serial_pending_read_arm`/`_take` and its race coverage in
  `test_pending_read_fsm`) -- the WDF-specific completion mechanics
  layered on top remain execution-unverified.
- **TX-interrupt mode is not implemented**, even though Linux proves it
  works on real hardware -- a deliberate scope/simplicity choice, not an
  unverified-register concern (see above).
- **Never built with the real WDK/MSBuild toolchain or booted on
  hardware.** Cross-compiled and linked with clang-cl/lld-link against the
  pinned WDK only (see "Host + cross-build results" below).

## Provenance files (read, not modified, by this driver)

- `~/Developer/m1n1/src/uart_regs.h`, `~/Developer/m1n1/src/uart.c`,
  `~/Developer/m1n1/src/hv_vuart.c` (MIT).
- `~/Developer/Asahi/repos/linux-asahi` (GPL-2.0; sparse checkout --
  `drivers/tty/serial/samsung_tty.c` and `include/linux/serial_s3c.h`
  were read via `git show HEAD:<path>` rather than a materialized working
  tree, and `arch/arm64/boot/dts/apple/t602x-die0.dtsi` for the UART DT
  node and `drivers/irqchip/irq-apple-aic.c`'s existence/role).
- `~/Developer/mu-j414s-windows-unified/Platform/MacBookProEarly2023Pkg/AcpiTables/DSDT.asl`,
  `DBG2.aslc`, `DISP.asl` (the polling-fallback precedent).
- `drivers/AicHal/HalExtAppleInterruptController.c`
  (GSIV-to-AIC-line mapping and the xHCI alias/mask-reapplication fix
  history) -- read only; not modified, and not owned by this driver.

`drivers/AppleUart/` (a different driver, targeting `ACPI\NTAS0022` /
T6050's `/arm-io/uartN` + dockchannel variants) shares the same m1n1
provenance but is a separate, pre-existing scaffold owned by another
agent; nothing in that directory was read into this implementation beyond
confirming the register map matched independently.

## Host tests

```sh
tests/run-host-tests.sh
```

Strict warnings (`-Wall -Wextra -Wpedantic -Wconversion -Werror`) for
`AppleSerialCore.c`, repeated under Clang ASan/UBSan. Covers: register
offsets, the baud-divider identity (round-tripped across the standard PC
baud-rate ladder, plus the documented 115200/9600/750000/1500000/230400
cases and fail-closed zero-baud/clamp behavior), `UTRSTAT`/`UFSTAT`
decoding, the `UCON` RX-interrupt-mode builder (all three RX bits, TX
stays poll), the write-1-to-clear group-ack behavior (matching Linux's
exact RX-group/TX-group semantics), `UERSTAT` overrun/frame/break
decoding, line-control/handshake legality (8-N-1 and
no-hardware-handshake fail-closed checks), the generic ring buffer (FIFO
order, wraparound, full/empty, multi-byte pop), and the pending-read
ownership FSM -- including the exact D0Exit-vs-data-arrival and
cancel-vs-timeout races the real driver's `EvtDeviceD0Exit`/DPC/poll
timer/`EvtReadTimeout`/`EvtIoReadCancel` all depend on getting right
(`test_pending_read_fsm`).

The kernel-mode `AppleSerial.c`/`.h` glue itself is not host-tested (same
convention as every other driver in this repository, and WDF cannot run on
macOS) -- only cross-built and statically inspected. What *is* host-tested
is the pure logic that glue delegates every completion-ownership decision
to, which is where the actual correctness risk in a cancel-safe pended I/O
path lives.

## The m1n1 `hv_xfer` bulk channel (design note)

This driver hosts a second, unrelated feature: the Windows end of m1n1's
`hv_xfer` bulk host<->guest data channel. It shares the devnode and nothing
else -- it touches no UART register, no ring, no timer, and no interrupt.

### The problem it solves

Pushing a driver package to this machine over the vUART costs ~94 us **per
byte**, because `src/hv_vuart.c` is a trapping stage-2 hook and every byte is a
VM exit. Measured: 2.6-5.0 KB/s, and independent of the host baud rate. A
164 KB package takes 62 seconds, every iteration.

`hv_xfer` maps a window of ordinary DRAM into the guest as a *normal* stage-2
mapping (guest loads and stores never trap) plus one hooked 16 KiB doorbell
page. The guest writes one command word; that single trap parks the vCPU in
`hv_exc_proxy()` while the tethered Mac moves the whole window in one
`REQ_MEMWRITE`/`REQ_MEMREAD` over the existing proxy pipe. One VM exit per
window instead of one per byte. Measured on this J414s, three consecutive
`hv.xfer_selftest()` runs: **10.6 MB/s write, 23.3 MB/s read**.

The full hypervisor-side specification is `m1n1/docs/hv-bulk-xfer.md`; the ABI
is `m1n1/src/hv_xfer.h`.

### Where it lives, and why here

A kernel component is unavoidable: the doorbell is MMIO and the window is
guest-physical memory, and `\Device\PhysicalMemory` has been closed to user
mode since Server 2003 SP1. There is no user-mode-only version of this.

It is hosted in `AppleSerial.sys` rather than in a new driver because **a new
devnode costs a boot to validate on this project**, and `ACPI\APPL8900` already
binds, already starts, and is already proven on this hardware. Extending it
costs a driver update and a devnode restart instead.

It is **not** a WDF control device. The repository has no precedent for one,
and a control device in a PnP driver has a documented deletion-ordering hazard
against the last FDO. Instead the existing device object gets a second symbolic
link, `\DosDevices\AppleHvXfer`, so a client can `CreateFile("\\\\.\\AppleHvXfer")`
without knowing the COM number. `\\.\COM1` reaches the same device object and
the same IOCTLs. The device is not exclusive, so opening it does not disturb
whatever already holds the console.

Files: `AppleHvXferCore.{c,h}` (freestanding sequencer, host-tested),
`AppleHvXfer.c` (KMDF/HAL glue), `AppleHvXferIoctl.h` (user-mode ABI),
`ABG file transfer` (guest-side client).

### Discovery: the doorbell base is passed in, never persisted

The doc suggests reading the base from
`HKLM\SYSTEM\CurrentControlSet\Services\<svc>\Parameters\DoorbellBase`. **This
driver deliberately does not.**

An unmapped guest physical address does not read as all-ones on this platform.
`hv_pt_walk()` returns 0, `hv_handle_dabort()` returns false, and
`hv_exc_proxy(EXC_SYNC)` parks the vCPU in the hypervisor shell. There is no
way to make the first read of the doorbell safe from inside Windows.

The doorbell only exists on a boot where the operator ran m1n1 with
`NTASI_HV_XFER=1`. A registry value persists across *all* boots, so it would
silently re-arm that hazard on every later boot where the channel was not
enabled -- a driver that stalls the machine at start, on a machine whose
recovery path is the very console this driver serves.

So the base arrives only in `IOCTL_APPLE_HVXFER_ATTACH`, from an operator who
watched m1n1 print it this boot. Nothing in this module touches MMIO until then.
That is the entire safety interlock, and it is why there is no registry knob.

### Discovery: the window is guest-owned, via `CMD_SET_WINDOW`

The channel offers two windows. This driver uses the guest-owned one by
default and treats m1n1's own window as a fallback behind an explicit flag.

*Guest-owned (default).* `MmAllocateContiguousMemorySpecifyCacheNode(size, 0,
MAXLONGLONG, 0, MmCached, MM_ANY_NODE_OK)`, then `MmGetPhysicalAddress()`, then
`UWIN_LO/HI/SIZE` and `CMD_SET_WINDOW`. EL2 walks stage 2 for every 16 KiB page
and refuses anything not mapped, not contiguous, or not inside DRAM. The
allocation is over-sized by one 16 KiB page because Windows' granule is 4 KiB
and EL2's is 16 KiB, and the window is placed at the first 16 KiB-aligned
**physical** offset inside it -- aligning the virtual address instead would be
a silent bug, since VA and PA are congruent only modulo 4 KiB. The allocation
retries at halved sizes down to 64 KiB, because a 1 MiB physically contiguous
non-paged allocation is a real ask on a machine that has been up for a while
and a 256 KiB window still moves a 164 KB package in one command.

*Host-owned (`APPLE_HVXFER_ATTACH_F_HOST_WINDOW`, not default).* Read
`WIN_LO/HI/SIZE` and `MmMapIoSpaceEx(win, size, PAGE_READWRITE)` with no
`PAGE_NOCACHE`. That window is DRAM **deliberately absent from the guest's
firmware memory map** -- which is what makes it unclobberable, but also means
Windows has no PFN entry for it and the cache attribute of the resulting
mapping is not something the OS can reconcile with anything. Kept only as the
fallback if `FEAT_SET_WINDOW` or a contiguous allocation ever fails on
hardware.

`apple_hvxfer_set_window()` re-reads `WIN_LO/HI/SIZE` after the bind and treats
a mismatch as a refusal. Every later `GET`/`PUT` is aimed at whatever EL2 thinks
the window is, so a partial or shifted bind would transfer into memory this
driver does not own.

### Coherency: no explicit maintenance, and why that is correct

This is the decision that can corrupt data silently, so it is stated
explicitly.

m1n1 maps all DRAM Normal write-back at EL2 (`mmu_add_default_mappings`), and
`hv_map_hw()`'s stage-2 entry leaves the guest free to pick its own attributes.
There is no S2FWB, so for the combined stage-1/stage-2 attribute **the guest's
choice wins**.

`MmCached` on ARM64 is Normal write-back, inner-shareable. EL2 and the guest are
therefore coherent **in hardware** on the same inner-shareable domain, and no
cache maintenance is required on the guest side at all. EL2 additionally
performs `dsb sy` + `dc civac` over the touched range *after* every command
(`xfer_window_sync()`), which is lossless against a write-back guest mapping --
the two mechanisms agree rather than fight.

What *is* required is **ordering**, which coherency does not provide.
`apple_hvxfer_issue()` executes a `KeMemoryBarrier()` between the window stores
and the `CMD` store, and again between the `CMD` store and the loads that read
the result back. Without it the doorbell store could be observed before the
window stores it is meant to publish.

The failure mode this avoids: mapping the window `PAGE_NOCACHE`, or a
Device-memory mapping falling out of `MmMapIoSpaceEx` on non-PFN memory. Either
would leave the guest reading stale bytes with no error reported anywhere, and
on ARM64 a Device mapping additionally makes the bulk `RtlCopyMemory` on the
data path an alignment-fault risk. That is the whole reason the default window
is memory Windows itself allocated.

### Access widths: 32 bits, always

`handle_xfer()` in m1n1 returns false for any doorbell access that is not 4 or
8 bytes wide, that is unaligned, or that runs off the end of `NAME`. A hook
returning false ends in `hv_exc_proxy(EXC_SYNC)` -- the guest parks in the
hypervisor shell and the machine needs a human.

So the sequencer issues 32-bit `READ_REGISTER_ULONG`/`WRITE_REGISTER_ULONG` and
nothing else, including into `NAME`, which is written as 16 word stores rather
than the 64 byte stores the doc's example uses (also 48 fewer VM exits). The
host tests record the offset of every access the sequencer makes and assert the
properties m1n1 would fault on; `tests/run-host-tests.sh` additionally greps
`AppleHvXfer.c` for any sub-word register accessor and fails the build if one
appears.

### Blocking, IRQL and serialisation

The `CMD` store blocks for the whole host round trip -- tens of milliseconds
for a full window. m1n1 compensates `CNTVOFF_EL2` across the stall
(`hv_exc.c`), so Windows does not see the time pass, but the store still must
not happen at raised IRQL or under a spin lock.

The channel therefore has **its own queue**: `WdfIoQueueDispatchSequential` with
`ExecutionLevel = WdfExecutionLevelPassive`. Sequential is the serialisation --
the doorbell is one register file, and two threads interleaving `OFF`/`LEN`/`CMD`
would produce a transfer aimed at the wrong offset with no error anywhere.
Passive is a guarantee rather than a hope. The serial port's own default queue
is untouched: `AppleSerialEvtIoDeviceControl` forwards only the four
`IOCTL_APPLE_HVXFER_*` codes, with `WdfRequestForwardToIoQueue`. The queue is
power-managed so the framework drains and stops it before
`EvtDeviceReleaseHardware` runs, which is what makes the teardown order safe
without a lock.

### Failure modes

| Condition | Behaviour |
|---|---|
| No client ever calls `ATTACH` | Nothing happens. No MMIO, no allocation, no boot cost. This is the default state. |
| `WdfIoQueueCreate` or the symlink fails at `EvtDeviceAdd` | `AppleHvXferInit()` returns void, `Available` stays FALSE, the IOCTLs answer `STATUS_NOT_SUPPORTED`, **the UART starts normally**. |
| Doorbell base is 0 or not 16 KiB aligned | `STATUS_INVALID_PARAMETER`, no mapping attempted. |
| Doorbell reads all-ones | `PROBE_ABSENT`, unmapped, `STATUS_DEVICE_CONFIGURATION_ERROR`. The observed `Id` is still reported. |
| Wrong-but-mapped base | `PROBE_BAD_ID` with the decoded `Id` in the reply. The probe is read-only, so another emulated device is not disturbed. |
| `VERSION != 1` | Refused. A version bump can move a register and the failure mode of guessing is silent corruption of real DRAM. |
| Host lacks `FEAT_SET_WINDOW` | `STATUS_NOT_SUPPORTED`; retry with `-HostWindow`. |
| Contiguous allocation fails | Retried at halved sizes to 64 KiB, then `STATUS_INSUFFICIENT_RESOURCES`. |
| `SET_WINDOW` refused, or bound elsewhere | Buffer freed, doorbell unmapped, `STATUS_DEVICE_CONFIGURATION_ERROR`; EL2 status in `LastStatus`. |
| A command fails at runtime | Negative `Status` in the completion. Nothing is left inconsistent; the next `OPEN` resets the stream. |
| Guest crashes mid-transfer | Host leaves a visible `<name>.part`, never a truncated file that looks complete. Reopening the tag drops the stale stream, so a retry just works. |
| Device removed / driver unloaded | `EvtDeviceReleaseHardware` issues `RESET_WINDOW` **before** freeing the buffer, so EL2 never keeps a pointer into memory Windows has reused. |
| **Operator attaches on a boot where m1n1 did not map the doorbell** | **The vCPU parks in the hypervisor shell.** Unavoidable and unmitigable from inside Windows; the interlock is that the base must be supplied explicitly, per session. |

The vUART path is untouched throughout. If anything above fails, the console
and the existing push path work exactly as before.

### What is *not* in the kernel, deliberately

The driver owns the two things user mode cannot do -- an MMIO mapping and a
contiguous cached buffer with a known physical address -- and nothing else. It
does no file I/O. `ZwCreateFile`/`ZwWriteFile` would remove
`ABG file transfer` entirely, but file naming, retries, hashing and
unpacking are exactly the parts that will be iterated on, and a bug in an
iterated part should be a failed command rather than a bugcheck.

`CMD_SET_WINDOW` and `CMD_RESET_WINDOW` are also not reachable from user mode:
they change which physical range EL2 will DMA into, and this driver's own
bookkeeping is the only thing that knows which buffer it owns.

### Host tests

`tests/AppleHvXferCoreTests.c` is mostly a **simulator of the other end**:
`sim_read_reg`/`sim_write_reg`/`sim_execute` are transcribed from
`m1n1/src/hv_xfer.c` and `sim_host_*` from
`proxyclient/m1n1/hv/xfer.py`, including the parts that refuse things. The
sequencer is then driven against it for a 300 KB multi-chunk `GET` and a 200 KB
`PUT` and every byte is compared -- because the expensive failure here is not a
crash, it is a driver package that arrives with its bytes in the wrong place and
then gets installed. A test that only checked return codes would not catch a
window-offset bug.

`tests/check-hvxfer-abi-parity.py` re-derives all 40 ABI constants, both
feature bits and the window cap from m1n1's own `src/hv_xfer.h` and
`src/hv_xfer.c` and fails on any drift. It is skipped, not failed, when that
tree is absent.

### Live bring-up sequence (smallest first step first)

Preconditions, both of which are easy to get wrong:

* **The boot profile must pin an m1n1 that actually contains `hv_xfer`.**
  `ntasi-hw-tools/boot-xfer-test.sh` already exports `NTASI_HV_XFER=1`, but its
  m1n1 pin is `5e6a9067` -- which is the *parent* of `f517d363`, the commit that
  adds `src/hv_xfer.c`. With that pin `hv.attach_xfer()` does not exist, the
  module's `try` catches it, and the boot proceeds silently without a channel.
  Move the pin (and the manifest) to `f517d363` or later.
* Optionally set `M1N1_HV_XFER_BASE` so the doorbell address is stable across
  boots. It is not required -- the address is passed to the driver per session
  anyway -- but it makes the value predictable instead of re-derived by
  `alloc_mmio_base()`.

Then, in order. Each step is independently observable and none of them depends
on the next one working.

**0. No guest involvement at all.** Boot with `NTASI_HV_XFER=1`, stop at the
hypervisor shell, run `hv.xfer_selftest()`. This drives exactly the transport a
`GET`/`PUT` uses and touches no guest state. Already done on this machine:
10.6 MB/s write, 23.3 MB/s read, verified. Note the doorbell address it prints
-- everything below needs it.

**1. Install the driver, restart the devnode, confirm nothing changed.**
`AppleSerial.sys` 0.2.0.0 installs like any other update. The channel is inert:
no MMIO, no allocation, no new devnode. `\\.\COM1` must still work exactly as
before. If it does not, stop -- nothing below is worth doing.

**2. First MMIO contact. No command executes.**

```
Invoke-HvXfer.ps1 probe -DoorbellBase 0x204000000
```

Expected: `id=0x46585648 version=1 features=0x2 pagesize=0x4000
window=0x...+1048576`. `features` bit 1 is `SET_WINDOW`; bit 0 (`HOST`) is
still clear because no command has run. This maps the doorbell and reads six
read-only registers. **This is the step that hangs the machine if the doorbell
was not mapped this boot** -- it is deliberately the first thing that can, and
it is deliberately not something any other code path can trigger.

**3. First host round trip.**

```
Invoke-HvXfer.ps1 attach -DoorbellBase 0x204000000
Invoke-HvXfer.ps1 ping
```

`attach` allocates the contiguous window and binds it with `SET_WINDOW`; watch
m1n1 print `hv_xfer: window bound to guest buffer 0x... (phys 0x...) +0x100000`
and check that the physical address matches the `window=` the client reports.
`ping` should answer `host protocol version 1`, and `info` should now show
`features=0x3` -- bit 0 set means a host answered.

**4. A real transfer, small.** On the Mac, at the HV shell:
`hv.xfer_dev.publish(b"probe.txt", b"hello")`. On the guest:

```
Invoke-HvXfer.ps1 get -Name probe.txt -Path C:\NTASI\probe.txt
```

**5. A real driver package.** Publish it from the boot profile with
`NTASI_HV_XFER_PUBLISH=/path/to/AppleSerial.sys:/path/to/AppleSerial.inf`, then
one `get` per file. Compare hashes against the Mac's `SHA256SUMS.txt` -- the
one thing worth verifying by hand the first time, because a window-offset bug
would produce a file of exactly the right length.

**6. The other direction.** `Invoke-HvXfer.ps1 put -Path C:\Windows\INF\setupapi.dev.log`
lands in `~/ntasi-inbox` on the Mac. Note that only `CLOSE` commits it there; a
`.part` left behind means the guest died mid-transfer.

If any step fails, `Invoke-HvXfer.ps1 info` reports the EL2 status of the last
command, both device counters, and the driver's own reject count -- which
distinguishes "the host declined" from "this driver never issued it".
