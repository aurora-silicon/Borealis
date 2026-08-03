# Apple DCP Display Coprocessor Driver

ARM64 KMDF scaffold for the T6050 (Mac17,9, M5 Pro) DCP display coprocessor,
`ACPI\NTAS0020`, Display class, plus the portable V13.5 DCP support used by
the J414s (M2 Pro) `AppleDisplay` driver. The standalone KMDF glue remains a
scaffold, but the shared codecs and runtime are wired into the Display
driver's opt-in DCP takeover path. Aurora Silicon-owned symbols in these
modules use the `ASI_`/`asi_` namespace; the `ACPI\NTAS0020` string is kept
unchanged because it is a firmware hardware identifier.

DCP exposes three separate protocol endpoints, each modeled here as its own
portable, host-tested module, all riding on the shared RTKit mailbox codec
and AFK/EPIC ring-framing codec in [`drivers/AppleRtkit/`](../AppleRtkit/):

- **`AppleDcpDcpepCore.c`/`.h`** — classic `dcpep`, the full IOMFB
  shared-memory RPC endpoint (RTKit application endpoint `0x37`) used for
  modesetting, brightness, and GPU-composited swaps. The J414s path also
  packs the macOS 13.5/V13.5 A407 `swap_start` and A408 `swap_submit_dcp`
  payloads, including Asahi's three timestamp fields for 120 Hz.
- **`AppleDcpDcpepRuntimeCore.c`/`.h`** — bounded synchronous dcpep shared-
  memory runtime, including SetShmem/InitComplete and command ACK handling.
- **`AppleDcpIbootPolicyCore.c`/`.h`** — J414s 120 Hz timing selection with a
  60 Hz fallback for non-native or dcpep-unavailable paths.
- **`AppleDcpDptxCore.c`/`.h`** — `dptx-port`, the remote-port endpoint
  (AFK/EPIC application endpoint `0x2a`) that drives external
  DisplayPort/HDMI over Type-C.
- **`AppleDcpIbootCore.c`/`.h`** — `iboot`, the boot-time swap interface
  (AFK/EPIC application endpoint `0x23`) — the smallest viable "get pixels
  on screen" path: power the panel, pick a timing/color mode, hand DCP a
  single-plane framebuffer surface.

All three are ported from the MIT-licensed m1n1 driver tree (`dcpep` from
the MIT-only Python proxyclient tooling since it has no C implementation
anywhere in m1n1; `dptx-port` and `iboot` from `repos/m1n1/src/dcp/`, used
here under their MIT license arm). Each is a pure field-packing codec with
no MMIO/UEFI/WDK dependency, and none of the three depends on the other two,
or on `apple-afk-core`/`apple-rtkit-core`'s headers — they only
produce/consume the bytes that would ride inside an AFK/EPIC or RTKit
message.

## What's modeled (condensed — see each seam's own upstream README for the
full byte-level detail)

- **dcpep**: the 64-bit message word and all three `TYPE`s (`SetShmem`,
  `InitComplete`, `Msg`); the `CallContext` enum and six-channel
  (0x8000-byte each, inside a 0x100000-byte shared region) geometry; the
  12-byte call/callback header and the `data_size`/`stride` arithmetic;
  inline (not out-of-line) argument passing, unlike AFK/EPIC's `epic_cmd`
  descriptor; the Rx dispatch table including its least-obvious wrinkle — an
  unsolicited `OOBCMD` callback is read from the **`OOBCB`** channel buffer,
  not the buffer `OOBCMD`'s own `channel_base` would suggest; the `A###`/
  `D###` tag namespace; and four pinned methods (`A000 late_init_signal`,
  `D000 did_boot_signal`, `A407 swap_start`, `A408 swap_submit_dcp`); A407/A408
  have fixed V13.5 payload packers for J414s, while other method payloads
  remain outside the portable codec's scope.
- **dptx-port**: DCP-calling-AP traffic via a 25-entry `dptx_apcall`
  dispatch table carried in a 68-byte `epic_std_service_ap_call` header,
  with all 25 dispatch indices modeled (typed replies for 11, generic echo
  acknowledgment for the other 14); AP-calling-DCP traffic via five known
  `(group, command)` methods (`connect`, `validate`, `request_display`,
  `release_display`, `set_hpd`) sent as a 64-byte `epic_service_call` header
  plus a small request struct; the connect target word bit layout; and the
  genuine asymmetric `unk=0x100` quirk in `validate`/`connect`, reproduced
  exactly rather than "fixed".
- **iboot**: opcodes 1–18 (`SET_SURFACE`, `SET_POWER`, `GET_HPD`,
  `GET_TIMING_MODES`, `GET_COLOR_MODES`, `SET_MODE`, `SWAP_BEGIN`,
  `SWAP_SET_LAYER`, `SWAP_END`); the 16-byte `txcmd`/8-byte `rxcmd` request/
  reply headers; the 164-byte `dcp_layer_t` single-plane surface descriptor;
  `SWAP_SET_LAYER`'s firmware-version-gated 208/216-byte struct shift at
  `V13_3`; `SET_POWER`'s length quirk (writes a full `u32` but only the
  first byte crosses the wire); and reply parsing for `GET_HPD`,
  `SWAP_BEGIN`, and the timing/color mode arrays.

## Deliberately out of scope

- Per-method argument/return payload structs for dcpep's other `A###`/`D###`
  tags — firmware-version-fluid throughout `ipc.py`; only the J414s V13.5
  A407/A408 path is modeled here.
- `dptx_phy.c`'s link-rate-to-PHY-clock conversion tables and drive-setting
  register writes, and any per-call side effects (`dptx_phy_activate()`,
  `mdelay(100)`) — live hardware/PHY driver code, not wire framing.
- Other display mode-selection policies beyond the J414s 120 Hz/native-geometry
  gate, fb-size arithmetic, and live panel behavior.
- The AFK/EPIC ring transport itself (buffer allocation, DART DVA mapping,
  QE-level wrap) and the RTKit mailbox transport underneath it — both are
  `drivers/AppleRtkit/`'s domain, not this driver's.

## UNKNOWN — needs a T6050 firmware capture

All three upstream seam READMEs are explicit that **T6050 (Mac17,9, M5 Pro)
ships a macOS-26-era DCP firmware newer than anything m1n1's tables cover**.
Nothing here invents T6050-specific layouts. The J414s V13.5 path is the
supported M2 Pro target; the following remains `UNKNOWN` pending a live
T6050 trace/capture:

- Every per-method dcpep argument/return struct, and whether endpoint
  `0x37`/the six-channel shared-region layout is even still correct on
  T6050 — m1n1 never exercises this endpoint in C at all.
- Whether dptx-port's 25-entry dispatch table, its five `(group, command)`
  pairs, or its struct layouts still match a T6050 firmware; support is
  pinned to exactly `V13_5` system firmware in the one gate m1n1 checks,
  and T6050 postdates that. There is also a genuine, unresolved conflict
  between `dptx_port_ep.c` (used here) and the Python `dcpav.py` tooling
  over the connect target word's bit layout — not reconciled, not guessed.
  `epic_std_service_ap_call.magic` is likewise never validated by m1n1, so
  its expected value (if any) is unknown.
  - Whether iboot's opcode set has grown/renumbered on T6050, whether any
  op beyond `SWAP_SET_LAYER` needs a third payload layout, and whether
  endpoint `0x23`/eclass `disp0-service`/sub-type `0xc0` are still correct.
  Every `unk*` field throughout all three modules is kept byte-exact
  zero/echoed as m1n1 observed it, never reinterpreted.

## Status — this is a scaffold, not a working driver

`AppleDcp.c`/`.h` provide only `DriverEntry`, `EvtDeviceAdd`,
`EvtDevicePrepareHardware` (a generic, non-failing resource-list walk that
maps the first `CmResourceTypeMemory` descriptor if ACPI happens to hand us
one — whether `\NTAS0020` exposes any AP-visible MMIO at all, versus
everything riding the mailbox, is itself `// NEEDS-HARDWARE:` unknown),
`EvtDeviceReleaseHardware`, and `EvtDeviceD0Entry`/`EvtDeviceD0Exit`.

**`EvtDeviceD0Entry` returns `STATUS_NOT_IMPLEMENTED`.** This is a
deliberately different choice from `AppleI2c`/`AppleUart` (which return
success but stay inert): the standalone DCP device still has no WDF bring-up
sequence wired to real hardware resources. The portable ASC/RTKit/AFK/DART
cores and the J414s dcpep runtime are now complete and are consumed by
`AppleDisplay`; `AppleDcpComposeSampleMessages` remains only a compile-time
interoperability check for this separate KMDF scaffold.

The `.vcxproj` is well-formed and lists the DCP transports, dcpep runtime,
J414s policy, DART handoff, and shared RTKit/AFK dependencies. The standalone
KMDF build is still **unverified on this host**; the WDK cross-build verified
the linked `AppleDisplay` ARM64 package, not a loaded standalone DCP device.

## Host tests

Each of the three portable modules is independently host-tested (no WDK,
no dependency on `drivers/AppleRtkit/`):

```sh
tests/run-host-tests.sh
```

Strict warnings (`-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`)
for every suite, repeated under Clang ASan/UBSan when Clang is available.
