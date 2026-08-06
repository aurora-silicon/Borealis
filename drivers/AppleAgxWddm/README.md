<!-- SPDX-License-Identifier: MIT -->
# AppleAgxWddm — WDDM render miniport for the Apple AGX GPU

A `DxgkInitialize`-based WDDM render miniport for **Apple M2 Pro (G14S B1)**,
`AGX_CHIP_G14X`, on Windows 11 ARM64 (10.0.26200).

> ## Proof level
>
> **This directory has never been loaded by dxgkrnl and cannot be, yet.**
>
> - `core/` — **host-tested.** 219 checks across three gates (contract 148,
>   page-table translation 59, INF registration 12), clean under ASan/UBSan.
> - `km/` — **compiles and links** to an ARM64 PE against the pinned
>   WDK 26100.6584, with `displib.lib`/`DxgkInitialize` proven linked. Nothing
>   in it has executed.
> - `AppleAgxWddm.inx` — **never installed.**
> - `DxgkDdiStartDevice` returns `STATUS_NOT_IMPLEMENTED`. That is deliberate
>   and it is the honest state: no hardware layer is wired yet.
>
> Nothing here renders anything.

The kernel↔userspace ABI is **[`CONTRACT.md`](CONTRACT.md)** — read that first
if you are writing userspace against this. It is at **v2**; the change log is at
the top of that file.

**The contract has been validated against a real consumer.** Task #11's
Honeykrisp D3DKMT port maps all 23 AGX ioctls onto it, uses only the two
escapes, and `grep GEM_CREATE` over its backend returns nothing — the
programme's acceptance criterion (§5) holds. That exercise also found one
design defect (`GEM_BIND_OBJECT`, fixed in v2) and closed two open questions.

---

## 1. The framing: this is a re-front, not a new driver

`drivers/AppleAgxGpu` (v0.8.24.0) already implements the hard, GPU-specific
parts: EROM/identity, the `_CRS` resource contract, DART/UAT page tables, ASC/
RTKit bring-up, the initdata handoff, heap and event memory, queue creation and
submission, and an object table. It enumerated a correct GPU under Vulkan today.

What it is not is a miniport. It is a **KMDF** driver exposing a DRM-shaped
ioctl surface on `\\.\AGXKMD` — 23 ioctls, `METHOD_BUFFERED`, mirroring
Mesa's `asahi_drm.h`. dxgkrnl knows nothing about it.

So the work here is putting the `DxgkDdi*` interface in front of that hardware
logic. Concretely, `drivers/AppleAgxGpu/cores/` is **24 directories, ~50,000
lines, zero Windows dependencies** (verified: no `ntddk.h`, `wdf.h` or
`windows.h` anywhere under `cores/`), each with its own host test. Three of them
already expose ops-struct HAL seams — `ntasi_agx_uat_pt_ops`
(`agx_uat.h:258`), `ntasi_agx_rtkit_transport_ops`, and
`ntasi_agx_timestamp_platform_ops`. Those are the plug points.

**This driver reimplements none of it.** `km/AppleAgxWddm.c` marks each seam
with a `SEAM:` comment naming the core that belongs there and the order the
existing driver proved on this part.

---

## 2. Why this is the gating dependency

Three things are blocked, and the reasons are different:

1. **Allocator unification.** Our Honeykrisp winsys opens `\\.\AGXKMD`, which
   bypasses dxgkrnl. Any D3D UMD allocates through the runtime → dxgkrnl. Two
   kernel interfaces to one GPU means two allocators, two GPU VA regimes, and no
   shared handle namespace. On normal Windows machines vendor Vulkan ICDs go
   through D3DKMT too, which is exactly why interop works there. The fix is one
   kernel interface, and it has to be WDDM. `CONTRACT.md §12.7` states the
   mechanism.
2. **The D3D UMD** (`umd/`) is inert without a miniport — every `pfnAllocateCb`,
   `pfnRenderCb`, `pfnPresentCb` and `D3DKMT*` call routes through dxgkrnl.
3. **DWM is compositing on CPU.** `dwm.exe` has `d3d10warp.dll` loaded.

---

## 3. WDDM version target

**Report WDDM 2.0. Compile against the pinned WDK's default interface version.**

MEASURED:
- `d3dukmdt.h:34-54` — the `DXGKDDI_INTERFACE_VERSION_*` ladder tops out at
  `DXGKDDI_INTERFACE_VERSION_WDDM3_2 = 0x11007`, and `d3dukmdt.h:81-83` makes
  that the default when the macro is undefined.
- `d3dkmddi.h:2386-2404` — the `DXGK_WDDMVERSION` enum. **The 2.0 enumerator is
  spelled `DXGKDDI_WDDMv2` (0x2000); there is no `DXGKDDI_WDDMv2_0`.** Every
  later one carries a minor. That inconsistency cost a compile error here and
  is now pinned in a comment at `km/AppleAgxWddm.h`.

### 3.0 Re-argued against a shipped WDDM 1.3 precedent

**This decision was re-opened deliberately.** UTM shipped a production WDDM
render miniport for Windows 11 ARM64 on 2026-08-01 (`osy/kvm-guest-drivers-windows@neptune`,
BSD-3-Clause, 9,055 lines) targeting **WDDM 1.3** with the legacy aperture and
`DxgkDdiPatch` model. Same OS, same architecture, working. When my choice was
made there was no precedent; now there is one, and it points the other way.

**Conclusion after re-argument: WDDM 2.0 / GpuMmu stays.** But the reasoning is
now specific to *why their choice is right for them and wrong for us*, rather
than a general preference.

**The decisive difference is that virtio-gpu has no GPU MMU and AGX does.**

WDDM 1.3's aperture + patch model describes a device with no guest-visible page
table: allocations live in an aperture, the kernel patches addresses into DMA
buffers at submit time, and something else does the translation. For virtio-gpu
that is not a compromise — it is an accurate description of the hardware, since
the "GPU" is the host and the guest has nothing to program.

AGX is the opposite. It has a real 3-level UAT with 63 user ASIDs that the
firmware requires be programmed correctly to boot at all. There is no mode in
which we do not drive it.

**Four consequences, strongest first:**

1. **The AGX command stream is full of absolute GPU VAs that the kernel cannot
   find.** `drm_asahi_cmd_render` alone carries `vdm_ctrl_stream_base`,
   `isp_scissor_base`, `isp_dbias_base`, `isp_oclqry_base`, `zls_ctrl`,
   `sampler_heap`, and the `base`/`comp_base` of both ZLS buffers — all 64-bit
   GPU addresses authored by userspace. Worse, the VDM and CDM **control
   streams those point at** contain further embedded addresses that the kernel
   never parses and has no schema for.
   **A patch model cannot patch what it cannot locate.** Adopting WDDM 1.3
   would mean teaching the kernel the layout and semantics of the entire AGX
   command stream so it could emit patch locations — reimplementing, fragilely
   and in kernel mode, knowledge that currently lives correctly in userspace.
   This alone settles it.
2. **The consumer is already built.** Task #11's winsys is ported and validated
   against `D3DKMTReserveGpuVirtualAddress` / `MapGpuVirtualAddress` /
   `UpdateGpuVirtualAddress`. **Those APIs do not exist below WDDM 2.0.**
   Switching would delete `agx_va_alloc()` and rewrite every site where
   Honeykrisp computes an address — not a contract revision, a different winsys.
3. **WDDM 1.3 forecloses D3D12 permanently.** D3D12 requires WDDM 2.0.
4. **It is also how the hardware works on Linux**, so the model is the one the
   Asahi stack, Mesa, and our own `uat.c` are all already written against.

**What their precedent legitimately buys us**, and it is not nothing: WDDM 1.3
on ARM64 Win11 is *proven*; WDDM 2.0 GpuMmu on this OS is proven by Microsoft
and every real GPU vendor but by nobody in this project. That is a real risk
asymmetry and I am not going to pretend otherwise. It is priced in
`CONTRACT.md §11` items 1–2, and both are Stage 2 tests.

**What would make me switch** — stated so it is falsifiable rather than
defended: if Stage 2 shows VidMm will not accept a 16 KiB page **and** the 4 KiB
coalescing fallback also fails, GpuMmu is unavailable to us and WDDM 1.3 becomes
the only shipping-shaped option. In that event consequence 1 above becomes the
project's central problem, and it would be worth reconsidering the whole
userspace-addressing model rather than patching around it. Nothing else moves
this decision.

### 3.1 Version selection

The argument for 2.0 rather than higher or lower:

- **Not below 2.0.** WDDM 2.0 is where GPU virtual addressing became the model
  instead of the patch-location model. AGX *is* a GPU-VA device — a 3-level UAT
  with 63 user contexts and a real ASID per address space. Emulating the
  pre-2.0 patch model on top of a working MMU is strictly more work that then
  has to be undone, and it forecloses D3D12 permanently.
- **Not above 2.0.** Each step up adds mandatory surface for features we do not
  have: 2.2 hardware queues and `SubmitCommandToHwQueue`, 2.5 monitored-fence
  signalling DDIs, 3.1 native fences and doorbells, 3.2 live migration and
  dirty tracking. Claiming a level obliges the DDIs at that level.
- **2.0 is also the Windows 11 floor**, so nothing is lost by sitting on it.

`DRIVER_INITIALIZATION_DATA.Version` is set to `DXGKDDI_INTERFACE_VERSION` —
the header the struct was compiled against — while `DXGK_DRIVERCAPS.WDDMVersion`
carries the capability level. That split is exactly what `AppleDisplay` does
(`AppleDisplay.c:2942` vs `:999`) and it is the documented arrangement.

### 3.2 Mandatory versus optional

MEASURED: `DRIVER_INITIALIZATION_DATA` is `dispmprt.h:2690-3043`, 353 lines.
Render-critical members, with the lines the build now verifies against:

| Member | Line | Role |
| --- | --- | --- |
| `DxgkDdiCreateAllocation` | `:2711` | back a resource with memory |
| `DxgkDdiSubmitCommand` | `:2718` | hand a DMA buffer to the engine |
| `DxgkDdiBuildPagingBuffer` | `:2720` | map/unmap for the memory manager |
| `DxgkDdiRender` | `:2750` | UMD command buffer → DMA buffer |
| `DxgkDdiPresent` | `:2751` | build the present DMA buffer |
| `DxgkDdiCreateContext` | `:2765` | per-context engine state |
| `DxgkDdiGetNodeMetadata` | `:2842` | engine topology |
| `DxgkDdiResetEngine` | `:2800` | per-engine TDR |

**Genuinely optional for a render-only miniport, and omitted here:** the entire
VidPN/display half (`IsSupportedVidPn`, `CommitVidPn`, `EnumVidPnCofuncModality`,
`SetVidPnSourceAddress`, `SetVidPnSourceVisibility`, `RecommendMonitorModes`,
`QueryVidPnHWCapability`), pointer and palette, overlays and MPO, and the whole
WDDM 3.x native-fence/doorbell/migration family.

**`DxgkDdiPatch` is deliberately NULL.** It is meaningless when
`VirtualAddressingSupported = 1`. That is not a stub; it is the correct answer.

### 3.3 Which stubs would make DWM refuse the adapter — the honest list

Being explicit, because "stub it" is not uniformly safe:

| Stub | Consequence |
| --- | --- |
| `StartDevice` returning failure | Adapter never starts. **Current state** — and the right one until hardware is wired. |
| `CreateAllocation` / `BuildPagingBuffer` / `SubmitCommand` | No allocation, no submission. **DWM will not use the adapter, and will fall back to WARP.** These three are the floor for anything at all. |
| `CreateContext` / `CreateDevice` | Same — `D3DKMTCreateDevice` fails, so no UMD can initialise. |
| `DescribeAllocation` / primaries | **Safe to omit for render-only.** DWM composites via cross-adapter resources. |
| `ResetEngine` / TDR | Safe *functionally*, but a hang escalates to whole-adapter reset. `SupportPerEngineTDR` is therefore reported **FALSE**, not TRUE-with-a-stub — claiming it would make the OS expect recovery that does not happen. |
| Preemption | Safe. `GraphicsPreemptionGranularity = NONE` is a legal answer. |
| Paging/eviction | Safe *if* the segment is reported as never-evicting. Reporting an evictable segment and then not evicting corrupts memory. |

The pattern: **caps must not over-claim.** Every "not yet" in this driver is
expressed as a capability we do not advertise, not as a DDI that lies.

---

## 4. New miniport versus converting `AppleDisplay`

**Decision: a separate render-only miniport, alongside `AppleDisplay`. Do not
convert the KMDOD.**

Four reasons, strongest first.

**1. It was already designed this way, by someone who thought about it.**
`AppleDisplayGpuInterface.h:28-34` states the model outright:

> *"AppleDisplay is a display-only adapter; the render driver is expected to
> come up as a render-only adapter. Windows itself composes the two through
> cross-adapter resources (the hybrid-graphics path). This private interface
> exists for what dxgkrnl does NOT broker on this platform: scanout placement
> and DART mapping of render-owned pages."*

And the v2 interface that does it is **already implemented** —
`map_scanout` / `present_scanout` / `unmap_scanout` under its own GUID, with a
documented allocation contract (`AppleDisplayGpuInterface.h:96-174`). Converting
`AppleDisplay` would throw that away and rebuild it internally.

**2. POST display ownership stays where it works.** `AppleDisplay` takes it via
`DxgkCbAcquirePostDisplayOwnership` at `AppleDisplay.c:509`, with a documented
first-hardware-run risk and a retained-DART fallback at `:520-546`. **There is
nothing to arbitrate** — this miniport reports **zero** video-present sources
and zero children (`km/AppleAgxWddm.c`, `AgxwStartDevice`), never calls that
callback, and returns a zeroed `DXGK_DISPLAY_INFORMATION` from
`StopDeviceAndReleasePostDisplayOwnership`. Scanout ownership is not shared, so
it needs no protocol.

**3. The do-not-regress rule survives.** `AppleDisplay`'s `StartDevice` fails
closed so BasicDisplay keeps the panel (`AppleDisplay/README.md:33-35`). Folding
render into it puts every render bug in the path of the only working display.
Given that 0.3.8 already failed on hardware with problem 43 while BasicDisplay
kept a healthy desktop, that is not a theoretical concern.

**4. They are different driver models.** `AppleDisplay` is
`KMDDOD_INITIALIZATION_DATA` end to end (33 DDIs, `AppleDisplay.c:2930-2985`).
A full miniport is `DRIVER_INITIALIZATION_DATA` + `DxgkInitialize`. The two
structures share no layout; "converting" means rewriting the entry point and
every DDI signature, then keeping the display half working through it.

**What we lose, honestly:** cross-adapter composition costs a copy that a
unified adapter would not pay, and the v2 interface has no display-complete
fence or VSync (`AppleDisplayGpuInterface.h:12-13`), so the first present path
will tear. That is a Stage 4 problem and it is the right thing to pay for
keeping the working display working.

---

## 5. Coexistence with `\\.\AGXKMD` — a staged path, not a cutover

**Decision: both front ends exist during the transition; only one binds at a
time; the switch is an ACPI/SSDT choice, not a code change.**

- `AppleAgxGpu` binds `ACPI\NTAS0023`. This driver binds **`ACPI\NTAS0024`**.
- Only one node is published by the SSDT at a time, so only one driver can ever
  claim the GPU hardware. **They never race.** Both would try to own the same
  ASC, PMGR domain, UAT carveout and DART; letting both start would be a
  correctness disaster, and separate hardware IDs make it structurally
  impossible rather than merely discouraged.
- Both are `Class=Display`, `StartType=3` (demand), weak `FeatureScore`. Neither
  is ever boot-critical.

**Why not a shim over `\\.\AGXKMD` instead?** It was tempting — the UMD's own
analysis proposed it (`umd/README.md:263-291`) and it would be quick. Rejecting
it, for a reason that is specific rather than aesthetic: the ioctls are
`METHOD_BUFFERED` with `ProbeForRead`/`ProbeForWrite` on user pointers
(`ioctl.c:230-258`). A miniport calling them in-kernel would be probing kernel
addresses as user addresses. The clean version — refactor the handlers so the
miniport calls the handler *functions* directly and the ioctl layer becomes one
of two callers — is real work, and once you have done it you have done the port.
The shim saves nothing and adds a layer that has to be removed.

**So the migration is:** Stage 1–3 below bring this driver up while
`AppleAgxGpu` keeps serving Honeykrisp through `\\.\AGXKMD` on the old node.
When Stage 3 passes, the SSDT publishes `NTAS0024` instead, and the winsys —
already ported by task #11 — switches with it. **Acceptance test for the whole
programme: nothing calls `GEM_CREATE` any more.**

---

## 6. Staged plan

Every milestone names what verifies it, and what can be done offline.

### Stage 0 — the contract *(done, this commit)*

`CONTRACT.md` + `core/agxw_contract.[ch]` + the miniport skeleton.

- **Offline?** Entirely. 219 host checks under ASan/UBSan; the `.sys` links
  against the pinned WDK.
- **Observable value:** task #11 and task #9 are unblocked from guessing. That
  was the point of doing it first.

### Stage 1 — the adapter exists and can say what it is

`StartDevice` with the hardware lift (`_CRS` → carveout check → 8 apertures →
PMGR → context-0 UAT → RTKit boot), `QueryAdapterInfo` caps, and the two
escapes.

- **Verified by:** `D3DKMTEnumAdapters2` → `KMTQAITYPE_UMDRIVERPRIVATE` returns
  the identity blob → `AGXW_ESC_GET_PARAMS` returns the 592-byte
  `params_global` with the measured topology. A D3DKMT-only probe, no D3D, no
  Vulkan — the direct analogue of the existing
  `drivers/AppleAgxGpu/tools/agx-hardware-probe.c`, one layer up.
- **Offline?** The caps logic is host-testable. Everything past `StartDevice`
  needs hardware.
- **This is the milestone that kills the §11 assumptions.** Report the results
  before task #11 commits to VA-owning code.

### Stage 2 — memory

`CreateDevice`/`CreateAllocation`/`Lock`, GPU VA reserve/map/free,
`BuildPagingBuffer` over `agx-uat-core`.

- **Verified by:** allocate → map at a chosen VA → CPU-write → unmap. And
  specifically: **does `ReserveGpuVirtualAddress` honour `BaseAddress`?** and
  **does VidMm accept a 16 KiB page?** (`CONTRACT.md §11` items 1–2).
- **Offline?** The page-conversion and validation arithmetic is host-tested now.
  The VidMm behaviour questions need hardware.

### Stage 3 — execution → **`\\.\AGXKMD` retires**

`CreateContextVirtual`, `SubmitCommand`, monitored fences, the completion path
from the AGX Event channel.

- **Verified by:** Honeykrisp on D3DKMT running the existing `gpu/vkprobe`
  suite; then the cutover.

### Stage 4 — present → **DWM off WARP**

Primaries, `DxgkDdiPresent`, cross-adapter resources to `AppleDisplay`'s v2
scanout interface.

### Stage 5 — robustness

Paging/eviction, `ResetEngine`/TDR over `agx-recovery-core`, hardware queues.

---

## 6.5 Prior art: the UTM/virtio-gpu WDDM miniport

`osy/kvm-guest-drivers-windows@neptune` (read at `74cb98d`), BSD-3-Clause,
9,055 lines, shipped 2026-08-01: a production WDDM render miniport for Windows
11 ARM64. Everything below its KMD — virtio queues, blobs, capsets — is not
transferable. The WDDM plumbing and the *mistakes* are.

### 6.5.1 Vendoring `viogpu_vidpn.cpp` — **not into this driver**

The suggestion was to lift its 2,722-line VidPN implementation rather than write
one. **This driver has no use for it, by construction:** `AppleAgxWddm` reports
**zero video-present sources and zero children** and implements no VidPN DDI at
all (§4). There is nothing here for it to replace.

The right home for that evaluation is **task #12 / `AppleDisplay`**, which owns
the VidPN — and even there the case is weaker than it looks, because
`AppleDisplay` already has working implementations
(`AppleDisplayIsSupportedVidPn` at `AppleDisplay.c:1233`,
`AppleDisplayCommitVidPn` at `:1664`, plus `EnumVidPnCofuncModality` and
`RecommendFunctionalVidPn`), driving a single fixed 3024×1964 mode that has run
on hardware.

**Recommendation to task #12: use it as a cross-check, not a replacement.**
Reading a known-good implementation against ours is worth real time —
VidPN is exactly the tedious, subtly-wrong-able surface where a second opinion
pays — but replacing working, hardware-proven code with 2,722 lines written for
a virtual display, whose mode enumeration is dynamic where ours is fixed, would
trade a known state for an unknown one. **The value here is review, not code.**

### 6.5.2 Trap register

Traps someone else has already paid for. Each is recorded with what it cost
*us*, so a later reader can tell a real fix from a defensive one.

| # | Trap | Our state |
| --- | --- | --- |
| 1 | **Bugcheck D1** from pageable `Patch`/`SubmitCommand` — those DDIs run at DISPATCH_LEVEL and a page fault above APC_LEVEL is fatal. | **Was safe by accident, now safe on purpose.** We had no `alloc_text`/`PAGED_CODE` anywhere, so everything was already non-paged — but only by default. Now an explicit contract note at the head of `km/AppleAgxWddm.c` says why, because marking code pageable *looks* like good practice and fails months later on someone else's machine. |
| 2 | **Paging-pool segment choice turns every TDR into 0x7E.** | **This one was a live bug in our code.** `PagingBufferSegmentId` was `AGXW_SEGMENT_APERTURE`. Re-derived from our own design rather than copying their value: we report `DXGK_PAGETABLEUPDATE_CPU_VIRTUAL`, so the paging buffer is CPU-written scratch the GPU never executes — putting it in the aperture would make every paging operation, *including those issued during reset*, depend on a live aperture mapping. Now `0` (system memory). Reasoning recorded at the assignment. |
| 3 | **`DXGK_HANDLE_TYPE` has no `DEVICE`; passing one bugchecks 0xFC.** | **Already safe, now documented.** Confirmed against the header: the enum has exactly `ALLOCATION = 1` and `RESOURCE = 2` (`d3dkmddi.h:1357-1361`). Our only use — the §3.5 fallback in `CONTRACT.md` — passes `DXGK_HANDLE_ALLOCATION`. A warning is now attached there, because the API's shape invites assuming a device variant exists. |

### 6.5.2b Two settings in their shipped INF that we should NOT copy blindly

Read directly from `viogpu/viogpu3d/viogpu3d.inx:106-107`:

```ini
HKLM,"...\GraphicsDrivers\Scheduler",EnablePreemption,%REG_DWORD%,0
HKLM,"...\GraphicsDrivers",TdrDebugMode,%REG_DWORD%,1
```

- **`TdrDebugMode = 1`** is `TDR_DEBUG_MODE_IGNORE_TIMEOUT` — it *disables TDR
  recovery machine-wide*. That is a bring-up setting that has been left in a
  shipping INF. It is genuinely useful to us during Stage 3, because a hang
  becomes a debuggable stopped GPU rather than a reset — but it is a **global
  HKLM** setting affecting every adapter including the one driving the display,
  and it must not survive into anything installed unattended. If we adopt it, it
  goes behind the same explicit opt-in as the other guarded bring-up switches,
  not into the default INF.
- **`EnablePreemption = 0`** is consistent with our reporting
  `GraphicsPreemptionGranularity = NONE`, and hints that dxgkrnl may want the
  scheduler told as well as the caps. Worth trying if preemption-related
  scheduling misbehaviour appears; not needed pre-emptively.

The general lesson, which is the reusable one: **a shipped INF is a record of
what someone needed to make it work, including things they needed only
temporarily.** Copy the shape, not the switches.

### 6.5.2c Mined from the full history — what changed in this driver

The tree is now local and the ~213 commits touching `viogpu/` have been read.
Full extraction lives in the task record; below is only what **changed code
here**, plus the rules that are now design constraints. Each cites their commit.

**Live bugs this found in code I had already committed:**

| Their commit | What it cost them | What it was here |
| --- | --- | --- |
| `093c3426` | `DxgkDdiPreemptCommand` is documented to **bugcheck 0x119 (Arg1 = 0x2) on any error return**. | `AgxwPreemptCommand` returned `STATUS_NOT_IMPLEMENTED` like every other unimplemented DDI. That one would have taken the machine down the first time the scheduler preempted. **The honest-refusal pattern is exactly wrong for this DDI**, which is precisely why it was easy to get wrong. Now returns SUCCESS unconditionally and guards its argument. |
| `9165e960`, `b56826bc` | dxgkrnl need not hand back the `DXGKRNL_INTERFACE` version you compiled against; a `sizeof()` copy reads past the end of a system buffer. | `AgxwStartDevice` did `adapter->DxgkInterface = *DxgkInterface;` — a full struct copy. Now copies `min(Size, sizeof)` bytes, zero-fills, records `DxgkInterfaceSize`, and rejects a struct too short to be usable. |
| `9e401e94` | An escape without `ProbeForWrite`. **SEH is not enough: a kernel address passed by a caller is mapped, so no exception fires and the driver writes kernel memory on the caller's behalf.** | `AgxwEscape` validated in place with no probe. Now probes, copies the header to a local before validating (closing the TOCTOU), and writes `status` back through an SEH-guarded helper. |

**Rules now binding on code not yet written:**

- **`STATUS_NOT_SUPPORTED` from `DxgkDdiBuildPagingBuffer` is unrecoverable**
  (`62d7d3b0`) — the eviction/residency state machine has no path out and
  forward progress stops. Ours currently returns `STATUS_NOT_IMPLEMENTED`,
  which is correct only while `StartDevice` fails and no paging can occur. The
  moment the adapter starts, the unimplemented operations must return SUCCESS
  (accepting content loss) rather than an error. Recorded so it lands with the
  implementation and not after it.
- **Failing `MapApertureSegment` escalates to a bugcheck** (`59c11644`), and
  **`EvictionSegmentSet == 0` means "evict via BuildPagingBuffer TRANSFER"** —
  without a TRANSFER implementation there is no eviction path at all and
  allocations pin until process exit (`83922a6d`).
- **Preemption must be acknowledged even when granularity is NONE**
  (`61143574`): raise `DXGK_INTERRUPT_DMA_PREEMPTED` with the preemption fence
  id, or the scheduler waits forever and calls it a hang.
- **Fire completion interrupts from the DPC, not a worker thread**
  (`4844ff8c`, `b21977a0`) — notifications queued from a worker are dropped by
  dxgkrnl's interrupt buffer under load, and `DxgkCbNotifyDpc` must be called
  at the end of *every* `DpcRoutine`, not only when a hardware reason was
  drained. Both produced "TDR an idle engine, submitted == completed".
- **Every submission path must reach the fence-completion arm, including the
  no-op case** (`789ebcfd`). A batch that issues no hardware work still has to
  complete its fence.
- **Never recycle an id an asynchronous consumer may still hold**
  (`0ad47dd4`).
- **A DBG-only construct is not a check.** Their single most repeated root
  cause across ~8 bugchecks was `ASSERT` / `PAGED_CODE()` / `NT_ASSERT`
  standing in for a real runtime check. `NT_ASSERT` in
  `km/AppleAgxWddmEscape.c` is paired with a real validator, not substituting
  for one.

**HVCI, which their tree does not address:** exactly one HVCI commit in 213
(`ff6fb158`, a single `NonPagedPool` → `NonPagedPoolNx`), they do **not** define
`POOL_NX_OPTIN` (9 other drivers in the same repo do), and their one
`MmMapIoSpace` call site uses the legacy form that **maps executable on ARM64**.
Concrete consequences adopted here: define `POOL_NX_OPTIN` in the build, and use
`MmMapIoSpaceEx(pa, len, PAGE_READWRITE | PAGE_NOCACHE)` for all eight apertures
from the start rather than retrofitting.

### 6.5.2d Inherited response-ordering assumption — flagged, not yet resolved

Task #12 found their dcpep runtime *could not have worked*: it treated any
inbound message that was not its own ACK as a protocol error, but DCP
interleaves callbacks with outstanding calls. They asked whether the AGX
submission path makes the same assumption. **It makes a narrower version of it,
and it is worth checking on hardware.**

MEASURED, `drivers/AppleAgxGpu/src/driver/completion.c:1047-1051`: the mailbox
drain treats an application message as fatal unless it is *both* from
`NTASI_AGX_EP_FIRMWARE` *and* an RX doorbell:

```c
if (rc != NTASI_RTKIT_RUNTIME_APP_MESSAGE ||
    applicationMessage.endpoint != NTASI_AGX_EP_FIRMWARE ||
    !ntasi_agx_msg_is_rx_doorbell(applicationMessage.payload))
    goto poison;
```

This is less dangerous than the DCP case — standard RTKit management traffic is
handled earlier and `continue`d, and on the Asahi model the RX doorbell is the
only expected inbound on that endpoint after boot. But it is still
*allowlist-by-assumption*: any unsolicited firmware message we have not
anticipated poisons the drain rather than being ignored.

**Design rule for this driver's completion path:** dispatch inbound messages by
endpoint and type, and treat an *unrecognised* message as ignorable-and-logged
rather than fatal. Reserve fatal for messages that are recognised and
impossible. That distinction is what task #12's fix amounts to, and it is
cheaper to build in than to retrofit.

### 6.5.3 Signing and packaging

Task #14 verified by parsing the shipped ARM64 binary that `viogpu3d.sys` and
its `.cat` are signed by **Microsoft Windows Hardware Compatibility Publisher**
— i.e. **Partner Center attestation signing, no HLK run required**.

That answers the question `umd/README.md §2.5` left open, and answers it better
than expected: an ARM64 WDDM display-class miniport can be attestation-signed by
a small outfit and load on stock Windows with Secure Boot on. There is no
special policy for display drivers the way there is for `drivers/AicHal`.

**Development path, which matters more to us day to day:** they use a checked-in
test certificate installed into **both `Root` and `TrustedPublisher`**, after
which the KMD loads **without a reboot**. That is directly valuable here — this
machine cannot be cold-booted at will, and a driver-install loop that needs no
reboot is the difference between a tight iteration and a slow one.

Our existing pipeline already produces the right shape: `AppleAgxGpu` is
embed-signed on the macOS host with `osslsigncode` and catalogued in a WinPE
QEMU VM. `AppleAgxWddm` needs the same treatment plus one addition already
reflected in `AppleAgxWddm.inx`: **the UMD DLL must be a catalogued member**,
since `UserModeDriverName` points into the driver store. That is a CDF change,
not a mechanism change.

> **Open, and deliberately not assumed: HVCI.** Nothing in their work addresses
> it. A WDDM miniport under HVCI has real constraints (no `MmMapIoSpace` of
> arbitrary ranges, W^X enforcement, restrictions around executable pool). Given
> that this driver maps eight MMIO apertures and shares page-table memory with
> firmware, HVCI compatibility should be treated as an **open question with a
> plausible negative answer**, not as inherited.

---

## 7. Layout

```
drivers/AppleAgxWddm/
├── CONTRACT.md            the kernel<->userspace ABI (read this first)
├── README.md              this file
├── core/                  portable, host-tested, no WDK dependency
│   ├── agxw_contract.h    every struct that crosses D3DKMT, _Static_assert-ed
│   └── agxw_contract.c    pure validators, shared with userspace
├── km/                    the miniport (needs the WDK)
│   ├── AppleAgxWddm.h     adapter context + the seams into AppleAgxGpu
│   ├── AppleAgxWddm.c     DriverEntry, DRIVER_INITIALIZATION_DATA, lifecycle
│   ├── AppleAgxWddmCaps.c DxgkDdiQueryAdapterInfo -- the caps that matter
│   └── AppleAgxWddmEscape.c  the two escapes
├── tests/run-host-tests.sh
├── AppleAgxWddm.inx
└── build-macos.sh
```

`core/` is deliberately WDK-free so **userspace compiles the same validators the
kernel runs**. One implementation means the two sides cannot disagree about what
a well-formed request is.

## 8. Build and test

```console
sh drivers/AppleAgxWddm/tests/run-host-tests.sh    # 219 checks, + ASan/UBSan
AURORA_ASAHI_WORKSPACE=... drivers/AppleAgxWddm/build-macos.sh
```

Both MEASURED green on this host, 2026-08-05. The build asserts the output is
`IMAGE_FILE_MACHINE_ARM64` and that `displib.lib` actually linked (by finding
`\Device\DxgKrnl` and the `DXGKrnl` service key as UTF-16 in the image) — a
WDDM miniport does not *import* dxgkrnl, so a plain import check would pass on
a driver where `DxgkInitialize` had been dead-stripped.
