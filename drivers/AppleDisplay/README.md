# Apple J414s Display-Only WDDM Driver (AppleDisplay)

ARM64 WDDM 1.2 **kernel-mode display-only driver** (KMDOD) for the J414s
(MacBook Pro 14" M2 Pro, T6020, Mac14,9) internal panel, driving the
**inherited framebuffer** — rung (a) of
[`docs/j414s-display-driver.md`](../../docs/j414s-display-driver.md), which
is the architecture document for the whole display stack and the place all
addresses/protocol facts are cited.

The driver-owned API namespace is Aurora Silicon's `ASI_`/`asi_`; firmware
identifiers such as `ACPI\NTAS0070` remain byte-for-byte unchanged.

The packaged default sends no DCP messages. Setting the per-device software
key DWORD `Parameters\EnableDcpTakeover=1` enables a bounded polling hardware
validation path: map the ASC mailbox, wake RTKit, start AFK endpoint `0x23`,
discover `disp0-service`, power the panel, select the J414s 120 Hz timing,
start dcpep endpoint `0x37`, submit the V13.5 A407/A408 swap sequence with
Asahi's non-zero per-swap timestamps, and publish the retained surface.
Adapter/child D-states are handled by iboot power plus RTKit quiesce/re-boot.
If dcpep is unavailable, the path falls back to the legacy 60 Hz iBoot
surface path instead of failing the whole display takeover. The retained
framebuffer is located read-only in both
stream-5 and stream-0 roots, and live use is gated on both resolving to the
same low iBoot surface IOVA. If the separate ACPI adapter is not granted a
POST record, 0.3.9 may instead discover exactly one native-sized contiguous
mapping shared by both retained roots. It never guesses an address and never
writes pixels from `StartDevice` on that fallback; the first OS visibility
commit is the ownership edge. This path compiles and its portable cores are
host-tested, but the fallback is not hardware-proven. The scanout m1n1
programmed (3024x1964 BGRA32, stride 12096) keeps running untouched; the
driver is intended to take over the *Windows-side* representation of it from
`ROOT\BasicDisplay`: real EDID, honest VidPN modes, dirty-rect presents,
bugcheck display, and a clean release path. Do-not-regress rule: every
failure path in `StartDevice` fails closed so BasicDisplay keeps the panel.
Hardware success additionally requires no present `ROOT\BasicDisplay` device.

## Status labels (per-file)

| Piece | Label |
|---|---|
| `AppleDisplayModeCore.c/.h` — pinned geometry, 120 Hz Mu reduced-blanking timing, fb validation | **host-tested** |
| `AppleDisplayEdidCore.c/.h` — byte-exact 60 Hz compatibility mirror of Mu SimpleFbDxe's synthesized `APP1414` EDID | **host-tested** (byte-identical to an independent transcription of the firmware code) |
| `AppleDisplayPresentCore.c/.h` — dirty-rect/move/fill engine with clipping and guard-banded tests | **host-tested** |
| `AppleDisplayDcpResourceCore.c/.h` — exact six-range J414s MMIO inventory and all-or-none IRQ policy | **host-tested** |
| `AppleDisplayScanoutMapCore.c/.h` — paired stream-5/stream-0 exact-IOVA surface mapping with rollback and failed-flush retention | **host-tested** |
| `AppleDisplayScanoutStateCore.c/.h` — active/retirement epochs; presented pages require an adapter power-off + RTKit quiesce barrier before unmap | **host-tested** |
| `AppleDisplayDcpPlatform.c/.h`, `AppleDisplayDartPlatform.c/.h`, `AppleDisplayRtkitPlatform.c/.h` — translated-resource mapping, retained T8110 roots, unique shared low-IOVA inherited-scanout discovery, and registry-gated polling RTKit/AFK/iboot mode/power bring-up | portable discovery host-tested; Windows glue **compiles** — no fallback hardware proof |
| `AppleDisplay.c/.h`, `AppleDisplayDiagnostics.h`, `AppleDisplayStartTelemetry.h` — DXGK glue (POST-first takeover or ownership-safe retained fallback, durable stage/status/display-info telemetry, strict VidPN and DMM object ownership, physical hidden-source restoration plus mandatory full repaint on re-show, D3 visibility/power, teardown-serialized PresentDisplayOnly, SystemDisplay*, `CollectDbgInfo` plus read-only queryable v2 debug snapshot, v1/v2 GPU interfaces) | 0.3.8 exact-TCR rejection hardware-run; 0.3.9 accepts the measured translation-safe retained modes, compiles, and is host-tested, but is not yet hardware-proven |
| `AppleDisplaySwapCore.c/.h` — swap lifetime, surface retirement, dead-swap detection, and the flip-phase model | **host-tested** |
| `AppleDisplay.inx`, `AppleDisplay.vcxproj`, `build-macos.sh` | **builds/packages**; ARM64 PE, embedded signature, ARM64 `InfVerif /w /v`, WinPE-generated catalog, and immutable-package verification pass |
| `AppleDisplayGpuInterface.h` — contract for the separate 3D/GPU driver | **v1 + v2 implemented** under distinct GUIDs; v2 maps paired DART surfaces and synchronously submits SET_SURFACE, while accurately advertising no present completion and no VSync. A v3 adding present completion, swap-id correlation, a completion-generation retirement rule and a dead-swap edge is **drafted, not committed** — it is a contract with `drivers/AppleAgxWddm/` and needs that side's agreement first |

## VSync, in one paragraph

There is none, and that is a hardware fact rather than a WDDM one. The T6020
DCP device-tree node declares no interrupt line at all — only a mailbox — and
Asahi's driver registers no `enable_vblank` and never calls `drm_vblank_init`;
its own comment says it "waits for vblank (a DCP callback)". The only signal
is the one-shot `dcpep` callback `D589 swap_complete_ap_gated`, which arrives
per submitted swap and never on its own. A KMDOD *is* allowed to report
hardware VSync (`KMDDOD_INITIALIZATION_DATA` carries `DxgkDdiControlInterrupt`
under the WDK's own "New DDI for HW VSync" comment), so nothing is being
withheld from this driver — there is simply no edge to forward. Full detail,
with the latency and jitter numbers, is in the architecture doc §4.

The 0.3.8 package was hardware-run and failed with problem 43 while
BasicDisplay kept a healthy 3024x1964 desktop. Read-only live evidence found
DCP SID5 `TCR=0x601` and DISP SID0 `TCR=0x205`; the old exact-`TCR==1`
gate rejected both before adoption. Version 0.3.9 accepts those measured
translation-safe modes while still rejecting DART bypass, four-level mode,
active remap, and unknown bits. It remains a bounded candidate until the
strict hardware ownership gate passes. The run plan and success/failure
signatures are in the architecture doc, §8.

## The current platform question

`DxgkCbAcquirePostDisplayOwnership` is the documented WDDM 1.2 path for a
display-only driver to take over the boot display. Whether dxgkrnl grants
it to an **ACPI-enumerated adapter that is not `ROOT\BasicDisplay`** on
this kernel was the original explanation for the measured problem 43. The
latest live capture instead isolated the retained-DART TCR validator as the
0.3.8 failure. The framebuffer remains absent from `_CRS`. Version 0.3.9 uses
the callback first; if it returns no usable POST record, it accepts
only one exact native-sized, physically contiguous low-IOVA run mapped to the
same pages by both retained DART roots. Zero or multiple candidates fail
closed, so no boot-specific address is compiled or inferred from ACPI.
The same ACPI adapter now owns the six fixed DCP/DART MMIO apertures needed by
rung (b). It validates their translated addresses exactly and read-only adopts
the retained T8110 roots; an older resourceless table remains a supported
rung-(a) fallback.

## EDID identity and 120 Hz contract

Windows currently sees monitor `DISPLAY\APP1414` from the EDID Mu's
SimpleFbDxe synthesizes. `AppleDisplayEdidCore` reproduces that EDID
**byte-for-byte** (quirks included — see the header comment), so replacing
BasicDisplay does not change the monitor identity or DPI. The compatibility
EDID remains 60 Hz because EDID 1.4's 16-bit 10 kHz pixel-clock field cannot
encode the J414s 120 Hz timing (~740 MHz). The native WDDM/DCP timing is
advertised separately at 120 Hz, and the DCP takeover path selects it and
uses the A408 timestamps required by Asahi. The host test pins all 128 EDID
bytes; divergence is a test failure, not a knob.

## Build

- Host tests (no WDK): `tests/run-host-tests.sh`, or `tools/driver test
  display` — strict C11 (`-Wall -Wextra -Wpedantic -Wconversion -Werror`),
  repeated under Clang ASan/UBSan.
- Cross-build from macOS: `build-macos.sh`, or `tools/driver build display`
  (clang-cl + lld-link against the pinned WDK, mirroring
  `drivers/AppleMtpHid/build-macos.sh`; links `displib.lib` for the KMDOD
  init shim, entry `DriverEntry`).
- Signed package: `tools/driver package display` builds, Authenticode-signs
  the `.sys`, generates the catalog in the WinPE QEMU VM, signs the catalog,
  runs ARM64 `InfVerif /w /v`, and verifies the immutable package.
  `tools/driver verify display` re-checks an existing stage.
- `Models.NT$ARCH$` binds `ACPI\NTAS0070`. The SSDT that publishes it lives in
  the Mu tree (`Platform/MacBookProEarly2023Pkg/AcpiTables/DISP.asl`); the
  provenance copy is `integration/hardware/m2-pro/display/DISP.asl`, pinned
  against `AppleDisplayDcpResourceCore.h` by
  `tests/test_j414s_display_ssdt_contract.py`. Its five AIC lines are gated
  off by default — see
  [`docs/j414s-display-driver.md`](../../docs/j414s-display-driver.md) §7.

## Relationship to `drivers/AppleDcp`

`AppleDcp` (T6050-era) holds the host-tested DCP protocol codecs (`dcpep`
0x37, `dptx-port` 0x2a, `iboot` 0x23). Rung (b) — DCP-driven modesetting —
builds on those codecs plus `drivers/AppleRtkit`'s ASC/RTKit/AFK cores; the
J414s (T6020, macOS 13.5-era DCP firmware) is *inside* the firmware-version
range m1n1/Asahi actually cover, unlike T6050. See the architecture doc
§5-6 for the staged plan and the honest effort estimates.
