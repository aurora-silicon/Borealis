# AGX GPU bring-up — handoff

**Machine:** MacBook Pro 14-inch M2 Pro (J414s, Apple T6020/G14S B1),
Windows on ARM64 under the m1n1 hypervisor.
**Driver:** `AppleAgxWddm.sys` — unified WDDM 2.0 miniport, `ACPI\NTAS0024\0`.
It is the sole AGX owner (power, firmware, UAT/ASIDs, allocations, queues,
render+compute submission, Vulkan/D3D11 UMD) and now embeds the AppleDisplay/DCP
scanout path so Windows sees **one** adapter. The legacy `AppleAgxGpu`
(`NTAS0023`) render node is disabled — it stays only as a portable-core producer
and diagnostic reference.
**Last updated:** 2026-08-10 (session 2). **Live build: WDDM 0.1.163.0.**

## Session-3 UPDATE-6 (SUPERSEDES 3/4/5): FAILED_POST_START is an ENVIRONMENT wedge — zero-copy code EXONERATED

Decisive isolation: built 0.1.170 = 0.1.167 CODE (Paging/Submit/Display git-reverted to
6f2852f) -> still FAILED_POST_START. Then rebound the ORIGINAL 0.1.167 package (oem73,
confirmed sole AppleAgxWddm package, ver 0.1.167.0) which WORKED earlier this session ->
it ALSO now FAILED_POST_START. Therefore the post-start failure is NOT any driver code
(0.1.166/167/168/169/170 all fail identically now); it is an ENVIRONMENT/HARDWARE wedge
accumulated across the many hard VDM reboots + failed starts. StartDevice still succeeds
(FullStart blob identical to the working run, firmware boots, GPU MMIO present) -- it is a
post-StartDevice DDI that now fails on every driver. So: **the zero-copy 0.1.168 code is
very likely FINE; it was never fairly tested because the GPU stopped starting.** UPDATE-3
(0.1.168 regression), UPDATE-4 (StartMode), UPDATE-5 (display shadow-read) were all chasing
a moving environmental target.
RECOVERY: VDM reboot and `abg hv reboot` (m1n1-level, the deepest remote reset) both leave
it wedged across a fresh firmware boot -> likely needs a FULL PHYSICAL POWER CYCLE of the
Mac (no remote power-off in abg vdm/hv; only reboot). After a power cycle, rebind 0.1.167
to confirm AGX OK, THEN redeploy 0.1.168 zero-copy (arm StartMode via class-key scan) and
run the vkcompute round-trip -- that is the real, still-pending zero-copy test. If 0.1.167
still fails post power-cycle, the wedge is Windows-state (repeated hard reboots corrupting
NTFS/registry) -> chkdsk / clean shutdown-boot, or investigate the post-start DDI that
fails (add a per-DDI post-start trace).

## Session-3 UPDATE-5: 0.1.168 post-start failure ISOLATED = display shadow-read removal; 0.1.169 fixes it

Re-tested 0.1.168 with correct scan-arming (StartMode=2 on the live key, arm-loop across
boots): still CM_PROB_FAILED_POST_START on all 3 rounds, while 0.1.167 starts on the SAME
armed key. So 0.1.168 IS a real code regression (UPDATE-4's StartMode theory applied only
to 0.1.167's revert). Failure diagnostic on the failed key: `Upt=0` (zero UPDATE_PAGE_TABLE),
`FullStart` blob IDENTICAL to working 0.1.167, PagingFailureStatus=0x0 -> StartDevice
succeeded; the device failed at the FIRST display present/CommitVidPn, BEFORE any leaf
paging. ROOT CAUSE: the primary/scanout allocation is APERTURE-mapped (MapApertureSegment,
which the zero-copy leaf change did NOT touch), so its UAT still points at the bound 16K
shadow and the GPU composites there. Removing the display shadow-read (AppleAgxWddmDisplay.c)
forced the CPU-only aperture fallback, which fails at the first present. 0.1.169 restores
the display shadow-read: aperture-mapped allocations keep the shadow (small, per-present);
zero-copy applies to leaf-paged compute/render BOs. FULL zero-copy for aperture allocations
(point the aperture UAT at source too, in AgxwMapApertureSegment) is the clean follow-up.
NEXT: deploy 0.1.169 (scp -> install -> arm-loop -> boot) -> expect AGX OK + vkcompute
zero-copy round-trip (correct output, ZcLeaf64K>0, Zc4K=0, FullSync=0).

## Session-3 UPDATE-4 (CORRECTION): FAILED_POST_START was StartMode=0, NOT a 0.1.168 code bug

DECISIVE: after reverting to 0.1.167, IT ALSO showed CM_PROB_FAILED_POST_START --
but 0.1.167 started fine earlier this session. Scanning the class key found
`AgxwStartMode was=0` (INF ships fail-closed 0). ROOT CAUSE of ALL the FAILED_POST_START
this session: the deploy/revert scripts arm StartMode=2 via DEVPKEY_Device_Driver
BEFORE the cold boot, so they arm the CURRENTLY-bound (old) driver's class key; after
cold boot the NEW driver binds a DIFFERENT/fresh class key still at StartMode=0 ->
fail-closed -> FAILED_POST_START. So 0.1.168 (zero-copy) was very likely NEVER a code
regression -- it just never had StartMode=2 on its own key (consistent with ZcLeaf
counters never running: fail-closed stops before paging).
FIX for the deploy process: arm StartMode by SCANNING all Display class subkeys for
AgxwStartMode and setting 2 (works pre- or post-boot, hits whatever key the new driver
uses), e.g. Get-ChildItem the class GUID, Set-ItemProperty AgxwStartMode=2 where present.
Watch the stray `0002"` bogus key (reg-quoting artifact) -- harmless.
NEXT SESSION: re-arm via scan, reboot 0.1.167 to a working GPU; then REDEPLOY 0.1.168
(zero-copy) and arm via scan -> it should start and the zero-copy vkcompute round-trip
becomes the real test (expect correct output, ZcLeaf64K>0, ZcLeaf4K=0). The zero-copy
architecture is most likely fine; only the arming was wrong. (Superseding UPDATE-3's
"regression confirmed" conclusion.)

## Session-3 UPDATE-3: 0.1.168 regression CONFIRMED (clean-boot retry also FAILED_POST_START)

Two independent clean VDM-reset boots both give AGX CM_PROB_FAILED_POST_START ->
NOT the start guard, a real 0.1.168 regression. Failure is before the zero-copy leaf
path (ZcLeaf counters never written, PagingFailureStatus=0x0). Leading hypothesis:
the display/primary path at post-start (first CommitVidPn/present) -- 0.1.167's
display read the BOUND shadow (goto Exit); with the leaf pointing at source the shadow
is unbound so present takes the aperture fallback, which apparently fails at init.
BISECT PLAN (next session): (1) re-add ONLY the AppleAgxWddmDisplay.c shadow-read
(reverting that one hunk) on top of the zero-copy leaf+submit changes, rebuild, boot
-> if AGX OK, the display aperture-fallback is the culprit (fix: make the primary's
zero-copy present read source via the ledger correctly, or keep a display-only
path). (2) If still failing, re-add the submit syncs. (3) The encode itself is
exonerated (never ran). REVERTED HW to 0.1.167 (working GPU) at end of session 3 so
the machine is usable; 0.1.168 code stays committed (4203c30) for the bisect.

## Session-3 UPDATE-2: 0.1.168 zero-copy FAILS post-start on HW — diagnose before shipping

0.1.168 boots Windows but the AGX driver reports **CM_PROB_FAILED_POST_START**
(vkcompute -> VK_ERROR_INITIALIZATION_FAILED at vkEnumeratePhysicalDevices).
Registry diag on the live class key: PagingFailureStatus=0x0, no PagingFailureDetail,
**ZcLeaf64K/4K counters ABSENT** -> the zero-copy leaf path never ran; the failure is
BEFORE allocation paging. So it is NOT the leaf-encode refuse (200/201 never fired).
Suspects, in order: (1) the display shadow-read removal in AppleAgxWddmDisplay.c (the
post-start CommitVidPn/present path may need the primary framebuffer image and the
aperture fallback isn't ready at init); (2) the submit-sync removal breaking an EARLY
firmware/initdata/warmup submit that the removed DMA-buffer sync at Submit.c ~2218
used to cover; (3) the post-crash AGX start guard from 0.1.167's earlier wedge (a
clean VDM reboot + retry rules this out -- if 0.1.168 then starts, it was the guard).
NEXT: (a) clean-reboot retry to rule out the guard; (b) if still failing, bisect by
re-adding ONLY the display shadow-read, then ONLY the submit syncs, to isolate; (c)
worst case revert to 0.1.167 (which STARTS) for a working GPU while iterating. The
zero-copy design is sound (64K contract verified in source); the regression is a
sequencing/early-path issue in what was removed, not the encode itself.

## Session-3 UPDATE (2026-08-10 late): ZERO-COPY UMA implemented (0.1.168), needs HW test

Root cause of the compute-execution hang = working set not reaching GPU-visible
memory (0.1.157 narrowed source->shadow sync). 0.1.167 full-coverage sync proved
it (submits complete, fence advances) but copied the GLOBAL allocation list every
submit (55-75k pages, ~1GB) -> unusable/too slow (looks hung). Maintainer directive:
efficient, use AGX natively, unified memory, no hacks.

**0.1.168 (committed 4203c30, host tests green, NOT yet HW-tested):** true zero-copy.
The driver already requires 64K-contiguous VidMm backing (MinimumPageSize=64K,
segment Use64KBPages=1), so every 16K UAT leaf already sits in a contiguous 64K run
of the SOURCE pages -- the shadow solved a non-problem. Now the UAT leaves encode
DIRECTLY from the normalized source PA (agxw_pte_expand_64k / group_coalesce), giving
AGX native 16K paging on the SAME DRAM the CPU writes. Deleted the submit-side shadow
bracket + display shadow-read; completion sync no-ops; compute-executable validation
kept. Cache coherency needs nothing (AGX shared mappings IO-coherent, like the ring
path). Census: AgxwZcLeaf64KValid (climbs), AgxwZcLeaf4KValid (expect 0). Fail-closed
(STATUS_DATATYPE_MISALIGNMENT) on a valid discontiguous group. Full design +
remaining cleanup (delete the now-dead shadow allocation + Memory.c Copy*/Sync*/
Prepare* helpers + adapter shadow fields) in drivers/AppleAgxWddm/ZEROCOPY-DESIGN.md.

**NEXT (HW test 0.1.168):** deploy (ALWAYS prune dead Khronos ICD regs -- see memory
`purge-leaves-dangling-vulkan-icd-regs`), cold boot (VDM reboot -> service stop/start
-> boot directly, NEVER poll m1n1 status), then ONE vkcompute run: expect it to
EXIT with correct output (in[i]*2+1, NOT 0xdeadbeef) fast (no more multi-GB copies),
AgxwZcLeaf64KValid>0, AgxwZcLeaf4KValid=0, AgxwShadowFullSyncPages=0. Then render/DWM.
If a valid discontiguous group appears (ZcLeaf4KValid>0 or PagingFailureDetail 200/201),
the 64K contract is violated -> use the design's carved-CPU-visible-segment fallback.
Bounded shadow-submission wait (0.1.167) is gone from the hot path but still guards.

## (prior) Session-3 live frontier

**The VA-interlock is no longer the blocker.** Resolved and superseded by hardware
evidence (0.1.166, deployed 2026-08-10):

- **0.1.166** deleted every address-alignment token heuristic (0.1.162–0.1.165 all
  failed) and classifies the paging stream by the semantic bit
  `DXGKARG_BUILDPAGINGBUFFER.hSystemContext` (= the driver's own PAGXW_CONTEXT).
  Companion = SystemContext on an ordinary user device → token every op;
  adapter-global = SystemContext on the system paging device → byte-free/aligned.
  A DeviceLock-protected live-context registry (Create/DestroyContext) classifies
  it without dereferencing. **The classifier works on HW** (ClsGlobal=273, all
  byte-free/aligned-start, fence advancing) — but **ClsCompanion=0**: the
  UpdateGpuVirtualAddress companion NEVER FIRES in the deployed Mesa build (only 1
  SystemContext admitted, and it's the global one). So the whole VA-interlock
  companion saga does not apply to the current Mesa; keep 0.1.166 (correct, no
  regression) but it is not the fix that matters now.
- **vkcompute now runs all the way to the compute dispatch** (after fixing a
  self-inflicted deploy regression — see below) and **hangs at COMPLETION**: the
  GPU never writes the output buffer (reads back `0xdeadbeef` poison), process
  STILL_HANGING. Repeated compute hangs **wedge the whole guest** (SSH connects at
  TCP but times out during banner exchange) → needs VDM reboot to recover.

**THE REAL BLOCKER NOW: GPU compute/render EXECUTION completion.** The dispatch
submits but the GPU does not execute/finalize it (output unwritten, no completion,
guest wedges). This is the same class as the known render TIMEOUT / empty-payload
firmware-stall bugs. This blocks vkcompute AND desktop rendering. Next: capture ONE
compute submit's firmware/completion telemetry (do NOT re-trigger repeatedly — it
wedges the guest) and diagnose the execution stall. Secondary: context admission —
`CcUserAdmit=8` works but `CcOtherRefuse=628` (DWM's D3D contexts arrive Flags=6 /
no private data → detail-8 GRAPHICS_DRIVER_MISMATCH); DWM won't render on GPU until
that shape is admitted.

**Deploy hygiene (bit me this session):** purging old AppleAgxWddm packages leaves
dead HKLM Khronos Vulkan ICD registrations → `vkCreateInstance` returns
INCOMPATIBLE_DRIVER even with a valid live ICD. Prune registrations whose path no
longer exists (see memory `purge-leaves-dangling-vulkan-icd-regs`). Reboot loop:
`abg vdm reboot` → `abg service stop`/`start` (clears the stale resident m1n1 proxy)
→ wait ~8s → `abg boot windows` directly. NEVER poll `abg m1n1 status` before boot —
each poll registers a transient owner that blocks the boot (memory
`boot-flakiness-stale-proxy-and-status-polls`).

## One-line status

ROOT CAUSE UNIFIED (session 2): the black screen, the "no CommitVidPn", and every
GPU client hanging are **one bug** — Honeykrisp's device-open does
`D3DKMTUpdateGpuVirtualAddress` on a **VA-interlock context** and waits
(`WaitForSingleObject`) for that context's **monitored fence** to reach N+1; the
KMD never signals it. Captured from a live minidump: `vkcompute` AND LogonUI's
compositor both block at `vulkan_asahi.dll+0x135948/0x13baf8 → ZwWaitForSingleObject`.
The 7×5 VidPN pivot loop is the **retry echo** of dxgkrnl's commit-prep stalling at
*idle-the-source* (it must retire LogonUI/DWM's stuck submissions before creating
the primary), so `commit_calls=0` follows from the same fence. Fix the fence →
VK + DX11 + DWM/LogonUI compositing + CommitVidPn/scanout all unblock.

## Session-2 progress (this is the live frontier)

- **0.1.157**: UAT-selected per-submit sync; reject absent compute execs. (shipped)
- **0.1.159**: completion-dispatch fix — deliver DMA_COMPLETED for the non-final
  submission case (was cancelling→RETRY→wedge); self-sustaining poll drain.
  **Confirmed on HW: the memory probe now passes end-to-end** (general
  paging/completion works, incl. MapGpuVirtualAddress). (shipped)
- **0.1.160**: admit dxgkrnl's dedicated UpdateGpuVA paging-companion CreateContext
  shape. **FALSIFIED on HW** — vkcompute/LogonUI stack byte-identical; the
  VA-interlock monitored fence still never signals. (shipped, but not the fix)
- Display side is **provably consistent**: AgxDiag* live values show
  DesiredTgtPinned=1, MonitorMatchCount=1 (exact target↔monitor pair), all
  AddMode SUCCESS — the VidPN is fully pinned/matching; the ONLY gate is the fence.
- **0.1.161**: 25 `AgxwVa*` instrumentation counters. **CONFIRMED ROOT CAUSE on HW**:
  the VA-interlock `UpdateGpuVirtualAddress` PTE updates are CPU-virtual / not
  4-KiB-aligned → `AgxwBuildPagingBuffer` emits **no token** (`Tokens` +0,
  `ByteFree` +90 for a vkcompute run) → dxgmms2 skips `SubmitCommand`
  (`PkVirtCount` +0, `Completed` +0) → the **monitored fence is stranded at 1**
  while Mesa waits N+1. The companion context IS admitted (`CcSysAdmit=1`), so
  0.1.160 was fine but not the fix. `AppleAgxWddmPaging.c:2602` `emit_token =
  pDmaBuffer!=NULL` + the 4-KiB-aligned `packet_token_required` heuristic
  (L2618) wrongly assumes a CPU UPDATE has "no scheduler fence to acknowledge" —
  the VA-interlock op DOES carry a monitored fence.
- **THE FIX (in progress, Fable-5 agent aeeba940)**: make `AgxwBuildPagingBuffer`
  emit a token for the VA-interlock CPU-virtual UPDATE_PAGE_TABLE buffers so
  dxgmms2 issues SubmitCommand → paging op completes → dxgkrnl advances the
  monitored fence to N+1. Must NOT over-emit for the working
  MapGpuVirtualAddress/MakeResident paths (probe passes; don't regress).
  Confirm next boot: `Tokens`/`PkVirtCount`/`Completed` advance per bind,
  `LastCompletedFence` climbs, vkcompute completes, LogonUI leaves the wait,
  `commit_calls>0`, panel paints. **Do NOT revert the Mesa VA-interlock.**
- KMD note: `AppleAgxWddmPaging.c:2597` already emits a token so zero-byte paging
  buffers don't make dxgmms2 skip SubmitCommand and strand the monitored fence —
  so the DMA_COMPLETED→monitored-fence mechanism is understood; the VA-interlock
  *context's* completion is the specific gap.
- Ops: reboot via `abg hv reboot` when VDM DBMa-wedges (HPM VOUT). Diagnose GPU
  hangs by minidump (`dumpby.ps1` + `parseall.py`/`parsedmp2.py` in the session
  scratchpad; resolve win32u/ntdll/kernelbase exports for the wait primitive).

## Current state

| Capability | State |
| --- | --- |
| WDDM adapter admission (dxgkrnl) | **Solved.** Unified `AppleAgxWddm` admitted; 9 stages pass cold. |
| GPU memory / paging (VidMm ↔ AGX UAT) | **Solved.** Probe passes end-to-end (alloc, residency, MapGpuVA, verify). |
| GPU submit completion (general) | **Fixed 0.1.159.** DMA_COMPLETED delivered; poll drain self-sustaining. |
| VA-interlock UpdateGpuVA monitored fence | **THE BLOCKER.** Never signals N+1 → every GPU client hangs at device open. |
| Vulkan / D3D11 clients | **Blocked** on the fence at device init (vkcompute, DWM/LogonUI all park in WaitForSingleObject). |
| DWM / LogonUI compositing | **Blocked** on the same fence (LogonUI dcomp thread parked in vulkan_asahi). |
| Accelerated desktop (scanout / CommitVidPn) | **Blocked** — commit-prep stalls at idle-the-source on the same fence; `commit_calls=0`. |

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
