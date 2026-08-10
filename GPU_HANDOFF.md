# AGX GPU bring-up — handoff

**Machine:** MacBook Pro 14-inch M2 Pro (J414s, Apple T6020/G14S B1),
Windows on ARM64 under the m1n1 hypervisor.
**Driver:** `AppleAgxWddm.sys` — unified WDDM 2.0 miniport, `ACPI\NTAS0024\0`.
It is the sole AGX owner (power, firmware, UAT/ASIDs, allocations, queues,
render+compute submission, Vulkan/D3D11 UMD) and now embeds the AppleDisplay/DCP
scanout path so Windows sees **one** adapter. The legacy `AppleAgxGpu`
(`NTAS0023`) render node is disabled — it stays only as a portable-core producer
and diagnostic reference.
**Last updated:** 2026-08-10. **Live build: WDDM 0.1.156.0.**

## One-line status

The whole GPU pipeline runs on hardware — WDDM admits the adapter, DWM/LogonUI
load our stack, and Vulkan compute+raster and system D3D11 execute correctly.
**The desktop panel is still black.** The only thing left is display
*presentation*: Windows never reaches `CommitVidPn`, so nothing scans out.

## Current state

| Capability | State |
| --- | --- |
| WDDM adapter admission (dxgkrnl) | **Solved.** Unified `AppleAgxWddm` admitted; all 9 hardware/firmware stages pass on cold boot. |
| GPU memory / paging (VidMm ↔ AGX UAT) | **Solved.** Alloc, residency, GPU-VA map, CPU verify, 4K→16K bridge, repeated-process teardown clean. |
| Vulkan 1.4 via D3DKMT | **Working.** Compute (4096/4096 exact) and pixel-verified cube raster + render→copy→readback through the installed driver. |
| D3D11 (registered Windows UMD) | **Working.** MS D3D11 runtime loads our DriverStore UMD, FL 11.0, compute + raster; windowed present ran 240 frames. |
| DWM / LogonUI on AGX | **Loading our stack.** `LogonUI → d3d11.dll → AuroraD3D11Triton → DXVK → vulkan_asahi` renders. |
| Accelerated desktop (scanout) | **Blocked — the black screen.** dxgkrnl loops in VidPN/DMM enumeration and never calls `CommitVidPn`. |

## What's already solved (the hard parts)

- **Adapter admission.** Every dxgkrnl gate is passed: `WDDMVersion=0x2000`
  required; QAI types 1/15/47 with exact buffer sizes; render-only class so
  `FlipIndependent` is skipped; `CreateDevice`/`CreateContext` treat `hDevice`/
  `hContext` as **output** (dxgkrnl passes NULL); POST ownership given to the
  embedded display (not the GOP path) so the render-only adapter isn't marked
  POST; `GetScanLine`+`ControlInterrupt` registered as an all-or-nothing pair.
- **Unified driver.** DWM refuses AGX when render and display are split across
  two adapters (proved with `.115`). Fix was folding AppleDisplay/DCP into the
  one WDDM `.sys`. This exposed a cross-TU ABI skew (display code built WDDM 3.2,
  enclosing driver WDDM 2.0) — fixed to one interface version everywhere (`.119`).
- **Paging.** DXGK_PTE high-52 address decode; 4K VidMm PFNs bridged to AGX's
  16K UAT granule; `Alignment` union decoded correctly; page-table lifetime and
  root/TLB-flush addresses corrected. `0x10E`, `0x7E` (LDAXR on device memory),
  `0x2B` (oversized `AgxwQueueCreate` frame) all closed.
- **Compute correctness** came from applying the **shared AGX UAT protection
  class** to user PTEs instead of ARM AP/cache/shareability semantics (`.80`).
- **Raster + D3D11** brought up through Triton→DXVK→Honeykrisp on the real
  Windows runtime, not app-local DXVK (`.100`–`.153`).

## Current blocker & how to pick it up

**Symptom:** black panel; GPU work executes but nothing presents.

1. **Presentation / `CommitVidPn` loop (top priority).** On a clean cold boot,
   dxgkrnl walks VidPN enumeration and cofunctionality repeatedly but never
   calls `CommitVidPn` — deterministic, reproduces cold (not stale warm state).
   Suspect the fixed-panel connection announcement and the supported-timing
   contract (a cached `NOTSPECIFIED` mode was accepted by us but rejected by DMM
   at mode-set construction). Pick up by tracing the exact pre-Commit dxgkrnl
   return with a **hardware breakpoint** and matching it to the target
   `dxgkrnl`/`dxgmms2` disassembly; patch only the proven contract mismatch.
2. **Submit-path UAT coherency fault (in-progress, uncommitted).** The last cold
   boot found DWM's compute executable *absent from the hardware UAT*, and the
   driver was doing a global multi-GB coherency copy across every process on each
   submit. The fix underway: replace the global pass with **UAT-selected page
   syncing**, and make unmapped executables **fail before firmware sees them**.
3. A cold boot under Driver Verifier also surfaced `MEMORY_MANAGEMENT 0x1A /
   0x3470` in the dxgkrnl paging-alloc path before the VidPN breakpoint — pull
   that dump; it may be the same submit/UAT corruption.

Sequence to hold: WDDM admission → GPU rendering → D3D11 → accelerated DWM.
Only after that: enable full DCP takeover and capability-driven 120 Hz defaults.

## How this work is actually driven (operating rules)

- **Cold boot is the only valid GPU test.** A warm PnP disable/enable cannot
  re-init firmware — it fails at RTKit `WAIT_HELLO` / `STATUS_IO_TIMEOUT`. The
  signed INF always ships fail-closed `StartMode=0` (Code 43 is intentional);
  arm `StartMode=2` (FULL) for exactly **one** bounded start and clear stale
  first-result telemetry between runs.
- **Bump the package version every build.** Windows silently keeps the resident
  SYS image and reports success against the old binary otherwise.
- **Diagnose from evidence, never from convenience.** Driver-retained telemetry
  (`FirmwareState` nested statuses) + hardware breakpoints + the exact target
  `dxgkrnl`/`dxgmms2` disassembly. Do **not** trust ETW / PowerShell / DebugView
  — they come back empty under HVCI. The harness auto-detects bugchecks and
  saves dumps after SSH loss.
- **Reference driver:** UTM/Neptune's working virtio WDDM driver is the
  known-good source for dxgkrnl admission, caps, DDI, and status semantics.
- **Boot lifecycle:** managed only — `abg boot start --profile internal-storage`
  and clean `SYSTEM_OFF`/reset-hold; never raw `shutdown.exe`. Expect the
  post-chainload USB re-enumeration race → bounded VDM recovery; a DBMa wedge
  needs a privileged HPM reset.
- **Shipping bar:** host tests + a signed package are *intermediate* evidence.
  Done = the physical J414s executes verified GPU work through the installed
  driver. Push each validated milestone to `origin/dev`, scoped so unrelated
  dirty work isn't swept in. (Most WDDM 0.1.x work is currently in the working
  tree — ~347 dirty files — not yet committed.)

## Reference and build

- Asahi driver authority:
  `/Users/dj/Developer/reference-brcmfmac-asahi/drivers/gpu/drm/asahi/`
- Honeykrisp worktree:
  `/Users/dj/Developer/Asahi/worktrees/mesa-agx-failclosed-g15-g17/`
- m1n1 AGX reference: `/Users/dj/Developer/AuroraSilicon/m1n1/proxyclient/`
- WDDM miniport: `drivers/AppleAgxWddm/` (compiles the portable `AppleAgxGpu`
  cores directly; see `README.md`, `CONTRACT.md`, `CAPS-PROBE.md`).

AGX firmware structures are packed to one-byte alignment. Trust the pinned Asahi
layout and version gates, not approximate `unk_NN` field names.

```sh
export AURORA_ASAHI_WORKSPACE=/Users/dj/Developer/Asahi/windows-on-apple-silicon
# build + sign + catalog + verify the WDDM package
zsh tools/internal/driver/build-apple-agx-wddm-package.sh
zsh tools/internal/driver/make-apple-agx-wddm-catalog-qemu.sh
zsh tools/internal/driver/verify-apple-agx-wddm-package.sh
# D3DKMT memory/probe harness
zsh drivers/AppleAgxWddm/tools/build-memory-probe-macos.sh
```
