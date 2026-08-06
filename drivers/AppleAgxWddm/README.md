<!-- SPDX-License-Identifier: MIT -->
# AppleAgxWddm — WDDM render miniport for the Apple AGX GPU

A `DxgkInitialize`-based WDDM render miniport for **Apple M2 Pro (G14S B1)**,
`AGX_CHIP_G14X`, on Windows 11 ARM64 (10.0.26200).

> ## Proof level
>
> **This directory has never been loaded by dxgkrnl and cannot be, yet.**
>
> - `core/` — **host-tested.** 148 assertions, clean under ASan/UBSan.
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

### 3.1 Mandatory versus optional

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

### 3.2 Which stubs would make DWM refuse the adapter — the honest list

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

- **Offline?** Entirely. 148 host assertions under ASan/UBSan; the `.sys` links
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
sh drivers/AppleAgxWddm/tests/run-host-tests.sh    # 148 checks, + ASan/UBSan
AURORA_ASAHI_WORKSPACE=... drivers/AppleAgxWddm/build-macos.sh
```

Both MEASURED green on this host, 2026-08-05. The build asserts the output is
`IMAGE_FILE_MACHINE_ARM64` and that `displib.lib` actually linked (by finding
`\Device\DxgKrnl` and the `DXGKrnl` service key as UTF-16 in the image) — a
WDDM miniport does not *import* dxgkrnl, so a plain import check would pass on
a driver where `DxgkInitialize` had been dead-stripped.
