# Apple lid angle sensor (KMDF + VHF HID sensor)

An ARM64 KMDF driver for the J414s (MacBook Pro 14" M2 Pro / T6020) hinge-angle
sensor, plus two host-tested portable cores. It brings up the AOP
(Always-On Processor), binds the EPIC service that announces itself as `las`,
and republishes its samples as a Windows HID hinge-angle sensor through VHF.

```
  AOP coprocessor (ASC 0x2a6400000, SRAM 0x2a6c00000)
      | RTKit over the ASC mailbox (ASC + 0x8000)
      v
  AFK endpoints 0x20..0x2e, one shared DMA ring pair each
      | 16-byte queue entry (" POI" / " POA") + 0x28-byte EPIC header
      v
  EPIC REPORT / FAKEHID (category 0x00, subtype 0xc4) on the "las" channel
      | payload[1] -> degrees (ASSUMED, see below)
      v
  AppleLidAngleCore  ->  AppleLidAngleHidCore  ->  VHF  ->  hidclass
      v
  Windows.Devices.Sensors.HingeAngleSensor
```

**Status: host-tested, cross-compiled, and NOT hardware-proven.** Every portable
core passes under `-Werror` and under clang ASan/UBSan; `build-macos.sh`
produces an ARM64 `AppleLidAngle.sys` that links KMDF and vhfkm. **No line of
`AppleLidAngleHw.c` has ever executed**, and the device it binds is not
published by any firmware build yet. The AOP has never been talked to from
Windows on this machine at all — `../AppleAopAudio/README.md` reached the same
boundary and stopped there.

---

## 1. What the sensor actually is, and how that was established

Everything in this section is host-side evidence. No hardware was measured.

### It is not on either HID transport this repo already has

`../AppleMtpHid` (the MTP/DockChannel transport, `ACPI\NTAS0050`) enumerates a
closed set of named interfaces, and the whole set is in one table:

```
AppleMtpProtocol.c:554-557
    { "multi-touch", 11U, AppleMtpInterfaceMultiTouch },
    { "keyboard",     8U, AppleMtpInterfaceKeyboard },
    { "stm",          3U, AppleMtpInterfaceStm },
    { "actuator",     8U, AppleMtpInterfaceActuator },
```

There is nothing lid- or hinge-shaped in it, and that table is a faithful port
of Asahi's `dockchannel-hid.c`. `../AppleSpiHid` is the M1 Pro SPI topology,
which J414s does not have at all.

### It is an EPIC service on the AOP

At Asahi `linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd`:

- `drivers/iio/common/aop_sensors/aop_las.rs` — "Apple AOP lid angle sensor
  driver", `compatible = "apple,aop-las"`, registers an `IIO_ANGL` channel and
  subscribes with `AOP::add_fakehid_listener()`.
- `drivers/soc/apple/aop.rs:722-744` — `register_service()` maps the EPIC
  service-announcement name `b"las"` to that child. The only other names it
  recognises are `b"aop-audio"` and `b"als"`; everything else is dropped.
- `drivers/soc/apple/aop.rs:412-413` — samples arrive as EPIC category
  `REPORT` (0x00) / subtype `FAKEHID_REPORT` (0xc4).
- `arch/arm64/boot/dts/apple/t602x-die0.dtsi:441-443` —
  `las { compatible = "apple,t6020-aop-las", "apple,aop-las"; };` as a child of
  `aop@2a6c00000`. **T6020 is the J414s SoC.**
- `arch/arm64/boot/dts/apple/t602x-j414-j416.dtsi:18` includes
  `t600x-j314-j316.dtsi`, whose lines 588-602 set `&aop_mbox`, `&aop_dart`,
  `&aop_admac` and `&aop` to `"okay"`. The `las` child carries no `status` of
  its own, so it is enabled with its parent. **The AOP and its lid angle
  service are enabled on this exact machine in Asahi's device tree.**

The AOP block addresses themselves are already VERIFIED against this project's
pinned live-ADT capture (sha256 `93d96b4a…`) by `../AppleAopAudio`.

### There is no ADT node to find, and that is not a gap

The `las` node in Asahi's DT has no `reg`, no `interrupts` and no properties at
all. The service is **discovered at run time, by name, out of an EPIC service
announcement**. Asking "what does the ADT say about the lid angle sensor" has
no answer, because the ADT does not describe it — the AOP's firmware announces
it. That is why the driver matches on the string and why `las_endpoint` and
`las_channel` are the two most load-bearing fields in its telemetry.

### The decode

`aop.rs:377-381` reads `qeh.size` bytes past the 16-byte queue-entry header,
then splits exactly `sizeof(EPICHeader) == 0x28` bytes off the front. What
remains is the slice that reaches `MessageProcessor::process()`. For LAS that
function is one line (`aop_las.rs:20-24`):

```rust
fn process(&self, message: &[u8]) -> u32 { message[1] as u32 }
```

So the angle is **the single unsigned byte at offset 1 of the EPIC payload of a
fakehid report on the `las` channel**. Offset 0 is a report-ID byte that Linux
never reads; this driver records it (`first_report_kind`) because a byte nobody
has ever looked at is exactly what one hardware session should capture. The
sibling ALS report begins the same way, with `0xec` (m1n1
`proxyclient/m1n1/fw/aop/ipc.py:173-189`, whose field widths sum to `0x1d`,
matching `aop_als.rs:21`'s `LUX_OFFSET_CT720`).

### Nothing has to be sent to start it

`aop_las.rs`'s entire `probe()` registers a listener and returns — there is no
`epic_call` anywhere in the file. Compare `aop_als.rs`, which must fetch the
sensor model (`GetProperty` 0xf), upload `apple/aop-als-cal.bin` and set a
200 ms interval before the ambient light sensor says anything. Once the AFK
endpoint is RUNNING the AOP pushes lid-angle reports unsolicited.

This driver therefore **issues no EPIC calls at all**. The AFK TX path exists
only for the handshake (INIT, GETBUF_ACK, START); after an endpoint reaches
RUNNING nothing is ever written to it again. That is deliberate and
load-bearing: this driver cannot reconfigure or power down a coprocessor that
the microphone array and the ambient light sensor also live on.

### THE UNIT IS AN ASSUMPTION

Asahi registers the channel as `IIO_ANGL` with `info_mask =
IIO_CHAN_INFO_RAW` and publishes **no scale attribute** (`aop_las.rs:50-56`).
Under IIO's own rules a RAW channel with no scale carries no declared unit. So
upstream does **not** establish that the byte is degrees. It establishes that
it is a `u8` that tracks the hinge.

One byte spanning a hinge that opens to roughly 130 degrees is degrees to a
near certainty, and that is the shipped default — but it is a hypothesis, and
it is isolated in exactly one place so that it can be corrected without a
rebuild:

```
angle_centidegrees = raw * ScaleNumerator / ScaleDenominator + ScaleOffsetCentidegrees
```

shipped as `100 / 1 + 0`. **One hardware session settles it**: open the lid to
its stop, close it, and read `observed_raw_min` / `observed_raw_max` out of the
telemetry record. A span of roughly `0..130` means the byte is degrees. A span
of `0..255` means it is a fraction of full scale and the correction is
`ScaleNumerator = 18000, ScaleDenominator = 255`.

---

## 2. Why a HID sensor rather than a bespoke driver

The AOP hands out no HID report descriptor — its fakehid report is two useful
bytes with no self-description — so unlike `../AppleMtpHid`'s keyboard endpoint
there is no device-provided descriptor to forward. The descriptor has to be
authored either way. Given that, the choice is between a bespoke KMDF driver
with a private IOCTL and a synthetic HID sensor collection, and the pinned SDK
settles it:

| Definition | Location |
|---|---|
| `HID_USAGE_SENSORS_OTHER_HINGE_ANGLE` = `0x00E4` | `Include/10.0.26100.0/shared/hidusage.h:2176` |
| `HID_USAGE_SENSORS_DATA_FIELD_HINGE_ANGLE` = `0x05E1` | `hidusage.h:2501` |
| `GUID_SensorType_HingeAngle` | `Include/10.0.26100.0/shared/sensorsdef.h:110` |
| `PKEY_SensorData_HingeAngle` | `sensorsdef.h:437-438` |

Windows already knows what a hinge angle sensor is, already has a sensor-type
GUID and a data-field property key for it, and already binds HID collections on
usage page `0x20` through its in-box HID sensor class extension. A bespoke
driver would reach exactly one consumer: itself. This collection reaches
`Windows.Devices.Sensors.HingeAngleSensor` and every caller of the Sensor API
with no further code.

VHF is used because it is this repository's **only** HID exposure mechanism —
there is no HIDCLASS miniport anywhere in the tree, and this driver does not
introduce one.

---

## 3. THIS DRIVER AND `AppleAopAudio` ARE MUTUALLY EXCLUSIVE

`ACPI\NTAS0081` (`../AppleAopAudio`, the internal microphone array) and
`ACPI\NTAS0082` (this driver) describe **the same coprocessor, the same ASC
mailbox and the same SRAM aperture**. Exactly one may be published per firmware
build. Two drivers each running an RTKit handshake against one mailbox will
corrupt each other's message sequence and neither will come up.

This is the same constraint `../AppleSmc` (`NTAS0032`) and `../AppleSmcGpio`
(`NTAS0052`) already have, and the same cause: one mailbox, one owner.

### The AOP wants a bus driver

The real fix is an AOP bus driver that owns the coprocessor once and enumerates
one PDO per EPIC service — which is exactly what `aop.rs` is. Its
`register_service()` creates a child platform device per announced name, and
`add_fakehid_listener()` is a per-(endpoint, channel) subscription table.

Building that means changing `../AppleAopAudio`, which this driver deliberately
does not do. It is the single largest thing standing between this repository
and a machine that has a microphone, a lid angle sensor and an ambient light
sensor at the same time. Until it exists, this driver borrows
`../AppleAopAudio`'s three cores read-only and duplicates its coprocessor
bring-up rather than sharing a running instance.

---

## 4. What is in this directory

### Host-tested cores (no MMIO, no WDK, no allocation)

| File | What it models |
|---|---|
| `AppleLidAngleCore.{c,h}` | The `las` service-name match, the fakehid payload decode, the parameterised raw→centidegree map with its fail-closed validation, and the whole publishing policy (sensor state, reporting state, power state, change threshold, report interval, and the observation counters the telemetry reports) |
| `AppleLidAngleHidCore.{c,h}` | The 303-byte HID hinge-angle sensor report descriptor, the 5-byte input report, the 15-byte feature report, and the all-or-nothing feature applier |

### Borrowed unchanged, compiled straight in

`../AppleAopAudio/AppleAopAudioCore.c` (EPIC header + service announce + FourCC
codec), `../AppleAopAudio/AppleAopAfkCore.c` (the AOP-flavour AFK ring
transport), `../AppleAopAudio/AppleAopBootCore.c` (bootargs walk + the
ATTACH/COLD/REFUSE decision), `../AppleRtkit/AppleAscCore.c` and
`../AppleRtkit/AppleRtkitCore.c`. **None is modified.** This is the established
pattern — `AppleAopAudio` compiles `../AppleRtkit/AppleAscCore.c` and
`AppleMcaAudio` compiles `../AppleI2c/AppleI2cCore.c` the same way.

`../AppleRtkit/AppleRtkitRuntimeCore.c` is deliberately **not** used: it
discards every EPMAP bit for an endpoint at or above `0x20`, and the AOP
publishes its entire AFK block there.

### The driver

| File | What it does |
|---|---|
| `AppleLidAngle.{c,h}` | KMDF plumbing: `DriverEntry`, PnP, the resource contract, the registry parameters, and the REG_BINARY start telemetry |
| `AppleLidAngleHw.c` | The part that cannot be host-tested: MMIO, the boot decision, the RTKit handshake, AFK bring-up, the EPIC RX drain, and VHF |
| `AppleLidAngleTelemetry.h` | The telemetry ABI: **v2, 512 bytes**, `_Static_assert` on the size and on all 47 offsets |
| `AppleLidAngleTelemetry.layout.json` | Machine-readable mirror, cross-checked against the header by `tests/run-host-tests.sh` |
| `AppleLidAngle.inx` | `Class = System`, `ACPI\NTAS0082`, KMDF 1.33, `vhf` as a lower filter |
| `build-macos.sh` | clang-cl + lld-link against the pinned WDK, linking `vhfkm.lib` |

---

## 5. Design decisions worth arguing with

### The device starts even when the coprocessor does not answer

Only one failure is fatal to the start: a `_CRS` that does not match the
declared resource contract, because that means the SSDT and this driver
disagree about which memory this is, and bring-up's first act on window 0 is to
write `CPU_RUN`.

Everything else — a refused boot plan, a silent RTKit, no AFK endpoint, no
`las` announcement — leaves the device started and serving telemetry. A failed
start gives the operator one bit and destroys the context that would explain
it. A started device with a record gives them the five boot measurements, the
RTKit status, the endpoint census, the service census and the raw sample range.
**The absence of the success marker is what says the sensor never worked.**

### No interrupt, on purpose

The AOP's AIC lines are 613-616 (mailbox), 628 (DART) and 631 (ADMAC). All are
below 1019, so they would be legal GSIVs under the GIC carrier with no CSRT
`ALI2` alias. None is connected. The handshake polls the ASC mailbox with hard
poll-count ceilings, and the RX rings are drained by a 50 ms WDF timer.

A lid angle is not a latency-critical signal. Unlike `AppleAopAudio`'s capture
ring, there is no real cost to paying for evidence with latency here.

### `aop_dart` is inspected, never programmed

The shared AFK buffer is DMA'd by the coprocessor through `aop_dart` stream 0.
The driver reads `PARAMS1`/`PARAMS4` and stream 0's `TCR` and refuses to
publish a buffer unless the stream is in bypass — if it is translating, the
physical address handed to `GETBUF_ACK` is not what the AOP will dereference,
and the failure mode is silent corruption of somebody else's memory. Identical
reasoning to `../AppleAopAudio`; T8110 TCR bits from m1n1 `src/dart.c` (MIT).

### The service is matched by name, never by endpoint number

m1n1's own two endpoint tables disagree about endpoint `0x24` —
`proxyclient/m1n1/fw/aop/client.py:13` calls it ALS,
`proxyclient/hv/trace_aop.py:231` calls it LAS — and `0x23` is missing from
both. That is precisely why `aop.rs` scans `0x20..0x2e` and keys off the
announcement string, and why `tests/run-host-tests.sh` has a source guard that
fails the build if `AppleLidAngleHw.c` ever compares an endpoint against a
literal.

This is a **live, unresolved contradiction in m1n1's own tree**, not a
historical one. Both files are present at m1n1 `c26d663a`:

| File | Line | Says endpoint `0x24` is |
|---|---|---|
| `proxyclient/m1n1/fw/aop/client.py` | 13 | `AOPALSEndpoint` — the ambient light sensor |
| `proxyclient/hv/trace_aop.py` | 231 | `LASEp` — the lid angle sensor |

Every other endpoint agrees between the two tables (`0x20` SPUApp, `0x21`
Accel, `0x22` Gyro, `0x25` Wakehint, `0x26` UNK26, `0x27` Audio, `0x28`
VoiceTrigger), and **`0x23` is absent from both**. This repository does not own
m1n1 and has not changed it. Whoever runs the first AOP boot should resolve the
question **from the announcement**, which is authoritative, and record the
answer in `las_endpoint` — not by trusting either file.

The channel comes from the **announce body**, not the queue-entry header
(`aop.rs:401`; m1n1 `epic.py:355` carries an explicit comment that "aop uses
channel parsed from prop, not from header"). Getting that wrong binds a
listener that never fires.

### The coprocessor is never stopped, and SHUTDOWN is never sent

`AppleLidAngleTearDown` frees only what this driver allocated. Halting the AOP
would take the microphone array and the ambient light sensor down with it, and
neither belongs to this driver. AFK `SHUTDOWN` is also not sent: a shutdown the
coprocessor acknowledges after the buffer is freed would have it write into
memory the kernel has reclaimed. The cost is one stale ring in AOP SRAM until
the next INIT resets it.

### Both publishing filters ship disarmed

`ReportIntervalMs` and `ChangeSensitivityCentidegrees` both default to `0`. The
two gates are **AND, not OR** — clearing the change threshold does not bypass
the interval — so arming the interval would delay a lid being slammed shut.
`tests/run-host-tests.sh` asserts that conjunctive behaviour, because an
earlier revision of `AppleLidAngleCore.h` claimed the opposite and was wrong.

---

## 6. Build and tests

```sh
sh drivers/AppleLidAngle/tests/run-host-tests.sh
# or
tools/driver test lid-angle
```

Runs three suites (core policy, HID collection, telemetry ABI) under `cc` and
again under clang ASan/UBSan, then four source guards over `AppleLidAngleHw.c`
and `AppleLidAngle.c`, then a cross-check of `AppleLidAngleTelemetry.layout.json`
against `AppleLidAngleTelemetry.h`.

```sh
AURORA_ASAHI_WORKSPACE=<toolchain workspace> drivers/AppleLidAngle/build-macos.sh
# or
tools/driver build lid-angle
```

Produces `build/apple-lid-angle/AppleLidAngle.{sys,pdb,inf}` plus
`SHA256SUMS.txt`. The build asserts ARM64, a `WDFLDR.SYS` import, and — because
`vhfkm.lib` is a *static* library that never appears in the import table — the
presence of vhfkm's own `VHFK` pool tag in the image. The Visual Studio/WDK
equivalent is `AppleLidAngle.vcxproj`.

---

## 7. Hardware-session checklist (nothing below is provable offline)

The device is **not published by any firmware build**. Before any of this,
`integration/hardware/m2-pro/lid-angle/LIDA.asl` has to reach the SSDT set Mu
loads. It is a self-contained `DefinitionBlock` and compiles clean under `iasl`
(0 errors, 0 warnings). It publishes `ACPI\NTAS0082` with three memory windows
in a fixed order — ASC, SRAM, DART — which the driver validates and refuses to
start without. **It must not be published in the same build as `\_SB.AOPA`.**

Then, in order:

1. **Set `BootPolicy = 3` (PROBE_ONLY) for the very first boot.** The driver
   takes five reads of the AOP and writes nothing at all. Read
   `cpu_control`, `mbox_i2a_control`, `bootargs_offset`, `bootargs_length` and
   `boot_decision` out of the record. `cpu_control & 0x10` answers the question
   `../AppleAopAudio/README.md` could not: **is the AOP already running when
   Windows starts?**
2. **Set `BootPolicy = 0` (AUTO) and boot again.** `rtkit_status` is the first
   RTKit result ever taken against this coprocessor from Windows.
3. `endpoints_present` / `endpoints_started` — did any AFK endpoint reach
   RUNNING?
4. `services_announced` — is the AOP announcing EPIC services at all? A
   non-zero count with `las_endpoint == 0` means the AOP works but this machine
   has no lid angle service, which would contradict Asahi's device tree and
   would be a genuinely important negative result.
4a. **`announced_names` (offset 192) — WHAT services does this firmware
   announce?** 16 slots of 20 raw wire bytes each, NUL-padded and *not*
   NUL-terminated, deduplicated, in first-seen order. Expected to contain some
   subset of `aop-audio`, `las`, `als`; anything else is a genuinely new
   finding about this machine. This is the single input deciding whether the
   AOP bus driver is worth building — see `../AppleAopBus/README.md`. Check
   `announced_names_dropped` (188) is zero, or the table was too small.
5. `las_endpoint` / `las_channel` — the first authoritative answer to which
   endpoint carries LAS on this machine, settling m1n1's internal contradiction.
6. `first_report_kind` — the report-ID byte nobody upstream reads.
7. **Open the lid to its stop, close it, then read `observed_raw_min` and
   `observed_raw_max`.** This settles the unit question. See section 1.
8. Only then: does `Windows.Devices.Sensors.HingeAngleSensor.GetDefault()`
   return a sensor, and does its `AngleInDegrees` track the hinge?

### Reading the answer without a kernel debugger

```
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4D36E97D-E325-11CE-BFC1-08002BE10318}" /s /v AppleLidAngleStartTelemetryV1
```

512 bytes, little-endian, decoded by `AppleLidAngleTelemetry.layout.json`.
Signature `ALAT` at offset 64; success marker `LIDA` at offset 84. **A zero
success marker is evidence, not a missing field**: it says no lid angle sample
ever reached this driver.

---

## 8. VERIFIED / ASSUMED

**VERIFIED** (Asahi sources, m1n1, the pinned WDK/SDK, or this repo's own
pinned live-ADT capture, all cited above)

- the sensor is an AOP EPIC service named `las`, not an MTP or SPI HID
  interface;
- the AOP and its `las` child are enabled on J414s in Asahi's device tree;
- the angle is the `u8` at offset 1 of the post-EPIC-header payload of a
  category-`0x00`/subtype-`0xc4` report;
- nothing must be sent to start reporting;
- the AFK/EPIC framing, the 0x28-byte EPIC header, the 44-byte service
  announce, the queue magics, the ring geometry and the bootargs layout (all
  reused from `../AppleAopAudio`'s host-tested cores);
- the AOP block addresses, sizes and AIC lines;
- the Windows hinge-angle HID and sensor contract.

**ASSUMED** (reasonable, unconfirmed, and each is a place this can fail)

- **that the angle byte is degrees.** See section 1;
- that the AOP is already running under m1n1 + Mu, so ATTACH is the path taken;
- that `aop_dart` stream 0 is left in bypass by the boot chain, as the USB
  DARTs are. If it is not, no shared buffer is published and the sensor does
  not arm;
- that answering the RTKit log endpoints' buffer requests with a zero payload
  is accepted (this is what m1n1 does when it does not want the log);
- that the `las` service announces itself without being asked, on some endpoint
  in `0x20..0x2e`;
- that a 50 ms drain is fast enough that no ring overruns between ticks;
- that Microsoft's in-box HID sensor class extension binds usage `0x20:0x00E4`
  on this Windows 11 ARM64 build.

**UNTESTED ON HARDWARE: all of it.** Nothing in `AppleLidAngleHw.c` has
executed, and the ACPI device it binds does not yet exist in any firmware
build.

---

## 9. Provenance

- Asahi `linux-asahi` at pinned commit
  `030248d39b401c94695c9f7df2fed630d35120cd` (GPL-2.0-only OR MIT):
  `drivers/iio/common/aop_sensors/aop_las.rs`,
  `drivers/iio/common/aop_sensors/aop_als.rs`,
  `rust/kernel/iio/common/aop_sensors.rs`,
  `rust/kernel/soc/apple/aop.rs`, `drivers/soc/apple/aop.rs`,
  `arch/arm64/boot/dts/apple/t602x-die0.dtsi`,
  `arch/arm64/boot/dts/apple/t602x-j414-j416.dtsi`,
  `arch/arm64/boot/dts/apple/t600x-j314-j316.dtsi`.
- m1n1 `proxyclient/m1n1/fw/afk/{rbep,epic}.py`,
  `proxyclient/m1n1/fw/aop/{base,client,ipc}.py`,
  `proxyclient/hv/trace_aop.py` (MIT) — the AFK/EPIC reference this project
  pins protocol work to, and the source of the endpoint-table contradiction
  that makes name matching mandatory.
- Windows SDK/WDK 10.0.26100.0: `Include/shared/hidusage.h`,
  `Include/shared/sensorsdef.h`, `Include/shared/vhf.h` — the hinge-angle
  usages, the sensor-type GUID and the VHF contract.
- This repository: `../AppleAopAudio` (the AOP boot decision, AFK and EPIC
  cores, and the `_CRS` window order), `../AppleRtkit` (ASC transport and RTKit
  codec), `../AppleMtpHid` (the VHF child pattern), `../AppleSmcGpio` (the
  REG_BINARY telemetry shape), `../AppleDart` (T8110 register offsets only).

No Rust source was copied. Only wire formats, register offsets, magic constants
and documented behaviour are reproduced — see `LICENSES.md`.
